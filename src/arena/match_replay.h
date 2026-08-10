#pragma once

#include "arena/agent_parser.h"
#include "arena/agent_prompts.h"
#include "arena/game_events.h"
#include "arena/match_meta.h"
#include "arena/match_runner.h"
#include "arena/transcript.h"
#include "arena/werewolf_game.h"
#include "gateway/replay.h"
#include "gateway/sha256.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace replayarena::arena {

// Match reconstruction (issue #5 part 5b): rebuilds the game transcript
// from a recorded trace alone. Two layers of verification, checked in
// order:
//
// 1. Gateway replay (issue #4 harness): the recorded scheduling decisions
//    must replay kClean. A trace that fails here is reported at that
//    layer and the arena is never consulted.
// 2. Arena reconstruction: re-run the match runner's decision procedure -
//    same phase loop, same retry accounting, same fallback policy -
//    against the recorded arrivals and outcomes instead of a live
//    gateway. Request ids are a monotonic counter in submission order
//    (the part-4 invariant), so the trace pins which recorded reply
//    answered which query. Every rebuilt prompt must match the recorded
//    arrival's prompt byte for byte: prompts are a pure function of
//    (game state, query, attempt), so a mismatch means the trace was not
//    produced by this code, config, and seed - an arena-level divergence
//    with SHA-256 fingerprints, mirroring the gateway report.
//
// Semantic completeness is checked here, where trace_file.h says it
// belongs: a match trace must contain the meta annotation, a shutdown
// input, and exactly one outcome per arrival. A trace cut at a frame
// boundary reads as a valid shorter trace at the container layer; it
// fails these checks instead of silently reconstructing a different
// match.

enum class MatchReplayVerdict : std::uint8_t { kClean, kDivergence, kCorrupt };

struct MatchReplayResult {
  MatchReplayVerdict verdict = MatchReplayVerdict::kCorrupt;
  std::string detail; // human-readable reason, empty iff kClean
  std::optional<ReplayDivergence> gateway_divergence;
  std::optional<TraceHeader> header;
  std::optional<MatchMeta> meta;
  std::vector<GameEvent> transcript; // engaged iff kClean
  std::optional<Team> winner;
  std::size_t rounds = 0;
  MatchStats stats;            // reconstructed; equals the live run's stats
  std::string transcript_hash; // engaged iff kClean
};

namespace match_replay_detail {

struct TraceIndex {
  std::optional<MatchMeta> meta;
  std::map<std::uint64_t, const TraceArrival*> arrivals;
  std::map<std::uint64_t, const RequestOutcome*> outcomes;
  std::size_t shutdowns = 0;
  std::string error; // non-empty on inconsistency
};

inline TraceIndex index_records(const std::vector<TraceRecord>& records) {
  TraceIndex index;
  for (const TraceRecord& record : records) {
    if (const TraceAnnotation* note = std::get_if<TraceAnnotation>(&record)) {
      const bool v1 = note->key == kMatchMetaKeyV1;
      const bool v2 = note->key == kMatchMetaKeyV2;
      if (!v1 && !v2) {
        continue;
      }
      if (index.meta.has_value()) {
        index.error = "trace carries more than one match metadata annotation";
        return index;
      }
      index.meta = v2 ? decode_match_meta_v2(note->value) : decode_match_meta_v1(note->value);
      if (!index.meta.has_value()) {
        index.error = "match metadata annotation does not decode";
        return index;
      }
    } else if (const TraceArrival* arrival = std::get_if<TraceArrival>(&record)) {
      if (!index.arrivals.emplace(arrival->request_id, arrival).second) {
        index.error = "duplicate arrival for request " + std::to_string(arrival->request_id);
        return index;
      }
    } else if (const TraceOutcome* outcome = std::get_if<TraceOutcome>(&record)) {
      if (!index.outcomes.emplace(outcome->outcome.request_id, &outcome->outcome).second) {
        index.error =
            "duplicate outcome for request " + std::to_string(outcome->outcome.request_id);
        return index;
      }
    } else if (std::holds_alternative<TraceShutdownInput>(record)) {
      ++index.shutdowns;
    }
  }
  return index;
}

// Every arrival needs exactly one outcome (the gateway's exactly-once
// contract), every outcome an arrival, and the run must have shut down.
inline std::string completeness_error(const TraceIndex& index) {
  if (index.shutdowns == 0) {
    return "incomplete trace: no shutdown recorded (truncated recording?)";
  }
  for (const auto& [id, arrival] : index.arrivals) {
    if (index.outcomes.find(id) == index.outcomes.end()) {
      return "incomplete trace: request " + std::to_string(id) + " has no outcome";
    }
  }
  for (const auto& [id, outcome] : index.outcomes) {
    if (index.arrivals.find(id) == index.arrivals.end()) {
      return "outcome for request " + std::to_string(id) + " has no arrival";
    }
  }
  return {};
}

// One reconstructed ask round: the mirror of runner_detail::ask_round
// with recorded records standing in for the live gateway. An id with no
// arrival was refused at submit in the live run (refusals never reach
// the core, so they leave no record); it burns the attempt exactly as
// the live runner's submit_failures path did.
inline std::optional<std::string>
reconstruct_round(const WerewolfGame& game, const TraceIndex& index,
                  const std::vector<Query>& queries, const std::vector<std::size_t>& open,
                  std::size_t attempt, std::uint64_t& next_request_id, MatchStats& stats,
                  std::vector<std::optional<Answer>>& answers) {
  for (const std::size_t query_index : open) {
    const Query& query = queries[query_index];
    const std::uint64_t request_id = next_request_id++;
    ++stats.requests_submitted;
    const auto found = index.arrivals.find(request_id);
    if (found == index.arrivals.end()) {
      ++stats.submit_failures;
      continue;
    }
    const TraceArrival& arrival = *found->second;
    const std::string expected_prompt = build_prompt(game, query, attempt);
    // The roster check only exists for v2 metadata; a v1 trace recorded
    // no roster, so there is nothing to compare against.
    const std::string* expected_model =
        index.meta->seat_models.empty() ? nullptr : &index.meta->seat_models[query.player];
    if (arrival.prompt != expected_prompt || arrival.client_id != player_name(query.player) ||
        (expected_model != nullptr && arrival.model != *expected_model)) {
      return "request " + std::to_string(request_id) + " (player " + player_name(query.player) +
             ", attempt " + std::to_string(attempt + 1) +
             ") does not match the reconstruction: expected prompt sha256=" +
             sha256_hex(expected_prompt) + " client=" + player_name(query.player) +
             (expected_model != nullptr ? " model=" + *expected_model : std::string()) +
             ", recorded prompt sha256=" + sha256_hex(arrival.prompt) +
             " client=" + arrival.client_id + " model=" + arrival.model;
    }
    const RequestOutcome& outcome = *index.outcomes.at(request_id);
    if (outcome.status != OutcomeStatus::kOk) {
      ++stats.gateway_failures;
      continue;
    }
    const ParsedAnswer parsed =
        parse_answer(query, game.roles().size(), game.legal_targets(query), outcome.output);
    if (parsed.error != ParseError::kNone) {
      ++stats.parse_failures;
      continue;
    }
    answers[query_index] = *parsed.answer;
  }
  return std::nullopt;
}

// The mirror of runner_detail::resolve_phase, byte-compatible in stats.
inline std::optional<std::string>
reconstruct_phase(const WerewolfGame& game, const TraceIndex& index, std::size_t max_attempts,
                  const std::vector<Query>& queries, std::uint64_t& next_request_id,
                  MatchStats& stats, std::vector<Answer>& batch) {
  std::vector<std::optional<Answer>> answers(queries.size());
  std::vector<std::size_t> open(queries.size());
  for (std::size_t i = 0; i < open.size(); ++i) {
    open[i] = i;
  }
  for (std::size_t attempt = 0; attempt < max_attempts && !open.empty(); ++attempt) {
    stats.retries += attempt > 0 ? open.size() : 0;
    if (std::optional<std::string> error = reconstruct_round(game, index, queries, open, attempt,
                                                             next_request_id, stats, answers)) {
      return error;
    }
    std::vector<std::size_t> still_open;
    for (const std::size_t query_index : open) {
      if (!answers[query_index].has_value()) {
        still_open.push_back(query_index);
      }
    }
    open = std::move(still_open);
  }
  for (const std::size_t query_index : open) {
    answers[query_index] =
        default_answer(queries[query_index], game.legal_targets(queries[query_index]));
    ++stats.fallbacks;
  }
  batch.reserve(answers.size());
  for (std::optional<Answer>& answer : answers) {
    batch.push_back(*std::move(answer));
  }
  return std::nullopt;
}

} // namespace match_replay_detail

inline MatchReplayResult replay_match(const std::string& trace_bytes) {
  using namespace match_replay_detail;

  MatchReplayResult result;

  // Layer 1: the gateway's own determinism claim.
  ReplayResult gateway = replay_trace(trace_bytes);
  result.header = gateway.header;
  if (gateway.verdict == ReplayVerdict::kCorrupt) {
    result.verdict = MatchReplayVerdict::kCorrupt;
    result.detail = "trace is not readable";
    return result;
  }
  if (gateway.verdict == ReplayVerdict::kDivergence) {
    result.verdict = MatchReplayVerdict::kDivergence;
    result.detail = "gateway replay diverged";
    result.gateway_divergence = std::move(gateway.divergence);
    return result;
  }

  // Layer 2: re-read the records (already proven readable) and rebuild.
  TraceReader reader(trace_bytes);
  std::vector<TraceRecord> records;
  for (;;) {
    TraceReadResult read = reader.next();
    if (read.status != TraceReadStatus::kOk) {
      break; // kEndOfTrace; kCorrupt is impossible after a clean replay
    }
    records.push_back(std::move(*read.record));
  }

  const TraceIndex index = index_records(records);
  if (!index.error.empty()) {
    result.verdict = MatchReplayVerdict::kCorrupt;
    result.detail = index.error;
    return result;
  }
  if (!index.meta.has_value()) {
    result.verdict = MatchReplayVerdict::kCorrupt;
    result.detail = "trace carries no match metadata annotation (not a recorded match?)";
    return result;
  }
  result.meta = index.meta;
  if (const std::string error = completeness_error(index); !error.empty()) {
    result.verdict = MatchReplayVerdict::kDivergence;
    result.detail = error;
    return result;
  }

  std::optional<WerewolfGame> game = WerewolfGame::create(index.meta->game, result.header->seed);
  if (!game.has_value()) {
    result.verdict = MatchReplayVerdict::kCorrupt;
    result.detail = "match metadata holds an invalid game config";
    return result;
  }

  std::uint64_t next_request_id = 1;
  while (!game->finished()) {
    const std::vector<Query> queries = game->pending();
    std::vector<Answer> batch;
    if (std::optional<std::string> error =
            reconstruct_phase(*game, index, index.meta->max_attempts, queries, next_request_id,
                              result.stats, batch)) {
      result.verdict = MatchReplayVerdict::kDivergence;
      result.detail = *error;
      return result;
    }
    if (game->step(batch) != StepStatus::kOk) {
      result.verdict = MatchReplayVerdict::kDivergence;
      result.detail = "reconstructed answer batch was refused by the game";
      return result;
    }
  }

  // Every recorded request must have been consumed by the reconstruction;
  // trailing requests mean the recorded match kept playing past the point
  // where this reconstruction ended - a different match.
  for (const auto& [id, arrival] : index.arrivals) {
    if (id >= next_request_id) {
      result.verdict = MatchReplayVerdict::kDivergence;
      result.detail =
          "trace records request " + std::to_string(id) + " beyond the reconstructed match end";
      return result;
    }
  }

  result.verdict = MatchReplayVerdict::kClean;
  result.transcript = game->events();
  result.winner = game->winner();
  result.rounds = game->round();
  result.transcript_hash = transcript_sha256(result.transcript);
  return result;
}

} // namespace replayarena::arena

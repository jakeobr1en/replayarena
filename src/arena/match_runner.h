#pragma once

#include "arena/agent_parser.h"
#include "arena/agent_prompts.h"
#include "arena/game_events.h"
#include "arena/match_meta.h"
#include "arena/werewolf_game.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_recorder.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace replayarena::arena {

// The match runner (issue #5 part 4): drives one werewolf match through
// the gateway. The runner is the only place where the arena touches
// concurrency, and it does so through the gateway API alone - it knows
// nothing about backends, exactly as SPEC section 5 requires.
//
// Structure of a match: while the game is unfinished, take the pending
// query batch, build all prompts for attempt 0, submit them all before
// waiting on any (the phase fans out in parallel through the gateway),
// collect outcomes, parse. Queries whose reply was malformed - or whose
// request failed at submit or in the gateway - are re-asked with the
// attempt baked into the prompt (distinct response-cache key, see
// agent_prompts.h), up to FallbackPolicy::max_attempts total asks; the
// survivors get default_answer(). Then one step() advances the game.
//
// Determinism: answers are position-matched to pending(), so response
// ARRIVAL order never touches game state - only reply BYTES do. All
// prompts for a phase are built from the same game state before any
// submission, request ids are a monotonic counter in submission order,
// and every submission happens from this single thread, so the trace's
// arrival order is the submission order. A recorded match therefore
// replays kClean regardless of how workers interleaved, and re-running
// the runner against the same reply bytes reproduces the transcript
// byte for byte.
//
// One match maps to exactly one gateway: the runner constructs the
// Scheduler for the match's lifetime, so a TraceRecorder passed in
// captures this match and nothing else (one match id -> one trace).

struct MatchConfig {
  GameConfig game;
  std::uint64_t master_seed = 0;
  std::string model = "mock";
  // Per-seat model roster (issue #36): empty means every seat runs
  // `model`; otherwise it must hold exactly player_count non-empty
  // entries and seat p runs seat_models[p]. Mixed-model matches are
  // what a leaderboard compares.
  std::vector<std::string> seat_models;
  FallbackPolicy fallback;
  // Per-request deadline: clock.now() at submission plus this budget.
  Clock::Duration query_timeout = std::chrono::seconds(60);
  Scheduler::Config gateway;
};

// The model seat p runs under this config.
inline const std::string& seat_model(const MatchConfig& config, PlayerId player) {
  return config.seat_models.empty() ? config.model : config.seat_models[player];
}

// Empty roster is valid (uniform match); a non-empty roster must cover
// every seat with a non-empty model name.
inline bool seat_models_valid(const MatchConfig& config) {
  if (config.seat_models.empty()) {
    return true;
  }
  if (config.seat_models.size() != config.game.player_count) {
    return false;
  }
  for (const std::string& model : config.seat_models) {
    if (model.empty()) {
      return false;
    }
  }
  return true;
}

// Counters for what the fallback machinery actually did. All three
// failure paths (submit refusals, gateway rejections, malformed
// replies) burn one attempt each; fallbacks counts queries that
// exhausted every attempt and were answered by default_answer().
struct MatchStats {
  std::size_t requests_submitted = 0;
  std::size_t retries = 0;          // asks beyond each query's first
  std::size_t submit_failures = 0;  // submit() != kAccepted
  std::size_t gateway_failures = 0; // outcome status != kOk
  std::size_t parse_failures = 0;   // reply arrived but did not parse
  std::size_t fallbacks = 0;        // queries resolved by default_answer
  friend bool operator==(const MatchStats&, const MatchStats&) = default;
};

struct MatchResult {
  // False iff the game config was invalid (nothing ran) - or, defensively,
  // if a step was refused, which the parse/default contract rules out.
  bool completed = false;
  std::optional<Team> winner;
  std::vector<GameEvent> transcript;
  std::size_t rounds = 0;
  MatchStats stats;
};

// The trace header for a recorded match: the master seed is the trace
// seed, and the config snapshot is the core config the gateway actually
// runs with. Using this helper (rather than hand-building a header)
// keeps replay reconstructing the right core.
inline TraceHeader match_trace_header(const MatchConfig& config, std::string git_hash) {
  TraceHeader header;
  header.seed = config.master_seed;
  header.git_hash = std::move(git_hash);
  header.config = Scheduler::effective_core_config(config.gateway);
  return header;
}

namespace runner_detail {

// Hands outcomes from the scheduler thread to the runner thread.
// take() blocks until the outcome for the id arrives; kAccepted
// guarantees exactly one outcome per submitted request, so a take for
// an accepted id always returns (the test watchdog is ctest's TIMEOUT,
// same policy as the queue tests).
class OutcomeCollector {
 public:
  void deliver(RequestOutcome outcome) {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      outcomes_.emplace(outcome.request_id, std::move(outcome));
    }
    cv_.notify_all();
  }

  [[nodiscard]] RequestOutcome take(std::uint64_t request_id) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [&] { return outcomes_.find(request_id) != outcomes_.end(); });
    const auto it = outcomes_.find(request_id);
    RequestOutcome outcome = std::move(it->second);
    outcomes_.erase(it);
    return outcome;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::unordered_map<std::uint64_t, RequestOutcome> outcomes_;
};

// Everything one phase resolution needs; bundled so the helpers below
// stay flat.
struct PhaseContext {
  const MatchConfig& config;
  const Clock& clock;
  const WerewolfGame& game;
  Scheduler& gateway;
  OutcomeCollector& collector;
  std::uint64_t& next_request_id;
  MatchStats& stats;
};

// One ask round: submit every open query before waiting on any (the
// phase fans out in parallel through the gateway), then collect and
// parse. Resolved queries land in answers; failures of any kind leave
// the slot empty for the next round.
inline void ask_round(PhaseContext& ctx, const std::vector<Query>& queries,
                      const std::vector<std::size_t>& open, std::size_t attempt,
                      std::vector<std::optional<Answer>>& answers) {
  std::vector<std::pair<std::uint64_t, std::size_t>> in_flight; // (request id, query index)
  for (const std::size_t index : open) {
    const std::uint64_t request_id = ctx.next_request_id++;
    Request request;
    request.id = request_id;
    request.client_id = player_name(queries[index].player);
    request.model = seat_model(ctx.config, queries[index].player);
    request.prompt = build_prompt(ctx.game, queries[index], attempt);
    request.deadline = ctx.clock.now() + ctx.config.query_timeout;
    ++ctx.stats.requests_submitted;
    if (ctx.gateway.submit(std::move(request)) == SubmitResult::kAccepted) {
      in_flight.emplace_back(request_id, index);
    } else {
      ++ctx.stats.submit_failures;
    }
  }
  for (const auto& [request_id, index] : in_flight) {
    const RequestOutcome outcome = ctx.collector.take(request_id);
    if (outcome.status != OutcomeStatus::kOk) {
      ++ctx.stats.gateway_failures;
      continue;
    }
    const ParsedAnswer parsed =
        parse_answer(queries[index], ctx.config.game.player_count,
                     ctx.game.legal_targets(queries[index]), outcome.output);
    if (parsed.error != ParseError::kNone) {
      ++ctx.stats.parse_failures;
      continue;
    }
    answers[index] = *parsed.answer;
  }
}

// Resolves one phase's query batch: up to max_attempts ask rounds, then
// default_answer() for whatever is still open. Answers are
// position-matched to queries throughout.
inline std::vector<Answer> resolve_phase(PhaseContext& ctx, const std::vector<Query>& queries) {
  std::vector<std::optional<Answer>> answers(queries.size());
  std::vector<std::size_t> open(queries.size());
  for (std::size_t i = 0; i < open.size(); ++i) {
    open[i] = i;
  }
  for (std::size_t attempt = 0; attempt < ctx.config.fallback.max_attempts && !open.empty();
       ++attempt) {
    ctx.stats.retries += attempt > 0 ? open.size() : 0;
    ask_round(ctx, queries, open, attempt, answers);
    std::vector<std::size_t> still_open;
    for (const std::size_t index : open) {
      if (!answers[index].has_value()) {
        still_open.push_back(index);
      }
    }
    open = std::move(still_open);
  }
  for (const std::size_t index : open) {
    answers[index] = default_answer(queries[index], ctx.game.legal_targets(queries[index]));
    ++ctx.stats.fallbacks;
  }
  std::vector<Answer> batch;
  batch.reserve(answers.size());
  for (std::optional<Answer>& answer : answers) {
    batch.push_back(*std::move(answer));
  }
  return batch;
}

} // namespace runner_detail

// Runs one match to completion. The recorder, when given, must have
// been built with match_trace_header() for this config so the trace
// snapshot matches the gateway it records.
inline MatchResult run_match(const MatchConfig& config, const Clock& clock, Backend& backend,
                             TraceRecorder* recorder = nullptr) {
  MatchResult result;
  if (!seat_models_valid(config)) {
    return result;
  }
  std::optional<WerewolfGame> game = WerewolfGame::create(config.game, config.master_seed);
  if (!game.has_value()) {
    return result;
  }

  // The match parameters land in the trace before any gateway record, so
  // the trace alone reconstructs the match (part 5's verify/spectator
  // consume this). The recorded roster is always fully resolved - one
  // entry per seat - so reconstruction never re-derives the uniform-vs-
  // mixed distinction. Written before the Scheduler exists: the
  // recorder's single-thread contract still belongs to this thread here.
  if (recorder != nullptr) {
    std::vector<std::string> roster;
    roster.reserve(config.game.player_count);
    for (PlayerId p = 0; p < config.game.player_count; ++p) {
      roster.push_back(seat_model(config, p));
    }
    recorder->record_annotation(std::string(kMatchMetaKeyV2),
                                encode_match_meta_v2(MatchMeta{
                                    config.game, config.fallback.max_attempts, std::move(roster)}));
  }

  runner_detail::OutcomeCollector collector;
  NullEventSink events;
  Scheduler gateway(
      config.gateway, clock, backend, events,
      [&collector](RequestOutcome outcome) { collector.deliver(std::move(outcome)); },
      /*metrics=*/nullptr, recorder);
  std::uint64_t next_request_id = 1;
  runner_detail::PhaseContext ctx{config,    clock,           *game,       gateway,
                                  collector, next_request_id, result.stats};

  while (!game->finished()) {
    // pending() is invalidated by step(); answers stay position-matched
    // to this copy for the whole retry loop.
    const std::vector<Query> queries = game->pending();
    const std::vector<Answer> batch = runner_detail::resolve_phase(ctx, queries);
    if (game->step(batch) != StepStatus::kOk) {
      // Unreachable if the parse/default legality contract holds; stop
      // rather than loop forever on a refused batch.
      break;
    }
  }

  gateway.shutdown();
  result.completed = game->finished();
  result.winner = game->winner();
  result.transcript = game->events();
  result.rounds = game->round();
  return result;
}

} // namespace replayarena::arena

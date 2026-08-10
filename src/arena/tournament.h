#pragma once

#include "arena/match_runner.h"
#include "arena/seeds.h"
#include "arena/transcript.h"
#include "arena/werewolf_game.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/trace_recorder.h"

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

namespace replayarena::arena {

// The tournament runner (issue #36, SPEC 5.1): N matches from one
// tournament seed, everything derived, nothing drawn fresh.
//
// Derivations (part of the determinism contract, like every named
// sub-seed): match i's master seed is sub_seed(tournament_seed,
// "match-<i>"), and its seat roster is the model list cycled to fill
// every seat and then Fisher-Yates shuffled on the
// sub_seed(tournament_seed, "seats-<i>") stream. Cycling before
// shuffling keeps model counts per match as even as the seat count
// allows; the per-match shuffle is what keeps any model from owning a
// seat (or a role bias) across the tournament.
//
// The planning functions are pure so tests pin exact seeds and rosters;
// run_tournament_match() is the only piece that touches the gateway,
// and the caller owns file I/O (streams in, results out) - the same
// split as the match runner itself.

struct TournamentConfig {
  std::vector<std::string> models; // at least one, all non-empty
  std::size_t match_count = 0;
  std::uint64_t seed = 0;
  GameConfig game;
  FallbackPolicy fallback;
  Clock::Duration query_timeout = std::chrono::seconds(60);
  Scheduler::Config gateway;
  std::string git_hash = "tournament";
};

inline bool tournament_config_valid(const TournamentConfig& config) {
  if (config.models.empty() || config.match_count == 0) {
    return false;
  }
  for (const std::string& model : config.models) {
    if (model.empty()) {
      return false;
    }
  }
  return true;
}

inline std::uint64_t tournament_match_seed(std::uint64_t tournament_seed, std::size_t match_index) {
  return sub_seed(tournament_seed, "match-" + std::to_string(match_index));
}

// The seat roster for match i: models cycled across the seats, then
// shuffled on the per-match seat stream.
inline std::vector<std::string> tournament_match_roster(const TournamentConfig& config,
                                                        std::size_t match_index) {
  std::vector<std::string> roster;
  roster.reserve(config.game.player_count);
  for (std::size_t seat = 0; seat < config.game.player_count; ++seat) {
    roster.push_back(config.models[seat % config.models.size()]);
  }
  SubSeededRng rng(config.seed, "seats-" + std::to_string(match_index));
  rng.shuffle(roster);
  return roster;
}

// The MatchConfig for match i - the single source for both running and
// reconstructing tournament matches.
inline MatchConfig tournament_match_config(const TournamentConfig& config,
                                           std::size_t match_index) {
  MatchConfig match;
  match.game = config.game;
  match.master_seed = tournament_match_seed(config.seed, match_index);
  match.seat_models = tournament_match_roster(config, match_index);
  match.fallback = config.fallback;
  match.query_timeout = config.query_timeout;
  match.gateway = config.gateway;
  return match;
}

struct TournamentMatchResult {
  std::string trace_name; // "match-<i>.trace", the caller's file name
  MatchResult result;
  std::string transcript_hash;
};

// Runs match i, recording to the given stream. The recorder is built
// here so the header always matches the derived config.
inline TournamentMatchResult run_tournament_match(const TournamentConfig& config,
                                                  std::size_t match_index, const Clock& clock,
                                                  Backend& backend, std::ostream& trace_out) {
  const MatchConfig match = tournament_match_config(config, match_index);
  TraceRecorder recorder(trace_out, match_trace_header(match, config.git_hash));
  TournamentMatchResult out;
  out.trace_name = "match-" + std::to_string(match_index) + ".trace";
  out.result = run_match(match, clock, backend, &recorder);
  if (out.result.completed) {
    out.transcript_hash = transcript_sha256(out.result.transcript);
  }
  return out;
}

// The index file: a deterministic, greppable summary of what the
// tournament directory holds. One header block, one line per match.
// Lines are data for humans and the browser (issue #37); the
// leaderboard (PR 4) re-derives everything from the traces themselves,
// because only verified traces count.
inline std::string render_tournament_index(const TournamentConfig& config,
                                           const std::vector<TournamentMatchResult>& matches) {
  std::string out = "replayarena tournament index v1\n";
  out += "seed=" + std::to_string(config.seed) + "\n";
  out += "players=" + std::to_string(config.game.player_count) + "\n";
  std::string models;
  for (std::size_t i = 0; i < config.models.size(); ++i) {
    models += (i == 0 ? "" : ",") + config.models[i];
  }
  out += "models=" + models + "\n";
  out += "matches=" + std::to_string(matches.size()) + "\n";
  for (const TournamentMatchResult& match : matches) {
    out += match.trace_name;
    if (!match.result.completed) {
      out += " INCOMPLETE\n";
      continue;
    }
    out += " winner=";
    out += match.result.winner == Team::kVillage ? "village" : "werewolves";
    out += " rounds=" + std::to_string(match.result.rounds);
    out += " sha256=" + match.transcript_hash + "\n";
  }
  return out;
}

} // namespace replayarena::arena

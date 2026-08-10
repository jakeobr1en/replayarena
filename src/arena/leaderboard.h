#pragma once

#include "arena/game_events.h"
#include "arena/match_replay.h"
#include "arena/roles.h"
#include "gateway/json_lite.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace replayarena::arena {

// Leaderboard aggregation (issue #36, SPEC 5.1). The rule the whole
// feature exists for: only traces that VERIFY are counted. A trace that
// fails verification - or that carries no seat roster (v1 metadata), so
// its outcomes cannot be attributed to models - is excluded and reported
// by name with its reason, never silently counted.
//
// The unit of tally is a SEAT, not a match: a model may occupy several
// seats in one match, and each seat either won (its team won) or lost.
// Werewolf is asymmetric, so seats are tallied per side (werewolf vs
// village-aligned, the seer counting as village) and never blended into
// one rate by the aggregation itself. Plain counting on purpose - no
// Elo-style rating (SPEC 5.1's documented decision).
//
// Output determinism (the section 6 rules applied to leaderboard bytes):
// entries sort by overall win rate descending, compared by integer
// cross-multiplication (wins_a * seats_b vs wins_b * seats_a - no float
// ever participates in ordering), ties broken by model name; exclusions
// sort by trace name. Percentages in the text table are integer
// arithmetic (one decimal, half-up), so the bytes are identical on
// every platform.

struct ModelTally {
  std::size_t wolf_seats = 0;
  std::size_t wolf_wins = 0;
  std::size_t village_seats = 0;
  std::size_t village_wins = 0;
  friend bool operator==(const ModelTally&, const ModelTally&) = default;

  [[nodiscard]] std::size_t seats() const { return wolf_seats + village_seats; }
  [[nodiscard]] std::size_t wins() const { return wolf_wins + village_wins; }
};

struct LeaderboardEntry {
  std::string model;
  ModelTally tally;
  friend bool operator==(const LeaderboardEntry&, const LeaderboardEntry&) = default;
};

struct ExcludedTrace {
  std::string name;
  std::string reason;
  friend bool operator==(const ExcludedTrace&, const ExcludedTrace&) = default;
};

struct Leaderboard {
  std::vector<LeaderboardEntry> entries; // sorted: rate desc, then name
  std::vector<ExcludedTrace> excluded;   // sorted by trace name
  std::size_t matches_counted = 0;
};

namespace leaderboard_detail {

// rate(a) > rate(b) without floats: a.wins/a.seats vs b.wins/b.seats
// cross-multiplied. Zero-seat entries sort last (rate treated as -1).
inline bool rate_greater(const ModelTally& a, const ModelTally& b) {
  if (a.seats() == 0 || b.seats() == 0) {
    return a.seats() != 0; // only a has a rate -> a first; both zero -> equal
  }
  const std::uint64_t lhs = static_cast<std::uint64_t>(a.wins()) * b.seats();
  const std::uint64_t rhs = static_cast<std::uint64_t>(b.wins()) * a.seats();
  return lhs > rhs;
}

inline bool rate_equal(const ModelTally& a, const ModelTally& b) {
  return !rate_greater(a, b) && !rate_greater(b, a);
}

// "wins/seats (pp.p%)" with integer half-up rounding to one decimal;
// "0/0 (-)" when the model never sat on that side.
inline std::string fraction_cell(std::size_t wins, std::size_t seats) {
  std::string out = std::to_string(wins) + "/" + std::to_string(seats);
  if (seats == 0) {
    return out + " (-)";
  }
  const std::size_t permille = (wins * 1000 + seats / 2) / seats;
  out += " (" + std::to_string(permille / 10) + "." + std::to_string(permille % 10) + "%)";
  return out;
}

} // namespace leaderboard_detail

// Tallies one verified match into the per-model map. Precondition (the
// caller is build_leaderboard, which enforces it): the replay verdict
// was kClean and the meta roster is present.
inline void tally_match(std::map<std::string, ModelTally>& tallies,
                        const MatchReplayResult& match) {
  const std::vector<std::string>& roster = match.meta->seat_models;
  const std::vector<Role>& roles = std::get<RolesAssigned>(match.transcript.front()).roles;
  for (std::size_t seat = 0; seat < roster.size(); ++seat) {
    ModelTally& tally = tallies[roster[seat]];
    const bool is_wolf = roles[seat] == Role::kWerewolf;
    const bool won = match.winner == (is_wolf ? Team::kWerewolves : Team::kVillage);
    if (is_wolf) {
      ++tally.wolf_seats;
      tally.wolf_wins += won ? 1 : 0;
    } else {
      ++tally.village_seats;
      tally.village_wins += won ? 1 : 0;
    }
  }
}

// Builds the leaderboard from named trace byte strings. Each trace is
// verified via replay_match; failures and rosterless (v1) traces are
// excluded with a reason. Input order does not matter: every output
// vector is sorted.
inline Leaderboard
build_leaderboard(const std::vector<std::pair<std::string, std::string>>& traces) {
  using namespace leaderboard_detail;
  Leaderboard board;
  std::map<std::string, ModelTally> tallies;
  for (const auto& [name, bytes] : traces) {
    const MatchReplayResult match = replay_match(bytes);
    if (match.verdict != MatchReplayVerdict::kClean) {
      const char* kind = match.verdict == MatchReplayVerdict::kCorrupt ? "corrupt" : "divergence";
      board.excluded.push_back(
          {name, std::string(kind) + ": " + (match.detail.empty() ? "unknown" : match.detail)});
      continue;
    }
    if (match.meta->seat_models.empty()) {
      board.excluded.push_back({name, "no seat roster (v1 metadata): outcomes cannot be "
                                      "attributed to models"});
      continue;
    }
    tally_match(tallies, match);
    ++board.matches_counted;
  }
  for (auto& [model, tally] : tallies) {
    board.entries.push_back({model, tally});
  }
  std::sort(board.entries.begin(), board.entries.end(),
            [](const LeaderboardEntry& a, const LeaderboardEntry& b) {
              if (!rate_equal(a.tally, b.tally)) {
                return rate_greater(a.tally, b.tally);
              }
              return a.model < b.model;
            });
  std::sort(board.excluded.begin(), board.excluded.end(),
            [](const ExcludedTrace& a, const ExcludedTrace& b) { return a.name < b.name; });
  return board;
}

// The text table: deterministic bytes, integer-arithmetic percentages.
inline std::string render_leaderboard_text(const Leaderboard& board) {
  using namespace leaderboard_detail;
  std::string out = "replayarena leaderboard: " + std::to_string(board.matches_counted) +
                    " verified matches, " + std::to_string(board.excluded.size()) +
                    " traces excluded\n";
  for (const LeaderboardEntry& entry : board.entries) {
    out += entry.model + ": overall " + fraction_cell(entry.tally.wins(), entry.tally.seats()) +
           ", werewolf " + fraction_cell(entry.tally.wolf_wins, entry.tally.wolf_seats) +
           ", village " + fraction_cell(entry.tally.village_wins, entry.tally.village_seats) + "\n";
  }
  for (const ExcludedTrace& excluded : board.excluded) {
    out += "excluded " + excluded.name + ": " + excluded.reason + "\n";
  }
  return out;
}

// leaderboard.json: raw counts only (consumers derive their own rates),
// hand-emitted because the SPEC 7 dependency bar has not moved.
inline std::string render_leaderboard_json(const Leaderboard& board) {
  std::string out =
      "{\"matches_counted\":" + std::to_string(board.matches_counted) + ",\"models\":[";
  for (std::size_t i = 0; i < board.entries.size(); ++i) {
    const LeaderboardEntry& entry = board.entries[i];
    out += i == 0 ? "" : ",";
    out += "{\"model\":";
    json::append_string_literal(out, entry.model);
    out += ",\"wolf_seats\":" + std::to_string(entry.tally.wolf_seats) +
           ",\"wolf_wins\":" + std::to_string(entry.tally.wolf_wins) +
           ",\"village_seats\":" + std::to_string(entry.tally.village_seats) +
           ",\"village_wins\":" + std::to_string(entry.tally.village_wins) + "}";
  }
  out += "],\"excluded\":[";
  for (std::size_t i = 0; i < board.excluded.size(); ++i) {
    out += i == 0 ? "" : ",";
    out += "{\"trace\":";
    json::append_string_literal(out, board.excluded[i].name);
    out += ",\"reason\":";
    json::append_string_literal(out, board.excluded[i].reason);
    out += "}";
  }
  out += "]}";
  return out;
}

} // namespace replayarena::arena

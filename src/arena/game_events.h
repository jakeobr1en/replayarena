#pragma once

#include "arena/roles.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace replayarena::arena {

// Player identity: index into the match's player list, stable for the
// whole match. Names and gateway client ids map onto this elsewhere.
using PlayerId = std::size_t;

enum class Team : std::uint8_t {
  kVillage = 0,
  kWerewolves = 1,
};

// The game-event stream (issue #5): the match transcript is this list,
// in order. Equality is defaulted on every payload on purpose - replay
// verification compares event streams record by record, exactly like
// scheduler events (issue #4), so equality is load-bearing, not
// convenience. Events that reveal hidden information (roles, wolf votes,
// seer results) are still recorded: the trace is omniscient and the
// spectator (part 5) filters what non-omniscient viewers see.

struct RolesAssigned {
  std::vector<Role> roles; // roles[p] is player p's role
  friend bool operator==(const RolesAssigned&, const RolesAssigned&) = default;
};

struct NightBegan {
  std::size_t round = 0; // 1-based night/day cycle
  friend bool operator==(const NightBegan&, const NightBegan&) = default;
};

// One werewolf's kill vote (hidden from non-omniscient viewers).
struct WolfVoteCast {
  PlayerId wolf = 0;
  PlayerId target = 0;
  friend bool operator==(const WolfVoteCast&, const WolfVoteCast&) = default;
};

// The seer's night inspection and its true verdict (hidden).
struct SeerInspected {
  PlayerId seer = 0;
  PlayerId target = 0;
  bool is_werewolf = false;
  friend bool operator==(const SeerInspected&, const SeerInspected&) = default;
};

enum class DeathCause : std::uint8_t {
  kWolfKill = 0,
  kLynch = 1,
};

struct PlayerDied {
  PlayerId player = 0;
  DeathCause cause = DeathCause::kWolfKill;
  std::size_t round = 0;
  // True when a plurality tie was broken from the tie-break seed stream:
  // visible in the transcript so an audited match shows where seeded
  // randomness participated.
  bool tie_broken = false;
  friend bool operator==(const PlayerDied&, const PlayerDied&) = default;
};

struct DayBegan {
  std::size_t round = 0;
  friend bool operator==(const DayBegan&, const DayBegan&) = default;
};

// Free text from an agent, recorded verbatim. The machine never
// interprets statement content; it only schedules who speaks when.
struct StatementMade {
  PlayerId player = 0;
  std::string text;
  friend bool operator==(const StatementMade&, const StatementMade&) = default;
};

struct VoteCast {
  PlayerId voter = 0;
  PlayerId target = 0;
  friend bool operator==(const VoteCast&, const VoteCast&) = default;
};

struct MatchEnded {
  Team winner = Team::kVillage;
  std::size_t round = 0;
  friend bool operator==(const MatchEnded&, const MatchEnded&) = default;
};

using GameEvent = std::variant<RolesAssigned, NightBegan, WolfVoteCast, SeerInspected, PlayerDied,
                               DayBegan, StatementMade, VoteCast, MatchEnded>;

} // namespace replayarena::arena

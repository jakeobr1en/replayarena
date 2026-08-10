#pragma once

#include "arena/seeds.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace replayarena::arena {

// Werewolf roles v1 (issue #5, SPEC section 5): werewolves, villagers,
// one seer. The numeric values are fixed on purpose - roles land in match
// transcripts and traces, so they are format, not implementation detail.
enum class Role : std::uint8_t {
  kVillager = 0,
  kWerewolf = 1,
  kSeer = 2,
};

// Below this the game degenerates (a lone wolf plus seer can be solved
// by elimination on day one).
constexpr inline std::size_t kMinPlayers = 5;

struct RoleCounts {
  std::size_t werewolves = 0;
  std::size_t seers = 0;
  std::size_t villagers = 0;

  friend bool operator==(const RoleCounts&, const RoleCounts&) = default;
};

// Composition policy: one werewolf per full group of 4 players (N/4
// rounded down; >= 1 always holds since N >= 5), exactly one seer, the
// rest villagers. 5-7 players -> 1 wolf, 8-11 -> 2, 12-15 -> 3. A pure
// function of N so two runs of the same match can never disagree about
// the deck. nullopt below kMinPlayers.
inline std::optional<RoleCounts> role_counts(std::size_t player_count) {
  if (player_count < kMinPlayers) {
    return std::nullopt;
  }
  RoleCounts counts;
  counts.werewolves = player_count / 4;
  counts.seers = 1;
  counts.villagers = player_count - counts.werewolves - counts.seers;
  return counts;
}

// Deck order before the shuffle: wolves, then the seer, then villagers.
// The assignment for player i is deck[i] after a Fisher-Yates shuffle on
// the "role-assignment" sub-seed stream, so it is a pure function of
// (master seed, player count) on every platform. nullopt below
// kMinPlayers.
inline std::optional<std::vector<Role>> assign_roles(std::uint64_t master_seed,
                                                     std::size_t player_count) {
  const std::optional<RoleCounts> counts = role_counts(player_count);
  if (!counts.has_value()) {
    return std::nullopt;
  }
  std::vector<Role> deck;
  deck.reserve(player_count);
  deck.insert(deck.end(), counts->werewolves, Role::kWerewolf);
  deck.insert(deck.end(), counts->seers, Role::kSeer);
  deck.insert(deck.end(), counts->villagers, Role::kVillager);
  SubSeededRng rng(master_seed, "role-assignment");
  rng.shuffle(deck);
  return deck;
}

} // namespace replayarena::arena

#include "arena/roles.h"

#include <algorithm>
#include <cstddef>
#include <gtest/gtest.h>
#include <optional>
#include <vector>

// Role composition and seeded assignment (issue #5). The pinned
// assignments were recorded on macOS/arm64; CI re-asserts them on
// Linux/x86-64, making platform-dependent shuffling a build failure.
namespace replayarena::arena {
namespace {

constexpr auto W = Role::kWerewolf;
constexpr auto S = Role::kSeer;
constexpr auto V = Role::kVillager;

TEST(RoleCountsPolicy, RejectsBelowMinimum) {
  EXPECT_EQ(role_counts(0), std::nullopt);
  EXPECT_EQ(role_counts(4), std::nullopt);
  EXPECT_TRUE(role_counts(kMinPlayers).has_value());
}

TEST(RoleCountsPolicy, CompositionIsExact) {
  EXPECT_EQ(role_counts(5), (RoleCounts{1, 1, 3}));
  EXPECT_EQ(role_counts(6), (RoleCounts{1, 1, 4}));
  EXPECT_EQ(role_counts(7), (RoleCounts{1, 1, 5}));
  EXPECT_EQ(role_counts(8), (RoleCounts{2, 1, 5}));
  EXPECT_EQ(role_counts(11), (RoleCounts{2, 1, 8}));
  EXPECT_EQ(role_counts(12), (RoleCounts{3, 1, 8}));
}

TEST(RoleCountsPolicy, CountsAlwaysSumToPlayerCount) {
  for (std::size_t n = kMinPlayers; n <= 32; ++n) {
    const std::optional<RoleCounts> counts = role_counts(n);
    ASSERT_TRUE(counts.has_value());
    EXPECT_EQ(counts->werewolves + counts->seers + counts->villagers, n);
    EXPECT_GE(counts->werewolves, 1u);
    EXPECT_EQ(counts->seers, 1u);
    // The village must outnumber the wolves at the start or the game is
    // over before it begins.
    EXPECT_GT(counts->seers + counts->villagers, counts->werewolves);
  }
}

TEST(AssignRoles, RejectsBelowMinimum) {
  EXPECT_EQ(assign_roles(1, 4), std::nullopt);
}

TEST(AssignRoles, AssignmentsArePinnedExactly) {
  EXPECT_EQ(assign_roles(0xDEADBEEF, 5), (std::vector<Role>{W, S, V, V, V}));
  EXPECT_EQ(assign_roles(0xDEADBEEF, 8), (std::vector<Role>{V, V, V, W, V, S, W, V}));
  EXPECT_EQ(assign_roles(0xDEADBEEF, 12), (std::vector<Role>{V, W, V, S, W, V, V, V, V, V, W, V}));
  EXPECT_EQ(assign_roles(0xCAFE, 5), (std::vector<Role>{W, S, V, V, V}));
}

TEST(AssignRoles, SameSeedIsIdenticalAcrossCalls) {
  for (std::size_t n = kMinPlayers; n <= 16; ++n) {
    EXPECT_EQ(assign_roles(31337, n), assign_roles(31337, n)) << "n=" << n;
  }
}

TEST(AssignRoles, AssignmentMatchesThePolicyCounts) {
  for (std::size_t n = kMinPlayers; n <= 24; ++n) {
    const auto roles = assign_roles(7, n);
    ASSERT_TRUE(roles.has_value());
    ASSERT_EQ(roles->size(), n);
    const RoleCounts expected = *role_counts(n);
    const auto count_of = [&roles](Role role) {
      return static_cast<std::size_t>(std::count(roles->begin(), roles->end(), role));
    };
    EXPECT_EQ(count_of(Role::kWerewolf), expected.werewolves);
    EXPECT_EQ(count_of(Role::kSeer), expected.seers);
    EXPECT_EQ(count_of(Role::kVillager), expected.villagers);
  }
}

// The acceptance-criteria sanity check (different seeds -> different
// games), scoped honestly: across a handful of seeds at N=8 the
// assignments should not all be identical. Not statistics.
TEST(AssignRoles, DifferentSeedsProduceDifferentAssignments) {
  const auto baseline = assign_roles(1, 8);
  bool any_differ = false;
  for (std::uint64_t seed = 2; seed <= 6; ++seed) {
    if (assign_roles(seed, 8) != baseline) {
      any_differ = true;
    }
  }
  EXPECT_TRUE(any_differ);
}

} // namespace
} // namespace replayarena::arena

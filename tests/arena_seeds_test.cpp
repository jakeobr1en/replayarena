#include "arena/seeds.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <set>
#include <vector>

// Seed derivation and portable randomness (issue #5, SPEC section 6).
// Exact values are pinned on purpose: they were recorded on macOS/arm64
// and CI asserts them on Linux/x86-64 under GCC and Clang, so any
// platform- or implementation-dependence in the derivation or the draw
// path is a build failure, not a silent replay divergence later. The
// sub_seed values were additionally cross-checked against an independent
// SHA-256 implementation.
namespace replayarena::arena {
namespace {

TEST(SubSeed, DerivationIsPinnedExactly) {
  EXPECT_EQ(sub_seed(0, "roles"), 0xb8d4cfaf52137c64ULL);
  EXPECT_EQ(sub_seed(1, "roles"), 0x5b03e9163e4dc1b5ULL);
  EXPECT_EQ(sub_seed(0, "role"), 0x077046fdb9ab7eb4ULL);
  EXPECT_EQ(sub_seed(0, ""), 0x7a0b81a1f57055afULL);
  EXPECT_EQ(sub_seed(0xDEADBEEF, "role-assignment"), 0xfc633e0b66d5d30aULL);
}

TEST(SubSeed, MasterAndNameBothParticipate) {
  EXPECT_NE(sub_seed(0, "roles"), sub_seed(1, "roles"));
  EXPECT_NE(sub_seed(0, "roles"), sub_seed(0, "votes"));
  // A name that is a prefix of another must still be a distinct stream.
  EXPECT_NE(sub_seed(0, "role"), sub_seed(0, "roles"));
}

TEST(SubSeededRng, RawDrawsArePinnedExactly) {
  SubSeededRng rng(42, "stream");
  EXPECT_EQ(rng.next(), 0x4aad51574c7372e1ULL);
  EXPECT_EQ(rng.next(), 0xf3cfd194d626cd8dULL);
  EXPECT_EQ(rng.next(), 0x1341ca668dd4fcd7ULL);
}

TEST(SubSeededRng, BoundedDrawsArePinnedExactly) {
  SubSeededRng rng(42, "stream");
  const std::vector<std::uint64_t> expected{3, 1, 5, 4, 5, 5, 0, 0};
  std::vector<std::uint64_t> actual;
  actual.reserve(expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    actual.push_back(rng.below(6));
  }
  EXPECT_EQ(actual, expected);
}

TEST(SubSeededRng, BoundedDrawsRespectTheBound) {
  SubSeededRng rng(7, "bounds");
  for (int i = 0; i < 1000; ++i) {
    EXPECT_LT(rng.below(3), 3u);
  }
}

TEST(SubSeededRng, DegenerateBoundIsZeroWithoutConsumingADraw) {
  SubSeededRng with_degenerate(42, "stream");
  EXPECT_EQ(with_degenerate.below(1), 0u);
  EXPECT_EQ(with_degenerate.below(0), 0u);
  // The stream is exactly where an untouched stream is.
  SubSeededRng untouched(42, "stream");
  EXPECT_EQ(with_degenerate.next(), untouched.next());
}

TEST(SubSeededRng, ShuffleIsPinnedExactly) {
  SubSeededRng rng(7, "shuffle");
  std::vector<int> items{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  rng.shuffle(items);
  EXPECT_EQ(items, (std::vector<int>{2, 9, 7, 4, 3, 5, 6, 8, 0, 1}));
}

TEST(SubSeededRng, ShuffleIsAPermutation) {
  SubSeededRng rng(99, "perm");
  std::vector<int> items(50);
  for (std::size_t i = 0; i < items.size(); ++i) {
    items[i] = static_cast<int>(i);
  }
  rng.shuffle(items);
  std::vector<int> sorted = items;
  std::sort(sorted.begin(), sorted.end());
  for (std::size_t i = 0; i < sorted.size(); ++i) {
    EXPECT_EQ(sorted[i], static_cast<int>(i));
  }
}

TEST(SubSeededRng, SameSeedSameStreamDifferentSeedDifferentStream) {
  SubSeededRng first(5, "s");
  SubSeededRng second(5, "s");
  for (int i = 0; i < 16; ++i) {
    EXPECT_EQ(first.next(), second.next());
  }
  // Sanity, not statistics: 16 draws from different masters should not
  // all collide.
  SubSeededRng third(6, "s");
  SubSeededRng fourth(5, "s");
  int differing = 0;
  for (int i = 0; i < 16; ++i) {
    if (third.next() != fourth.next()) {
      ++differing;
    }
  }
  EXPECT_GT(differing, 0);
}

TEST(SubSeededRng, DistinctNamesAreDistinctStreams) {
  SubSeededRng votes(5, "votes");
  SubSeededRng order(5, "speaking-order");
  std::set<std::uint64_t> first_draws{votes.next(), order.next()};
  EXPECT_EQ(first_draws.size(), 2u);
}

} // namespace
} // namespace replayarena::arena

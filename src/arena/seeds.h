#pragma once

#include "gateway/sha256.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace replayarena::arena {

// Seed derivation and portable randomness for the arena (issue #5,
// SPEC.md section 6): every match runs from one 64-bit master seed, and
// all randomness - role assignment, speaking order, tie-breaks - derives
// from named sub-seeds of it. No component reads entropy.
//
// Derivation scheme (part of the determinism contract, never change it
// silently): sub_seed(master, name) is the first 8 bytes of
// SHA-256(LE64(master) || name), assembled little-endian. SHA-256 is
// already in-tree, mixes far better than ad-hoc XOR schemes, and makes
// distinct names statistically independent streams; the name is appended
// raw because the fixed-width seed prefix already delimits it.
//
// Portability rule (the reason this file exists instead of <random> use
// at call sites): std::mt19937_64's output sequence is pinned by the
// standard, but std::uniform_int_distribution and std::shuffle are
// implementation-defined - libstdc++ and libc++ produce different values
// from the same engine. Any of them in replayable code would make role
// assignment differ by platform and break cross-platform replay (the
// committed-fixture lesson from issue #4). So bounded draws and shuffles
// are hand-rolled here, exactly once, from raw engine output.

inline std::uint64_t sub_seed(std::uint64_t master_seed, std::string_view name) {
  std::string bytes;
  bytes.reserve(8 + name.size());
  for (int shift = 0; shift < 64; shift += 8) {
    bytes.push_back(static_cast<char>((master_seed >> shift) & 0xffU));
  }
  bytes.append(name);
  const std::array<unsigned char, 32> digest = sha256_digest(bytes);
  std::uint64_t seed = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    seed |= static_cast<std::uint64_t>(digest[i]) << (8 * i);
  }
  return seed;
}

// A named random stream: mt19937_64 seeded with sub_seed(master, name).
// Draws are pure functions of (master seed, name, draw index) on every
// platform.
class SubSeededRng {
 public:
  SubSeededRng(std::uint64_t master_seed, std::string_view name)
      : engine_(sub_seed(master_seed, name)) {}

  // Raw 64-bit engine output (specified exactly by the standard).
  std::uint64_t next() { return engine_(); }

  // Uniform in [0, bound), bound >= 1, via rejection sampling: draws in
  // the partial range at the top of 2^64 are rejected so every value is
  // exactly equally likely, and the accepted-draw sequence is portable.
  std::uint64_t below(std::uint64_t bound) {
    if (bound <= 1) {
      return 0; // no draw consumed: a forced outcome needs no randomness
    }
    // 2^64 - rem is the largest multiple of bound; rem == (2^64 mod bound).
    const std::uint64_t rem = (std::numeric_limits<std::uint64_t>::max() % bound + 1) % bound;
    for (;;) {
      const std::uint64_t draw = engine_();
      if (rem == 0 || draw < std::uint64_t{0} - rem) {
        return draw % bound;
      }
    }
  }

  // Fisher-Yates from the top, one below() per step. The permutation is
  // a pure function of the stream state; never replace with std::shuffle
  // (implementation-defined, see header comment).
  template <typename T>
  void shuffle(std::vector<T>& items) {
    for (std::size_t i = items.size(); i > 1; --i) {
      const std::uint64_t j = below(i);
      std::swap(items[i - 1], items[static_cast<std::size_t>(j)]);
    }
  }

 private:
  std::mt19937_64 engine_;
};

} // namespace replayarena::arena

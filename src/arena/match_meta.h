#pragma once

#include "arena/werewolf_game.h"
#include "gateway/trace.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replayarena::arena {

// The arena's trace annotation (issue #5 part 5a; roster added for
// issue #36): the match parameters a reconstruction needs beyond the
// trace header's seed and gateway config. Recorded once by run_match,
// immediately after the header. The key names the schema; a new schema
// is a new key, never a silent change to an existing one - annotation
// values are format, the same contract as the trace record kinds.
//
// v1 (arena-werewolf-match-v1): player_count, discussion_rounds,
// max_attempts. Still decoded (the committed demo trace is v1); its
// seat roster is unknown, so reconstruction skips the model check.
// v2 (arena-werewolf-match-v2): v1 fields plus the per-seat model
// roster, exactly player_count entries. What run_match writes now;
// reconstruction checks every recorded arrival's model against it.
//
// Deliberately minimal beyond that: the master seed is the trace
// header's seed and per-request deadlines are in the recorded arrivals,
// so duplicating either here would create two sources of truth.

constexpr inline std::string_view kMatchMetaKeyV1 = "arena-werewolf-match-v1";
constexpr inline std::string_view kMatchMetaKeyV2 = "arena-werewolf-match-v2";

struct MatchMeta {
  GameConfig game;
  std::size_t max_attempts = 0;
  // Exactly game.player_count entries for v2 metadata; empty for v1,
  // meaning the roster was not recorded and cannot be checked.
  std::vector<std::string> seat_models;
  friend bool operator==(const MatchMeta&, const MatchMeta&) = default;
};

inline std::string encode_match_meta_v1(const MatchMeta& meta) {
  ByteWriter w;
  w.u64(meta.game.player_count);
  w.u64(meta.game.discussion_rounds);
  w.u64(meta.max_attempts);
  return std::move(w).take();
}

inline std::string encode_match_meta_v2(const MatchMeta& meta) {
  ByteWriter w;
  w.u64(meta.game.player_count);
  w.u64(meta.game.discussion_rounds);
  w.u64(meta.max_attempts);
  w.u64(meta.seat_models.size());
  for (const std::string& model : meta.seat_models) {
    w.str(model);
  }
  return std::move(w).take();
}

// nullopt on truncated or oversized value bytes: a meta annotation that
// does not parse exactly is a broken trace, never a guess (the json_lite
// rule applied to our own bytes).
inline std::optional<MatchMeta> decode_match_meta_v1(std::string_view value) {
  ByteReader r(value);
  MatchMeta meta;
  meta.game.player_count = static_cast<std::size_t>(r.u64());
  meta.game.discussion_rounds = static_cast<std::size_t>(r.u64());
  meta.max_attempts = static_cast<std::size_t>(r.u64());
  if (r.failed() || !r.at_end()) {
    return std::nullopt;
  }
  return meta;
}

// v2 additionally requires the roster to hold exactly player_count
// entries: a roster that disagrees with the player count is a broken
// trace, not a partial answer.
inline std::optional<MatchMeta> decode_match_meta_v2(std::string_view value) {
  ByteReader r(value);
  MatchMeta meta;
  meta.game.player_count = static_cast<std::size_t>(r.u64());
  meta.game.discussion_rounds = static_cast<std::size_t>(r.u64());
  meta.max_attempts = static_cast<std::size_t>(r.u64());
  const std::uint64_t count = r.u64();
  for (std::uint64_t i = 0; i < count && !r.failed(); ++i) {
    meta.seat_models.push_back(r.str());
  }
  if (r.failed() || !r.at_end() || meta.seat_models.size() != meta.game.player_count) {
    return std::nullopt;
  }
  return meta;
}

} // namespace replayarena::arena

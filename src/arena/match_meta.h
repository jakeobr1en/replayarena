#pragma once

#include "arena/werewolf_game.h"
#include "gateway/trace.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace replayarena::arena {

// The arena's trace annotation (issue #5 part 5): the match parameters a
// reconstruction needs beyond the trace header's seed and gateway config.
// Recorded once by run_match, immediately after the header, under
// kMatchMetaKey. The key names the schema; a new schema is a new key,
// never a silent change to this one - annotation values are format, the
// same contract as the trace record kinds.
//
// Deliberately minimal: player_count and discussion_rounds rebuild the
// game, max_attempts rebuilds the retry loop. The model string, sampling
// params, and per-request deadlines are already in the recorded arrivals,
// and the master seed is the trace header's seed, so duplicating any of
// them here would create two sources of truth.

constexpr inline std::string_view kMatchMetaKey = "arena-werewolf-match-v1";

struct MatchMeta {
  GameConfig game;
  std::size_t max_attempts = 0;
  friend bool operator==(const MatchMeta&, const MatchMeta&) = default;
};

inline std::string encode_match_meta(const MatchMeta& meta) {
  ByteWriter w;
  w.u64(meta.game.player_count);
  w.u64(meta.game.discussion_rounds);
  w.u64(meta.max_attempts);
  return std::move(w).take();
}

// nullopt on truncated or oversized value bytes: a meta annotation that
// does not parse exactly is a broken trace, never a guess (the json_lite
// rule applied to our own bytes).
inline std::optional<MatchMeta> decode_match_meta(std::string_view value) {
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

} // namespace replayarena::arena

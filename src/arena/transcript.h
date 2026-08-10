#pragma once

#include "arena/game_events.h"
#include "gateway/sha256.h"
#include "gateway/trace.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace replayarena::arena {

// Canonical transcript encoding (issue #5 part 5b). The transcript hash
// `verify` prints is SHA-256 over these bytes, so the encoding is format:
// little-endian fixed-width integers via the trace ByteWriter, fixed
// event tags decoupled from std::variant order, length-prefixed strings.
// Identical transcripts hash identically on every platform; the pinned
// hash in the tests is the cross-platform check (the committed-fixture
// pattern).

// Fixed on-disk event tags: part of the format contract, never renumbered.
constexpr inline std::uint8_t kGameEventRolesAssigned = 1;
constexpr inline std::uint8_t kGameEventNightBegan = 2;
constexpr inline std::uint8_t kGameEventWolfVoteCast = 3;
constexpr inline std::uint8_t kGameEventSeerInspected = 4;
constexpr inline std::uint8_t kGameEventPlayerDied = 5;
constexpr inline std::uint8_t kGameEventDayBegan = 6;
constexpr inline std::uint8_t kGameEventStatementMade = 7;
constexpr inline std::uint8_t kGameEventVoteCast = 8;
constexpr inline std::uint8_t kGameEventMatchEnded = 9;

inline void encode_game_event(ByteWriter& w, const GameEvent& event) {
  std::visit(
      [&w](const auto& payload) {
        using P = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<P, RolesAssigned>) {
          w.u8(kGameEventRolesAssigned);
          w.u64(payload.roles.size());
          for (const Role role : payload.roles) {
            w.u8(static_cast<std::uint8_t>(role));
          }
        } else if constexpr (std::is_same_v<P, NightBegan>) {
          w.u8(kGameEventNightBegan);
          w.u64(payload.round);
        } else if constexpr (std::is_same_v<P, WolfVoteCast>) {
          w.u8(kGameEventWolfVoteCast);
          w.u64(payload.wolf);
          w.u64(payload.target);
        } else if constexpr (std::is_same_v<P, SeerInspected>) {
          w.u8(kGameEventSeerInspected);
          w.u64(payload.seer);
          w.u64(payload.target);
          w.u8(payload.is_werewolf ? 1 : 0);
        } else if constexpr (std::is_same_v<P, PlayerDied>) {
          w.u8(kGameEventPlayerDied);
          w.u64(payload.player);
          w.u8(static_cast<std::uint8_t>(payload.cause));
          w.u64(payload.round);
          w.u8(payload.tie_broken ? 1 : 0);
        } else if constexpr (std::is_same_v<P, DayBegan>) {
          w.u8(kGameEventDayBegan);
          w.u64(payload.round);
        } else if constexpr (std::is_same_v<P, StatementMade>) {
          w.u8(kGameEventStatementMade);
          w.u64(payload.player);
          w.str(payload.text);
        } else if constexpr (std::is_same_v<P, VoteCast>) {
          w.u8(kGameEventVoteCast);
          w.u64(payload.voter);
          w.u64(payload.target);
        } else {
          static_assert(std::is_same_v<P, MatchEnded>);
          w.u8(kGameEventMatchEnded);
          w.u8(static_cast<std::uint8_t>(payload.winner));
          w.u64(payload.round);
        }
      },
      event);
}

inline std::string encode_transcript(const std::vector<GameEvent>& events) {
  ByteWriter w;
  w.u64(events.size());
  for (const GameEvent& event : events) {
    encode_game_event(w, event);
  }
  return std::move(w).take();
}

// The match's content fingerprint: what `verify` prints, what a
// leaderboard entry would carry next to its trace.
inline std::string transcript_sha256(const std::vector<GameEvent>& events) {
  return sha256_hex(encode_transcript(events));
}

} // namespace replayarena::arena

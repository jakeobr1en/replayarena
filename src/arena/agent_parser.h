#pragma once

#include "arena/game_events.h"
#include "arena/werewolf_game.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace replayarena::arena {

// Response parsing and the malformed-output fallback policy (issue #5
// part 3). The contract with the game: by the time an answer reaches
// WerewolfGame::step() it must be legal, and this layer is where model
// text either becomes a legal answer or gets rejected with a reason.
// Parsing is a pure function of (query, player count, legal targets,
// reply bytes) - no state, no entropy - so a replayed match makes the
// identical accept/reject decisions the recorded match made.
//
// Target-query rule: a reply is valid iff it names exactly one DISTINCT
// player, matched case-insensitively as a whole word anywhere in the
// text, and that player is a legal target. Naming several players is
// malformed rather than "first mentioned wins": model output is
// adversarial-ish free text (day statements quote other agents
// verbatim), and guessing which of two names was meant would turn
// injection-shaped replies into legal votes. Only canonical names match
// ("player3"; "player03" and bare "3" do not) - the retry prompt tells
// the model the exact strings to use.

enum class ParseError : std::uint8_t {
  kNone = 0,
  kEmptyStatement = 1,       // statement reply is empty after trimming
  kNoPlayerNamed = 2,        // target reply names no player
  kMultiplePlayersNamed = 3, // target reply names more than one player
  kIllegalTarget = 4,        // named player is not a legal target
};

struct ParsedAnswer {
  std::optional<Answer> answer; // set iff error == kNone
  ParseError error = ParseError::kNone;
};

inline std::string_view trim_ascii_whitespace(std::string_view text) {
  const auto is_space = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
  };
  while (!text.empty() && is_space(text.front())) {
    text.remove_prefix(1);
  }
  while (!text.empty() && is_space(text.back())) {
    text.remove_suffix(1);
  }
  return text;
}

// "player<id>" (ASCII case-insensitive, no leading zeros, id within the
// player count) -> id; nullopt for anything else. Bounds are checked
// digit by digit, so absurdly long numbers cannot overflow.
inline std::optional<PlayerId> player_id_from_token(std::string_view token,
                                                    std::size_t player_count) {
  constexpr std::string_view kPrefix = "player";
  if (token.size() <= kPrefix.size()) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < kPrefix.size(); ++i) {
    const char c = token[i];
    const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    if (lower != kPrefix[i]) {
      return std::nullopt;
    }
  }
  const std::string_view digits = token.substr(kPrefix.size());
  if (digits.size() > 1 && digits.front() == '0') {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  for (const char c : digits) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    value = value * 10 + static_cast<std::uint64_t>(c - '0');
    if (value >= player_count) {
      return std::nullopt;
    }
  }
  return static_cast<PlayerId>(value);
}

// Distinct player ids named in the text, in first-mention order. Tokens
// are maximal [A-Za-z0-9_] runs, so "player1" inside "player12" or
// "xplayer1" never matches; punctuation around a name is fine.
inline std::vector<PlayerId> players_mentioned(std::string_view raw, std::size_t player_count) {
  const auto is_word = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
  };
  std::vector<PlayerId> mentioned;
  std::size_t i = 0;
  while (i < raw.size()) {
    if (!is_word(raw[i])) {
      ++i;
      continue;
    }
    std::size_t j = i;
    while (j < raw.size() && is_word(raw[j])) {
      ++j;
    }
    const std::optional<PlayerId> id = player_id_from_token(raw.substr(i, j - i), player_count);
    if (id.has_value()) {
      bool seen = false;
      for (const PlayerId p : mentioned) {
        if (p == *id) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        mentioned.push_back(*id);
      }
    }
    i = j;
  }
  return mentioned;
}

// Parses one model reply against one query. Statement queries: the
// trimmed text verbatim (empty is malformed so silence goes through the
// fallback policy and is visible as such). Target queries: the
// exactly-one-distinct-name rule above. legal_targets must be
// WerewolfGame::legal_targets(query) for the same state the prompt was
// built from.
inline ParsedAnswer parse_answer(const Query& query, std::size_t player_count,
                                 const std::vector<PlayerId>& legal_targets, std::string_view raw) {
  if (query.kind == Query::Kind::kStatement) {
    const std::string_view trimmed = trim_ascii_whitespace(raw);
    if (trimmed.empty()) {
      return {std::nullopt, ParseError::kEmptyStatement};
    }
    return {Answer{std::nullopt, std::string(trimmed)}, ParseError::kNone};
  }

  const std::vector<PlayerId> mentioned = players_mentioned(raw, player_count);
  if (mentioned.empty()) {
    return {std::nullopt, ParseError::kNoPlayerNamed};
  }
  if (mentioned.size() > 1) {
    return {std::nullopt, ParseError::kMultiplePlayersNamed};
  }
  for (const PlayerId p : legal_targets) {
    if (p == mentioned[0]) {
      return {Answer{mentioned[0], {}}, ParseError::kNone};
    }
  }
  return {std::nullopt, ParseError::kIllegalTarget};
}

// The deterministic default when every attempt came back malformed:
// statements fall back to a fixed marker string (visible in the
// transcript as the fallback, not fake discussion), target queries to
// the lowest-numbered legal target - a rule with zero inputs beyond the
// legal set, so it needs no seed draw and cannot shift any RNG stream
// based on how often a model misbehaved. Precondition for target
// queries: legal_targets is non-empty, which WerewolfGame guarantees
// for every query it puts in pending() (a live game always has a legal
// kill, inspect, and lynch target).
inline Answer default_answer(const Query& query, const std::vector<PlayerId>& legal_targets) {
  if (query.kind == Query::Kind::kStatement) {
    return Answer{std::nullopt, "(stays silent)"};
  }
  return Answer{legal_targets.front(), {}};
}

// Bounded retry-then-default: the match runner (part 4) asks the model
// up to max_attempts times (each attempt a distinct prompt, see
// agent_prompts.h), then substitutes default_answer(). max_attempts is
// config, so it lands in the trace header's config snapshot with the
// rest of the match settings.
struct FallbackPolicy {
  std::size_t max_attempts = 3;
  friend bool operator==(const FallbackPolicy&, const FallbackPolicy&) = default;
};

} // namespace replayarena::arena

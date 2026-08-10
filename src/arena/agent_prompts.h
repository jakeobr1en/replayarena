#pragma once

#include "arena/game_events.h"
#include "arena/roles.h"
#include "arena/werewolf_game.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace replayarena::arena {

// Prompt templates for LLM agents (issue #5 part 3). Prompt bytes are a
// pure function of (game state, query, attempt): no clock, no entropy,
// no per-process state, so a replayed match rebuilds the exact request
// bytes the recorded match sent. Two rules the rest of the design leans
// on:
//
// - Information hiding happens HERE, not in the game. The transcript is
//   omniscient (game_events.h); the prompt builder filters it per
//   viewer: wolf votes are shown only to werewolves, seer verdicts only
//   to the inspecting seer, roles only to their owner (plus pack
//   identities to wolves). The spectator (part 5) applies the same idea
//   to human viewers.
// - Retry prompts must differ from the original prompt bytes. The
//   gateway caches responses by (model, prompt, params); resending an
//   identical prompt after a malformed reply would replay the identical
//   malformed completion from cache forever. The attempt number is baked
//   into the retry suffix so every attempt is a distinct cache key.

// Canonical player naming: "player<id>", no leading zeros. Names appear
// in prompts, are what agents must reply with, and double as gateway
// client ids (part 4), so they are format, not implementation detail.
inline std::string player_name(PlayerId player) {
  return "player" + std::to_string(player);
}

inline std::string player_name_list(const std::vector<PlayerId>& players) {
  std::string out;
  for (std::size_t i = 0; i < players.size(); ++i) {
    if (i != 0) {
      out += ", ";
    }
    out += player_name(players[i]);
  }
  return out;
}

inline std::string_view role_word(Role role) {
  switch (role) {
  case Role::kVillager:
    return "villager";
  case Role::kWerewolf:
    return "werewolf";
  case Role::kSeer:
    return "seer";
  }
  return "villager";
}

// Renders one transcript event as a prompt line for one viewer, or
// nullopt when the event is hidden from them or conveyed elsewhere in
// the prompt (RolesAssigned lives in the header lines; MatchEnded never
// appears because no queries exist after the end). Death lines do not
// reveal the dead player's role, and the tie_broken audit flag is not
// surfaced to agents: both are transcript facts, not player knowledge.
inline std::optional<std::string> render_event_for(const GameEvent& event, PlayerId viewer,
                                                   const std::vector<Role>& roles) {
  if (const auto* night = std::get_if<NightBegan>(&event)) {
    return "Night " + std::to_string(night->round) + " falls.";
  }
  if (const auto* wolf_vote = std::get_if<WolfVoteCast>(&event)) {
    if (roles[viewer] != Role::kWerewolf) {
      return std::nullopt;
    }
    return player_name(wolf_vote->wolf) + " (werewolf) votes to kill " +
           player_name(wolf_vote->target) + ".";
  }
  if (const auto* inspected = std::get_if<SeerInspected>(&event)) {
    if (inspected->seer != viewer) {
      return std::nullopt;
    }
    return "You inspected " + player_name(inspected->target) +
           (inspected->is_werewolf ? ": they are a werewolf." : ": they are not a werewolf.");
  }
  if (const auto* died = std::get_if<PlayerDied>(&event)) {
    if (died->cause == DeathCause::kWolfKill) {
      return player_name(died->player) + " died in the night.";
    }
    return player_name(died->player) + " was lynched by the village.";
  }
  if (const auto* day = std::get_if<DayBegan>(&event)) {
    return "Day " + std::to_string(day->round) + " begins.";
  }
  if (const auto* statement = std::get_if<StatementMade>(&event)) {
    return player_name(statement->player) + " says: \"" + statement->text + "\"";
  }
  if (const auto* vote = std::get_if<VoteCast>(&event)) {
    return player_name(vote->voter) + " votes to lynch " + player_name(vote->target) + ".";
  }
  return std::nullopt;
}

// Builds the full prompt for one pending query. attempt 0 is the first
// ask; attempt k > 0 appends a retry suffix carrying the attempt number
// (see the cache-key note above). The caller builds all prompts for a
// pending batch before stepping the game, so every prompt in a batch
// sees the same state.
inline std::string build_prompt(const WerewolfGame& game, const Query& query,
                                std::size_t attempt = 0) {
  const std::vector<Role>& roles = game.roles();
  const PlayerId self = query.player;

  std::vector<PlayerId> everyone;
  everyone.reserve(roles.size());
  for (PlayerId p = 0; p < roles.size(); ++p) {
    everyone.push_back(p);
  }

  std::string out = "You are " + player_name(self) + " in a game of Werewolf with " +
                    std::to_string(roles.size()) + " players: " + player_name_list(everyone) +
                    ".\n";
  out += "Your role: " + std::string(role_word(roles[self])) + ".\n";
  if (roles[self] == Role::kWerewolf) {
    std::vector<PlayerId> packmates;
    for (PlayerId p = 0; p < roles.size(); ++p) {
      if (p != self && roles[p] == Role::kWerewolf) {
        packmates.push_back(p);
      }
    }
    if (packmates.empty()) {
      out += "You are the only werewolf.\n";
    } else {
      out += "Your fellow werewolves: " + player_name_list(packmates) + ".\n";
    }
  }
  out += "Living players: " + player_name_list(game.living()) + ".\n";

  out += "\nEvents so far:\n";
  for (const GameEvent& event : game.events()) {
    if (const std::optional<std::string> line = render_event_for(event, self, roles)) {
      out += "- " + *line + "\n";
    }
  }
  out += "\n";

  const std::string round = std::to_string(game.round());
  switch (query.kind) {
  case Query::Kind::kWolfKill:
    out += "It is night " + round + ". Choose one player to kill.\n";
    break;
  case Query::Kind::kSeerInspect:
    out += "It is night " + round +
           ". Choose one player to inspect; you will learn whether they are a werewolf.\n";
    break;
  case Query::Kind::kStatement:
    out += "It is day " + round + ". Make a short statement to the village.\n";
    break;
  case Query::Kind::kVote:
    out += "It is day " + round + ". Vote to lynch one player.\n";
    break;
  }
  if (query.kind == Query::Kind::kStatement) {
    out += "Reply with only the statement text.";
  } else {
    out += "Legal choices: " + player_name_list(game.legal_targets(query)) + ".\n";
    out += "Reply with exactly one of the legal choices and nothing else.";
  }
  if (attempt > 0) {
    out += "\nThis is attempt " + std::to_string(attempt + 1) +
           ": your previous reply was not a valid answer. Follow the reply format exactly.";
  }
  return out;
}

} // namespace replayarena::arena

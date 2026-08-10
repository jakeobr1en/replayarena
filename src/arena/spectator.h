#pragma once

#include "arena/agent_prompts.h"
#include "arena/game_events.h"
#include "arena/roles.h"

#include <cstddef>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace replayarena::arena {

// Spectator rendering (issue #5 part 5c): a pure function of the
// transcript, nothing else. Both the live path (render what run_match
// returned) and the replay path (render what replay_match reconstructed)
// call the same function, which is how "live and replayed matches render
// identically" holds by construction rather than by effort.
//
// Two views, the same idea as the per-viewer prompt filtering in
// agent_prompts.h applied to humans:
// - Default: what a village onlooker sees. Hidden roles, hidden wolf
//   votes, hidden seer inspections. Deaths reveal the victim's role
//   (classic werewolf: the village turns over the body), and the final
//   roles are revealed once the match ends, when there is nothing left
//   to spoil.
// - Omniscient: the full transcript, including the tie-break audit flag
//   showing where seeded randomness picked a victim.

inline std::string roles_reveal_line(const std::vector<Role>& roles) {
  std::string out;
  for (PlayerId p = 0; p < roles.size(); ++p) {
    if (p != 0) {
      out += ", ";
    }
    out += player_name(p) + " " + std::string(role_word(roles[p]));
  }
  return out;
}

// Deaths reveal the victim's role in both views (the village turns over
// the body); only the tie-break audit marker is omniscient-only.
inline std::string render_death_line(const PlayerDied& died, const std::vector<Role>& roles,
                                     bool omniscient) {
  std::string out = died.cause == DeathCause::kWolfKill
                        ? player_name(died.player) + " died in the night."
                        : player_name(died.player) + " was lynched by the village.";
  out += " They were a " + std::string(role_word(roles[died.player])) + ".";
  if (omniscient && died.tie_broken) {
    out += " (tie broken by seed)";
  }
  return out;
}

// Renders one event as a spectator line, or nullopt when the view hides
// it. roles is the RolesAssigned payload (needed for death reveals).
inline std::optional<std::string>
render_spectator_line(const GameEvent& event, const std::vector<Role>& roles, bool omniscient) {
  if (std::holds_alternative<RolesAssigned>(event)) {
    if (!omniscient) {
      return std::nullopt;
    }
    return "Roles: " + roles_reveal_line(roles);
  }
  if (const auto* night = std::get_if<NightBegan>(&event)) {
    return "--- Night " + std::to_string(night->round) + " ---";
  }
  if (const auto* wolf_vote = std::get_if<WolfVoteCast>(&event)) {
    if (!omniscient) {
      return std::nullopt;
    }
    return player_name(wolf_vote->wolf) + " (werewolf) votes to kill " +
           player_name(wolf_vote->target) + ".";
  }
  if (const auto* inspected = std::get_if<SeerInspected>(&event)) {
    if (!omniscient) {
      return std::nullopt;
    }
    return player_name(inspected->seer) + " (seer) inspects " + player_name(inspected->target) +
           (inspected->is_werewolf ? ": werewolf." : ": not a werewolf.");
  }
  if (const auto* died = std::get_if<PlayerDied>(&event)) {
    return render_death_line(*died, roles, omniscient);
  }
  if (const auto* day = std::get_if<DayBegan>(&event)) {
    return "--- Day " + std::to_string(day->round) + " ---";
  }
  if (const auto* statement = std::get_if<StatementMade>(&event)) {
    return player_name(statement->player) + " says: \"" + statement->text + "\"";
  }
  if (const auto* vote = std::get_if<VoteCast>(&event)) {
    return player_name(vote->voter) + " votes to lynch " + player_name(vote->target) + ".";
  }
  if (const auto* ended = std::get_if<MatchEnded>(&event)) {
    std::string out = ended->winner == Team::kVillage ? "The village wins" : "The werewolves win";
    out += " in round " + std::to_string(ended->round) + ".";
    if (!omniscient) {
      // The match is over; turn over every card.
      out += "\nFinal roles: " + roles_reveal_line(roles);
    }
    return out;
  }
  return std::nullopt;
}

// The whole transcript as text, one line per visible event, trailing
// newline. Empty input renders as an empty string; a transcript that
// does not open with RolesAssigned cannot reveal deaths, so it renders
// empty too (no real transcript has that shape - WerewolfGame emits
// roles first).
inline std::string render_transcript(const std::vector<GameEvent>& events, bool omniscient) {
  if (events.empty() || !std::holds_alternative<RolesAssigned>(events.front())) {
    return {};
  }
  const std::vector<Role>& roles = std::get<RolesAssigned>(events.front()).roles;
  std::string out;
  for (const GameEvent& event : events) {
    if (const std::optional<std::string> line = render_spectator_line(event, roles, omniscient)) {
      out += *line + "\n";
    }
  }
  return out;
}

} // namespace replayarena::arena

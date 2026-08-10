#pragma once

#include "arena/game_events.h"
#include "arena/roles.h"
#include "arena/seeds.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace replayarena::arena {

// The pure werewolf state machine (issue #5, SPEC section 5). No I/O,
// no threads, no clock: the next state is a function of (current state,
// master seed, agent answers), the same design bet as SchedulerCore -
// a machine you can unit-test to the exact event stream is a machine
// whose matches replay.
//
// Protocol: pending() lists the queries the current stage needs
// answered, in fixed order; the caller answers all of them in one
// step() call (agents can be asked in parallel - answer ORDER is the
// pending order, which is deterministic, so response arrival timing
// never touches game state). step() validates every answer before
// mutating anything: an invalid batch leaves state and the event log
// untouched and reports why.
//
// Seeded randomness enters at exactly three named points: role
// assignment ("role-assignment", in roles.h), per-day speaking order
// ("speaking-order"), and plurality tie-breaks ("tie-breaks"). Each is
// its own sub-seed stream consumed in game order, so identical answer
// histories draw identical values. Malformed-agent fallback is the
// agent layer's job (part 3); by the time an answer reaches step() it
// must be legal, and legal_targets() is the contract for what legal
// means.
//
// Rules v1:
// - Night: every living werewolf names a kill target (living
//   non-wolves); plurality wins, ties broken from the tie-break stream.
//   The seer, if alive, inspects any other living player and learns
//   whether they are a werewolf. Actions are simultaneous: the
//   inspection happens even if the seer dies that same night.
// - Day: discussion_rounds rounds of statements (every living player
//   speaks once per round, order freshly shuffled per round), then every
//   living player votes to lynch (any living player except themselves);
//   plurality wins, ties broken from the tie-break stream. There is
//   always a lynch.
// - Win check after every death: village wins when no werewolf lives;
//   werewolves win when they equal or outnumber the other living
//   players.

struct GameConfig {
  std::size_t player_count = 0;
  std::size_t discussion_rounds = 1;
  friend bool operator==(const GameConfig&, const GameConfig&) = default;
};

struct Query {
  enum class Kind : std::uint8_t {
    kWolfKill = 0,
    kSeerInspect = 1,
    kStatement = 2,
    kVote = 3,
  };
  Kind kind = Kind::kWolfKill;
  PlayerId player = 0; // who must answer
  friend bool operator==(const Query&, const Query&) = default;
};

// One answer to one query, position-matched to pending(). Target queries
// use target; statement queries use text.
struct Answer {
  std::optional<PlayerId> target;
  std::string text;
};

enum class StepStatus : std::uint8_t {
  kOk = 0,
  kGameFinished = 1, // step() called after the match ended
  kWrongAnswerCount = 2,
  kMissingTarget = 3, // a target query got no target
  kIllegalTarget = 4, // target outside legal_targets() for that query
};

enum class Phase : std::uint8_t {
  kNight = 0,
  kDay = 1,
  kFinished = 2,
};

class WerewolfGame {
 public:
  // nullopt if the config is invalid (player_count below kMinPlayers).
  static std::optional<WerewolfGame> create(const GameConfig& config, std::uint64_t master_seed) {
    std::optional<std::vector<Role>> roles = assign_roles(master_seed, config.player_count);
    if (!roles.has_value()) {
      return std::nullopt;
    }
    return WerewolfGame(config, master_seed, *std::move(roles));
  }

  [[nodiscard]] const std::vector<Role>& roles() const { return roles_; }
  [[nodiscard]] Phase phase() const {
    switch (stage_) {
    case Stage::kNightActions:
      return Phase::kNight;
    case Stage::kDiscussion:
    case Stage::kVoting:
      return Phase::kDay;
    case Stage::kFinished:
      return Phase::kFinished;
    }
    return Phase::kFinished;
  }
  [[nodiscard]] std::size_t round() const { return round_; }
  [[nodiscard]] bool finished() const { return stage_ == Stage::kFinished; }
  [[nodiscard]] std::optional<Team> winner() const { return winner_; }
  [[nodiscard]] bool alive(PlayerId player) const { return alive_[player] != 0; }
  [[nodiscard]] const std::vector<GameEvent>& events() const { return events_; }
  [[nodiscard]] const std::vector<Query>& pending() const { return pending_; }

  [[nodiscard]] std::vector<PlayerId> living() const {
    std::vector<PlayerId> out;
    for (PlayerId p = 0; p < alive_.size(); ++p) {
      if (alive_[p] != 0) {
        out.push_back(p);
      }
    }
    return out;
  }

  // The legality contract for an answer's target. Empty for statement
  // queries (any text is legal) and for queries of finished games.
  [[nodiscard]] std::vector<PlayerId> legal_targets(const Query& query) const {
    std::vector<PlayerId> out;
    if (stage_ == Stage::kFinished || query.kind == Query::Kind::kStatement) {
      return out;
    }
    for (PlayerId p = 0; p < alive_.size(); ++p) {
      if (alive_[p] == 0) {
        continue;
      }
      switch (query.kind) {
      case Query::Kind::kWolfKill:
        if (roles_[p] != Role::kWerewolf) {
          out.push_back(p);
        }
        break;
      case Query::Kind::kSeerInspect:
      case Query::Kind::kVote:
        if (p != query.player) {
          out.push_back(p);
        }
        break;
      case Query::Kind::kStatement:
        break;
      }
    }
    return out;
  }

  // Consumes exactly one answer per pending query, in pending order.
  // Validates the whole batch first: on any non-kOk status the game
  // state and event log are unchanged.
  [[nodiscard]] StepStatus step(const std::vector<Answer>& answers) {
    if (stage_ == Stage::kFinished) {
      return StepStatus::kGameFinished;
    }
    if (answers.size() != pending_.size()) {
      return StepStatus::kWrongAnswerCount;
    }
    for (std::size_t i = 0; i < pending_.size(); ++i) {
      if (pending_[i].kind == Query::Kind::kStatement) {
        continue;
      }
      if (!answers[i].target.has_value()) {
        return StepStatus::kMissingTarget;
      }
      const std::vector<PlayerId> legal = legal_targets(pending_[i]);
      bool found = false;
      for (const PlayerId p : legal) {
        if (p == *answers[i].target) {
          found = true;
          break;
        }
      }
      if (!found) {
        return StepStatus::kIllegalTarget;
      }
    }

    switch (stage_) {
    case Stage::kNightActions:
      resolve_night(answers);
      break;
    case Stage::kDiscussion:
      resolve_discussion(answers);
      break;
    case Stage::kVoting:
      resolve_vote(answers);
      break;
    case Stage::kFinished:
      return StepStatus::kGameFinished; // unreachable; guarded above
    }
    return StepStatus::kOk;
  }

 private:
  enum class Stage : std::uint8_t {
    kNightActions = 0,
    kDiscussion = 1,
    kVoting = 2,
    kFinished = 3,
  };

  WerewolfGame(const GameConfig& config, std::uint64_t master_seed, std::vector<Role> roles)
      : config_(config),
        roles_(std::move(roles)),
        alive_(config.player_count, 1),
        speaking_order_rng_(master_seed, "speaking-order"),
        tie_break_rng_(master_seed, "tie-breaks") {
    events_.push_back(RolesAssigned{roles_});
    begin_night();
  }

  void begin_night() {
    events_.push_back(NightBegan{round_});
    stage_ = Stage::kNightActions;
    pending_.clear();
    for (PlayerId p = 0; p < roles_.size(); ++p) {
      if (alive_[p] != 0 && roles_[p] == Role::kWerewolf) {
        pending_.push_back(Query{Query::Kind::kWolfKill, p});
      }
    }
    for (PlayerId p = 0; p < roles_.size(); ++p) {
      if (alive_[p] != 0 && roles_[p] == Role::kSeer) {
        pending_.push_back(Query{Query::Kind::kSeerInspect, p});
      }
    }
  }

  void resolve_night(const std::vector<Answer>& answers) {
    std::vector<PlayerId> kill_votes;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
      const Query& query = pending_[i];
      const PlayerId target = *answers[i].target;
      if (query.kind == Query::Kind::kWolfKill) {
        events_.push_back(WolfVoteCast{query.player, target});
        kill_votes.push_back(target);
      } else {
        events_.push_back(SeerInspected{query.player, target, roles_[target] == Role::kWerewolf});
      }
    }
    const auto [victim, tie_broken] = resolve_plurality(kill_votes);
    kill(victim, DeathCause::kWolfKill, tie_broken);
    if (check_win()) {
      return;
    }
    begin_day();
  }

  void begin_day() {
    events_.push_back(DayBegan{round_});
    discussion_rounds_done_ = 0;
    if (config_.discussion_rounds == 0) {
      begin_voting();
      return;
    }
    begin_discussion_round();
  }

  void begin_discussion_round() {
    stage_ = Stage::kDiscussion;
    pending_.clear();
    std::vector<PlayerId> order = living();
    speaking_order_rng_.shuffle(order);
    for (const PlayerId p : order) {
      pending_.push_back(Query{Query::Kind::kStatement, p});
    }
  }

  void resolve_discussion(const std::vector<Answer>& answers) {
    for (std::size_t i = 0; i < pending_.size(); ++i) {
      events_.push_back(StatementMade{pending_[i].player, answers[i].text});
    }
    ++discussion_rounds_done_;
    if (discussion_rounds_done_ < config_.discussion_rounds) {
      begin_discussion_round();
      return;
    }
    begin_voting();
  }

  void begin_voting() {
    stage_ = Stage::kVoting;
    pending_.clear();
    for (const PlayerId p : living()) {
      pending_.push_back(Query{Query::Kind::kVote, p});
    }
  }

  void resolve_vote(const std::vector<Answer>& answers) {
    std::vector<PlayerId> votes;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
      const PlayerId target = *answers[i].target;
      events_.push_back(VoteCast{pending_[i].player, target});
      votes.push_back(target);
    }
    const auto [victim, tie_broken] = resolve_plurality(votes);
    kill(victim, DeathCause::kLynch, tie_broken);
    if (check_win()) {
      return;
    }
    ++round_;
    begin_night();
  }

  // Plurality with a seeded tie-break: candidates are tallied in player
  // order (std::map keeps iteration deterministic), the tied leaders are
  // collected ascending, and one tie-break draw picks among them.
  std::pair<PlayerId, bool> resolve_plurality(const std::vector<PlayerId>& votes) {
    std::map<PlayerId, std::size_t> tally;
    for (const PlayerId target : votes) {
      ++tally[target];
    }
    std::size_t best = 0;
    for (const auto& [target, count] : tally) {
      best = count > best ? count : best;
    }
    std::vector<PlayerId> leaders;
    for (const auto& [target, count] : tally) {
      if (count == best) {
        leaders.push_back(target);
      }
    }
    if (leaders.size() == 1) {
      return {leaders[0], false};
    }
    const std::uint64_t pick = tie_break_rng_.below(leaders.size());
    return {leaders[static_cast<std::size_t>(pick)], true};
  }

  void kill(PlayerId player, DeathCause cause, bool tie_broken) {
    alive_[player] = 0;
    events_.push_back(PlayerDied{player, cause, round_, tie_broken});
  }

  // Emits MatchEnded and freezes the machine when a side has won.
  bool check_win() {
    std::size_t wolves = 0;
    std::size_t others = 0;
    for (PlayerId p = 0; p < roles_.size(); ++p) {
      if (alive_[p] == 0) {
        continue;
      }
      if (roles_[p] == Role::kWerewolf) {
        ++wolves;
      } else {
        ++others;
      }
    }
    std::optional<Team> winner;
    if (wolves == 0) {
      winner = Team::kVillage;
    } else if (wolves >= others) {
      winner = Team::kWerewolves;
    }
    if (!winner.has_value()) {
      return false;
    }
    winner_ = winner;
    stage_ = Stage::kFinished;
    pending_.clear();
    events_.push_back(MatchEnded{*winner_, round_});
    return true;
  }

  GameConfig config_;
  std::vector<Role> roles_;
  std::vector<std::uint8_t> alive_; // by PlayerId; vector<bool> avoided on purpose
  Stage stage_ = Stage::kNightActions;
  std::size_t round_ = 1; // 1-based night/day cycle
  std::size_t discussion_rounds_done_ = 0;
  std::optional<Team> winner_;
  std::vector<Query> pending_;
  std::vector<GameEvent> events_;
  SubSeededRng speaking_order_rng_;
  SubSeededRng tie_break_rng_;
};

} // namespace replayarena::arena

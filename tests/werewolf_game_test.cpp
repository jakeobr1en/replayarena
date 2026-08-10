#include "arena/game_events.h"
#include "arena/roles.h"
#include "arena/werewolf_game.h"

#include <cstddef>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <vector>

// The pure werewolf state machine (issue #5 part 2), tested to the exact
// event stream like SchedulerCore. Pinned queries, speaking orders, and
// tie-break victims were recorded on macOS/arm64 and are re-asserted by
// CI on Linux/x86-64: seeded game behavior is cross-platform or the
// build fails.
//
// Fixed seeds used throughout:
// - 0xDEADBEEF, N=5: roles W S V V V (wolf 0, seer 1)
// - 0xDEADBEEF, N=8: roles V V V W V S W V (wolves 3 and 6, seer 5)
// - 7, N=5: roles V W V V S (wolf 1, seer 4)
namespace replayarena::arena {
namespace {

Answer target(PlayerId p) {
  return Answer{p, {}};
}

Answer say(std::string text) {
  return Answer{std::nullopt, std::move(text)};
}

std::vector<Answer> statements(std::size_t count, const std::string& text) {
  return std::vector<Answer>(count, say(text));
}

TEST(WerewolfGameCreate, RejectsInvalidConfig) {
  EXPECT_EQ(WerewolfGame::create(GameConfig{4, 1}, 1), std::nullopt);
  EXPECT_EQ(WerewolfGame::create(GameConfig{0, 1}, 1), std::nullopt);
}

TEST(WerewolfGameCreate, OpensWithRolesAndFirstNight) {
  const auto game = WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_TRUE(game.has_value());
  EXPECT_EQ(game->phase(), Phase::kNight);
  EXPECT_EQ(game->round(), 1u);
  EXPECT_FALSE(game->finished());
  EXPECT_EQ(game->winner(), std::nullopt);

  const std::vector<Role> expected_roles{Role::kWerewolf, Role::kSeer, Role::kVillager,
                                         Role::kVillager, Role::kVillager};
  EXPECT_EQ(game->roles(), expected_roles);
  const std::vector<GameEvent> expected_events{RolesAssigned{expected_roles}, NightBegan{1}};
  EXPECT_EQ(game->events(), expected_events);

  // Wolves ascending, then the seer.
  const std::vector<Query> expected_pending{Query{Query::Kind::kWolfKill, 0},
                                            Query{Query::Kind::kSeerInspect, 1}};
  EXPECT_EQ(game->pending(), expected_pending);
}

TEST(WerewolfGameNight, ResolutionEmitsExactEvents) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  // Wolf 0 kills player 2; seer 1 inspects the wolf.
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);

  const std::vector<GameEvent> expected{
      RolesAssigned{
          {Role::kWerewolf, Role::kSeer, Role::kVillager, Role::kVillager, Role::kVillager}},
      NightBegan{1},
      WolfVoteCast{0, 2},
      SeerInspected{1, 0, true},
      PlayerDied{2, DeathCause::kWolfKill, 1, false},
      DayBegan{1},
  };
  EXPECT_EQ(game.events(), expected);
  EXPECT_FALSE(game.alive(2));
  EXPECT_EQ(game.phase(), Phase::kDay);
  // Speaking order for day 1 is the pinned "speaking-order" shuffle of
  // the living players {0, 1, 3, 4}.
  const std::vector<Query> expected_pending{
      Query{Query::Kind::kStatement, 4}, Query{Query::Kind::kStatement, 3},
      Query{Query::Kind::kStatement, 1}, Query{Query::Kind::kStatement, 0}};
  EXPECT_EQ(game.pending(), expected_pending);
}

TEST(WerewolfGameNight, SeerVerdictIsFalseForNonWolves) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(3)}), StepStatus::kOk);
  bool saw_inspection = false;
  for (const GameEvent& event : game.events()) {
    if (const auto* inspected = std::get_if<SeerInspected>(&event)) {
      EXPECT_EQ(inspected->target, 3u);
      EXPECT_FALSE(inspected->is_werewolf);
      saw_inspection = true;
    }
  }
  EXPECT_TRUE(saw_inspection);
}

TEST(WerewolfGameNight, SeerInspectionSurvivesTheSeerDying) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  // The wolf kills the seer; the inspection still happened that night.
  ASSERT_EQ(game.step({target(1), target(0)}), StepStatus::kOk);
  bool saw_inspection = false;
  for (const GameEvent& event : game.events()) {
    if (const auto* inspected = std::get_if<SeerInspected>(&event)) {
      EXPECT_EQ(inspected->seer, 1u);
      EXPECT_TRUE(inspected->is_werewolf);
      saw_inspection = true;
    }
  }
  EXPECT_TRUE(saw_inspection);
  EXPECT_FALSE(game.alive(1));
  // Night 2 has no inspect query.
  std::vector<Answer> says = statements(game.pending().size(), "...");
  ASSERT_EQ(game.step(says), StepStatus::kOk);
  std::vector<Answer> votes;
  for (const Query& query : game.pending()) {
    votes.push_back(target(query.player == 3 ? 4 : 3));
  }
  ASSERT_EQ(game.step(votes), StepStatus::kOk);
  ASSERT_EQ(game.phase(), Phase::kNight);
  for (const Query& query : game.pending()) {
    EXPECT_NE(query.kind, Query::Kind::kSeerInspect);
  }
}

TEST(WerewolfGameNight, WolfPluralityTieIsBrokenFromTheSeedStream) {
  // Two wolves (3 and 6) split their votes between 0 and 1: the pinned
  // tie-break draw picks 0.
  auto game = *WerewolfGame::create(GameConfig{8, 0}, 0xDEADBEEF);
  const std::vector<Query> expected_pending{Query{Query::Kind::kWolfKill, 3},
                                            Query{Query::Kind::kWolfKill, 6},
                                            Query{Query::Kind::kSeerInspect, 5}};
  ASSERT_EQ(game.pending(), expected_pending);
  ASSERT_EQ(game.step({target(0), target(1), target(3)}), StepStatus::kOk);
  bool saw_death = false;
  for (const GameEvent& event : game.events()) {
    if (const auto* died = std::get_if<PlayerDied>(&event)) {
      EXPECT_EQ(died->player, 0u);
      EXPECT_TRUE(died->tie_broken);
      saw_death = true;
    }
  }
  EXPECT_TRUE(saw_death);
}

TEST(WerewolfGameNight, WolfMajorityNeedsNoTieBreak) {
  auto game = *WerewolfGame::create(GameConfig{8, 0}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(1), target(1), target(3)}), StepStatus::kOk);
  for (const GameEvent& event : game.events()) {
    if (const auto* died = std::get_if<PlayerDied>(&event)) {
      EXPECT_EQ(died->player, 1u);
      EXPECT_FALSE(died->tie_broken);
    }
  }
}

TEST(WerewolfGameDay, DiscussionRoundsUseFreshSeededOrders) {
  // Seed 7, N=5: roles V W V V S. Wolf 1 kills 0; two discussion rounds
  // over the living {1, 2, 3, 4} with pinned per-round shuffles.
  auto game = *WerewolfGame::create(GameConfig{5, 2}, 7);
  ASSERT_EQ(game.step({target(0), target(1)}), StepStatus::kOk);

  const std::vector<Query> round_one{
      Query{Query::Kind::kStatement, 4}, Query{Query::Kind::kStatement, 3},
      Query{Query::Kind::kStatement, 1}, Query{Query::Kind::kStatement, 2}};
  ASSERT_EQ(game.pending(), round_one);
  ASSERT_EQ(game.step(statements(4, "round one")), StepStatus::kOk);

  const std::vector<Query> round_two{
      Query{Query::Kind::kStatement, 4}, Query{Query::Kind::kStatement, 1},
      Query{Query::Kind::kStatement, 3}, Query{Query::Kind::kStatement, 2}};
  ASSERT_EQ(game.pending(), round_two);
  ASSERT_EQ(game.step(statements(4, "round two")), StepStatus::kOk);

  // Votes: living players ascending.
  const std::vector<Query> voters{Query{Query::Kind::kVote, 1}, Query{Query::Kind::kVote, 2},
                                  Query{Query::Kind::kVote, 3}, Query{Query::Kind::kVote, 4}};
  EXPECT_EQ(game.pending(), voters);
}

TEST(WerewolfGameDay, StatementsAreRecordedVerbatimInSpeakingOrder) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  // Pinned speaking order is 4, 3, 1, 0.
  ASSERT_EQ(game.step({say("I am four"), say("I am three"), say("I am one"), say("I am zero")}),
            StepStatus::kOk);
  std::vector<StatementMade> statements_seen;
  for (const GameEvent& event : game.events()) {
    if (const auto* statement = std::get_if<StatementMade>(&event)) {
      statements_seen.push_back(*statement);
    }
  }
  const std::vector<StatementMade> expected{
      {4, "I am four"}, {3, "I am three"}, {1, "I am one"}, {0, "I am zero"}};
  EXPECT_EQ(statements_seen, expected);
}

TEST(WerewolfGameDay, ZeroDiscussionRoundsGoesStraightToVoting) {
  auto game = *WerewolfGame::create(GameConfig{5, 0}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  ASSERT_FALSE(game.pending().empty());
  EXPECT_EQ(game.pending()[0].kind, Query::Kind::kVote);
}

TEST(WerewolfGameWin, VillageWinsWhenTheLastWolfIsLynched) {
  auto game = *WerewolfGame::create(GameConfig{5, 0}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  // Voters are the living ascending: 0, 1, 3, 4. Everyone but the wolf
  // votes for the wolf.
  ASSERT_EQ(game.step({target(1), target(0), target(0), target(0)}), StepStatus::kOk);
  EXPECT_TRUE(game.finished());
  EXPECT_EQ(game.phase(), Phase::kFinished);
  EXPECT_EQ(game.winner(), Team::kVillage);
  EXPECT_TRUE(game.pending().empty());
  const GameEvent& last = game.events().back();
  EXPECT_EQ(last, GameEvent(MatchEnded{Team::kVillage, 1}));
}

TEST(WerewolfGameWin, WolvesWinAtParity) {
  auto game = *WerewolfGame::create(GameConfig{5, 0}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk); // night 1: 2 dies
  // Day 1 (voters 0, 1, 3, 4): lynch villager 3.
  ASSERT_EQ(game.step({target(3), target(3), target(4), target(3)}), StepStatus::kOk);
  ASSERT_FALSE(game.finished());
  ASSERT_EQ(game.round(), 2u);
  ASSERT_EQ(game.phase(), Phase::kNight);
  // Night 2: the wolf kills the seer, leaving wolf 0 and villager 4.
  ASSERT_EQ(game.step({target(1), target(0)}), StepStatus::kOk);
  EXPECT_TRUE(game.finished());
  EXPECT_EQ(game.winner(), Team::kWerewolves);
  const GameEvent& last = game.events().back();
  EXPECT_EQ(last, GameEvent(MatchEnded{Team::kWerewolves, 2}));
}

TEST(WerewolfGameValidation, RejectsBadBatchesWithoutMutating) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  const std::vector<Query> pending_before = game.pending();
  const std::size_t events_before = game.events().size();

  EXPECT_EQ(game.step({target(2)}), StepStatus::kWrongAnswerCount);
  EXPECT_EQ(game.step({target(2), target(0), target(3)}), StepStatus::kWrongAnswerCount);
  EXPECT_EQ(game.step({say("no target"), target(0)}), StepStatus::kMissingTarget);
  // The wolf cannot kill a wolf (itself).
  EXPECT_EQ(game.step({target(0), target(0)}), StepStatus::kIllegalTarget);
  // The seer cannot inspect themself.
  EXPECT_EQ(game.step({target(2), target(1)}), StepStatus::kIllegalTarget);
  // Out-of-range target.
  EXPECT_EQ(game.step({target(9), target(0)}), StepStatus::kIllegalTarget);

  EXPECT_EQ(game.pending(), pending_before);
  EXPECT_EQ(game.events().size(), events_before);

  // Dead players are illegal targets from the moment they die.
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  ASSERT_EQ(game.step(statements(4, "...")), StepStatus::kOk);
  std::vector<Answer> votes_for_dead(4, target(2));
  EXPECT_EQ(game.step(votes_for_dead), StepStatus::kIllegalTarget);
  // Self-votes are illegal: voters are 0, 1, 3, 4 and the first votes
  // for themself.
  EXPECT_EQ(game.step({target(0), target(0), target(0), target(0)}), StepStatus::kIllegalTarget);
}

TEST(WerewolfGameValidation, StepAfterTheEndReportsFinished) {
  auto game = *WerewolfGame::create(GameConfig{5, 0}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  ASSERT_EQ(game.step({target(1), target(0), target(0), target(0)}), StepStatus::kOk);
  ASSERT_TRUE(game.finished());
  EXPECT_EQ(game.step({}), StepStatus::kGameFinished);
}

TEST(WerewolfGameValidation, LegalTargetsMatchTheRules) {
  auto game = *WerewolfGame::create(GameConfig{8, 1}, 0xDEADBEEF);
  // Wolves are 3 and 6, seer is 5.
  EXPECT_EQ(game.legal_targets(Query{Query::Kind::kWolfKill, 3}),
            (std::vector<PlayerId>{0, 1, 2, 4, 5, 7}));
  EXPECT_EQ(game.legal_targets(Query{Query::Kind::kSeerInspect, 5}),
            (std::vector<PlayerId>{0, 1, 2, 3, 4, 6, 7}));
  EXPECT_EQ(game.legal_targets(Query{Query::Kind::kVote, 2}),
            (std::vector<PlayerId>{0, 1, 3, 4, 5, 6, 7}));
  EXPECT_TRUE(game.legal_targets(Query{Query::Kind::kStatement, 2}).empty());
}

// The determinism property the arena stands on: identical seeds and
// identical answer histories produce identical event streams, compared
// element by element.
TEST(WerewolfGameDeterminism, IdenticalScriptsProduceIdenticalEventStreams) {
  const auto play = [] {
    auto game = *WerewolfGame::create(GameConfig{8, 1}, 0xDEADBEEF);
    // Night 1: wolves split (tie-break draw), seer inspects 3.
    EXPECT_EQ(game.step({target(0), target(1), target(3)}), StepStatus::kOk);
    // Day 1: everyone states, then all vote for player 7 except 7.
    EXPECT_EQ(game.step(statements(game.pending().size(), "day one")), StepStatus::kOk);
    std::vector<Answer> votes;
    for (const Query& query : game.pending()) {
      votes.push_back(target(query.player == 7 ? 1 : 7));
    }
    EXPECT_EQ(game.step(votes), StepStatus::kOk);
    // Night 2: wolves agree on the seer, seer inspects 6.
    EXPECT_EQ(game.step({target(5), target(5), target(6)}), StepStatus::kOk);
    return game.events();
  };
  const std::vector<GameEvent> first = play();
  const std::vector<GameEvent> second = play();
  ASSERT_EQ(first.size(), second.size());
  for (std::size_t i = 0; i < first.size(); ++i) {
    EXPECT_EQ(first[i], second[i]) << "event index " << i;
  }
}

// Acceptance sanity (different seeds -> different games): across a few
// seeds the day-one speaking orders should not all match seed 1's.
TEST(WerewolfGameDeterminism, DifferentSeedsProduceDifferentSpeakingOrders) {
  const auto day_one_order = [](std::uint64_t seed) {
    auto game = *WerewolfGame::create(GameConfig{8, 1}, seed);
    // Kill the first legal target so the day starts; wolves and seer
    // vary by seed, so answer by querying the machine.
    std::vector<Answer> answers;
    for (const Query& query : game.pending()) {
      answers.push_back(target(game.legal_targets(query)[0]));
    }
    EXPECT_EQ(game.step(answers), StepStatus::kOk);
    std::vector<PlayerId> order;
    for (const Query& query : game.pending()) {
      order.push_back(query.player);
    }
    return order;
  };
  const auto baseline = day_one_order(1);
  bool any_differ = false;
  for (std::uint64_t seed = 2; seed <= 6; ++seed) {
    if (day_one_order(seed) != baseline) {
      any_differ = true;
    }
  }
  EXPECT_TRUE(any_differ);
}

// A full 8-player match driven by simple scripted strategies runs to a
// win condition with no manual intervention (acceptance criterion 1, at
// the state-machine level).
TEST(WerewolfGameFull, ScriptedMatchRunsToCompletion) {
  auto game = *WerewolfGame::create(GameConfig{8, 1}, 0xBADC0FFE);
  std::size_t safety = 0;
  while (!game.finished()) {
    ASSERT_LT(++safety, 64u) << "match did not converge";
    std::vector<Answer> answers;
    for (const Query& query : game.pending()) {
      if (query.kind == Query::Kind::kStatement) {
        answers.push_back(say("..."));
      } else {
        answers.push_back(target(game.legal_targets(query)[0]));
      }
    }
    ASSERT_EQ(game.step(answers), StepStatus::kOk);
  }
  ASSERT_TRUE(game.winner().has_value());
  const GameEvent& last = game.events().back();
  ASSERT_TRUE(std::holds_alternative<MatchEnded>(last));
  EXPECT_EQ(std::get<MatchEnded>(last).winner, *game.winner());
}

} // namespace
} // namespace replayarena::arena

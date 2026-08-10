#include "arena/agent_prompts.h"
#include "arena/werewolf_game.h"

#include <cstddef>
#include <gtest/gtest.h>
#include <string>
#include <vector>

// Prompt templates (issue #5 part 3), pinned as exact strings: prompts
// are the request bytes the gateway records, so a formatting drift is a
// replay divergence, not a nit - the same reasoning as the Prometheus
// exposition tests. Role layouts for the fixed seeds are pinned in
// werewolf_game_test.cpp: 0xDEADBEEF N=5 -> W S V V V, N=8 -> wolves 3
// and 6, seer 5.
namespace replayarena::arena {
namespace {

Answer target(PlayerId p) {
  return Answer{p, {}};
}

Answer say(std::string text) {
  return Answer{std::nullopt, std::move(text)};
}

TEST(PlayerNames, AreCanonical) {
  EXPECT_EQ(player_name(0), "player0");
  EXPECT_EQ(player_name(12), "player12");
  EXPECT_EQ(player_name_list({}), "");
  EXPECT_EQ(player_name_list({3}), "player3");
  EXPECT_EQ(player_name_list({0, 2, 4}), "player0, player2, player4");
}

TEST(AgentPrompts, WolfKillPromptExactBytes) {
  const auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_EQ(game.pending()[0], (Query{Query::Kind::kWolfKill, 0}));
  const std::string expected =
      R"(You are player0 in a game of Werewolf with 5 players: player0, player1, player2, player3, player4.
Your role: werewolf.
You are the only werewolf.
Living players: player0, player1, player2, player3, player4.

Events so far:
- Night 1 falls.

It is night 1. Choose one player to kill.
Legal choices: player1, player2, player3, player4.
Reply with exactly one of the legal choices and nothing else.)";
  EXPECT_EQ(build_prompt(game, game.pending()[0]), expected);
}

TEST(AgentPrompts, SeerInspectPromptExactBytes) {
  const auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_EQ(game.pending()[1], (Query{Query::Kind::kSeerInspect, 1}));
  const std::string expected =
      R"(You are player1 in a game of Werewolf with 5 players: player0, player1, player2, player3, player4.
Your role: seer.
Living players: player0, player1, player2, player3, player4.

Events so far:
- Night 1 falls.

It is night 1. Choose one player to inspect; you will learn whether they are a werewolf.
Legal choices: player0, player2, player3, player4.
Reply with exactly one of the legal choices and nothing else.)";
  EXPECT_EQ(build_prompt(game, game.pending()[1]), expected);
}

TEST(AgentPrompts, StatementPromptShowsTheSeerTheirOwnVerdict) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  // Night 1: wolf 0 kills player2, seer 1 inspects player0.
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  // Pinned speaking order is 4, 3, 1, 0: the seer is pending()[2].
  ASSERT_EQ(game.pending()[2], (Query{Query::Kind::kStatement, 1}));
  const std::string expected =
      R"(You are player1 in a game of Werewolf with 5 players: player0, player1, player2, player3, player4.
Your role: seer.
Living players: player0, player1, player3, player4.

Events so far:
- Night 1 falls.
- You inspected player0: they are a werewolf.
- player2 died in the night.
- Day 1 begins.

It is day 1. Make a short statement to the village.
Reply with only the statement text.)";
  EXPECT_EQ(build_prompt(game, game.pending()[2]), expected);
}

TEST(AgentPrompts, HiddenInformationStaysHidden) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  // Villager 4 (pending()[0]) sees neither the wolf vote nor the
  // inspection, and is not told anyone's role.
  ASSERT_EQ(game.pending()[0], (Query{Query::Kind::kStatement, 4}));
  const std::string villager = build_prompt(game, game.pending()[0]);
  EXPECT_EQ(villager.find("votes to kill"), std::string::npos);
  EXPECT_EQ(villager.find("inspected"), std::string::npos);
  EXPECT_EQ(villager.find("Your role: villager.\nLiving players:"), villager.find("Your role:"));

  // The wolf (pending()[3]) sees its own kill vote but not the seer's
  // inspection.
  ASSERT_EQ(game.pending()[3], (Query{Query::Kind::kStatement, 0}));
  const std::string wolf = build_prompt(game, game.pending()[3]);
  EXPECT_NE(wolf.find("- player0 (werewolf) votes to kill player2.\n"), std::string::npos);
  EXPECT_EQ(wolf.find("inspected"), std::string::npos);

  // The seer sees the inspection but not the wolf vote.
  const std::string seer = build_prompt(game, game.pending()[2]);
  EXPECT_NE(seer.find("- You inspected player0: they are a werewolf.\n"), std::string::npos);
  EXPECT_EQ(seer.find("votes to kill"), std::string::npos);
}

TEST(AgentPrompts, WolvesLearnTheirPackmates) {
  const auto game = *WerewolfGame::create(GameConfig{8, 1}, 0xDEADBEEF);
  // Wolves are 3 and 6.
  const std::string wolf3 = build_prompt(game, Query{Query::Kind::kWolfKill, 3});
  EXPECT_NE(wolf3.find("Your fellow werewolves: player6.\n"), std::string::npos);
  const std::string wolf6 = build_prompt(game, Query{Query::Kind::kWolfKill, 6});
  EXPECT_NE(wolf6.find("Your fellow werewolves: player3.\n"), std::string::npos);
  EXPECT_EQ(wolf6.find("only werewolf"), std::string::npos);
}

TEST(AgentPrompts, VotePromptExactBytesWithStatementsQuoted) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  // Pinned speaking order 4, 3, 1, 0.
  ASSERT_EQ(game.step({say("I am four"), say("I am three"), say("I am one"), say("I am zero")}),
            StepStatus::kOk);
  // Voters are the living ascending: 0, 1, 3, 4. Build the wolf's vote
  // prompt: statements quoted verbatim in speaking order, own wolf vote
  // visible, self and the dead excluded from the legal choices.
  ASSERT_EQ(game.pending()[0], (Query{Query::Kind::kVote, 0}));
  const std::string expected =
      R"(You are player0 in a game of Werewolf with 5 players: player0, player1, player2, player3, player4.
Your role: werewolf.
You are the only werewolf.
Living players: player0, player1, player3, player4.

Events so far:
- Night 1 falls.
- player0 (werewolf) votes to kill player2.
- player2 died in the night.
- Day 1 begins.
- player4 says: "I am four"
- player3 says: "I am three"
- player1 says: "I am one"
- player0 says: "I am zero"

It is day 1. Vote to lynch one player.
Legal choices: player1, player3, player4.
Reply with exactly one of the legal choices and nothing else.)";
  EXPECT_EQ(build_prompt(game, game.pending()[0]), expected);
}

TEST(AgentPrompts, LynchVotesAndDeathsAppearInLaterNights) {
  auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  ASSERT_EQ(game.step({target(2), target(0)}), StepStatus::kOk);
  ASSERT_EQ(game.step({say("a"), say("b"), say("c"), say("d")}), StepStatus::kOk);
  // Voters 0, 1, 3, 4: lynch villager 3 (no tie).
  ASSERT_EQ(game.step({target(3), target(3), target(4), target(3)}), StepStatus::kOk);
  ASSERT_EQ(game.round(), 2u);
  ASSERT_EQ(game.pending()[0], (Query{Query::Kind::kWolfKill, 0}));
  const std::string prompt = build_prompt(game, game.pending()[0]);
  EXPECT_NE(prompt.find("- player0 votes to lynch player3.\n"), std::string::npos);
  EXPECT_NE(prompt.find("- player3 votes to lynch player4.\n"), std::string::npos);
  EXPECT_NE(prompt.find("- player3 was lynched by the village.\n"), std::string::npos);
  EXPECT_NE(prompt.find("- Night 2 falls.\n"), std::string::npos);
  EXPECT_NE(prompt.find("It is night 2. Choose one player to kill.\n"), std::string::npos);
  EXPECT_NE(prompt.find("Living players: player0, player1, player4.\n"), std::string::npos);
}

TEST(AgentPrompts, RetryAttemptsAppendDistinctSuffixes) {
  const auto game = *WerewolfGame::create(GameConfig{5, 1}, 0xDEADBEEF);
  const Query query = game.pending()[0];
  const std::string first = build_prompt(game, query);
  const std::string second = build_prompt(game, query, 1);
  const std::string third = build_prompt(game, query, 2);
  // Each retry is the original prompt plus a suffix naming the attempt,
  // so every attempt is a distinct response-cache key (an identical
  // retry prompt would replay the identical malformed completion from
  // the gateway cache forever).
  EXPECT_EQ(second, first + "\nThis is attempt 2: your previous reply was not a valid answer. "
                            "Follow the reply format exactly.");
  EXPECT_EQ(third, first + "\nThis is attempt 3: your previous reply was not a valid answer. "
                           "Follow the reply format exactly.");
  EXPECT_NE(second, third);
}

// Prompt bytes are a pure function of (game state, query, attempt): two
// identically seeded games produce identical prompts for every pending
// query, at the opening and mid-game.
TEST(AgentPrompts, IdenticalGamesProduceIdenticalPromptBytes) {
  const auto play = [] {
    auto game = *WerewolfGame::create(GameConfig{8, 1}, 0xDEADBEEF);
    EXPECT_EQ(game.step({target(0), target(1), target(4)}), StepStatus::kOk);
    std::vector<std::string> prompts;
    for (const Query& query : game.pending()) {
      prompts.push_back(build_prompt(game, query));
      prompts.push_back(build_prompt(game, query, 1));
    }
    return prompts;
  };
  const std::vector<std::string> first = play();
  const std::vector<std::string> second = play();
  ASSERT_EQ(first.size(), second.size());
  for (std::size_t i = 0; i < first.size(); ++i) {
    EXPECT_EQ(first[i], second[i]) << "prompt index " << i;
  }
}

} // namespace
} // namespace replayarena::arena

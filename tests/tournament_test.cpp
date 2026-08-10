#include "arena/match_replay.h"
#include "arena/tournament.h"
#include "arena/werewolf_game.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/request.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

// Tournament runner (issue #36, SPEC 5.1): everything derives from one
// tournament seed. Derived seeds and rosters are format (they decide
// which model sat where in a published tournament), so exact values
// recorded on macOS/arm64 are pinned and CI re-asserts them on Linux -
// the seeds.h pattern one level up.
namespace replayarena::arena {
namespace {

TournamentConfig test_config() {
  TournamentConfig config;
  config.models = {"alpha", "beta", "gamma"};
  config.match_count = 3;
  config.seed = 20260810;
  config.game = GameConfig{5, 1};
  config.gateway.worker_count = 2;
  return config;
}

TEST(Tournament, ConfigValidation) {
  TournamentConfig config = test_config();
  EXPECT_TRUE(tournament_config_valid(config));
  config.models.clear();
  EXPECT_FALSE(tournament_config_valid(config));
  config = test_config();
  config.models[1].clear();
  EXPECT_FALSE(tournament_config_valid(config));
  config = test_config();
  config.match_count = 0;
  EXPECT_FALSE(tournament_config_valid(config));
}

TEST(Tournament, MatchSeedsArePinnedAndDistinct) {
  EXPECT_EQ(tournament_match_seed(20260810, 0), 8016140468167573927ULL);
  EXPECT_EQ(tournament_match_seed(20260810, 1), 11335969786817174030ULL);
  EXPECT_EQ(tournament_match_seed(20260810, 2), 8559712664447223067ULL);
  EXPECT_NE(tournament_match_seed(20260810, 0), tournament_match_seed(20260810, 1));
  EXPECT_NE(tournament_match_seed(20260810, 0), tournament_match_seed(20260811, 0));
}

// Rosters cycle the models across the seats (counts as even as the seat
// count allows) and then shuffle per match, so seat assignment is
// seeded, covered, and different between matches.
TEST(Tournament, RostersArePinnedCycledAndShuffled) {
  const TournamentConfig config = test_config();
  const std::vector<std::vector<std::string>> rosters = {
      tournament_match_roster(config, 0),
      tournament_match_roster(config, 1),
      tournament_match_roster(config, 2),
  };
  for (const std::vector<std::string>& roster : rosters) {
    ASSERT_EQ(roster.size(), 5U);
    std::size_t alpha = 0;
    std::size_t beta = 0;
    std::size_t gamma = 0;
    for (const std::string& model : roster) {
      alpha += model == "alpha" ? 1 : 0;
      beta += model == "beta" ? 1 : 0;
      gamma += model == "gamma" ? 1 : 0;
    }
    EXPECT_EQ(alpha, 2U); // 5 seats, 3 models: cycle gives 2/2/1
    EXPECT_EQ(beta, 2U);
    EXPECT_EQ(gamma, 1U);
  }
  EXPECT_EQ(rosters[0], (std::vector<std::string>{"gamma", "beta", "alpha", "alpha", "beta"}));
  EXPECT_EQ(rosters[1], (std::vector<std::string>{"beta", "alpha", "beta", "alpha", "gamma"}));
}

class ScriptedBackend final : public Backend {
 public:
  using ReplyFn = std::function<std::string(const Request&)>;
  explicit ScriptedBackend(ReplyFn fn) : fn_(std::move(fn)) {}

  [[nodiscard]] std::vector<BackendResponse> execute(const Batch& batch) override {
    std::vector<BackendResponse> out;
    out.reserve(batch.requests.size());
    for (const Request& request : batch.requests) {
      out.push_back(BackendResponse{request.id, fn_(request)});
    }
    return out;
  }

 private:
  const ReplyFn fn_;
};

std::string cooperative_reply(const Request& request) {
  const std::string& prompt = request.prompt;
  if (prompt.find("Reply with only the statement text.") != std::string::npos) {
    return "Reply from " + request.model + ".";
  }
  const std::string marker = "Legal choices: ";
  const std::size_t start = prompt.find(marker) + marker.size();
  return prompt.substr(start, prompt.find_first_of(",.", start) - start);
}

std::vector<std::string> run_test_tournament(const TournamentConfig& config) {
  ScriptedBackend backend(cooperative_reply);
  SimulatedClock clock;
  std::vector<std::string> hashes;
  for (std::size_t i = 0; i < config.match_count; ++i) {
    std::ostringstream out;
    const TournamentMatchResult result = run_tournament_match(config, i, clock, backend, out);
    EXPECT_TRUE(result.result.completed) << "match " << i;

    const MatchReplayResult replayed = replay_match(std::move(out).str());
    EXPECT_EQ(replayed.verdict, MatchReplayVerdict::kClean)
        << "match " << i << ": " << replayed.detail;
    EXPECT_EQ(replayed.transcript_hash, result.transcript_hash) << "match " << i;
    EXPECT_TRUE(replayed.meta.has_value());
    EXPECT_EQ(replayed.meta->seat_models, tournament_match_roster(config, i)) << "match " << i;
    hashes.push_back(result.transcript_hash);
  }
  return hashes;
}

// The acceptance shape: every tournament trace verifies, rosters match
// the plan, and the same tournament seed reproduces the identical hash
// set while a different seed does not.
TEST(Tournament, TracesAllVerifyAndHashSetIsSeedDeterministic) {
  const TournamentConfig config = test_config();
  const std::vector<std::string> first = run_test_tournament(config);
  const std::vector<std::string> second = run_test_tournament(config);
  EXPECT_EQ(first, second);

  TournamentConfig other = test_config();
  other.seed = 999;
  EXPECT_NE(run_test_tournament(other), first);
}

TEST(Tournament, IndexRendersExactly) {
  TournamentConfig config = test_config();
  config.match_count = 2;
  std::vector<TournamentMatchResult> results(2);
  results[0].trace_name = "match-0.trace";
  results[0].result.completed = true;
  results[0].result.winner = Team::kVillage;
  results[0].result.rounds = 2;
  results[0].transcript_hash = "aaaa";
  results[1].trace_name = "match-1.trace";
  results[1].result.completed = false;
  EXPECT_EQ(render_tournament_index(config, results),
            "replayarena tournament index v1\n"
            "seed=20260810\n"
            "players=5\n"
            "models=alpha,beta,gamma\n"
            "matches=2\n"
            "match-0.trace winner=village rounds=2 sha256=aaaa\n"
            "match-1.trace INCOMPLETE\n");
}

} // namespace
} // namespace replayarena::arena

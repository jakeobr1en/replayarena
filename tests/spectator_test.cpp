#include "arena/game_events.h"
#include "arena/match_replay.h"
#include "arena/match_runner.h"
#include "arena/roles.h"
#include "arena/spectator.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/trace_recorder.h"

#include <cstddef>
#include <functional>
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

// Spectator rendering (issue #5 part 5c). Rendered text is what humans
// audit a match with, so the exact strings are pinned (the Prometheus-
// exposition reasoning one more time), and the acceptance criterion -
// live and replayed matches render identically - is asserted through
// the real record-then-reconstruct path.
namespace replayarena::arena {
namespace {

// A hand-built transcript exercising every event kind, including a
// tie-broken lynch. 5 players: player1 werewolf, player2 seer.
std::vector<GameEvent> sample_transcript() {
  const std::vector<Role> roles = {Role::kVillager, Role::kWerewolf, Role::kSeer, Role::kVillager,
                                   Role::kVillager};
  std::vector<GameEvent> events;
  events.emplace_back(RolesAssigned{roles});
  events.emplace_back(NightBegan{1});
  events.emplace_back(WolfVoteCast{1, 0});
  events.emplace_back(SeerInspected{2, 1, true});
  events.emplace_back(PlayerDied{0, DeathCause::kWolfKill, 1, false});
  events.emplace_back(DayBegan{1});
  events.emplace_back(StatementMade{1, "I am innocent."});
  events.emplace_back(VoteCast{1, 3});
  events.emplace_back(VoteCast{2, 1});
  events.emplace_back(VoteCast{3, 1});
  events.emplace_back(VoteCast{4, 1});
  events.emplace_back(PlayerDied{1, DeathCause::kLynch, 1, true});
  events.emplace_back(MatchEnded{Team::kVillage, 1});
  return events;
}

TEST(Spectator, DefaultViewHidesNightInformationExactly) {
  const std::string expected = "--- Night 1 ---\n"
                               "player0 died in the night. They were a villager.\n"
                               "--- Day 1 ---\n"
                               "player1 says: \"I am innocent.\"\n"
                               "player1 votes to lynch player3.\n"
                               "player2 votes to lynch player1.\n"
                               "player3 votes to lynch player1.\n"
                               "player4 votes to lynch player1.\n"
                               "player1 was lynched by the village. They were a werewolf.\n"
                               "The village wins in round 1.\n"
                               "Final roles: player0 villager, player1 werewolf, player2 seer, "
                               "player3 villager, player4 villager\n";
  EXPECT_EQ(render_transcript(sample_transcript(), /*omniscient=*/false), expected);
}

TEST(Spectator, OmniscientViewShowsEverythingExactly) {
  const std::string expected = "Roles: player0 villager, player1 werewolf, player2 seer, "
                               "player3 villager, player4 villager\n"
                               "--- Night 1 ---\n"
                               "player1 (werewolf) votes to kill player0.\n"
                               "player2 (seer) inspects player1: werewolf.\n"
                               "player0 died in the night. They were a villager.\n"
                               "--- Day 1 ---\n"
                               "player1 says: \"I am innocent.\"\n"
                               "player1 votes to lynch player3.\n"
                               "player2 votes to lynch player1.\n"
                               "player3 votes to lynch player1.\n"
                               "player4 votes to lynch player1.\n"
                               "player1 was lynched by the village. They were a werewolf. "
                               "(tie broken by seed)\n"
                               "The village wins in round 1.\n";
  EXPECT_EQ(render_transcript(sample_transcript(), /*omniscient=*/true), expected);
}

TEST(Spectator, EmptyOrHeaderlessTranscriptRendersEmpty) {
  EXPECT_EQ(render_transcript({}, false), "");
  EXPECT_EQ(render_transcript({GameEvent{NightBegan{1}}}, true), "");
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
    return "I have nothing to add.";
  }
  const std::string marker = "Legal choices: ";
  const std::size_t start = prompt.find(marker) + marker.size();
  return prompt.substr(start, prompt.find_first_of(",.", start) - start);
}

// Acceptance criterion 5: the live match and its replayed trace render
// identically, in both views. Rendering is a pure function of the
// transcript and reconstruction reproduces the transcript exactly, so
// this holds by construction - this test pins the construction.
TEST(Spectator, LiveAndReplayedMatchesRenderIdentically) {
  MatchConfig config;
  config.game = GameConfig{8, 1};
  config.master_seed = 0xDEADBEEF;
  config.gateway.worker_count = 2;

  ScriptedBackend backend(cooperative_reply);
  SimulatedClock clock;
  std::ostringstream out;
  TraceRecorder recorder(out, match_trace_header(config, "spectator-test"));
  const MatchResult live = run_match(config, clock, backend, &recorder);
  ASSERT_TRUE(live.completed);
  ASSERT_TRUE(recorder.ok());

  const MatchReplayResult replayed = replay_match(std::move(out).str());
  ASSERT_EQ(replayed.verdict, MatchReplayVerdict::kClean) << replayed.detail;

  const std::string live_view = render_transcript(live.transcript, false);
  EXPECT_FALSE(live_view.empty());
  EXPECT_EQ(live_view, render_transcript(replayed.transcript, false));
  EXPECT_EQ(render_transcript(live.transcript, true), render_transcript(replayed.transcript, true));
}

} // namespace
} // namespace replayarena::arena

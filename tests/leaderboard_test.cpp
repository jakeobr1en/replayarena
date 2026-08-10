#include "arena/leaderboard.h"
#include "arena/match_replay.h"
#include "arena/roles.h"
#include "arena/tournament.h"
#include "arena/werewolf_game.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/request.h"

#include <cstddef>
#include <functional>
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// Leaderboard aggregation (issue #36, SPEC 5.1): the tests pin the rule
// the feature exists for - only verified traces count, exclusions are
// named - plus exact output bytes and the no-float ordering.
namespace replayarena::arena {
namespace {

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
    return "Nothing to add.";
  }
  const std::string marker = "Legal choices: ";
  const std::size_t start = prompt.find(marker) + marker.size();
  return prompt.substr(start, prompt.find_first_of(",.", start) - start);
}

// A small recorded tournament as leaderboard input: (name, bytes) pairs.
std::vector<std::pair<std::string, std::string>> record_tournament_traces(std::size_t matches) {
  TournamentConfig config;
  config.models = {"alpha", "beta"};
  config.match_count = matches;
  config.seed = 20260810;
  config.game = GameConfig{6, 1};
  config.gateway.worker_count = 2;

  ScriptedBackend backend(cooperative_reply);
  SimulatedClock clock;
  std::vector<std::pair<std::string, std::string>> traces;
  for (std::size_t i = 0; i < matches; ++i) {
    std::ostringstream out;
    const TournamentMatchResult result = run_tournament_match(config, i, clock, backend, out);
    EXPECT_TRUE(result.result.completed);
    traces.emplace_back(result.trace_name, std::move(out).str());
  }
  return traces;
}

// The tallies must equal what direct inspection of each verified match
// (roster x roles x winner) says, seat by seat.
TEST(Leaderboard, TalliesMatchDirectSeatInspection) {
  const auto traces = record_tournament_traces(3);
  const Leaderboard board = build_leaderboard(traces);
  EXPECT_EQ(board.matches_counted, 3U);
  EXPECT_TRUE(board.excluded.empty());

  std::map<std::string, ModelTally> expected;
  for (const auto& [name, bytes] : traces) {
    const MatchReplayResult match = replay_match(bytes);
    ASSERT_EQ(match.verdict, MatchReplayVerdict::kClean);
    tally_match(expected, match);
  }
  std::size_t total_seats = 0;
  for (const LeaderboardEntry& entry : board.entries) {
    ASSERT_TRUE(expected.find(entry.model) != expected.end()) << entry.model;
    EXPECT_EQ(entry.tally, expected[entry.model]) << entry.model;
    total_seats += entry.tally.seats();
  }
  EXPECT_EQ(total_seats, 3U * 6U); // every seat of every match attributed
}

TEST(Leaderboard, OutputBytesAreDeterministic) {
  const auto traces = record_tournament_traces(2);
  auto reversed = traces;
  std::reverse(reversed.begin(), reversed.end());
  const Leaderboard first = build_leaderboard(traces);
  const Leaderboard second = build_leaderboard(reversed);
  EXPECT_EQ(render_leaderboard_text(first), render_leaderboard_text(second));
  EXPECT_EQ(render_leaderboard_json(first), render_leaderboard_json(second));
}

// The acceptance rule: a tampered trace is excluded AND reported, and
// the totals drop accordingly - never silently counted.
TEST(Leaderboard, TamperedTraceIsExcludedAndReported) {
  auto traces = record_tournament_traces(3);
  traces[1].second[traces[1].second.size() / 2] ^= 1;
  const Leaderboard board = build_leaderboard(traces);
  EXPECT_EQ(board.matches_counted, 2U);
  ASSERT_EQ(board.excluded.size(), 1U);
  EXPECT_EQ(board.excluded[0].name, "match-1.trace");
  EXPECT_FALSE(board.excluded[0].reason.empty());

  std::size_t total_seats = 0;
  for (const LeaderboardEntry& entry : board.entries) {
    total_seats += entry.tally.seats();
  }
  EXPECT_EQ(total_seats, 2U * 6U);
}

// v1 metadata carries no roster, so outcomes cannot be attributed:
// excluded with the documented reason, not guessed.
TEST(Leaderboard, RosterlessV1TraceIsExcluded) {
  auto traces = record_tournament_traces(1);
  // Downgrade the recording's metadata to v1 via the trace file API.
  TraceReader reader(traces[0].second);
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  std::vector<TraceRecord> records;
  for (;;) {
    TraceReadResult read = reader.next();
    if (read.status != TraceReadStatus::kOk) {
      break;
    }
    records.push_back(std::move(*read.record));
  }
  TraceAnnotation* note = std::get_if<TraceAnnotation>(&records.front());
  ASSERT_NE(note, nullptr);
  const std::optional<MatchMeta> meta = decode_match_meta_v2(note->value);
  ASSERT_TRUE(meta.has_value());
  note->key = std::string(kMatchMetaKeyV1);
  note->value = encode_match_meta_v1(*meta);
  std::ostringstream out;
  TraceWriter writer(out, *reader.header());
  for (const TraceRecord& record : records) {
    writer.write(record);
  }
  traces[0].second = std::move(out).str();

  const Leaderboard board = build_leaderboard(traces);
  EXPECT_EQ(board.matches_counted, 0U);
  ASSERT_EQ(board.excluded.size(), 1U);
  EXPECT_NE(board.excluded[0].reason.find("no seat roster"), std::string::npos);
}

TEST(Leaderboard, OrderingIsRateDescWithoutFloats) {
  Leaderboard board;
  board.entries = {
      {"low", ModelTally{0, 0, 3, 1}},    // 1/3
      {"high", ModelTally{1, 1, 2, 1}},   // 2/3
      {"tied-b", ModelTally{0, 0, 2, 1}}, // 1/2
      {"tied-a", ModelTally{2, 1, 2, 1}}, // 2/4 == 1/2, name breaks tie
      {"idle", ModelTally{}},             // no seats: last
  };
  // Re-sort through the public path: rebuild from a fake tally map is
  // internal, so sort the entries the way build_leaderboard does.
  std::sort(board.entries.begin(), board.entries.end(),
            [](const LeaderboardEntry& a, const LeaderboardEntry& b) {
              if (!leaderboard_detail::rate_equal(a.tally, b.tally)) {
                return leaderboard_detail::rate_greater(a.tally, b.tally);
              }
              return a.model < b.model;
            });
  std::vector<std::string> order;
  order.reserve(board.entries.size());
  for (const LeaderboardEntry& entry : board.entries) {
    order.push_back(entry.model);
  }
  EXPECT_EQ(order, (std::vector<std::string>{"high", "tied-a", "tied-b", "low", "idle"}));
}

TEST(Leaderboard, RenderingsArePinnedExactly) {
  Leaderboard board;
  board.matches_counted = 2;
  board.entries = {
      {"alpha", ModelTally{1, 1, 3, 2}},
      {"beta", ModelTally{1, 0, 3, 1}},
  };
  board.excluded = {{"bad.trace", "corrupt: trace is not readable"}};
  EXPECT_EQ(render_leaderboard_text(board),
            "replayarena leaderboard: 2 verified matches, 1 traces excluded\n"
            "alpha: overall 3/4 (75.0%), werewolf 1/1 (100.0%), village 2/3 (66.7%)\n"
            "beta: overall 1/4 (25.0%), werewolf 0/1 (0.0%), village 1/3 (33.3%)\n"
            "excluded bad.trace: corrupt: trace is not readable\n");
  EXPECT_EQ(render_leaderboard_json(board), "{\"matches_counted\":2,\"models\":["
                                            "{\"model\":\"alpha\",\"wolf_seats\":1,\"wolf_wins\":1,"
                                            "\"village_seats\":3,\"village_wins\":2},"
                                            "{\"model\":\"beta\",\"wolf_seats\":1,\"wolf_wins\":0,"
                                            "\"village_seats\":3,\"village_wins\":1}],"
                                            "\"excluded\":[{\"trace\":\"bad.trace\","
                                            "\"reason\":\"corrupt: trace is not readable\"}]}");
}

} // namespace
} // namespace replayarena::arena

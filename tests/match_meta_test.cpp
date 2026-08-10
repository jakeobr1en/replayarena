#include "arena/match_meta.h"
#include "arena/match_runner.h"
#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/replay.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"
#include "gateway/trace_recorder.h"

#include <cstddef>
#include <gtest/gtest.h>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// Match metadata annotation (issue #5 part 5a): the trace alone must
// carry what a reconstruction needs, and the annotation bytes are format
// (the trace-record-kind rule), so codec behavior is pinned exactly.
namespace replayarena::arena {
namespace {

TEST(MatchMeta, V1RoundTripsExactly) {
  const MatchMeta meta{GameConfig{8, 2}, 3, {}};
  const std::optional<MatchMeta> decoded = decode_match_meta_v1(encode_match_meta_v1(meta));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, meta);
}

TEST(MatchMeta, V2RoundTripsExactly) {
  const MatchMeta meta{GameConfig{5, 1}, 2, {"a", "b", "a", "c", "a"}};
  const std::optional<MatchMeta> decoded = decode_match_meta_v2(encode_match_meta_v2(meta));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, meta);
}

TEST(MatchMeta, EveryTruncatedValueIsRejected) {
  const std::string v1 = encode_match_meta_v1(MatchMeta{GameConfig{8, 2}, 3, {}});
  for (std::size_t cut = 0; cut < v1.size(); ++cut) {
    EXPECT_FALSE(decode_match_meta_v1(v1.substr(0, cut)).has_value()) << "v1 cut at " << cut;
  }
  const std::string v2 =
      encode_match_meta_v2(MatchMeta{GameConfig{5, 1}, 2, {"a", "b", "a", "c", "a"}});
  for (std::size_t cut = 0; cut < v2.size(); ++cut) {
    EXPECT_FALSE(decode_match_meta_v2(v2.substr(0, cut)).has_value()) << "v2 cut at " << cut;
  }
}

TEST(MatchMeta, TrailingBytesAreRejected) {
  EXPECT_FALSE(decode_match_meta_v1(encode_match_meta_v1(MatchMeta{GameConfig{8, 2}, 3, {}}) + '\0')
                   .has_value());
  EXPECT_FALSE(
      decode_match_meta_v2(
          encode_match_meta_v2(MatchMeta{GameConfig{5, 1}, 2, {"a", "b", "a", "c", "a"}}) + '\0')
          .has_value());
}

// A v2 roster must cover every seat: count disagreement is a broken
// trace, not a partial answer.
TEST(MatchMeta, V2RosterCountMismatchIsRejected) {
  MatchMeta meta{GameConfig{5, 1}, 2, {"a", "b"}};
  EXPECT_FALSE(decode_match_meta_v2(encode_match_meta_v2(meta)).has_value());
}

// The integration contract for 5b: a recorded match's trace opens with
// exactly one meta annotation whose decoded value is the match config,
// and the annotation does not disturb gateway replay.
TEST(MatchMeta, RecordedMatchTraceOpensWithDecodableMeta) {
  MatchConfig config;
  config.game = GameConfig{5, 1};
  config.master_seed = 0xC0FFEE;
  config.fallback.max_attempts = 1; // mock output never parses; defaults keep it fast
  config.gateway.worker_count = 2;
  config.gateway.queue_capacity = 64;

  MockBackend backend(42);
  SimulatedClock clock;
  std::ostringstream out;
  TraceRecorder recorder(out, match_trace_header(config, "match-meta-test"));
  const MatchResult result = run_match(config, clock, backend, &recorder);
  ASSERT_TRUE(result.completed);
  ASSERT_TRUE(recorder.ok());

  TraceReader reader(std::move(out).str());
  ASSERT_EQ(reader.status(), TraceReadStatus::kOk);
  std::vector<TraceRecord> records;
  for (;;) {
    TraceReadResult read = reader.next();
    if (read.status != TraceReadStatus::kOk) {
      ASSERT_EQ(read.status, TraceReadStatus::kEndOfTrace);
      break;
    }
    records.push_back(std::move(*read.record));
  }

  ASSERT_FALSE(records.empty());
  const TraceAnnotation* first = std::get_if<TraceAnnotation>(&records.front());
  ASSERT_NE(first, nullptr) << "meta annotation must precede every gateway record";
  EXPECT_EQ(first->key, kMatchMetaKeyV2);
  const std::optional<MatchMeta> decoded = decode_match_meta_v2(first->value);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->game, config.game);
  EXPECT_EQ(decoded->max_attempts, config.fallback.max_attempts);
  // A uniform match still records the fully resolved roster.
  EXPECT_EQ(decoded->seat_models, std::vector<std::string>(5, "mock"));

  std::size_t annotations = 0;
  for (const TraceRecord& record : records) {
    annotations += std::holds_alternative<TraceAnnotation>(record) ? 1 : 0;
  }
  EXPECT_EQ(annotations, 1u);
}

TEST(MatchMeta, AnnotatedMatchTraceStillReplaysClean) {
  MatchConfig config;
  config.game = GameConfig{5, 1};
  config.master_seed = 0xC0FFEE;
  config.fallback.max_attempts = 1;
  config.gateway.worker_count = 2;
  config.gateway.queue_capacity = 64;

  MockBackend backend(42);
  SimulatedClock clock;
  std::ostringstream out;
  TraceRecorder recorder(out, match_trace_header(config, "match-meta-test"));
  const MatchResult result = run_match(config, clock, backend, &recorder);
  ASSERT_TRUE(result.completed);
  EXPECT_EQ(replay_trace(std::move(out).str()).verdict, ReplayVerdict::kClean);
}

} // namespace
} // namespace replayarena::arena

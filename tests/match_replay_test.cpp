#include "arena/agent_parser.h"
#include "arena/match_replay.h"
#include "arena/match_runner.h"
#include "arena/transcript.h"
#include "arena/werewolf_game.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"
#include "gateway/trace_recorder.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// Match reconstruction tests (issue #5 part 5b): the acceptance claim is
// that a recorded match's trace ALONE rebuilds the exact transcript the
// live run produced - same events, same stats, same hash - and that
// tampering is caught at the right layer (response bytes by the gateway
// replay, prompt bytes by the arena reconstruction).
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

// Same cooperative agent as the runner tests: echo the first legal
// choice from the prompt itself, so the full prompt -> reply -> parse
// loop is exercised.
std::string cooperative_reply(const Request& request) {
  const std::string& prompt = request.prompt;
  if (prompt.find("Reply with only the statement text.") != std::string::npos) {
    return "I have nothing to add.";
  }
  const std::string marker = "Legal choices: ";
  const std::size_t start = prompt.find(marker) + marker.size();
  return prompt.substr(start, prompt.find_first_of(",.", start) - start);
}

MatchConfig base_config(std::size_t players, std::uint64_t seed) {
  MatchConfig config;
  config.game = GameConfig{players, 1};
  config.master_seed = seed;
  config.gateway.worker_count = 2;
  config.gateway.queue_capacity = 64;
  return config;
}

struct RecordedMatch {
  MatchResult live;
  std::string trace;
};

RecordedMatch record_match(const MatchConfig& config, Backend& backend) {
  SimulatedClock clock;
  std::ostringstream out;
  TraceRecorder recorder(out, match_trace_header(config, "match-replay-test"));
  RecordedMatch recorded;
  recorded.live = run_match(config, clock, backend, &recorder);
  EXPECT_TRUE(recorder.ok());
  recorded.trace = std::move(out).str();
  return recorded;
}

// Reads a trace, lets the edit mutate its records, writes it back (the
// replay_test.cpp helper, reused for arena-level fault injection).
std::string rewrite(const std::string& bytes,
                    const std::function<void(std::vector<TraceRecord>&)>& edit) {
  TraceReader reader(bytes);
  EXPECT_EQ(reader.status(), TraceReadStatus::kOk);
  std::vector<TraceRecord> records;
  for (;;) {
    TraceReadResult result = reader.next();
    if (result.status != TraceReadStatus::kOk) {
      EXPECT_EQ(result.status, TraceReadStatus::kEndOfTrace);
      break;
    }
    records.push_back(std::move(*result.record));
  }
  edit(records);
  std::ostringstream out;
  TraceWriter writer(out, *reader.header());
  for (const TraceRecord& record : records) {
    writer.write(record);
  }
  return std::move(out).str();
}

void expect_reconstruction_matches_live(const RecordedMatch& recorded) {
  const MatchReplayResult result = replay_match(recorded.trace);
  ASSERT_EQ(result.verdict, MatchReplayVerdict::kClean) << result.detail;
  ASSERT_EQ(result.transcript.size(), recorded.live.transcript.size());
  for (std::size_t i = 0; i < result.transcript.size(); ++i) {
    EXPECT_EQ(result.transcript[i], recorded.live.transcript[i]) << "event index " << i;
  }
  EXPECT_EQ(result.winner, recorded.live.winner);
  EXPECT_EQ(result.rounds, recorded.live.rounds);
  EXPECT_EQ(result.stats, recorded.live.stats);
  EXPECT_EQ(result.transcript_hash, transcript_sha256(recorded.live.transcript));
}

// Acceptance criterion 2: same seed + same recorded responses ->
// byte-identical transcript.
TEST(MatchReplay, CooperativeMatchReconstructsIdenticalTranscript) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  ASSERT_TRUE(recorded.live.completed);
  ASSERT_EQ(recorded.live.stats.fallbacks, 0u);
  expect_reconstruction_matches_live(recorded);
}

// The retry loop reconstructs too: replies are garbage until the
// attempt-2 prompt, so the reconstruction must re-derive retry prompts
// (distinct cache keys) and burn attempts exactly as the live run did.
TEST(MatchReplay, RetriedMatchReconstructsExactly) {
  ScriptedBackend backend([](const Request& request) {
    if (request.prompt.find("Reply with only the statement text.") != std::string::npos ||
        request.prompt.find("This is attempt 2") != std::string::npos) {
      return cooperative_reply(request);
    }
    return std::string("hmm.");
  });
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  ASSERT_TRUE(recorded.live.completed);
  ASSERT_GT(recorded.live.stats.retries, 0u);
  expect_reconstruction_matches_live(recorded);
}

// Acceptance criterion 4: malformed output is visible in the trace and
// the fallback path reconstructs, attempt for attempt.
TEST(MatchReplay, FallbackMatchReconstructsExactly) {
  MockBackend backend(42);
  MatchConfig config = base_config(8, 0xBADC0FFE);
  config.fallback.max_attempts = 2;
  const RecordedMatch recorded = record_match(config, backend);
  ASSERT_TRUE(recorded.live.completed);
  ASSERT_GT(recorded.live.stats.fallbacks, 0u);
  expect_reconstruction_matches_live(recorded);
}

// Mixed-model matches (issue #36): different seats run different
// models, the backend behaves differently per model, and the trace
// still reconstructs transcript-, stats-, and roster-exact.
TEST(MatchReplay, MixedModelMatchReconstructsExactly) {
  ScriptedBackend backend([](const Request& request) {
    if (request.model == "mute") {
      return std::string(); // never parses; this seat always falls back
    }
    return cooperative_reply(request);
  });
  MatchConfig config = base_config(8, 0xDEADBEEF);
  config.fallback.max_attempts = 2;
  config.seat_models = {"coop", "mute", "coop", "mute", "coop", "mute", "coop", "coop"};
  const RecordedMatch recorded = record_match(config, backend);
  ASSERT_TRUE(recorded.live.completed);
  ASSERT_GT(recorded.live.stats.fallbacks, 0u); // the mute seats fell back
  expect_reconstruction_matches_live(recorded);

  const MatchReplayResult result = replay_match(recorded.trace);
  ASSERT_TRUE(result.meta.has_value());
  EXPECT_EQ(result.meta->seat_models, config.seat_models);
}

// A roster that does not cover every seat is an invalid config: nothing
// runs, nothing is recorded.
TEST(MatchReplay, InvalidSeatRosterRefusesToRun) {
  ScriptedBackend backend(cooperative_reply);
  SimulatedClock clock;
  MatchConfig config = base_config(8, 1);
  config.seat_models = {"a", "b"};
  EXPECT_FALSE(run_match(config, clock, backend).completed);
  config.seat_models = std::vector<std::string>(8, "a");
  config.seat_models[3].clear();
  EXPECT_FALSE(run_match(config, clock, backend).completed);
}

// Tampered model field: the roster check catches a recorded request
// whose model contradicts the seat assignment.
TEST(MatchReplay, TamperedArrivalModelIsAnArenaDivergence) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  const std::string tampered = rewrite(recorded.trace, [](std::vector<TraceRecord>& records) {
    for (TraceRecord& record : records) {
      if (TraceArrival* arrival = std::get_if<TraceArrival>(&record)) {
        if (arrival->request_id == 3) {
          arrival->model += "-tampered";
          return;
        }
      }
    }
    FAIL() << "no arrival with id 3";
  });
  const MatchReplayResult result = replay_match(tampered);
  EXPECT_EQ(result.verdict, MatchReplayVerdict::kDivergence);
  EXPECT_FALSE(result.gateway_divergence.has_value());
  EXPECT_NE(result.detail.find("model=mock-tampered"), std::string::npos) << result.detail;
}

// v1 metadata (no roster) still reconstructs: the committed demo trace
// predates the roster, and old traces must keep verifying. Synthesized
// by swapping a fresh recording's v2 annotation for its v1 encoding.
TEST(MatchReplay, V1MetadataStillReconstructs) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  const std::string downgraded = rewrite(recorded.trace, [](std::vector<TraceRecord>& records) {
    TraceAnnotation* note = std::get_if<TraceAnnotation>(&records.front());
    ASSERT_NE(note, nullptr);
    const std::optional<MatchMeta> meta = decode_match_meta_v2(note->value);
    ASSERT_TRUE(meta.has_value());
    note->key = std::string(kMatchMetaKeyV1);
    note->value = encode_match_meta_v1(*meta);
  });
  const MatchReplayResult result = replay_match(downgraded);
  ASSERT_EQ(result.verdict, MatchReplayVerdict::kClean) << result.detail;
  EXPECT_TRUE(result.meta->seat_models.empty());
  EXPECT_EQ(result.transcript.size(), recorded.live.transcript.size());
}

// Tampered prompt bytes: the gateway replay stays clean (prompts do not
// shape scheduling events), so the arena layer must catch it.
TEST(MatchReplay, TamperedPromptIsAnArenaDivergence) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  const std::string tampered = rewrite(recorded.trace, [](std::vector<TraceRecord>& records) {
    for (TraceRecord& record : records) {
      if (TraceArrival* arrival = std::get_if<TraceArrival>(&record)) {
        if (arrival->request_id == 3) {
          arrival->prompt[0] ^= 1;
          return;
        }
      }
    }
    FAIL() << "no arrival with id 3";
  });
  const MatchReplayResult result = replay_match(tampered);
  EXPECT_EQ(result.verdict, MatchReplayVerdict::kDivergence);
  EXPECT_FALSE(result.gateway_divergence.has_value());
  EXPECT_NE(result.detail.find("request 3"), std::string::npos) << result.detail;
  EXPECT_NE(result.detail.find("does not match the reconstruction"), std::string::npos);
}

// Tampered response bytes: caught below the arena, by the issue #4
// harness, because recorded outcomes no longer match replayed ones.
TEST(MatchReplay, TamperedReplyIsAGatewayDivergence) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  const std::string tampered = rewrite(recorded.trace, [](std::vector<TraceRecord>& records) {
    for (TraceRecord& record : records) {
      if (TraceCompletion* completion = std::get_if<TraceCompletion>(&record)) {
        completion->responses.front().output += "x";
        return;
      }
    }
    FAIL() << "no completion record";
  });
  const MatchReplayResult result = replay_match(tampered);
  EXPECT_EQ(result.verdict, MatchReplayVerdict::kDivergence);
  ASSERT_TRUE(result.gateway_divergence.has_value());
  EXPECT_EQ(result.gateway_divergence->component, "outcome");
}

// A clean gateway trace that never was a match: verifiable as a trace,
// not as a match.
TEST(MatchReplay, GatewayTraceWithoutMetaIsNotAMatch) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  const std::string stripped = rewrite(recorded.trace, [](std::vector<TraceRecord>& records) {
    ASSERT_TRUE(std::holds_alternative<TraceAnnotation>(records.front()));
    records.erase(records.begin());
  });
  const MatchReplayResult result = replay_match(stripped);
  EXPECT_EQ(result.verdict, MatchReplayVerdict::kCorrupt);
  EXPECT_NE(result.detail.find("no match metadata"), std::string::npos) << result.detail;
}

// A recording cut at a frame boundary reads as a valid shorter trace at
// the container layer (documented trace_file.h limit); the completeness
// check here is what refuses to pass it off as a verified match.
TEST(MatchReplay, TruncatedRecordingIsIncompleteNotClean) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  const std::string truncated = rewrite(recorded.trace, [](std::vector<TraceRecord>& records) {
    for (std::size_t i = 0; i < records.size(); ++i) {
      if (std::holds_alternative<TraceShutdownInput>(records[i])) {
        records.resize(i);
        return;
      }
    }
    FAIL() << "no shutdown record";
  });
  const MatchReplayResult result = replay_match(truncated);
  EXPECT_EQ(result.verdict, MatchReplayVerdict::kDivergence);
  EXPECT_NE(result.detail.find("no shutdown"), std::string::npos) << result.detail;
}

TEST(MatchReplay, CorruptBytesAreCorrupt) {
  ScriptedBackend backend(cooperative_reply);
  const RecordedMatch recorded = record_match(base_config(8, 0xDEADBEEF), backend);
  const MatchReplayResult result =
      replay_match(recorded.trace.substr(0, recorded.trace.size() / 2 + 1));
  EXPECT_EQ(result.verdict, MatchReplayVerdict::kCorrupt);
}

// The canonical transcript encoding is format: this hash was recorded on
// macOS/arm64 and CI re-asserts it on Linux/x86-64 (the committed-fixture
// pattern from issue #4). It moves only when the game, the seed
// derivation, or the encoding changes - all format changes.
TEST(MatchReplay, TranscriptHashIsPinnedAcrossPlatforms) {
  std::optional<WerewolfGame> game = WerewolfGame::create(GameConfig{5, 1}, 20260810);
  ASSERT_TRUE(game.has_value());
  while (!game->finished()) {
    std::vector<Answer> batch;
    for (const Query& query : game->pending()) {
      batch.push_back(default_answer(query, game->legal_targets(query)));
    }
    ASSERT_EQ(game->step(batch), StepStatus::kOk);
  }
  EXPECT_EQ(transcript_sha256(game->events()),
            "d93062946733e1dee6d5f20c9dfb2fab26abf28ab98c7709329c966f11afe812");
}

TEST(MatchReplay, DifferentSeedsProduceDifferentHashes) {
  const auto hash_for = [](std::uint64_t seed) {
    std::optional<WerewolfGame> game = WerewolfGame::create(GameConfig{5, 1}, seed);
    EXPECT_TRUE(game.has_value());
    while (!game->finished()) {
      std::vector<Answer> batch;
      for (const Query& query : game->pending()) {
        batch.push_back(default_answer(query, game->legal_targets(query)));
      }
      EXPECT_EQ(game->step(batch), StepStatus::kOk);
    }
    return transcript_sha256(game->events());
  };
  EXPECT_NE(hash_for(1), hash_for(2));
}

} // namespace
} // namespace replayarena::arena

#include "arena/game_events.h"
#include "arena/match_runner.h"
#include "arena/werewolf_game.h"
#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/replay.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <thread>
#include <variant>
#include <vector>

// The match runner (issue #5 part 4): full matches through the real
// threaded gateway. Gateway concurrency is real in every test; game
// determinism holds anyway because answers are position-matched, which
// is exactly the property these tests pin. SimulatedClock needs no
// stepping: the runner configs use max_wait = 0 (no time-triggered
// scheduler paths, the issue #3 integration-test rule) and deadlines
// are checked against a clock that never advances.
namespace replayarena::arena {
namespace {

// Serves replies computed by a function of the request. The function
// runs on worker-pool threads concurrently, so it must be pure or
// thread-safe.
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

// A cooperative agent that needs no game knowledge: statements get
// fixed text, target queries echo the first name from the prompt's
// "Legal choices:" line - the same choice default_answer makes, but
// arriving through the full prompt -> model -> parse path.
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

TEST(MatchRunner, RejectsInvalidGameConfig) {
  ScriptedBackend backend(cooperative_reply);
  SimulatedClock clock;
  const MatchResult result = run_match(base_config(4, 1), clock, backend);
  EXPECT_FALSE(result.completed);
  EXPECT_TRUE(result.transcript.empty());
}

// Acceptance criterion 1: a full N-agent match runs to a win condition
// with zero manual intervention, every model interaction through the
// gateway.
TEST(MatchRunner, CooperativeBackendMatchRunsToCompletion) {
  ScriptedBackend backend(cooperative_reply);
  SimulatedClock clock;
  const MatchResult result = run_match(base_config(8, 0xDEADBEEF), clock, backend);
  ASSERT_TRUE(result.completed);
  ASSERT_TRUE(result.winner.has_value());
  ASSERT_FALSE(result.transcript.empty());
  EXPECT_TRUE(std::holds_alternative<MatchEnded>(result.transcript.back()));
  EXPECT_EQ(result.stats.fallbacks, 0u);
  EXPECT_EQ(result.stats.retries, 0u);
  EXPECT_EQ(result.stats.submit_failures, 0u);
  EXPECT_EQ(result.stats.gateway_failures, 0u);
  EXPECT_EQ(result.stats.parse_failures, 0u);
  EXPECT_GT(result.stats.requests_submitted, 0u);
}

// Acceptance criterion 2 at the runner level: same seed, same reply
// function -> transcripts equal event by event, stats equal too.
TEST(MatchRunner, IdenticalRunsProduceIdenticalTranscripts) {
  const auto play = [] {
    ScriptedBackend backend(cooperative_reply);
    SimulatedClock clock;
    return run_match(base_config(8, 0xBADC0FFE), clock, backend);
  };
  const MatchResult first = play();
  const MatchResult second = play();
  ASSERT_TRUE(first.completed);
  ASSERT_TRUE(second.completed);
  ASSERT_EQ(first.transcript.size(), second.transcript.size());
  for (std::size_t i = 0; i < first.transcript.size(); ++i) {
    EXPECT_EQ(first.transcript[i], second.transcript[i]) << "event index " << i;
  }
  EXPECT_EQ(first.stats, second.stats);
  EXPECT_EQ(first.winner, second.winner);
}

// Acceptance criterion 3 sanity: different seeds -> different games.
TEST(MatchRunner, DifferentSeedsProduceDifferentTranscripts) {
  const auto play = [](std::uint64_t seed) {
    ScriptedBackend backend(cooperative_reply);
    SimulatedClock clock;
    return run_match(base_config(8, seed), clock, backend).transcript;
  };
  const std::vector<GameEvent> baseline = play(1);
  bool any_differ = false;
  for (std::uint64_t seed = 2; seed <= 6 && !any_differ; ++seed) {
    any_differ = play(seed) != baseline;
  }
  EXPECT_TRUE(any_differ);
}

// Bounded retry: target replies are garbage until the prompt carries
// the attempt-3 retry suffix, then cooperative. Every query resolves on
// its last attempt; no fallbacks.
TEST(MatchRunner, MalformedRepliesAreRetriedWithDistinctPrompts) {
  ScriptedBackend backend([](const Request& request) {
    if (request.prompt.find("Reply with only the statement text.") != std::string::npos) {
      return cooperative_reply(request);
    }
    if (request.prompt.find("This is attempt 3") == std::string::npos) {
      return std::string("I refuse to say.");
    }
    return cooperative_reply(request);
  });
  SimulatedClock clock;
  const MatchResult result = run_match(base_config(8, 0xDEADBEEF), clock, backend);
  ASSERT_TRUE(result.completed);
  EXPECT_EQ(result.stats.fallbacks, 0u);
  EXPECT_GT(result.stats.retries, 0u);
  EXPECT_GT(result.stats.parse_failures, 0u);
  EXPECT_EQ(result.stats.gateway_failures, 0u);
}

// Acceptance criterion 4: a backend that never says anything parseable
// (the deterministic mock, whose output is hash bytes) exhausts every
// attempt on target queries and the documented fallback answers them;
// the match still completes. Statement replies are free text, so the
// mock's output passes as statements and only target queries fall back.
TEST(MatchRunner, GarbageBackendFallsBackToDefaultsAndCompletes) {
  MockBackend backend(42);
  SimulatedClock clock;
  MatchConfig config = base_config(8, 0xDEADBEEF);
  config.fallback.max_attempts = 2;
  const MatchResult result = run_match(config, clock, backend);
  ASSERT_TRUE(result.completed);
  ASSERT_TRUE(result.winner.has_value());
  EXPECT_GT(result.stats.fallbacks, 0u);
  // Every fallback burned exactly max_attempts parse failures.
  EXPECT_EQ(result.stats.parse_failures, result.stats.fallbacks * 2);
}

// The end-to-end determinism gate (in CI from this PR on): a recorded
// match's gateway trace replays kClean, whatever the worker
// interleaving was, including a run with retries in it.
TEST(MatchRunner, RecordedMatchReplaysClean) {
  ScriptedBackend backend([](const Request& request) {
    if (request.prompt.find("Reply with only the statement text.") != std::string::npos ||
        request.prompt.find("This is attempt 2") != std::string::npos) {
      return cooperative_reply(request);
    }
    return std::string("hmm.");
  });
  SimulatedClock clock;
  const MatchConfig config = base_config(8, 0xDEADBEEF);
  std::ostringstream out;
  TraceRecorder recorder(out, match_trace_header(config, "match-runner-test"));
  const MatchResult result = run_match(config, clock, backend, &recorder);
  ASSERT_TRUE(result.completed);
  ASSERT_TRUE(recorder.ok());
  EXPECT_GT(result.stats.retries, 0u);

  const ReplayResult replay = replay_trace(out.str());
  EXPECT_EQ(replay.verdict, ReplayVerdict::kClean);
  ASSERT_TRUE(replay.header.has_value());
  EXPECT_EQ(replay.header->seed, config.master_seed);
  EXPECT_EQ(replay.header->config, Scheduler::effective_core_config(config.gateway));
}

// Load sanity (issue #5 test plan): a phase fans out all its queries in
// parallel through the real gateway on the real clock, with a backend
// that occupies workers long enough for batches to overlap. Everything
// completes inside its deadline; no fallback, no rejection. The sleep
// is the point of the test (real work on worker threads), which is why
// this is a real-SteadyClock integration test.
TEST(MatchRunner, ParallelFanOutMeetsDeadlinesOnRealClock) {
  ScriptedBackend backend([](const Request& request) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return cooperative_reply(request);
  });
  SteadyClock clock;
  MatchConfig config = base_config(8, 0xBADC0FFE);
  config.gateway.worker_count = 4;
  config.query_timeout = std::chrono::seconds(30);
  const MatchResult result = run_match(config, clock, backend);
  ASSERT_TRUE(result.completed);
  EXPECT_EQ(result.stats.fallbacks, 0u);
  EXPECT_EQ(result.stats.submit_failures, 0u);
  EXPECT_EQ(result.stats.gateway_failures, 0u);
  EXPECT_EQ(result.stats.parse_failures, 0u);
}

} // namespace
} // namespace replayarena::arena

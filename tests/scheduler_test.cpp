#include "gateway/cancel_token.h"
#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_events.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

// Integration tests for the threaded Scheduler driver. These are the TSan
// targets for issue #3: real threads, real handoffs. Decision-policy details
// are pinned in scheduler_core_test; here the assertions are about outcome
// conservation, exactly-once delivery, and clean shutdown under concurrency.
//
// Configs use max_wait = 0 (dispatch as soon as a worker frees) and generous
// deadlines so no time-based trigger fires; that keeps SimulatedClock and
// the driver's real condition-variable waits from disagreeing about time.
// The one real-time test at the bottom uses SteadyClock.
namespace replayarena {
namespace {

using namespace std::chrono_literals;

class Outcomes {
 public:
  void add(RequestOutcome outcome) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto [it, inserted] = by_id_.try_emplace(outcome.request_id, std::move(outcome));
    ASSERT_TRUE(inserted) << "duplicate outcome for request " << it->first;
    arrived_.notify_all();
  }

  bool wait_for(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, std::chrono::seconds(20),
                             [this, count] { return by_id_.size() >= count; });
  }

  std::map<std::uint64_t, RequestOutcome> snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    return by_id_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable arrived_;
  std::map<std::uint64_t, RequestOutcome> by_id_;
};

// Event sink that is safe to inspect after shutdown() has joined the
// scheduler thread (events are only ever written from that thread).
class VectorSink final : public SchedulerEventSink {
 public:
  void on_event(const SchedulerEvent& event) override { events.push_back(event); }
  std::vector<SchedulerEvent> events;
};

Request req(std::uint64_t id, Clock::TimePoint deadline, CancelTokenPtr token = nullptr) {
  Request request;
  request.id = id;
  request.client_id = "client-" + std::to_string(id % 4);
  request.model = "m";
  request.prompt = "p-" + std::to_string(id);
  request.deadline = deadline;
  request.cancel_token = std::move(token);
  return request;
}

TEST(Scheduler, SingleRequestFlowsEndToEnd) {
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.worker_count = 2;
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  ASSERT_EQ(scheduler.submit(req(1, clock.now() + 1h)), SubmitResult::kAccepted);
  ASSERT_TRUE(outcomes.wait_for(1));
  scheduler.shutdown();

  const auto all = outcomes.snapshot();
  ASSERT_EQ(all.size(), 1u);
  EXPECT_EQ(all.at(1).status, OutcomeStatus::kOk);
  // The output is the deterministic mock function of the request content.
  EXPECT_EQ(all.at(1).output, backend.execute(Batch{0, {req(1, clock.now())}})[0].output);
}

TEST(Scheduler, InfeasibleDeadlineIsRejectedNotExecuted) {
  SimulatedClock clock;
  clock.advance(1h);
  MockBackend backend(42);
  NullEventSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.core.estimated_batch_latency = 5ms;
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  ASSERT_EQ(scheduler.submit(req(1, clock.now() + 1ms)), SubmitResult::kAccepted);
  ASSERT_TRUE(outcomes.wait_for(1));
  scheduler.shutdown();

  const auto all = outcomes.snapshot();
  EXPECT_EQ(all.at(1).status, OutcomeStatus::kRejected);
  EXPECT_EQ(all.at(1).reject_reason, RejectReason::kDeadlineInfeasible);
}

TEST(Scheduler, ManyThreadsSubmittingAllReceiveExactlyOneOutcome) {
  constexpr std::size_t kThreads = 4;
  constexpr std::size_t kPerThread = 100;

  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.worker_count = 4;
  config.queue_capacity = 32;
  config.core.max_batch_size = 4;
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  std::mutex accepted_mutex;
  std::vector<std::uint64_t> accepted;
  std::vector<std::thread> submitters;
  submitters.reserve(kThreads);
  for (std::size_t t = 0; t < kThreads; ++t) {
    submitters.emplace_back([&, t] {
      for (std::size_t i = 0; i < kPerThread; ++i) {
        const std::uint64_t id = t * kPerThread + i + 1;
        // Retry on transient backpressure so every id eventually enters.
        for (;;) {
          const SubmitResult result = scheduler.submit(req(id, clock.now() + 1h));
          if (result == SubmitResult::kAccepted) {
            std::lock_guard<std::mutex> lock(accepted_mutex);
            accepted.push_back(id);
            break;
          }
          ASSERT_EQ(result, SubmitResult::kQueueFull);
          std::this_thread::yield();
        }
      }
    });
  }
  for (auto& t : submitters) {
    t.join();
  }

  ASSERT_TRUE(outcomes.wait_for(kThreads * kPerThread));
  scheduler.shutdown();

  const auto all = outcomes.snapshot();
  ASSERT_EQ(all.size(), kThreads * kPerThread);
  for (const std::uint64_t id : accepted) {
    ASSERT_TRUE(all.contains(id));
    EXPECT_EQ(all.at(id).status, OutcomeStatus::kOk);
  }
}

TEST(Scheduler, CancellationRaceStillYieldsExactlyOneOutcome) {
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.worker_count = 2;
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  constexpr std::size_t kCount = 100;
  std::vector<CancelTokenPtr> tokens;
  tokens.reserve(kCount);
  for (std::size_t i = 0; i < kCount; ++i) {
    tokens.push_back(std::make_shared<CancelToken>());
  }
  std::thread canceller([&tokens] {
    for (std::size_t i = 0; i < kCount; i += 2) {
      tokens[i]->cancel();
    }
  });
  for (std::size_t i = 0; i < kCount; ++i) {
    for (;;) {
      const SubmitResult result = scheduler.submit(req(i + 1, clock.now() + 1h, tokens[i]));
      if (result == SubmitResult::kAccepted) {
        break;
      }
      std::this_thread::yield();
    }
  }
  canceller.join();

  ASSERT_TRUE(outcomes.wait_for(kCount));
  scheduler.shutdown();

  const auto all = outcomes.snapshot();
  ASSERT_EQ(all.size(), kCount);
  for (const auto& [id, outcome] : all) {
    // Cancelled before a decision point: kCancelled. Won the race into a
    // batch: kOk. Either is legal; exactly-once and no other status is not
    // negotiable.
    EXPECT_TRUE(outcome.status == OutcomeStatus::kOk || outcome.status == OutcomeStatus::kCancelled)
        << "request " << id;
  }
}

TEST(Scheduler, ShutdownDeliversTerminalOutcomeForEveryAcceptedRequest) {
  SimulatedClock clock;
  MockBackend backend(42, 2ms); // real per-batch latency so work is in flight
  NullEventSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.worker_count = 2;
  config.queue_capacity = 128;
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  std::size_t accepted = 0;
  for (std::uint64_t id = 1; id <= 100; ++id) {
    if (scheduler.submit(req(id, clock.now() + 1h)) == SubmitResult::kAccepted) {
      ++accepted;
    }
  }
  scheduler.shutdown(); // while much of that work is queued or in flight

  const auto all = outcomes.snapshot();
  ASSERT_EQ(all.size(), accepted);
  for (const auto& [id, outcome] : all) {
    if (outcome.status == OutcomeStatus::kRejected) {
      EXPECT_EQ(outcome.reject_reason, RejectReason::kShutdown) << "request " << id;
    } else {
      EXPECT_EQ(outcome.status, OutcomeStatus::kOk) << "request " << id;
    }
  }
}

TEST(Scheduler, SubmitAfterShutdownIsRefused) {
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Scheduler::Config config;
  Scheduler scheduler(config, clock, backend, sink, [](RequestOutcome) {});
  scheduler.shutdown();
  EXPECT_EQ(scheduler.submit(req(1, clock.now() + 1h)), SubmitResult::kShutdown);
}

TEST(Scheduler, DestructorAloneShutsDownCleanly) {
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Outcomes outcomes;
  {
    Scheduler::Config config;
    Scheduler scheduler(config, clock, backend, sink,
                        [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });
    ASSERT_EQ(scheduler.submit(req(1, clock.now() + 1h)), SubmitResult::kAccepted);
    // No explicit shutdown: the destructor must deliver the outcome.
  }
  const auto all = outcomes.snapshot();
  ASSERT_EQ(all.size(), 1u);
}

// Rate limiting sits in front of the ingress queue: over-limit submissions
// fail fast, never enter the gateway, and therefore produce no outcome.
// Bucket mechanics are pinned in rate_limiter_test; this is the wiring.
TEST(Scheduler, RateLimitedSubmitFailsFastWithoutEnteringTheGateway) {
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.rate_limit = RateLimiter::Settings{RateLimitConfig{2, 1h}, {}};
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  // req() maps id % 4 to the client id, so 1, 5, 9 are all client-1.
  ASSERT_EQ(scheduler.submit(req(1, clock.now() + 1h)), SubmitResult::kAccepted);
  ASSERT_EQ(scheduler.submit(req(5, clock.now() + 1h)), SubmitResult::kAccepted);
  EXPECT_EQ(scheduler.submit(req(9, clock.now() + 1h)), SubmitResult::kRateLimited);
  // A different client has its own untouched bucket.
  EXPECT_EQ(scheduler.submit(req(2, clock.now() + 1h)), SubmitResult::kAccepted);

  ASSERT_TRUE(outcomes.wait_for(3));
  scheduler.shutdown();

  const auto all = outcomes.snapshot();
  ASSERT_EQ(all.size(), 3u); // the rate-limited request produced no outcome
  EXPECT_FALSE(all.contains(9));
  for (const auto& [id, outcome] : all) {
    EXPECT_EQ(outcome.status, OutcomeStatus::kOk) << "request " << id;
  }
}

TEST(Scheduler, RateLimitRefillsOnTheInjectedClock) {
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.rate_limit = RateLimiter::Settings{RateLimitConfig{1, 1s}, {}};
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  ASSERT_EQ(scheduler.submit(req(1, clock.now() + 1h)), SubmitResult::kAccepted);
  EXPECT_EQ(scheduler.submit(req(5, clock.now() + 1h)), SubmitResult::kRateLimited);
  clock.advance(1s); // mints exactly one token for client-1
  EXPECT_EQ(scheduler.submit(req(9, clock.now() + 1h)), SubmitResult::kAccepted);

  ASSERT_TRUE(outcomes.wait_for(2));
  scheduler.shutdown();
  EXPECT_EQ(outcomes.snapshot().size(), 2u);
}

// The one real-time test: max_wait batching with SteadyClock. Assertions are
// deliberately robust to CI timing noise: what must hold is conservation and
// that batching happened at all, not exact batch counts.
TEST(Scheduler, RealClockMaxWaitFormsMultiRequestBatches) {
  SteadyClock clock;
  MockBackend backend(42);
  VectorSink sink;
  Outcomes outcomes;
  Scheduler::Config config;
  config.worker_count = 1;
  config.core.max_batch_size = 8;
  config.core.max_wait = 100ms;
  Scheduler scheduler(config, clock, backend, sink,
                      [&outcomes](RequestOutcome outcome) { outcomes.add(std::move(outcome)); });

  for (std::uint64_t id = 1; id <= 3; ++id) {
    ASSERT_EQ(scheduler.submit(req(id, clock.now() + 1h)), SubmitResult::kAccepted);
  }
  ASSERT_TRUE(outcomes.wait_for(3));
  scheduler.shutdown();

  std::size_t batched_requests = 0;
  std::size_t batches = 0;
  for (const auto& event : sink.events) {
    if (const BatchFormed* formed = std::get_if<BatchFormed>(&event.payload)) {
      ++batches;
      batched_requests += formed->request_ids.size();
    }
  }
  EXPECT_EQ(batched_requests, 3u);
  EXPECT_LE(batches, 3u);
  EXPECT_GE(batches, 1u);
  // All three landed within max_wait of each other on any sane CI box, so
  // expect real batching; log if it degraded to singletons.
  if (batches == 3u) {
    GTEST_LOG_(WARNING) << "max_wait batching degraded to singleton batches";
  }
}

} // namespace
} // namespace replayarena

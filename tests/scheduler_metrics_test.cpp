#include "gateway/clock.h"
#include "gateway/metrics.h"
#include "gateway/mock_backend.h"
#include "gateway/rate_limiter.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_events.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Gateway instrumentation tests (issue #17 part 2). The load-bearing one is
// the invariance check: SPEC 4.5 requires metrics to be observational only,
// so the scheduler event stream must be identical with metrics on and off.
namespace replayarena {
namespace {

using namespace std::chrono_literals;

class OutcomeWaiter {
 public:
  void add() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++count_;
    arrived_.notify_all();
  }

  bool wait_for(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, std::chrono::seconds(20),
                             [this, count] { return count_ >= count; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable arrived_;
  std::size_t count_ = 0;
};

class VectorSink final : public SchedulerEventSink {
 public:
  void on_event(const SchedulerEvent& event) override { events.push_back(event); }
  std::vector<SchedulerEvent> events;
};

Request req(std::uint64_t id, Clock::TimePoint deadline) {
  Request request;
  request.id = id;
  request.client_id = "client";
  request.model = "m";
  request.prompt = "p-" + std::to_string(id);
  request.deadline = deadline;
  return request;
}

TEST(SchedulerMetrics, KnownWorkloadPopulatesInstruments) {
  constexpr std::size_t kCount = 5;
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  OutcomeWaiter outcomes;
  MetricsRegistry registry;
  Scheduler::Config config;
  config.worker_count = 2;
  {
    Scheduler scheduler(
        config, clock, backend, sink, [&outcomes](RequestOutcome) { outcomes.add(); }, &registry);
    for (std::uint64_t id = 1; id <= kCount; ++id) {
      ASSERT_EQ(scheduler.submit(req(id, clock.now() + 1h)), SubmitResult::kAccepted);
      ASSERT_TRUE(outcomes.wait_for(id)); // sequential: singleton batches
    }
  } // destructor runs shutdown

  EXPECT_EQ(registry.counter("gateway_requests_completed_total", "", {{"status", "ok"}}).value(),
            kCount);
  EXPECT_EQ(registry.gauge("gateway_queue_depth", "").value(), 0);

  Histogram& batch_size = registry.histogram("gateway_batch_size", "", {});
  EXPECT_EQ(batch_size.count(), kCount);
  EXPECT_DOUBLE_EQ(batch_size.sum(), static_cast<double>(kCount)); // all singletons

  // SimulatedClock never advanced: every latency is exactly zero seconds.
  Histogram& latency = registry.histogram("gateway_request_latency_seconds", "", {});
  EXPECT_EQ(latency.count(), kCount);
  EXPECT_DOUBLE_EQ(latency.sum(), 0.0);
}

TEST(SchedulerMetrics, RejectionsAndFrontDoorRefusalsCountByReason) {
  SimulatedClock clock;
  clock.advance(1h);
  MockBackend backend(42);
  NullEventSink sink;
  OutcomeWaiter outcomes;
  MetricsRegistry registry;
  Scheduler::Config config;
  config.core.estimated_batch_latency = 5ms;
  config.rate_limit = RateLimiter::Settings{RateLimitConfig{2, 1h}, {}};
  {
    Scheduler scheduler(
        config, clock, backend, sink, [&outcomes](RequestOutcome) { outcomes.add(); }, &registry);
    // Infeasible deadline: accepted at the front door, rejected by the core.
    ASSERT_EQ(scheduler.submit(req(1, clock.now() + 1ms)), SubmitResult::kAccepted);
    ASSERT_TRUE(outcomes.wait_for(1));
    // Second token spent, third submission over the bucket.
    ASSERT_EQ(scheduler.submit(req(2, clock.now() + 1h)), SubmitResult::kAccepted);
    ASSERT_EQ(scheduler.submit(req(3, clock.now() + 1h)), SubmitResult::kRateLimited);
    ASSERT_TRUE(outcomes.wait_for(2));
  }

  EXPECT_EQ(
      registry.counter("gateway_rejections_total", "", {{"reason", "deadline_infeasible"}}).value(),
      1u);
  EXPECT_EQ(
      registry.counter("gateway_submit_rejected_total", "", {{"reason", "rate_limited"}}).value(),
      1u);
  // Rejected requests never observe latency; only the one kOk outcome does.
  EXPECT_EQ(registry.histogram("gateway_request_latency_seconds", "", {}).count(), 1u);
  EXPECT_EQ(registry.counter("gateway_requests_completed_total", "", {{"status", "ok"}}).value(),
            1u);
}

// SPEC 4.5's determinism criterion: enabling metrics must not change
// scheduling behavior. Same workload, metrics on and off, and the recorded
// event streams must compare equal - same events, same order, same ticks.
TEST(SchedulerMetrics, EventStreamIsIdenticalWithMetricsOnAndOff) {
  const auto run = [](MetricsRegistry* metrics) {
    SimulatedClock clock;
    MockBackend backend(42);
    VectorSink sink;
    OutcomeWaiter outcomes;
    Scheduler::Config config;
    config.worker_count = 2;
    {
      Scheduler scheduler(
          config, clock, backend, sink, [&outcomes](RequestOutcome) { outcomes.add(); }, metrics);
      for (std::uint64_t id = 1; id <= 10; ++id) {
        EXPECT_EQ(scheduler.submit(req(id, clock.now() + 1h)), SubmitResult::kAccepted);
        // Draining between submissions makes the input sequence - and so
        // the event stream - deterministic across runs.
        EXPECT_TRUE(outcomes.wait_for(id));
      }
    }
    return std::move(sink.events);
  };

  MetricsRegistry registry;
  const std::vector<SchedulerEvent> with_metrics = run(&registry);
  const std::vector<SchedulerEvent> without_metrics = run(nullptr);
  ASSERT_FALSE(with_metrics.empty());
  EXPECT_EQ(with_metrics, without_metrics);
  // And the metrics run really did record: this was not an empty comparison.
  EXPECT_EQ(registry.counter("gateway_requests_completed_total", "", {{"status", "ok"}}).value(),
            10u);
}

} // namespace
} // namespace replayarena

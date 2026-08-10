// Benchmark harness for issue #3: measured numbers only, printed to stdout.
//
// Lives outside src/ on purpose: measurement requires reading the wall
// clock, and the SPEC.md section 6 wall-clock ban (and the grep that
// enforces it) covers gateway code under src/, not tooling.
//
// Scenarios:
//   1. baseline    - one-request-at-a-time synchronous backend calls; the
//                    naive gateway the scheduler is compared against.
//   2. scheduler   - the full driver (queue -> core -> workers) on the same
//                    workload and backend latency.
//   3. driver ceiling - end-to-end requests/sec with a zero-latency backend:
//                    what the single decision thread sustains including
//                    queue handoffs.
//   4. core ceiling - decisions/sec of the pure SchedulerCore alone, batch
//                    size 1 (the most decisions per request, i.e. the
//                    conservative ceiling).
//
// Build Release (-O3, NDEBUG) or the numbers are fiction.

#include "gateway/clock.h"
#include "gateway/metrics.h"
#include "gateway/mock_backend.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_recorder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace replayarena {
namespace {

using BenchClock = std::chrono::steady_clock;
using namespace std::chrono_literals;

double to_ms(BenchClock::duration d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

double percentile(std::vector<double> sorted, double q) {
  const auto idx = static_cast<std::size_t>(q * static_cast<double>(sorted.size() - 1));
  return sorted[idx];
}

Request make_request(std::uint64_t id, Clock::TimePoint deadline) {
  Request request;
  request.id = id;
  request.client_id = "bench";
  request.model = "m";
  request.prompt = "prompt-" + std::to_string(id);
  request.deadline = deadline;
  return request;
}

struct RunResult {
  std::size_t requests = 0;
  double seconds = 0.0;
  double throughput = 0.0; // requests/sec
  double p50_ms = 0.0;
  double p99_ms = 0.0;
  double mean_batch = 0.0; // 0 when not applicable
};

// Counts batch sizes without allocating on the decision path.
class CountingSink final : public SchedulerEventSink {
 public:
  void on_event(const SchedulerEvent& event) override {
    if (const BatchFormed* formed = std::get_if<BatchFormed>(&event.payload)) {
      ++batches_;
      batched_requests_ += formed->request_ids.size();
    }
  }
  [[nodiscard]] double mean_batch() const {
    return batches_ == 0 ? 0.0
                         : static_cast<double>(batched_requests_) / static_cast<double>(batches_);
  }

 private:
  std::size_t batches_ = 0;
  std::size_t batched_requests_ = 0;
};

// Per-request submit->outcome latency; slots are distinct per id, the
// counter is atomic, so recording is race-free without a lock.
class LatencyRecorder {
 public:
  LatencyRecorder(std::size_t n) : submit_at_(n + 1), latency_ms_(n + 1), target_(n) {}

  void submitted(std::uint64_t id) { submit_at_[id] = BenchClock::now(); }

  void completed(std::uint64_t id) {
    latency_ms_[id] = to_ms(BenchClock::now() - submit_at_[id]);
    if (done_.fetch_add(1, std::memory_order_acq_rel) + 1 == target_) {
      std::lock_guard<std::mutex> lock(mutex_);
      all_done_.notify_all();
    }
  }

  void wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    all_done_.wait(lock, [this] { return done_.load(std::memory_order_acquire) >= target_; });
  }

  [[nodiscard]] std::vector<double> sorted_latencies() const {
    std::vector<double> out(latency_ms_.begin() + 1, latency_ms_.end());
    std::sort(out.begin(), out.end());
    return out;
  }

 private:
  std::vector<BenchClock::time_point> submit_at_;
  std::vector<double> latency_ms_;
  const std::size_t target_;
  std::atomic<std::size_t> done_{0};
  std::mutex mutex_;
  std::condition_variable all_done_;
};

RunResult run_baseline(std::size_t n, Clock::Duration backend_latency) {
  MockBackend backend(1, backend_latency);
  std::vector<double> latencies;
  latencies.reserve(n);
  const auto start = BenchClock::now();
  for (std::uint64_t id = 1; id <= n; ++id) {
    const auto t0 = BenchClock::now();
    const auto responses = backend.execute(Batch{id, {make_request(id, Clock::TimePoint::max())}});
    latencies.push_back(to_ms(BenchClock::now() - t0));
    if (responses.size() != 1) {
      std::abort();
    }
  }
  const double seconds = std::chrono::duration<double>(BenchClock::now() - start).count();

  std::sort(latencies.begin(), latencies.end());
  RunResult result;
  result.requests = n;
  result.seconds = seconds;
  result.throughput = static_cast<double>(n) / seconds;
  result.p50_ms = percentile(latencies, 0.50);
  result.p99_ms = percentile(latencies, 0.99);
  return result;
}

RunResult run_scheduler(std::size_t n, Clock::Duration backend_latency, std::size_t workers,
                        std::size_t max_batch, Clock::Duration max_wait,
                        MetricsRegistry* metrics = nullptr, std::ostream* trace_out = nullptr) {
  SteadyClock clock;
  MockBackend backend(1, backend_latency);
  CountingSink sink;
  LatencyRecorder recorder(n);

  Scheduler::Config config;
  config.worker_count = workers;
  config.queue_capacity = 256;
  config.core.max_batch_size = max_batch;
  config.core.max_wait = max_wait;

  std::optional<TraceRecorder> trace_recorder;
  if (trace_out != nullptr) {
    TraceHeader header;
    header.config = Scheduler::effective_core_config(config);
    trace_recorder.emplace(*trace_out, header);
  }

  const auto start = BenchClock::now();
  {
    Scheduler scheduler(
        config, clock, backend, sink,
        [&recorder](RequestOutcome outcome) { recorder.completed(outcome.request_id); }, metrics,
        trace_recorder.has_value() ? &*trace_recorder : nullptr);
    const Clock::TimePoint deadline = clock.now() + std::chrono::minutes(10);
    for (std::uint64_t id = 1; id <= n; ++id) {
      // Timestamp per attempt: latency measures accepted -> outcome (the
      // gateway's service), not the client's own backpressure wait.
      for (;;) {
        recorder.submitted(id);
        if (scheduler.submit(make_request(id, deadline)) == SubmitResult::kAccepted) {
          break;
        }
        std::this_thread::yield();
      }
    }
    recorder.wait();
  } // scheduler shutdown via destructor, after all outcomes arrived
  const double seconds = std::chrono::duration<double>(BenchClock::now() - start).count();

  const auto latencies = recorder.sorted_latencies();
  RunResult result;
  result.requests = n;
  result.seconds = seconds;
  result.throughput = static_cast<double>(n) / seconds;
  result.p50_ms = percentile(latencies, 0.50);
  result.p99_ms = percentile(latencies, 0.99);
  result.mean_batch = sink.mean_batch();
  return result;
}

RunResult run_core_ceiling(std::size_t n) {
  NullEventSink sink;
  SchedulerConfig config;
  config.max_batch_size = 8;
  config.max_inflight_batches = 1;
  SchedulerCore core(config, sink);

  // Logical time: the core never reads a clock, so a fixed instant is valid.
  const Clock::TimePoint now = Clock::TimePoint{} + 1h;
  const Clock::TimePoint deadline = now + 1h;

  std::size_t completed = 0;
  const auto start = BenchClock::now();
  for (std::uint64_t id = 1; id <= n; ++id) {
    SchedulerStep step = core.on_arrival(make_request(id, deadline), now);
    for (Batch& batch : step.dispatches) {
      std::vector<BackendResponse> responses;
      responses.reserve(batch.requests.size());
      for (const Request& request : batch.requests) {
        responses.push_back(BackendResponse{request.id, "r"});
      }
      completed += responses.size();
      (void)core.on_completion(batch.id, std::move(responses), now);
    }
  }
  const double seconds = std::chrono::duration<double>(BenchClock::now() - start).count();
  if (completed != n) {
    std::abort();
  }

  RunResult result;
  result.requests = n;
  result.seconds = seconds;
  result.throughput = static_cast<double>(n) / seconds;
  return result;
}

void print_row(const char* name, const RunResult& r) {
  if (r.p99_ms > 0.0) {
    std::printf("%-24s %9zu req  %8.3f s  %12.0f req/s  p50 %7.3f ms  p99 %7.3f ms", name,
                r.requests, r.seconds, r.throughput, r.p50_ms, r.p99_ms);
  } else {
    std::printf("%-24s %9zu req  %8.3f s  %12.0f req/s", name, r.requests, r.seconds, r.throughput);
  }
  if (r.mean_batch > 0.0) {
    std::printf("  mean batch %.2f", r.mean_batch);
  }
  std::printf("\n");
}

} // namespace
} // namespace replayarena

int main() {
  using namespace replayarena;
  using namespace std::chrono_literals;

#ifdef NDEBUG
  std::printf("build: NDEBUG (optimized)\n");
#else
  std::printf("build: DEBUG - numbers below are NOT representative\n");
#endif
  std::printf("compiler: %s\n", __VERSION__);
  std::printf("hardware_concurrency: %u\n\n", std::thread::hardware_concurrency());

  // Workload: 2000 requests against a backend costing 2ms per batch call.
  // The mock's latency is per batch, which is exactly the property real
  // inference backends have (per-call overhead amortized by batching).
  std::printf("-- workload: 2000 requests, backend 2ms per batch call --\n");
  print_row("baseline (1-at-a-time)", run_baseline(2000, 2ms));
  print_row("scheduler w2 b8", run_scheduler(2000, 2ms, 2, 8, 1ms));
  print_row("scheduler w4 b8", run_scheduler(2000, 2ms, 4, 8, 1ms));

  // Ceilings: zero-latency backend, so the decision path is the load.
  // A discarded warm-up run first: the first ceiling-scale run in the
  // process pays cold-cache and page-fault costs that swamp the numbers
  // (measured: the first run in a process is ~40% slower than the rest,
  // whichever scenario goes first).
  std::printf("\n-- ceilings: zero-latency backend --\n");
  (void)run_scheduler(200000, {}, 2, 8, {});
  print_row("driver end-to-end", run_scheduler(200000, {}, 2, 8, {}));
  // Same run with a live MetricsRegistry: the delta is the full cost of
  // instrumentation on the decision path (issue #17 part 2).
  MetricsRegistry registry;
  print_row("driver + metrics", run_scheduler(200000, {}, 2, 8, {}, &registry));
  // Recording overhead (issue #4): same ceiling with a TraceRecorder
  // writing to a memory-backed stream, so the number is the cost of
  // serialization on the decision path, not of any particular disk.
  std::ostringstream trace_out;
  print_row("driver + recording", run_scheduler(200000, {}, 2, 8, {}, nullptr, &trace_out));
  std::printf("  (recorded trace: %.1f MB in memory)\n",
              static_cast<double>(trace_out.str().size()) / 1e6);
  print_row("core alone (batch=1)", run_core_ceiling(1000000));

  return 0;
}

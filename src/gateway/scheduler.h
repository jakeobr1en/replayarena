#pragma once

#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/request.h"
#include "gateway/request_queue.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"
#include "gateway/worker_pool.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace replayarena {

enum class SubmitResult : std::uint8_t {
  kAccepted,  // a terminal RequestOutcome will follow, exactly once
  kQueueFull, // ingress backpressure; the request never entered the gateway
  kShutdown,  // gateway is shutting down; the request never entered
};

// The threaded driver around SchedulerCore (issue #3).
//
// Division of labor, by construction: this class owns every blocking
// mechanism (the bounded ingress queue, the scheduler thread, the worker
// pool) and makes zero scheduling decisions. All inputs converge on one
// bounded MPSC queue - submissions from any thread, completions from
// workers, the shutdown command - and a single scheduler thread drains it,
// feeding the pure core and executing whatever the core returns. Timer
// waits use the core's next_wakeup() as the pop deadline, so even "when to
// wake up" is the core's decision.
//
// Outcomes are delivered through on_outcome from the scheduler thread, in
// decision order, exactly once per accepted request. Keep the callback
// cheap; it sits on the decision path.
//
// Shutdown protocol: submit() starts refusing, the core rejects all pending
// work (kShutdown), in-flight batches run to completion, then the queue is
// closed and drained. Completions can never race the queue close because
// the queue closes only after the last in-flight batch completed.
class Scheduler {
 public:
  struct Config {
    SchedulerConfig core; // max_inflight_batches is overridden with worker_count
    std::size_t worker_count = 2;
    std::size_t queue_capacity = 64;
  };
  using OutcomeFn = std::function<void(RequestOutcome)>;

  Scheduler(const Config& config, const Clock& clock, Backend& backend, SchedulerEventSink& events,
            OutcomeFn on_outcome)
      : clock_(clock),
        on_outcome_(std::move(on_outcome)),
        core_(core_config(config), events),
        queue_(config.queue_capacity),
        pool_(config.worker_count, backend,
              [this](std::uint64_t batch_id, std::vector<BackendResponse> responses) {
                // Indefinite push: a completion must never be dropped. See
                // the shutdown protocol above for why this cannot race close.
                (void)queue_.push(Input{BatchResult{batch_id, std::move(responses)}});
              }),
        thread_([this] { run(); }) {}

  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;
  ~Scheduler() { shutdown(); }

  // Thread-safe, non-blocking. kAccepted guarantees exactly one outcome.
  [[nodiscard]] SubmitResult submit(Request request) {
    if (!accepting_.load(std::memory_order_acquire)) {
      return SubmitResult::kShutdown;
    }
    switch (queue_.try_push(Input{std::move(request)})) {
    case PushResult::kOk:
      return SubmitResult::kAccepted;
    case PushResult::kQueueFull:
      return SubmitResult::kQueueFull;
    default:
      return SubmitResult::kShutdown;
    }
  }

  // Blocks until every accepted request has its terminal outcome and all
  // threads are joined. Idempotent, thread-safe.
  void shutdown() {
    std::lock_guard<std::mutex> lock(shutdown_mutex_);
    if (shutdown_done_) {
      return;
    }
    accepting_.store(false, std::memory_order_release);
    (void)queue_.push(Input{ShutdownCmd{}});
    thread_.join();
    pool_.stop();
    shutdown_done_ = true;
  }

 private:
  struct BatchResult {
    std::uint64_t batch_id = 0;
    std::vector<BackendResponse> responses;
  };
  struct ShutdownCmd {};
  using Input = std::variant<Request, BatchResult, ShutdownCmd>;

  static SchedulerConfig core_config(const Config& config) {
    SchedulerConfig core = config.core;
    core.max_inflight_batches = config.worker_count;
    return core;
  }

  void run() {
    bool stopping = false;
    for (;;) {
      const std::optional<Clock::TimePoint> wakeup = core_.next_wakeup(clock_.now());
      std::optional<Input> input = wakeup.has_value() ? queue_.pop(*wakeup) : queue_.pop();
      if (input.has_value()) {
        process(std::move(*input), stopping);
      } else if (!stopping) {
        act(core_.on_time(clock_.now())); // a timer trigger fired
      }
      if (stopping && core_.shutdown_complete()) {
        break;
      }
    }
    // Close and drain: submissions that raced in before accepting_ flipped
    // still deserve their terminal outcome (rejected: the core is already
    // shutting down). Completions cannot be here (in-flight count is zero).
    queue_.close();
    while (std::optional<Input> leftover = queue_.pop(Clock::TimePoint{})) {
      process(std::move(*leftover), stopping);
    }
  }

  void process(Input input, bool& stopping) {
    if (Request* request = std::get_if<Request>(&input)) {
      act(core_.on_arrival(std::move(*request), clock_.now()));
    } else if (BatchResult* completion = std::get_if<BatchResult>(&input)) {
      act(core_.on_completion(completion->batch_id, std::move(completion->responses),
                              clock_.now()));
    } else {
      stopping = true;
      act(core_.begin_shutdown());
    }
  }

  void act(SchedulerStep step) {
    for (Batch& batch : step.dispatches) {
      pool_.submit(std::move(batch));
    }
    for (RequestOutcome& outcome : step.outcomes) {
      on_outcome_(std::move(outcome));
    }
  }

  const Clock& clock_;
  const OutcomeFn on_outcome_;
  SchedulerCore core_; // touched by the scheduler thread only (after ctor)
  RequestQueue<Input> queue_;
  WorkerPool pool_;
  std::atomic<bool> accepting_{true};
  std::mutex shutdown_mutex_;
  bool shutdown_done_ = false;
  std::thread thread_; // last member: starts after everything it uses exists
};

} // namespace replayarena

#pragma once

#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/metrics.h"
#include "gateway/rate_limiter.h"
#include "gateway/request.h"
#include "gateway/request_queue.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace_recorder.h"
#include "gateway/worker_pool.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace replayarena {

enum class SubmitResult : std::uint8_t {
  kAccepted,    // a terminal RequestOutcome will follow, exactly once
  kQueueFull,   // ingress backpressure; the request never entered the gateway
  kRateLimited, // over the client's token bucket; the request never entered
  kShutdown,    // gateway is shutting down; the request never entered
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
// Queue reservation: the physical queue holds queue_capacity + worker_count
// + 1 slots, but submissions are capped at queue_capacity via
// try_push_if_below. The reserved worker_count + 1 slots belong to worker
// completions and the shutdown command, so a submission flood can never
// starve the control plane: at most worker_count completions are ever
// outstanding (one per in-flight batch), and completions free their slot as
// soon as the scheduler thread pops them. Without this reservation a
// spinning submitter outraces the workers' blocked push for every freed
// slot; the first benchmark run measured that as a 42-second p50.
//
// Rate limiting: when Config::rate_limit is engaged, submit() charges the
// client's token bucket before touching the queue, so an over-limit
// submission fails fast with kRateLimited and never consumes a queue slot
// or a scheduling decision (SPEC 4.4). If the queue then refuses an
// admitted request, its token is refunded.
//
// Tracing (SPEC 4.6): pass a TraceRecorder to record the run. The driver
// records every core input just before the core consumes it and every
// outcome as it is delivered, and rewires the core's event sink through
// the recorder (which forwards to the events argument, so an observer
// sink keeps working while recording). Everything is written from the
// scheduler thread in processing order - the order replay will re-feed.
//
// Metrics (SPEC 4.5): pass a MetricsRegistry to instrument the gateway;
// nullptr disables all metrics work. Instruments are updated with atomic
// operations from the threads that already own the data - queue depth and
// front-door rejections at submit(), everything else on the scheduler
// thread - so metrics never add a lock to any path. Latency is measured
// arrival-to-outcome on the scheduler thread (it excludes ingress queue
// wait, which the benchmarks measure separately) and observed only for
// completed requests. Metrics are observational: the event stream is
// byte-identical with metrics on and off, pinned by test.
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

    // Per-client rate limiting in front of the ingress queue (SPEC 4.4).
    // nullopt disables it. Rate-limited submissions never enter the queue,
    // so like ingress kQueueFull they are pre-gateway rejections and do
    // not appear in the decision-event stream.
    std::optional<RateLimiter::Settings> rate_limit;
  };
  using OutcomeFn = std::function<void(RequestOutcome)>;

  // The config the core actually runs with (max_inflight_batches is
  // overridden with worker_count). A trace header must snapshot THIS, so
  // replay reconstructs the recorded core, not the requested one.
  [[nodiscard]] static SchedulerConfig effective_core_config(const Config& config) {
    SchedulerConfig core = config.core;
    core.max_inflight_batches = config.worker_count;
    return core;
  }

  Scheduler(const Config& config, const Clock& clock, Backend& backend, SchedulerEventSink& events,
            OutcomeFn on_outcome, MetricsRegistry* metrics = nullptr,
            TraceRecorder* recorder = nullptr)
      : clock_(clock),
        on_outcome_(std::move(on_outcome)),
        core_(effective_core_config(config), wire_events(events, recorder)),
        arrival_capacity_(config.queue_capacity),
        // Registered before thread_ starts: the scheduler thread reads these.
        instruments_(register_instruments(metrics)),
        recorder_(recorder),
        queue_(config.queue_capacity + config.worker_count + 1),
        pool_(config.worker_count, backend,
              [this](std::uint64_t batch_id, std::vector<BackendResponse> responses) {
                // Indefinite push: a completion must never be dropped. See
                // the shutdown protocol above for why this cannot race close.
                (void)queue_.push(Input{BatchResult{batch_id, std::move(responses)}});
              }),
        thread_([this] { run(); }) {
    // Emplaced here rather than in the init list because RateLimiter is not
    // movable; safe because only submit() callers touch it, and they cannot
    // exist before construction completes.
    if (config.rate_limit.has_value()) {
      limiter_.emplace(clock, *config.rate_limit);
    }
  }

  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;
  ~Scheduler() { shutdown(); }

  // Thread-safe, non-blocking. kAccepted guarantees exactly one outcome.
  [[nodiscard]] SubmitResult submit(Request request) {
    if (!accepting_.load(std::memory_order_acquire)) {
      return SubmitResult::kShutdown;
    }
    std::string limited_client; // survives the move below, for refunds
    if (limiter_.has_value()) {
      if (!limiter_->try_acquire(request.client_id)) {
        count(instruments_.submit_rate_limited);
        return SubmitResult::kRateLimited;
      }
      limited_client = request.client_id;
    }
    switch (queue_.try_push_if_below(Input{std::move(request)}, arrival_capacity_)) {
    case PushResult::kOk:
      if (instruments_.queue_depth != nullptr) {
        instruments_.queue_depth->inc();
      }
      return SubmitResult::kAccepted;
    case PushResult::kQueueFull:
      // Tokens meter admitted work; backpressure must not double-charge.
      refund_if_limited(limited_client);
      count(instruments_.submit_queue_full);
      return SubmitResult::kQueueFull;
    default:
      refund_if_limited(limited_client);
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

  // Pointers into the registry; all null when metrics are disabled, so the
  // disabled path costs one null check per site.
  struct Instruments {
    Gauge* queue_depth = nullptr;
    Histogram* batch_size = nullptr;
    Histogram* latency_seconds = nullptr;
    Counter* completed_ok = nullptr;
    Counter* completed_cancelled = nullptr;
    Counter* rejected_infeasible = nullptr;
    Counter* rejected_queue_full = nullptr;
    Counter* rejected_shutdown = nullptr;
    Counter* submit_rate_limited = nullptr;
    Counter* submit_queue_full = nullptr;
  };

  static Instruments register_instruments(MetricsRegistry* registry) {
    if (registry == nullptr) {
      return {};
    }
    Instruments out;
    out.queue_depth =
        &registry->gauge("gateway_queue_depth", "Requests waiting in the ingress queue.");
    out.batch_size = &registry->histogram("gateway_batch_size", "Requests per dispatched batch.",
                                          {1, 2, 4, 8, 16, 32, 64});
    out.latency_seconds = &registry->histogram(
        "gateway_request_latency_seconds",
        "Arrival-to-outcome latency for completed requests, seconds.",
        {0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 2.5, 5.0, 10.0});
    out.completed_ok = &registry->counter("gateway_requests_completed_total",
                                          "Terminal outcomes by status.", {{"status", "ok"}});
    out.completed_cancelled =
        &registry->counter("gateway_requests_completed_total", "Terminal outcomes by status.",
                           {{"status", "cancelled"}});
    out.rejected_infeasible =
        &registry->counter("gateway_rejections_total", "Core rejections by reason.",
                           {{"reason", "deadline_infeasible"}});
    out.rejected_queue_full = &registry->counter(
        "gateway_rejections_total", "Core rejections by reason.", {{"reason", "queue_full"}});
    out.rejected_shutdown = &registry->counter(
        "gateway_rejections_total", "Core rejections by reason.", {{"reason", "shutdown"}});
    out.submit_rate_limited =
        &registry->counter("gateway_submit_rejected_total",
                           "Submissions refused at the front door, before entering the gateway.",
                           {{"reason", "rate_limited"}});
    out.submit_queue_full =
        &registry->counter("gateway_submit_rejected_total",
                           "Submissions refused at the front door, before entering the gateway.",
                           {{"reason", "queue_full"}});
    return out;
  }

  static void count(Counter* counter) {
    if (counter != nullptr) {
      counter->inc();
    }
  }

  // The core's sink is the recorder when recording (forwarding to the
  // user's sink), the user's sink otherwise. Wiring happens here, before
  // the scheduler thread exists, so the thread only ever sees it settled.
  static SchedulerEventSink& wire_events(SchedulerEventSink& events, TraceRecorder* recorder) {
    if (recorder == nullptr) {
      return events;
    }
    recorder->set_forward(events);
    return *recorder;
  }

  void refund_if_limited(const std::string& client_id) {
    if (limiter_.has_value()) {
      limiter_->refund(client_id);
    }
  }

  void run() {
    bool stopping = false;
    for (;;) {
      const std::optional<Clock::TimePoint> wakeup = core_.next_wakeup(clock_.now());
      std::optional<Input> input = wakeup.has_value() ? queue_.pop(*wakeup) : queue_.pop();
      if (input.has_value()) {
        process(std::move(*input), stopping);
      } else if (!stopping) {
        const Clock::TimePoint now = clock_.now(); // a timer trigger fired
        if (recorder_ != nullptr) {
          recorder_->record_time(now);
        }
        act(core_.on_time(now));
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
      const Clock::TimePoint now = clock_.now();
      if (recorder_ != nullptr) {
        recorder_->record_arrival(*request, now);
      }
      if (instruments_.queue_depth != nullptr) {
        instruments_.queue_depth->dec();
        arrival_times_.emplace(request->id, now);
      }
      act(core_.on_arrival(std::move(*request), now));
    } else if (BatchResult* completion = std::get_if<BatchResult>(&input)) {
      const Clock::TimePoint now = clock_.now();
      if (recorder_ != nullptr) {
        recorder_->record_completion(completion->batch_id, completion->responses, now);
      }
      act(core_.on_completion(completion->batch_id, std::move(completion->responses), now));
    } else {
      if (recorder_ != nullptr) {
        recorder_->record_shutdown();
      }
      stopping = true;
      act(core_.begin_shutdown());
    }
  }

  void act(SchedulerStep step) {
    for (Batch& batch : step.dispatches) {
      if (instruments_.batch_size != nullptr) {
        instruments_.batch_size->observe(static_cast<double>(batch.requests.size()));
      }
      pool_.submit(std::move(batch));
    }
    for (RequestOutcome& outcome : step.outcomes) {
      if (recorder_ != nullptr) {
        recorder_->record_outcome(outcome);
      }
      observe_outcome_metrics(outcome);
      on_outcome_(std::move(outcome));
    }
  }

  // Scheduler thread only, like arrival_times_.
  void observe_outcome_metrics(const RequestOutcome& outcome) {
    if (instruments_.queue_depth == nullptr) { // metrics disabled
      return;
    }
    const auto arrival = arrival_times_.find(outcome.request_id);
    switch (outcome.status) {
    case OutcomeStatus::kOk:
      instruments_.completed_ok->inc();
      if (arrival != arrival_times_.end()) {
        const std::chrono::duration<double> elapsed = clock_.now() - arrival->second;
        instruments_.latency_seconds->observe(elapsed.count());
      }
      break;
    case OutcomeStatus::kCancelled:
      instruments_.completed_cancelled->inc();
      break;
    case OutcomeStatus::kRejected:
      if (outcome.reject_reason == RejectReason::kDeadlineInfeasible) {
        instruments_.rejected_infeasible->inc();
      } else if (outcome.reject_reason == RejectReason::kQueueFull) {
        instruments_.rejected_queue_full->inc();
      } else {
        instruments_.rejected_shutdown->inc();
      }
      break;
    }
    if (arrival != arrival_times_.end()) {
      arrival_times_.erase(arrival);
    }
  }

  const Clock& clock_;
  const OutcomeFn on_outcome_;
  SchedulerCore core_; // touched by the scheduler thread only (after ctor)
  const std::size_t arrival_capacity_;
  const Instruments instruments_;
  TraceRecorder* const recorder_; // scheduler thread only (after wiring)
  // Arrival stamps for latency; scheduler thread only, populated iff
  // metrics are enabled.
  std::unordered_map<std::uint64_t, Clock::TimePoint> arrival_times_;
  std::optional<RateLimiter> limiter_; // engaged iff Config::rate_limit was
  RequestQueue<Input> queue_;
  WorkerPool pool_;
  std::atomic<bool> accepting_{true};
  std::mutex shutdown_mutex_;
  bool shutdown_done_ = false;
  std::thread thread_; // last member: starts after everything it uses exists
};

} // namespace replayarena

#pragma once

#include "gateway/clock.h"
#include "gateway/request.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"

#include <cstdint>
#include <ostream>
#include <vector>

namespace replayarena {

// Records a live gateway run to a trace stream (issue #4 part 2).
//
// The driver calls record_* for every core input just before feeding it to
// the core, and record_outcome for every terminal outcome; scheduler events
// arrive through the SchedulerEventSink interface because the driver wires
// the core's sink to this recorder (forwarding to the user's sink, which
// must keep observing events whether or not a trace is being taken). All
// of that happens on the single scheduler thread, in processing order, so
// the recorder needs no locking and the trace is written in exactly the
// order the core consumed inputs and emitted decisions - which is the
// order replay (part 3) will consume it.
//
// Single-thread contract: every method, and the underlying stream, is
// touched only by the scheduler thread once the Scheduler owns this
// recorder. Stream failures are sticky (ostream semantics) and surface
// through ok(); check it after shutdown - a trace that failed to write is
// detected, never silently treated as complete.
class TraceRecorder final : public SchedulerEventSink {
 public:
  TraceRecorder(std::ostream& out, const TraceHeader& header) : writer_(out, header) {}

  // Wired by the Scheduler to the user's sink before the scheduler thread
  // starts; may stay null when nothing else consumes events.
  void set_forward(SchedulerEventSink& forward) { forward_ = &forward; }

  void on_event(const SchedulerEvent& event) override {
    writer_.write(TraceRecord{TraceEvent{event}});
    if (forward_ != nullptr) {
      forward_->on_event(event);
    }
  }

  // Layered metadata (e.g. the arena's match config). Callers that own
  // the recorder call this BEFORE handing it to the Scheduler: once the
  // scheduler thread runs, the single-thread contract makes the stream
  // theirs alone.
  void record_annotation(std::string key, std::string value) {
    writer_.write(TraceRecord{TraceAnnotation{std::move(key), std::move(value)}});
  }

  void record_arrival(const Request& request, Clock::TimePoint now) {
    writer_.write(TraceRecord{TraceArrival{request.id, request.client_id, request.model,
                                           request.prompt, request.deadline, now}});
  }

  void record_completion(std::uint64_t batch_id, const std::vector<BackendResponse>& responses,
                         Clock::TimePoint now) {
    writer_.write(TraceRecord{TraceCompletion{batch_id, responses, now}});
  }

  void record_time(Clock::TimePoint now) { writer_.write(TraceRecord{TraceTimeInput{now}}); }

  void record_shutdown() { writer_.write(TraceRecord{TraceShutdownInput{}}); }

  void record_outcome(const RequestOutcome& outcome) {
    writer_.write(TraceRecord{TraceOutcome{outcome}});
  }

  [[nodiscard]] bool ok() const { return writer_.ok(); }

 private:
  TraceWriter writer_;
  SchedulerEventSink* forward_ = nullptr;
};

} // namespace replayarena

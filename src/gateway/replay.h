#pragma once

#include "gateway/cancel_token.h"
#include "gateway/clock.h"
#include "gateway/request.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"
#include "gateway/sha256.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace replayarena {

// Deterministic replay (issue #4 part 3, SPEC.md 4.6).
//
// Replay reconstructs a SchedulerCore from the trace header's config
// snapshot and feeds it the recorded inputs - arrivals, completions (the
// recorded response bytes stand in for a backend), time triggers, shutdown
// - each with its recorded timestamp. The core's emitted events and
// outcomes are compared record-by-record against what the trace holds. No
// threads, no clock, no backend: the recorded completion order IS the
// interleaving, which is the whole design bet (SPEC section 6).
//
// Cancellation replays from the decision stream: a RequestCancelled event
// in the recording pins which input's processing observed the cancel, so
// replay cancels that request's reconstructed token immediately before
// feeding that input. The core then observes exactly what the recorded
// core observed.
//
// Verdicts are disjoint on purpose (SPEC 4.6 exit codes): kCorrupt means
// the trace could not be read (TraceReader's verdict), kDivergence means
// the trace read fine but replay emitted something else, kClean means
// every record matched and replay emitted nothing extra.

enum class ReplayVerdict : std::uint8_t { kClean, kDivergence, kCorrupt };

struct ReplayDivergence {
  std::size_t record_index = 0; // 0-based, into the post-header record stream
  std::uint64_t tick = 0;       // recorded logical tick; 0 when not event-level
  std::string component;        // "scheduler" | "outcome" | "structure"
  std::string expected;         // what the recording holds at this point
  std::string actual;           // what replay produced
  std::string expected_sha256;
  std::string actual_sha256;
  std::vector<std::string> context; // trailing window of matched records, oldest first
};

struct ReplayResult {
  ReplayVerdict verdict = ReplayVerdict::kCorrupt;
  std::size_t records_matched = 0;
  std::optional<TraceHeader> header;
  std::optional<ReplayDivergence> divergence; // engaged iff kDivergence
};

namespace replay_detail {

constexpr inline std::size_t kContextWindow = 8;

inline std::string reject_reason_name(RejectReason reason) {
  switch (reason) {
  case RejectReason::kDeadlineInfeasible:
    return "deadline_infeasible";
  case RejectReason::kQueueFull:
    return "queue_full";
  case RejectReason::kRateLimited:
    return "rate_limited";
  case RejectReason::kShutdown:
    return "shutdown";
  }
  return "?";
}

inline std::string render_event(const SchedulerEvent& event) {
  std::string out = "tick=" + std::to_string(event.tick) + " ";
  std::visit(
      [&out](const auto& payload) {
        using P = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<P, RequestEnqueued>) {
          out += "RequestEnqueued{id=" + std::to_string(payload.request_id) +
                 " client=" + payload.client_id + "}";
        } else if constexpr (std::is_same_v<P, BatchFormed>) {
          out += "BatchFormed{batch=" + std::to_string(payload.batch_id) + " members=[";
          for (std::size_t i = 0; i < payload.request_ids.size(); ++i) {
            out += (i == 0 ? "" : ",") + std::to_string(payload.request_ids[i]);
          }
          out += "]}";
        } else if constexpr (std::is_same_v<P, BatchDispatched>) {
          out += "BatchDispatched{batch=" + std::to_string(payload.batch_id) + "}";
        } else if constexpr (std::is_same_v<P, BatchCompleted>) {
          out += "BatchCompleted{batch=" + std::to_string(payload.batch_id) + "}";
        } else if constexpr (std::is_same_v<P, RequestCompleted>) {
          out += "RequestCompleted{id=" + std::to_string(payload.request_id) + "}";
        } else if constexpr (std::is_same_v<P, RequestRejected>) {
          out += "RequestRejected{id=" + std::to_string(payload.request_id) +
                 " reason=" + reject_reason_name(payload.reason) + "}";
        } else {
          static_assert(std::is_same_v<P, RequestCancelled>);
          out += "RequestCancelled{id=" + std::to_string(payload.request_id) + "}";
        }
      },
      event.payload);
  return out;
}

inline std::string render_outcome(const RequestOutcome& outcome) {
  std::string out = "Outcome{id=" + std::to_string(outcome.request_id) + " status=";
  switch (outcome.status) {
  case OutcomeStatus::kOk:
    out += "ok output_bytes=" + std::to_string(outcome.output.size());
    break;
  case OutcomeStatus::kCancelled:
    out += "cancelled";
    break;
  case OutcomeStatus::kRejected:
    out += "rejected reason=" + (outcome.reject_reason.has_value()
                                     ? reject_reason_name(*outcome.reject_reason)
                                     : std::string("?"));
    break;
  }
  return out + "}";
}

inline std::string render_record(const TraceRecord& record) {
  return std::visit(
      [](const auto& r) -> std::string {
        using R = std::decay_t<decltype(r)>;
        if constexpr (std::is_same_v<R, TraceArrival>) {
          return "Arrival{id=" + std::to_string(r.request_id) + " client=" + r.client_id + "}";
        } else if constexpr (std::is_same_v<R, TraceCompletion>) {
          return "Completion{batch=" + std::to_string(r.batch_id) +
                 " responses=" + std::to_string(r.responses.size()) + "}";
        } else if constexpr (std::is_same_v<R, TraceTimeInput>) {
          return "TimeInput{}";
        } else if constexpr (std::is_same_v<R, TraceShutdownInput>) {
          return "ShutdownInput{}";
        } else if constexpr (std::is_same_v<R, TraceEvent>) {
          return "Event{" + render_event(r.event) + "}";
        } else if constexpr (std::is_same_v<R, TraceOutcome>) {
          return render_outcome(r.outcome);
        } else {
          static_assert(std::is_same_v<R, TraceAnnotation>);
          return "Annotation{key=" + r.key + " value_bytes=" + std::to_string(r.value.size()) + "}";
        }
      },
      record);
}

// Canonical fingerprint: hash of the record's on-disk encoding.
inline std::string record_sha256(const TraceRecord& record) {
  ByteWriter w;
  w.u8(static_cast<std::uint8_t>(record_kind(record)));
  std::visit([&w](const auto& r) { encode(w, r); }, record);
  return sha256_hex(std::move(w).take());
}

inline bool is_input(const TraceRecord& record) {
  return std::holds_alternative<TraceArrival>(record) ||
         std::holds_alternative<TraceCompletion>(record) ||
         std::holds_alternative<TraceTimeInput>(record) ||
         std::holds_alternative<TraceShutdownInput>(record);
}

class CaptureSink final : public SchedulerEventSink {
 public:
  void on_event(const SchedulerEvent& event) override { events.push_back(event); }
  std::deque<SchedulerEvent> events;
};

} // namespace replay_detail

inline ReplayResult replay_trace(const std::string& trace_bytes) {
  using namespace replay_detail;

  TraceReader reader(trace_bytes);
  ReplayResult result;
  result.header = reader.header();
  if (reader.status() != TraceReadStatus::kOk) {
    return result; // kCorrupt
  }

  std::vector<TraceRecord> records;
  for (;;) {
    TraceReadResult read = reader.next();
    if (read.status == TraceReadStatus::kEndOfTrace) {
      break;
    }
    if (read.status != TraceReadStatus::kOk) {
      return result; // kCorrupt: unreadable mid-stream
    }
    records.push_back(std::move(*read.record));
  }

  // Pre-pass: reconstruct a cancel token per arrival, and pin each recorded
  // RequestCancelled to the input whose processing emitted it (the most
  // recent input record before the event).
  std::map<std::uint64_t, CancelTokenPtr> tokens;
  std::map<std::size_t, std::vector<std::uint64_t>> cancel_before_input;
  std::size_t inputs_seen = 0;
  for (const TraceRecord& record : records) {
    if (is_input(record)) {
      ++inputs_seen;
      if (const TraceArrival* arrival = std::get_if<TraceArrival>(&record)) {
        tokens.emplace(arrival->request_id, std::make_shared<CancelToken>());
      }
    } else if (const TraceEvent* event = std::get_if<TraceEvent>(&record)) {
      if (const RequestCancelled* cancelled =
              std::get_if<RequestCancelled>(&event->event.payload)) {
        if (inputs_seen > 0) { // a cancel before any input cannot replay; diverges below
          cancel_before_input[inputs_seen - 1].push_back(cancelled->request_id);
        }
      }
    }
  }

  CaptureSink sink;
  SchedulerCore core(result.header->config, sink);
  std::deque<RequestOutcome> pending_outcomes;
  std::deque<std::string> context;
  std::size_t input_ordinal = 0;
  // Batches the replayed core has dispatched and not yet completed. The
  // core asserts (and in release builds would corrupt state) if fed a
  // completion for a batch it never dispatched - a live driver cannot do
  // that, but a tampered trace can, and replay is the untrusted-input
  // boundary. Such a record is a structural divergence, not a crash.
  std::set<std::uint64_t> outstanding_batches;

  const auto matched = [&](const std::string& rendered) {
    ++result.records_matched;
    context.push_back(rendered);
    if (context.size() > kContextWindow) {
      context.pop_front();
    }
  };

  const auto diverge = [&](std::size_t index, std::uint64_t tick, std::string component,
                           std::string expected, std::string actual, std::string expected_hash,
                           std::string actual_hash) {
    result.verdict = ReplayVerdict::kDivergence;
    result.divergence = ReplayDivergence{
        index,
        tick,
        std::move(component),
        std::move(expected),
        std::move(actual),
        std::move(expected_hash),
        std::move(actual_hash),
        {context.begin(), context.end()},
    };
    return result;
  };

  for (std::size_t i = 0; i < records.size(); ++i) {
    const TraceRecord& record = records[i];
    if (std::holds_alternative<TraceAnnotation>(record)) {
      // Annotations are data about the run, never inputs to it: replay
      // comparison strips them (SPEC section 6). Counted as matched so
      // record indices in reports stay aligned with the file.
      matched(render_record(record));
      continue;
    }
    if (const TraceEvent* expected = std::get_if<TraceEvent>(&record)) {
      if (sink.events.empty()) {
        return diverge(i, expected->event.tick, "scheduler", render_record(record),
                       "<replay emitted no event here>", record_sha256(record), sha256_hex(""));
      }
      const TraceRecord actual{TraceEvent{sink.events.front()}};
      if (!(sink.events.front() == expected->event)) {
        return diverge(i, expected->event.tick, "scheduler", render_record(record),
                       render_record(actual), record_sha256(record), record_sha256(actual));
      }
      sink.events.pop_front();
      matched(render_record(record));
    } else if (const TraceOutcome* expected_outcome = std::get_if<TraceOutcome>(&record)) {
      if (pending_outcomes.empty()) {
        return diverge(i, 0, "outcome", render_record(record), "<replay delivered no outcome here>",
                       record_sha256(record), sha256_hex(""));
      }
      const TraceRecord actual{TraceOutcome{pending_outcomes.front()}};
      if (!(pending_outcomes.front() == expected_outcome->outcome)) {
        return diverge(i, 0, "outcome", render_record(record), render_record(actual),
                       record_sha256(record), record_sha256(actual));
      }
      pending_outcomes.pop_front();
      matched(render_record(record));
    } else {
      // Input record. Everything replay emitted must have been consumed by
      // now; leftovers are events the recording does not contain.
      if (!sink.events.empty()) {
        const TraceRecord actual{TraceEvent{sink.events.front()}};
        return diverge(i, sink.events.front().tick, "scheduler", render_record(record),
                       "<extra replay event> " + render_record(actual), record_sha256(record),
                       record_sha256(actual));
      }
      if (!pending_outcomes.empty()) {
        const TraceRecord actual{TraceOutcome{pending_outcomes.front()}};
        return diverge(i, 0, "outcome", render_record(record),
                       "<extra replay outcome> " + render_record(actual), record_sha256(record),
                       record_sha256(actual));
      }
      const auto scheduled = cancel_before_input.find(input_ordinal);
      if (scheduled != cancel_before_input.end()) {
        for (const std::uint64_t id : scheduled->second) {
          const auto token = tokens.find(id);
          if (token != tokens.end()) {
            token->second->cancel();
          }
        }
      }
      SchedulerStep step;
      if (const TraceArrival* arrival = std::get_if<TraceArrival>(&record)) {
        Request request = arrival->to_request();
        request.cancel_token = tokens.at(arrival->request_id);
        step = core.on_arrival(std::move(request), arrival->now);
      } else if (const TraceCompletion* completion = std::get_if<TraceCompletion>(&record)) {
        if (outstanding_batches.erase(completion->batch_id) == 0) {
          return diverge(i, 0, "structure", "<completion for a batch this replay dispatched>",
                         render_record(record), sha256_hex(""), record_sha256(record));
        }
        step = core.on_completion(completion->batch_id, completion->responses, completion->now);
      } else if (const TraceTimeInput* time = std::get_if<TraceTimeInput>(&record)) {
        step = core.on_time(time->now);
      } else {
        step = core.begin_shutdown();
      }
      ++input_ordinal;
      for (const Batch& batch : step.dispatches) {
        outstanding_batches.insert(batch.id);
      }
      for (RequestOutcome& outcome : step.outcomes) {
        pending_outcomes.push_back(std::move(outcome));
      }
      matched(render_record(record));
    }
  }

  if (!sink.events.empty()) {
    const TraceRecord actual{TraceEvent{sink.events.front()}};
    return diverge(records.size(), sink.events.front().tick, "scheduler", "<end of trace>",
                   "<extra replay event> " + render_record(actual), sha256_hex(""),
                   record_sha256(actual));
  }
  if (!pending_outcomes.empty()) {
    const TraceRecord actual{TraceOutcome{pending_outcomes.front()}};
    return diverge(records.size(), 0, "outcome", "<end of trace>",
                   "<extra replay outcome> " + render_record(actual), sha256_hex(""),
                   record_sha256(actual));
  }

  result.verdict = ReplayVerdict::kClean;
  return result;
}

} // namespace replayarena

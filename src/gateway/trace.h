#pragma once

#include "gateway/clock.h"
#include "gateway/request.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace replayarena {

// Trace record model and canonical binary codec (issue #4, SPEC.md 4.6).
//
// A trace is the complete input and decision history of a gateway run:
// every core input (arrival, completion, time trigger, shutdown) with the
// timestamp the driver passed to the core, every emitted scheduler event,
// and every terminal outcome. Replay feeds the recorded inputs to a fresh
// SchedulerCore and compares what it emits against the recorded events and
// outcomes - worker completion order is an input record, so replay needs
// no threads and no clock (time is an argument; the core/driver split
// exists for exactly this).
//
// The encoding is canonical so identical histories are identical bytes on
// every platform: all integers little-endian fixed-width (explicit shifts,
// never memcpy of host-order values), strings length-prefixed (embedded
// NULs safe), timestamps as i64 nanoseconds since the clock epoch, enums
// as fixed u8 values that are part of the format contract.
//
// Annotations (kAnnotation) are the additive kind SPEC section 6 reserves:
// opaque key/value records that carry layered metadata (the arena's match
// config, future wall-time stamps) without the gateway format learning
// their meaning. Replay comparison strips them - an annotation is data
// ABOUT the run, never an input to it - and readers that do not know a
// key simply ignore that annotation. The format version stays unchanged
// because adding a kind is exactly the extension the framing was built
// for; traces without annotations are byte-identical to before.

constexpr inline std::uint32_t kTraceFormatVersion = 1;

// --- byte-level helpers -----------------------------------------------

class ByteWriter {
 public:
  void u8(std::uint8_t v) { out_.push_back(static_cast<char>(v)); }
  void u32(std::uint32_t v) { append_le(v); }
  void u64(std::uint64_t v) { append_le(v); }
  void i64(std::int64_t v) { append_le(static_cast<std::uint64_t>(v)); }
  void str(std::string_view s) {
    u64(s.size());
    out_.append(s);
  }
  [[nodiscard]] std::string take() && { return std::move(out_); }

 private:
  template <typename T>
  void append_le(T v) {
    for (std::size_t i = 0; i < sizeof(T); ++i) {
      out_.push_back(static_cast<char>((v >> (8 * i)) & 0xffU));
    }
  }
  std::string out_;
};

// Bounds-checked reader: any overrun sets failed() and makes every further
// read return a zero value, so decoders can read a full record and check
// failed() once at the end (no exceptions cross this boundary).
class ByteReader {
 public:
  explicit ByteReader(std::string_view data) : data_(data) {}

  std::uint8_t u8() { return read_le<std::uint8_t>(); }
  std::uint32_t u32() { return read_le<std::uint32_t>(); }
  std::uint64_t u64() { return read_le<std::uint64_t>(); }
  std::int64_t i64() { return static_cast<std::int64_t>(read_le<std::uint64_t>()); }
  std::string str() {
    const std::uint64_t size = u64();
    if (failed_ || size > data_.size() - pos_) {
      failed_ = true;
      return {};
    }
    std::string out(data_.substr(pos_, size));
    pos_ += size;
    return out;
  }

  [[nodiscard]] bool failed() const { return failed_; }
  [[nodiscard]] bool at_end() const { return pos_ == data_.size(); }

 private:
  template <typename T>
  T read_le() {
    if (failed_ || sizeof(T) > data_.size() - pos_) {
      failed_ = true;
      return T{};
    }
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
      v |= static_cast<std::uint64_t>(static_cast<unsigned char>(data_[pos_ + i])) << (8 * i);
    }
    pos_ += sizeof(T);
    return static_cast<T>(v);
  }

  std::string_view data_;
  std::size_t pos_ = 0;
  bool failed_ = false;
};

inline std::int64_t to_trace_ns(Clock::TimePoint t) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

inline Clock::TimePoint from_trace_ns(std::int64_t ns) {
  return Clock::TimePoint(
      std::chrono::duration_cast<Clock::Duration>(std::chrono::nanoseconds(ns)));
}

// --- record types ------------------------------------------------------

// Fixed on-disk values: part of the format contract, never renumbered.
enum class RecordKind : std::uint8_t {
  kHeader = 1,
  kArrival = 2,
  kCompletion = 3,
  kTimeInput = 4,
  kShutdownInput = 5,
  kEvent = 6,
  kOutcome = 7,
  kAnnotation = 8,
};

struct TraceHeader {
  std::uint32_t version = kTraceFormatVersion;
  std::uint64_t seed = 0;
  std::string git_hash;
  SchedulerConfig config; // snapshot: replay reconstructs the core from this
  friend bool operator==(const TraceHeader&, const TraceHeader&) = default;
};

// One core input: on_arrival(request, now). The cancel token is runtime
// state, not data; how cancellation observations replay is settled in the
// replay PR.
struct TraceArrival {
  std::uint64_t request_id = 0;
  std::string client_id;
  std::string model;
  std::string prompt;
  Clock::TimePoint deadline{};
  Clock::TimePoint now{};
  friend bool operator==(const TraceArrival&, const TraceArrival&) = default;

  [[nodiscard]] Request to_request() const {
    return Request{request_id, client_id, model, prompt, deadline, nullptr};
  }
};

// One core input: on_completion(batch_id, responses, now). Response bytes
// are recorded in full; replay serves them instead of calling a backend.
struct TraceCompletion {
  std::uint64_t batch_id = 0;
  std::vector<BackendResponse> responses;
  Clock::TimePoint now{};
  friend bool operator==(const TraceCompletion&, const TraceCompletion&) = default;
};

// One core input: on_time(now) - a timer trigger fired.
struct TraceTimeInput {
  Clock::TimePoint now{};
  friend bool operator==(const TraceTimeInput&, const TraceTimeInput&) = default;
};

// One core input: begin_shutdown().
struct TraceShutdownInput {
  friend bool operator==(const TraceShutdownInput&, const TraceShutdownInput&) = default;
};

struct TraceEvent {
  SchedulerEvent event;
  friend bool operator==(const TraceEvent&, const TraceEvent&) = default;
};

struct TraceOutcome {
  RequestOutcome outcome;
  friend bool operator==(const TraceOutcome&, const TraceOutcome&) = default;
};

// Layered metadata about the run: an opaque key/value pair. The key names
// the schema of the value bytes (e.g. the arena's match config); the
// gateway records and reads annotations without interpreting them, and
// replay comparison strips them (they are never core inputs).
struct TraceAnnotation {
  std::string key;
  std::string value;
  friend bool operator==(const TraceAnnotation&, const TraceAnnotation&) = default;
};

// Everything after the header. The header is not a member: it appears
// exactly once, first, and the reader surfaces it separately.
using TraceRecord = std::variant<TraceArrival, TraceCompletion, TraceTimeInput, TraceShutdownInput,
                                 TraceEvent, TraceOutcome, TraceAnnotation>;

// --- codec -------------------------------------------------------------

// Fixed on-disk event payload tags (independent of std::variant order).
constexpr inline std::uint8_t kEventEnqueued = 1;
constexpr inline std::uint8_t kEventBatchFormed = 2;
constexpr inline std::uint8_t kEventBatchDispatched = 3;
constexpr inline std::uint8_t kEventBatchCompleted = 4;
constexpr inline std::uint8_t kEventRequestCompleted = 5;
constexpr inline std::uint8_t kEventRequestRejected = 6;
constexpr inline std::uint8_t kEventRequestCancelled = 7;

inline void encode(ByteWriter& w, const TraceHeader& r) {
  w.u32(r.version);
  w.u64(r.seed);
  w.str(r.git_hash);
  w.u64(r.config.max_batch_size);
  w.u64(r.config.max_inflight_batches);
  w.i64(std::chrono::duration_cast<std::chrono::nanoseconds>(r.config.max_wait).count());
  w.i64(std::chrono::duration_cast<std::chrono::nanoseconds>(r.config.estimated_batch_latency)
            .count());
  w.i64(std::chrono::duration_cast<std::chrono::nanoseconds>(r.config.slack_margin).count());
  w.u64(r.config.max_pending);
}

inline bool decode(ByteReader& r, TraceHeader& out) {
  out.version = r.u32();
  out.seed = r.u64();
  out.git_hash = r.str();
  out.config.max_batch_size = static_cast<std::size_t>(r.u64());
  out.config.max_inflight_batches = static_cast<std::size_t>(r.u64());
  const auto ns = [](std::int64_t v) {
    return std::chrono::duration_cast<Clock::Duration>(std::chrono::nanoseconds(v));
  };
  out.config.max_wait = ns(r.i64());
  out.config.estimated_batch_latency = ns(r.i64());
  out.config.slack_margin = ns(r.i64());
  out.config.max_pending = static_cast<std::size_t>(r.u64());
  return !r.failed() && out.version == kTraceFormatVersion;
}

inline void encode(ByteWriter& w, const TraceArrival& r) {
  w.u64(r.request_id);
  w.str(r.client_id);
  w.str(r.model);
  w.str(r.prompt);
  w.i64(to_trace_ns(r.deadline));
  w.i64(to_trace_ns(r.now));
}

inline bool decode(ByteReader& r, TraceArrival& out) {
  out.request_id = r.u64();
  out.client_id = r.str();
  out.model = r.str();
  out.prompt = r.str();
  out.deadline = from_trace_ns(r.i64());
  out.now = from_trace_ns(r.i64());
  return !r.failed();
}

inline void encode(ByteWriter& w, const TraceCompletion& r) {
  w.u64(r.batch_id);
  w.u64(r.responses.size());
  for (const BackendResponse& response : r.responses) {
    w.u64(response.request_id);
    w.str(response.output);
  }
  w.i64(to_trace_ns(r.now));
}

inline bool decode(ByteReader& r, TraceCompletion& out) {
  out.batch_id = r.u64();
  const std::uint64_t count = r.u64();
  // No reserve from the untrusted count: a corrupt count fails on read,
  // not by allocating.
  for (std::uint64_t i = 0; i < count && !r.failed(); ++i) {
    BackendResponse response;
    response.request_id = r.u64();
    response.output = r.str();
    out.responses.push_back(std::move(response));
  }
  out.now = from_trace_ns(r.i64());
  return !r.failed();
}

inline void encode(ByteWriter& w, const TraceTimeInput& r) {
  w.i64(to_trace_ns(r.now));
}

inline bool decode(ByteReader& r, TraceTimeInput& out) {
  out.now = from_trace_ns(r.i64());
  return !r.failed();
}

inline void encode(ByteWriter&, const TraceShutdownInput&) {}

inline bool decode(ByteReader&, TraceShutdownInput&) {
  return true;
}

inline void encode(ByteWriter& w, const TraceEvent& r) {
  w.u64(r.event.tick);
  std::visit(
      [&w](const auto& payload) {
        using P = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<P, RequestEnqueued>) {
          w.u8(kEventEnqueued);
          w.u64(payload.request_id);
          w.str(payload.client_id);
        } else if constexpr (std::is_same_v<P, BatchFormed>) {
          w.u8(kEventBatchFormed);
          w.u64(payload.batch_id);
          w.u64(payload.request_ids.size());
          for (const std::uint64_t id : payload.request_ids) {
            w.u64(id);
          }
        } else if constexpr (std::is_same_v<P, BatchDispatched>) {
          w.u8(kEventBatchDispatched);
          w.u64(payload.batch_id);
        } else if constexpr (std::is_same_v<P, BatchCompleted>) {
          w.u8(kEventBatchCompleted);
          w.u64(payload.batch_id);
        } else if constexpr (std::is_same_v<P, RequestCompleted>) {
          w.u8(kEventRequestCompleted);
          w.u64(payload.request_id);
        } else if constexpr (std::is_same_v<P, RequestRejected>) {
          w.u8(kEventRequestRejected);
          w.u64(payload.request_id);
          w.u8(static_cast<std::uint8_t>(payload.reason));
        } else {
          static_assert(std::is_same_v<P, RequestCancelled>);
          w.u8(kEventRequestCancelled);
          w.u64(payload.request_id);
        }
      },
      r.event.payload);
}

inline bool decode_reject_reason(std::uint8_t v, RejectReason& out) {
  if (v > static_cast<std::uint8_t>(RejectReason::kShutdown)) {
    return false;
  }
  out = static_cast<RejectReason>(v);
  return true;
}

inline bool decode(ByteReader& r, TraceEvent& out) {
  out.event.tick = r.u64();
  const std::uint8_t tag = r.u8();
  switch (tag) {
  case kEventEnqueued: {
    RequestEnqueued payload;
    payload.request_id = r.u64();
    payload.client_id = r.str();
    out.event.payload = std::move(payload);
    break;
  }
  case kEventBatchFormed: {
    BatchFormed payload;
    payload.batch_id = r.u64();
    const std::uint64_t count = r.u64();
    for (std::uint64_t i = 0; i < count && !r.failed(); ++i) {
      payload.request_ids.push_back(r.u64());
    }
    out.event.payload = std::move(payload);
    break;
  }
  case kEventBatchDispatched:
    out.event.payload = BatchDispatched{r.u64()};
    break;
  case kEventBatchCompleted:
    out.event.payload = BatchCompleted{r.u64()};
    break;
  case kEventRequestCompleted:
    out.event.payload = RequestCompleted{r.u64()};
    break;
  case kEventRequestRejected: {
    RequestRejected payload;
    payload.request_id = r.u64();
    if (!decode_reject_reason(r.u8(), payload.reason)) {
      return false;
    }
    out.event.payload = payload;
    break;
  }
  case kEventRequestCancelled:
    out.event.payload = RequestCancelled{r.u64()};
    break;
  default:
    return false;
  }
  return !r.failed();
}

inline void encode(ByteWriter& w, const TraceOutcome& r) {
  w.u64(r.outcome.request_id);
  w.u8(static_cast<std::uint8_t>(r.outcome.status));
  w.str(r.outcome.output);
  w.u8(r.outcome.reject_reason.has_value() ? 1 : 0);
  if (r.outcome.reject_reason.has_value()) {
    w.u8(static_cast<std::uint8_t>(*r.outcome.reject_reason));
  }
}

inline bool decode(ByteReader& r, TraceOutcome& out) {
  out.outcome.request_id = r.u64();
  const std::uint8_t status = r.u8();
  if (status > static_cast<std::uint8_t>(OutcomeStatus::kRejected)) {
    return false;
  }
  out.outcome.status = static_cast<OutcomeStatus>(status);
  out.outcome.output = r.str();
  const std::uint8_t has_reason = r.u8();
  if (has_reason > 1) {
    return false;
  }
  if (has_reason == 1) {
    RejectReason reason{};
    if (!decode_reject_reason(r.u8(), reason)) {
      return false;
    }
    out.outcome.reject_reason = reason;
  }
  return !r.failed();
}

inline void encode(ByteWriter& w, const TraceAnnotation& r) {
  w.str(r.key);
  w.str(r.value);
}

inline bool decode(ByteReader& r, TraceAnnotation& out) {
  out.key = r.str();
  out.value = r.str();
  return !r.failed();
}

inline RecordKind record_kind(const TraceRecord& record) {
  return std::visit(
      [](const auto& r) {
        using R = std::decay_t<decltype(r)>;
        if constexpr (std::is_same_v<R, TraceArrival>) {
          return RecordKind::kArrival;
        } else if constexpr (std::is_same_v<R, TraceCompletion>) {
          return RecordKind::kCompletion;
        } else if constexpr (std::is_same_v<R, TraceTimeInput>) {
          return RecordKind::kTimeInput;
        } else if constexpr (std::is_same_v<R, TraceShutdownInput>) {
          return RecordKind::kShutdownInput;
        } else if constexpr (std::is_same_v<R, TraceEvent>) {
          return RecordKind::kEvent;
        } else if constexpr (std::is_same_v<R, TraceOutcome>) {
          return RecordKind::kOutcome;
        } else {
          static_assert(std::is_same_v<R, TraceAnnotation>);
          return RecordKind::kAnnotation;
        }
      },
      record);
}

} // namespace replayarena

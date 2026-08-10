#include "gateway/cancel_token.h"
#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/replay.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_core.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"
#include "gateway/trace_recorder.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

// Replay harness tests (issue #4 part 3). Two trace sources: real recorded
// runs through the threaded driver (the production path), and synthesized
// core-driven traces where multi-member batches are deterministic, used
// for the fault-injection acceptance cases (reordered batch, altered
// response byte, missing event, extra event).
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

Request req(std::uint64_t id, Clock::TimePoint deadline, CancelTokenPtr token = nullptr) {
  Request request;
  request.id = id;
  request.client_id = "client";
  request.model = "m";
  request.prompt = "p-" + std::to_string(id);
  request.deadline = deadline;
  request.cancel_token = std::move(token);
  return request;
}

// Records a real run through the threaded driver. cancel_ids are cancelled
// before their submission, so the core deterministically observes them at
// arrival.
std::string record_driver_run(std::size_t request_count,
                              const std::vector<std::uint64_t>& cancel_ids = {}) {
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink null_sink;
  OutcomeWaiter outcomes;
  Scheduler::Config config;
  config.worker_count = 2;

  TraceHeader header;
  header.seed = 7;
  header.git_hash = "test";
  header.config = Scheduler::effective_core_config(config);

  std::ostringstream out;
  TraceRecorder recorder(out, header);
  {
    Scheduler scheduler(
        config, clock, backend, null_sink, [&outcomes](RequestOutcome) { outcomes.add(); }, nullptr,
        &recorder);
    for (std::uint64_t id = 1; id <= request_count; ++id) {
      CancelTokenPtr token;
      const bool cancel = std::find(cancel_ids.begin(), cancel_ids.end(), id) != cancel_ids.end();
      if (cancel) {
        token = std::make_shared<CancelToken>();
        token->cancel();
      }
      EXPECT_EQ(scheduler.submit(req(id, clock.now() + 1h, std::move(token))),
                SubmitResult::kAccepted);
      EXPECT_TRUE(outcomes.wait_for(id));
    }
  }
  EXPECT_TRUE(recorder.ok());
  return std::move(out).str();
}

// Synthesizes a trace by driving the pure core directly, writing records
// exactly as the driver would (input before the core consumes it, events
// via the sink during, outcomes after). Deterministic multi-member batch:
// three arrivals accumulate under a long max_wait, a time trigger forms
// the batch, one completion finishes it.
std::string synthesize_batch_trace() {
  SchedulerConfig config;
  config.max_batch_size = 8;
  config.max_inflight_batches = 1;
  config.max_wait = 1s;

  TraceHeader header;
  header.git_hash = "synth";
  header.config = config;

  std::ostringstream out;
  TraceWriter writer(out, header);

  class WriterSink final : public SchedulerEventSink {
   public:
    explicit WriterSink(TraceWriter& writer) : writer_(writer) {}
    void on_event(const SchedulerEvent& event) override {
      writer_.write(TraceRecord{TraceEvent{event}});
    }

   private:
    TraceWriter& writer_;
  };
  WriterSink sink(writer);
  SchedulerCore core(config, sink);

  std::vector<Batch> dispatched;
  const auto feed = [&](const TraceRecord& input, const std::function<SchedulerStep()>& run) {
    writer.write(input);
    SchedulerStep step = run();
    for (Batch& batch : step.dispatches) {
      dispatched.push_back(std::move(batch));
    }
    for (const RequestOutcome& outcome : step.outcomes) {
      writer.write(TraceRecord{TraceOutcome{outcome}});
    }
  };

  const Clock::TimePoint t0 = Clock::TimePoint{} + 1h;
  for (std::uint64_t id = 1; id <= 3; ++id) {
    const TraceArrival arrival{id, "c", "m", "p-" + std::to_string(id), t0 + 1h, t0};
    feed(TraceRecord{arrival}, [&] { return core.on_arrival(arrival.to_request(), arrival.now); });
  }
  feed(TraceRecord{TraceTimeInput{t0 + 1s}}, [&] { return core.on_time(t0 + 1s); });
  EXPECT_EQ(dispatched.size(), 1u);
  EXPECT_EQ(dispatched[0].requests.size(), 3u); // the deterministic 3-member batch

  std::vector<BackendResponse> responses;
  for (const Request& request : dispatched[0].requests) {
    responses.push_back({request.id, "response-" + std::to_string(request.id)});
  }
  const TraceCompletion completion{dispatched[0].id, responses, t0 + 1s + 2ms};
  feed(TraceRecord{completion}, [&] {
    return core.on_completion(completion.batch_id, completion.responses, completion.now);
  });
  feed(TraceRecord{TraceShutdownInput{}}, [&] { return core.begin_shutdown(); });
  return std::move(out).str();
}

// Reads a trace, lets the edit mutate its records, writes it back.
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

TEST(Replay, RecordedDriverRunReplaysClean) {
  const std::string bytes = record_driver_run(10);
  const ReplayResult result = replay_trace(bytes);
  EXPECT_EQ(result.verdict, ReplayVerdict::kClean);
  EXPECT_FALSE(result.divergence.has_value());
  ASSERT_TRUE(result.header.has_value());
  EXPECT_EQ(result.header->seed, 7u);
  EXPECT_GT(result.records_matched, 30u); // 10 arrivals + events + outcomes + shutdown
}

TEST(Replay, RepeatedReplaysOfOneTraceStayClean) {
  const std::string bytes = record_driver_run(10);
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(replay_trace(bytes).verdict, ReplayVerdict::kClean) << "replay " << i;
  }
}

TEST(Replay, RunWithCancellationsReplaysClean) {
  const std::string bytes = record_driver_run(10, {2, 5, 8});
  const ReplayResult result = replay_trace(bytes);
  EXPECT_EQ(result.verdict, ReplayVerdict::kClean);
}

TEST(Replay, AnnotationsAnywhereInTheStreamAreStrippedFromComparison) {
  const std::string bytes = record_driver_run(5);
  const std::size_t original_matched = replay_trace(bytes).records_matched;
  // Front, middle, and tail: an annotation is data about the run, so its
  // position must never affect the verdict (SPEC section 6 stripping).
  const std::string annotated = rewrite(bytes, [](std::vector<TraceRecord>& records) {
    records.emplace_back(TraceAnnotation{"tail-note", ""});
    records.insert(records.begin() + static_cast<std::ptrdiff_t>(records.size() / 2),
                   TraceRecord{TraceAnnotation{"mid-note", std::string("\0v", 2)}});
    records.insert(records.begin(), TraceRecord{TraceAnnotation{"front-note", "value"}});
  });
  const ReplayResult result = replay_trace(annotated);
  EXPECT_EQ(result.verdict, ReplayVerdict::kClean);
  EXPECT_EQ(result.records_matched, original_matched + 3);
}

TEST(Replay, RacyMidFlightCancellationStillReplaysClean) {
  // The recording of a racy run is timing-dependent; replaying whatever
  // was recorded must be clean regardless of which way the race went.
  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink null_sink;
  OutcomeWaiter outcomes;
  Scheduler::Config config;
  config.worker_count = 2;
  TraceHeader header;
  header.config = Scheduler::effective_core_config(config);
  std::ostringstream out;
  TraceRecorder recorder(out, header);
  {
    Scheduler scheduler(
        config, clock, backend, null_sink, [&outcomes](RequestOutcome) { outcomes.add(); }, nullptr,
        &recorder);
    constexpr std::size_t kCount = 50;
    std::vector<CancelTokenPtr> tokens;
    for (std::size_t i = 0; i < kCount; ++i) {
      tokens.push_back(std::make_shared<CancelToken>());
    }
    std::thread canceller([&tokens] {
      for (std::size_t i = 0; i < tokens.size(); i += 2) {
        tokens[i]->cancel();
      }
    });
    for (std::uint64_t id = 1; id <= kCount; ++id) {
      for (;;) {
        if (scheduler.submit(req(id, clock.now() + 1h, tokens[id - 1])) ==
            SubmitResult::kAccepted) {
          break;
        }
        std::this_thread::yield();
      }
    }
    canceller.join();
    EXPECT_TRUE(outcomes.wait_for(kCount));
  }
  EXPECT_TRUE(recorder.ok());
  EXPECT_EQ(replay_trace(std::move(out).str()).verdict, ReplayVerdict::kClean);
}

TEST(Replay, SynthesizedBatchTraceReplaysClean) {
  EXPECT_EQ(replay_trace(synthesize_batch_trace()).verdict, ReplayVerdict::kClean);
}

// A tampered trace can hold a completion for a batch the core never
// dispatched; feeding it would trip the core's inflight assertion (and
// corrupt state in release builds). Replay is the untrusted-input
// boundary, so it must report structure divergence, never crash.
TEST(Replay, CompletionForUndispatchedBatchIsStructureDivergence) {
  const std::string bytes = record_driver_run(5);
  const std::string tampered = rewrite(bytes, [](std::vector<TraceRecord>& records) {
    for (TraceRecord& record : records) {
      if (TraceCompletion* completion = std::get_if<TraceCompletion>(&record)) {
        completion->batch_id += 9999;
        return;
      }
    }
    FAIL() << "no completion record";
  });
  const ReplayResult result = replay_trace(tampered);
  ASSERT_EQ(result.verdict, ReplayVerdict::kDivergence);
  EXPECT_EQ(result.divergence->component, "structure");
}

TEST(Replay, CorruptTraceIsCorruptionNotDivergence) {
  const std::string bytes = record_driver_run(3);
  const ReplayResult truncated = replay_trace(bytes.substr(0, bytes.size() - 3));
  EXPECT_EQ(truncated.verdict, ReplayVerdict::kCorrupt);
  EXPECT_FALSE(truncated.divergence.has_value());
  const ReplayResult garbage = replay_trace("not a trace");
  EXPECT_EQ(garbage.verdict, ReplayVerdict::kCorrupt);
}

TEST(Replay, ReorderedBatchMembersDiverge) {
  const std::string tampered = rewrite(synthesize_batch_trace(), [](auto& records) {
    for (TraceRecord& record : records) {
      TraceEvent* event = std::get_if<TraceEvent>(&record);
      if (event == nullptr) {
        continue;
      }
      if (BatchFormed* formed = std::get_if<BatchFormed>(&event->event.payload)) {
        ASSERT_GE(formed->request_ids.size(), 2u);
        std::swap(formed->request_ids[0], formed->request_ids[1]);
        return;
      }
    }
    FAIL() << "no BatchFormed event to tamper with";
  });
  const ReplayResult result = replay_trace(tampered);
  ASSERT_EQ(result.verdict, ReplayVerdict::kDivergence);
  ASSERT_TRUE(result.divergence.has_value());
  EXPECT_EQ(result.divergence->component, "scheduler");
  EXPECT_NE(result.divergence->expected_sha256, result.divergence->actual_sha256);
  EXPECT_NE(result.divergence->tick, 0u);
  EXPECT_NE(result.divergence->expected.find("BatchFormed"), std::string::npos);
  EXPECT_NE(result.divergence->actual.find("BatchFormed"), std::string::npos);
  EXPECT_FALSE(result.divergence->context.empty());
}

TEST(Replay, AlteredResponseByteDiverges) {
  const std::string tampered = rewrite(synthesize_batch_trace(), [](auto& records) {
    for (TraceRecord& record : records) {
      if (TraceCompletion* completion = std::get_if<TraceCompletion>(&record)) {
        ASSERT_FALSE(completion->responses.empty());
        completion->responses[0].output[0] ^= 0x01; // one flipped bit
        return;
      }
    }
    FAIL() << "no completion to tamper with";
  });
  const ReplayResult result = replay_trace(tampered);
  ASSERT_EQ(result.verdict, ReplayVerdict::kDivergence);
  ASSERT_TRUE(result.divergence.has_value());
  // The altered byte is an input; the events still match, but the outcome
  // built from it no longer matches the recorded outcome bytes.
  EXPECT_EQ(result.divergence->component, "outcome");
  EXPECT_NE(result.divergence->expected_sha256, result.divergence->actual_sha256);
}

TEST(Replay, MissingEventRecordDiverges) {
  const std::string tampered = rewrite(synthesize_batch_trace(), [](auto& records) {
    for (std::size_t i = 0; i < records.size(); ++i) {
      if (std::holds_alternative<TraceEvent>(records[i])) {
        records.erase(records.begin() + static_cast<std::ptrdiff_t>(i));
        return;
      }
    }
    FAIL() << "no event to remove";
  });
  const ReplayResult result = replay_trace(tampered);
  ASSERT_EQ(result.verdict, ReplayVerdict::kDivergence);
  EXPECT_EQ(result.divergence->component, "scheduler");
}

TEST(Replay, ExtraEventRecordDiverges) {
  const std::string tampered = rewrite(synthesize_batch_trace(), [](auto& records) {
    for (std::size_t i = 0; i < records.size(); ++i) {
      if (std::holds_alternative<TraceEvent>(records[i])) {
        records.insert(records.begin() + static_cast<std::ptrdiff_t>(i), records[i]);
        return;
      }
    }
    FAIL() << "no event to duplicate";
  });
  const ReplayResult result = replay_trace(tampered);
  ASSERT_EQ(result.verdict, ReplayVerdict::kDivergence);
  EXPECT_EQ(result.divergence->component, "scheduler");
}

TEST(Replay, DivergenceReportsTheFirstMismatchWithContext) {
  // Tamper with the LAST event; everything before it must have matched,
  // and the context window must hold the records leading up to it.
  std::size_t tampered_index = 0;
  const std::string tampered = rewrite(synthesize_batch_trace(), [&](auto& records) {
    for (std::size_t i = records.size(); i-- > 0;) {
      if (TraceEvent* event = std::get_if<TraceEvent>(&records[i])) {
        event->event.tick += 1000; // wrong tick, same payload
        tampered_index = i;
        return;
      }
    }
    FAIL() << "no event to tamper with";
  });
  const ReplayResult result = replay_trace(tampered);
  ASSERT_EQ(result.verdict, ReplayVerdict::kDivergence);
  EXPECT_EQ(result.divergence->record_index, tampered_index);
  EXPECT_EQ(result.records_matched, tampered_index);
  EXPECT_FALSE(result.divergence->context.empty());
}

} // namespace
} // namespace replayarena

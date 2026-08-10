#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_file.h"
#include "gateway/trace_recorder.h"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// Recording integration tests (issue #4 part 2): a live gateway run must
// produce a complete, readable trace whose event stream matches what an
// observer sink saw, and identical runs must produce identical bytes -
// the seed the replay harness (part 3) germinates from.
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

struct ParsedTrace {
  TraceHeader header;
  std::vector<TraceRecord> records;
};

ParsedTrace parse(const std::string& bytes) {
  TraceReader reader(bytes);
  EXPECT_EQ(reader.status(), TraceReadStatus::kOk);
  ParsedTrace out;
  out.header = reader.header().value();
  for (;;) {
    TraceReadResult result = reader.next();
    if (result.status == TraceReadStatus::kEndOfTrace) {
      break;
    }
    EXPECT_EQ(result.status, TraceReadStatus::kOk);
    if (result.status != TraceReadStatus::kOk) {
      break;
    }
    out.records.push_back(std::move(*result.record));
  }
  return out;
}

// Runs a fixed sequential workload with recording on; returns trace bytes
// and what the observer sink saw. Submit-then-wait keeps the input
// sequence deterministic, so two runs must record identical bytes.
std::pair<std::string, std::vector<SchedulerEvent>> record_run(std::size_t request_count) {
  SimulatedClock clock;
  MockBackend backend(42);
  VectorSink observer;
  OutcomeWaiter outcomes;
  Scheduler::Config config;
  config.worker_count = 2;

  TraceHeader header;
  header.seed = 7;
  header.git_hash = "test-hash";
  header.config = Scheduler::effective_core_config(config);

  std::ostringstream out;
  TraceRecorder recorder(out, header);
  {
    Scheduler scheduler(
        config, clock, backend, observer, [&outcomes](RequestOutcome) { outcomes.add(); }, nullptr,
        &recorder);
    for (std::uint64_t id = 1; id <= request_count; ++id) {
      EXPECT_EQ(scheduler.submit(req(id, clock.now() + 1h)), SubmitResult::kAccepted);
      EXPECT_TRUE(outcomes.wait_for(id));
    }
  } // destructor shuts down; the shutdown input lands in the trace
  EXPECT_TRUE(recorder.ok());
  return {std::move(out).str(), std::move(observer.events)};
}

TEST(TraceRecorder, LiveRunProducesACompleteReadableTrace) {
  constexpr std::size_t kCount = 10;
  const auto [bytes, observed_events] = record_run(kCount);
  const ParsedTrace trace = parse(bytes);

  EXPECT_EQ(trace.header.seed, 7u);
  EXPECT_EQ(trace.header.git_hash, "test-hash");
  EXPECT_EQ(trace.header.config.max_inflight_batches, 2u); // the effective config

  std::set<std::uint64_t> arrival_ids;
  std::map<std::uint64_t, RequestOutcome> outcomes;
  std::vector<SchedulerEvent> recorded_events;
  std::size_t completions = 0;
  std::size_t completed_responses = 0;
  std::size_t shutdowns = 0;
  for (const TraceRecord& record : trace.records) {
    if (const TraceArrival* arrival = std::get_if<TraceArrival>(&record)) {
      EXPECT_TRUE(arrival_ids.insert(arrival->request_id).second);
    } else if (const TraceCompletion* completion = std::get_if<TraceCompletion>(&record)) {
      ++completions;
      completed_responses += completion->responses.size();
    } else if (const TraceEvent* event = std::get_if<TraceEvent>(&record)) {
      recorded_events.push_back(event->event);
    } else if (const TraceOutcome* outcome = std::get_if<TraceOutcome>(&record)) {
      EXPECT_TRUE(outcomes.emplace(outcome->outcome.request_id, outcome->outcome).second)
          << "duplicate outcome record for request " << outcome->outcome.request_id;
    } else if (std::holds_alternative<TraceShutdownInput>(record)) {
      ++shutdowns;
    }
  }

  EXPECT_EQ(arrival_ids.size(), kCount);
  EXPECT_EQ(outcomes.size(), kCount); // exactly one outcome per accepted request
  for (const auto& [id, outcome] : outcomes) {
    EXPECT_EQ(outcome.status, OutcomeStatus::kOk) << "request " << id;
  }
  EXPECT_EQ(completed_responses, kCount); // every response's bytes are in the trace
  EXPECT_GE(completions, 1u);
  EXPECT_EQ(shutdowns, 1u);
  EXPECT_TRUE(std::holds_alternative<TraceShutdownInput>(
      *std::find_if(trace.records.begin(), trace.records.end(), [](const TraceRecord& r) {
        return std::holds_alternative<TraceShutdownInput>(r);
      })));

  // The recorded event stream is exactly what the observer sink saw:
  // recording forwards, and neither side drops or reorders.
  EXPECT_EQ(recorded_events, observed_events);
  EXPECT_FALSE(recorded_events.empty());
}

TEST(TraceRecorder, IdenticalRunsProduceIdenticalTraceBytes) {
  const auto [first_bytes, first_events] = record_run(10);
  const auto [second_bytes, second_events] = record_run(10);
  EXPECT_EQ(first_bytes, second_bytes);
  EXPECT_EQ(first_events, second_events);
}

TEST(TraceRecorder, ReportsStreamFailure) {
  std::ostringstream out;
  out.setstate(std::ios::badbit);
  TraceHeader header;
  TraceRecorder recorder(out, header);
  EXPECT_FALSE(recorder.ok());
}

} // namespace
} // namespace replayarena

#include "arena/match_replay.h"
#include "gateway/clock.h"
#include "gateway/mock_backend.h"
#include "gateway/replay.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace.h"
#include "gateway/trace_recorder.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>

// replayarena CLI (issue #4 part 3b; verify added in issue #5 part 5b).
//
//   replayarena replay <trace-file>
//     Replays a trace and reports the verdict. Exit codes per SPEC 4.6:
//     0 clean, 1 divergence, 2 corruption (including unreadable files).
//
//   replayarena verify <trace-file>
//     Verifies a recorded werewolf match: gateway replay must be clean
//     and the match must reconstruct from the recorded requests and
//     replies alone (prompt bytes re-derived and compared). Prints the
//     transcript hash. Same exit codes as replay.
//
//   replayarena record-fixture <trace-file>
//     Records the canonical fixture workload (deterministic mock-backend
//     run with cancellations) to a trace file. Regenerates the committed
//     CI fixture; identical code produces identical bytes on every
//     platform, so a regenerated fixture only differs when behavior does.
namespace {

using namespace replayarena;

int run_replay(const char* path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "replay: cannot read %s\n", path);
    return 2;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const ReplayResult result = replay_trace(std::move(buffer).str());

  switch (result.verdict) {
  case ReplayVerdict::kClean:
    std::printf("clean: %zu records matched", result.records_matched);
    if (result.header.has_value()) {
      std::printf(" (seed=%llu git=%s)", static_cast<unsigned long long>(result.header->seed),
                  result.header->git_hash.c_str());
    }
    std::printf("\n");
    return 0;
  case ReplayVerdict::kDivergence: {
    const ReplayDivergence& d = *result.divergence;
    std::printf("DIVERGENCE at record %zu (tick %llu, component %s)\n", d.record_index,
                static_cast<unsigned long long>(d.tick), d.component.c_str());
    std::printf("  expected: %s\n            sha256=%s\n", d.expected.c_str(),
                d.expected_sha256.c_str());
    std::printf("  actual:   %s\n            sha256=%s\n", d.actual.c_str(),
                d.actual_sha256.c_str());
    std::printf("  last %zu matched records:\n", d.context.size());
    for (const std::string& line : d.context) {
      std::printf("    %s\n", line.c_str());
    }
    return 1;
  }
  case ReplayVerdict::kCorrupt:
    std::fprintf(stderr, "corrupt: %s is not a readable trace\n", path);
    return 2;
  }
  return 2; // unreachable
}

int run_verify(const char* path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "verify: cannot read %s\n", path);
    return 2;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  const arena::MatchReplayResult result = arena::replay_match(std::move(buffer).str());

  switch (result.verdict) {
  case arena::MatchReplayVerdict::kClean: {
    const arena::MatchMeta& meta = *result.meta;
    std::printf("verified: match reconstructs cleanly from the trace\n");
    std::printf("  seed=%llu players=%zu discussion_rounds=%zu max_attempts=%zu\n",
                static_cast<unsigned long long>(result.header->seed), meta.game.player_count,
                meta.game.discussion_rounds, meta.max_attempts);
    std::printf("  winner=%s rounds=%zu events=%zu\n",
                result.winner == arena::Team::kVillage ? "village" : "werewolves", result.rounds,
                result.transcript.size());
    std::printf("  requests=%zu retries=%zu fallbacks=%zu\n", result.stats.requests_submitted,
                result.stats.retries, result.stats.fallbacks);
    std::printf("transcript sha256=%s\n", result.transcript_hash.c_str());
    return 0;
  }
  case arena::MatchReplayVerdict::kDivergence:
    std::printf("DIVERGENCE: %s\n", result.detail.c_str());
    if (result.gateway_divergence.has_value()) {
      const ReplayDivergence& d = *result.gateway_divergence;
      std::printf("  at record %zu (tick %llu, component %s)\n", d.record_index,
                  static_cast<unsigned long long>(d.tick), d.component.c_str());
      std::printf("  expected: %s\n            sha256=%s\n", d.expected.c_str(),
                  d.expected_sha256.c_str());
      std::printf("  actual:   %s\n            sha256=%s\n", d.actual.c_str(),
                  d.actual_sha256.c_str());
    }
    return 1;
  case arena::MatchReplayVerdict::kCorrupt:
    std::fprintf(stderr, "corrupt: %s: %s\n", path, result.detail.c_str());
    return 2;
  }
  return 2; // unreachable
}

// Mirrors the replay tests' recorded workload: 10 sequential requests on a
// SimulatedClock, three of them cancelled before submission so the core
// deterministically observes the cancels at arrival.
int run_record_fixture(const char* path) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    std::fprintf(stderr, "record-fixture: cannot write %s\n", path);
    return 2;
  }

  SimulatedClock clock;
  MockBackend backend(42);
  NullEventSink sink;
  Scheduler::Config config;
  config.worker_count = 2;

  TraceHeader header;
  header.seed = 20260809;
  header.git_hash = "fixture-v1"; // fixed on purpose: bytes change only when behavior does
  header.config = Scheduler::effective_core_config(config);
  TraceRecorder recorder(out, header);

  std::mutex mutex;
  std::condition_variable delivered_cv;
  std::size_t delivered = 0;
  {
    Scheduler scheduler(
        config, clock, backend, sink,
        [&](RequestOutcome) {
          std::lock_guard<std::mutex> lock(mutex);
          ++delivered;
          delivered_cv.notify_all();
        },
        nullptr, &recorder);
    for (std::uint64_t id = 1; id <= 10; ++id) {
      Request request;
      request.id = id;
      request.client_id = "fixture-client";
      request.model = "fixture-model";
      request.prompt = "fixture-prompt-" + std::to_string(id);
      request.deadline = clock.now() + std::chrono::hours(1);
      if (id == 2 || id == 5 || id == 8) {
        request.cancel_token = std::make_shared<CancelToken>();
        request.cancel_token->cancel();
      }
      if (scheduler.submit(std::move(request)) != SubmitResult::kAccepted) {
        std::fprintf(stderr, "record-fixture: submission %llu refused\n",
                     static_cast<unsigned long long>(id));
        return 2;
      }
      std::unique_lock<std::mutex> lock(mutex);
      delivered_cv.wait(lock, [&] { return delivered >= id; });
    }
  } // destructor shuts down; the shutdown input lands in the trace

  if (!recorder.ok() || !out) {
    std::fprintf(stderr, "record-fixture: write to %s failed\n", path);
    return 2;
  }
  out.close();
  std::printf("recorded fixture: %s\n", path);
  return 0;
}

} // namespace

int main(int argc, char** argv) {
  if (argc == 3 && std::string(argv[1]) == "replay") {
    return run_replay(argv[2]);
  }
  if (argc == 3 && std::string(argv[1]) == "verify") {
    return run_verify(argv[2]);
  }
  if (argc == 3 && std::string(argv[1]) == "record-fixture") {
    return run_record_fixture(argv[2]);
  }
  std::fprintf(stderr, "usage: replayarena replay <trace-file>\n"
                       "       replayarena verify <trace-file>\n"
                       "       replayarena record-fixture <trace-file>\n");
  return 64;
}

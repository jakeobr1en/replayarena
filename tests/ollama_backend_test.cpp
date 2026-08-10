#include "gateway/backend.h"
#include "gateway/clock.h"
#include "gateway/json_lite.h"
#include "gateway/ollama_backend.h"
#include "gateway/replay.h"
#include "gateway/request.h"
#include "gateway/scheduler.h"
#include "gateway/scheduler_events.h"
#include "gateway/trace_recorder.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <httplib.h>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Ollama adapter tests (issue #24). No mocking of Ollama internals: the
// adapter's HTTP mechanics run against a local cpp-httplib stub speaking
// the Ollama wire shape, per the issue plan. Runs against real Ollama are
// a manual, local-only check.
namespace replayarena {
namespace {

using namespace std::chrono_literals;

// A stub /api/generate server on an OS-assigned loopback port.
class StubOllama {
 public:
  explicit StubOllama(httplib::Server::Handler handler) {
    server_.Post("/api/generate", std::move(handler));
    port_ = server_.bind_to_any_port("127.0.0.1");
    EXPECT_GT(port_, 0);
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }

  StubOllama(const StubOllama&) = delete;
  StubOllama& operator=(const StubOllama&) = delete;
  ~StubOllama() { stop(); }

  void stop() {
    if (thread_.joinable()) {
      server_.stop();
      thread_.join();
    }
  }

  [[nodiscard]] int port() const { return port_; }

 private:
  httplib::Server server_;
  std::thread thread_;
  int port_ = 0;
};

// The Ollama-shaped success reply: {"model":...,"response":...,"done":true}.
std::string ollama_reply(const std::string& response_text) {
  std::string body = R"({"model":"m","created_at":"2026-08-09T00:00:00Z","response":)";
  json::append_string_literal(body, response_text);
  body += R"(,"done":true,"total_duration":123456789})";
  return body;
}

// Echoes the request's prompt back as "echo:<prompt>", exercising the
// adapter's request shaping and response parsing in one round trip.
void echo_handler(const httplib::Request& request, httplib::Response& response) {
  const auto prompt = json::string_field(request.body, "prompt");
  ASSERT_TRUE(prompt.has_value()) << "stub could not parse prompt from: " << request.body;
  response.set_content(ollama_reply("echo:" + *prompt), "application/json");
}

Request req(std::uint64_t id, std::string prompt, std::string model = "m") {
  Request request;
  request.id = id;
  request.client_id = "client";
  request.model = std::move(model);
  request.prompt = std::move(prompt);
  return request;
}

OllamaBackend::Options options_for(int port) {
  OllamaBackend::Options options;
  options.host = "127.0.0.1";
  options.port = port;
  return options;
}

std::string error_payload(const std::string& detail) {
  return std::string(kBackendErrorPrefix) + detail;
}

TEST(OllamaBackendRequest, BodyIsExactWithoutOptions) {
  const OllamaBackend backend(options_for(1));
  EXPECT_EQ(backend.request_body(req(1, "hello")),
            R"({"model":"m","prompt":"hello","stream":false})");
}

TEST(OllamaBackendRequest, BodyEscapesPromptAndModel) {
  const OllamaBackend backend(options_for(1));
  EXPECT_EQ(backend.request_body(req(1, "line1\nsay \"hi\"\t\xc3\xa9", "m\\1")),
            "{\"model\":\"m\\\\1\",\"prompt\":\"line1\\nsay \\\"hi\\\"\\t\xc3\xa9\","
            "\"stream\":false}");
}

TEST(OllamaBackendRequest, BodyIncludesSamplingOptions) {
  OllamaBackend::Options options = options_for(1);
  options.temperature = 0.5;
  options.seed = 7;
  const OllamaBackend backend(std::move(options));
  EXPECT_EQ(backend.request_body(req(1, "p")),
            R"({"model":"m","prompt":"p","stream":false,"options":{"temperature":0.5,"seed":7}})");

  OllamaBackend::Options seed_only = options_for(1);
  seed_only.seed = 42;
  const OllamaBackend seeded(std::move(seed_only));
  EXPECT_EQ(seeded.request_body(req(1, "p")),
            R"({"model":"m","prompt":"p","stream":false,"options":{"seed":42}})");
}

TEST(OllamaBackendHttp, PostsBodyToApiGenerate) {
  std::mutex mutex;
  std::string seen_body;
  StubOllama stub([&](const httplib::Request& request, httplib::Response& response) {
    {
      const std::lock_guard<std::mutex> lock(mutex);
      seen_body = request.body;
    }
    response.set_content(ollama_reply("ok"), "application/json");
  });

  OllamaBackend backend(options_for(stub.port()));
  const auto responses = backend.execute(Batch{1, {req(1, "hello")}});
  ASSERT_EQ(responses.size(), 1u);
  EXPECT_EQ(responses[0].request_id, 1u);
  EXPECT_EQ(responses[0].output, "ok");
  const std::lock_guard<std::mutex> lock(mutex);
  EXPECT_EQ(seen_body, R"({"model":"m","prompt":"hello","stream":false})");
}

TEST(OllamaBackendHttp, ExtractsResponseBytesExactly) {
  const std::string text = "line1\nline2 \"quoted\" caf\xc3\xa9 end";
  StubOllama stub([&](const httplib::Request&, httplib::Response& response) {
    response.set_content(ollama_reply(text), "application/json");
  });
  OllamaBackend backend(options_for(stub.port()));
  const auto responses = backend.execute(Batch{1, {req(1, "p")}});
  ASSERT_EQ(responses.size(), 1u);
  EXPECT_EQ(responses[0].output, text);
}

TEST(OllamaBackendHttp, MatchesResponsesToRequestsInOrder) {
  StubOllama stub(echo_handler);
  OllamaBackend backend(options_for(stub.port()));
  const auto responses = backend.execute(Batch{1, {req(10, "a"), req(11, "b"), req(12, "c")}});
  ASSERT_EQ(responses.size(), 3u);
  EXPECT_EQ(responses[0], (BackendResponse{10, "echo:a"}));
  EXPECT_EQ(responses[1], (BackendResponse{11, "echo:b"}));
  EXPECT_EQ(responses[2], (BackendResponse{12, "echo:c"}));
}

TEST(OllamaBackendErrors, HttpErrorStatusIsInPayload) {
  StubOllama stub([](const httplib::Request&, httplib::Response& response) {
    response.status = 404;
    response.set_content(R"({"error":"model 'nope' not found"})", "application/json");
  });
  OllamaBackend backend(options_for(stub.port()));
  const auto responses = backend.execute(Batch{1, {req(1, "p")}});
  ASSERT_EQ(responses.size(), 1u);
  EXPECT_EQ(responses[0].output, error_payload("ollama http 404: model 'nope' not found"));
}

TEST(OllamaBackendErrors, HttpErrorWithoutJsonBodyFallsBackToRawBody) {
  StubOllama stub([](const httplib::Request&, httplib::Response& response) {
    response.status = 500;
    response.set_content("plain text panic", "text/plain");
  });
  OllamaBackend backend(options_for(stub.port()));
  const auto responses = backend.execute(Batch{1, {req(1, "p")}});
  ASSERT_EQ(responses.size(), 1u);
  EXPECT_EQ(responses[0].output, error_payload("ollama http 500: plain text panic"));
}

TEST(OllamaBackendErrors, MissingResponseFieldIsInPayload) {
  StubOllama stub([](const httplib::Request&, httplib::Response& response) {
    response.set_content(R"({"model":"m","done":true})", "application/json");
  });
  OllamaBackend backend(options_for(stub.port()));
  const auto responses = backend.execute(Batch{1, {req(1, "p")}});
  ASSERT_EQ(responses.size(), 1u);
  EXPECT_EQ(responses[0].output, error_payload("ollama parse: no string 'response' field"));
}

TEST(OllamaBackendErrors, UnreachableServerIsInPayload) {
  int dead_port = 0;
  {
    StubOllama stub(echo_handler);
    dead_port = stub.port();
  } // stopped: nothing listens on dead_port now
  OllamaBackend backend(options_for(dead_port));
  const auto responses = backend.execute(Batch{1, {req(1, "p"), req(2, "q")}});
  ASSERT_EQ(responses.size(), 2u);
  for (const BackendResponse& response : responses) {
    EXPECT_TRUE(response.output.starts_with(error_payload("ollama transport:"))) << response.output;
  }
  EXPECT_EQ(responses[0].request_id, 1u);
  EXPECT_EQ(responses[1].request_id, 2u);
}

TEST(OllamaBackendErrors, ReadTimeoutIsInPayloadNotAWedgedWorker) {
  StubOllama stub([](const httplib::Request&, httplib::Response& response) {
    std::this_thread::sleep_for(300ms); // real sleep: this test is a real-clock I/O path
    response.set_content(ollama_reply("too late"), "application/json");
  });
  OllamaBackend::Options options = options_for(stub.port());
  options.read_timeout = 50ms;
  OllamaBackend backend(std::move(options));
  const auto responses = backend.execute(Batch{1, {req(1, "p")}});
  ASSERT_EQ(responses.size(), 1u);
  EXPECT_TRUE(responses[0].output.starts_with(error_payload("ollama transport:")))
      << responses[0].output;
}

TEST(OllamaBackendContract, IdenticalServerRepliesYieldIdenticalOutputBytes) {
  StubOllama stub(echo_handler);
  OllamaBackend first(options_for(stub.port()));
  OllamaBackend second(options_for(stub.port()));
  const Batch batch{1, {req(1, "alpha"), req(2, "beta")}};
  EXPECT_EQ(first.execute(batch), second.execute(batch));
}

// TSan target: multiple workers calling execute() concurrently, per the
// Backend contract.
TEST(OllamaBackendContract, ConcurrentExecutesAreThreadSafe) {
  StubOllama stub(echo_handler);
  OllamaBackend backend(options_for(stub.port()));

  constexpr std::size_t kThreads = 4;
  constexpr std::size_t kBatchesPerThread = 25;
  std::vector<std::thread> threads;
  std::vector<std::size_t> failures(kThreads, 0);
  threads.reserve(kThreads);
  for (std::size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&backend, &failures, t] {
      for (std::size_t i = 0; i < kBatchesPerThread; ++i) {
        const std::uint64_t base = 1000 * (t + 1) + 2 * i;
        const std::string first_prompt = "p-" + std::to_string(base);
        const std::string second_prompt = "p-" + std::to_string(base + 1);
        const auto responses =
            backend.execute(Batch{base, {req(base, first_prompt), req(base + 1, second_prompt)}});
        const bool ok = responses.size() == 2 &&
                        responses[0] == BackendResponse{base, "echo:" + first_prompt} &&
                        responses[1] == BackendResponse{base + 1, "echo:" + second_prompt};
        if (!ok) {
          ++failures[t];
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  for (std::size_t t = 0; t < kThreads; ++t) {
    EXPECT_EQ(failures[t], 0u) << "thread " << t;
  }
}

class OutcomeCollector {
 public:
  void add(RequestOutcome outcome) {
    const std::lock_guard<std::mutex> lock(mutex_);
    outcomes_.push_back(std::move(outcome));
    arrived_.notify_all();
  }

  bool wait_for(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    return arrived_.wait_for(lock, std::chrono::seconds(20),
                             [this, count] { return outcomes_.size() >= count; });
  }

  std::vector<RequestOutcome> take() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return outcomes_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable arrived_;
  std::vector<RequestOutcome> outcomes_;
};

// The issue's core claim in one test: a gateway run whose backend is the
// Ollama adapter records a trace that replays clean AFTER the server is
// gone. Replay serves recorded bytes, so it needs no HTTP at all.
TEST(OllamaBackendReplay, RecordedRunReplaysCleanWithoutServer) {
  std::string trace_bytes;
  std::vector<RequestOutcome> outcomes;
  {
    StubOllama stub(echo_handler);
    OllamaBackend backend(options_for(stub.port()));
    SimulatedClock clock;
    NullEventSink events;
    OutcomeCollector collector;
    Scheduler::Config config;
    config.worker_count = 2;

    TraceHeader header;
    header.seed = 7;
    header.git_hash = "ollama-adapter-test";
    header.config = Scheduler::effective_core_config(config);

    std::ostringstream out;
    TraceRecorder recorder(out, header);
    {
      Scheduler scheduler(
          config, clock, backend, events,
          [&collector](RequestOutcome outcome) { collector.add(std::move(outcome)); }, nullptr,
          &recorder);
      for (std::uint64_t id = 1; id <= 6; ++id) {
        Request request = req(id, "p-" + std::to_string(id));
        request.deadline = clock.now() + 1h;
        ASSERT_EQ(scheduler.submit(std::move(request)), SubmitResult::kAccepted);
        ASSERT_TRUE(collector.wait_for(id));
      }
    } // scheduler shutdown lands in the trace
    ASSERT_TRUE(recorder.ok());
    trace_bytes = out.str();
    outcomes = collector.take();
    stub.stop();
  } // stub destroyed: no server exists from here on

  // The recorded outputs are real adapter traffic, not error payloads.
  ASSERT_EQ(outcomes.size(), 6u);
  for (const RequestOutcome& outcome : outcomes) {
    EXPECT_EQ(outcome.status, OutcomeStatus::kOk);
    EXPECT_EQ(outcome.output, "echo:p-" + std::to_string(outcome.request_id));
  }

  const ReplayResult result = replay_trace(trace_bytes);
  EXPECT_EQ(result.verdict, ReplayVerdict::kClean);
  EXPECT_GT(result.records_matched, 0u);
}

} // namespace
} // namespace replayarena

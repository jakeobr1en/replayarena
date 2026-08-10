#pragma once

#include "gateway/backend.h"
#include "gateway/ctype_warmup.h"
#include "gateway/json_lite.h"
#include "gateway/request.h"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <httplib.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace replayarena {

// Ollama backend adapter (issue #24, SPEC v0.3): drives a local Ollama
// server via POST /api/generate with streaming off, one call per request.
//
// Contract compliance (backend.h):
// - Thread safety is structural: a fresh httplib::Client per execute()
//   call, because one Client is not safe for concurrent requests over its
//   connection and worker threads call execute() concurrently. The extra
//   loopback TCP connect per batch is noise next to model inference time.
// - Exactly one response per request, in request order, matched by id.
// - Failures are in-payload: transport errors, non-200 statuses, and
//   unparseable replies become output bytes starting with
//   kBackendErrorPrefix. Nothing throws across the boundary; a flaky or
//   absent server costs one error payload, never a wedged worker (the
//   connect/read timeouts below bound every wait).
// - No clock reads shape output bytes. Timeouts bound waiting only; the
//   recorder captures whatever bytes come back, so replay never depends
//   on the server being deterministic - or present at all.
//
// Sampling passthrough: temperature and seed are backend-level options,
// not per-request fields, because Request deliberately carries none today
// - adding them would ripple into the trace format (TraceArrival) and is
// deferred until the arena (v0.4) shows what per-request sampling it
// actually needs. Numbers are rendered with std::to_chars (shortest
// round-trip form), so request bytes are a pure function of the value on
// every platform.
class OllamaBackend final : public Backend {
 public:
  struct Options {
    std::string host = "127.0.0.1";
    int port = 11434;
    std::optional<double> temperature;
    std::optional<std::uint64_t> seed;
    std::chrono::milliseconds connect_timeout{2000};
    std::chrono::milliseconds read_timeout{120000};
  };

  explicit OllamaBackend(Options options) : options_(std::move(options)) {
    // Before worker threads exist: their first concurrent HTTP responses
    // would otherwise race in libstdc++'s lazy ctype caches (see header).
    warm_ctype_caches();
  }

  [[nodiscard]] std::vector<BackendResponse> execute(const Batch& batch) override {
    httplib::Client client(options_.host, options_.port);
    client.set_connection_timeout(options_.connect_timeout);
    client.set_read_timeout(options_.read_timeout);

    std::vector<BackendResponse> responses;
    responses.reserve(batch.requests.size());
    for (const Request& request : batch.requests) {
      responses.push_back(BackendResponse{request.id, generate(client, request)});
    }
    return responses;
  }

  // The exact request body for a given request; public so tests pin the
  // wire bytes without a server.
  [[nodiscard]] std::string request_body(const Request& request) const {
    std::string body = "{\"model\":";
    json::append_string_literal(body, request.model);
    body += ",\"prompt\":";
    json::append_string_literal(body, request.prompt);
    body += ",\"stream\":false";
    if (options_.temperature.has_value() || options_.seed.has_value()) {
      body += ",\"options\":{";
      bool first = true;
      if (options_.temperature.has_value()) {
        body += "\"temperature\":";
        append_number(body, *options_.temperature);
        first = false;
      }
      if (options_.seed.has_value()) {
        if (!first) {
          body += ",";
        }
        body += "\"seed\":";
        append_number(body, *options_.seed);
      }
      body += "}";
    }
    body += "}";
    return body;
  }

 private:
  [[nodiscard]] std::string generate(httplib::Client& client, const Request& request) const {
    const httplib::Result result =
        client.Post("/api/generate", request_body(request), "application/json");
    if (!result) {
      return std::string(kBackendErrorPrefix) +
             "ollama transport: " + httplib::to_string(result.error());
    }
    if (result->status != 200) {
      // Ollama reports errors as {"error":"..."}; fall back to the raw body.
      const std::optional<std::string> error = json::string_field(result->body, "error");
      return std::string(kBackendErrorPrefix) + "ollama http " + std::to_string(result->status) +
             ": " + (error.has_value() ? *error : result->body);
    }
    std::optional<std::string> output = json::string_field(result->body, "response");
    if (!output.has_value()) {
      return std::string(kBackendErrorPrefix) + "ollama parse: no string 'response' field";
    }
    return *std::move(output);
  }

  template <typename T>
  static void append_number(std::string& out, T value) {
    // 32 bytes covers the longest shortest-round-trip double and any u64.
    char buffer[32];
    const std::to_chars_result result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    out.append(buffer, result.ptr);
  }

  const Options options_;
};

} // namespace replayarena

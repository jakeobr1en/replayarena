#pragma once

#include "gateway/ctype_warmup.h"
#include "gateway/metrics.h"

#include <functional>
#include <httplib.h>
#include <string>
#include <thread>
#include <utility>

namespace replayarena {

// GET /metrics over HTTP (issue #17 part 3, SPEC.md 4.5): serves
// MetricsRegistry::render() in Prometheus text exposition format.
//
// The HTTP layer sits outside the deterministic core (SPEC section 7), so
// blocking I/O on a dedicated listener thread is fine. A scrape runs the
// before_scrape hook (scrape-time collectors reading component stats under
// their own locks) and then render() (atomic reads plus the registry's
// registration mutex), so a scrape can never block scheduling - the SPEC
// 4.5 requirement.
class MetricsEndpoint {
 public:
  // before_scrape runs on the HTTP thread before each render; it is the
  // hook for scrape-time collectors (e.g. CacheMetricsCollector::collect).
  // May be empty.
  explicit MetricsEndpoint(const MetricsRegistry& registry,
                           std::function<void()> before_scrape = {})
      : registry_(registry), before_scrape_(std::move(before_scrape)) {
    // Same latent race as the Ollama adapter: two server-pool threads
    // parsing their first request lines concurrently would race in
    // libstdc++'s lazy ctype caches (see ctype_warmup.h).
    warm_ctype_caches();
    server_.Get("/metrics", [this](const httplib::Request&, httplib::Response& response) {
      if (before_scrape_) {
        before_scrape_();
      }
      response.set_content(registry_.render(), "text/plain; version=0.0.4; charset=utf-8");
    });
  }

  MetricsEndpoint(const MetricsEndpoint&) = delete;
  MetricsEndpoint& operator=(const MetricsEndpoint&) = delete;
  ~MetricsEndpoint() { stop(); }

  // Binds to an OS-assigned free port on host and serves until stop().
  // Returns the bound port, or 0 on failure. Not restartable after stop().
  [[nodiscard]] int start(const std::string& host) {
    const int port = server_.bind_to_any_port(host);
    if (port <= 0) {
      return 0;
    }
    serve();
    return port;
  }

  // Fixed-port variant. Returns false if the port cannot be bound.
  [[nodiscard]] bool start(const std::string& host, int port) {
    if (!server_.bind_to_port(host, port)) {
      return false;
    }
    serve();
    return true;
  }

  // Stops serving and joins the listener thread. Idempotent.
  void stop() {
    if (thread_.joinable()) {
      server_.stop();
      thread_.join();
    }
  }

 private:
  void serve() {
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }

  const MetricsRegistry& registry_;
  const std::function<void()> before_scrape_;
  httplib::Server server_;
  std::thread thread_;
};

} // namespace replayarena

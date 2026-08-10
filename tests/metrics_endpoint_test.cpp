#include "gateway/metrics.h"
#include "gateway/metrics_endpoint.h"

#include <atomic>
#include <gtest/gtest.h>
#include <httplib.h>
#include <string>

// Real-socket integration tests for the /metrics endpoint (issue #17 part
// 3): loopback only, OS-assigned ports so parallel test runs cannot
// collide.
namespace replayarena {
namespace {

TEST(MetricsEndpoint, ServesRegistryRenderOverHttp) {
  MetricsRegistry registry;
  registry.counter("test_total", "T.").inc(7);
  std::atomic<bool> collected{false};
  MetricsEndpoint endpoint(registry, [&collected] { collected.store(true); });
  const int port = endpoint.start("127.0.0.1");
  ASSERT_GT(port, 0);

  httplib::Client client("127.0.0.1", port);
  const httplib::Result response = client.Get("/metrics");
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status, 200);
  EXPECT_EQ(response->get_header_value("Content-Type"), "text/plain; version=0.0.4; charset=utf-8");
  EXPECT_EQ(response->body, registry.render());
  EXPECT_NE(response->body.find("test_total 7"), std::string::npos);
  EXPECT_TRUE(collected.load()); // the before_scrape hook ran
}

TEST(MetricsEndpoint, ScrapesReflectLiveInstrumentUpdates) {
  MetricsRegistry registry;
  Counter& counter = registry.counter("live_total", "L.");
  MetricsEndpoint endpoint(registry);
  const int port = endpoint.start("127.0.0.1");
  ASSERT_GT(port, 0);

  httplib::Client client("127.0.0.1", port);
  counter.inc();
  const httplib::Result first = client.Get("/metrics");
  ASSERT_TRUE(first);
  EXPECT_NE(first->body.find("live_total 1"), std::string::npos);

  counter.inc(41);
  const httplib::Result second = client.Get("/metrics");
  ASSERT_TRUE(second);
  EXPECT_NE(second->body.find("live_total 42"), std::string::npos);
}

TEST(MetricsEndpoint, UnknownPathIsNotFound) {
  MetricsRegistry registry;
  MetricsEndpoint endpoint(registry);
  const int port = endpoint.start("127.0.0.1");
  ASSERT_GT(port, 0);

  httplib::Client client("127.0.0.1", port);
  const httplib::Result response = client.Get("/nope");
  ASSERT_TRUE(response);
  EXPECT_EQ(response->status, 404);
}

TEST(MetricsEndpoint, StopIsIdempotentAndDestructorIsClean) {
  MetricsRegistry registry;
  MetricsEndpoint endpoint(registry);
  ASSERT_GT(endpoint.start("127.0.0.1"), 0);
  endpoint.stop();
  endpoint.stop(); // second stop must be a no-op
  // Destructor runs stop() again on scope exit; nothing to assert beyond
  // not hanging and not crashing.
}

} // namespace
} // namespace replayarena

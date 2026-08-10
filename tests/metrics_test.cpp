#include "gateway/metrics.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <vector>

// Unit tests for the metrics primitives (issue #17, SPEC.md 4.5). Exact
// exposition-format strings are asserted because the output is consumed by
// Prometheus, not humans: a formatting drift is a break, not a nit. The
// stress test at the bottom is the TSan target.
namespace replayarena {
namespace {

TEST(Metrics, CounterStartsAtZeroAndAccumulates) {
  Counter counter;
  EXPECT_EQ(counter.value(), 0u);
  counter.inc();
  counter.inc(41);
  EXPECT_EQ(counter.value(), 42u);
}

TEST(Metrics, GaugeMovesBothWays) {
  Gauge gauge;
  gauge.set(10);
  gauge.inc(5);
  gauge.dec(20);
  EXPECT_EQ(gauge.value(), -5);
}

TEST(Metrics, HistogramBucketBoundariesAreLeInclusive) {
  Histogram histogram({1.0, 2.5});
  histogram.observe(1.0); // exactly on the bound: le-inclusive, first bucket
  histogram.observe(1.1); // second bucket
  histogram.observe(9.0); // above all bounds: counted, no finite bucket
  EXPECT_EQ(histogram.bucket_count(0), 1u);
  EXPECT_EQ(histogram.bucket_count(1), 1u);
  EXPECT_EQ(histogram.count(), 3u);
  EXPECT_DOUBLE_EQ(histogram.sum(), 11.1);
}

TEST(Metrics, RegistryReturnsSameInstrumentForSameNameAndLabels) {
  MetricsRegistry registry;
  Counter& first = registry.counter("c_total", "help", {{"k", "v"}});
  Counter& again = registry.counter("c_total", "help", {{"k", "v"}});
  EXPECT_EQ(&first, &again);
  Counter& other_labels = registry.counter("c_total", "help", {{"k", "w"}});
  EXPECT_NE(&first, &other_labels);
}

TEST(Metrics, RendersCounterFamilyExactly) {
  MetricsRegistry registry;
  registry.counter("gw_requests_total", "Total requests.", {{"status", "ok"}}).inc(3);
  EXPECT_EQ(registry.render(), "# HELP gw_requests_total Total requests.\n"
                               "# TYPE gw_requests_total counter\n"
                               "gw_requests_total{status=\"ok\"} 3\n");
}

TEST(Metrics, RendersUnlabeledGaugeExactly) {
  MetricsRegistry registry;
  registry.gauge("gw_queue_depth", "Requests waiting.").set(-2);
  EXPECT_EQ(registry.render(), "# HELP gw_queue_depth Requests waiting.\n"
                               "# TYPE gw_queue_depth gauge\n"
                               "gw_queue_depth -2\n");
}

TEST(Metrics, RendersHistogramWithCumulativeBucketsAndInf) {
  MetricsRegistry registry;
  Histogram& histogram = registry.histogram("gw_latency", "Latency.", {1.0, 2.5});
  histogram.observe(0.5);
  histogram.observe(2.0);
  histogram.observe(9.0);
  EXPECT_EQ(registry.render(), "# HELP gw_latency Latency.\n"
                               "# TYPE gw_latency histogram\n"
                               "gw_latency_bucket{le=\"1\"} 1\n"
                               "gw_latency_bucket{le=\"2.5\"} 2\n"
                               "gw_latency_bucket{le=\"+Inf\"} 3\n"
                               "gw_latency_sum 11.5\n"
                               "gw_latency_count 3\n");
}

TEST(Metrics, HistogramLeLabelSplicesAfterExistingLabels) {
  MetricsRegistry registry;
  registry.histogram("h", "H.", {1.0}, {{"client", "a"}}).observe(0.5);
  EXPECT_EQ(registry.render(), "# HELP h H.\n"
                               "# TYPE h histogram\n"
                               "h_bucket{client=\"a\",le=\"1\"} 1\n"
                               "h_bucket{client=\"a\",le=\"+Inf\"} 1\n"
                               "h_sum{client=\"a\"} 0.5\n"
                               "h_count{client=\"a\"} 1\n");
}

TEST(Metrics, LabelValuesAreEscaped) {
  MetricsRegistry registry;
  registry.counter("c_total", "help", {{"path", "a\\b\"c\nd"}}).inc();
  EXPECT_EQ(registry.render(), "# HELP c_total help\n"
                               "# TYPE c_total counter\n"
                               "c_total{path=\"a\\\\b\\\"c\\nd\"} 1\n");
}

// Render order is a pure function of the registered names and labels, not
// of registration order: families sort by name, series by label text.
TEST(Metrics, RenderOrderIsIndependentOfRegistrationOrder) {
  MetricsRegistry shuffled;
  shuffled.counter("z_total", "Z.", {{"k", "b"}}).inc(2);
  shuffled.counter("a_total", "A.").inc(1);
  shuffled.counter("z_total", "Z.", {{"k", "a"}}).inc(3);

  MetricsRegistry ordered;
  ordered.counter("a_total", "A.").inc(1);
  ordered.counter("z_total", "Z.", {{"k", "a"}}).inc(3);
  ordered.counter("z_total", "Z.", {{"k", "b"}}).inc(2);

  EXPECT_EQ(shuffled.render(), ordered.render());
  EXPECT_EQ(shuffled.render(), "# HELP a_total A.\n"
                               "# TYPE a_total counter\n"
                               "a_total 1\n"
                               "# HELP z_total Z.\n"
                               "# TYPE z_total counter\n"
                               "z_total{k=\"a\"} 3\n"
                               "z_total{k=\"b\"} 2\n");
}

// TSan target: writers hammer instruments while a reader renders. Exact
// mid-flight snapshots are unspecified; conservation after join is not.
TEST(Metrics, ConcurrentUpdatesRacingRenderConserveCounts) {
  constexpr std::size_t kThreads = 8;
  constexpr std::size_t kPerThread = 20000;

  MetricsRegistry registry;
  Counter& counter = registry.counter("ops_total", "Ops.");
  Histogram& histogram = registry.histogram("ops_latency", "Latency.", {0.25, 0.5, 0.75});

  std::atomic<bool> done{false};
  std::thread scraper([&registry, &done] {
    while (!done.load(std::memory_order_acquire)) {
      const std::string page = registry.render();
      ASSERT_NE(page.find("ops_total"), std::string::npos);
    }
  });

  std::vector<std::thread> writers;
  writers.reserve(kThreads);
  for (std::size_t t = 0; t < kThreads; ++t) {
    writers.emplace_back([&counter, &histogram, t] {
      for (std::size_t i = 0; i < kPerThread; ++i) {
        counter.inc();
        histogram.observe(static_cast<double>((i + t) % 4) / 4.0);
      }
    });
  }
  for (auto& writer : writers) {
    writer.join();
  }
  done.store(true, std::memory_order_release);
  scraper.join();

  EXPECT_EQ(counter.value(), kThreads * kPerThread);
  EXPECT_EQ(histogram.count(), kThreads * kPerThread);
  std::uint64_t bucketed =
      histogram.bucket_count(0) + histogram.bucket_count(1) + histogram.bucket_count(2);
  // Observed values are 0, 0.25, 0.5, 0.75 - all within the finite buckets.
  EXPECT_EQ(bucketed, kThreads * kPerThread);
}

} // namespace
} // namespace replayarena

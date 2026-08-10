#include "gateway/cache_key.h"
#include "gateway/cache_metrics.h"
#include "gateway/clock.h"
#include "gateway/metrics.h"
#include "gateway/response_cache.h"

#include <gtest/gtest.h>

// The cache collector polls ResponseCache::stats() at scrape time and
// advances registry counters by delta (issue #17 part 2), so the cache hot
// path carries zero metrics work and the counters stay monotonic.
namespace replayarena {
namespace {

TEST(CacheMetrics, CollectAdvancesCountersByDeltaAcrossScrapes) {
  SimulatedClock clock;
  ResponseCache cache(clock);
  MetricsRegistry registry;
  CacheMetricsCollector collector(registry, cache);

  const CacheKey key = CacheKey::make("m", "p", {});
  EXPECT_FALSE(cache.get(key).has_value()); // miss
  cache.set(key, "response");
  EXPECT_TRUE(cache.get(key).has_value()); // hit
  collector.collect();

  Counter& hits = registry.counter("gateway_cache_hits_total", "");
  Counter& misses = registry.counter("gateway_cache_misses_total", "");
  EXPECT_EQ(hits.value(), 1u);
  EXPECT_EQ(misses.value(), 1u);

  EXPECT_TRUE(cache.get(key).has_value());
  EXPECT_TRUE(cache.get(key).has_value());
  collector.collect();
  EXPECT_EQ(hits.value(), 3u); // 1 + delta of 2, not reset or double-counted
  EXPECT_EQ(misses.value(), 1u);

  collector.collect(); // no activity: counters must not move
  EXPECT_EQ(hits.value(), 3u);
  EXPECT_EQ(misses.value(), 1u);
}

TEST(CacheMetrics, SizeGaugeTracksAbsoluteBytes) {
  SimulatedClock clock;
  ResponseCache cache(clock);
  MetricsRegistry registry;
  CacheMetricsCollector collector(registry, cache);

  const CacheKey key = CacheKey::make("m", "p", {});
  cache.set(key, "response");
  collector.collect();
  Gauge& size_bytes = registry.gauge("gateway_cache_size_bytes", "");
  EXPECT_EQ(size_bytes.value(), static_cast<std::int64_t>(cache.stats().size_bytes));
  EXPECT_GT(size_bytes.value(), 0);

  cache.erase(key);
  collector.collect();
  EXPECT_EQ(size_bytes.value(), 0);
}

} // namespace
} // namespace replayarena

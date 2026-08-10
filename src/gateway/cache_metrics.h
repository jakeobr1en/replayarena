#pragma once

#include "gateway/metrics.h"
#include "gateway/response_cache.h"

#include <cstdint>
#include <mutex>

namespace replayarena {

// Bridges ResponseCache's internal Stats to registry instruments at scrape
// time (issue #17 part 2, SPEC.md 4.5). The cache already counts hits,
// misses, expirations, and evictions under its own lock; polling those on
// scrape keeps the cache hot path completely free of metrics work. collect()
// advances the registry counters by the delta since the previous collect,
// which keeps them monotonic as Prometheus requires, and sets the size
// gauge to the current absolute value. Call it before rendering a scrape.
class CacheMetricsCollector {
 public:
  CacheMetricsCollector(MetricsRegistry& registry, const ResponseCache& cache)
      : cache_(cache),
        hits_(registry.counter("gateway_cache_hits_total", "Cache lookups served from cache.")),
        misses_(registry.counter("gateway_cache_misses_total", "Cache lookups that missed.")),
        expirations_(registry.counter("gateway_cache_expirations_total",
                                      "Entries reclaimed after TTL expiry.")),
        evictions_(registry.counter("gateway_cache_evictions_total",
                                    "Entries evicted by the LRU byte cap.")),
        size_bytes_(registry.gauge("gateway_cache_size_bytes",
                                   "Bytes held by live cache entries (keys + responses).")) {}

  CacheMetricsCollector(const CacheMetricsCollector&) = delete;
  CacheMetricsCollector& operator=(const CacheMetricsCollector&) = delete;

  void collect() {
    const ResponseCache::Stats stats = cache_.stats();
    std::lock_guard<std::mutex> lock(mutex_);
    hits_.inc(stats.hits - last_.hits);
    misses_.inc(stats.misses - last_.misses);
    expirations_.inc(stats.expirations - last_.expirations);
    evictions_.inc(stats.evictions - last_.evictions);
    size_bytes_.set(static_cast<std::int64_t>(stats.size_bytes));
    last_ = stats;
  }

 private:
  const ResponseCache& cache_;
  Counter& hits_;
  Counter& misses_;
  Counter& expirations_;
  Counter& evictions_;
  Gauge& size_bytes_;
  std::mutex mutex_; // serializes concurrent scrapes over last_
  ResponseCache::Stats last_;
};

} // namespace replayarena

#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace replayarena {

// Prometheus-style metrics primitives (issue #17, SPEC.md section 4.5).
//
// Hot-path discipline: instrument updates are atomic operations only - no
// locks, no allocation - so recording a metric can never block scheduling.
// The registry mutex is taken only at registration (startup) and at render
// (scrape). A render concurrent with updates may observe a histogram whose
// count, sum, and buckets are from slightly different instants; that is
// standard Prometheus scrape semantics, not a data race (every word is an
// atomic).
//
// Metrics are observational only (SPEC 4.5): nothing here feeds back into
// a decision, and the instrumentation PR proves it by comparing scheduler
// event streams with metrics on and off.

// Monotonically increasing count.
class Counter {
 public:
  void inc(std::uint64_t n = 1) { value_.fetch_add(n, std::memory_order_relaxed); }
  [[nodiscard]] std::uint64_t value() const { return value_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::uint64_t> value_{0};
};

// A value that can go up and down (queue depth, in-flight batches).
class Gauge {
 public:
  void set(std::int64_t v) { value_.store(v, std::memory_order_relaxed); }
  void inc(std::int64_t n = 1) { value_.fetch_add(n, std::memory_order_relaxed); }
  void dec(std::int64_t n = 1) { value_.fetch_sub(n, std::memory_order_relaxed); }
  [[nodiscard]] std::int64_t value() const { return value_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::int64_t> value_{0};
};

// Fixed-bucket histogram. Bucket upper bounds are set at construction and
// immutable, so observe() is a bounds scan plus atomic increments. Prometheus
// buckets are cumulative with le-inclusive semantics ("le" = less-or-equal);
// per-bucket counts are stored here and cumulated at render.
class Histogram {
 public:
  explicit Histogram(std::vector<double> upper_bounds)
      : bounds_(std::move(upper_bounds)), buckets_(bounds_.size()) {
    assert(std::adjacent_find(bounds_.begin(), bounds_.end(),
                              [](double a, double b) { return a >= b; }) == bounds_.end() &&
           "bucket bounds must be strictly increasing");
  }

  void observe(double v) {
    for (std::size_t i = 0; i < bounds_.size(); ++i) {
      if (v <= bounds_[i]) {
        buckets_[i].fetch_add(1, std::memory_order_relaxed);
        break;
      }
    }
    count_.fetch_add(1, std::memory_order_relaxed);
    double expected = sum_.load(std::memory_order_relaxed);
    while (!sum_.compare_exchange_weak(expected, expected + v, std::memory_order_relaxed)) {
    }
  }

  [[nodiscard]] const std::vector<double>& bounds() const { return bounds_; }
  [[nodiscard]] std::uint64_t bucket_count(std::size_t i) const {
    return buckets_[i].load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t count() const { return count_.load(std::memory_order_relaxed); }
  [[nodiscard]] double sum() const { return sum_.load(std::memory_order_relaxed); }

 private:
  const std::vector<double> bounds_;
  std::vector<std::atomic<std::uint64_t>> buckets_; // per-bucket, not cumulative
  std::atomic<std::uint64_t> count_{0};
  std::atomic<double> sum_{0.0};
};

// Owns instruments and renders them in Prometheus text exposition format.
//
// Instruments are registered once (idempotent: the same name and labels
// return the same instrument) and live as long as the registry; returned
// references stay valid because storage is deque-backed. Render output is
// sorted by family name and then by label string, so it is a deterministic
// function of the registered instruments' values regardless of
// registration order.
class MetricsRegistry {
 public:
  using Labels = std::map<std::string, std::string>; // sorted: stable label order

  MetricsRegistry() = default;
  MetricsRegistry(const MetricsRegistry&) = delete;
  MetricsRegistry& operator=(const MetricsRegistry&) = delete;

  Counter& counter(const std::string& name, const std::string& help, const Labels& labels = {}) {
    std::lock_guard<std::mutex> lock(mutex_);
    Series& series = series_for(name, help, Type::kCounter, labels);
    if (series.counter == nullptr) {
      series.counter = &counters_.emplace_back();
    }
    return *series.counter;
  }

  Gauge& gauge(const std::string& name, const std::string& help, const Labels& labels = {}) {
    std::lock_guard<std::mutex> lock(mutex_);
    Series& series = series_for(name, help, Type::kGauge, labels);
    if (series.gauge == nullptr) {
      series.gauge = &gauges_.emplace_back();
    }
    return *series.gauge;
  }

  Histogram& histogram(const std::string& name, const std::string& help,
                       std::vector<double> upper_bounds, const Labels& labels = {}) {
    std::lock_guard<std::mutex> lock(mutex_);
    Series& series = series_for(name, help, Type::kHistogram, labels);
    if (series.histogram == nullptr) {
      series.histogram = &histograms_.emplace_back(std::move(upper_bounds));
    }
    return *series.histogram;
  }

  [[nodiscard]] std::string render() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string out;
    for (const auto& [name, family] : families_) {
      out += "# HELP " + name + " " + escape_help(family.help) + "\n";
      out += "# TYPE " + name + " " + type_name(family.type) + "\n";
      for (const Series& series : family.series) { // insert-sorted by label text
        render_series(out, name, family.type, series);
      }
    }
    return out;
  }

 private:
  enum class Type : std::uint8_t { kCounter, kGauge, kHistogram };

  struct Series {
    std::string label_text; // rendered {k="v",...} block, "" when unlabeled
    Labels labels;
    Counter* counter = nullptr;
    Gauge* gauge = nullptr;
    Histogram* histogram = nullptr;
  };

  struct Family {
    Type type = Type::kCounter;
    std::string help;
    std::deque<Series> series; // kept sorted by label_text
  };

  Series& series_for(const std::string& name, const std::string& help, Type type,
                     const Labels& labels) {
    auto [family_it, family_inserted] = families_.try_emplace(name, Family{type, help, {}});
    Family& family = family_it->second;
    assert(family.type == type && "one metric name cannot mix instrument types");
    const std::string label_text = render_labels(labels);
    const auto pos = std::find_if(
        family.series.begin(), family.series.end(),
        [&label_text](const Series& series) { return series.label_text >= label_text; });
    if (pos != family.series.end() && pos->label_text == label_text) {
      return *pos; // idempotent re-registration
    }
    return *family.series.insert(pos, Series{label_text, labels, nullptr, nullptr, nullptr});
  }

  static void render_series(std::string& out, const std::string& name, Type type,
                            const Series& series) {
    switch (type) {
    case Type::kCounter:
      out += name + series.label_text + " " + std::to_string(series.counter->value()) + "\n";
      return;
    case Type::kGauge:
      out += name + series.label_text + " " + std::to_string(series.gauge->value()) + "\n";
      return;
    case Type::kHistogram: {
      const Histogram& histogram = *series.histogram;
      std::uint64_t cumulative = 0;
      for (std::size_t i = 0; i < histogram.bounds().size(); ++i) {
        cumulative += histogram.bucket_count(i);
        out += name + "_bucket" + with_le(series, format_double(histogram.bounds()[i])) + " " +
               std::to_string(cumulative) + "\n";
      }
      out += name + "_bucket" + with_le(series, "+Inf") + " " + std::to_string(histogram.count()) +
             "\n";
      out += name + "_sum" + series.label_text + " " + format_double(histogram.sum()) + "\n";
      out += name + "_count" + series.label_text + " " + std::to_string(histogram.count()) + "\n";
      return;
    }
    }
  }

  static std::string render_labels(const Labels& labels) {
    if (labels.empty()) {
      return "";
    }
    std::string out = "{";
    for (const auto& [key, value] : labels) {
      if (out.size() > 1) {
        out += ",";
      }
      out += key + "=\"" + escape_label_value(value) + "\"";
    }
    return out + "}";
  }

  // Splices le="..." into a series' label block (le goes last by convention).
  static std::string with_le(const Series& series, const std::string& le) {
    if (series.label_text.empty()) {
      return "{le=\"" + le + "\"}";
    }
    std::string out = series.label_text;
    out.insert(out.size() - 1, ",le=\"" + le + "\"");
    return out;
  }

  static std::string escape_label_value(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
      if (c == '\\') {
        out += "\\\\";
      } else if (c == '"') {
        out += "\\\"";
      } else if (c == '\n') {
        out += "\\n";
      } else {
        out += c;
      }
    }
    return out;
  }

  static std::string escape_help(const std::string& help) {
    std::string out;
    out.reserve(help.size());
    for (const char c : help) {
      if (c == '\\') {
        out += "\\\\";
      } else if (c == '\n') {
        out += "\\n";
      } else {
        out += c;
      }
    }
    return out;
  }

  static std::string type_name(Type type) {
    switch (type) {
    case Type::kCounter:
      return "counter";
    case Type::kGauge:
      return "gauge";
    case Type::kHistogram:
      return "histogram";
    }
    return "untyped"; // unreachable
  }

  static std::string format_double(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.15g", v);
    return buf;
  }

  mutable std::mutex mutex_;
  // Deques: stable addresses for the references handed out at registration.
  std::deque<Counter> counters_;
  std::deque<Gauge> gauges_;
  std::deque<Histogram> histograms_;
  std::map<std::string, Family> families_; // sorted: deterministic render order
};

} // namespace replayarena

#pragma once

#include "gateway/clock.h"

#include <cassert>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace replayarena {

// Per-client token bucket limits (issue #15, SPEC.md section 4.4).
struct RateLimitConfig {
  // Bucket size: the largest burst a client may spend at once. Must be > 0.
  // Buckets are born full, so a new client gets its full burst immediately.
  std::uint64_t capacity = 8;

  // Time to mint one token. Zero disables refill accounting entirely: the
  // bucket is always full, i.e. the client is unlimited (useful as a
  // per-client override).
  Clock::Duration refill_period{};
};

// Thread-safe token-bucket rate limiter, one bucket per client id.
//
// Sits in front of the ingress queue (SPEC.md section 3): an over-limit
// request is rejected before it consumes a queue slot or a scheduling
// decision. Refill is lazy - computed on access from the injected Clock,
// never by a background thread - and uses pure integer arithmetic: elapsed
// time divides by the per-token period and the sub-period remainder stays
// encoded in the bucket's anchor, so refill never drifts and no float ever
// participates in a verdict (SPEC.md section 6). Verdicts are a pure
// function of the mutex-serialized (client, now) sequence, which is what
// makes the limiter deterministic under a SimulatedClock.
class RateLimiter {
 public:
  struct Settings {
    RateLimitConfig default_limit;
    // Clients listed here get their entry instead of default_limit. Lookup
    // only, never iterated, so unordered is safe (SPEC.md section 6).
    std::unordered_map<std::string, RateLimitConfig> overrides;
  };

  struct Stats {
    std::uint64_t allowed = 0;
    std::uint64_t rejected = 0;
    std::uint64_t refunded = 0;
    friend bool operator==(const Stats&, const Stats&) = default;
  };

  RateLimiter(const Clock& clock, Settings settings)
      : clock_(clock), settings_(std::move(settings)) {
    assert(settings_.default_limit.capacity > 0);
  }

  RateLimiter(const RateLimiter&) = delete;
  RateLimiter& operator=(const RateLimiter&) = delete;

  // Spends one token from the client's bucket if one is available.
  [[nodiscard]] bool try_acquire(const std::string& client_id) {
    const Clock::TimePoint now = clock_.now();
    std::lock_guard<std::mutex> lock(mutex_);
    Bucket& bucket = bucket_for(client_id, now);
    refill(bucket, now);
    if (bucket.tokens == 0) {
      ++stats_.rejected;
      return false;
    }
    --bucket.tokens;
    ++stats_.allowed;
    return true;
  }

  // Returns one token to the client's bucket (capped at capacity). For a
  // caller that acquired a token and then failed to admit the request
  // anyway (ingress backpressure): tokens meter admitted work, so
  // backpressure must not double-charge a client. No-op for a client
  // without a bucket.
  void refund(const std::string& client_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = buckets_.find(client_id);
    if (it == buckets_.end()) {
      return;
    }
    if (it->second.tokens < it->second.config.capacity) {
      ++it->second.tokens;
    }
    ++stats_.refunded;
  }

  [[nodiscard]] Stats stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
  }

 private:
  struct Bucket {
    RateLimitConfig config;
    std::uint64_t tokens = 0;
    // Refill has been credited up to this instant. While the bucket is
    // full it tracks now, because a full bucket accrues no credit.
    Clock::TimePoint anchor{};
  };

  Bucket& bucket_for(const std::string& client_id, Clock::TimePoint now) {
    const auto it = buckets_.find(client_id);
    if (it != buckets_.end()) {
      return it->second;
    }
    const auto override_it = settings_.overrides.find(client_id);
    const RateLimitConfig& config =
        override_it != settings_.overrides.end() ? override_it->second : settings_.default_limit;
    assert(config.capacity > 0);
    return buckets_.emplace(client_id, Bucket{config, config.capacity, now}).first->second;
  }

  static void refill(Bucket& bucket, Clock::TimePoint now) {
    if (bucket.config.refill_period <= Clock::Duration::zero()) {
      bucket.tokens = bucket.config.capacity; // refill disabled: always full
      bucket.anchor = now;
      return;
    }
    if (bucket.tokens >= bucket.config.capacity) {
      bucket.anchor = now;
      return;
    }
    const auto minted =
        static_cast<std::uint64_t>((now - bucket.anchor) / bucket.config.refill_period);
    const std::uint64_t missing = bucket.config.capacity - bucket.tokens;
    if (minted >= missing) {
      bucket.tokens = bucket.config.capacity;
      bucket.anchor = now; // saturation forfeits the remainder, like any full bucket
    } else {
      bucket.tokens += minted;
      bucket.anchor += bucket.config.refill_period * static_cast<Clock::Duration::rep>(minted);
    }
  }

  const Clock& clock_;
  const Settings settings_;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, Bucket> buckets_;
  Stats stats_;
};

} // namespace replayarena

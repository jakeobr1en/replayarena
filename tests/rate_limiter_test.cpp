#include "gateway/clock.h"
#include "gateway/rate_limiter.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Unit tests for the per-client token bucket (issue #15, SPEC.md 4.4).
// Every time-dependent behavior is stepped on SimulatedClock to exact
// instants; zero sleeps. The stress test at the bottom is the TSan target.
namespace replayarena {
namespace {

using namespace std::chrono_literals;

RateLimiter::Settings settings(std::uint64_t capacity, Clock::Duration period) {
  return RateLimiter::Settings{RateLimitConfig{capacity, period}, {}};
}

TEST(RateLimiter, NewClientBurstsUpToCapacityThenRejects) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(3, 1s));
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_FALSE(limiter.try_acquire("a"));
  EXPECT_FALSE(limiter.try_acquire("a"));
}

TEST(RateLimiter, TokenMintsAtExactRefillBoundary) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(1, 10ns));
  ASSERT_TRUE(limiter.try_acquire("a")); // drain the initial burst
  clock.advance(9ns);
  EXPECT_FALSE(limiter.try_acquire("a")); // one tick early: nothing minted
  clock.advance(1ns);
  EXPECT_TRUE(limiter.try_acquire("a")); // exactly one period elapsed
  EXPECT_FALSE(limiter.try_acquire("a"));
}

TEST(RateLimiter, SubPeriodRemainderCarriesAcrossCalls) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(2, 10ns));
  ASSERT_TRUE(limiter.try_acquire("a"));
  ASSERT_TRUE(limiter.try_acquire("a")); // drained at t=0

  clock.advance(7ns);
  EXPECT_FALSE(limiter.try_acquire("a")); // t=7: no whole token yet
  clock.advance(7ns);
  EXPECT_TRUE(limiter.try_acquire("a")); // t=14: one token, 4ns remainder kept
  EXPECT_FALSE(limiter.try_acquire("a"));
  clock.advance(6ns);
  // t=20: the kept 4ns plus 6ns completes the next period. If the remainder
  // had been dropped at t=14 this would still be 4ns short.
  EXPECT_TRUE(limiter.try_acquire("a"));
}

TEST(RateLimiter, LongIdleRefillCapsAtCapacity) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(2, 10ns));
  ASSERT_TRUE(limiter.try_acquire("a"));
  ASSERT_TRUE(limiter.try_acquire("a"));
  clock.advance(1000ns); // enough for 100 tokens; only 2 fit
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_FALSE(limiter.try_acquire("a"));
}

TEST(RateLimiter, FullBucketAccruesNoCredit) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(2, 10ns));
  ASSERT_TRUE(limiter.try_acquire("a")); // t=0: born full, drain one
  clock.advance(1000ns);                 // long idle: refills back to full, then sits full
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_TRUE(limiter.try_acquire("a")); // t=1000: drain the refilled pair
  EXPECT_FALSE(limiter.try_acquire("a"));
  clock.advance(9ns);
  // The time spent sitting full must not have banked credit: a fresh whole
  // period from the drain instant is still required.
  EXPECT_FALSE(limiter.try_acquire("a"));
  clock.advance(1ns);
  EXPECT_TRUE(limiter.try_acquire("a"));
}

TEST(RateLimiter, ZeroRefillPeriodMeansUnlimited) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(1, Clock::Duration::zero()));
  for (int i = 0; i < 100; ++i) {
    EXPECT_TRUE(limiter.try_acquire("a"));
  }
}

TEST(RateLimiter, ClientsAreIsolated) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(1, 1s));
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_FALSE(limiter.try_acquire("a"));
  EXPECT_TRUE(limiter.try_acquire("b")); // a's drain does not touch b
  EXPECT_FALSE(limiter.try_acquire("b"));
}

TEST(RateLimiter, OverridesReplaceDefaultLimit) {
  SimulatedClock clock;
  RateLimiter::Settings config = settings(1, 1s);
  config.overrides.emplace("vip", RateLimitConfig{3, 1s});
  RateLimiter limiter(clock, std::move(config));

  EXPECT_TRUE(limiter.try_acquire("vip"));
  EXPECT_TRUE(limiter.try_acquire("vip"));
  EXPECT_TRUE(limiter.try_acquire("vip"));
  EXPECT_FALSE(limiter.try_acquire("vip"));
  EXPECT_TRUE(limiter.try_acquire("ordinary"));
  EXPECT_FALSE(limiter.try_acquire("ordinary"));
}

TEST(RateLimiter, RefundRestoresExactlyOneToken) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(1, 1h));
  ASSERT_TRUE(limiter.try_acquire("a"));
  limiter.refund("a");
  EXPECT_TRUE(limiter.try_acquire("a")); // the refunded token, not a refill
  EXPECT_FALSE(limiter.try_acquire("a"));
}

TEST(RateLimiter, RefundNeverExceedsCapacity) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(1, 1h));
  ASSERT_TRUE(limiter.try_acquire("a"));
  limiter.refund("a");
  limiter.refund("a"); // bucket already full: capped
  EXPECT_TRUE(limiter.try_acquire("a"));
  EXPECT_FALSE(limiter.try_acquire("a"));
}

TEST(RateLimiter, RefundForUnknownClientIsANoOp) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(1, 1h));
  limiter.refund("never-seen");
  EXPECT_EQ(limiter.stats().refunded, 0u);
  EXPECT_TRUE(limiter.try_acquire("never-seen")); // still just the normal burst
  EXPECT_FALSE(limiter.try_acquire("never-seen"));
}

TEST(RateLimiter, StatsCountEveryVerdict) {
  SimulatedClock clock;
  RateLimiter limiter(clock, settings(2, 1h));
  ASSERT_TRUE(limiter.try_acquire("a"));
  ASSERT_TRUE(limiter.try_acquire("a"));
  ASSERT_FALSE(limiter.try_acquire("a"));
  limiter.refund("a");
  ASSERT_TRUE(limiter.try_acquire("a"));

  const RateLimiter::Stats stats = limiter.stats();
  EXPECT_EQ(stats.allowed, 3u);
  EXPECT_EQ(stats.rejected, 1u);
  EXPECT_EQ(stats.refunded, 1u);
}

// The determinism claim, stated as a test: two limiters fed the identical
// (op, clock-step) sequence agree on every verdict and on final stats.
TEST(RateLimiter, IdenticalOpSequencesProduceIdenticalVerdicts) {
  struct Op {
    Clock::Duration advance;
    std::string client;
  };
  const std::vector<Op> script = {
      {0ns, "a"},  {0ns, "a"},  {3ns, "b"}, {4ns, "a"}, {7ns, "a"}, {0ns, "b"},
      {13ns, "a"}, {1ns, "b"},  {9ns, "a"}, {2ns, "a"}, {5ns, "b"}, {0ns, "a"},
      {8ns, "b"},  {11ns, "a"}, {0ns, "b"}, {6ns, "a"},
  };

  const auto run = [&script] {
    SimulatedClock clock;
    RateLimiter::Settings config{RateLimitConfig{2, 10ns}, {{"b", RateLimitConfig{1, 7ns}}}};
    RateLimiter limiter(clock, std::move(config));
    std::vector<bool> verdicts;
    verdicts.reserve(script.size());
    for (const Op& op : script) {
      clock.advance(op.advance);
      verdicts.push_back(limiter.try_acquire(op.client));
    }
    return std::make_pair(verdicts, limiter.stats());
  };

  const auto [verdicts_one, stats_one] = run();
  const auto [verdicts_two, stats_two] = run();
  EXPECT_EQ(verdicts_one, verdicts_two);
  EXPECT_EQ(stats_one, stats_two);
}

// TSan target: many threads racing try_acquire and refund against a
// dedicated clock-advancer thread. The exact verdicts are timing-dependent
// by design; what must hold is conservation between the callers' tallies
// and the limiter's stats.
TEST(RateLimiter, ConcurrentAcquiresConserveVerdictCounts) {
  constexpr std::size_t kThreads = 8;
  constexpr std::size_t kPerThread = 5000;

  SimulatedClock clock;
  RateLimiter limiter(clock, settings(64, 100ns));

  std::atomic<bool> done{false};
  std::thread advancer([&clock, &done] {
    while (!done.load(std::memory_order_acquire)) {
      clock.advance(50ns);
      std::this_thread::yield();
    }
  });

  std::atomic<std::uint64_t> allowed{0};
  std::atomic<std::uint64_t> rejected{0};
  std::atomic<std::uint64_t> refunded{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (std::size_t t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t] {
      const std::string client = "client-" + std::to_string(t % 4);
      for (std::size_t i = 0; i < kPerThread; ++i) {
        if (limiter.try_acquire(client)) {
          allowed.fetch_add(1, std::memory_order_relaxed);
          if (i % 16 == 0) { // occasional backpressure refund, racing acquires
            limiter.refund(client);
            refunded.fetch_add(1, std::memory_order_relaxed);
          }
        } else {
          rejected.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  done.store(true, std::memory_order_release);
  advancer.join();

  const RateLimiter::Stats stats = limiter.stats();
  EXPECT_EQ(stats.allowed, allowed.load());
  EXPECT_EQ(stats.rejected, rejected.load());
  EXPECT_EQ(stats.refunded, refunded.load());
  EXPECT_EQ(stats.allowed + stats.rejected, kThreads * kPerThread);
}

} // namespace
} // namespace replayarena

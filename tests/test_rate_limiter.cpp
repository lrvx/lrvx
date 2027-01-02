/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/util/rate_limiter.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <numeric>
#include <thread>
#include <vector>

using namespace lrvx;

TEST(RateLimiterTest, BasicAcquire)
{
  RateLimiter limiter({.capacity = 10, .refillRate = 10});

  EXPECT_EQ(limiter.available(), 10u);
  EXPECT_TRUE(limiter.tryAcquire());
  EXPECT_EQ(limiter.available(), 9u);
}

TEST(RateLimiterTest, AcquireMultiple)
{
  RateLimiter limiter({.capacity = 10, .refillRate = 10});

  EXPECT_TRUE(limiter.tryAcquire(5));
  EXPECT_EQ(limiter.available(), 5u);

  EXPECT_TRUE(limiter.tryAcquire(5));
  EXPECT_EQ(limiter.available(), 0u);
}

TEST(RateLimiterTest, ExhaustedBucket)
{
  RateLimiter limiter({.capacity = 3, .refillRate = 10});

  EXPECT_TRUE(limiter.tryAcquire());
  EXPECT_TRUE(limiter.tryAcquire());
  EXPECT_TRUE(limiter.tryAcquire());
  EXPECT_FALSE(limiter.tryAcquire());
  EXPECT_EQ(limiter.available(), 0u);
}

TEST(RateLimiterTest, CannotAcquireMoreThanAvailable)
{
  RateLimiter limiter({.capacity = 5, .refillRate = 10});

  EXPECT_FALSE(limiter.tryAcquire(6));
  EXPECT_EQ(limiter.available(), 5u);  // Unchanged
}

TEST(RateLimiterTest, Refill)
{
  RateLimiter limiter({.capacity = 10, .refillRate = 100});  // 100/sec = 1 per 10ms

  // Exhaust bucket
  EXPECT_TRUE(limiter.tryAcquire(10));
  EXPECT_EQ(limiter.available(), 0u);

  // Wait for refill
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Should have some tokens now
  EXPECT_TRUE(limiter.tryAcquire());
}

TEST(RateLimiterTest, RefillCappedAtCapacity)
{
  RateLimiter limiter({.capacity = 5, .refillRate = 100});

  // Use one token
  (void)limiter.tryAcquire();
  EXPECT_EQ(limiter.available(), 4u);

  // Wait long enough to refill more than capacity
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Trigger refill by trying to acquire
  (void)limiter.tryAcquire();

  // Should be capped at capacity - 1 (just acquired one)
  EXPECT_LE(limiter.available(), 4u);
}

// However long it was idle, a full bucket is all that passes at once.
TEST(RateLimiterTest, IdleTimeFillsTheBucketOnce)
{
  constexpr int kPerToken = 20;  // ms
  for (const uint32_t capacity : {1u, 3u})
  {
    for (const uint32_t used : {0u, capacity})
    {
      SCOPED_TRACE(testing::Message() << "capacity " << capacity << ", used " << used);
      RateLimiter limiter({.capacity = capacity, .refillRate = 1000 / kPerToken});
      ASSERT_TRUE(limiter.tryAcquire(used));
      std::this_thread::sleep_for(std::chrono::milliseconds(kPerToken * 20));

      const auto start = std::chrono::steady_clock::now();
      uint32_t passed = 0;
      for (int i = 0; i < 100; ++i)
      {
        passed += limiter.tryAcquire() ? 1 : 0;
      }
      const auto took = std::chrono::steady_clock::now() - start;

      EXPECT_GE(passed, capacity);
      // A slow machine may refill some while the loop runs.
      EXPECT_LE(passed, capacity + took / std::chrono::milliseconds(kPerToken) + 1);
    }
  }
}

// At most capacity + refillRate * t passes, from the first call on and with any
// number of threads.
TEST(RateLimiterTest, TheRateHoldsAfterAPause)
{
  using std::chrono::microseconds;
  using Clock = RateLimiter::Clock;
  struct Case
  {
    uint32_t capacity;
    microseconds perToken;
    microseconds pause;
    int threads;
    int times;
  };
  const Case cases[] = {{1, microseconds(20'000), microseconds(19'000), 1, 3},
                        {10, microseconds(20'000), microseconds(39'000), 1, 3},
                        {100, microseconds(5), microseconds(700), 4, 1000}};
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.capacity);
    for (int time = 0; time < c.times; ++time)
    {
      RateLimiter limiter(
          {.capacity = c.capacity,
           .refillRate = static_cast<uint32_t>(microseconds(std::chrono::seconds(1)) / c.perToken)});
      const auto from = Clock::now() + c.pause;
      std::vector<std::thread> threads;
      std::vector<uint32_t> passed(c.threads);
      std::vector<Clock::time_point> ended(c.threads);
      for (int t = 0; t < c.threads; ++t)
      {
        threads.emplace_back(
            [&, t]
            {
              while (Clock::now() < from)
              {
              }
              uint32_t mine = 0;
              for (int i = 0; i < 60 || Clock::now() < from + c.perToken / 4; ++i)
              {
                mine += limiter.tryAcquire() ? 1 : 0;
              }
              ended[t] = Clock::now();
              passed[t] = mine;
            });
      }
      for (auto& thread : threads)
      {
        thread.join();
      }

      const auto took = *std::max_element(ended.begin(), ended.end()) - from;
      const auto all = std::accumulate(passed.begin(), passed.end(), int64_t{0});
      ASSERT_LE(all, c.capacity + took / c.perToken);
    }
  }
}

// The part of a token that has come is not lost when the limiter is asked.
TEST(RateLimiterTest, AskingOftenDoesNotSlowTheRefill)
{
  constexpr auto kPerToken = std::chrono::milliseconds(20);
  RateLimiter limiter({.capacity = 100, .refillRate = 50});
  ASSERT_TRUE(limiter.tryAcquire(100));

  const auto start = std::chrono::steady_clock::now();
  auto asked = start;
  for (int i = 0; i < 20; ++i)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    asked = std::chrono::steady_clock::now();
    (void)limiter.tryAcquire(0);
  }

  EXPECT_GE(limiter.available() + 1, std::min<int64_t>((asked - start) / kPerToken, 100));
}

TEST(RateLimiterTest, TimeUntilAvailable)
{
  RateLimiter limiter({.capacity = 10, .refillRate = 10});  // 10/sec = 100ms per token

  // Full bucket - no wait
  EXPECT_EQ(limiter.timeUntilAvailable().count(), 0);

  // Exhaust
  (void)limiter.tryAcquire(10);

  // Need to wait for 1 token
  auto wait = limiter.timeUntilAvailable();
  EXPECT_GT(wait.count(), 0);
  EXPECT_LE(wait, std::chrono::milliseconds(100));
}

TEST(RateLimiterTest, Reset)
{
  RateLimiter limiter({.capacity = 10, .refillRate = 10});

  (void)limiter.tryAcquire(10);
  EXPECT_EQ(limiter.available(), 0u);

  limiter.reset();
  EXPECT_EQ(limiter.available(), 10u);
}

TEST(RateLimiterTest, ConcurrentAccess)
{
  RateLimiter limiter({.capacity = 1000, .refillRate = 1});

  std::atomic<int> successCount{0};
  std::vector<std::thread> threads;

  for (int i = 0; i < 10; ++i)
  {
    threads.emplace_back(
        [&]()
        {
          for (int j = 0; j < 100; ++j)
          {
            if (limiter.tryAcquire())
            {
              ++successCount;
            }
          }
        });
  }

  for (auto& t : threads)
  {
    t.join();
  }

  // Exactly 1000 should succeed (capacity)
  EXPECT_EQ(successCount.load(), 1000);
  EXPECT_EQ(limiter.available(), 0u);
}

TEST(RateLimiterTest, HighRefillRate)
{
  RateLimiter limiter({.capacity = 100, .refillRate = 10000});  // 10k/sec

  (void)limiter.tryAcquire(100);
  EXPECT_EQ(limiter.available(), 0u);

  // Wait 50ms - should refill ~500 tokens, capped at 100
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // Trigger refill, then check the actual amount landed near the cap
  // rather than just "at least one token". A refill() that always adds a
  // fixed small amount (e.g. 1 token regardless of elapsed time) passes
  // `tryAcquire()` here just as easily as a correct one; the count is
  // what tells them apart.
  EXPECT_TRUE(limiter.tryAcquire());
  EXPECT_GE(limiter.available(), 50u);
}

TEST(RateLimiterTest, RefillAmountIsProportionalToElapsedTime)
{
  // Mutation-proofing for TD-05: `tokensToAdd = elapsed / nsPerToken`
  // replaced with a hardcoded small constant (e.g. 1) left every existing
  // test in this file green, because none of them checked the refilled
  // *count* against the elapsed time -- only that at least one token
  // came back, or that the bucket eventually reached exactly full/empty.
  // 1000 tokens/sec = 1ms/token; capacity is large enough that a 150ms
  // wait cannot be capacity-limited, so the token count is a direct
  // proxy for whether refill() actually measured elapsed time.
  RateLimiter limiter({.capacity = 100000, .refillRate = 1000});

  (void)limiter.tryAcquire(100000);
  EXPECT_EQ(limiter.available(), 0u);

  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  (void)limiter.tryAcquire(0);  // 0 tokens still runs refill(), acquires nothing

  // ~150 tokens expected. A fixed-constant refill (this file's mutant:
  // "always add 1 token") would land at 1, more than two orders of
  // magnitude below this floor; a generous floor of 30 absorbs CI
  // scheduler jitter without going anywhere near that value.
  EXPECT_GE(limiter.available(), 30u);
}

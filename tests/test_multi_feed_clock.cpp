/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/feed/multi_feed_clock.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr SymbolId SOL = 3;
constexpr int64_t kSecondNs = 1'000'000'000;
constexpr int64_t kNever = FeedClockSnapshot::kNeverTicked;

constexpr FeedClockPolicy kPolicies[] = {FeedClockPolicy::WaitForAll, FeedClockPolicy::FireOnAny,
                                         FeedClockPolicy::LeaderFollower};

}  // namespace

// ---------------------------------------------------------------------------
// The WaitForAll timeout fallback must work from the very first
// tick, not only after the clock has already fired once.
// ---------------------------------------------------------------------------

TEST(MultiFeedClockTest, TimeoutFallbackFiresBeforeFirstFullFire)
{
  // ETH never ticks at all. Docs promise: "if the timeout elapses first,
  // fire anyway". Previously this never happened before the first full
  // WaitForAll fire, because the fallback condition was `_lastFireTs > 0`,
  // and `_lastFireTs` starts at (and resets to) 0.
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::WaitForAll, /*timeoutMs=*/200, /*leader=*/0,
                       /*stalenessBudgetMs=*/0);

  int fired = 0;
  for (int i = 0; i < 1000; ++i)
  {
    auto snap = clock.tick(i * (kSecondNs / 10), BTC);  // one BTC tick every 100ms, 100s total
    if (snap.fired)
    {
      ++fired;
    }
  }

  EXPECT_GT(fired, 0) << "the 200ms timeout must fall back to firing even though "
                         "WaitForAll's condition (both feeds seen) is never met";
}

TEST(MultiFeedClockTest, TimeoutFallbackStillWorksAfterAFullFire)
{
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::WaitForAll, /*timeoutMs=*/200, /*leader=*/0,
                       /*stalenessBudgetMs=*/0);

  // Establish one full WaitForAll fire.
  EXPECT_FALSE(clock.tick(0, BTC).fired);
  EXPECT_TRUE(clock.tick(100'000'000, ETH).fired);

  // ETH goes silent; BTC keeps ticking every 300ms (> 200ms timeout).
  int fired = 0;
  for (int i = 1; i <= 10; ++i)
  {
    if (clock.tick(100'000'000 + i * 300'000'000LL, BTC).fired)
    {
      ++fired;
    }
  }

  EXPECT_EQ(fired, 10);
}

TEST(MultiFeedClockTest, TimeoutFallbackWorksWhenFirstFullFireIsAtTimestampZero)
{
  // A related edge case: if the first full fire lands
  // exactly on tsNs == 0 (a backtest replayed from a zero-based clock),
  // the old `_lastFireTs > 0` check made the timeout permanently
  // indistinguishable from "never fired".
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::WaitForAll, /*timeoutMs=*/200, /*leader=*/0,
                       /*stalenessBudgetMs=*/0);

  // Both feeds tick at ts=0: WaitForAll's condition is met on the second
  // tick, which also happens to be at ts=0.
  EXPECT_FALSE(clock.tick(0, BTC).fired);
  EXPECT_TRUE(clock.tick(0, ETH).fired);

  // ETH goes silent from here on; BTC ticks every 300ms.
  int fired = 0;
  for (int i = 1; i <= 10; ++i)
  {
    if (clock.tick(i * 300'000'000LL, BTC).fired)
    {
      ++fired;
    }
  }

  EXPECT_EQ(fired, 10) << "a first fire at ts=0 must not disable the timeout forever";
}

// ---------------------------------------------------------------------------
// Existing (previously untested in C++) policy behavior, ported from
// python/tests/test_feed_clock.py so the C++ primitive has direct coverage
// too.
// ---------------------------------------------------------------------------

TEST(MultiFeedClockTest, WaitForAllFiresAfterBothFeeds)
{
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::WaitForAll, /*timeoutMs=*/200, /*leader=*/0,
                       /*stalenessBudgetMs=*/0);

  auto r1 = clock.tick(kSecondNs, BTC);
  EXPECT_FALSE(r1.fired);

  auto r2 = clock.tick(kSecondNs + 100'000'000, ETH);
  EXPECT_TRUE(r2.fired);
  EXPECT_EQ(r2.triggeredBy, ETH);

  // Accumulator resets after a fire.
  auto r3 = clock.tick(kSecondNs + 200'000'000, BTC);
  EXPECT_FALSE(r3.fired);
}

TEST(MultiFeedClockTest, FireOnAnyFiresEveryTick)
{
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::FireOnAny, /*timeoutMs=*/0, /*leader=*/0,
                       /*stalenessBudgetMs=*/0);

  EXPECT_TRUE(clock.tick(kSecondNs, BTC).fired);
  EXPECT_TRUE(clock.tick(kSecondNs + 1, ETH).fired);
}

TEST(MultiFeedClockTest, LeaderFollowerRequiresFreshFollower)
{
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::LeaderFollower, /*timeoutMs=*/0, /*leader=*/BTC,
                       /*stalenessBudgetMs=*/200);

  EXPECT_FALSE(clock.tick(kSecondNs, ETH).fired);
  EXPECT_TRUE(clock.tick(kSecondNs + 50'000'000, BTC).fired);
  // Follower now stale (>200ms).
  EXPECT_FALSE(clock.tick(kSecondNs + 500'000'000, BTC).fired);
}

// ---------------------------------------------------------------------------
// docs/how-to/multi-feed-clock.md claimed an out-of-band symbol's
// tick "updates the per-symbol last-seen timestamp". It does not -- the
// early return happens before any state is touched. This pins the actual
// (and now correctly documented) behavior: an out-of-band tick never fires
// and never affects the snapshot for registered symbols.
// ---------------------------------------------------------------------------

TEST(MultiFeedClockTest, OutOfBandSymbolNeverFiresAndDoesNotAffectRegisteredState)
{
  constexpr SymbolId UNREGISTERED = 99;
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::WaitForAll, /*timeoutMs=*/200, /*leader=*/0,
                       /*stalenessBudgetMs=*/0);

  auto before = clock.tick(kSecondNs, BTC);
  EXPECT_FALSE(before.fired);
  EXPECT_EQ(clock.symbolCount(), 2u);

  auto oob = clock.tick(kSecondNs + 1, UNREGISTERED);
  EXPECT_FALSE(oob.fired);
  EXPECT_EQ(oob.triggeredBy, UNREGISTERED);
  EXPECT_EQ(clock.symbolCount(), 2u) << "an out-of-band symbol is not taken in";

  // BTC's last-seen timestamp must be exactly what it was before the
  // out-of-band tick -- an unregistered symbol has no slot to update.
  auto afterBtc = clock.tick(kSecondNs + 2, BTC);
  EXPECT_EQ(afterBtc.lastTsNs[0], kSecondNs + 2);
}

TEST(MultiFeedClockTest, AFeedThatNeverTickedIsReportedAsNever)
{
  for (const FeedClockPolicy policy : kPolicies)
  {
    SCOPED_TRACE(static_cast<int>(policy));
    MultiFeedClock clock({BTC, ETH, SOL}, policy, /*timeoutMs=*/200, /*leader=*/BTC,
                         /*stalenessBudgetMs=*/200);

    const auto first = clock.tick(kSecondNs, ETH);
    EXPECT_EQ(first.lastTsNs, (std::vector<int64_t>{0, kSecondNs, 0}));
    EXPECT_EQ(first.stalenessNs, (std::vector<int64_t>{kNever, 0, kNever}));

    const auto second = clock.tick(3 * kSecondNs, BTC);
    EXPECT_EQ(second.lastTsNs, (std::vector<int64_t>{3 * kSecondNs, kSecondNs, 0}));
    EXPECT_EQ(second.stalenessNs, (std::vector<int64_t>{0, 2 * kSecondNs, kNever}));
  }
}

TEST(MultiFeedClockTest, AnUnregisteredSymbolSeesTheFeedsAsNeverTicked)
{
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::FireOnAny, 0, 0, 0);
  const auto snap = clock.tick(kSecondNs, /*sym=*/99);
  EXPECT_FALSE(snap.fired);
  EXPECT_EQ(snap.lastTsNs, (std::vector<int64_t>{0, 0}));
  EXPECT_EQ(snap.stalenessNs, (std::vector<int64_t>{kNever, kNever}));
}

TEST(MultiFeedClockTest, ATickAtOrBeforeTheEpochCounts)
{
  for (const int64_t ts : {int64_t{0}, int64_t{-1}, -5 * kSecondNs})
  {
    SCOPED_TRACE(ts);
    MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::FireOnAny, 0, 0, 0);
    const auto first = clock.tick(ts, BTC);
    EXPECT_EQ(first.lastTsNs, (std::vector<int64_t>{ts, 0}));
    EXPECT_EQ(first.stalenessNs, (std::vector<int64_t>{0, kNever}));

    const auto second = clock.tick(ts + 7, ETH);
    EXPECT_EQ(second.lastTsNs, (std::vector<int64_t>{ts, ts + 7}));
    EXPECT_EQ(second.stalenessNs, (std::vector<int64_t>{7, 0}));
  }
}

TEST(MultiFeedClockTest, AFollowerThatTickedAtOrBeforeTheEpochIsFresh)
{
  for (const int64_t ts : {int64_t{0}, int64_t{-1}, -5 * kSecondNs})
  {
    SCOPED_TRACE(ts);
    MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::LeaderFollower, 0, BTC,
                         /*stalenessBudgetMs=*/200);
    EXPECT_FALSE(clock.tick(ts, ETH).fired);
    EXPECT_TRUE(clock.tick(ts + 200'000'000, BTC).fired);
    EXPECT_FALSE(clock.tick(ts + 200'000'001, BTC).fired);
  }
}

TEST(MultiFeedClockTest, AFollowerThatNeverTickedHoldsTheLeaderUnderAnyBudget)
{
  for (const int64_t budgetMs : {int64_t{0}, int64_t{200}, int64_t{9'000'000'000'000}})
  {
    SCOPED_TRACE(budgetMs);
    MultiFeedClock clock({BTC, ETH, SOL}, FeedClockPolicy::LeaderFollower, 0, BTC, budgetMs);
    EXPECT_FALSE(clock.tick(0, BTC).fired);
    clock.tick(0, ETH);
    EXPECT_FALSE(clock.tick(0, BTC).fired);
    clock.tick(0, SOL);
    EXPECT_TRUE(clock.tick(0, BTC).fired);
  }
}

TEST(MultiFeedClockTest, WaitForAllWaitsForAFeedThatNeverTicked)
{
  MultiFeedClock clock({BTC, ETH, SOL}, FeedClockPolicy::WaitForAll, /*timeoutMs=*/200, 0, 0);
  EXPECT_FALSE(clock.tick(0, BTC).fired);
  EXPECT_FALSE(clock.tick(0, ETH).fired);
  EXPECT_FALSE(clock.tick(200'000'000, BTC).fired);

  const auto timedOut = clock.tick(200'000'001, BTC);
  EXPECT_TRUE(timedOut.fired);
  EXPECT_EQ(timedOut.stalenessNs, (std::vector<int64_t>{0, 200'000'001, kNever}));
}

TEST(MultiFeedClockTest, ResetForgetsThatAFeedTicked)
{
  for (const FeedClockPolicy policy : kPolicies)
  {
    SCOPED_TRACE(static_cast<int>(policy));
    MultiFeedClock clock({BTC, ETH}, policy, /*timeoutMs=*/200, BTC, /*stalenessBudgetMs=*/200);
    clock.tick(kSecondNs, ETH);
    clock.tick(kSecondNs, BTC);
    clock.reset();

    const auto snap = clock.tick(kSecondNs + 1, BTC);
    EXPECT_EQ(snap.fired, policy == FeedClockPolicy::FireOnAny);
    EXPECT_EQ(snap.lastTsNs, (std::vector<int64_t>{kSecondNs + 1, 0}));
    EXPECT_EQ(snap.stalenessNs, (std::vector<int64_t>{0, kNever}));
  }
}

TEST(MultiFeedClockTest, MatchesAPlainModelAroundTheEpoch)
{
  constexpr int64_t kMs = 1'000'000;
  const std::vector<SymbolId> feeds{BTC, ETH, SOL};
  std::mt19937_64 rng(1);
  const auto pick = [&](int64_t lo, int64_t hi)
  { return std::uniform_int_distribution<int64_t>(lo, hi)(rng); };

  for (int run = 0; run < 600; ++run)
  {
    const FeedClockPolicy policy = kPolicies[run % 3];
    const int64_t timeoutMs = pick(0, 6);
    const int64_t budgetMs = pick(0, 6);
    const SymbolId leader = feeds[pick(0, 2)];
    MultiFeedClock clock(feeds, policy, timeoutMs, leader, budgetMs);

    std::map<SymbolId, int64_t> last;
    std::set<SymbolId> sinceFire;
    std::optional<int64_t> waitsFrom;
    int64_t now = pick(-20, 2) * kMs;
    for (int step = 0; step < 60; ++step)
    {
      SCOPED_TRACE("run " + std::to_string(run) + ", step " + std::to_string(step));
      if (pick(0, 29) == 0)
      {
        clock.reset();
        last.clear();
        sinceFire.clear();
        waitsFrom.reset();
      }
      now += pick(0, 3) * kMs;
      const SymbolId sym = static_cast<SymbolId>(pick(1, 4));
      const bool registered = sym <= SOL;
      bool fires = false;
      if (registered)
      {
        last[sym] = now;
        sinceFire.insert(sym);
        waitsFrom = waitsFrom.value_or(now);
        switch (policy)
        {
          case FeedClockPolicy::WaitForAll:
            fires = sinceFire.size() == feeds.size() || now - *waitsFrom > timeoutMs * kMs;
            break;
          case FeedClockPolicy::FireOnAny:
            fires = true;
            break;
          case FeedClockPolicy::LeaderFollower:
            fires = sym == leader;
            for (const SymbolId feed : feeds)
            {
              fires = fires && last.contains(feed) && now - last[feed] <= budgetMs * kMs;
            }
            break;
        }
        if (fires)
        {
          sinceFire.clear();
          waitsFrom = now;
        }
      }

      const auto snap = clock.tick(now, sym);
      ASSERT_EQ(snap.fired, fires);
      for (size_t i = 0; i < feeds.size(); ++i)
      {
        const bool ticked = last.contains(feeds[i]);
        ASSERT_EQ(snap.lastTsNs[i], ticked ? last[feeds[i]] : 0);
        ASSERT_EQ(snap.stalenessNs[i], ticked ? now - last[feeds[i]] : kNever);
      }
    }
  }
}

TEST(MultiFeedClockTest, TheLagOfAFeedThatNeverTickedIsTheLargestInt64)
{
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::FireOnAny, 0, 0, 0);
  EXPECT_EQ(clock.tick(kSecondNs, BTC).stalenessNs[1], std::numeric_limits<int64_t>::max());
}

TEST(MultiFeedClockTest, ATickOlderThanAnotherFeedShowsNoNegativeLag)
{
  MultiFeedClock clock({BTC, ETH}, FeedClockPolicy::FireOnAny, 0, 0, 0);
  clock.tick(5 * kSecondNs, BTC);

  // ETH arrives late: BTC is ahead of it, not stale.
  const auto late = clock.tick(3 * kSecondNs, ETH);
  EXPECT_EQ(late.lastTsNs, (std::vector<int64_t>{5 * kSecondNs, 3 * kSecondNs}));
  EXPECT_EQ(late.stalenessNs, (std::vector<int64_t>{0, 0}));

  // The same for a symbol the clock does not follow.
  const auto other = clock.tick(4 * kSecondNs, /*sym=*/99);
  EXPECT_EQ(other.stalenessNs, (std::vector<int64_t>{0, kSecondNs}));
}

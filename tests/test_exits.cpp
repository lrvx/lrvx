/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The scenario below is pinned to the same levels in python/tests/test_exits.py,
// which runs lrvx.exits over the same bars: the two implementations are held
// to one answer.

#include "lrvx/strategy/exits.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <random>
#include <vector>

using namespace lrvx;
using namespace lrvx::exits;

namespace
{

struct Bar
{
  double high, low, atr;
};

// Entry long at 100 with ATR 2. Bars: a drift up to a high of 110, then a
// drop to 97.
constexpr Bar kLongBars[] = {
    {103.0, 99.0, 2.0},
    {106.0, 102.0, 2.0},
    {110.0, 105.0, 2.5},
    {108.0, 104.0, 2.5},
    {105.0, 101.5, 2.5},
    {103.0, 97.0, 3.0},
};

}  // namespace

TEST(AtrStop, FrozenAtEntryMinusMultipleOfAtr)
{
  AtrStop stop(2.0);
  EXPECT_FALSE(stop.armed());
  EXPECT_FALSE(stop.update(101.0, 99.0, 2.0)) << "nothing is watched before arm";

  stop.arm(Side::BUY, 100.0, 2.0);
  EXPECT_TRUE(stop.armed());
  EXPECT_DOUBLE_EQ(stop.stop(), 96.0);
  bool hit = false;
  for (const Bar& b : kLongBars)
  {
    hit = stop.update(b.high, b.low, b.atr);
    EXPECT_DOUBLE_EQ(stop.stop(), 96.0) << "an ATR stop does not move";
    if (hit)
    {
      break;
    }
  }
  EXPECT_FALSE(hit) << "the lowest low, 97, stays above 96";

  stop.arm(Side::SELL, 100.0, 2.0);
  EXPECT_DOUBLE_EQ(stop.stop(), 104.0);
  EXPECT_FALSE(stop.update(103.0, 99.0, 2.0));
  EXPECT_TRUE(stop.update(104.0, 101.0, 2.0)) << "a short is stopped when high >= stop";
  EXPECT_TRUE(stop.update(104.0, 101.0, 2.0)) << "a hit is reported until disarm";
  stop.disarm();
  EXPECT_FALSE(stop.armed());
  EXPECT_TRUE(std::isnan(stop.stop()));
}

TEST(ChandelierExit, HangsBelowTheHighestHighAndOnlyRises)
{
  ChandelierExit exitRule(0, 3.0);
  exitRule.arm(Side::BUY, 100.0, 2.0);
  EXPECT_DOUBLE_EQ(exitRule.stop(), 94.0) << "entry - 3 * 2";

  // Bar 0: tested against 94 (no hit); anchor 103, candidate 97 -> 97.
  EXPECT_FALSE(exitRule.update(103.0, 99.0, 2.0));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 97.0);
  // Bar 1: anchor 106 -> 100.
  EXPECT_FALSE(exitRule.update(106.0, 102.0, 2.0));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 100.0);
  // Bar 2: anchor 110, ATR 2.5 -> 102.5.
  EXPECT_FALSE(exitRule.update(110.0, 105.0, 2.5));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 102.5);
  // Bar 3: high 108 does not raise the anchor; stop stays 102.5, low 104
  // above it.
  EXPECT_FALSE(exitRule.update(108.0, 104.0, 2.5));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 102.5);
  // Bar 4: low 101.5 <= 102.5, the resting stop is reached. The stop still
  // only moves up: candidate 110 - 7.5 = 102.5.
  EXPECT_TRUE(exitRule.update(105.0, 101.5, 2.5));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 102.5);
}

TEST(ChandelierExit, LookbackDropsOldHighsButTheStopNeverFalls)
{
  ChandelierExit exitRule(2, 3.0);
  exitRule.arm(Side::BUY, 100.0, 2.0);
  EXPECT_FALSE(exitRule.update(103.0, 99.0, 2.0));   // window {103} -> 97
  EXPECT_FALSE(exitRule.update(106.0, 102.0, 2.0));  // window {103,106} -> 100
  EXPECT_FALSE(exitRule.update(110.0, 105.0, 2.5));  // window {106,110} -> 102.5
  EXPECT_FALSE(exitRule.update(108.0, 104.0, 2.5));  // window {110,108} -> 102.5
  EXPECT_DOUBLE_EQ(exitRule.stop(), 102.5);
  // window {108,105}: anchor 108, candidate 100.5, below the resting 102.5,
  // so the stop holds; low 101.5 reaches it.
  EXPECT_TRUE(exitRule.update(105.0, 101.5, 2.5));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 102.5);
}

TEST(ChandelierExit, ShortMirrorsTheLong)
{
  ChandelierExit exitRule(0, 3.0);
  exitRule.arm(Side::SELL, 100.0, 2.0);
  EXPECT_DOUBLE_EQ(exitRule.stop(), 106.0);
  EXPECT_FALSE(exitRule.update(101.0, 97.0, 2.0));  // anchor 97 -> 103
  EXPECT_DOUBLE_EQ(exitRule.stop(), 103.0);
  EXPECT_FALSE(exitRule.update(99.0, 94.0, 2.0));  // anchor 94 -> 100
  EXPECT_DOUBLE_EQ(exitRule.stop(), 100.0);
  EXPECT_TRUE(exitRule.update(100.5, 96.0, 2.0)) << "high 100.5 >= 100";
}

TEST(BreakEvenTrail, MovesToEntryOnTheTriggerThenTrails)
{
  BreakEvenTrail exitRule(2.0, 3.0, 1.5);
  exitRule.arm(Side::BUY, 100.0, 2.0);
  EXPECT_DOUBLE_EQ(exitRule.stop(), 96.0) << "hard stop at entry - 2 ATR";
  EXPECT_FALSE(exitRule.atBreakEven());

  // Bar 0: best 103, 3 above entry, the trigger is 3 * 2 = 6: not yet.
  EXPECT_FALSE(exitRule.update(103.0, 99.0, 2.0));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 96.0);
  EXPECT_FALSE(exitRule.atBreakEven());
  // Bar 1: best 106 = entry + 6: break-even; trail 106 - 1.5 * 2 = 103 is
  // above the entry, so the stop goes straight to 103.
  EXPECT_FALSE(exitRule.update(106.0, 102.0, 2.0));
  EXPECT_TRUE(exitRule.atBreakEven());
  EXPECT_DOUBLE_EQ(exitRule.stop(), 103.0);
  // Bar 2: best 110, ATR 2.5 -> 106.25.
  EXPECT_FALSE(exitRule.update(110.0, 105.0, 2.5));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 106.25);
  // Bar 3: best unchanged, candidate 106.25; low 104 <= 106.25: hit.
  EXPECT_TRUE(exitRule.update(108.0, 104.0, 2.5));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 106.25);
}

TEST(BreakEvenTrail, StopsAtEntryWhenTheTrailWouldBeBelowIt)
{
  BreakEvenTrail exitRule(2.0, 1.0, 4.0);
  exitRule.arm(Side::BUY, 100.0, 2.0);
  // Trigger after 2 points; the trail, 4 ATR = 8 below the best, would sit
  // below the entry, so the stop is the entry itself.
  EXPECT_FALSE(exitRule.update(102.5, 99.5, 2.0));
  EXPECT_TRUE(exitRule.atBreakEven());
  EXPECT_DOUBLE_EQ(exitRule.stop(), 100.0);
  EXPECT_TRUE(exitRule.update(101.0, 100.0, 2.0)) << "low 100 <= stop 100";
}

TEST(BreakEvenTrail, ShortMirrorsTheLong)
{
  BreakEvenTrail exitRule(2.0, 3.0, 1.5);
  exitRule.arm(Side::SELL, 100.0, 2.0);
  EXPECT_DOUBLE_EQ(exitRule.stop(), 104.0);
  EXPECT_FALSE(exitRule.update(101.0, 97.0, 2.0));
  EXPECT_FALSE(exitRule.atBreakEven());
  EXPECT_FALSE(exitRule.update(98.0, 94.0, 2.0));  // best 94 = entry - 6
  EXPECT_TRUE(exitRule.atBreakEven());
  EXPECT_DOUBLE_EQ(exitRule.stop(), 97.0);  // 94 + 3
  EXPECT_TRUE(exitRule.update(97.5, 95.0, 2.0)) << "high 97.5 >= 97";
}

TEST(AtrExitsValidation, ConstructorsRefuseNonPositiveOrNonFiniteMultiples)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  for (double bad : {0.0, -1.0, nan, inf, -inf})
  {
    EXPECT_THROW((AtrStop(bad)), std::invalid_argument);
    EXPECT_THROW(ChandelierExit(0, bad), std::invalid_argument);
    EXPECT_THROW(BreakEvenTrail(bad, 2.0, 1.5), std::invalid_argument);
    EXPECT_THROW(BreakEvenTrail(2.0, bad, 1.5), std::invalid_argument);
    EXPECT_THROW(BreakEvenTrail(2.0, 2.0, bad), std::invalid_argument);
  }
}

TEST(AtrExitsValidation, ArmRefusesBadEntryAndBadAtrAndLeavesRuleUnchanged)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();

  auto checkRule = [&](auto makeRule)
  {
    // Disarmed: refused arm leaves rule disarmed with NaN stop.
    auto r = makeRule();
    for (double badEntry : {0.0, -10.0, nan, inf, -inf})
    {
      EXPECT_THROW(r.arm(Side::BUY, badEntry, 2.0), std::invalid_argument);
      EXPECT_FALSE(r.armed());
      EXPECT_TRUE(std::isnan(r.stop()));
    }
    for (double badAtr : {-0.01, -2.0, nan, inf, -inf})
    {
      EXPECT_THROW(r.arm(Side::BUY, 100.0, badAtr), std::invalid_argument);
      EXPECT_FALSE(r.armed());
      EXPECT_TRUE(std::isnan(r.stop()));
    }

    // Already armed: refused arm leaves the prior stop and side intact.
    r.arm(Side::BUY, 100.0, 2.0);
    const double prevStop = r.stop();
    EXPECT_TRUE(r.armed());
    EXPECT_THROW(r.arm(Side::SELL, 100.0, nan), std::invalid_argument);
    EXPECT_TRUE(r.armed());
    EXPECT_DOUBLE_EQ(r.stop(), prevStop);
    EXPECT_THROW(r.arm(Side::SELL, 0.0, 2.0), std::invalid_argument);
    EXPECT_TRUE(r.armed());
    EXPECT_DOUBLE_EQ(r.stop(), prevStop);
    EXPECT_FALSE(r.update(101.0, prevStop + 0.5, 2.0));
    EXPECT_TRUE(r.update(101.0, prevStop, 2.0)) << "still armed as long";

    // Zero ATR is allowed: flat market puts the stop at the entry.
    r.arm(Side::BUY, 100.0, 0.0);
    EXPECT_TRUE(r.armed());
    EXPECT_DOUBLE_EQ(r.stop(), 100.0);
    r.arm(Side::SELL, 100.0, 0.0);
    EXPECT_TRUE(r.armed());
    EXPECT_DOUBLE_EQ(r.stop(), 100.0);
  };

  checkRule([]
            { return AtrStop(3.0); });
  checkRule([]
            { return ChandelierExit(2, 3.0); });
  checkRule([]
            { return BreakEvenTrail(2.0, 3.0, 1.5); });
}

TEST(AtrExitsValidation, RefusedArmPreservesChandelierExtremesAndBreakEvenFlag)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();

  ChandelierExit ch(2, 3.0);
  ch.arm(Side::BUY, 100.0, 2.0);
  EXPECT_FALSE(ch.update(110.0, 105.0, 2.0));  // stop = 104
  EXPECT_DOUBLE_EQ(ch.stop(), 104.0);
  EXPECT_THROW(ch.arm(Side::SELL, 100.0, nan), std::invalid_argument);
  EXPECT_TRUE(ch.armed());
  EXPECT_DOUBLE_EQ(ch.stop(), 104.0);
  // Next bar with lower high 108 keeps 110 in the lookback window -> 104.
  EXPECT_FALSE(ch.update(108.0, 105.0, 2.0));
  EXPECT_DOUBLE_EQ(ch.stop(), 104.0);

  BreakEvenTrail be(2.0, 3.0, 1.5);
  be.arm(Side::BUY, 100.0, 2.0);
  EXPECT_FALSE(be.update(106.0, 102.0, 2.0));
  EXPECT_TRUE(be.atBreakEven());
  EXPECT_DOUBLE_EQ(be.stop(), 103.0);
  EXPECT_THROW(be.arm(Side::SELL, -1.0, 2.0), std::invalid_argument);
  EXPECT_TRUE(be.armed());
  EXPECT_TRUE(be.atBreakEven());
  EXPECT_DOUBLE_EQ(be.stop(), 103.0);
}

TEST(ChandelierExit, DisarmDropsTheStopUntilTheNextArm)
{
  ChandelierExit exitRule(0, 3.0);
  exitRule.arm(Side::BUY, 100.0, 2.0);
  EXPECT_FALSE(exitRule.update(110.0, 105.0, 2.0));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 104.0);

  exitRule.disarm();
  EXPECT_FALSE(exitRule.armed());
  EXPECT_TRUE(std::isnan(exitRule.stop()));
  EXPECT_FALSE(exitRule.update(90.0, 1.0, 2.0)) << "a disarmed rule reaches nothing";
  EXPECT_TRUE(std::isnan(exitRule.stop()));

  exitRule.arm(Side::BUY, 100.0, 2.0);
  EXPECT_FALSE(exitRule.update(103.0, 99.0, 2.0));
  EXPECT_DOUBLE_EQ(exitRule.stop(), 97.0) << "the high of 110 belongs to the first position";
}

namespace
{

// The stop after every bar, from a plain loop over the window.
std::vector<double> stopsFromALoop(Side side, std::size_t lookback, double multiple, double entry,
                                   double entryAtr, const std::vector<Bar>& bars)
{
  const bool isLong = side == Side::BUY;
  double stop = isLong ? entry - multiple * entryAtr : entry + multiple * entryAtr;
  std::vector<double> stops;
  for (std::size_t i = 0; i < bars.size(); ++i)
  {
    const std::size_t first = (lookback > 0 && i + 1 > lookback) ? i + 1 - lookback : 0;
    double extreme = std::numeric_limits<double>::quiet_NaN();
    for (std::size_t k = first; k <= i; ++k)
    {
      const double price = isLong ? bars[k].high : bars[k].low;
      if (!std::isnan(price) &&
          (std::isnan(extreme) || (isLong ? price > extreme : price < extreme)))
      {
        extreme = price;
      }
    }
    if (!std::isnan(extreme) && !std::isnan(bars[i].atr))
    {
      const double candidate =
          isLong ? extreme - multiple * bars[i].atr : extreme + multiple * bars[i].atr;
      stop = isLong ? std::max(stop, candidate) : std::min(stop, candidate);
    }
    stops.push_back(stop);
  }
  return stops;
}

// A random walk in steps of 0.25, so that equal highs and lows happen. With
// `missing`, about a third of the bars have no price and some have no ATR.
std::vector<Bar> randomBars(unsigned seed, bool missing)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  std::mt19937 rng(seed);
  std::vector<Bar> bars;
  double price = 100.0;
  for (int i = 0; i < 400; ++i)
  {
    price += (static_cast<double>(rng() % 17) - 8.0) * 0.25;
    Bar bar{price + static_cast<double>(rng() % 5) * 0.25,
            price - static_cast<double>(rng() % 5) * 0.25,
            1.0 + static_cast<double>(rng() % 9) * 0.1};
    if (missing && rng() % 3 == 0)
    {
      bar.high = bar.low = nan;
    }
    if (missing && rng() % 7 == 0)
    {
      bar.atr = nan;
    }
    bars.push_back(bar);
  }
  return bars;
}

}  // namespace

TEST(ChandelierExit, MatchesALoopOverTheWindow)
{
  for (const bool missing : {false, true})
  {
    for (unsigned seed = 0; seed < 10; ++seed)
    {
      const std::vector<Bar> bars = randomBars(seed, missing);
      for (const Side side : {Side::BUY, Side::SELL})
      {
        for (const std::size_t lookback : {0u, 1u, 2u, 5u, 50u})
        {
          SCOPED_TRACE(testing::Message() << "missing=" << missing << " seed=" << seed << " long="
                                          << (side == Side::BUY) << " lookback=" << lookback);
          const std::vector<double> want = stopsFromALoop(side, lookback, 3.0, 100.0, 1.0, bars);
          ChandelierExit rule(lookback, 3.0);
          rule.arm(side, 100.0, 1.0);
          for (std::size_t i = 0; i < bars.size(); ++i)
          {
            rule.update(bars[i].high, bars[i].low, bars[i].atr);
            ASSERT_EQ(rule.stop(), want[i]) << "bar " << i;
          }
        }
      }
    }
  }
}

TEST(ChandelierExit, AMissingPriceDoesNotFreezeTheStop)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  for (const std::size_t lookback : {0u, 5u})
  {
    ChandelierExit rule(lookback, 3.0);
    rule.arm(Side::BUY, 100.0, 1.0);
    EXPECT_FALSE(rule.update(nan, 100.0, 1.0));
    EXPECT_EQ(rule.stop(), 97.0);
    for (int i = 1; i < 30; ++i)
    {
      rule.update(101.0 + i, 100.0 + i, 1.0);
    }
    EXPECT_EQ(rule.stop(), 127.0);
  }
}

TEST(ChandelierExit, LookbackZeroKeepsNoListOfBars)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const double step : {0.01, -0.01})
    {
      ChandelierExit rule(0, 3.0);
      rule.arm(side, 100.0, 1.0);
      for (int i = 0; i < 1000; ++i)
      {
        rule.update(101.0 + i * step, 99.0 + i * step, 1.0);
        ASSERT_EQ(rule.barsKept(), 1u);
      }
    }
  }
}

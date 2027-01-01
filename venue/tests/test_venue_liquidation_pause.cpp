/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Who may lift a liquidation pause: the operator's switch and the price feeds
 * of two instruments, each through its own MarkFeedDriver.
 */
#include "lrvx-venue/cross_margin.h"
#include "lrvx-venue/index_feed.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/mark_feed_driver.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr AssetId USD = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr uint64_t WEAK = 1;
constexpr uint64_t STRONG = 2;
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr int64_t SEC = 1'000'000'000LL;

Price px(double v) { return Price::fromDouble(v); }
Amount usd(double v) { return amountOf(Volume::fromDouble(v)); }

// One instrument's index, mark and driver.
struct Feed
{
  IndexAggregator idx{/*staleness*/ 5 * SEC, /*maxDevBps*/ 200, /*minSources*/ 1};
  MarkPrice mark{/*clampBps*/ 500};
  MarkFeedDriver<CrossMarginManager> driver;

  Feed(CrossMarginManager& risk, SymbolId sym) : driver(idx, mark, risk, sym, 500) {}

  bool fresh(int64_t now, double p)
  {
    idx.update(1, px(p), now);
    return driver.onTick(now, px(p).raw(), px(p).raw());
  }
  bool silent(int64_t now) { return driver.onTick(now, 0, 0); }
};

enum Who : unsigned
{
  OPERATOR = 1,
  BTC_FEED = 2,
  ETH_FEED = 4,
  EVERYONE = 7
};

std::string nameOf(unsigned who)
{
  std::string s;
  s += (who & OPERATOR) != 0 ? "operator " : "";
  s += (who & BTC_FEED) != 0 ? "btc-feed " : "";
  s += (who & ETH_FEED) != 0 ? "eth-feed " : "";
  return s;
}

// WEAK is long 100 BTC at 100 on 1000 of collateral: bankrupt at 80. Both
// feeds have published 100 once.
struct Desk
{
  Ledger led;
  std::vector<Liquidation> liqs;
  CrossMarginManager risk;
  Feed btc;
  Feed eth;
  int64_t now{SEC};
  double btcPrice{100};

  Desk()
      : risk(led, USD, VENUE_ACCT, [this](const Liquidation& l)
             { liqs.push_back(l); }),
        btc(risk, BTC),
        eth(risk, ETH)
  {
    led.deposit(WEAK, USD, usd(1000));
    led.deposit(STRONG, USD, usd(100000));
    risk.configureSymbol(BTC, 1000, 500);
    risk.configureSymbol(ETH, 1000, 500);
    EXPECT_TRUE(btc.fresh(now, 100));
    EXPECT_TRUE(eth.fresh(now, 100));
    const int64_t size = Quantity::fromDouble(100).raw();
    risk.applyFill(WEAK, BTC, Side::BUY, size, px(100).raw());
    risk.applyFill(STRONG, BTC, Side::SELL, size, px(100).raw());
    now += 10 * SEC;  // past the staleness of both feeds
  }

  void pause(unsigned who)
  {
    switch (who)
    {
      case OPERATOR:
        risk.setLiquidationsPaused(true);
        break;
      case BTC_FEED:
        EXPECT_FALSE(btc.silent(now));
        break;
      default:
        EXPECT_FALSE(eth.silent(now));
    }
  }

  // A driver lifts its pause by publishing a fresh mark.
  void lift(unsigned who)
  {
    switch (who)
    {
      case OPERATOR:
        risk.setLiquidationsPaused(false);
        break;
      case BTC_FEED:
        EXPECT_TRUE(btc.fresh(now, btcPrice));
        break;
      default:
        EXPECT_TRUE(eth.fresh(now, 100));
    }
  }

  void crash()
  {
    btcPrice = 80;
    risk.setMark(BTC, px(btcPrice));
  }

  // Every way a check can start, on either instrument.
  void checkEveryWay()
  {
    risk.setMark(BTC, px(btcPrice));
    risk.setMark(ETH, px(100));
    risk.applyFunding(BTC, 0.0, px(btcPrice));
    risk.applyFunding(ETH, 0.0001, px(100));
  }

  bool weakIsOpen() const { return risk.positionQty(WEAK, BTC) != 0; }
};

std::vector<unsigned> split(unsigned who, bool reversed)
{
  std::vector<unsigned> v;
  for (const unsigned one : {OPERATOR, BTC_FEED, ETH_FEED})
  {
    if ((who & one) != 0)
    {
      v.push_back(one);
    }
  }
  if (reversed)
  {
    std::reverse(v.begin(), v.end());
  }
  return v;
}

}  // namespace

// Every set of owners that paused, against every set that lifts, in both
// orders: liquidations stay off while anyone who paused has not lifted.
TEST(LiquidationPause, EachOwnerLiftsOnlyItsOwnPause)
{
  for (unsigned set = 1; set <= EVERYONE; ++set)
  {
    for (unsigned lifted = 1; lifted <= EVERYONE; ++lifted)
    {
      for (const bool reversed : {false, true})
      {
        SCOPED_TRACE("paused by: " + nameOf(set) + "; lifted by: " + nameOf(lifted) +
                     (reversed ? "in reverse" : ""));
        Desk d;
        for (const unsigned who : split(set, false))
        {
          d.pause(who);
        }
        ASSERT_TRUE(d.risk.liquidationsPaused());
        d.crash();
        d.checkEveryWay();
        ASSERT_TRUE(d.weakIsOpen()) << "liquidated during the pause";

        unsigned left = set;
        for (const unsigned who : split(lifted, reversed))
        {
          left &= ~who;
          d.lift(who);
          EXPECT_EQ(d.risk.liquidationsPaused(), left != 0) << "after " << nameOf(who);
          EXPECT_EQ(d.btc.driver.paused(), (left & BTC_FEED) != 0);
          EXPECT_EQ(d.eth.driver.paused(), (left & ETH_FEED) != 0);
          if (left != 0)
          {
            d.checkEveryWay();
            EXPECT_TRUE(d.weakIsOpen()) << "liquidated while paused by: " << nameOf(left);
          }
        }
        d.checkEveryWay();
        EXPECT_EQ(d.weakIsOpen(), left != 0);
        EXPECT_EQ(d.liqs.empty(), left != 0);
      }
    }
  }
}

TEST(LiquidationPause, PausingTwiceIsLiftedOnce)
{
  for (const unsigned who : {OPERATOR, BTC_FEED, ETH_FEED})
  {
    SCOPED_TRACE(nameOf(who));
    Desk d;
    d.pause(who);
    d.pause(who);
    EXPECT_TRUE(d.risk.liquidationsPaused());
    d.lift(who);
    EXPECT_FALSE(d.risk.liquidationsPaused());
  }
}

// Lifting is not a check. The first setMark or applyFunding after it is.
TEST(LiquidationPause, TheLastLiftLiquidatesNobodyUntilTheNextCheck)
{
  for (const bool byFunding : {false, true})
  {
    SCOPED_TRACE(byFunding ? "applyFunding" : "setMark");
    Desk d;
    d.pause(OPERATOR);
    d.crash();
    d.lift(OPERATOR);
    EXPECT_FALSE(d.risk.liquidationsPaused());
    EXPECT_TRUE(d.weakIsOpen());
    EXPECT_TRUE(d.liqs.empty());

    if (byFunding)
    {
      d.risk.applyFunding(ETH, 0.0, px(100));
    }
    else
    {
      d.risk.setMark(ETH, px(100));
    }
    EXPECT_FALSE(d.weakIsOpen());
    ASSERT_FALSE(d.liqs.empty());
    EXPECT_EQ(d.liqs[0].account, WEAK);
  }
}

// A feed that recovered and went stale again pauses again, and the other feed
// ticking in between lifts nothing.
TEST(LiquidationPause, AFeedPausesAgainAfterItRecovered)
{
  Desk d;
  for (int round = 0; round < 3; ++round)
  {
    SCOPED_TRACE(round);
    d.pause(ETH_FEED);
    d.lift(BTC_FEED);
    EXPECT_TRUE(d.risk.liquidationsPaused());
    d.lift(ETH_FEED);
    EXPECT_FALSE(d.risk.liquidationsPaused());
    d.now += 10 * SEC;
  }
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * CrossMarginManager::setFeedPaused called directly, and MarkFeedDriver's use
 * of it. The table of who lifts whose pause is in test_venue_liquidation_pause.
 */
#include "lrvx-venue/cross_margin.h"
#include "lrvx-venue/index_feed.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/mark_feed_driver.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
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
constexpr SymbolId UNLISTED = 77;
constexpr int64_t SEC = 1'000'000'000LL;

Price px(double v) { return Price::fromDouble(v); }
Amount usd(double v) { return amountOf(Volume::fromDouble(v)); }

// WEAK is long 100 BTC at 100 on 1000 of collateral: bankrupt at 80.
struct Desk
{
  Ledger led;
  std::vector<Liquidation> liqs;
  CrossMarginManager risk;

  Desk()
      : risk(led, USD, VENUE_ACCT, [this](const Liquidation& l)
             { liqs.push_back(l); })
  {
    led.deposit(WEAK, USD, usd(1000));
    led.deposit(STRONG, USD, usd(100000));
    risk.configureSymbol(BTC, 1000, 500);
    risk.configureSymbol(ETH, 1000, 500);
    risk.setMark(BTC, px(100));
    risk.setMark(ETH, px(100));
    const int64_t size = Quantity::fromDouble(100).raw();
    risk.applyFill(WEAK, BTC, Side::BUY, size, px(100).raw());
    risk.applyFill(STRONG, BTC, Side::SELL, size, px(100).raw());
  }

  bool weakIsOpen() const { return risk.positionQty(WEAK, BTC) != 0; }
};

}  // namespace

TEST(FeedPause, OnePausedInstrumentStopsLiquidationsOnEveryInstrument)
{
  for (const SymbolId paused : {BTC, ETH, UNLISTED})
  {
    SCOPED_TRACE(paused);
    Desk d;
    d.risk.setFeedPaused(paused, true);
    EXPECT_TRUE(d.risk.liquidationsPaused());
    d.risk.setMark(BTC, px(80));
    d.risk.setMark(ETH, px(100));
    d.risk.applyFunding(BTC, 0.0001, px(80));
    d.risk.applyFunding(ETH, 0.0, px(100));
    EXPECT_TRUE(d.weakIsOpen());

    d.risk.setFeedPaused(paused, false);
    EXPECT_FALSE(d.risk.liquidationsPaused());
    EXPECT_TRUE(d.weakIsOpen()) << "lifting is not a check";
    d.risk.applyFunding(ETH, 0.0, px(100));
    EXPECT_FALSE(d.weakIsOpen());
    EXPECT_FALSE(d.liqs.empty());
  }
}

TEST(FeedPause, RepeatingAValueChangesNothing)
{
  Desk d;
  d.risk.setFeedPaused(BTC, true);
  d.risk.setFeedPaused(ETH, true);
  d.risk.setFeedPaused(BTC, true);
  d.risk.setFeedPaused(BTC, false);
  EXPECT_TRUE(d.risk.liquidationsPaused());
  d.risk.setFeedPaused(BTC, false);
  EXPECT_TRUE(d.risk.liquidationsPaused()) << "a repeated lift took another feed's pause";
  d.risk.setFeedPaused(ETH, false);
  EXPECT_FALSE(d.risk.liquidationsPaused());
}

TEST(FeedPause, LiftingAnInstrumentThatWasNeverPausedHasNoEffect)
{
  Desk d;
  d.risk.setFeedPaused(ETH, false);
  EXPECT_FALSE(d.risk.liquidationsPaused());

  // And it does not swallow the pause that comes next.
  d.risk.setFeedPaused(ETH, true);
  EXPECT_TRUE(d.risk.liquidationsPaused());
  d.risk.setFeedPaused(BTC, false);
  d.risk.setFeedPaused(UNLISTED, false);
  EXPECT_TRUE(d.risk.liquidationsPaused());
  d.risk.setFeedPaused(ETH, false);
  EXPECT_FALSE(d.risk.liquidationsPaused());

  d.risk.setLiquidationsPaused(true);
  d.risk.setFeedPaused(BTC, false);
  EXPECT_TRUE(d.risk.liquidationsPaused());
  d.risk.setLiquidationsPaused(false);
  EXPECT_FALSE(d.risk.liquidationsPaused());
}

// An instrument taken off the venue leaves a pause nobody is left to lift.
TEST(FeedPause, ThePauseOfADriverThatNoLongerRunsIsLiftedByHand)
{
  Desk d;
  {
    IndexAggregator idx(5 * SEC, 200, 1);
    MarkPrice mark(500);
    MarkFeedDriver<CrossMarginManager> driver(idx, mark, d.risk, ETH, 500);
    EXPECT_FALSE(driver.onTick(SEC, 0, 0));
    EXPECT_TRUE(driver.paused());
  }
  EXPECT_TRUE(d.risk.liquidationsPaused());
  d.risk.setLiquidationsPaused(false);
  EXPECT_TRUE(d.risk.liquidationsPaused());
  d.risk.setFeedPaused(ETH, false);
  EXPECT_FALSE(d.risk.liquidationsPaused());
}

// The driver answers for its instrument on every tick, whoever set the pause.
TEST(FeedPause, ADriverStartedInPlaceOfAnotherLiftsThePauseItLeft)
{
  Desk d;
  IndexAggregator idx(5 * SEC, 200, 1);
  MarkPrice mark(500);
  {
    MarkFeedDriver<CrossMarginManager> stopped(idx, mark, d.risk, ETH, 500);
    EXPECT_FALSE(stopped.onTick(SEC, 0, 0));
  }
  MarkFeedDriver<CrossMarginManager> driver(idx, mark, d.risk, ETH, 500);
  EXPECT_TRUE(d.risk.liquidationsPaused());
  idx.update(1, px(100), 2 * SEC);
  EXPECT_TRUE(driver.onTick(2 * SEC, 0, 0));
  EXPECT_FALSE(d.risk.liquidationsPaused());
}

TEST(FeedPause, AStaleFeedIsPausedAgainOnTheNextTick)
{
  Desk d;
  IndexAggregator idx(5 * SEC, 200, 1);
  MarkPrice mark(500);
  MarkFeedDriver<CrossMarginManager> driver(idx, mark, d.risk, ETH, 500);
  EXPECT_FALSE(driver.onTick(SEC, 0, 0));
  d.risk.setFeedPaused(ETH, false);
  EXPECT_FALSE(driver.onTick(2 * SEC, 0, 0));
  EXPECT_TRUE(d.risk.liquidationsPaused());
}

namespace
{

// The whole interface MarkFeedDriver needs. There is no setLiquidationsPaused
// here, so a driver that still used the operator's switch would not compile.
struct RecordingRisk
{
  std::map<SymbolId, bool> feedPaused;
  std::vector<SymbolId> marked;

  void setFeedPaused(SymbolId s, bool paused) { feedPaused[s] = paused; }
  void setMark(SymbolId s, Price) { marked.push_back(s); }
};

}  // namespace

TEST(FeedPause, TheDriverReportsItsOwnInstrumentToACustomRisk)
{
  RecordingRisk risk;
  IndexAggregator idx(5 * SEC, 200, 1);
  MarkPrice mark(500);
  MarkFeedDriver<RecordingRisk> driver(idx, mark, risk, ETH, 500);

  EXPECT_FALSE(driver.onTick(SEC, 0, 0));
  EXPECT_TRUE(driver.paused());
  EXPECT_EQ(risk.feedPaused, (std::map<SymbolId, bool>{{ETH, true}}));
  EXPECT_TRUE(risk.marked.empty());

  idx.update(1, px(100), 2 * SEC);
  EXPECT_TRUE(driver.onTick(2 * SEC, 0, 0));
  EXPECT_FALSE(driver.paused());
  EXPECT_EQ(risk.feedPaused, (std::map<SymbolId, bool>{{ETH, false}}));
  EXPECT_EQ(risk.marked, std::vector<SymbolId>{ETH});
}

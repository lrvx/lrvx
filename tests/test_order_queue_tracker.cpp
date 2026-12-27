/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/order_queue_tracker.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
constexpr SymbolId SYM = 1;
const Price kPrice = Price::fromDouble(100.0);

Quantity qty(double value) { return Quantity::fromDouble(value); }

// Our bids at one price, and the market volume that rests there with them.
struct Level
{
  OrderQueueTracker tracker;

  explicit Level(QueueModel model, size_t fifoTopN = 0)
  {
    tracker.setModel(model, 1);
    tracker.setFifoTopN(fifoTopN);
  }

  void joinRaw(OrderId id, Quantity size, std::optional<Quantity> market)
  {
    tracker.addOrder(SYM, Side::BUY, kPrice, id, size, market);
  }
  void join(OrderId id, double size, double market) { joinRaw(id, qty(size), qty(market)); }

  void market(double volume) { tracker.onLevelUpdate(SYM, Side::BUY, kPrice, qty(volume)); }

  std::vector<std::pair<OrderId, Quantity>> hit(Quantity size)
  {
    std::vector<std::pair<OrderId, Quantity>> filled;
    tracker.onTrade(SYM, kPrice, size, Side::SELL, filled);
    return filled;
  }

  // "1: 5, 2: 3"
  std::string trade(double size) { return text(hit(qty(size))); }

  void refresh(OrderId id, double size, bool toBack)
  {
    tracker.refreshOrder(SYM, Side::BUY, kPrice, id, qty(size), toBack);
  }

  // "3 left, 7 of 10 ahead, 12 on arrival"
  std::string place(OrderId id) const
  {
    const auto snapshot = tracker.snapshot(id);
    if (!snapshot)
    {
      return "not tracked";
    }
    if (!snapshot->known)
    {
      return "unknown level";
    }
    std::ostringstream out;
    out << snapshot->remaining.toDouble() << " left, " << snapshot->ahead.toDouble() << " of "
        << snapshot->total.toDouble() << " ahead, " << snapshot->aheadAtArrival.toDouble()
        << " on arrival";
    return out.str();
  }

  static std::string text(const std::vector<std::pair<OrderId, Quantity>>& filled)
  {
    std::ostringstream out;
    for (const auto& [id, size] : filled)
    {
      out << (out.tellp() > 0 ? ", " : "") << id << ": " << size.toDouble();
    }
    return out.str();
  }
};
}  // namespace

// ---------------------------------------------------------------------------
// The orders at a level
// ---------------------------------------------------------------------------

TEST(OrderQueueTracker, AnOrderAddedAgainReplacesItself)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 0);
  level.join(1, 3, 0);
  EXPECT_EQ(level.trade(10), "1: 3");
}

TEST(OrderQueueTracker, ResizingOnlyMakesAnOrderSmaller)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 2);
  level.tracker.resizeOrder(1, qty(3));
  EXPECT_EQ(level.place(1), "3 left, 2 of 2 ahead, 2 on arrival");
  level.tracker.resizeOrder(1, qty(10));
  EXPECT_EQ(level.place(1), "3 left, 2 of 2 ahead, 2 on arrival");
  level.tracker.resizeOrder(1, qty(-1));
  EXPECT_EQ(level.place(1), "0 left, 2 of 2 ahead, 2 on arrival");
}

TEST(OrderQueueTracker, ARenamedOrderTakesTheIdOver)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 0);
  level.join(2, 3, 0);
  level.tracker.renameOrder(1, 2);
  EXPECT_FALSE(level.tracker.tracks(1));
  EXPECT_EQ(level.trade(10), "2: 5");
}

TEST(OrderQueueTracker, ALevelIsForgottenWithItsLastOrder)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 7);
  EXPECT_EQ(level.tracker.levelVolume(SYM, Side::BUY, kPrice), qty(7));
  level.tracker.removeOrder(1);
  EXPECT_EQ(level.tracker.levelVolume(SYM, Side::BUY, kPrice), std::nullopt);
}

TEST(OrderQueueTracker, ALevelTheDataHasNotNamedIsUnknown)
{
  Level level{QueueModel::TOB};
  level.joinRaw(1, qty(5), std::nullopt);
  EXPECT_EQ(level.place(1), "unknown level");
  EXPECT_EQ(level.trade(10), "");
  level.market(4);
  EXPECT_EQ(level.place(1), "5 left, 4 of 4 ahead, 4 on arrival");
}

// ---------------------------------------------------------------------------
// The next slice of an iceberg
// ---------------------------------------------------------------------------

TEST(OrderQueueTracker, RefreshingWithNothingChangesNothing)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 0);
  level.join(2, 5, 0);
  level.refresh(1, 0, /*toBack=*/true);
  EXPECT_FALSE(level.tracker.anyMoved());
  EXPECT_EQ(level.trade(7), "1: 5, 2: 2");
}

TEST(OrderQueueTracker, RefreshingAnOrderTheTrackerDoesNotHavePutsItInTheQueue)
{
  Level level{QueueModel::TOB};
  level.refresh(1, 5, /*toBack=*/false);
  EXPECT_EQ(level.place(1), "unknown level");
  level.market(0);
  EXPECT_EQ(level.trade(10), "1: 5");
}

TEST(OrderQueueTracker, ASliceAtTheBackCountsItsPlaceAnew)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 100);
  level.market(10);
  EXPECT_EQ(level.trade(10), "");
  ASSERT_TRUE(level.tracker.takeMoved(1, 0.0));
  EXPECT_EQ(level.trade(5), "1: 5");
  level.market(10);
  level.tracker.clearMoved();

  level.refresh(1, 5, /*toBack=*/true);
  EXPECT_TRUE(level.tracker.anyMoved());
  EXPECT_EQ(level.place(1), "5 left, 10 of 10 ahead, 10 on arrival");
  // A fifth of the 10 in front of it now, not of the 100 the first slice met.
  EXPECT_TRUE(level.tracker.takeMoved(1, 0.2));
}

// ---------------------------------------------------------------------------
// The market volume at a level
// ---------------------------------------------------------------------------

TEST(OrderQueueTracker, AnUnknownAggressorTradesWithBothSides)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 0);
  level.tracker.addOrder(SYM, Side::SELL, kPrice, 2, qty(3), qty(0));
  std::vector<std::pair<OrderId, Quantity>> filled;
  level.tracker.onTradeAggressorUnknown(SYM, kPrice, qty(4), filled);
  EXPECT_EQ(Level::text(filled), "1: 4, 2: 3");
}

TEST(OrderQueueTracker, ASweptLevelHoldsNothing)
{
  Level known{QueueModel::TOB};
  known.join(1, 5, 10);
  known.tracker.onLevelSwept(1);
  EXPECT_EQ(known.place(1), "5 left, 0 of 0 ahead, 10 on arrival");

  Level unknown{QueueModel::TOB};
  unknown.joinRaw(1, qty(5), std::nullopt);
  unknown.tracker.onLevelSwept(1);
  EXPECT_EQ(unknown.place(1), "5 left, 0 of 0 ahead, 0 on arrival");
}

// A trade of ours in front of the market's leaves an order with more volume
// ahead of it than the level has: the volume of the level counts the whole
// trade. An empty level still means nobody ahead.
TEST(OrderQueueTracker, AnEmptyLevelHasNobodyAhead)
{
  const auto behindAnEmptyLevel = [](Level& level)
  {
    level.join(1, 5, 0);
    level.market(10);
    level.join(2, 5, 10);
    EXPECT_EQ(level.trade(10), "1: 5");
    EXPECT_EQ(level.place(2), "5 left, 5 of 0 ahead, 10 on arrival");
  };

  Level swept{QueueModel::TOB};
  behindAnEmptyLevel(swept);
  swept.tracker.onLevelSwept(2);
  EXPECT_EQ(swept.place(2), "5 left, 0 of 0 ahead, 10 on arrival");

  Level reported{QueueModel::TOB};
  behindAnEmptyLevel(reported);
  reported.market(0);
  EXPECT_EQ(reported.place(2), "5 left, 0 of 0 ahead, 10 on arrival");
}

// ---------------------------------------------------------------------------
// Which moves are reported
// ---------------------------------------------------------------------------

TEST(OrderQueueTracker, ClearingForgetsTheMoves)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 10);
  EXPECT_EQ(level.trade(4), "");
  EXPECT_TRUE(level.tracker.anyMoved());
  level.tracker.clear();
  EXPECT_FALSE(level.tracker.anyMoved());
}

TEST(OrderQueueTracker, AnOrderThatTradedInFullHasNoMoveToReport)
{
  Level level{QueueModel::TOB};
  level.join(1, 2, 5);
  EXPECT_EQ(level.trade(7), "1: 2");
  EXPECT_FALSE(level.tracker.takeMoved(1, 0.0));
}

TEST(OrderQueueTracker, AMoveIsCountedFromTheLastOneReported)
{
  Level level{QueueModel::TOB};
  level.join(1, 5, 100);
  level.trade(20);
  ASSERT_TRUE(level.tracker.takeMoved(1, 0.1));
  level.trade(5);
  EXPECT_FALSE(level.tracker.takeMoved(1, 0.1));
  level.trade(6);
  const auto moved = level.tracker.takeMoved(1, 0.1);
  ASSERT_TRUE(moved);
  EXPECT_EQ(moved->ahead, qty(69));
  // The share is of the 100 on arrival, not of the 69 last reported.
  level.trade(8);
  EXPECT_FALSE(level.tracker.takeMoved(1, 0.1));
}

// ---------------------------------------------------------------------------
// Pro-rata: the shares
// ---------------------------------------------------------------------------

TEST(OrderQueueTracker, AShareIsExactWithoutAMultiplier)
{
  for (const QueueModel model : {QueueModel::PRO_RATA, QueueModel::PRO_RATA_WITH_PRIORITY})
  {
    constexpr int64_t kBig = 100'000'000'000'000'000;
    Level level{model};
    level.joinRaw(1, Quantity::fromRaw(kBig + 7), Quantity::fromRaw(kBig));
    const auto filled = level.hit(Quantity::fromRaw(kBig));
    ASSERT_EQ(filled.size(), 1u);
    EXPECT_EQ(filled[0].second.raw(), kBig / 2 + 1);
  }
}

TEST(OrderQueueTracker, HugeMultipliersShareEqually)
{
  Level level{QueueModel::PRO_RATA_WITH_PRIORITY};
  level.join(1, 5, 0);
  level.join(2, 5, 0);
  level.tracker.setOrderPriorityMultiplier(1, 1e30);
  level.tracker.setOrderPriorityMultiplier(2, 1e30);
  EXPECT_EQ(level.trade(4), "1: 2, 2: 2");
}

TEST(OrderQueueTracker, AHugeLevelStillLeavesTheMarketItsShare)
{
  Level level{QueueModel::PRO_RATA};
  level.joinRaw(1, Quantity::fromRaw(1'000'000'000'000'000'000),
                Quantity::fromRaw(9'000'000'000'000'000'000));
  const auto filled = level.hit(Quantity::fromRaw(1000));
  ASSERT_EQ(filled.size(), 1u);
  EXPECT_NEAR(static_cast<double>(filled[0].second.raw()), 100.0, 10.0);
}

TEST(OrderQueueTracker, ATradeOfTheWholeLevelFillsALowPriorityToo)
{
  Level level{QueueModel::PRO_RATA_WITH_PRIORITY};
  level.join(1, 2, 10);
  level.tracker.setOrderPriorityMultiplier(1, 0.5);
  EXPECT_EQ(level.trade(12), "1: 2");
}

TEST(OrderQueueTracker, LeadMarketMakersCountOnlyInTheirModel)
{
  Level level{QueueModel::PRO_RATA_WITH_PRIORITY};
  level.join(1, 4, 0);
  level.join(2, 4, 0);
  level.tracker.setLmmOrders({1});
  EXPECT_EQ(level.trade(4), "1: 2, 2: 2");
}

// An iceberg between two slices keeps its place with nothing to trade.
TEST(OrderQueueTracker, AnOrderWithNothingLeftTakesNoTurn)
{
  Level fifo{QueueModel::PRO_RATA_WITH_FIFO, /*fifoTopN=*/1};
  fifo.join(1, 1, 0);
  fifo.join(2, 4, 0);
  fifo.market(4);
  fifo.tracker.resizeOrder(1, Quantity{});
  EXPECT_EQ(fifo.trade(2), "2: 2");

  Level top{QueueModel::TOP_PRO_LMM};
  top.tracker.setTopPriorityShare(0.25);
  top.join(1, 1, 0);
  top.join(2, 4, 0);
  top.market(4);
  top.tracker.resizeOrder(1, Quantity{});
  EXPECT_EQ(top.trade(4), "2: 1");
}

TEST(OrderQueueTracker, TheShareOfTheTopOrderStaysWithinTheTrade)
{
  const auto behindAsMuch = [](double share)
  {
    Level level{QueueModel::TOP_PRO_LMM};
    level.tracker.setTopPriorityShare(share);
    level.join(1, 4, 4);
    return level.trade(4);
  };
  EXPECT_EQ(behindAsMuch(-0.5), behindAsMuch(0.0));
  EXPECT_EQ(behindAsMuch(0.0), "1: 2");
  EXPECT_EQ(behindAsMuch(1.5), behindAsMuch(1.0));
  EXPECT_EQ(behindAsMuch(1.0), "");
}

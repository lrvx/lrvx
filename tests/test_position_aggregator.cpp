/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lrvx/execution/multi_execution_listener.h"
#include "lrvx/position/multi_mode_position_tracker.h"
#include "lrvx/position/position_group.h"
#include "lrvx/position/position_reconciler.h"
#include "lrvx/position/published_positions.h"

#include "support/cost_model.h"

using namespace lrvx;

static Order makeOrder(OrderId id, SymbolId sym, Side side, double price, double qty,
                       bool reduceOnly = false, bool closePos = false, uint16_t tag = 0)
{
  Order o{};
  o.id = id;
  o.symbol = sym;
  o.side = side;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(qty);
  o.flags.reduceOnly = reduceOnly ? 1 : 0;
  o.flags.closePosition = closePos ? 1 : 0;
  o.orderTag = tag;
  return o;
}

// A handful of concrete key-insertion layouts for the same
// logical set of positions, tried in order until one produces a native
// (bucket) traversal that is not already ascending PositionId order.
// Different standard libraries lay std::unordered_map<PositionId, ...> out
// completely differently for a small, dense integer key range: libc++ and
// libstdc++ scramble it by hash bucket, while MSVC STL keeps it close to
// insertion order. Spacer positions (opened on a symbol the test filters
// out) spread the real ids apart to give each attempt a genuinely
// different absolute key range to hash.
struct PositionKeyLayoutAttempt
{
  const char* name;
  std::vector<int> gapsBeforeEach;
};

static std::vector<PositionKeyLayoutAttempt> positionKeyLayoutAttempts(size_t n)
{
  std::vector<int> noGaps(n, 0);

  std::vector<int> bigLeadingGap(n, 0);
  bigLeadingGap[0] = 503;

  std::mt19937 rng(12345);
  std::uniform_int_distribution<int> gapDist(1, 7);
  std::vector<int> shuffledGaps(n);
  for (auto& g : shuffledGaps)
  {
    g = gapDist(rng);
  }

  return {
      {"ascending (contiguous ids)", noGaps},
      {"descending-like (large leading gap)", bigLeadingGap},
      {"shuffled (fixed seed)", shuffledGaps},
  };
}

class NetModeTest : public ::testing::Test
{
 protected:
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET, CostBasisMethod::FIFO};
};

TEST_F(NetModeTest, BuyOpensLongPosition)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 50000.0, 1.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 1.0);
}

TEST_F(NetModeTest, SellOpensShortPosition)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 50000.0, 1.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), -1.0);
}

TEST_F(NetModeTest, BuyThenSellCloses)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 50000.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 51000.0, 1.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 0.0);
  EXPECT_GT(tracker.getRealizedPnl(100).toDouble(), 0.0);
}

TEST_F(NetModeTest, PartialFillUpdatesPosition)
{
  auto order = makeOrder(1, 100, Side::BUY, 50000.0, 2.0);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(0.5));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 0.5);
}

TEST_F(NetModeTest, RealizedPnlOnClose)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 10.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 110.0, 10.0));
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 100.0, 0.01);
}

TEST_F(NetModeTest, FlipFromLongToShort)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 110.0, 8.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), -3.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 50.0, 0.01);
}

TEST_F(NetModeTest, MultipleSymbols)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  tracker.onOrderFilled(makeOrder(2, 200, Side::SELL, 50.0, 3.0));
  tracker.onOrderFilled(makeOrder(3, 300, Side::BUY, 1000.0, 1.0));

  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(tracker.getPosition(200).toDouble(), -3.0);
  EXPECT_DOUBLE_EQ(tracker.getPosition(300).toDouble(), 1.0);
}

TEST_F(NetModeTest, MultipleSymbolsPnl)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 10.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 110.0, 10.0));
  tracker.onOrderFilled(makeOrder(3, 200, Side::SELL, 50.0, 4.0));
  tracker.onOrderFilled(makeOrder(4, 200, Side::BUY, 40.0, 4.0));

  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 100.0, 0.01);
  EXPECT_NEAR(tracker.getRealizedPnl(200).toDouble(), 40.0, 0.01);
  EXPECT_NEAR(tracker.getTotalRealizedPnl().toDouble(), 140.0, 0.01);
}

TEST_F(NetModeTest, ZeroFillDoesNothing)
{
  auto order = makeOrder(1, 100, Side::BUY, 100.0, 0.0);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(0.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 0.0);
}

TEST(NetModeLIFO, ClosesNewestFirst)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET, CostBasisMethod::LIFO};

  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 250.0, 1.0));

  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 50.0, 0.01);
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 1.0);
}

TEST(NetModeFIFO, ClosesOldestFirst)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET, CostBasisMethod::FIFO};

  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 250.0, 1.0));

  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 150.0, 0.01);
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 1.0);
}

TEST_F(NetModeTest, AChangeWithoutATradeComesOffTheLastLot)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));

  tracker.changeWithoutTrade(100, Quantity::fromDouble(-0.5), Price::fromDouble(300.0));
  EXPECT_EQ(tracker.getPosition(100), Quantity::fromDouble(1.5));
  EXPECT_EQ(tracker.getRealizedPnl(100), Price{});
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 250.0, 1.0));
  EXPECT_EQ(tracker.getRealizedPnl(100), Price::fromDouble(150.0));
  EXPECT_EQ(tracker.getAverageEntryPrice(100), Price::fromDouble(200.0));
}

TEST_F(NetModeTest, AChangeWithoutATradeTakesAsManyLotsAsItNeeds)
{
  struct Case
  {
    double change, left, entry;
  };
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const Case& c : {Case{-1.0, 2.0, 100.0}, Case{-1.5, 1.5, 100.0}, Case{-3.0, 0.0, 0.0},
                          Case{-3.5, -0.5, 300.0}, Case{3.0, 6.0, 166.66666666}, Case{0.0, 3.0, 133.33333333}})
    {
      SCOPED_TRACE(testing::Message() << c.change << (side == Side::BUY ? " of a long" : " of a short"));
      const double sign = side == Side::BUY ? 1.0 : -1.0;
      MultiModePositionTracker net{1};
      int told = 0;
      net.onPositionChange([&](SymbolId, const MultiModePositionTracker::PositionSnapshot&)
                           { ++told; });
      net.onOrderFilled(makeOrder(1, 100, side, 100.0, 2.0));
      net.onOrderFilled(makeOrder(2, 100, side, 200.0, 1.0));
      ASSERT_EQ(told, 2);

      net.changeWithoutTrade(100, Quantity::fromDouble(sign * c.change), Price::fromDouble(300.0));
      EXPECT_EQ(net.getPosition(100), Quantity::fromDouble(sign * c.left));
      EXPECT_EQ(net.getRealizedPnl(100), Price{});
      EXPECT_EQ(net.getAverageEntryPrice(100).value_or(Price{}), Price::fromDouble(c.entry));
      EXPECT_EQ(told, c.change == 0.0 ? 2 : 3);
    }
  }
}

TEST_F(NetModeTest, AChangeWithoutATradeMayOpenAPosition)
{
  tracker.changeWithoutTrade(100, Quantity::fromDouble(-0.5), Price::fromDouble(300.0));
  EXPECT_EQ(tracker.getPosition(100), Quantity::fromDouble(-0.5));
  EXPECT_EQ(tracker.getAverageEntryPrice(100), Price::fromDouble(300.0));
}

TEST(PositionModes, OnlyANetPositionIsChangedWithoutATrade)
{
  for (const auto mode : {PositionAggregationMode::PER_SIDE, PositionAggregationMode::GROUPED})
  {
    MultiModePositionTracker tracker{1, mode};
    EXPECT_THROW(tracker.changeWithoutTrade(100, Quantity::fromDouble(1.0), Price{}),
                 std::logic_error);
  }
}

TEST(NetModeAVERAGE, AChangeWithoutATradeKeepsTheAverage)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET, CostBasisMethod::AVERAGE};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));

  tracker.changeWithoutTrade(100, Quantity::fromDouble(-0.5), Price::fromDouble(300.0));
  EXPECT_EQ(tracker.getAverageEntryPrice(100), Price::fromDouble(150.0));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 250.0, 1.5));
  EXPECT_EQ(tracker.getRealizedPnl(100), Price::fromDouble(150.0));
  EXPECT_EQ(tracker.getPosition(100), Quantity{});
}

TEST(NetModeAVERAGE, UsesAveragePrice)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET, CostBasisMethod::AVERAGE};

  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 250.0, 1.0));

  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 100.0, 0.01);
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 1.0);
}

class PerSideModeTest : public ::testing::Test
{
 protected:
  MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE, CostBasisMethod::FIFO};
};

TEST_F(PerSideModeTest, BuyOpensLong)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 50000.0, 1.0));
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 1.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 0.0);
}

TEST_F(PerSideModeTest, SellOpensShort)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 50000.0, 1.0));
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 1.0);
}

TEST_F(PerSideModeTest, SimultaneousLongAndShort)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 50000.0, 2.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 51000.0, 1.0));

  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 2.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 1.0);
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 1.0);
}

TEST_F(PerSideModeTest, AvgEntryPricesAreSeparate)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 300.0, 1.0));

  EXPECT_NEAR(tracker.getLongAvgEntry(100).toDouble(), 150.0, 0.01);
  EXPECT_NEAR(tracker.getShortAvgEntry(100).toDouble(), 300.0, 0.01);
}

TEST_F(PerSideModeTest, SellToCloseLong)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 3.0, true));

  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 2.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 60.0, 0.01);
}

TEST_F(PerSideModeTest, BuyToCloseShort)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 200.0, 4.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 180.0, 2.0, false, true));

  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 2.0);
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 40.0, 0.01);
}

TEST_F(PerSideModeTest, CloseMoreThanAvailable)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 3.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 5.0, true));

  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 60.0, 0.01);
}

TEST_F(PerSideModeTest, CloseWithNoOppositePositionOpensInstead)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 100.0, 2.0));
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 2.0);
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 0.0);
}

TEST_F(PerSideModeTest, MultipleSymbolsPerSide)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 200.0, 2.0));
  tracker.onOrderFilled(makeOrder(3, 200, Side::BUY, 50.0, 5.0));
  tracker.onOrderFilled(makeOrder(4, 200, Side::SELL, 60.0, 3.0));

  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 1.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 2.0);
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(200).toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(200).toDouble(), 3.0);
}

TEST_F(PerSideModeTest, PartialFillPerSide)
{
  auto order = makeOrder(1, 100, Side::BUY, 100.0, 10.0);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(3.0));
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(4.0));

  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 7.0);
}

TEST_F(PerSideModeTest, OpenLongExplicit)
{
  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(5.0));
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 0.0);
}

TEST_F(PerSideModeTest, CloseLongExplicit)
{
  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(5.0));
  tracker.closeLong(100, Price::fromDouble(120.0), Quantity::fromDouble(3.0));

  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 2.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 60.0, 0.01);
}

TEST_F(PerSideModeTest, OpenShortExplicit)
{
  tracker.openShort(100, Price::fromDouble(200.0), Quantity::fromDouble(3.0));
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 0.0);
}

TEST_F(PerSideModeTest, CloseShortExplicit)
{
  tracker.openShort(100, Price::fromDouble(200.0), Quantity::fromDouble(4.0));
  tracker.closeShort(100, Price::fromDouble(180.0), Quantity::fromDouble(2.0));

  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 2.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 40.0, 0.01);
}

TEST_F(PerSideModeTest, ExplicitFullRoundTrip)
{
  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(10.0));
  tracker.openShort(100, Price::fromDouble(200.0), Quantity::fromDouble(5.0));

  auto snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 10.0);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), 5.0);

  tracker.closeLong(100, Price::fromDouble(110.0), Quantity::fromDouble(10.0));
  tracker.closeShort(100, Price::fromDouble(190.0), Quantity::fromDouble(5.0));

  snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), 0.0);
  // long PnL = (110-100)*10 = 100, short PnL = (200-190)*5 = 50
  EXPECT_NEAR(snap.realizedPnl.toDouble(), 150.0, 0.01);
}

TEST_F(PerSideModeTest, ExplicitWithTag)
{
  MultiModePositionTracker grouped{1, PositionAggregationMode::GROUPED};
  grouped.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(5.0), 42);
  grouped.closeLong(100, Price::fromDouble(120.0), Quantity::fromDouble(5.0), 42);

  EXPECT_EQ(grouped.groups().openPositionCount(100), 0);
  EXPECT_NEAR(grouped.getRealizedPnl(100).toDouble(), 100.0, 0.01);
}

TEST_F(PerSideModeTest, ReduceOnlyWithNoPositionIsNoop)
{
  // reduceOnly SELL with no long position -- should NOT open short
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 100.0, 2.0, true));
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 0.0);
}

TEST(GroupedModeAvgEntry, AccessorsDoNotDerefNullNetStates)
{
  // Regression: getLongAvgEntry/getShortAvgEntry used to deref _netStates,
  // which is nullptr in GROUPED mode.
  MultiModePositionTracker grouped{1, PositionAggregationMode::GROUPED};
  grouped.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(4.0), 7);

  EXPECT_NO_FATAL_FAILURE({
    const double lav = grouped.getLongAvgEntry(100).toDouble();
    const double sav = grouped.getShortAvgEntry(100).toDouble();
    EXPECT_NEAR(lav, 100.0, 0.01);
    EXPECT_DOUBLE_EQ(sav, 0.0);
  });
}

class GroupedModeTest : public ::testing::Test
{
 protected:
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED, CostBasisMethod::FIFO};
};

TEST_F(GroupedModeTest, EachOrderCreatesPosition)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 50000.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 51000.0, 0.5));

  EXPECT_EQ(tracker.groups().openPositionCount(100), 2);
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 1.5);
}

TEST_F(GroupedModeTest, ManualGrouping)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));

  auto& groups = tracker.groups();

  auto* p1 = groups.getPositionByOrder(1);
  auto* p2 = groups.getPositionByOrder(2);
  ASSERT_NE(p1, nullptr);
  ASSERT_NE(p2, nullptr);

  GroupId gid = groups.createGroup();
  groups.assignToGroup(p1->positionId, gid);
  groups.assignToGroup(p2->positionId, gid);

  EXPECT_DOUBLE_EQ(groups.groupNetPosition(gid).toDouble(), 2.0);
}

TEST_F(GroupedModeTest, SubGroups)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 150.0, 2.0));

  auto& groups = tracker.groups();

  GroupId parent = groups.createGroup();
  GroupId child = groups.createGroup(parent);

  groups.assignToGroup(groups.getPositionByOrder(1)->positionId, parent);
  groups.assignToGroup(groups.getPositionByOrder(3)->positionId, child);

  EXPECT_DOUBLE_EQ(groups.groupNetPosition(parent).toDouble(), -1.0);
}

TEST_F(GroupedModeTest, AutoGroupByOrderTag)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 1.0, false, false, 42));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 1.0, false, false, 42));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 150.0, 0.5, false, false, 99));

  const auto& groups = tracker.groups();

  auto* p1 = groups.getPositionByOrder(1);
  auto* p2 = groups.getPositionByOrder(2);
  auto* p3 = groups.getPositionByOrder(3);
  ASSERT_NE(p1, nullptr);
  ASSERT_NE(p2, nullptr);
  ASSERT_NE(p3, nullptr);

  EXPECT_EQ(p1->groupId, p2->groupId);
  EXPECT_NE(p1->groupId, 0u);
  EXPECT_NE(p3->groupId, p1->groupId);
  EXPECT_NE(p3->groupId, 0u);
}

TEST_F(GroupedModeTest, CloseByTagWithReduceOnly)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0, false, false, 10));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 3.0, true, false, 10));

  const auto& groups = tracker.groups();
  auto* p1 = groups.getPositionByOrder(1);
  ASSERT_NE(p1, nullptr);
  EXPECT_DOUBLE_EQ(p1->quantity.toDouble(), 2.0);
  EXPECT_NEAR(p1->realizedPnl.toDouble(), 60.0, 0.01);
}

TEST_F(GroupedModeTest, CloseFullPositionByTag)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0, false, false, 10));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 130.0, 5.0, true, false, 10));

  const auto& groups = tracker.groups();
  auto* p1 = groups.getPositionByOrder(1);
  ASSERT_NE(p1, nullptr);
  EXPECT_TRUE(p1->closed);
  EXPECT_NEAR(p1->realizedPnl.toDouble(), 150.0, 0.01);
  EXPECT_EQ(groups.openPositionCount(100), 0);
}

TEST_F(GroupedModeTest, MultiplePositionsInGroup)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 3.0, false, false, 10));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 2.0, false, false, 10));
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 150.0, 4.0, true, false, 10));

  const auto& groups = tracker.groups();
  auto* p1 = groups.getPositionByOrder(1);
  auto* p2 = groups.getPositionByOrder(2);
  ASSERT_NE(p1, nullptr);
  ASSERT_NE(p2, nullptr);

  EXPECT_TRUE(p1->closed);
  EXPECT_NEAR(p1->realizedPnl.toDouble(), 150.0, 0.01);

  EXPECT_FALSE(p2->closed);
  EXPECT_DOUBLE_EQ(p2->quantity.toDouble(), 1.0);
  EXPECT_NEAR(p2->realizedPnl.toDouble(), -50.0, 0.01);
}

TEST_F(GroupedModeTest, PartialFillSameOrder)
{
  auto order = makeOrder(1, 100, Side::BUY, 100.0, 10.0, false, false, 5);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(3.0));
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(4.0));

  const auto& groups = tracker.groups();
  auto* p = groups.getPositionByOrder(1);
  ASSERT_NE(p, nullptr);
  EXPECT_DOUBLE_EQ(p->quantity.toDouble(), 7.0);
}

// Regression: reduceOnly with no tag should not create a position
TEST_F(GroupedModeTest, ReduceOnlyWithNoTagDoesNotCreatePosition)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  size_t before = tracker.groups().openPositionCount();

  // Close order with reduceOnly but no tag -- should not create new position
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 3.0, true));

  EXPECT_EQ(tracker.groups().openPositionCount(), before);
}

// Regression: closePosition flag with no tag should not create position
TEST_F(GroupedModeTest, ClosePositionFlagNoTagDoesNotCreate)
{
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  size_t before = tracker.groups().openPositionCount();

  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 3.0, false, true));

  EXPECT_EQ(tracker.groups().openPositionCount(), before);
}

TEST(SetPosition, TakesThePlaceOfWhatIsHeldAndRealizesNothing)
{
  constexpr SymbolId kHeld = 1;
  for (const auto mode : {PositionAggregationMode::NET, PositionAggregationMode::PER_SIDE,
                          PositionAggregationMode::GROUPED})
  {
    for (const double position : {4.0, -4.0, 0.0})
    {
      SCOPED_TRACE(testing::Message() << static_cast<int>(mode) << " to " << position);
      MultiModePositionTracker tracker{1, mode};
      tracker.openLong(kHeld, Price::fromDouble(100.0), Quantity::fromDouble(3.0));
      tracker.closeLong(kHeld, Price::fromDouble(110.0), Quantity::fromDouble(1.0));
      tracker.openLong(kHeld, Price::fromDouble(130.0), Quantity::fromDouble(1.0));
      tracker.openShort(kHeld, Price::fromDouble(140.0), Quantity::fromDouble(0.5));
      tracker.openLong(kHeld + 1, Price::fromDouble(7.0), Quantity::fromDouble(2.0));
      const Price realized = tracker.getRealizedPnl(kHeld);
      ASSERT_GT(realized.toDouble(), 0.0);
      // So that the finished pair of before is not what is read after.
      ASSERT_FALSE(tracker.positionSnapshot(kHeld).position.isZero());
      std::vector<std::pair<SymbolId, Quantity>> heard;
      tracker.onPositionChange(
          [&](SymbolId symbol, const MultiModePositionTracker::PositionSnapshot& snap)
          { heard.emplace_back(symbol, snap.netQty()); });

      tracker.setPosition(kHeld, Quantity::fromDouble(position), Price::fromDouble(120.0));

      std::vector expected{std::pair{kHeld, Quantity::fromDouble(position)}};
      EXPECT_EQ(heard, expected);
      const auto now = tracker.positionSnapshot(kHeld);
      EXPECT_EQ(now.position, Quantity::fromDouble(position));
      EXPECT_EQ(now.avgEntryPrice,
                position != 0.0 ? std::optional(Price::fromDouble(120.0)) : std::nullopt);
      EXPECT_EQ(tracker.getLongPosition(kHeld), Quantity::fromDouble(std::max(position, 0.0)));
      EXPECT_EQ(tracker.getShortPosition(kHeld), Quantity::fromDouble(std::max(-position, 0.0)));
      EXPECT_EQ(tracker.getRealizedPnl(kHeld), realized);
      EXPECT_EQ(tracker.getPosition(kHeld + 1), Quantity::fromDouble(2.0));

      tracker.setPosition(kHeld, Quantity{}, Price{});
      tracker.setPosition(kHeld, Quantity{}, Price{});
      if (position != 0.0)
      {
        expected.emplace_back(kHeld, Quantity{});
      }
      EXPECT_EQ(heard, expected);
      EXPECT_EQ(tracker.getRealizedPnl(kHeld), realized);
    }
  }
}

TEST(PositionGroupTrackerTest, OpenAndClosePosition)
{
  PositionGroupTracker gt;

  PositionId pid = gt.openPosition(42, 100, Side::BUY, Price::fromDouble(100.0),
                                   Quantity::fromDouble(5.0));
  EXPECT_EQ(gt.openPositionCount(), 1);
  EXPECT_DOUBLE_EQ(gt.netPosition(100).toDouble(), 5.0);

  gt.closePosition(pid, Price::fromDouble(110.0));
  EXPECT_EQ(gt.openPositionCount(), 0);
  EXPECT_NEAR(gt.totalRealizedPnl().toDouble(), 50.0, 0.01);
}

TEST(PositionGroupTrackerTest, ContractMultiplierScalesRealizedPnl)
{
  PositionGroupTracker gt;

  // 5 units, entry 100, exit 110 -> base PnL 50; a 10x multiplier -> 500.
  PositionId pid = gt.openPosition(42, 100, Side::BUY, Price::fromDouble(100.0),
                                   Quantity::fromDouble(5.0), /*contractMultiplier=*/10.0);
  gt.closePosition(pid, Price::fromDouble(110.0));
  EXPECT_NEAR(gt.totalRealizedPnl().toDouble(), 500.0, 0.01);
}

TEST(PositionGroupTrackerTest, ContractMultiplierPartialClose)
{
  PositionGroupTracker gt;

  PositionId pid = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                   Quantity::fromDouble(10.0), /*contractMultiplier=*/10.0);
  gt.partialClose(pid, Quantity::fromDouble(4.0), Price::fromDouble(120.0));

  auto* pos = gt.getPosition(pid);
  ASSERT_NE(pos, nullptr);
  EXPECT_NEAR(pos->realizedPnl.toDouble(), 800.0, 0.01);  // 4 * 20 * 10
}

TEST(PositionGroupTrackerTest, ContractMultiplierBelowOne)
{
  constexpr int64_t kCoin = Quantity::Scale;
  constexpr int64_t kDollar = Price::Scale;
  struct Case
  {
    int64_t entry;
    int64_t exit;
    int64_t quantity;
    double multiplier;
    int64_t pnl;
  };
  const Case cases[] = {
      // 0.33 * 0.1
      {1000 * kDollar, 1001 * kDollar, 33 * kCoin / 100, 0.1, 3'300'000},
      {1001 * kDollar, 1000 * kDollar, 33 * kCoin / 100, 0.1, -3'300'000},
      // Half of 3 raws, rounded toward zero.
      {100, 103, kCoin, 0.5, 1},
      {103, 100, kCoin, 0.5, -1},
  };
  for (const Case& c : cases)
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE((side == Side::BUY ? "long from " : "short from ") + std::to_string(c.entry) +
                   " to " + std::to_string(c.exit));
      PositionGroupTracker gt;
      const PositionId pid = gt.openPosition(1, 100, side, Price::fromRaw(c.entry),
                                             Quantity::fromRaw(c.quantity), c.multiplier);
      gt.closePosition(pid, Price::fromRaw(c.exit));

      const int64_t expected = side == Side::BUY ? c.pnl : -c.pnl;
      EXPECT_EQ(gt.getPosition(pid)->realizedPnl.raw(), expected);
      EXPECT_EQ(gt.totalRealizedPnl().raw(), expected);
    }
  }
}

TEST(PositionGroupTrackerTest, PartialClosePosition)
{
  PositionGroupTracker gt;

  PositionId pid = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                   Quantity::fromDouble(10.0));
  gt.partialClose(pid, Quantity::fromDouble(4.0), Price::fromDouble(120.0));

  auto* pos = gt.getPosition(pid);
  ASSERT_NE(pos, nullptr);
  EXPECT_FALSE(pos->closed);
  EXPECT_DOUBLE_EQ(pos->quantity.toDouble(), 6.0);
  EXPECT_NEAR(pos->realizedPnl.toDouble(), 80.0, 0.01);
}

TEST(PositionGroupTrackerTest, PartialCloseThenFullClose)
{
  PositionGroupTracker gt;

  PositionId pid = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                   Quantity::fromDouble(10.0));
  gt.partialClose(pid, Quantity::fromDouble(6.0), Price::fromDouble(120.0));
  gt.partialClose(pid, Quantity::fromDouble(4.0), Price::fromDouble(130.0));

  auto* pos = gt.getPosition(pid);
  ASSERT_NE(pos, nullptr);
  EXPECT_TRUE(pos->closed);
  EXPECT_NEAR(pos->realizedPnl.toDouble(), 240.0, 0.01);
}

TEST(PositionGroupTrackerTest, ShortPositionPnl)
{
  PositionGroupTracker gt;

  PositionId pid = gt.openPosition(1, 100, Side::SELL, Price::fromDouble(200.0),
                                   Quantity::fromDouble(3.0));
  gt.closePosition(pid, Price::fromDouble(180.0));
  EXPECT_NEAR(gt.totalRealizedPnl().toDouble(), 60.0, 0.01);
}

TEST(PositionGroupTrackerTest, ShortPositionLoss)
{
  PositionGroupTracker gt;

  PositionId pid = gt.openPosition(1, 100, Side::SELL, Price::fromDouble(200.0),
                                   Quantity::fromDouble(3.0));
  gt.closePosition(pid, Price::fromDouble(220.0));
  EXPECT_NEAR(gt.totalRealizedPnl().toDouble(), -60.0, 0.01);
}

TEST(PositionGroupTrackerTest, PruneClosedPositions)
{
  PositionGroupTracker gt;

  gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0), Quantity::fromDouble(1.0));
  PositionId pid2 = gt.openPosition(2, 100, Side::BUY, Price::fromDouble(200.0),
                                    Quantity::fromDouble(1.0));

  gt.closePosition(pid2, Price::fromDouble(210.0));
  gt.pruneClosedPositions();

  EXPECT_EQ(gt.openPositionCount(), 1);
  EXPECT_EQ(gt.getPositionByOrder(2), nullptr);
  EXPECT_NE(gt.getPositionByOrder(1), nullptr);
}

// Regression: prune should clean up stale IDs in groups
TEST(PositionGroupTrackerTest, PruneCleanupGroupRefs)
{
  PositionGroupTracker gt;

  PositionId p1 = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                  Quantity::fromDouble(1.0));
  PositionId p2 = gt.openPosition(2, 100, Side::BUY, Price::fromDouble(200.0),
                                  Quantity::fromDouble(1.0));

  GroupId gid = gt.createGroup();
  gt.assignToGroup(p1, gid);
  gt.assignToGroup(p2, gid);

  gt.closePosition(p2, Price::fromDouble(210.0));
  gt.pruneClosedPositions();

  const auto* group = gt.getGroup(gid);
  ASSERT_NE(group, nullptr);
  // After prune, only p1 should remain in group
  EXPECT_EQ(group->positionIds.size(), 1);
  EXPECT_EQ(group->positionIds[0], p1);
}

// An order can have a closed position and an open one. Dropping the closed one
// must not lose the way from the order to the other.
TEST(PositionGroupTrackerTest, PruneKeepsTheOpenPositionOfTheSameOrder)
{
  PositionGroupTracker gt;
  const GroupId gid = gt.createGroup();

  std::vector<PositionId> closed;
  for (int i = 0; i < 3; ++i)
  {
    const PositionId pid = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                           Quantity::fromDouble(1.0));
    gt.assignToGroup(pid, gid);
    gt.closePosition(pid, Price::fromDouble(110.0));
    closed.push_back(pid);
  }
  const PositionId open = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(105.0),
                                          Quantity::fromDouble(2.0));
  gt.assignToGroup(open, gid);

  gt.pruneClosedPositions();

  for (const PositionId pid : closed)
  {
    EXPECT_EQ(gt.getPosition(pid), nullptr);
  }
  ASSERT_NE(gt.getPositionByOrder(1), nullptr);
  EXPECT_EQ(gt.getPositionByOrder(1)->positionId, open);
  EXPECT_EQ(gt.getGroup(gid)->positionIds, std::vector<PositionId>{open});

  gt.closePosition(open, Price::fromDouble(110.0));
  gt.pruneClosedPositions();
  EXPECT_EQ(gt.getPositionByOrder(1), nullptr);
}

TEST(PositionGroupTrackerTest, MultipleSymbolNetPosition)
{
  PositionGroupTracker gt;

  gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0), Quantity::fromDouble(3.0));
  gt.openPosition(2, 100, Side::SELL, Price::fromDouble(110.0), Quantity::fromDouble(1.0));
  gt.openPosition(3, 200, Side::SELL, Price::fromDouble(50.0), Quantity::fromDouble(5.0));

  EXPECT_DOUBLE_EQ(gt.netPosition(100).toDouble(), 2.0);
  EXPECT_DOUBLE_EQ(gt.netPosition(200).toDouble(), -5.0);
  EXPECT_EQ(gt.openPositionCount(100), 2);
  EXPECT_EQ(gt.openPositionCount(200), 1);
}

TEST(PositionGroupTrackerTest, GroupPnlRecursive)
{
  PositionGroupTracker gt;

  PositionId p1 = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                  Quantity::fromDouble(1.0));
  PositionId p2 = gt.openPosition(2, 100, Side::BUY, Price::fromDouble(200.0),
                                  Quantity::fromDouble(1.0));
  PositionId p3 = gt.openPosition(3, 100, Side::BUY, Price::fromDouble(300.0),
                                  Quantity::fromDouble(1.0));

  GroupId parent = gt.createGroup();
  GroupId child = gt.createGroup(parent);

  gt.assignToGroup(p1, parent);
  gt.assignToGroup(p2, child);
  gt.assignToGroup(p3, child);

  gt.closePosition(p1, Price::fromDouble(150.0));
  gt.closePosition(p2, Price::fromDouble(180.0));
  gt.closePosition(p3, Price::fromDouble(350.0));

  EXPECT_NEAR(gt.groupRealizedPnl(child).toDouble(), 30.0, 0.01);
  EXPECT_NEAR(gt.groupRealizedPnl(parent).toDouble(), 80.0, 0.01);
}

TEST(PositionGroupTrackerTest, ForEachOpen)
{
  PositionGroupTracker gt;

  gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0), Quantity::fromDouble(1.0));
  PositionId p2 = gt.openPosition(2, 100, Side::SELL, Price::fromDouble(200.0),
                                  Quantity::fromDouble(2.0));
  gt.openPosition(3, 200, Side::BUY, Price::fromDouble(300.0), Quantity::fromDouble(3.0));

  gt.closePosition(p2, Price::fromDouble(190.0));

  int count = 0;
  gt.forEachOpen([&count](const IndividualPosition& pos)
                 {
    (void)pos;
    ++count; });
  EXPECT_EQ(count, 2);
}

TEST(PositionReconcilerTest, DetectsMismatch)
{
  PositionReconciler reconciler;

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  auto mismatches = reconciler.reconcile(exchange,
                                         [](SymbolId) -> std::pair<Quantity, Price>
                                         {
                                           return {Quantity::fromDouble(3.0), Price::fromDouble(100.0)};
                                         });

  ASSERT_EQ(mismatches.size(), 1);
  EXPECT_DOUBLE_EQ(mismatches[0].exchangeQuantity.toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(mismatches[0].localQuantity.toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(mismatches[0].quantityDiff().toDouble(), 2.0);
}

TEST(PositionReconcilerTest, NoMismatchWhenMatching)
{
  PositionReconciler reconciler;

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  auto mismatches = reconciler.reconcile(exchange,
                                         [](SymbolId) -> std::pair<Quantity, Price>
                                         {
                                           return {Quantity::fromDouble(5.0), Price::fromDouble(100.0)};
                                         });

  EXPECT_TRUE(mismatches.empty());
}

TEST(PositionReconcilerTest, ReconcileAndApply)
{
  PositionReconciler reconciler;
  reconciler.setMismatchHandler([](const PositionMismatch&)
                                { return ReconcileAction::ACCEPT_EXCHANGE; });

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  Quantity adjustedQty{};
  Price adjustedPrice{};

  reconciler.reconcileAndApply(exchange, [](SymbolId) -> std::pair<Quantity, Price>
                               { return {Quantity::fromDouble(3.0), Price::fromDouble(95.0)}; }, [&](SymbolId, Quantity qty, Price price)
                               {
      adjustedQty = qty;
      adjustedPrice = price; });

  EXPECT_DOUBLE_EQ(adjustedQty.toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(adjustedPrice.toDouble(), 100.0);
}

TEST(PositionReconcilerTest, FlagOnlyDoesNotAdjust)
{
  PositionReconciler reconciler;
  reconciler.setMismatchHandler([](const PositionMismatch&)
                                { return ReconcileAction::FLAG_ONLY; });

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  bool adjustCalled = false;

  reconciler.reconcileAndApply(exchange, [](SymbolId) -> std::pair<Quantity, Price>
                               { return {Quantity::fromDouble(3.0), Price::fromDouble(95.0)}; }, [&](SymbolId, Quantity, Price)
                               { adjustCalled = true; });

  EXPECT_FALSE(adjustCalled);
}

TEST(PositionReconcilerTest, AcceptLocalSkipsAdjust)
{
  PositionReconciler reconciler;
  reconciler.setMismatchHandler([](const PositionMismatch&)
                                { return ReconcileAction::ACCEPT_LOCAL; });

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  bool adjustCalled = false;

  auto mismatches = reconciler.reconcileAndApply(exchange, [](SymbolId) -> std::pair<Quantity, Price>
                                                 { return {Quantity::fromDouble(3.0), Price::fromDouble(95.0)}; }, [&](SymbolId, Quantity, Price)
                                                 { adjustCalled = true; });

  EXPECT_FALSE(adjustCalled);
  EXPECT_EQ(mismatches.size(), 1);
}

TEST(PositionReconcilerTest, MultipleSymbolReconciliation)
{
  PositionReconciler reconciler;
  reconciler.setMismatchHandler([](const PositionMismatch&)
                                { return ReconcileAction::ACCEPT_EXCHANGE; });

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
      {200, Quantity::fromDouble(3.0), Price::fromDouble(50.0)},
      {300, Quantity::fromDouble(10.0), Price::fromDouble(200.0)},
  };

  std::vector<std::pair<SymbolId, Quantity>> adjustments;

  reconciler.reconcileAndApply(exchange, [](SymbolId sym) -> std::pair<Quantity, Price>
                               {
      if (sym == 100){ return {Quantity::fromDouble(5.0), Price::fromDouble(100.0)};
}
      if (sym == 200){ return {Quantity::fromDouble(1.0), Price::fromDouble(50.0)};
}
      return {Quantity::fromDouble(8.0), Price::fromDouble(200.0)}; }, [&](SymbolId sym, Quantity qty, Price)
                               { adjustments.emplace_back(sym, qty); });

  ASSERT_EQ(adjustments.size(), 2);
  EXPECT_EQ(adjustments[0].first, 200u);
  EXPECT_DOUBLE_EQ(adjustments[0].second.toDouble(), 3.0);
  EXPECT_EQ(adjustments[1].first, 300u);
  EXPECT_DOUBLE_EQ(adjustments[1].second.toDouble(), 10.0);
}

TEST(PositionReconcilerTest, ReconcileWithRealTracker)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET, CostBasisMethod::FIFO};
  PositionReconciler reconciler;

  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 3.0));

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  auto mismatches = reconciler.reconcile(exchange,
                                         [&](SymbolId sym) -> std::pair<Quantity, Price>
                                         {
                                           return {tracker.getPosition(sym), Price::fromDouble(100.0)};
                                         });

  ASSERT_EQ(mismatches.size(), 1);
  EXPECT_DOUBLE_EQ(mismatches[0].localQuantity.toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(mismatches[0].exchangeQuantity.toDouble(), 5.0);
}

// Regression: bidirectional reconciliation detects local-only positions
TEST(PositionReconcilerTest, BidirectionalDetectsLocalOnly)
{
  PositionReconciler reconciler;

  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  auto mismatches = reconciler.reconcile(exchange,
                                         [](SymbolId sym) -> std::pair<Quantity, Price>
                                         {
                                           if (sym == 100)
                                           {
                                             return {Quantity::fromDouble(5.0), Price::fromDouble(100.0)};
                                           }
                                           if (sym == 200)
                                           {
                                             return {Quantity::fromDouble(3.0), Price::fromDouble(50.0)};
                                           }
                                           return {Quantity{}, Price{}};
                                         },
                                         {100, 200});

  ASSERT_EQ(mismatches.size(), 1);
  EXPECT_EQ(mismatches[0].symbol, 200u);
  EXPECT_DOUBLE_EQ(mismatches[0].localQuantity.toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(mismatches[0].exchangeQuantity.toDouble(), 0.0);
}

// Regression: bidirectional with zero local position is not a mismatch
TEST(PositionReconcilerTest, BidirectionalIgnoresZeroLocalPositions)
{
  PositionReconciler reconciler;

  std::vector<ExchangePosition> exchange = {};

  auto mismatches = reconciler.reconcile(exchange,
                                         [](SymbolId) -> std::pair<Quantity, Price>
                                         {
                                           return {Quantity{}, Price{}};
                                         },
                                         {100, 200});

  EXPECT_TRUE(mismatches.empty());
}

TEST(MultiExecutionListenerTest, DistributesToAllTrackers)
{
  MultiExecutionListener dist{0};
  auto net = std::make_shared<MultiModePositionTracker>(1, PositionAggregationMode::NET);
  auto perSide = std::make_shared<MultiModePositionTracker>(2, PositionAggregationMode::PER_SIDE);
  auto grouped = std::make_shared<MultiModePositionTracker>(3, PositionAggregationMode::GROUPED);

  dist.addListener(net.get());
  dist.addListener(perSide.get());
  dist.addListener(grouped.get());

  dist.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));

  EXPECT_DOUBLE_EQ(net->getPosition(100).toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(perSide->getLongPosition(100).toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(grouped->getPosition(100).toDouble(), 5.0);
}

TEST(MultiExecutionListenerTest, PartialFillDistributed)
{
  MultiExecutionListener dist{0};
  auto net = std::make_shared<MultiModePositionTracker>(1, PositionAggregationMode::NET);
  auto grouped = std::make_shared<MultiModePositionTracker>(2, PositionAggregationMode::GROUPED);
  dist.addListener(net.get());
  dist.addListener(grouped.get());

  auto order = makeOrder(1, 100, Side::BUY, 100.0, 10.0);
  dist.onOrderPartiallyFilled(order, Quantity::fromDouble(3.0));
  dist.onOrderPartiallyFilled(order, Quantity::fromDouble(4.0));

  EXPECT_DOUBLE_EQ(net->getPosition(100).toDouble(), 7.0);
  EXPECT_DOUBLE_EQ(grouped->getPosition(100).toDouble(), 7.0);
}

TEST(MultiExecutionListenerTest, CancelDistributed)
{
  MultiExecutionListener dist{0};
  auto grouped = std::make_shared<MultiModePositionTracker>(1, PositionAggregationMode::GROUPED);
  dist.addListener(grouped.get());

  auto order = makeOrder(1, 100, Side::BUY, 100.0, 5.0);
  dist.onOrderFilled(order);

  EXPECT_EQ(grouped->groups().openPositionCount(), 1);
}

TEST(MultiExecutionListenerTest, ConsistentPnlAcrossTrackers)
{
  MultiExecutionListener dist{0};
  auto net = std::make_shared<MultiModePositionTracker>(1, PositionAggregationMode::NET);
  auto perSide = std::make_shared<MultiModePositionTracker>(2, PositionAggregationMode::PER_SIDE);
  dist.addListener(net.get());
  dist.addListener(perSide.get());

  dist.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 10.0));
  dist.onOrderFilled(makeOrder(2, 100, Side::SELL, 110.0, 10.0, true));

  double netPnl = net->getRealizedPnl(100).toDouble();
  double perSidePnl = perSide->getRealizedPnl(100).toDouble();
  EXPECT_NEAR(netPnl, 100.0, 0.01);
  EXPECT_NEAR(perSidePnl, 100.0, 0.01);
}

TEST(SnapshotTest, NetModeSnapshot)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));

  auto snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), 0.0);
  EXPECT_NEAR(snap.longAvgEntry.toDouble(), 100.0, 0.01);
  EXPECT_DOUBLE_EQ(snap.netQty().toDouble(), 5.0);
}

TEST(SnapshotTest, NetModeShortSnapshot)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 200.0, 3.0));

  auto snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), 3.0);
  EXPECT_NEAR(snap.shortAvgEntry.toDouble(), 200.0, 0.01);
  EXPECT_DOUBLE_EQ(snap.netQty().toDouble(), -3.0);
}

TEST(SnapshotTest, PerSideSnapshot)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 200.0, 3.0));

  auto snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), 3.0);
  EXPECT_NEAR(snap.longAvgEntry.toDouble(), 100.0, 0.01);
  EXPECT_NEAR(snap.shortAvgEntry.toDouble(), 200.0, 0.01);
  EXPECT_DOUBLE_EQ(snap.netQty().toDouble(), 2.0);
}

TEST(SnapshotTest, GroupedSnapshot)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 3.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 200.0, 1.0));

  auto snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), 1.0);
  EXPECT_NEAR(snap.longAvgEntry.toDouble(), 100.0, 0.01);
  EXPECT_NEAR(snap.shortAvgEntry.toDouble(), 200.0, 0.01);
}

TEST(SnapshotTest, UnrealizedPnlLong)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 10.0));

  auto upnl = tracker.getUnrealizedPnl(100, Price::fromDouble(120.0));
  EXPECT_NEAR(upnl.toDouble(), 200.0, 0.01);
}

TEST(SnapshotTest, UnrealizedPnlShort)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 200.0, 5.0));

  auto upnl = tracker.getUnrealizedPnl(100, Price::fromDouble(180.0));
  EXPECT_NEAR(upnl.toDouble(), 100.0, 0.01);
}

TEST(SnapshotTest, UnrealizedPnlPerSideBothSides)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 200.0, 3.0));

  // Price at 150: long profit = (150-100)*5=250, short loss = (200-150)*3=150
  auto upnl = tracker.getUnrealizedPnl(100, Price::fromDouble(150.0));
  EXPECT_NEAR(upnl.toDouble(), 400.0, 0.01);
}

TEST(SnapshotTest, EmptyPositionSnapshotIsZero)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  auto snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(snap.unrealizedPnl(Price::fromDouble(100.0)).toDouble(), 0.0);
}

TEST(GroupedQueryTest, GetOpenPositionsBySymbol)
{
  PositionGroupTracker gt;
  gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0), Quantity::fromDouble(1.0));
  gt.openPosition(2, 100, Side::SELL, Price::fromDouble(200.0), Quantity::fromDouble(2.0));
  gt.openPosition(3, 200, Side::BUY, Price::fromDouble(50.0), Quantity::fromDouble(3.0));
  PositionId p4 = gt.openPosition(4, 100, Side::BUY, Price::fromDouble(150.0), Quantity::fromDouble(1.0));
  gt.closePosition(p4, Price::fromDouble(160.0));

  auto positions = gt.getOpenPositions(100);
  EXPECT_EQ(positions.size(), 2);

  auto positions200 = gt.getOpenPositions(200);
  EXPECT_EQ(positions200.size(), 1);
}

// getOpenPositions() and forEachOpen() used to hand positions out
// in whatever order _positions (a std::unordered_map<PositionId, ...>)
// happened to enumerate them -- hash-bucket order, a property of the
// standard library rather than of the data. Both are fixed to sort by
// PositionId first.
//
// A single fixed key layout is not enough to exercise this on every
// library: libc++/libstdc++ scramble a small dense integer key range by
// hash bucket, but MSVC STL keeps such a range close to insertion order, so
// the plain "open 20 positions in a row" layout used here previously came
// back already sorted on windows-clang-cl and the test's own self-check
// (correctly) refused to claim it was testing anything.
// positionKeyLayoutAttempts() tries a few different concrete key layouts
// for the same 20 logical positions -- spacer positions on a different
// symbol never show up in getOpenPositions(100) and are filtered out of the
// forEachOpen callback below -- and the test uses the first layout whose
// real ids do not enumerate in ascending order on this build.
TEST(GroupedQueryTest, GetOpenPositionsAndForEachOpenAreOrderedByPositionId)
{
  constexpr size_t kCount = 20;
  PositionGroupTracker gt;
  bool found = false;

  for (const auto& attempt : positionKeyLayoutAttempts(kCount))
  {
    PositionGroupTracker trial;
    OrderId nextOrderId = 1;
    std::vector<PositionId> realIds;
    for (size_t i = 0; i < kCount; ++i)
    {
      for (int g = 0; g < attempt.gapsBeforeEach[i]; ++g)
      {
        // Spacer on a different symbol: excluded from getOpenPositions(100)
        // by construction, and filtered out of the forEachOpen callback
        // below.
        trial.openPosition(nextOrderId++, 999, Side::BUY, Price::fromDouble(100.0),
                           Quantity::fromDouble(1.0));
      }
      PositionId pid = trial.openPosition(nextOrderId++, 100, Side::BUY, Price::fromDouble(100.0),
                                          Quantity::fromDouble(1.0));
      realIds.push_back(pid);
    }

    std::vector<PositionId> realIdSet = realIds;
    std::sort(realIdSet.begin(), realIdSet.end());

    std::vector<PositionId> nativeOrderReal;
    for (const auto& [pid, pos] : trial.positions())
    {
      if (std::binary_search(realIdSet.begin(), realIdSet.end(), pid))
      {
        nativeOrderReal.push_back(pid);
      }
    }

    if (!std::is_sorted(nativeOrderReal.begin(), nativeOrderReal.end()))
    {
      gt = std::move(trial);
      found = true;
      break;
    }
  }

  if (!found)
  {
    GTEST_SKIP() << "unordered_map<PositionId, IndividualPosition> enumerated "
                    "the real ids in ascending order under every insertion "
                    "pattern tried on this standard library; cannot exercise "
                    "bucket-order sensitivity here";
  }

  auto openPositions = gt.getOpenPositions(100);
  ASSERT_EQ(openPositions.size(), kCount);
  std::vector<PositionId> fromGetOpen;
  for (const auto* p : openPositions)
  {
    fromGetOpen.push_back(p->positionId);
  }
  EXPECT_TRUE(std::is_sorted(fromGetOpen.begin(), fromGetOpen.end()));

  std::vector<PositionId> fromForEach;
  gt.forEachOpen(
      [&fromForEach](const IndividualPosition& p)
      {
        if (p.symbol == 100)
        {
          fromForEach.push_back(p.positionId);
        }
      });
  EXPECT_EQ(fromForEach.size(), kCount);
  EXPECT_TRUE(std::is_sorted(fromForEach.begin(), fromForEach.end()));
}

TEST(ReconcileConvenienceTest, ReconcileWithTracker)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 3.0));

  PositionReconciler reconciler;
  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  auto mismatches = reconcileWith(reconciler, tracker, exchange);
  ASSERT_EQ(mismatches.size(), 1);
  EXPECT_DOUBLE_EQ(mismatches[0].localQuantity.toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(mismatches[0].exchangeQuantity.toDouble(), 5.0);
}

TEST(ReconcileConvenienceTest, ReconcileWithMatchingPositions)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));

  PositionReconciler reconciler;
  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  auto mismatches = reconcileWith(reconciler, tracker, exchange);
  EXPECT_TRUE(mismatches.empty());
}

TEST(ResetTest, NetModeReset)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 5.0);

  tracker.reset();
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.getRealizedPnl(100).toDouble(), 0.0);
}

TEST(ResetTest, PerSideReset)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE};
  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(5.0));
  tracker.openShort(100, Price::fromDouble(200.0), Quantity::fromDouble(3.0));

  tracker.reset();
  EXPECT_DOUBLE_EQ(tracker.getLongPosition(100).toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.getShortPosition(100).toDouble(), 0.0);
}

TEST(ResetTest, GroupedReset)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(1.0), 10);
  tracker.openLong(100, Price::fromDouble(200.0), Quantity::fromDouble(1.0), 10);

  tracker.reset();
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 0.0);
  EXPECT_EQ(tracker.groups().openPositionCount(), 0);
}

TEST(PositionChangeCallbackTest, FiresOnFill)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};

  SymbolId capturedSym{};
  double capturedQty = 0;
  tracker.onPositionChange([&](SymbolId sym, const MultiModePositionTracker::PositionSnapshot& snap)
                           {
    capturedSym = sym;
    capturedQty = snap.netQty().toDouble(); });

  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  EXPECT_EQ(capturedSym, 100u);
  EXPECT_DOUBLE_EQ(capturedQty, 5.0);
}

TEST(PositionChangeCallbackTest, FiresOnExplicitFill)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE};

  int callCount = 0;
  tracker.onPositionChange([&](SymbolId, const MultiModePositionTracker::PositionSnapshot&)
                           { ++callCount; });

  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(5.0));
  tracker.closeLong(100, Price::fromDouble(110.0), Quantity::fromDouble(5.0));
  EXPECT_EQ(callCount, 2);
}

TEST(PositionChangeCallbackTest, NoCallbackNoCrash)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 5.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 5.0);
}

TEST(GroupUnrealizedPnlTest, SingleGroup)
{
  PositionGroupTracker gt;
  PositionId p1 = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                  Quantity::fromDouble(5.0));
  PositionId p2 = gt.openPosition(2, 100, Side::SELL, Price::fromDouble(200.0),
                                  Quantity::fromDouble(3.0));

  GroupId gid = gt.createGroup();
  gt.assignToGroup(p1, gid);
  gt.assignToGroup(p2, gid);

  // Price at 150: long uPnL = (150-100)*5 = 250, short uPnL = -(150-200)*3 = 150
  auto upnl = gt.groupUnrealizedPnl(gid, Price::fromDouble(150.0));
  EXPECT_NEAR(upnl.toDouble(), 400.0, 0.01);
}

TEST(GroupUnrealizedPnlTest, RecursiveSubGroups)
{
  PositionGroupTracker gt;
  PositionId p1 = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                  Quantity::fromDouble(1.0));
  PositionId p2 = gt.openPosition(2, 100, Side::BUY, Price::fromDouble(200.0),
                                  Quantity::fromDouble(1.0));

  GroupId parent = gt.createGroup();
  GroupId child = gt.createGroup(parent);
  gt.assignToGroup(p1, parent);
  gt.assignToGroup(p2, child);

  // Price 150: p1 uPnL = 50, p2 uPnL = -50. Total = 0
  auto upnl = gt.groupUnrealizedPnl(parent, Price::fromDouble(150.0));
  EXPECT_NEAR(upnl.toDouble(), 0.0, 0.01);
}

TEST(LockedGroupsTest, ThreadSafeAccess)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(5.0));

  auto positions = tracker.lockedGroups()->getOpenPositions(100);
  EXPECT_EQ(positions.size(), 1);
}

TEST(AtomicReconcileTest, ReconcileMethodOnTracker)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::NET};
  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 3.0));

  PositionReconciler reconciler;
  std::vector<ExchangePosition> exchange = {
      {100, Quantity::fromDouble(5.0), Price::fromDouble(100.0)},
  };

  auto mismatches = tracker.reconcile(reconciler, exchange);
  ASSERT_EQ(mismatches.size(), 1);
  EXPECT_DOUBLE_EQ(mismatches[0].localQuantity.toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(mismatches[0].exchangeQuantity.toDouble(), 5.0);
}

// An untagged close in GROUPED mode used to return having done nothing at
// all. A position opened and closed through the documented API stayed open,
// its realized PnL was lost, and the subscriber was still told the position
// had changed.
TEST(GroupedCloseTest, UntaggedCloseClosesThePosition)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};

  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(10.0));
  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 10.0);

  tracker.closeLong(100, Price::fromDouble(120.0), Quantity::fromDouble(10.0));

  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 200.0, 0.01);
}

// Same for a reduce-only order arriving on the execution bus with no tag,
// which is what Strategy::emitClosePosition sends.
TEST(GroupedCloseTest, UntaggedReduceOnlyFillClosesThePosition)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};

  tracker.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 10.0));
  ASSERT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 10.0);

  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 10.0, true));

  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 200.0, 0.01);
}

// A tagged close still stays inside its own group.
TEST(GroupedCloseTest, TaggedCloseStaysWithinItsGroup)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};

  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(4.0), 7);
  tracker.openLong(100, Price::fromDouble(100.0), Quantity::fromDouble(6.0), 9);

  tracker.closeLong(100, Price::fromDouble(120.0), Quantity::fromDouble(10.0), 7);

  EXPECT_DOUBLE_EQ(tracker.getPosition(100).toDouble(), 6.0);
  EXPECT_NEAR(tracker.getRealizedPnl(100).toDouble(), 80.0, 0.01);
}

// A later part of the same order tops the position up, and the entry price
// has to blend. Keeping the first part's price reported 5@100 plus 5@200 as
// ten units held at 100.
TEST(GroupedCloseTest, PartialFillsOnOneOrderBlendTheEntryPrice)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};

  Order order = makeOrder(1, 100, Side::BUY, 100.0, 10.0);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(200.0));

  auto snap = tracker.snapshot(100);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), 10.0);
  EXPECT_NEAR(snap.longAvgEntry.toDouble(), 150.0, 0.01);
}

// A fill that changes nothing must not tell subscribers the position changed.
TEST(GroupedCloseTest, NoCallbackWhenTheFillChangesNothing)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};

  int calls = 0;
  tracker.onPositionChange([&](SymbolId, const MultiModePositionTracker::PositionSnapshot&)
                           { ++calls; });

  // Reduce-only against no position at all.
  tracker.onOrderFilled(makeOrder(1, 100, Side::SELL, 120.0, 10.0, true));
  EXPECT_EQ(calls, 0);

  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 100.0, 10.0));
  EXPECT_EQ(calls, 1);
}

// A position is told in several places, each worked out on its own. All of
// them have to give one size and one entry price. A short has a negative
// quantity, and a flat book an entry of zero.
static void expectGroupedPosition(const MultiModePositionTracker& tracker, SymbolId symbol,
                                  double quantity, double entry, size_t positions)
{
  const double longQty = std::max(quantity, 0.0);
  const double shortQty = std::max(-quantity, 0.0);
  EXPECT_DOUBLE_EQ(tracker.getPosition(symbol).toDouble(), quantity);

  const auto snap = tracker.snapshot(symbol);
  EXPECT_DOUBLE_EQ(snap.longQty.toDouble(), longQty);
  EXPECT_DOUBLE_EQ(snap.shortQty.toDouble(), shortQty);
  EXPECT_DOUBLE_EQ(snap.longAvgEntry.toDouble(), longQty > 0.0 ? entry : 0.0);
  EXPECT_DOUBLE_EQ(snap.shortAvgEntry.toDouble(), shortQty > 0.0 ? entry : 0.0);

  const std::optional<Price> average = tracker.getAverageEntryPrice(symbol);
  EXPECT_EQ(average.has_value(), quantity != 0.0);
  EXPECT_DOUBLE_EQ(average.value_or(Price{}).toDouble(), entry);

  const PositionSnapshot pair = tracker.positionSnapshot(symbol);
  EXPECT_DOUBLE_EQ(pair.position.toDouble(), quantity);
  EXPECT_EQ(pair.avgEntryPrice.has_value(), quantity != 0.0);
  EXPECT_DOUBLE_EQ(pair.avgEntryPrice.value_or(Price{}).toDouble(), entry);

  EXPECT_EQ(tracker.groups().openPositionCount(symbol), positions);
}

struct LaterPartCase
{
  Side side;
  uint16_t orderTag;
  uint16_t closeTag;
};

// Order 1 is filled in parts, and reduce-only orders close what it has opened
// before it is done. NET gets the same fills.
class GroupedLaterPartTest : public ::testing::TestWithParam<LaterPartCase>
{
 protected:
  static constexpr SymbolId kSymbol = 100;

  void fillPart(double qty, double price)
  {
    const auto& [side, orderTag, closeTag] = GetParam();
    apply(makeOrder(1, kSymbol, side, 100.0, 100.0, false, false, orderTag), qty, price);
  }

  void close(double qty, double price)
  {
    const auto& [side, orderTag, closeTag] = GetParam();
    const Side opposite = side == Side::BUY ? Side::SELL : Side::BUY;
    apply(makeOrder(_nextCloseId++, kSymbol, opposite, price, qty, true, false, closeTag), qty,
          price);
  }

  // Quantity and profit as a buying order has them, a selling one has the opposite.
  double sign() const { return GetParam().side == Side::BUY ? 1.0 : -1.0; }

  void expectPosition(double qty, double entry, size_t positions = 1) const
  {
    expectGroupedPosition(tracker, kSymbol, sign() * qty, entry, positions);
  }

  void expectFlatWithProfit(double profit) const
  {
    expectGroupedPosition(tracker, kSymbol, 0.0, 0.0, 0);
    EXPECT_DOUBLE_EQ(tracker.getRealizedPnl(kSymbol).toDouble(), sign() * profit);
    EXPECT_EQ(tracker.getRealizedPnl(kSymbol).raw(), net.getRealizedPnl(kSymbol).raw());
  }

  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  MultiModePositionTracker net{2, PositionAggregationMode::NET};

 private:
  void apply(const Order& order, double qty, double price)
  {
    for (MultiModePositionTracker* each : {&tracker, &net})
    {
      each->onOrderPartiallyFilled(order, Quantity::fromDouble(qty), Price::fromDouble(price));
    }
  }

  OrderId _nextCloseId{1000};
};

INSTANTIATE_TEST_SUITE_P(
    BothSidesAndTags, GroupedLaterPartTest,
    ::testing::Values(LaterPartCase{Side::BUY, 0, 0}, LaterPartCase{Side::BUY, 7, 0},
                      LaterPartCase{Side::BUY, 7, 7}, LaterPartCase{Side::SELL, 0, 0},
                      LaterPartCase{Side::SELL, 7, 0}, LaterPartCase{Side::SELL, 7, 7}),
    [](const ::testing::TestParamInfo<LaterPartCase>& info)
    {
      const LaterPartCase& given = info.param;
      return std::string(given.side == Side::BUY ? "Buy" : "Sell") +
             (given.orderTag == 0 ? "Untagged" : "Tagged") +
             (given.closeTag == 0 ? "ClosedByUntagged" : "ClosedByTagged");
    });

// The closed part has nothing to do with what the new one was bought for.
TEST_P(GroupedLaterPartTest, OpensAPositionAtItsOwnPrice)
{
  fillPart(5.0, 100.0);
  close(5.0, 120.0);
  expectPosition(0.0, 0.0, 0);

  fillPart(5.0, 110.0);
  expectPosition(5.0, 110.0);

  fillPart(5.0, 130.0);
  expectPosition(10.0, 120.0);
}

TEST_P(GroupedLaterPartTest, ClosesWithTheProfitOfNet)
{
  fillPart(5.0, 100.0);
  close(5.0, 120.0);
  fillPart(5.0, 110.0);

  close(3.0, 140.0);
  expectPosition(2.0, 110.0);
  close(2.0, 90.0);
  expectFlatWithProfit(100.0 + 90.0 - 40.0);
}

TEST_P(GroupedLaterPartTest, OpensAPositionAfterTheLastOfSeveralCloses)
{
  fillPart(6.0, 100.0);
  close(1.0, 101.0);
  close(2.0, 102.0);
  close(3.0, 103.0);
  expectFlatWithProfit(1.0 + 4.0 + 9.0);

  fillPart(5.0, 110.0);
  expectPosition(5.0, 110.0);
  close(5.0, 115.0);
  expectFlatWithProfit(14.0 + 25.0);
}

TEST_P(GroupedLaterPartTest, OpensAPositionAfterEveryClose)
{
  double profit = 0.0;
  for (int cycle = 0; cycle < 6; ++cycle)
  {
    SCOPED_TRACE("cycle " + std::to_string(cycle));
    const double price = 100.0 + 10.0 * cycle;
    fillPart(2.0, price);
    expectPosition(2.0, price);
    fillPart(2.0, price + 4.0);
    expectPosition(4.0, price + 2.0);
    close(1.0, price + 5.0);
    close(3.0, price + 1.0 + cycle);
    profit += 3.0 + 3.0 * (cycle - 1.0);
    expectFlatWithProfit(profit);
  }
}

TEST_P(GroupedLaterPartTest, LeavesTheClosedPositionAsItWas)
{
  fillPart(5.0, 100.0);
  auto& groups = tracker.groups();
  const PositionId first = groups.getPositionByOrder(1)->positionId;
  const auto expectFirstClosed = [&]
  {
    const IndividualPosition* pos = groups.getPosition(first);
    ASSERT_NE(pos, nullptr);
    EXPECT_TRUE(pos->closed);
    EXPECT_EQ(pos->quantity.raw(), 0);
    EXPECT_DOUBLE_EQ(pos->entryPrice.toDouble(), 100.0);
    EXPECT_DOUBLE_EQ(pos->realizedPnl.toDouble(), sign() * 100.0);
  };

  close(5.0, 120.0);
  expectFirstClosed();
  fillPart(5.0, 110.0);
  expectFirstClosed();

  const IndividualPosition* second = groups.getPositionByOrder(1);
  ASSERT_NE(second, nullptr);
  EXPECT_NE(second->positionId, first);
  EXPECT_EQ(second->originOrderId, 1u);
  EXPECT_EQ(second->side, GetParam().side);
  EXPECT_FALSE(second->closed);
  EXPECT_DOUBLE_EQ(second->quantity.toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(second->realizedPnl.toDouble(), 0.0);

  close(5.0, 140.0);
  expectFirstClosed();
  EXPECT_TRUE(second->closed);
  EXPECT_DOUBLE_EQ(second->realizedPnl.toDouble(), sign() * 150.0);
}

// Pruning drops the closed position of the order, not the way from the order
// to the open one.
TEST_P(GroupedLaterPartTest, IsStillToppedUpAfterAPrune)
{
  fillPart(5.0, 100.0);
  auto& groups = tracker.groups();
  const PositionId first = groups.getPositionByOrder(1)->positionId;
  close(5.0, 120.0);
  fillPart(5.0, 110.0);

  groups.pruneClosedPositions();
  EXPECT_EQ(groups.getPosition(first), nullptr);
  const IndividualPosition* open = groups.getPositionByOrder(1);
  ASSERT_NE(open, nullptr);
  EXPECT_FALSE(open->closed);
  const PositionId second = open->positionId;

  fillPart(5.0, 130.0);
  expectPosition(10.0, 120.0);
  ASSERT_NE(groups.getPositionByOrder(1), nullptr);
  EXPECT_EQ(groups.getPositionByOrder(1)->positionId, second);

  close(10.0, 125.0);
  expectFlatWithProfit(100.0 + 50.0);
}

TEST_P(GroupedLaterPartTest, IsToldToSubscribersOnce)
{
  std::vector<std::array<double, 3>> heard;
  tracker.onPositionChange(
      [&](SymbolId, const MultiModePositionTracker::PositionSnapshot& snap)
      {
        const Price entry = GetParam().side == Side::BUY ? snap.longAvgEntry : snap.shortAvgEntry;
        heard.push_back({sign() * snap.netQty().toDouble(), entry.toDouble(),
                         sign() * snap.realizedPnl.toDouble()});
      });

  fillPart(5.0, 100.0);
  close(5.0, 120.0);
  fillPart(5.0, 110.0);
  fillPart(5.0, 130.0);

  const std::vector<std::array<double, 3>> expected{
      {5.0, 100.0, 0.0}, {0.0, 0.0, 100.0}, {5.0, 110.0, 100.0}, {10.0, 120.0, 100.0}};
  EXPECT_EQ(heard, expected);
}

// Only a closed position is left alone. What remains of an open one is still
// the position of the order.
TEST_P(GroupedLaterPartTest, TopsUpAPositionClosedOnlyInPart)
{
  fillPart(6.0, 100.0);
  const PositionId first = tracker.groups().getPositionByOrder(1)->positionId;
  close(4.0, 120.0);

  fillPart(2.0, 110.0);
  expectPosition(4.0, 105.0);
  EXPECT_EQ(tracker.groups().getPositionByOrder(1)->positionId, first);

  close(4.0, 115.0);
  expectFlatWithProfit(80.0 + 40.0);
}

// Orders 1 and 2 have different tags, so what order 1 opens after its first
// part is closed must be out of reach of order 2's tag.
TEST(GroupedCloseTest, ALaterPartIsInTheGroupOfItsTag)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  const Order tagged = makeOrder(1, 100, Side::BUY, 100.0, 10.0, false, false, 7);

  tracker.onOrderPartiallyFilled(tagged, Quantity::fromDouble(5.0), Price::fromDouble(100.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 100.0, 3.0, false, false, 9));
  const auto& groups = tracker.groups();
  const GroupId group = groups.getPositionByOrder(1)->groupId;
  const GroupId other = groups.getPositionByOrder(2)->groupId;
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 120.0, 5.0, true, false, 7));
  EXPECT_DOUBLE_EQ(groups.groupNetPosition(group).toDouble(), 0.0);

  tracker.onOrderPartiallyFilled(tagged, Quantity::fromDouble(5.0), Price::fromDouble(110.0));
  EXPECT_EQ(groups.getPositionByOrder(1)->groupId, group);
  EXPECT_DOUBLE_EQ(groups.groupNetPosition(group).toDouble(), 5.0);
  EXPECT_DOUBLE_EQ(groups.groupNetPosition(other).toDouble(), 3.0);
  EXPECT_DOUBLE_EQ(groups.groupUnrealizedPnl(group, Price::fromDouble(130.0)).toDouble(), 100.0);

  // Wants more than its group holds.
  tracker.onOrderFilled(makeOrder(4, 100, Side::SELL, 130.0, 8.0, true, false, 9));
  EXPECT_DOUBLE_EQ(groups.groupNetPosition(other).toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(groups.groupNetPosition(group).toDouble(), 5.0);
  expectGroupedPosition(tracker, 100, 5.0, 110.0, 1);

  tracker.onOrderFilled(makeOrder(5, 100, Side::SELL, 140.0, 8.0, true, false, 7));
  EXPECT_DOUBLE_EQ(groups.groupNetPosition(group).toDouble(), 0.0);
  EXPECT_DOUBLE_EQ(groups.groupRealizedPnl(group).toDouble(), 100.0 + 150.0);
  EXPECT_DOUBLE_EQ(groups.groupRealizedPnl(other).toDouble(), 90.0);
  expectGroupedPosition(tracker, 100, 0.0, 0.0, 0);
}

// Nothing on the order says which group the user has put its position into.
TEST(GroupedCloseTest, ALaterPartIsInTheGroupTheUserChose)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  const Order order = makeOrder(1, 100, Side::BUY, 100.0, 20.0);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));

  GroupId parent{};
  GroupId group{};
  {
    auto groups = tracker.lockedGroups();
    parent = groups->createGroup();
    group = groups->createGroup(parent);
    ASSERT_TRUE(groups->assignToGroup(groups->getPositionByOrder(1)->positionId, group));
  }

  const auto& groups = tracker.groups();
  // The second time round the group comes from a position nobody has assigned.
  for (OrderId close = 2; close < 4; ++close)
  {
    SCOPED_TRACE("close " + std::to_string(close));
    tracker.onOrderFilled(makeOrder(close, 100, Side::SELL, 120.0, 5.0, true));
    EXPECT_DOUBLE_EQ(groups.groupNetPosition(group).toDouble(), 0.0);

    tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(2.0), Price::fromDouble(110.0));
    EXPECT_EQ(groups.getPositionByOrder(1)->groupId, group);
    EXPECT_DOUBLE_EQ(groups.groupNetPosition(group).toDouble(), 2.0);
    tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(3.0), Price::fromDouble(110.0));
    EXPECT_DOUBLE_EQ(groups.groupNetPosition(group).toDouble(), 5.0);
    EXPECT_DOUBLE_EQ(groups.groupNetPosition(parent).toDouble(), 5.0);
    expectGroupedPosition(tracker, 100, 5.0, 110.0, 1);
  }

  tracker.onOrderFilled(makeOrder(4, 100, Side::SELL, 120.0, 5.0, true));
  EXPECT_DOUBLE_EQ(groups.groupRealizedPnl(group).toDouble(), 100.0 + 50.0 + 50.0);
}

// A position put in a group by hand stays in the group of its tag, so that a
// close with the tag still finds it.
TEST(GroupedCloseTest, ALaterPartIsInTheChosenGroupAndInThatOfItsTag)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  const Order order = makeOrder(1, 100, Side::BUY, 100.0, 10.0, false, false, 7);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));

  GroupId group{};
  {
    auto groups = tracker.lockedGroups();
    group = groups->createGroup();
    ASSERT_TRUE(groups->assignToGroup(groups->getPositionByOrder(1)->positionId, group));
  }
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 5.0, true, false, 7));
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(110.0));

  EXPECT_DOUBLE_EQ(tracker.groups().groupNetPosition(group).toDouble(), 5.0);
  tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 120.0, 5.0, true, false, 7));
  EXPECT_DOUBLE_EQ(tracker.groups().groupRealizedPnl(group).toDouble(), 100.0 + 50.0);
  expectGroupedPosition(tracker, 100, 0.0, 0.0, 0);
}

TEST(GroupedCloseTest, ALaterPartHasTheContractMultiplierOfThePosition)
{
  for (const uint16_t tag : {0, 7})
  {
    SCOPED_TRACE("tag " + std::to_string(tag));
    MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
    const Order order = makeOrder(1, 100, Side::SELL, 100.0, 20.0, false, false, tag);
    tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));
    tracker.groups().getPositionByOrder(1)->contractMultiplier = 50.0;

    double expected = 0.0;
    for (OrderId close = 2; close < 5; ++close)
    {
      SCOPED_TRACE("close " + std::to_string(close));
      tracker.onOrderFilled(makeOrder(close, 100, Side::BUY, 98.0, 5.0, true));
      expected += 5.0 * 2.0 * 50.0;
      EXPECT_DOUBLE_EQ(tracker.getRealizedPnl(100).toDouble(), expected);

      tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));
      EXPECT_DOUBLE_EQ(tracker.groups().getPositionByOrder(1)->contractMultiplier, 50.0);
    }
  }
}

// A close takes the oldest position first. The later part has just arrived,
// though its order is the oldest one.
TEST(GroupedCloseTest, ALaterPartIsClosedAfterThePositionsOpenedBeforeIt)
{
  for (const uint16_t tag : {0, 7})
  {
    SCOPED_TRACE("tag " + std::to_string(tag));
    MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
    const Order order = makeOrder(1, 100, Side::BUY, 100.0, 10.0, false, false, tag);
    tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));
    tracker.onOrderFilled(makeOrder(2, 100, Side::BUY, 104.0, 5.0, false, false, tag));
    tracker.onOrderFilled(makeOrder(3, 100, Side::SELL, 120.0, 5.0, true, false, tag));
    tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(110.0));
    expectGroupedPosition(tracker, 100, 10.0, 107.0, 2);

    tracker.onOrderFilled(makeOrder(4, 100, Side::SELL, 120.0, 5.0, true, false, tag));
    EXPECT_TRUE(tracker.groups().getPositionByOrder(2)->closed);
    expectGroupedPosition(tracker, 100, 5.0, 110.0, 1);
    EXPECT_DOUBLE_EQ(tracker.getRealizedPnl(100).toDouble(), 100.0 + 80.0);

    tracker.onOrderFilled(makeOrder(5, 100, Side::SELL, 120.0, 5.0, true, false, tag));
    expectGroupedPosition(tracker, 100, 0.0, 0.0, 0);
    EXPECT_DOUBLE_EQ(tracker.getRealizedPnl(100).toDouble(), 100.0 + 80.0 + 50.0);
  }
}

// The closed position is gone by the time the later part comes, and the tag on
// the order is all there is to find the group by.
TEST(GroupedCloseTest, ALaterPartFindsItsTagGroupAfterAPrune)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  const Order order = makeOrder(1, 100, Side::BUY, 100.0, 10.0, false, false, 7);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));
  const GroupId group = tracker.groups().getPositionByOrder(1)->groupId;
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 5.0, true));
  tracker.groups().pruneClosedPositions();

  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(110.0));
  expectGroupedPosition(tracker, 100, 5.0, 110.0, 1);
  EXPECT_DOUBLE_EQ(tracker.groups().groupNetPosition(group).toDouble(), 5.0);
}

// Empty is not closed: a first part of nothing has already opened the position
// that the next part goes into.
TEST(GroupedCloseTest, APartAfterAPartOfNothingLeavesOnePosition)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  const Order order = makeOrder(1, 100, Side::BUY, 100.0, 10.0);
  tracker.onOrderPartiallyFilled(order, Quantity{}, Price::fromDouble(100.0));
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(110.0));
  expectGroupedPosition(tracker, 100, 5.0, 110.0, 1);
}

TEST(GroupedCloseTest, ALaterPartOfNothingOpensNoPosition)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  const Order order = makeOrder(1, 100, Side::BUY, 100.0, 10.0);
  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(100.0));
  tracker.onOrderFilled(makeOrder(2, 100, Side::SELL, 120.0, 5.0, true));

  int calls = 0;
  tracker.onPositionChange([&](SymbolId, const MultiModePositionTracker::PositionSnapshot&)
                           { ++calls; });
  tracker.onOrderPartiallyFilled(order, Quantity{}, Price::fromDouble(110.0));
  EXPECT_EQ(calls, 0);
  expectGroupedPosition(tracker, 100, 0.0, 0.0, 0);
}

TEST(GroupedCloseTest, AFirstPartOfNothingOpensNoPosition)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  const Order order = makeOrder(1, 100, Side::BUY, 100.0, 10.0);
  int calls = 0;
  tracker.onPositionChange([&](SymbolId, const MultiModePositionTracker::PositionSnapshot&)
                           { ++calls; });
  tracker.onOrderPartiallyFilled(order, Quantity{}, Price::fromDouble(100.0));
  EXPECT_EQ(calls, 0);
  expectGroupedPosition(tracker, 100, 0.0, 0.0, 0);

  tracker.onOrderPartiallyFilled(order, Quantity::fromDouble(5.0), Price::fromDouble(110.0));
  EXPECT_EQ(calls, 1);
  expectGroupedPosition(tracker, 100, 5.0, 110.0, 1);
}

// GROUPED blends the parts of an order and NET keeps them apart, so a close
// may realize more in one and leave more unrealized in the other. The sum is
// the same money. A blended price is rounded to 1e-8, hence the tolerance.
TEST(GroupedCloseTest, OrdersFilledInPartsBetweenClosesEarnWhatNetSays)
{
  constexpr SymbolId symbol = 100;
  const Price mark = Price::fromDouble(100.0);
  int partsOnAFlatBook = 0;
  int partsBesideOtherPositions = 0;

  for (uint64_t seed = 1; seed <= 20; ++seed)
  {
    std::mt19937_64 rng(seed);
    const auto upTo = [&rng](int64_t most)
    { return 1 + static_cast<int64_t>(rng() % static_cast<uint64_t>(most)); };
    MultiModePositionTracker grouped{1, PositionAggregationMode::GROUPED, CostBasisMethod::FIFO};
    MultiModePositionTracker net{2, PositionAggregationMode::NET, CostBasisMethod::FIFO};

    struct WorkingOrder
    {
      Order order;
      int64_t left;  // in thousandths, like every quantity here
    };
    std::vector<WorkingOrder> working;
    Side side = Side::BUY;
    OrderId nextId = 1;
    constexpr int64_t kThousandth = Quantity::Scale / 1000;

    for (int step = 0; step < 300; ++step)
    {
      SCOPED_TRACE("seed " + std::to_string(seed) + ", step " + std::to_string(step));
      const int64_t held = std::abs(net.getPosition(symbol).raw()) / kThousandth;
      const Price price = Price::fromRaw((9000 + upTo(2000)) * (Price::Scale / 100));
      const auto fill = [&](const Order& order, int64_t thousandths)
      {
        const Quantity qty = Quantity::fromRaw(thousandths * kThousandth);
        grouped.onOrderPartiallyFilled(order, qty, price);
        net.onOrderPartiallyFilled(order, qty, price);
      };

      if (held == 0 && rng() % 8 == 0)
      {
        working.clear();
        side = side == Side::BUY ? Side::SELL : Side::BUY;
      }

      if (held != 0 && rng() % 5 < 2)
      {
        const Side opposite = side == Side::BUY ? Side::SELL : Side::BUY;
        fill(makeOrder(nextId++, symbol, opposite, 100.0, 1.0, true),
             rng() % 2 == 0 ? held : upTo(held));
      }
      else
      {
        if (working.empty() || (working.size() < 4 && rng() % 4 == 0))
        {
          working.push_back({makeOrder(nextId++, symbol, side, 100.0, 40.0), 40'000});
        }
        const size_t index = rng() % working.size();
        WorkingOrder& chosen = working[index];
        const auto* before = grouped.groups().getPositionByOrder(chosen.order.id);
        if (chosen.left != 40'000 && (before == nullptr || before->closed))
        {
          ++(held == 0 ? partsOnAFlatBook : partsBesideOtherPositions);
        }
        const int64_t part = std::min(chosen.left, upTo(8'000));
        fill(chosen.order, part);
        chosen.left -= part;
        if (chosen.left == 0)
        {
          working.erase(working.begin() + static_cast<std::ptrdiff_t>(index));
        }
      }
      if (rng() % 25 == 0)
      {
        grouped.groups().pruneClosedPositions();
      }

      const auto groupedSnap = grouped.snapshot(symbol);
      const auto netSnap = net.snapshot(symbol);
      EXPECT_EQ(grouped.getPosition(symbol).raw(), net.getPosition(symbol).raw());
      EXPECT_EQ(groupedSnap.longQty.raw(), netSnap.longQty.raw());
      EXPECT_EQ(groupedSnap.shortQty.raw(), netSnap.shortQty.raw());
      EXPECT_NEAR(groupedSnap.realizedPnl.toDouble() + groupedSnap.unrealizedPnl(mark).toDouble(),
                  netSnap.realizedPnl.toDouble() + netSnap.unrealizedPnl(mark).toDouble(), 1e-4);
      ASSERT_FALSE(HasFailure());
    }
  }

  EXPECT_GT(partsOnAFlatBook, 200);
  EXPECT_GT(partsBesideOtherPositions, 200);
}

// Closing an already-closed position used to book the PnL again and push the
// net further negative every time: three closes of a 10-unit long read back
// as -20 units and 600 realized.
TEST(PositionGroupCloseTest, ClosingTwiceIsANoOp)
{
  PositionGroupTracker gt;
  PositionId pid = gt.openPosition(1, 100, Side::BUY, Price::fromDouble(100.0),
                                   Quantity::fromDouble(10.0));

  gt.closePosition(pid, Price::fromDouble(120.0));
  EXPECT_DOUBLE_EQ(gt.netPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(gt.realizedPnl(100).toDouble(), 200.0, 0.01);

  gt.closePosition(pid, Price::fromDouble(120.0));
  gt.closePosition(pid, Price::fromDouble(120.0));
  EXPECT_DOUBLE_EQ(gt.netPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(gt.realizedPnl(100).toDouble(), 200.0, 0.01);

  // The quantity is zeroed on close, so partialClose cannot double-count
  // against a position that is already gone either.
  const auto* pos = gt.getPosition(pid);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->quantity.raw(), 0);

  gt.partialClose(pid, Quantity::fromDouble(10.0), Price::fromDouble(120.0));
  EXPECT_DOUBLE_EQ(gt.netPosition(100).toDouble(), 0.0);
  EXPECT_NEAR(gt.realizedPnl(100).toDouble(), 200.0, 0.01);
}

// ---------------------------------------------------------------------------
// The position and the entry price between fills.
// ---------------------------------------------------------------------------

namespace
{

// 256 and 512 are past the symbols whose answer is kept. They must not be
// taken for symbol 0 either.
constexpr std::array<SymbolId, 4> kAskedSymbols{0, 255, 256, 512};

enum class Change
{
  Filled,
  PartiallyFilled,
  FilledAtPrice,
  PartiallyFilledAtPrice,
  OpenLong,
  CloseLong,
  OpenShort,
  CloseShort,
  Canceled,
  Reset,
};

struct Step
{
  Change change{};
  Order order{};
  Quantity fillQty{};
  Price fillPrice{};
};

void apply(MultiModePositionTracker& tracker, const Step& step)
{
  const Order& order = step.order;
  switch (step.change)
  {
    case Change::Filled:
      tracker.onOrderFilled(order);
      break;
    case Change::PartiallyFilled:
      tracker.onOrderPartiallyFilled(order, step.fillQty);
      break;
    case Change::FilledAtPrice:
      tracker.onOrderFilled(order, step.fillQty, step.fillPrice);
      break;
    case Change::PartiallyFilledAtPrice:
      tracker.onOrderPartiallyFilled(order, step.fillQty, step.fillPrice);
      break;
    case Change::OpenLong:
      tracker.openLong(order.symbol, order.price, order.quantity, order.orderTag);
      break;
    case Change::CloseLong:
      tracker.closeLong(order.symbol, order.price, order.quantity, order.orderTag);
      break;
    case Change::OpenShort:
      tracker.openShort(order.symbol, order.price, order.quantity, order.orderTag);
      break;
    case Change::CloseShort:
      tracker.closeShort(order.symbol, order.price, order.quantity, order.orderTag);
      break;
    case Change::Canceled:
      tracker.onOrderCanceled(order);
      break;
    case Change::Reset:
      tracker.reset();
      break;
  }
}

// Now and then the quantity is the whole position, which a fill on the other
// side closes, or more than it, which turns the position around.
Step randomStep(std::mt19937_64& rng, OrderId id, const MultiModePositionTracker& tracker)
{
  Step step;
  step.change = rng() % 40 == 0 ? Change::Reset : static_cast<Change>(rng() % 9);
  Order& order = step.order;
  order.id = rng() % 4 == 0 ? 1 + rng() % id : id;
  order.symbol = kAskedSymbols[rng() % kAskedSymbols.size()];
  order.side = rng() % 2 == 0 ? Side::BUY : Side::SELL;
  order.price = Price::fromRaw(static_cast<int64_t>(9'000'000'000 + rng() % 2'000'000'000));
  order.quantity = Quantity::fromRaw(static_cast<int64_t>(rng() % 500'000'000));
  order.flags.reduceOnly = rng() % 4 == 0 ? 1 : 0;
  order.flags.closePosition = rng() % 8 == 0 ? 1 : 0;
  order.orderTag = static_cast<uint16_t>(rng() % 3);
  const int64_t held = tracker.snapshot(order.symbol).netQty().raw();
  if (held != 0 && rng() % 3 == 0)
  {
    order.side = held > 0 ? Side::SELL : Side::BUY;
    order.quantity = Quantity::fromRaw((held > 0 ? held : -held) + (rng() % 2 == 0 ? 0 : 70'000'000));
  }
  step.fillQty = rng() % 2 == 0 ? order.quantity : Quantity::fromRaw(order.quantity.raw() / 3);
  step.fillPrice = Price::fromRaw(order.price.raw() + 12'345'678);
  return step;
}

std::optional<int64_t> rawOf(const std::optional<Price>& price)
{
  return price ? std::optional{price->raw()} : std::nullopt;
}

// Every question twice, in a random order, against the answers of a tracker
// that has not been asked anything yet.
void expectAnswersOfAFreshOne(const MultiModePositionTracker& tracker,
                              const MultiModePositionTracker& fresh, SymbolId symbol,
                              std::mt19937_64& rng)
{
  const PositionSnapshot expected = fresh.positionSnapshot(symbol);
  std::array<int, 6> questions{0, 0, 1, 1, 2, 2};
  std::shuffle(questions.begin(), questions.end(), rng);
  for (const int question : questions)
  {
    if (question == 0)
    {
      EXPECT_EQ(tracker.getPosition(symbol).raw(), expected.position.raw());
    }
    else if (question == 1)
    {
      EXPECT_EQ(rawOf(tracker.getAverageEntryPrice(symbol)), rawOf(expected.avgEntryPrice));
    }
    else
    {
      const PositionSnapshot snap = tracker.positionSnapshot(symbol);
      EXPECT_EQ(snap.position.raw(), expected.position.raw());
      EXPECT_EQ(rawOf(snap.avgEntryPrice), rawOf(expected.avgEntryPrice));
    }
  }
}

void expectTwice(const MultiModePositionTracker& tracker, SymbolId symbol, double position,
                 std::optional<double> entry)
{
  const std::optional<int64_t> entryRaw =
      entry ? std::optional{Price::fromDouble(*entry).raw()} : std::nullopt;
  for (int time = 0; time < 2; ++time)
  {
    const PositionSnapshot snap = tracker.positionSnapshot(symbol);
    EXPECT_EQ(snap.position.raw(), Quantity::fromDouble(position).raw());
    EXPECT_EQ(rawOf(snap.avgEntryPrice), entryRaw);
    EXPECT_EQ(tracker.getPosition(symbol).raw(), snap.position.raw());
    EXPECT_EQ(rawOf(tracker.getAverageEntryPrice(symbol)), entryRaw);
  }
}

struct Accounting
{
  PositionAggregationMode mode;
  CostBasisMethod costBasis;
};

class PositionBetweenFills : public ::testing::TestWithParam<Accounting>
{
};

}  // namespace

INSTANTIATE_TEST_SUITE_P(
    EveryAccounting, PositionBetweenFills,
    ::testing::Values(Accounting{PositionAggregationMode::NET, CostBasisMethod::FIFO},
                      Accounting{PositionAggregationMode::NET, CostBasisMethod::LIFO},
                      Accounting{PositionAggregationMode::NET, CostBasisMethod::AVERAGE},
                      Accounting{PositionAggregationMode::PER_SIDE, CostBasisMethod::FIFO},
                      Accounting{PositionAggregationMode::PER_SIDE, CostBasisMethod::LIFO},
                      Accounting{PositionAggregationMode::PER_SIDE, CostBasisMethod::AVERAGE},
                      Accounting{PositionAggregationMode::GROUPED, CostBasisMethod::FIFO}));

TEST_P(PositionBetweenFills, IsWhatAFreshTrackerWithTheSameFillsAnswers)
{
  const auto [mode, costBasis] = GetParam();
  for (uint64_t seed = 1; seed <= 6; ++seed)
  {
    std::mt19937_64 rng(seed);
    MultiModePositionTracker tracker{1, mode, costBasis};
    std::vector<Step> steps;
    for (int step = 0; step < 80; ++step)
    {
      SCOPED_TRACE("seed " + std::to_string(seed) + ", step " + std::to_string(step));
      // Sometimes several changes come before the next question.
      const uint64_t changes = rng() % 4 == 0 ? 3 : 1;
      for (uint64_t i = 0; i < changes; ++i)
      {
        steps.push_back(randomStep(rng, steps.size() + 1, tracker));
        apply(tracker, steps.back());
      }
      for (const SymbolId symbol : kAskedSymbols)
      {
        SCOPED_TRACE("symbol " + std::to_string(symbol));
        MultiModePositionTracker fresh{1, mode, costBasis};
        for (const Step& earlier : steps)
        {
          apply(fresh, earlier);
        }
        expectAnswersOfAFreshOne(tracker, fresh, symbol, rng);
      }
      ASSERT_FALSE(HasFailure());
    }
  }
}

TEST(PositionBetweenFillsTest, FollowsAnOpenAPartialCloseAFlipAndAReset)
{
  for (const SymbolId symbol : kAskedSymbols)
  {
    SCOPED_TRACE("symbol " + std::to_string(symbol));
    MultiModePositionTracker tracker{1};
    const auto expect = [&](double position, std::optional<double> entry)
    { expectTwice(tracker, symbol, position, entry); };
    expect(0.0, std::nullopt);
    tracker.onOrderFilled(makeOrder(1, symbol, Side::BUY, 100.0, 1.0));
    expect(1.0, 100.0);
    tracker.onOrderPartiallyFilled(makeOrder(2, symbol, Side::BUY, 200.0, 3.0),
                                   Quantity::fromDouble(1.0));
    expect(2.0, 150.0);
    tracker.onOrderFilled(makeOrder(3, symbol, Side::SELL, 300.0, 1.0));
    expect(1.0, 200.0);
    tracker.onOrderFilled(makeOrder(4, symbol, Side::SELL, 50.0, 4.0));
    expect(-3.0, 50.0);
    tracker.onOrderFilled(makeOrder(5, symbol, Side::BUY, 60.0, 3.0));
    expect(0.0, std::nullopt);
    tracker.openShort(symbol, Price::fromDouble(70.0), Quantity::fromDouble(2.0));
    expect(-2.0, 70.0);
    tracker.reset();
    expect(0.0, std::nullopt);
  }
}

TEST(PositionBetweenFillsTest, AnEntryPriceOfZeroIsAPrice)
{
  for (const PositionAggregationMode mode :
       {PositionAggregationMode::NET, PositionAggregationMode::PER_SIDE})
  {
    for (const SymbolId symbol : kAskedSymbols)
    {
      SCOPED_TRACE("symbol " + std::to_string(symbol));
      MultiModePositionTracker tracker{1, mode};
      tracker.openLong(symbol, Price{}, Quantity::fromDouble(2.0));
      expectTwice(tracker, symbol, 2.0, 0.0);
      tracker.closeLong(symbol, Price::fromDouble(5.0), Quantity::fromDouble(2.0));
      expectTwice(tracker, symbol, 0.0, std::nullopt);
    }
  }
}

TEST(PositionBetweenFillsTest, ALongAndAShortOfOneSizeStillHaveAnEntryPrice)
{
  for (const PositionAggregationMode mode :
       {PositionAggregationMode::PER_SIDE, PositionAggregationMode::GROUPED})
  {
    for (const SymbolId symbol : kAskedSymbols)
    {
      SCOPED_TRACE("symbol " + std::to_string(symbol));
      MultiModePositionTracker tracker{1, mode};
      tracker.openLong(symbol, Price::fromDouble(100.0), Quantity::fromDouble(1.0));
      expectTwice(tracker, symbol, 1.0, 100.0);
      tracker.openShort(symbol, Price::fromDouble(200.0), Quantity::fromDouble(1.0));
      expectTwice(tracker, symbol, 0.0, 150.0);
    }
  }
}

// What was asked before the fill must not be the answer after it, though there
// is nothing in the fill that moves the average.
TEST(PositionBetweenFillsTest, AFillOfNothingCountsAsAFill)
{
  for (const PositionAggregationMode mode :
       {PositionAggregationMode::NET, PositionAggregationMode::PER_SIDE})
  {
    for (const SymbolId symbol : kAskedSymbols)
    {
      SCOPED_TRACE("symbol " + std::to_string(symbol));
      MultiModePositionTracker tracker{1, mode, CostBasisMethod::AVERAGE};
      MultiModePositionTracker fresh{1, mode, CostBasisMethod::AVERAGE};
      const Price price = Price::fromRaw(10'000'000'004);
      for (const int64_t quantity : {30'000'000, 0})
      {
        tracker.openLong(symbol, price, Quantity::fromRaw(quantity));
        fresh.openLong(symbol, price, Quantity::fromRaw(quantity));
        if (quantity != 0)
        {
          tracker.positionSnapshot(symbol);
        }
      }
      EXPECT_EQ(rawOf(tracker.getAverageEntryPrice(symbol)),
                rawOf(fresh.getAverageEntryPrice(symbol)));
      EXPECT_EQ(tracker.getPosition(symbol).raw(), 30'000'000);
    }
  }
}

// groups() hands out the positions themselves, and the tracker is not told
// what is done to them.
TEST(PositionBetweenFillsTest, GroupedFollowsWhatIsDoneThroughTheGroups)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
  constexpr SymbolId symbol = 7;
  const auto expect = [&](double position, std::optional<double> entry)
  { expectTwice(tracker, symbol, position, entry); };
  expect(0.0, std::nullopt);
  const PositionId first = tracker.groups().openPosition(1, symbol, Side::BUY, Price::fromDouble(100.0),
                                                         Quantity::fromDouble(2.0));
  expect(2.0, 100.0);
  const PositionId second = tracker.lockedGroups()->openPosition(
      2, symbol, Side::BUY, Price::fromDouble(200.0), Quantity::fromDouble(2.0));
  expect(4.0, 150.0);
  tracker.groups().getPosition(second)->entryPrice = Price::fromDouble(300.0);
  expect(4.0, 200.0);
  tracker.lockedGroups()->partialClose(first, Quantity::fromDouble(1.0), Price::fromDouble(110.0));
  expect(3.0, 700.0 / 3.0);
  tracker.groups().closePosition(second, Price::fromDouble(110.0));
  expect(1.0, 100.0);
  tracker.lockedGroups()->closePosition(first, Price::fromDouble(110.0));
  expect(0.0, std::nullopt);
}

// ---------------------------------------------------------------------------
// The average entry price counts every fill in full, in each of the modes.
// ---------------------------------------------------------------------------

namespace
{

constexpr int64_t kMillion = 100'000'000'000'000;  // coins, in raws

Order rawOrder(OrderId id, Side side, int64_t price, int64_t quantity, bool reduceOnly = false,
               uint16_t tag = 0)
{
  Order order = makeOrder(id, 100, side, 0.0, 0.0, reduceOnly, false, tag);
  order.price = Price::fromRaw(price);
  order.quantity = Quantity::fromRaw(quantity);
  return order;
}

Side oppositeOf(Side side) { return side == Side::BUY ? Side::SELL : Side::BUY; }

constexpr std::array<PositionAggregationMode, 3> kModes{PositionAggregationMode::NET,
                                                        PositionAggregationMode::PER_SIDE,
                                                        PositionAggregationMode::GROUPED};

std::string nameOf(PositionAggregationMode mode)
{
  return mode == PositionAggregationMode::NET        ? "net"
         : mode == PositionAggregationMode::PER_SIDE ? "per side"
                                                     : "grouped";
}

}  // namespace

// A million coins at 0.00001234 and a thousand times as many at 0.00001300,
// parts of one order. 1 * 1234 + 1000 * 1300 = 1001 * 1299 + 935.
TEST(ExactAverageTest, SmallFillsMoveTheAverageOfACheapCoin)
{
  for (const PositionAggregationMode mode : kModes)
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(nameOf(mode) + (side == Side::BUY ? ", long" : ", short"));
      MultiModePositionTracker tracker{1, mode, CostBasisMethod::AVERAGE};
      tracker.onOrderPartiallyFilled(rawOrder(1, side, 1234, kMillion),
                                     Quantity::fromRaw(kMillion));
      for (int i = 0; i < 1000; ++i)
      {
        tracker.onOrderPartiallyFilled(rawOrder(1, side, 1300, kMillion),
                                       Quantity::fromRaw(kMillion));
      }
      EXPECT_EQ(rawOf(tracker.getAverageEntryPrice(100)), 1299);
      EXPECT_EQ(tracker.getLongAvgEntry(100).raw(), side == Side::BUY ? 1299 : 0);
      EXPECT_EQ(tracker.getShortAvgEntry(100).raw(), side == Side::BUY ? 0 : 1299);

      // 1001 * 2000 - 1301234 = 700766 raws for each million.
      tracker.onOrderFilled(rawOrder(2, oppositeOf(side), 2000, 1001 * kMillion, true));
      EXPECT_EQ(tracker.getPosition(100).raw(), 0);
      EXPECT_EQ(tracker.getRealizedPnl(100).raw(),
                side == Side::BUY ? 700'766'000'000 : -700'766'000'000);
    }
  }
}

// One raw of a coin at 0.00001234 costs less than a raw of money.
TEST(ExactAverageTest, TheAverageOfSeveralLotsIsRoundedOnce)
{
  for (const PositionAggregationMode mode : kModes)
  {
    for (const CostBasisMethod method : {CostBasisMethod::FIFO, CostBasisMethod::LIFO})
    {
      for (const Side side : {Side::BUY, Side::SELL})
      {
        SCOPED_TRACE(nameOf(mode) + (method == CostBasisMethod::FIFO ? ", fifo" : ", lifo") +
                     (side == Side::BUY ? ", long" : ", short"));
        MultiModePositionTracker tracker{1, mode, method};
        tracker.onOrderFilled(rawOrder(1, side, 1234, 1));
        tracker.onOrderFilled(rawOrder(2, side, 1237, 1));
        EXPECT_EQ(rawOf(tracker.getAverageEntryPrice(100)), 1235);
      }
    }
  }
}

// The long has cost 5134 for each million, 2 more than 4 * 1283. The short was
// sold for 3902, 2 more than 3 * 1300.
TEST(ExactAverageTest, ALongAndAShortKeepTheirCostsApart)
{
  MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE, CostBasisMethod::AVERAGE};
  const auto at = [](int64_t price)
  { return Price::fromRaw(price); };
  const auto millions = [](int64_t count)
  { return Quantity::fromRaw(count * kMillion); };

  tracker.openLong(100, at(1234), millions(1));
  tracker.openShort(100, at(1300), millions(1));
  tracker.openLong(100, at(1300), millions(3));
  tracker.openShort(100, at(1301), millions(2));
  EXPECT_EQ(tracker.getLongAvgEntry(100).raw(), 1283);
  EXPECT_EQ(tracker.getShortAvgEntry(100).raw(), 1300);

  tracker.closeLong(100, at(1300), millions(2));
  int64_t realized = 33'000'000;  // 2600 - 2567
  EXPECT_EQ(tracker.getRealizedPnl(100).raw(), realized);

  tracker.closeShort(100, at(1290), millions(1));
  realized += 10'666'666;  // 1300 + 2 / 3 - 1290
  EXPECT_EQ(tracker.getRealizedPnl(100).raw(), realized);

  tracker.closeLong(100, at(1300), millions(2));
  realized += 33'000'000;
  EXPECT_EQ(tracker.getRealizedPnl(100).raw(), realized);

  tracker.closeShort(100, at(1290), millions(2));
  realized += 21'333'333;  // 2600 + 4 / 3 - 2580
  EXPECT_EQ(tracker.getRealizedPnl(100).raw(), realized);

  // Both are flat now, and the next ones have nothing of the old ones.
  tracker.openLong(100, at(1283), millions(1));
  tracker.openShort(100, at(1300), millions(1));
  tracker.closeLong(100, at(1283), millions(1));
  tracker.closeShort(100, at(1300), millions(1));
  EXPECT_EQ(tracker.getRealizedPnl(100).raw(), realized);
}

TEST(ExactAverageTest, AnOrderFilledInPartsIsClosedAtItsWholeCost)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const int64_t multiplier : {1, 50})
    {
      SCOPED_TRACE((side == Side::BUY ? "long, multiplier " : "short, multiplier ") +
                   std::to_string(multiplier));
      const int64_t sign = side == Side::BUY ? 1 : -1;
      MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
      const auto part = [&](int64_t price, int64_t millions)
      {
        tracker.onOrderPartiallyFilled(rawOrder(1, side, price, 0, false, 7),
                                       Quantity::fromRaw(millions * kMillion));
      };
      PositionGroupTracker& groups = tracker.groups();

      // 5134 for each million, 2 more than 4 * 1283.
      part(1234, 1);
      part(1300, 3);
      const IndividualPosition& position = *groups.getPositionByOrder(1);
      groups.getPositionByOrder(1)->contractMultiplier = static_cast<double>(multiplier);
      const GroupId group = position.groupId;
      EXPECT_EQ(position.entryPrice.raw(), 1283);
      EXPECT_EQ(groups.groupUnrealizedPnl(group, Price::fromRaw(1300)).raw(), sign * 66'000'000);
      EXPECT_EQ(groups.groupUnrealizedPnl(group, Price::fromRaw(1200)).raw(), sign * -334'000'000);

      groups.partialClose(position.positionId, Quantity::fromRaw(2 * kMillion),
                          Price::fromRaw(1300));
      EXPECT_EQ(position.entryPrice.raw(), 1283);
      EXPECT_EQ(position.realizedPnl.raw(), sign * 33'000'000 * multiplier);
      EXPECT_EQ(groups.groupUnrealizedPnl(group, Price::fromRaw(1300)).raw(), sign * 33'000'000);

      // 2567 are left, and with the next part it is 3857 = 3 * 1285 + 2.
      part(1290, 1);
      EXPECT_EQ(position.entryPrice.raw(), 1285);
      EXPECT_EQ(groups.groupUnrealizedPnl(group, Price::fromRaw(1300)).raw(), sign * 43'000'000);

      groups.closePosition(position.positionId, Price::fromRaw(1300));
      EXPECT_EQ(groups.groupUnrealizedPnl(group, Price::fromRaw(1300)).raw(), 0);
      EXPECT_EQ(position.realizedPnl.raw(), sign * 76'000'000 * multiplier);
      EXPECT_EQ(groups.groupRealizedPnl(group).raw(), sign * 76'000'000 * multiplier);
      EXPECT_EQ(tracker.getRealizedPnl(100).raw(), sign * 76'000'000 * multiplier);
    }
  }
}

// Each coin brings 2^53 + 1 raws, a number a double does not hold.
TEST(ExactAverageTest, EveryModeRealizesALargePnlToTheRaw)
{
  constexpr int64_t kCoin = Quantity::Scale;
  constexpr int64_t kExit = 9'007'199'254'740'994;
  for (const PositionAggregationMode mode : kModes)
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(nameOf(mode) + (side == Side::BUY ? ", long" : ", short"));
      const int64_t sign = side == Side::BUY ? 1 : -1;

      MultiModePositionTracker whole{1, mode, CostBasisMethod::AVERAGE};
      whole.onOrderFilled(rawOrder(1, side, 1, kCoin));
      whole.onOrderFilled(rawOrder(2, oppositeOf(side), kExit, kCoin, true));
      EXPECT_EQ(whole.getPosition(100).raw(), 0);
      EXPECT_EQ(whole.getRealizedPnl(100).raw(), sign * 9'007'199'254'740'993);

      MultiModePositionTracker parts{1, mode, CostBasisMethod::AVERAGE};
      parts.onOrderFilled(rawOrder(1, side, 1, 3 * kCoin));
      parts.onOrderFilled(rawOrder(2, oppositeOf(side), kExit, kCoin, true));
      EXPECT_EQ(parts.getPosition(100).raw(), sign * 2 * kCoin);
      EXPECT_EQ(parts.getRealizedPnl(100).raw(), sign * 9'007'199'254'740'993);
      parts.onOrderFilled(rawOrder(3, oppositeOf(side), kExit, 2 * kCoin, true));
      EXPECT_EQ(parts.getPosition(100).raw(), 0);
      EXPECT_EQ(parts.getRealizedPnl(100).raw(), sign * 27'021'597'764'222'979);
    }
  }
}

#if LRVX_HAS_NATIVE_INT128

namespace
{

// Runs `steps(sizes, rng)` for numbers of every size, each with several seeds.
template <class Steps>
void forEverySize(const Steps& steps)
{
  for (const test_cost::FillSizes& sizes : test_cost::kFillSizes)
  {
    for (uint64_t seed = 1; seed <= 20; ++seed)
    {
      SCOPED_TRACE(std::string(sizes.name) + ", seed " + std::to_string(seed));
      std::mt19937_64 rng(seed);
      steps(sizes, rng);
      if (::testing::Test::HasFatalFailure())
      {
        return;
      }
    }
  }
}

template <class Model>
void expectNetToAgree(CostBasisMethod method, const Model& start)
{
  forEverySize(
      [&](const test_cost::FillSizes& sizes, std::mt19937_64& rng)
      {
        MultiModePositionTracker tracker{1, PositionAggregationMode::NET, method};
        Model model = start;
        test_cost::PositionCost size;
        int64_t realized = 0;
        for (OrderId id = 1; id <= 300; ++id)
        {
          const test_cost::CostFill next = test_cost::someFill(rng, sizes, size);
          size.fill(next.side, next.price, next.quantity);
          realized += model.fill(next.side, next.price, next.quantity);
          tracker.onOrderFilled(rawOrder(id, next.side, next.price, next.quantity));

          const auto snap = tracker.snapshot(100);
          const int64_t position = model.position();
          ASSERT_EQ(snap.longQty.raw(), std::max<int64_t>(position, 0)) << "fill " << id;
          ASSERT_EQ(snap.shortQty.raw(), std::max<int64_t>(-position, 0)) << "fill " << id;
          ASSERT_EQ(snap.longAvgEntry.raw(), position > 0 ? model.average() : 0) << "fill " << id;
          ASSERT_EQ(snap.shortAvgEntry.raw(), position < 0 ? model.average() : 0) << "fill " << id;
          ASSERT_EQ(snap.realizedPnl.raw(), realized) << "fill " << id;
          ASSERT_EQ(tracker.getAverageEntryPrice(100).value_or(Price{}).raw(), model.average())
              << "fill " << id;
        }
      });
}

// A long and a short in turn, each against a model that knows nothing of the
// other.
template <class Model>
void expectSidesToAgree(CostBasisMethod method, const Model& start)
{
  forEverySize(
      [&](const test_cost::FillSizes& sizes, std::mt19937_64& rng)
      {
        MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE, method};
        Model longs = start;
        Model shorts = start;
        int64_t realized = 0;
        for (OrderId id = 1; id <= 300; ++id)
        {
          const bool isLong = rng() % 2 == 0;
          Model& model = isLong ? longs : shorts;
          const int64_t held = std::abs(model.position());
          const int64_t price =
              test_cost::somePrice(rng, sizes, held == 0 ? sizes.price : model.average());
          int64_t quantity = test_cost::someUpTo(rng, sizes.quantity);
          const bool closes =
              held != 0 && (rng() % 5 < 2 || held > test_cost::kLargest / 2 - quantity);
          if (closes)
          {
            quantity = rng() % 8 == 0 ? held : std::min(quantity, held);
          }
          const Side opening = isLong ? Side::BUY : Side::SELL;
          const Side side = closes ? oppositeOf(opening) : opening;
          realized += model.fill(side, price, quantity);
          tracker.onOrderFilled(rawOrder(id, side, price, quantity, closes));

          ASSERT_EQ(tracker.getLongPosition(100).raw(), longs.position()) << "fill " << id;
          ASSERT_EQ(tracker.getShortPosition(100).raw(), -shorts.position()) << "fill " << id;
          ASSERT_EQ(tracker.getLongAvgEntry(100).raw(), longs.average()) << "fill " << id;
          ASSERT_EQ(tracker.getShortAvgEntry(100).raw(), shorts.average()) << "fill " << id;
          ASSERT_EQ(tracker.getRealizedPnl(100).raw(), realized) << "fill " << id;
        }
      });
}

}  // namespace

TEST(ExactAverageTest, NetIsTheWholeCostOfThePosition)
{
  expectNetToAgree(CostBasisMethod::AVERAGE, test_cost::PositionCost{});
}

TEST(ExactAverageTest, NetClosesLotsAtTheirOwnPrices)
{
  expectNetToAgree(CostBasisMethod::FIFO, test_cost::PositionLots{.newestFirst = false});
  expectNetToAgree(CostBasisMethod::LIFO, test_cost::PositionLots{.newestFirst = true});
}

TEST(ExactAverageTest, EachSideIsTheWholeCostOfItsPosition)
{
  expectSidesToAgree(CostBasisMethod::AVERAGE, test_cost::PositionCost{});
}

TEST(ExactAverageTest, EachSideClosesLotsAtTheirOwnPrices)
{
  expectSidesToAgree(CostBasisMethod::FIFO, test_cost::PositionLots{.newestFirst = false});
  expectSidesToAgree(CostBasisMethod::LIFO, test_cost::PositionLots{.newestFirst = true});
}

// Four orders on both sides are filled in parts, and reduce-only orders close
// what is on the other side, the oldest position first. All of them have one
// tag, so their group holds every position there is.
TEST(ExactAverageTest, EachGroupedOrderIsTheWholeCostOfItsPosition)
{
  struct Open
  {
    OrderId order;
    bool isLong;
    test_cost::HeldCost lot;
  };

  forEverySize(
      [](const test_cost::FillSizes& sizes, std::mt19937_64& rng)
      {
        MultiModePositionTracker tracker{1, PositionAggregationMode::GROUPED};
        PositionGroupTracker& groups = tracker.groups();
        std::vector<Open> open;
        int64_t realized = 0;
        const int64_t most = sizes.quantity / 4;
        for (int step = 0; step < 300; ++step)
        {
          SCOPED_TRACE("step " + std::to_string(step));
          const OrderId id = 1 + rng() % 4;
          const bool isLong = id % 2 == 0;
          const auto same =
              std::find_if(open.begin(), open.end(), [&](const Open& each)
                           { return each.order == id; });
          const int64_t near = same == open.end() ? sizes.price : same->lot.average();
          const int64_t price = test_cost::somePrice(rng, sizes, near);
          int64_t quantity = test_cost::someUpTo(rng, most);
          int64_t held = 0;
          for (const Open& each : open)
          {
            held += each.isLong == isLong ? each.lot.held : 0;
          }

          if (held != 0 && (rng() % 5 < 2 || held > test_cost::kLargest / 2 - quantity))
          {
            quantity = rng() % 8 == 0 ? held : std::min(quantity, held);
            tracker.onOrderFilled(rawOrder(1000 + static_cast<OrderId>(step),
                                           isLong ? Side::SELL : Side::BUY, price, quantity, true,
                                           rng() % 2 == 0 ? 7 : 0));
            for (Open& each : open)
            {
              const int64_t closed = each.isLong == isLong ? std::min(quantity, each.lot.held) : 0;
              const auto won = static_cast<int64_t>(each.lot.wonBy(closed, price));
              realized += isLong ? won : -won;
              each.lot.close(closed);
              quantity -= closed;
            }
            std::erase_if(open, [](const Open& each)
                          { return each.lot.held == 0; });
          }
          else
          {
            tracker.onOrderPartiallyFilled(
                rawOrder(id, isLong ? Side::BUY : Side::SELL, price, 0, false, 7),
                Quantity::fromRaw(quantity));
            if (same == open.end())
            {
              open.push_back({id, isLong, {}});
              open.back().lot.add(quantity, price);
            }
            else
            {
              same->lot.add(quantity, price);
            }
          }

          ASSERT_EQ(groups.openPositionCount(100), open.size());
          ASSERT_EQ(tracker.getRealizedPnl(100).raw(), realized);
          const int64_t mark = test_cost::somePrice(rng, sizes, sizes.price);
          int64_t unrealized = 0;
          for (const Open& each : open)
          {
            const IndividualPosition* position = groups.getPositionByOrder(each.order);
            ASSERT_NE(position, nullptr);
            ASSERT_EQ(position->quantity.raw(), each.lot.held);
            ASSERT_EQ(position->entryPrice.raw(), each.lot.average());
            const auto won = static_cast<int64_t>(each.lot.wonBy(each.lot.held, mark));
            unrealized += each.isLong ? won : -won;
          }
          if (!open.empty())
          {
            const GroupId group = groups.getPositionByOrder(open.front().order)->groupId;
            ASSERT_EQ(groups.groupUnrealizedPnl(group, Price::fromRaw(mark)).raw(), unrealized);
          }
        }
      });
}

#endif  // LRVX_HAS_NATIVE_INT128

namespace
{

// Positions of one, two, three ... units, long and short by turns. The entry
// price names the size, so every pair a reader gets shows whether its two
// halves belong together and how old it is.
struct NumberedPosition
{
  static Quantity quantity(int64_t number) { return Quantity::fromDouble(static_cast<double>(number)); }
  static Price price(int64_t number) { return Price::fromDouble(1000.0 + static_cast<double>(number)); }
  static PositionSnapshot snapshot(int64_t number)
  {
    return {number % 2 == 1 ? quantity(number) : Quantity{} - quantity(number), price(number)};
  }

  // The number of a pair, 0 for a flat one, -1 for one that never was.
  static int64_t numberOf(const PositionSnapshot& snap)
  {
    if (!snap.avgEntryPrice)
    {
      return snap.position.isZero() ? 0 : -1;
    }
    const int64_t units = (snap.position.isZero() ? int64_t{0} : snap.position.raw() / Quantity::fromDouble(1.0).raw());
    const int64_t number = units < 0 ? -units : units;
    const PositionSnapshot whole = snapshot(number);
    return number > 0 && whole.position == snap.position && whole.avgEntryPrice == snap.avgEntryPrice
               ? number
               : -1;
  }
};

constexpr int kReaders = 3;

// One thread takes the positions through their numbers and says after each that
// it is there. The others ask, and look at what they are told: a pair that never
// was, one from before the number they had heard of, one that is not there yet.
// A flat position has no number, so it is only looked at as a pair.
template <typename MoveTo, typename Ask>
void expectNoTornAndNoStaleAnswers(int64_t numbers, MoveTo moveTo, Ask ask)
{
  std::atomic<int64_t> reached{0};
  std::atomic<int> started{0};
  std::atomic<int64_t> answers{0};
  std::array<std::atomic<int64_t>, 3> wrong{};  // torn, too old, too new
  std::vector<std::thread> readers;
  for (int reader = 0; reader < kReaders; ++reader)
  {
    readers.emplace_back(
        [&]
        {
          started.fetch_add(1);
          int64_t seen = 0;
          while (reached.load(std::memory_order_relaxed) < numbers)
          {
            const int64_t heardOf = reached.load(std::memory_order_acquire);
            const std::optional<PositionSnapshot> snap = ask();
            const int64_t latest = reached.load(std::memory_order_acquire) + 1;
            if (!snap)
            {
              continue;
            }
            answers.fetch_add(1, std::memory_order_relaxed);
            const int64_t number = NumberedPosition::numberOf(*snap);
            wrong[0].fetch_add(number < 0 ? 1 : 0, std::memory_order_relaxed);
            if (number > 0)
            {
              wrong[1].fetch_add(number < std::max(heardOf, seen) ? 1 : 0, std::memory_order_relaxed);
              wrong[2].fetch_add(number > latest ? 1 : 0, std::memory_order_relaxed);
              seen = number;
            }
          }
        });
  }
  while (started.load() < kReaders)
  {
    std::this_thread::yield();
  }
  for (int64_t number = 1; number <= numbers; ++number)
  {
    moveTo(number);
    reached.store(number, std::memory_order_release);
    if (number % 64 == 0)
    {
      // Lets the readers in between on a machine with few processors.
      const int64_t before = answers.load(std::memory_order_relaxed);
      for (int i = 0; i < 1000 && answers.load(std::memory_order_relaxed) == before; ++i)
      {
        std::this_thread::yield();
      }
    }
  }
  for (std::thread& reader : readers)
  {
    reader.join();
  }
  EXPECT_EQ(wrong[0].load(), 0) << "a position with the entry price of another";
  EXPECT_EQ(wrong[1].load(), 0) << "older than what the reader knew of";
  EXPECT_EQ(wrong[2].load(), 0) << "not there yet";
  EXPECT_GT(answers.load(), 0);
}

}  // namespace

TEST(PositionReadersTest, APairIsOfOneMomentAndNotOlderThanAFillTheReaderKnowsOf)
{
  for (const SymbolId symbol : {SymbolId{3}, SymbolId{255}, SymbolId{256}})
  {
    SCOPED_TRACE("symbol " + std::to_string(symbol));
    MultiModePositionTracker tracker{1};
    expectNoTornAndNoStaleAnswers(
        10'000,
        [&](int64_t number)
        {
          // Closes the last one and opens the next one.
          Order order{};
          order.symbol = symbol;
          order.side = number % 2 == 1 ? Side::BUY : Side::SELL;
          order.price = NumberedPosition::price(number);
          order.quantity = NumberedPosition::quantity(2 * number - 1);
          tracker.onOrderFilled(order);
        },
        [&]
        { return std::optional{tracker.positionSnapshot(symbol)}; });
    EXPECT_EQ(NumberedPosition::numberOf(tracker.positionSnapshot(symbol)), 10'000);
  }
}

TEST(PositionReadersTest, TheSameWhenTheOldPositionIsClosedByAFillOfItsOwn)
{
  constexpr SymbolId symbol = 3;
  MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE};
  expectNoTornAndNoStaleAnswers(
      10'000,
      [&](int64_t number)
      {
        const Price price = NumberedPosition::price(number);
        const Quantity quantity = NumberedPosition::quantity(number);
        const Quantity last = NumberedPosition::quantity(number - 1);
        if (number % 2 == 1)
        {
          tracker.closeShort(symbol, price, last);
          tracker.openLong(symbol, price, quantity);
        }
        else
        {
          tracker.closeLong(symbol, price, last);
          tracker.openShort(symbol, price, quantity);
        }
      },
      [&]
      { return std::optional{tracker.positionSnapshot(symbol)}; });
}

// The callback tells another thread of the fill and gives it time to ask before
// the fill is over.
TEST(PositionReadersTest, WhoHearsOfAFillFromTheCallbackGetsThePositionAfterIt)
{
  constexpr SymbolId symbol = 3;
  constexpr int64_t kFills = 50;
  MultiModePositionTracker tracker{1};
  std::atomic<int64_t> told{0};
  std::atomic<int64_t> asked{0};
  std::array<int64_t, kFills + 1> answers{};
  tracker.onPositionChange(
      [&](SymbolId, const MultiModePositionTracker::PositionSnapshot&)
      {
        const int64_t number = told.load() + 1;
        told.store(number);
        for (int i = 0; i < 1000 && asked.load() < number; ++i)
        {
          std::this_thread::yield();
        }
      });
  std::thread reader(
      [&]
      {
        for (int64_t number = 1; number <= kFills; ++number)
        {
          while (told.load() < number)
          {
            std::this_thread::yield();
          }
          answers[static_cast<size_t>(number)] = tracker.getPosition(symbol).raw();
          asked.store(number);
        }
      });
  for (int64_t number = 1; number <= kFills; ++number)
  {
    tracker.positionSnapshot(symbol);
    tracker.openLong(symbol, Price::fromDouble(100.0), Quantity::fromRaw(1));
    while (asked.load() < number)
    {
      std::this_thread::yield();
    }
  }
  reader.join();
  for (int64_t number = 1; number <= kFills; ++number)
  {
    EXPECT_EQ(answers[static_cast<size_t>(number)], number);
  }
}

// The readers ask all the time, also while the tracker is being reset.
TEST(PositionReadersTest, NothingIsLeftOfAPositionAfterAReset)
{
  constexpr SymbolId symbol = 0;
  for (const PositionAggregationMode mode :
       {PositionAggregationMode::NET, PositionAggregationMode::PER_SIDE})
  {
    MultiModePositionTracker tracker{1, mode};
    std::atomic<bool> done{false};
    std::atomic<int> started{0};
    std::vector<std::thread> readers;
    for (int reader = 0; reader < kReaders; ++reader)
    {
      readers.emplace_back(
          [&]
          {
            started.fetch_add(1);
            while (!done.load(std::memory_order_relaxed))
            {
              tracker.positionSnapshot(symbol);
            }
          });
    }
    while (started.load() < kReaders)
    {
      std::this_thread::yield();
    }
    int left = 0;
    for (int round = 0; round < 20'000; ++round)
    {
      tracker.openLong(symbol, Price::fromDouble(100.0), Quantity::fromDouble(1.0));
      tracker.positionSnapshot(symbol);
      tracker.reset();
      const PositionSnapshot snap = tracker.positionSnapshot(symbol);
      left += snap.position.isZero() && !snap.avgEntryPrice ? 0 : 1;
    }
    done.store(true);
    for (std::thread& reader : readers)
    {
      reader.join();
    }
    EXPECT_EQ(left, 0);
  }
}

// The kept answers by themselves: with nothing else to do between two of them,
// a reader is in the middle of one much more often.
TEST(PublishedPositionsTest, AReaderGetsAWholePairOrNothing)
{
  constexpr SymbolId symbol = 255;
  PublishedPositions published;
  expectNoTornAndNoStaleAnswers(
      200'000,
      [&](int64_t number)
      {
        published.expire(symbol);
        published.publish(symbol, NumberedPosition::snapshot(number));
      },
      [&]
      { return published.read(symbol); });
}

TEST(PublishedPositionsTest, AnAnswerLastsUntilItExpires)
{
  PublishedPositions published;
  const PositionSnapshot one = NumberedPosition::snapshot(1);
  EXPECT_FALSE(published.read(5).has_value());
  published.expire(5);
  published.publish(5, one);
  published.publish(5, one);
  ASSERT_TRUE(published.read(5).has_value());
  EXPECT_EQ(NumberedPosition::numberOf(*published.read(5)), 1);
  EXPECT_FALSE(published.read(4).has_value());

  published.expire(4);
  EXPECT_TRUE(published.read(5).has_value());
  published.expire(5);
  EXPECT_FALSE(published.read(5).has_value());
  published.expire(5);
  EXPECT_FALSE(published.read(5).has_value());

  published.publish(5, PositionSnapshot{});
  ASSERT_TRUE(published.read(5).has_value());
  EXPECT_EQ(NumberedPosition::numberOf(*published.read(5)), 0);

  published.publish(255, one);
  published.expireAll();
  EXPECT_FALSE(published.read(5).has_value());
  EXPECT_FALSE(published.read(255).has_value());

  published.publish(256, one);
  EXPECT_FALSE(published.read(256).has_value()) << "no room for this symbol";
  EXPECT_FALSE(published.read(0).has_value());
}

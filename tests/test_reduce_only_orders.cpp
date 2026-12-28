/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A reduce-only order never opens, grows or flips the position, whatever
// happened since it was sent: it is measured when it is sent, when it arrives,
// when it triggers, when a replacement enters the book anew and at every fill.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <random>
#include <set>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
constexpr QueueModel kNoModel[] = {QueueModel::NONE};
constexpr QueueModel kInTurn[] = {QueueModel::TOB, QueueModel::FULL};

const Trail kNothing{};

// The tests are written down for a long position with exits that sell; for a
// short one every price is mirrored at 100. Sizes are signed in the direction
// of the position.
struct Desk : SidedSimulator
{
  using SidedSimulator::SidedSimulator;

  Desk& at(int64_t ns)
  {
    Simulator::at(ns);
    return *this;
  }

  Side exitSide() const { return side == Side::BUY ? Side::SELL : Side::BUY; }

  Order plainExit(OrderId id, double qty, double limitPrice) const
  {
    Order o = order(id, qty, limitPrice);
    o.side = exitSide();
    return o;
  }

  Order exitLimit(OrderId id, double qty, double limitPrice,
                  TimeInForce tif = TimeInForce::GTC) const
  {
    Order o = plainExit(id, qty, limitPrice);
    o.timeInForce = tif;
    o.flags.reduceOnly = 1;
    return o;
  }

  Order exitMarket(OrderId id, double qty) const
  {
    Order o = market(id, exitSide(), qty);
    o.symbol = symbol;
    o.flags.reduceOnly = 1;
    return o;
  }

  Order exitSliced(OrderId id, double qty, double visible, double limitPrice) const
  {
    Order o = sliced(id, qty, visible, limitPrice);
    o.side = exitSide();
    o.flags.reduceOnly = 1;
    return o;
  }

  Order exitOn(OrderId id, OrderType type, double qty, double trigger,
               double limitPrice = 0.0) const
  {
    Order o = conditional(id, type, exitSide(), qty, 0.0);
    o.triggerPrice = price(trigger);
    if (limitPrice != 0.0)
    {
      o.price = price(limitPrice);
    }
    o.symbol = symbol;
    o.flags.reduceOnly = 1;
    return o;
  }

  Order exitTrailing(OrderId id, double qty, double offset) const
  {
    Order o = trailing(id, exitSide(), qty, offset);
    o.symbol = symbol;
    o.flags.reduceOnly = 1;
    return o;
  }

  // The strategy trades at market without the flag, at once, and what it hears
  // of it is dropped.
  void buy(double qty) { tradeNow(side, qty); }
  void sell(double qty) { tradeNow(exitSide(), qty); }

  // The market at 100 and a position in it.
  void hold(double qty)
  {
    step(100.0);
    buy(qty);
  }

  double position() const
  {
    int64_t net = 0;
    for (const auto& f : exec.fills())
    {
      if (f.symbol == symbol)
      {
        net += f.side == side ? f.quantity.raw() : -f.quantity.raw();
      }
    }
    return Quantity::fromRaw(net).toDouble();
  }

  // An event of the given kind that puts the market at `to`, with more than
  // any order here takes.
  void move(Feed kind, double to)
  {
    switch (kind)
    {
      case Feed::Book:
        levels({{to, 50.0}}, {{to + 1.0, 50.0}});
        break;
      case Feed::TopOfBook:
        top({{to, 50.0}}, {{to + 1.0, 50.0}});
        break;
      case Feed::Trade:
        lift(to, 50.0);
        break;
      case Feed::Bar:
        step(to);
        break;
    }
  }

  // The last event of the order since the last take().
  OrderEvent last(OrderId id) const
  {
    OrderEvent found;
    for (const auto& ev : events)
    {
      if (ev.order.id == id)
      {
        found = ev;
      }
    }
    return found;
  }

  // What the order can still trade while it rests or waits for its trigger.
  double leftOf(OrderId id) const
  {
    for (const Order& o : exec.conditionalOrders())
    {
      if (o.id == id)
      {
        return (o.quantity - o.filledQuantity).toDouble();
      }
    }
    return left(id);
  }

 private:
  void tradeNow(Side tradeSide, double qty)
  {
    const std::vector<OrderEvent> heard = events;
    Order o = market(_nextId++, tradeSide, qty);
    o.symbol = symbol;
    exec.submitOrder(o);
    events = heard;
  }

  OrderId _nextId{900};
};

void forEitherPosition(std::span<const QueueModel> models, const std::function<void(Desk&)>& test)
{
  for (const QueueModel model : models)
  {
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE(std::string(modelName(model)) + (side == Side::BUY ? ", long" : ", short"));
      Desk desk(side, model);
      test(desk);
    }
  }
}

// An exit of every kind for a market at 100, what makes it trade once it has
// arrived, and the price it then gets on bars. `move` is 0 for the kinds that
// trade as they arrive.
struct ExitKind
{
  const char* name;
  std::function<Order(const Desk&, OrderId, double qty)> make;
  double move;
  std::vector<std::string> trigger;
  std::string fill;
};

const std::vector<ExitKind>& exitKinds()
{
  static const std::vector<ExitKind> kinds{
      {"limit", [](const Desk& d, OrderId id, double qty)
       { return d.exitLimit(id, qty, 101.0); },
       102.0,
       {},
       "@101 maker"},
      {"post-only limit", [](const Desk& d, OrderId id, double qty)
       { return d.exitLimit(id, qty, 101.0, TimeInForce::POST_ONLY); },
       102.0,
       {},
       "@101 maker"},
      {"limit that crosses", [](const Desk& d, OrderId id, double qty)
       { return d.exitLimit(id, qty, 99.0); },
       0.0,
       {},
       "@100 taker"},
      {"immediate or cancel", [](const Desk& d, OrderId id, double qty)
       { return d.exitLimit(id, qty, 100.0, TimeInForce::IOC); },
       0.0,
       {},
       "@100 taker"},
      {"market", [](const Desk& d, OrderId id, double qty)
       { return d.exitMarket(id, qty); },
       0.0,
       {},
       "@100 taker"},
      {"stop market", [](const Desk& d, OrderId id, double qty)
       { return d.exitOn(id, OrderType::STOP_MARKET, qty, 99.0); },
       99.0,
       {"TRIGGERED 2"},
       "@99 taker"},
      {"stop limit", [](const Desk& d, OrderId id, double qty)
       { return d.exitOn(id, OrderType::STOP_LIMIT, qty, 99.0, 98.0); },
       99.0,
       {"TRIGGERED 2"},
       "@99 taker"},
      {"take profit market", [](const Desk& d, OrderId id, double qty)
       { return d.exitOn(id, OrderType::TAKE_PROFIT_MARKET, qty, 101.0); },
       101.0,
       {"TRIGGERED 2"},
       "@101 taker"},
      {"take profit limit", [](const Desk& d, OrderId id, double qty)
       { return d.exitOn(id, OrderType::TAKE_PROFIT_LIMIT, qty, 101.0, 100.5); },
       101.0,
       {"TRIGGERED 2"},
       "@101 taker"},
      {"trailing stop", [](const Desk& d, OrderId id, double qty)
       { return d.exitTrailing(id, qty, 1.0); },
       99.0,
       {"TRIGGERED 2"},
       "@99 taker"},
  };
  return kinds;
}

bool waitsForTrigger(const ExitKind& kind) { return !kind.trigger.empty(); }

void forEveryExit(const std::function<void(Desk&, const ExitKind&)>& test)
{
  for (const ExitKind& kind : exitKinds())
  {
    SCOPED_TRACE(kind.name);
    forEitherPosition(kNoModel, [&](Desk& desk)
                      { test(desk, kind); });
  }
}

Trail triggeredAnd(const ExitKind& kind, std::initializer_list<std::string> lines)
{
  return concat({kind.trigger, Trail(lines)});
}
}  // namespace

// When it is sent.

TEST(ReduceOnlyOrders, IsRefusedWhenThereIsNothingToReduce)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        desk.step(100.0);
        desk.exec.submitOrder(kind.make(desk, 2, 1.0));
        EXPECT_EQ(desk.take(), (Trail{"REJECTED 2 reduce_only"}));

        desk.sell(1.0);
        desk.exec.submitOrder(kind.make(desk, 3, 1.0));
        EXPECT_EQ(desk.take(), (Trail{"REJECTED 3 reduce_only"}));
        EXPECT_EQ(desk.position(), -1.0);
      });
}

TEST(ReduceOnlyOrders, IsCutToThePositionWhenItIsLarger)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        desk.hold(1.0);
        desk.exec.submitOrder(kind.make(desk, 2, 3.0));
        ASSERT_FALSE(desk.events.empty());
        EXPECT_EQ(desk.events.front().order.quantity.toDouble(), 1.0);
        if (kind.move != 0.0)
        {
          desk.step(kind.move);
        }
        EXPECT_EQ(describe(desk.events.back()).substr(0, 11), "FILLED 2 1@");
        EXPECT_EQ(desk.position(), 0.0);
        EXPECT_FALSE(desk.listed(2));
      });
}

TEST(ReduceOnlyOrders, AnotherSymbolIsAnotherPosition)
{
  forEitherPosition(
      kNoModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.exec.onBar(2, desk.price(100.0));
        Order other = desk.exitMarket(2, 1.0);
        other.symbol = 2;
        desk.exec.submitOrder(other);
        EXPECT_EQ(desk.take(), (Trail{"REJECTED 2 reduce_only"}));

        // The position in symbol 2 does not free or use up the one here.
        Order buyOther = market(3, desk.side, 5.0);
        buyOther.symbol = 2;
        desk.exec.submitOrder(buyOther);
        desk.take();
        desk.rest(desk.exitLimit(4, 1.0, 101.0));
        desk.rest(desk.exitLimit(5, 1.0, 102.0));
        desk.step(103.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 4 1@101 maker", "CANCELED 5"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

// At a fill.

TEST(ReduceOnlyOrders, TwoExitsOfFullSizeFillThePositionOnce)
{
  for (const Feed kind : kFeeds)
  {
    SCOPED_TRACE(nameOf(kind));
    forEitherPosition(
        kEveryModel,
        [&](Desk& desk)
        {
          desk.hold(1.0);
          desk.rest(desk.exitLimit(2, 1.0, 101.0));
          desk.rest(desk.exitLimit(3, 1.0, 102.0));

          desk.move(kind, 103.0);
          EXPECT_EQ(desk.last(3).order.filledQuantity.raw(), 0);
          EXPECT_EQ(desk.take(), (Trail{"FILLED 2 1@101 maker", "CANCELED 3"}));
          EXPECT_EQ(desk.position(), 0.0);
          EXPECT_FALSE(desk.listed(3));

          desk.move(kind, 104.0);
          EXPECT_EQ(desk.take(), kNothing);
        });
  }
}

TEST(ReduceOnlyOrders, FillsWhatIsLeftOfThePositionAndIsCanceled)
{
  for (const Feed kind : kFeeds)
  {
    SCOPED_TRACE(nameOf(kind));
    forEitherPosition(
        kEveryModel,
        [&](Desk& desk)
        {
          desk.hold(1.0);
          desk.rest(desk.exitLimit(2, 1.0, 101.0));
          desk.sell(0.6);

          desk.move(kind, 102.0);
          EXPECT_EQ(desk.last(2).order.filledQuantity.toDouble(), 0.4);
          EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 2 0.4@101 maker", "CANCELED 2"}));
          EXPECT_EQ(desk.position(), 0.0);
          EXPECT_FALSE(desk.listed(2));
        });
  }
}

TEST(ReduceOnlyOrders, OrdersWithoutTheFlagAreNotTouched)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.plainExit(2, 1.0, 101.0));
        desk.rest(desk.plainExit(3, 1.0, 102.0));
        desk.step(103.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 2 1@101 maker", "FILLED 3 1@102 maker"}));
        EXPECT_EQ(desk.position(), -1.0);
      });
}

TEST(ReduceOnlyOrders, AnOrderWithoutTheFlagTakesThePositionFirst)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.plainExit(2, 0.7, 101.0));
        desk.rest(desk.exitLimit(3, 1.0, 102.0));
        desk.step(103.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 2 0.7@101 maker", "PARTIALLY_FILLED 3 0.3@102 maker",
                                      "CANCELED 3"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, ATradeAtThePriceOfTheOrderFillsOnlyThePosition)
{
  forEitherPosition(
      kModelsWithAQueue,
      [](Desk& desk)
      {
        desk.levels({{99.0, 5.0}}, {{102.0, 5.0}});
        desk.buy(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.sell(0.75);

        desk.lift(101.0, 1.0);
        EXPECT_EQ(desk.last(2).order.filledQuantity.toDouble(), 0.25);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 2 0.25@101 maker", "CANCELED 2"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, OneTradeForTwoOrdersInTheQueueFillsThePositionOnce)
{
  forEitherPosition(
      kModelsWithAQueue,
      [](Desk& desk)
      {
        desk.levels({{99.0, 5.0}}, {{102.0, 5.0}});
        desk.buy(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.rest(desk.exitLimit(3, 1.0, 101.0));

        desk.lift(101.0, 2.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 2 1@101 maker", "CANCELED 3"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, WhatItMayNotTakeOfATradeGoesToTheNextInTheQueue)
{
  forEitherPosition(
      kInTurn,
      [](Desk& desk)
      {
        desk.levels({{99.0, 5.0}}, {{102.0, 5.0}});
        desk.buy(5.0);
        desk.rest(desk.exitLimit(2, 5.0, 101.0));
        desk.sell(4.0);
        desk.rest(desk.plainExit(3, 5.0, 101.0));

        desk.lift(101.0, 5.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 2 1@101 maker", "CANCELED 2",
                                      "PARTIALLY_FILLED 3 4@101 maker"}));
        EXPECT_EQ(desk.left(3), 1.0);
      });
}

TEST(ReduceOnlyOrders, StaysWhileTheTradesDoNotReachIt)
{
  forEitherPosition(
      kInTurn,
      [](Desk& desk)
      {
        desk.levels({{99.0, 5.0}}, {{102.0, 5.0}});
        desk.buy(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.rest(desk.exitLimit(3, 1.0, 101.0));

        desk.lift(101.0, 1.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 2 1@101 maker"}));
        EXPECT_EQ(desk.left(3), 1.0);

        desk.lift(101.0, 1.0);
        EXPECT_EQ(desk.take(), (Trail{"CANCELED 3"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AnIcebergStopsInTheSliceThatEndsThePosition)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(10.0);
        desk.rest(desk.exitSliced(2, 10.0, 2.0, 101.0));
        desk.sell(5.0);

        desk.step(102.0);
        EXPECT_EQ(desk.last(2).order.filledQuantity.toDouble(), 5.0);
        EXPECT_EQ(desk.take(),
                  (Trail{"PARTIALLY_FILLED 2 2@101 maker", "PARTIALLY_FILLED 2 2@101 maker",
                         "PARTIALLY_FILLED 2 1@101 maker", "CANCELED 2"}));
        EXPECT_EQ(desk.position(), 0.0);
        EXPECT_FALSE(desk.listed(2));
      });
}

TEST(ReduceOnlyOrders, AnIcebergStopsAfterTheSliceThatEndsThePosition)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(10.0);
        desk.rest(desk.exitSliced(2, 10.0, 2.0, 101.0));
        desk.sell(6.0);

        desk.step(102.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 2 2@101 maker",
                                      "PARTIALLY_FILLED 2 2@101 maker", "CANCELED 2"}));
        EXPECT_EQ(desk.position(), 0.0);
        EXPECT_FALSE(desk.listed(2));
      });
}

TEST(ReduceOnlyOrders, MarketOrdersThatWaitForAMarketFillThePositionOnce)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.levels({{99.0, 5.0}}, {{100.0, 5.0}});
        desk.buy(1.0);
        desk.levels({}, {});
        desk.rest(desk.exitMarket(2, 0.7));
        desk.rest(desk.exitMarket(3, 1.0));
        desk.rest(desk.exitMarket(4, 1.0));

        // The second takes the 0.3 it may, all of it at 98.
        desk.levels({{98.0, 1.2}, {97.0, 5.0}}, {{99.0, 5.0}});
        EXPECT_EQ(desk.take(), (Trail{"FILLED 2 0.7@98 taker", "PARTIALLY_FILLED 3 0.3@98 taker",
                                      "CANCELED 3", "CANCELED 4"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, APositionReopenedInTheFillCallbackCountsForTheNextOrder)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.rest(desk.exitLimit(3, 1.0, 102.0));
        desk.rest(desk.exitLimit(4, 1.0, 102.5));
        desk.strategy = [&](const OrderEvent& ev)
        {
          if (ev.order.id == 2 && ev.status == OrderEventStatus::FILLED)
          {
            desk.buy(1.0);
          }
        };
        desk.step(103.0);
        EXPECT_EQ(desk.take(),
                  (Trail{"FILLED 2 1@101 maker", "FILLED 3 1@102 maker", "CANCELED 4"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, ACancelFromTheLastFillCallbackEndsTheOrderOnce)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.sell(0.6);
        desk.strategy = [&](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::PARTIALLY_FILLED)
          {
            desk.exec.cancelOrder(2);
          }
        };
        desk.step(102.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 2 0.4@101 maker", "CANCELED 2"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, ABarThroughTheStopAndTheTargetFillsOne)
{
  // The low comes before the high: a long is stopped, a short is paid.
  const auto exitsAround = [](Desk& desk)
  {
    desk.hold(1.0);
    desk.rest(desk.exitLimit(2, 1.0, 105.0));
    desk.exec.submitOrder(desk.exitOn(3, OrderType::STOP_MARKET, 1.0, 95.0));
    EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "PENDING_TRIGGER 3"}));
    desk.exec.onBar(SYM, Price::fromDouble(106.0), Price::fromDouble(94.0),
                    Price::fromDouble(100.0));
  };
  {
    Desk desk(Side::BUY, QueueModel::NONE);
    exitsAround(desk);
    EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 3", "FILLED 3 1@94 taker", "CANCELED 2"}));
    EXPECT_EQ(desk.position(), 0.0);
  }
  {
    Desk desk(Side::SELL, QueueModel::NONE);
    exitsAround(desk);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 2 1@105 maker", "TRIGGERED 3", "REJECTED 3 reduce_only"}));
    EXPECT_EQ(desk.position(), 0.0);
  }
}

// Orders that rest are not summed.

TEST(ReduceOnlyOrders, AStopAndATargetForTheWholePositionRestTogether)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 105.0));
        desk.exec.submitOrder(desk.exitOn(3, OrderType::STOP_MARKET, 1.0, 95.0));
        EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "PENDING_TRIGGER 3"}));
        EXPECT_EQ(desk.leftOf(2), 1.0);
        EXPECT_EQ(desk.leftOf(3), 1.0);

        desk.step(106.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 2 1@105 maker"}));
        EXPECT_EQ(desk.leftOf(3), 1.0);

        desk.step(95.0);
        EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 3", "REJECTED 3 reduce_only"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, WorksAgainWhenThePositionComesBack)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.exec.submitOrder(desk.exitOn(3, OrderType::STOP_MARKET, 1.0, 95.0));
        desk.take();
        desk.sell(1.0);
        desk.step(100.5);
        EXPECT_EQ(desk.take(), kNothing);
        EXPECT_EQ(desk.leftOf(2), 1.0);
        EXPECT_EQ(desk.leftOf(3), 1.0);

        desk.buy(3.0);
        desk.step(102.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 2 1@101 maker"}));
        desk.step(95.0);
        EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 3", "FILLED 3 1@95 taker"}));
        EXPECT_EQ(desk.position(), 1.0);
      });
}

TEST(ReduceOnlyOrders, IsCanceledWhenItWouldTradeAgainstNoPosition)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.rest(desk.exitLimit(3, 1.0, 103.0));
        desk.sell(1.0);
        desk.step(102.0);
        EXPECT_EQ(desk.take(), (Trail{"CANCELED 2"}));
        EXPECT_EQ(desk.position(), 0.0);

        // The position turned round: the order would grow it.
        desk.sell(1.0);
        EXPECT_EQ(desk.leftOf(3), 1.0);
        desk.step(104.0);
        EXPECT_EQ(desk.take(), (Trail{"CANCELED 3"}));
        EXPECT_EQ(desk.position(), -1.0);
      });
}

// When it arrives.

TEST(ReduceOnlyOrders, IsRefusedOnArrivalWhenThePositionIsGone)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        desk.at(100).hold(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(kind.make(desk, 2, 1.0));
        EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 2"}));
        desk.exec.setSubmitAckLatency(0, 0);
        desk.at(105).sell(1.0);

        desk.at(110).step(100.0);
        EXPECT_EQ(without(desk.take(), {"ACCEPTED"}), (Trail{"REJECTED 2 reduce_only"}));
        EXPECT_FALSE(desk.listed(2));
        EXPECT_EQ(desk.position(), 0.0);
        desk.at(120).step(kind.move != 0.0 ? kind.move : 100.0);
        EXPECT_EQ(desk.take(), kNothing);
      });
}

TEST(ReduceOnlyOrders, IsRefusedOnArrivalWhenThePositionTurnedRound)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        desk.at(100).hold(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(kind.make(desk, 2, 1.0));
        desk.take();
        desk.exec.setSubmitAckLatency(0, 0);
        desk.at(105).sell(3.0);

        desk.at(110).step(100.0);
        EXPECT_EQ(without(desk.take(), {"ACCEPTED"}), (Trail{"REJECTED 2 reduce_only"}));
        EXPECT_EQ(desk.position(), -2.0);
      });
}

TEST(ReduceOnlyOrders, IsCutOnArrivalToWhatIsLeftOfThePosition)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        desk.at(100).hold(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(kind.make(desk, 2, 1.0));
        desk.take();
        desk.exec.setSubmitAckLatency(0, 0);
        desk.at(105).sell(0.6);

        desk.at(110).step(100.0);
        ASSERT_FALSE(desk.events.empty());
        EXPECT_EQ(describe(desk.events.front()), "ACCEPTED 2");
        EXPECT_EQ(desk.events.front().order.quantity.toDouble(), 1.0);
        for (size_t i = 1; i < desk.events.size(); ++i)
        {
          EXPECT_EQ(desk.events[i].order.quantity.toDouble(), 0.4) << describe(desk.events[i]);
        }
        const std::string fill = "FILLED 2 0.4" + kind.fill;
        if (kind.move == 0.0)
        {
          EXPECT_EQ(desk.take(), (Trail{"ACCEPTED 2", fill}));
        }
        else
        {
          EXPECT_EQ(desk.take(), waitsForTrigger(kind) ? (Trail{"ACCEPTED 2", "PENDING_TRIGGER 2"})
                                                       : (Trail{"ACCEPTED 2"}));
          EXPECT_EQ(desk.leftOf(2), 0.4);
          desk.at(120).step(kind.move);
          EXPECT_EQ(desk.last(2).order.quantity.toDouble(), 0.4);
          EXPECT_EQ(desk.take(), triggeredAnd(kind, {fill}));
        }
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, IsNotCutOnArrivalWhenThePositionGrew)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        desk.at(100).hold(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(kind.make(desk, 2, 1.0));
        desk.exec.setSubmitAckLatency(0, 0);
        desk.at(105).buy(2.0);
        desk.at(110).step(100.0);
        desk.take();
        if (kind.move != 0.0)
        {
          EXPECT_EQ(desk.leftOf(2), 1.0);
          desk.at(120).step(kind.move);
          EXPECT_EQ(desk.take(), triggeredAnd(kind, {"FILLED 2 1" + kind.fill}));
        }
        EXPECT_EQ(desk.position(), 2.0);
      });
}

TEST(ReduceOnlyOrders, AnIcebergIsCutOnArrivalWithItsHiddenPart)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.at(100).hold(10.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(desk.exitSliced(2, 10.0, 2.0, 101.0));
        desk.exec.setSubmitAckLatency(0, 0);
        desk.at(105).sell(5.0);
        desk.at(110).step(100.0);
        desk.take();
        EXPECT_EQ(desk.leftOf(2), 5.0);
        EXPECT_EQ(Quantity::fromRaw(desk.exec.icebergHiddenRemainingRaw(2)).toDouble(), 3.0);

        desk.at(120).step(102.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 2 2@101 maker",
                                      "PARTIALLY_FILLED 2 2@101 maker", "FILLED 2 1@101 maker"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, TheSameExitSentTwiceBeforeTheFirstArrivesTradesOnce)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.at(100).hold(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(desk.exitMarket(2, 1.0));
        desk.at(103).exec.submitOrder(desk.exitMarket(3, 1.0));
        desk.take();

        desk.at(110).step(99.0);
        EXPECT_EQ(desk.take(), (Trail{"ACCEPTED 2", "FILLED 2 1@99 taker"}));
        desk.at(120).step(98.0);
        EXPECT_EQ(without(desk.take(), {"ACCEPTED"}), (Trail{"REJECTED 3 reduce_only"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AFillOrKillIsJudgedOnItsCutSize)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        const auto thinBook = [&]
        { desk.levels({{99.0, 0.5}}, {{100.0, 5.0}}); };
        desk.at(100);
        thinBook();
        desk.buy(1.0);

        // On submission.
        desk.sell(0.6);
        thinBook();
        desk.exec.submitOrder(desk.exitLimit(2, 1.0, 99.0, TimeInForce::FOK));
        EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 0.4@99 taker"}));
        EXPECT_EQ(desk.position(), 0.0);

        // On arrival.
        thinBook();
        desk.buy(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(desk.exitLimit(3, 1.0, 99.0, TimeInForce::FOK));
        desk.exec.setSubmitAckLatency(0, 0);
        desk.at(105).sell(0.6);
        desk.take();
        desk.at(110);
        thinBook();
        EXPECT_EQ(desk.take(), (Trail{"ACCEPTED 3", "FILLED 3 0.4@99 taker"}));
        EXPECT_EQ(desk.position(), 0.0);

        // The size it is cut to can still be too large.
        thinBook();
        desk.buy(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(desk.exitLimit(4, 1.0, 99.0, TimeInForce::FOK));
        desk.exec.setSubmitAckLatency(0, 0);
        desk.sell(0.4);
        desk.take();
        desk.at(120);
        thinBook();
        EXPECT_EQ(desk.take(), (Trail{"ACCEPTED 4", "REJECTED 4 fok_not_fillable"}));
        EXPECT_EQ(desk.position(), 0.6);
      });
}

TEST(ReduceOnlyOrders, AnImmediateOrderTakesWhatIsShownOfItsCutSize)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.at(100).levels({{99.0, 5.0}}, {{100.0, 5.0}});
        desk.buy(1.0);
        desk.exec.setSubmitAckLatency(10, 0);
        desk.exec.submitOrder(desk.exitLimit(2, 1.0, 99.0, TimeInForce::IOC));
        desk.exec.setSubmitAckLatency(0, 0);
        desk.at(105).sell(0.6);
        desk.take();

        desk.at(110).levels({{99.0, 0.3}}, {{100.0, 5.0}});
        EXPECT_EQ(desk.last(2).order.quantity.toDouble(), 0.4);
        EXPECT_EQ(desk.last(2).order.filledQuantity.toDouble(), 0.3);
        EXPECT_EQ(desk.take(),
                  (Trail{"ACCEPTED 2", "PARTIALLY_FILLED 2 0.3@99 taker", "CANCELED 2"}));
        EXPECT_EQ(desk.position(), 0.1);
      });
}

TEST(ReduceOnlyOrders, AnOrderHeldByAnOutageIsMeasuredWhenItIsSent)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        desk.exec.setVenueAvailability(&desk.venue);
        desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
        desk.at(50).hold(1.0);
        desk.rest(desk.plainExit(9, 0.6, 101.0));

        desk.at(110).exec.submitOrder(kind.make(desk, 2, 1.0));
        desk.step(102.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 9 0.6@101 maker"}));

        desk.at(200).step(100.0);
        ASSERT_FALSE(desk.events.empty());
        EXPECT_EQ(describe(desk.events.front()), "SUBMITTED 2");
        EXPECT_EQ(desk.events.front().order.quantity.toDouble(), 0.4);
        if (kind.move != 0.0)
        {
          desk.at(210).step(kind.move);
        }
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AnOrderHeldForTheNextBarIsMeasuredAtItsOpen)
{
  forEitherPosition(
      kNoModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.inBarCallback(
            [&]
            {
              desk.exec.submitOrder(desk.exitMarket(2, 1.0));
              desk.exec.submitOrder(desk.exitMarket(3, 1.0));
            });
        const Price open = desk.price(99.0);
        desk.exec.onBar(SYM, open, open, open, open);
        EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@99 taker",
                                      "REJECTED 3 reduce_only"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

// When it is triggered.

TEST(ReduceOnlyOrders, IsRefusedAtTheTriggerWhenThePositionIsGone)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        if (!waitsForTrigger(kind))
        {
          return;
        }
        desk.hold(1.0);
        desk.exec.submitOrder(kind.make(desk, 2, 1.0));
        desk.exec.submitOrder(kind.make(desk, 3, 1.0));
        desk.take();
        desk.sell(1.0);
        EXPECT_TRUE(desk.listed(2));

        desk.step(kind.move);
        EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 2", "REJECTED 2 reduce_only", "TRIGGERED 3",
                                      "REJECTED 3 reduce_only"}));
        EXPECT_FALSE(desk.listed(2));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, IsCutAtTheTriggerToWhatIsLeftOfThePosition)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        if (!waitsForTrigger(kind))
        {
          return;
        }
        desk.hold(1.0);
        desk.exec.submitOrder(kind.make(desk, 2, 1.0));
        desk.exec.submitOrder(kind.make(desk, 3, 1.0));
        desk.take();
        desk.sell(0.6);

        desk.step(kind.move);
        EXPECT_EQ(desk.last(2).order.quantity.toDouble(), 0.4);
        EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 2", "FILLED 2 0.4" + kind.fill, "TRIGGERED 3",
                                      "REJECTED 3 reduce_only"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AStopLimitThatRestsAfterItsTriggerIsCutThereToo)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.exec.submitOrder(desk.exitOn(2, OrderType::STOP_LIMIT, 1.0, 95.0, 97.0));
        desk.take();
        desk.sell(0.6);
        desk.step(95.0);
        EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 2"}));
        EXPECT_EQ(desk.leftOf(2), 0.4);

        // And at its fill.
        desk.sell(0.3);
        desk.step(98.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 2 0.1@97 maker", "CANCELED 2"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

// When it is replaced.

TEST(ReduceOnlyOrders, AReplacementThatEntersTheBookIsCanceledWithoutAPosition)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 105.0));
        desk.sell(1.0);
        desk.exec.replaceOrder(2, desk.exitLimit(3, 1.0, 104.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED 2->3", "CANCELED 3"}));
        EXPECT_FALSE(desk.listed(2));
        EXPECT_FALSE(desk.listed(3));
      });
}

TEST(ReduceOnlyOrders, AReplacementThatEntersTheBookIsCutToThePosition)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 105.0));
        // Larger than the position from the start.
        desk.exec.replaceOrder(2, desk.exitLimit(3, 3.0, 104.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED 2->3"}));
        EXPECT_EQ(desk.left(3), 1.0);

        desk.sell(0.6);
        desk.exec.replaceOrder(3, desk.exitLimit(4, 1.0, 103.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED 3->4"}));
        EXPECT_EQ(desk.left(4), 0.4);
        desk.step(106.0);
        EXPECT_EQ(desk.last(4).order.quantity.toDouble(), 0.4);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 4 0.4@103 maker"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AReplacementThatCrossesTakesOnlyThePosition)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 105.0));
        desk.sell(0.6);
        desk.exec.replaceOrder(2, desk.exitLimit(3, 1.0, 99.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED 2->3", "FILLED 3 0.4@100 taker"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AReplacementIsMeasuredWhenItsAcknowledgementComes)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.at(100).hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 105.0));
        desk.rest(desk.exitLimit(3, 1.0, 106.0));
        desk.exec.setReplaceAckLatency(10, 0);
        desk.exec.replaceOrder(2, desk.exitLimit(4, 1.0, 103.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACE_SUBMITTED 2->4"}));
        desk.at(105).sell(0.6);
        desk.at(110).step(100.0);
        EXPECT_EQ(desk.take(), (Trail{"REPLACE_ACCEPTED 2->4", "REPLACED 2->4"}));
        EXPECT_EQ(desk.left(4), 0.4);

        desk.at(120).exec.replaceOrder(3, desk.exitLimit(5, 1.0, 104.0));
        desk.take();
        desk.at(125).sell(0.4);
        desk.at(130).step(100.0);
        EXPECT_EQ(desk.take(), (Trail{"REPLACE_ACCEPTED 3->5", "REPLACED 3->5", "CANCELED 5"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, WhatFilledWhileTheReplacementWasOnItsWayIsCountedOnce)
{
  forEitherPosition(
      kInTurn,
      [](Desk& desk)
      {
        desk.at(100).levels({{99.0, 5.0}}, {{102.0, 5.0}});
        desk.buy(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.exec.setReplaceAckLatency(10, 0);
        desk.exec.replaceOrder(2, desk.exitLimit(3, 1.0, 101.5));
        desk.at(105).lift(101.0, 0.25);
        EXPECT_EQ(desk.take(),
                  (Trail{"REPLACE_SUBMITTED 2->3", "PARTIALLY_FILLED 2 0.25@101 maker"}));
        desk.at(110).levels({{99.0, 5.0}}, {{102.0, 5.0}});
        EXPECT_EQ(desk.take(), (Trail{"REPLACE_ACCEPTED 2->3", "REPLACED 2->3"}));
        EXPECT_EQ(desk.left(3), 0.75);

        desk.at(120).levels({{101.75, 5.0}}, {{102.0, 5.0}});
        EXPECT_EQ(desk.take(), (Trail{"FILLED 3 0.75@101.5 maker"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AReplacementThatKeepsItsPlaceIsMeasuredAtItsFill)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 101.0));
        desk.sell(0.6);
        desk.exec.replaceOrder(2, desk.exitLimit(3, 0.8, 101.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED 2->3"}));
        desk.step(102.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 3 0.4@101 maker", "CANCELED 3"}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, AStopReplacedBeforeItsTriggerIsMeasuredAtTheTrigger)
{
  forEveryExit(
      [](Desk& desk, const ExitKind& kind)
      {
        if (!waitsForTrigger(kind))
        {
          return;
        }
        desk.hold(1.0);
        desk.exec.submitOrder(kind.make(desk, 9, 1.0));
        desk.take();
        desk.sell(0.6);
        desk.exec.replaceOrder(9, kind.make(desk, 2, 5.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED 9->2"}));

        desk.step(kind.move);
        EXPECT_EQ(desk.take(), triggeredAnd(kind, {"FILLED 2 0.4" + kind.fill}));
        EXPECT_EQ(desk.position(), 0.0);
      });
}

TEST(ReduceOnlyOrders, TheFlagOfTheReplacementCounts)
{
  forEitherPosition(
      kEveryModel,
      [](Desk& desk)
      {
        desk.hold(1.0);
        desk.rest(desk.exitLimit(2, 1.0, 105.0));
        desk.rest(desk.plainExit(3, 2.0, 106.0));
        // It loses the flag: it may open a position now.
        desk.exec.replaceOrder(2, desk.plainExit(4, 2.0, 101.0));
        // It gets the flag, and is cut.
        desk.exec.replaceOrder(3, desk.exitLimit(5, 2.0, 103.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED 2->4", "REPLACED 3->5"}));
        EXPECT_EQ(desk.left(4), 2.0);
        EXPECT_EQ(desk.left(5), 1.0);

        desk.step(104.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 4 2@101 maker", "CANCELED 5"}));
        EXPECT_EQ(desk.position(), -1.0);
      });
}

// Orders with and without the flag, of every kind, on both sides, with changing
// latencies, cancels and replacements, against a price that walks. Whatever the
// order of things, a fill of a reduce-only order brings the position closer to
// zero and never past it.

TEST(ReduceOnlyOrders, NoFillEverGrowsOrFlipsThePosition)
{
  constexpr int kSteps = 3000;
  constexpr int64_t kLatencies[] = {0, 0, 3, 25};
  constexpr OrderType kTypes[] = {
      OrderType::LIMIT,
      OrderType::MARKET,
      OrderType::ICEBERG,
      OrderType::STOP_MARKET,
      OrderType::STOP_LIMIT,
      OrderType::TAKE_PROFIT_MARKET,
      OrderType::TAKE_PROFIT_LIMIT,
      OrderType::TRAILING_STOP,
  };
  constexpr TimeInForce kTifs[] = {TimeInForce::GTC, TimeInForce::GTC, TimeInForce::IOC,
                                   TimeInForce::FOK, TimeInForce::POST_ONLY};

  for (const QueueModel model : kEveryModel)
  {
    SCOPED_TRACE(modelName(model));
    std::mt19937 rng(20240u + static_cast<unsigned>(model));
    // The standard distributions differ between libraries.
    const auto pick = [&](int from, int to)
    { return from + static_cast<int>(rng() % static_cast<unsigned>(to - from + 1)); };

    Simulator sim;
    sim.exec.setQueueModel(model, 8);
    std::map<OrderId, Order> sent;
    OrderId nextId = 1;
    double mid = 100.0;

    const auto randomOrder = [&](OrderType type)
    {
      const Side side = pick(0, 1) == 0 ? Side::BUY : Side::SELL;
      const double away = 0.5 * pick(-2, 8) * (side == Side::BUY ? -1.0 : 1.0);
      const double qty = 0.25 * pick(1, 12);
      Order o = makeOrder(nextId++, type, side, qty);
      switch (type)
      {
        case OrderType::LIMIT:
          o.price = Price::fromDouble(mid + away);
          o.timeInForce = kTifs[pick(0, 4)];
          break;
        case OrderType::ICEBERG:
          o.price = Price::fromDouble(mid + away);
          o.visibleQuantity = Quantity::fromDouble(0.5);
          break;
        case OrderType::TRAILING_STOP:
          o.trailingOffset = Price::fromDouble(0.5 * pick(1, 6));
          break;
        case OrderType::MARKET:
          break;
        default:
          o.triggerPrice = Price::fromDouble(mid + 0.5 * pick(-6, 6));
          o.price = o.triggerPrice + Price::fromDouble(0.5 * pick(-2, 2));
          break;
      }
      o.flags.reduceOnly = pick(0, 3) != 0 ? 1 : 0;
      return o;
    };
    const auto remember = [&](const Order& o)
    { sent.emplace(o.id, o); };

    int64_t net = 0;
    size_t checked = 0;
    size_t reducing = 0;
    for (int step = 0; step < kSteps; ++step)
    {
      sim.at(10 * (step + 1));
      sim.exec.setSubmitAckLatency(kLatencies[pick(0, 3)], 0);
      sim.exec.setCancelAckLatency(kLatencies[pick(0, 3)], 0);
      sim.exec.setReplaceAckLatency(kLatencies[pick(0, 3)], 0);

      const int action = pick(0, 9);
      if (action < 6)
      {
        const Order o = randomOrder(kTypes[pick(0, 7)]);
        remember(o);
        sim.exec.submitOrder(o);
      }
      else if (action < 9)
      {
        std::vector<OrderId> live;
        for (const auto& [id, o] : sent)
        {
          if (sim.listed(id))
          {
            live.push_back(id);
          }
        }
        if (!live.empty())
        {
          const OrderId id = live[static_cast<size_t>(pick(0, static_cast<int>(live.size()) - 1))];
          if (action == 6 || live.size() > 30)
          {
            sim.exec.cancelOrder(id);
          }
          else
          {
            const Order o = randomOrder(sent.at(id).type);
            remember(o);
            sim.exec.replaceOrder(id, o);
          }
        }
      }

      mid = std::clamp(mid + 0.5 * pick(-4, 4), 90.0, 110.0);
      switch (pick(0, 3))
      {
        case 0:
        {
          const double bid = 0.25 * pick(1, 20);
          sim.book(mid - 0.5, mid + 0.5, bid, 0.25 * pick(1, 20));
          break;
        }
        case 1:
        {
          const double qty = 0.25 * pick(1, 20);
          sim.trade(mid, qty, pick(0, 1) == 0 ? Side::BUY : Side::SELL);
          break;
        }
        case 2:
          sim.bar(mid);
          break;
        case 3:
          sim.exec.onBar(SYM, Price::fromDouble(mid + 1.5), Price::fromDouble(mid - 1.5),
                         Price::fromDouble(mid));
          break;
      }

      const auto& fills = sim.exec.fills();
      for (; checked < fills.size(); ++checked)
      {
        const Fill& f = fills[checked];
        const int64_t signedRaw = f.side == Side::BUY ? f.quantity.raw() : -f.quantity.raw();
        if (sent.at(f.orderId).flags.reduceOnly)
        {
          ++reducing;
          ASSERT_TRUE((net > 0 && signedRaw < 0 && net + signedRaw >= 0) ||
                      (net < 0 && signedRaw > 0 && net + signedRaw <= 0))
              << "step " << step << ": order " << f.orderId << " traded " << signedRaw
              << " against a position of " << net;
        }
        net += signedRaw;
      }
    }

    // Every order ended once, or still works.
    std::map<OrderId, int> ends;
    for (const auto& ev : sim.events)
    {
      if (isTerminal(ev) && ev.status != OrderEventStatus::REJECTED_RATE_LIMIT)
      {
        ++ends[ev.order.id];
      }
    }
    for (const auto& [id, count] : ends)
    {
      EXPECT_EQ(count, 1) << id;
      EXPECT_FALSE(sim.listed(id)) << id;
    }
    EXPECT_GT(reducing, 100u);
  }
}

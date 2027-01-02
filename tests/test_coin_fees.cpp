/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2027 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A spot venue keeps its fee in the coin bought (OrderEvent::baseFee): what the
// two position trackers say is held then, and when that is a closed position.

#include "lrvx/execution/events/order_event.h"
#include "lrvx/position/multi_mode_position_tracker.h"
#include "lrvx/position/position_tracker.h"

#include <gtest/gtest.h>

#include <random>
#include <stdexcept>
#include <vector>

using namespace lrvx;

namespace
{

constexpr SymbolId kCoin = 1;
constexpr SymbolId kOther = 2;

Quantity qty(double value)
{
  return Quantity::fromDouble(value);
}

Price price(double value)
{
  return Price::fromDouble(value);
}

OrderEvent fill(Side side, double size, double at, double fee, SymbolId symbol = kCoin,
                OrderId order = 0)
{
  OrderEvent ev;
  ev.status = OrderEventStatus::PARTIALLY_FILLED;
  ev.order.id = order;
  ev.order.symbol = symbol;
  ev.order.side = side;
  ev.fillQty = qty(size);
  ev.fillPrice = price(at);
  ev.baseFee = qty(fee);
  return ev;
}

// Both trackers, which must agree.
struct Trackers
{
  explicit Trackers(CostBasisMethod method = CostBasisMethod::FIFO)
      : net(1, PositionAggregationMode::NET, method), lots(2, method)
  {
    net.onPositionChange([this](SymbolId, const auto&)
                         { ++changes; });
  }

  void setStep(double step)
  {
    const auto stepOf = [step](SymbolId symbol)
    { return symbol == kCoin ? qty(step) : Quantity{}; };
    net.setSizeSteps(stepOf);
    lots.setSizeSteps(stepOf);
  }

  Quantity after(const OrderEvent& ev)
  {
    ev.dispatchTo(net);
    ev.dispatchTo(lots);
    EXPECT_EQ(net.getPosition(ev.order.symbol), lots.getPosition(ev.order.symbol));
    EXPECT_EQ(net.getAverageEntryPrice(ev.order.symbol), lots.getAverageEntryPrice(ev.order.symbol));
    EXPECT_EQ(net.getRealizedPnl(ev.order.symbol).raw(),
              lots.getRealizedPnl(ev.order.symbol).raw());
    return net.getPosition(ev.order.symbol);
  }

  MultiModePositionTracker net;
  PositionTracker lots;
  int changes{0};
};

}  // namespace

TEST(CoinFees, ComeOffThePositionAndNotOffThePnl)
{
  for (const auto method : {CostBasisMethod::FIFO, CostBasisMethod::LIFO, CostBasisMethod::AVERAGE})
  {
    Trackers t(method);
    EXPECT_EQ(t.after(fill(Side::BUY, 1, 100, 0.001)), qty(0.999));
    EXPECT_EQ(t.net.getAverageEntryPrice(kCoin), price(100));
    EXPECT_EQ(t.after(fill(Side::BUY, 1, 100, -0.003)), qty(2.002));  // a rebate
    EXPECT_EQ(t.after(fill(Side::SELL, 1, 110, 0)), qty(1.002));
    EXPECT_EQ(t.net.getRealizedPnl(kCoin), price(10));
  }
}

// It is the last fill that it is of, and what was bought before keeps its size.
TEST(CoinFees, ComeOffTheLastLot)
{
  Trackers t;
  t.after(fill(Side::BUY, 1, 100, 0));
  t.after(fill(Side::BUY, 1, 110, 0.001));
  EXPECT_EQ(t.after(fill(Side::SELL, 1, 110, 0)), qty(0.999));
  EXPECT_EQ(t.net.getRealizedPnl(kCoin), price(10));
}

// What the rounding of an average leaves is counted for the size there was.
TEST(CoinFees, TheRestOfAnAverageGoesWithTheSize)
{
  Trackers t(CostBasisMethod::AVERAGE);
  t.after(fill(Side::BUY, 2, 1, 0));
  t.after(fill(Side::BUY, 1, 1.00000001, 2.9));
  t.after(fill(Side::BUY, 0.1, 1.00000001, 0));
  EXPECT_EQ(t.net.getAverageEntryPrice(kCoin), price(1));
}

TEST(CoinFees, APositionIsClosedWhenTheFillsAddUpToZero)
{
  Trackers t;
  t.after(fill(Side::BUY, 1, 100, 0.001));
  EXPECT_EQ(t.after(fill(Side::SELL, 1, 110, 0)), Quantity{});
  // The next one starts anew.
  EXPECT_EQ(t.after(fill(Side::BUY, 1, 100, 0)), qty(1));
  EXPECT_EQ(t.after(fill(Side::SELL, 1.001, 100, 0)), qty(-0.001));
}

TEST(CoinFees, APositionIsClosedWhenAllThatIsHeldIsSold)
{
  Trackers t;
  t.after(fill(Side::BUY, 1, 100, 0.001));
  EXPECT_EQ(t.after(fill(Side::SELL, 0.999, 110, -0.0002)), Quantity{});
}

TEST(CoinFees, WhatIsLeftBelowOneStepIsNoPosition)
{
  Trackers t;
  t.setStep(0.01);
  EXPECT_EQ(t.after(fill(Side::BUY, 1, 100, 0.001)), qty(0.999));
  EXPECT_EQ(t.after(fill(Side::SELL, 0.5, 110, 0)), qty(0.499));
  EXPECT_EQ(t.after(fill(Side::SELL, 0.48, 110, 0)), qty(0.019));
  EXPECT_EQ(t.after(fill(Side::SELL, 0.01, 110, 0)), Quantity{});
  EXPECT_EQ(t.net.getAverageEntryPrice(kCoin), std::nullopt);

  // Exactly one step can still be sold.
  t.after(fill(Side::BUY, 1, 100, 0.01));
  EXPECT_EQ(t.after(fill(Side::SELL, 0.98, 110, 0)), qty(0.01));

  Trackers sold;  // on margin
  sold.setStep(0.01);
  EXPECT_EQ(sold.after(fill(Side::SELL, 1, 100, 0)), qty(-1));
  EXPECT_EQ(sold.after(fill(Side::BUY, 0.994, 100, 0.001)), Quantity{});
}

// Not where the step is not known, nor before anything was sold, nor for a
// position no fee was taken of.
TEST(CoinFees, ARestIsKeptWhereItCanBeAPosition)
{
  Trackers t;
  t.after(fill(Side::BUY, 1, 100, 0.001));
  EXPECT_EQ(t.after(fill(Side::SELL, 0.99, 110, 0)), qty(0.009));

  Trackers small;
  small.setStep(0.01);
  EXPECT_EQ(small.after(fill(Side::BUY, 0.005, 100, 0.000005)), qty(0.004995));
  EXPECT_EQ(small.after(fill(Side::BUY, 1, 100, 0, kOther)), qty(1));
  EXPECT_EQ(small.after(fill(Side::SELL, 0.995, 100, 0, kOther)), qty(0.005));
  EXPECT_EQ(small.after(fill(Side::BUY, 1, 100, 0)), qty(1.004995));

  Trackers free;
  free.setStep(0.01);
  free.after(fill(Side::BUY, 1, 100, 0.001, kOther));
  free.after(fill(Side::BUY, 1, 100, 0));
  EXPECT_EQ(free.after(fill(Side::SELL, 0.995, 100, 0)), qty(0.005));
}

// The venue tells of it after the fill.
TEST(CoinFees, AFeeAloneChangesThePositionOnly)
{
  Trackers t;
  t.after(fill(Side::BUY, 1, 100, 0));
  const OrderEvent fee = fill(Side::BUY, 0, 100, 0.001);
  EXPECT_TRUE(fee.isFeeAlone());
  EXPECT_EQ(t.after(fee), qty(0.999));
  EXPECT_EQ(t.net.getAverageEntryPrice(kCoin), price(100));
  EXPECT_EQ(t.changes, 2);

  // Too late: the position it is of is closed.
  t.after(fill(Side::SELL, 0.999, 100, 0));
  EXPECT_EQ(t.after(fee), Quantity{});

  EXPECT_FALSE(fill(Side::BUY, 0, 100, 0).isFeeAlone());
  EXPECT_FALSE(fill(Side::BUY, 1, 100, 0.001).isFeeAlone());
}

TEST(CoinFees, APositionThatIsSetHasThemCounted)
{
  MultiModePositionTracker net(1);
  fill(Side::BUY, 1, 100, 0.001).dispatchTo(net);
  net.setPosition(kCoin, qty(1), price(100));
  fill(Side::SELL, 1.001, 100, 0).dispatchTo(net);
  EXPECT_EQ(net.getPosition(kCoin), qty(-0.001));
}

// The size and the fee of one fill of an order.
struct Part
{
  double size;
  double fee;
};

OrderEvent part(OrderId order, Side side, const Part& p)
{
  return fill(side, p.size, 100, p.fee, kCoin, order);
}

TEST(CoinFees, TheFillsOfAnOrderLeaveWhatOneFillWould)
{
  const std::vector<std::vector<Part>> sales = {
      {{1, 0}},
      {{0.99, 0}, {0.01, 0}},
      {{0.5, 0}, {0.49, 0}, {0.01, 0}},
      {{0.01, 0}, {0.98, 0}, {0.01, 0}},
  };
  for (const double step : {0.0, 0.01})
  {
    for (const auto& sale : sales)
    {
      Trackers t;
      if (step > 0)
      {
        t.setStep(step);
      }
      t.after(part(1, Side::BUY, {1, 0.001}));
      Quantity left;
      for (const Part& p : sale)
      {
        left = t.after(part(2, Side::SELL, p));
      }
      EXPECT_EQ(left, Quantity{}) << step << ' ' << sale.size();
      // Another order is another position.
      EXPECT_EQ(t.after(part(3, Side::SELL, {0.01, 0})), qty(-0.01));
      EXPECT_EQ(t.after(part(4, Side::BUY, {1.01, 0})), qty(1));
    }
  }
}

TEST(CoinFees, AnotherOrderDoesNotGoOnFromTheRest)
{
  Trackers t;
  t.setStep(0.01);
  t.after(part(1, Side::BUY, {1, 0.001}));
  EXPECT_EQ(t.after(part(2, Side::SELL, {0.99, 0})), Quantity{});
  EXPECT_EQ(t.after(part(3, Side::SELL, {0.01, 0})), qty(-0.01));
}

TEST(CoinFees, AnOrderThatTurnsThePositionOverGoesOnFromTheRest)
{
  for (const auto& parts : std::vector<std::vector<Part>>{
           {{1.5, 0}}, {{0.99, 0}, {0.51, 0}}, {{0.99, 0}, {0.01, 0}, {0.5, 0}}})
  {
    Trackers t;
    t.setStep(0.01);
    t.after(part(1, Side::BUY, {1, 0.001}));
    Quantity left;
    for (const Part& p : parts)
    {
      left = t.after(part(2, Side::SELL, p));
    }
    EXPECT_EQ(left, qty(-0.501)) << parts.size();
    EXPECT_EQ(t.net.getAverageEntryPrice(kCoin), price(100));
  }
}

TEST(CoinFees, AFeeThatIsToldAfterTheSaleIsCounted)
{
  const OrderEvent late = part(1, Side::BUY, {0, 0.001});
  const std::vector<std::vector<OrderEvent>> stories = {
      {part(2, Side::SELL, {0.99, 0}), late},
      {part(2, Side::SELL, {0.5, 0}), late, part(2, Side::SELL, {0.49, 0})},
      {part(2, Side::SELL, {0.99, 0}), late, part(2, Side::SELL, {0.01, 0})},
      {part(2, Side::SELL, {0.5, 0}), part(2, Side::SELL, {0.5, 0}), late},
  };
  for (size_t i = 0; i < stories.size(); ++i)
  {
    Trackers t;
    t.setStep(0.01);
    t.after(part(1, Side::BUY, {1, 0}));
    Quantity left;
    for (const OrderEvent& ev : stories[i])
    {
      left = t.after(ev);
    }
    EXPECT_EQ(left, Quantity{}) << i;
    EXPECT_EQ(t.after(part(3, Side::BUY, {1, 0})), qty(1)) << i;
    // What was reduced before is another position.
    EXPECT_EQ(t.after(part(3, Side::BUY, {0, 0.995})), qty(0.005)) << i;
  }
}

TEST(CoinFees, TheLateFeeOfAnotherOrderIsNotOfTheOneThatCloses)
{
  Trackers t;
  t.after(part(1, Side::BUY, {1, 0.002}));
  t.after(part(2, Side::SELL, {0.5, 0}));
  EXPECT_EQ(t.after(part(1, Side::BUY, {0, 0.001})), qty(0.497));
  EXPECT_EQ(t.after(part(2, Side::SELL, {0.498, 0})), qty(-0.001));
}

// A rebate of every part must not keep open what one fill would have closed.
TEST(CoinFees, TheRebatesOfAnOrderThatClosesAreNoPosition)
{
  Trackers t;
  t.after(part(1, Side::BUY, {1, 0.001}));
  t.after(part(2, Side::SELL, {0.5, -0.0001}));
  EXPECT_EQ(t.after(part(2, Side::SELL, {0.499, -0.0001})), Quantity{});

  Trackers alone;
  alone.after(part(1, Side::BUY, {1, 0.001}));
  alone.after(part(2, Side::SELL, {0.5, 0}));
  alone.after(part(2, Side::SELL, {0, -0.0001}));
  EXPECT_EQ(alone.after(part(2, Side::SELL, {0.499, 0})), Quantity{});
  EXPECT_EQ(alone.after(part(2, Side::SELL, {0, -0.0001})), Quantity{});
}

// Orders of whole steps, each split at random, with its fees told with the fills
// or after them, against the same orders filled at once.
TEST(CoinFees, NoSplitOfAnOrderChangesThePosition)
{
  std::mt19937 random(7);
  const auto upTo = [&random](int most)
  { return std::uniform_int_distribution<int>(0, most)(random); };
  for (int round = 0; round < 4000; ++round)
  {
    Trackers once;
    Trackers split;
    if (round % 3 != 0)
    {
      once.setStep(0.01);
      split.setStep(0.01);
    }
    for (OrderId order = 1; order <= 8; ++order)
    {
      const Side side = upTo(1) == 0 ? Side::BUY : Side::SELL;
      int steps = 1 + upTo(20);
      // A fee of 0.0001, or a rebate, for every step.
      const int fee = upTo(3) - 1;
      const Quantity left =
          once.after(part(order, side, {steps * 0.01, steps * fee * 0.0001}));
      Quantity leftOfParts;
      while (steps > 0)
      {
        const int size = 1 + upTo(steps - 1);
        const bool isLate = upTo(1) == 0;
        steps -= size;
        leftOfParts =
            split.after(part(order, side, {size * 0.01, isLate ? 0 : size * fee * 0.0001}));
        if (isLate && fee != 0)
        {
          leftOfParts = split.after(part(order, side, {0, size * fee * 0.0001}));
        }
      }
      ASSERT_EQ(leftOfParts, left) << "round " << round << ", order " << order;
    }
  }
}

TEST(CoinFees, TheModesWithoutASingleSideLeaveThemOut)
{
  for (const auto mode : {PositionAggregationMode::PER_SIDE, PositionAggregationMode::GROUPED})
  {
    MultiModePositionTracker tracker(1, mode);
    fill(Side::BUY, 1, 100, 0.001).dispatchTo(tracker);
    EXPECT_EQ(tracker.getPosition(kCoin), qty(1));
  }
}

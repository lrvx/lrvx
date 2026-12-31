/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An order changed from a bar callback. A new order sent from there trades at
// the next open; a changed one has to meet the same market, not the close the
// strategy has just been shown.

#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/venue_stack.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/strategy/strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{

constexpr int64_t kSecondNs = 1'000'000'000;
constexpr int64_t kMinuteNs = 60 * kSecondNs;
constexpr int64_t kT0 = 1'767'225'600LL * kSecondNs;  // a minute boundary

constexpr SymbolId A = 1;
constexpr SymbolId B = 2;

struct Prices
{
  double open;
  double high;
  double low;
  double close;
};

Prices flat(double price) { return {price, price, price, price}; }

int64_t minuteNs(double n) { return kT0 + static_cast<int64_t>(n * static_cast<double>(kMinuteNs)); }

std::string minuteOf(int64_t ns) { return std::to_string((ns - kT0) / kMinuteNs); }

BacktestConfig withFees()
{
  BacktestConfig config;
  config.makerFeeRate = 0.0002;
  config.takerFeeRate = 0.0005;
  return config;
}

const char* sideName(Side side) { return side == Side::BUY ? "buy" : "sell"; }

// ===== The simulator, driven by hand the way the runner drives it =====

// Prices are written down for a buyer of order 1 and mirrored at 100 for a
// seller.
class Market : public SidedSimulator
{
 public:
  explicit Market(Side ours = Side::BUY, QueueModel queue = QueueModel::NONE)
      : SidedSimulator(ours, queue, A)
  {
  }

  void bar(double from, double to, const Prices& p, SymbolId sym = A)
  {
    const bool buys = side == Side::BUY;
    at(minuteNs(to));
    exec.onBar(sym, price(p.open), price(buys ? p.high : p.low), price(buys ? p.low : p.high),
               price(p.close), UnixNanos::fromRaw(minuteNs(from)));
  }

  // `resting` goes out with the second bar and is in the book when the third
  // one closes at 103.
  void upToTheCallback(const Order& resting)
  {
    bar(0, 1, {100.0, 101.0, 99.0, 100.0});
    inBarCallback([&]
                  { exec.submitOrder(resting); });
    bar(1, 2, {101.0, 102.0, 100.0, 101.0});
    bar(2, 3, {102.0, 103.0, 101.0, 103.0});
    take();
  }

  void changeInTheCallback(OrderId id, const Order& changed)
  {
    inBarCallback([&]
                  { exec.replaceOrder(id, changed); });
  }

  // An order of the other side.
  Order against(OrderId id, OrderType type, double qty, double limitPrice = 100.0) const
  {
    Order o = makeOrder(id, type, side == Side::BUY ? Side::SELL : Side::BUY, qty);
    if (type != OrderType::MARKET)
    {
      o.price = price(limitPrice);
    }
    return o;
  }

  Order waitingOnTrigger(OrderId id, OrderType type, double trigger, double limitPrice = 0.0) const
  {
    Order o = makeOrder(id, type, side, 1.0);
    o.triggerPrice = price(trigger);
    if (limitPrice != 0.0)
    {
      o.price = price(limitPrice);
    }
    return o;
  }

  // "4: 1@150 taker", with the minute, for every fill from number `from` on.
  Trail fillLines(size_t from = 0) const
  {
    Trail lines;
    for (size_t i = from; i < exec.fills().size(); ++i)
    {
      const Fill& f = exec.fills()[i];
      std::ostringstream out;
      out << minuteOf(f.timestampNs.raw()) << ": " << f.quantity.toDouble() << '@'
          << mirrored(f.price).toDouble() << (f.isMaker ? " maker" : " taker");
      lines.push_back(out.str());
    }
    return lines;
  }

  double feesFrom(size_t first) const
  {
    BacktestResult result(withFees());
    for (size_t i = first; i < exec.fills().size(); ++i)
    {
      result.recordFill(exec.fills()[i]);
    }
    return result.computeStats().totalFees;
  }
};

// ===== Change against cancel and new =====

enum class How
{
  Change,
  CancelAndNew,
};

using OrderOf = std::function<Order(const Market&)>;

constexpr Prices kGapUp{150.0, 155.0, 110.0, 155.0};
constexpr Prices kGapDown{90.0, 92.0, 85.0, 88.0};

// Order 1 rests from the second bar on. In the callback of the third one, which
// closed at 103, `asked` takes its place.
struct Case
{
  std::string name;
  OrderOf resting;
  OrderOf asked;
  Trail fills;
  Prices next = kGapUp;
  // What the account holds against our side before all this.
  double position = 0.0;
};

void PrintTo(const Case& c, std::ostream* out) { *out << c.name; }

OrderOf limitAt(double price, double qty = 1.0, TimeInForce tif = TimeInForce::GTC,
                OrderId id = 1)
{
  return [=](const Market& m)
  { return m.order(id, qty, price, tif); };
}

OrderOf icebergAt(double price, double qty, double visible)
{
  return [=](const Market& m)
  { return m.sliced(1, qty, visible, price); };
}

OrderOf until(double minute, const OrderOf& order)
{
  return [=](const Market& m)
  { return goodTill(order(m), minuteNs(minute)); };
}

OrderOf reducing(const OrderOf& order)
{
  return [=](const Market& m)
  {
    Order o = order(m);
    o.flags.reduceOnly = 1;
    return o;
  };
}

OrderOf makerOnly(const OrderOf& order)
{
  return [=](const Market& m)
  {
    Order o = order(m);
    o.flags.postOnly = 1;
    return o;
  };
}

OrderOf onTrigger(OrderType type, double trigger, double limitPrice = 0.0)
{
  return [=](const Market& m)
  { return m.waitingOnTrigger(1, type, trigger, limitPrice); };
}

OrderOf trailingBy(double offset)
{
  return [=](const Market& m)
  { return trailing(1, m.side, 1.0, offset); };
}

const std::vector<Case>& cases()
{
  using enum TimeInForce;
  using enum OrderType;
  static const std::vector<Case> all{
      {"limit_that_crosses_the_open", limitAt(60.0), limitAt(160.0), {"4: 1@150 taker"}},
      {"limit_reached_later_in_the_bar", limitAt(60.0), limitAt(120.0), {"4: 1@120 maker"}},
      {"limit_reached_a_bar_later", limitAt(60.0), limitAt(100.0), {"5: 1@100 maker"}},
      {"limit_that_is_never_reached", limitAt(60.0), limitAt(65.0), {}},
      {"limit_the_open_gaps_through", limitAt(60.0), limitAt(95.0), {"4: 1@90 taker"}, kGapDown},
      {"bigger_quantity", limitAt(95.0), limitAt(95.0, 3.0), {"5: 3@95 maker"}},
      {"bigger_quantity_the_open_gaps_through", limitAt(95.0), limitAt(95.0, 3.0), {"4: 3@90 taker"}, kGapDown},
      {"smaller_quantity", limitAt(95.0, 2.0), limitAt(95.0, 0.5), {"5: 0.5@95 maker"}},
      {"another_id_and_price", limitAt(60.0), limitAt(160.0, 1.0, GTC, 9), {"4: 1@150 taker"}},
      {"another_id_alone", limitAt(95.0), limitAt(95.0, 1.0, GTC, 9), {"5: 1@95 maker"}},
      {"another_price_and_quantity", limitAt(60.0), limitAt(120.0, 2.0), {"4: 2@120 maker"}},
      {"limit_to_market", limitAt(60.0), [](const Market& m)
       { return market(1, m.side, 1.0); },
       {"4: 1@150 taker"}},
      {"limit_to_stop", limitAt(60.0), onTrigger(STOP_MARKET, 152.0), {"4: 1@155 taker"}},
      {"limit_to_iceberg", limitAt(60.0), icebergAt(160.0, 3.0, 1.0), {"4: 3@150 taker"}},
      {"iceberg", icebergAt(60.0, 3.0, 1.0), icebergAt(160.0, 3.0, 1.0), {"4: 3@150 taker"}},
      {"ioc_that_crosses_the_open", limitAt(60.0), limitAt(160.0, 1.0, IOC), {"4: 1@150 taker"}},
      {"ioc_short_of_the_open", limitAt(60.0), limitAt(120.0, 1.0, IOC), {}},
      {"ioc_the_open_comes_down_to", limitAt(60.0), limitAt(102.0, 1.0, IOC), {"4: 1@90 taker"}, kGapDown},
      // A bar shows no size, so nothing fills a FOK in full.
      {"fok", limitAt(60.0), limitAt(160.0, 1.0, FOK), {}},
      {"post_only_behind_the_open", limitAt(60.0), limitAt(120.0, 1.0, POST_ONLY), {"4: 1@120 maker"}},
      {"post_only_flag_behind_the_open", limitAt(60.0), makerOnly(limitAt(120.0)), {"4: 1@120 maker"}},
      {"post_only_that_crosses_the_open", limitAt(60.0), limitAt(160.0, 1.0, POST_ONLY), {}},
      {"post_only_the_open_comes_down_to", limitAt(60.0), limitAt(102.0, 1.0, POST_ONLY), {}, kGapDown},
      {"gtd", limitAt(60.0), until(10.0, limitAt(160.0)), {"4: 1@150 taker"}},
      {"gtd_that_ends_before_its_price_comes", limitAt(60.0), until(4.5, limitAt(100.0)), {}},
      {"reduce_only", reducing(limitAt(60.0)), reducing(limitAt(160.0, 3.0)), {"4: 2@150 taker"}, kGapUp, 2.0},
      {"reduce_only_with_nothing_to_reduce", limitAt(60.0), reducing(limitAt(160.0)), {}},
      {"reduce_only_behind_the_open", reducing(limitAt(60.0)), reducing(limitAt(120.0, 3.0)), {"4: 2@120 maker"}, kGapUp, 2.0},
      {"reduce_only_behind_the_open_with_nothing_to_reduce", limitAt(60.0), reducing(limitAt(120.0)), {}},
      {"stop_before_its_trigger", onTrigger(STOP_MARKET, 180.0), onTrigger(STOP_MARKET, 145.0), {"4: 1@150 taker"}},
      {"stop_limit_before_its_trigger", onTrigger(STOP_LIMIT, 180.0, 185.0), onTrigger(STOP_LIMIT, 145.0, 160.0), {"4: 1@150 taker"}},
      {"take_profit_before_its_trigger", onTrigger(TAKE_PROFIT_MARKET, 60.0), onTrigger(TAKE_PROFIT_MARKET, 115.0), {"4: 1@115 taker"}},
      {"take_profit_limit_before_its_trigger", onTrigger(TAKE_PROFIT_LIMIT, 60.0, 65.0), onTrigger(TAKE_PROFIT_LIMIT, 115.0, 120.0), {"4: 1@115 taker"}},
      {"trailing_stop_before_its_trigger", trailingBy(90.0), trailingBy(20.0), {"4: 1@155 taker"}},
      // Triggered at prices past their limits, these two rest in the book as
      // limits by the time they are changed.
      {"stop_limit_after_its_trigger", onTrigger(STOP_LIMIT, 102.0, 60.0), limitAt(160.0), {"4: 1@150 taker"}},
      {"take_profit_limit_after_its_trigger", onTrigger(TAKE_PROFIT_LIMIT, 101.0, 60.0), limitAt(120.0), {"4: 1@120 maker"}},
  };
  return all;
}

struct Outcome
{
  Trail fills;
  // Fees and what is left of the order at the end.
  Trail rest;
};

Outcome play(const Case& c, Side side, How how, QueueModel queue = QueueModel::NONE)
{
  Market m(side, queue);
  if (c.position != 0.0)
  {
    m.at(minuteNs(0)).step(100.0);
    m.exec.submitOrder(m.against(90, OrderType::MARKET, c.position));
  }
  m.upToTheCallback(c.resting(m));
  const size_t before = m.exec.fills().size();

  Order asked = c.asked(m);
  if (how == How::Change)
  {
    m.changeInTheCallback(1, asked);
  }
  else
  {
    asked.id = 7;
    m.inBarCallback(
        [&]
        {
          m.exec.cancelOrder(1);
          m.exec.submitOrder(asked);
        });
  }
  m.bar(3, 4, c.next);
  m.bar(4, 5, {c.next.close, c.next.close, 86.0, 86.0});
  m.bar(5, 6, {86.0, 90.0, 80.0, 86.0});

  Outcome o{m.fillLines(before), {}};
  o.rest = {"fees " + std::to_string(m.feesFrom(before)),
            "left " + std::to_string(m.left(asked.id)),
            std::string("listed ") + (m.listed(asked.id) ? "yes" : "no")};
  return o;
}

struct SidedCase
{
  Case c;
  Side side;
};

void PrintTo(const SidedCase& p, std::ostream* out) { *out << p.c.name << ", " << sideName(p.side); }

std::vector<SidedCase> onBothSides(const std::vector<Case>& all)
{
  std::vector<SidedCase> sided;
  for (const Case& c : all)
  {
    for (const Side side : kBothSides)
    {
      sided.push_back({c, side});
    }
  }
  return sided;
}

std::string caseName(const testing::TestParamInfo<SidedCase>& info)
{
  return info.param.c.name + "_" + sideName(info.param.side);
}

class ReplaceFromBarCallbackCases : public testing::TestWithParam<SidedCase>
{
};

}  // namespace

TEST_P(ReplaceFromBarCallbackCases, FillsAsANewOrderSentInItsPlace)
{
  const auto& [c, side] = GetParam();
  const Outcome fresh = play(c, side, How::CancelAndNew);
  const Outcome changed = play(c, side, How::Change);
  EXPECT_EQ(fresh.fills, c.fills) << "the new order";
  EXPECT_EQ(changed.fills, c.fills) << "the changed order";
  EXPECT_EQ(changed.rest, fresh.rest);
}

TEST_P(ReplaceFromBarCallbackCases, FillsAsANewOrderUnderEveryQueueModel)
{
  const auto& [c, side] = GetParam();
  for (const QueueModel model : kModelsWithAQueue)
  {
    SCOPED_TRACE(modelName(model));
    const Outcome fresh = play(c, side, How::CancelAndNew, model);
    const Outcome changed = play(c, side, How::Change, model);
    EXPECT_EQ(changed.fills, fresh.fills);
    EXPECT_EQ(changed.rest, fresh.rest);
  }
}

INSTANTIATE_TEST_SUITE_P(Orders, ReplaceFromBarCallbackCases,
                         testing::ValuesIn(onBothSides(cases())), caseName);

// ===== Events, and what reaches a changed order while it waits =====

TEST(ReplaceFromBarCallback, ReplacedComesInTheCallbackAndTheFillAtTheOpen)
{
  for (const OrderId newId : {1, 9})
  {
    SCOPED_TRACE("new id " + std::to_string(newId));
    const std::string id = std::to_string(newId);
    Market m;
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.changeInTheCallback(1, m.order(newId, 1.0, 160.0));
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->" + id}));
    m.bar(3, 4, kGapUp);
    EXPECT_EQ(m.take(), (Trail{"FILLED " + id + " 1@150 taker"}));
  }
}

TEST(ReplaceFromBarCallback, AChangeThatRestsSaysNothingAtTheOpen)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 70.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
  m.bar(3, 4, kGapUp);
  EXPECT_EQ(m.take(), Trail{});
  EXPECT_DOUBLE_EQ(m.left(1), 1.0);
}

TEST(ReplaceFromBarCallback, WithReplaceLatencyTheAckComesWithTheNextBar)
{
  Market m;
  m.exec.setReplaceAckLatency(kSecondNs, 0);
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACE_SUBMITTED 1->1"}));
  m.bar(3, 4, kGapUp);
  EXPECT_EQ(m.take(),
            (Trail{"REPLACE_ACCEPTED 1->1", "REPLACED 1->1", "FILLED 1 1@150 taker"}));
}

// The last price of A is the close the strategy was shown.
TEST(ReplaceFromBarCallback, AnAckAtABarOfAnotherSymbolMeetsNoOldPrice)
{
  Market m;
  m.exec.setReplaceAckLatency(kSecondNs, 0);
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACE_SUBMITTED 1->1"}));
  m.bar(3, 4, flat(50.0), B);
  EXPECT_EQ(m.take(), (Trail{"REPLACE_ACCEPTED 1->1", "REPLACED 1->1"}));
  m.bar(4, 5, kGapUp);
  EXPECT_EQ(m.take(), (Trail{"FILLED 1 1@150 taker"}));
}

TEST(ReplaceFromBarCallback, OnlyABarOfItsSymbolLetsAChangedOrderOut)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
  m.bar(3, 4, flat(50.0), B);
  EXPECT_EQ(m.take(), Trail{});
  m.bar(4, 5, kGapUp);
  EXPECT_EQ(m.take(), (Trail{"FILLED 1 1@150 taker"}));
}

TEST(ReplaceFromBarCallback, ACancelTakesAChangedOrderAtOnce)
{
  for (const bool all : {false, true})
  {
    for (const bool inside : {true, false})
    {
      SCOPED_TRACE(std::string(all ? "cancel all" : "cancel") +
                   (inside ? ", in the callback" : ", after it"));
      Market m;
      const auto cancel = [&]
      { all ? m.exec.cancelAllOrders(A) : m.exec.cancelOrder(1); };
      m.upToTheCallback(m.order(1, 1.0, 60.0));
      m.inBarCallback(
          [&]
          {
            m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
            if (inside)
            {
              cancel();
            }
          });
      if (!inside)
      {
        cancel();
      }
      EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "CANCELED 1"}));
      m.bar(3, 4, kGapUp);
      m.bar(4, 5, flat(155.0));
      EXPECT_EQ(m.take(), Trail{});
      EXPECT_FALSE(m.listed(1));
    }
  }
}

TEST(ReplaceFromBarCallback, AChangeAfterACancelIsRefused)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.inBarCallback(
      [&]
      {
        m.exec.cancelOrder(1);
        m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
      });
  EXPECT_EQ(m.take(), (Trail{"CANCELED 1", "REPLACE_REJECTED 1 unknown_order"}));
  m.bar(3, 4, kGapUp);
  EXPECT_EQ(m.take(), Trail{});
}

TEST(ReplaceFromBarCallback, TheLastOfTwoChangesCounts)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.inBarCallback(
      [&]
      {
        m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
        m.exec.replaceOrder(1, m.order(9, 2.0, 120.0));
      });
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "REPLACED 1->9"}));
  m.bar(3, 4, kGapUp);
  EXPECT_EQ(m.take(), (Trail{"FILLED 9 2@120 maker"}));
}

// The second change has the price of the first and a smaller quantity.
TEST(ReplaceFromBarCallback, ASmallerWaitingOrderStillWaits)
{
  for (const OrderId newId : {1, 9})
  {
    SCOPED_TRACE("new id " + std::to_string(newId));
    const std::string id = std::to_string(newId);
    Market m;
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.inBarCallback(
        [&]
        {
          m.exec.replaceOrder(1, m.order(1, 2.0, 160.0));
          m.exec.replaceOrder(1, m.order(newId, 0.5, 160.0));
        });
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "REPLACED 1->" + id}));
    m.bar(3, 4, kGapUp);
    EXPECT_EQ(m.take(), (Trail{"FILLED " + id + " 0.5@150 taker"}));
  }
}

// The bar opened at 150 a minute before the second change, so only its close
// is newer than that.
TEST(ReplaceFromBarCallback, AWaitingOrderChangedInsideTheNextBarMeetsItsClose)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  m.at(minuteNs(4)).exec.replaceOrder(1, m.order(1, 2.0, 170.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "REPLACED 1->1"}));
  m.bar(3, 5, {150.0, 155.0, 110.0, 140.0});
  EXPECT_EQ(m.take(), (Trail{"FILLED 1 2@140 taker"}));
}

TEST(ReplaceFromBarCallback, AChangedOrderExpiresWhileItWaits)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, goodTill(m.order(1, 1.0, 160.0), minuteNs(4)));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
  m.bar(3, 5, flat(50.0), B);
  EXPECT_EQ(m.take(), (Trail{"EXPIRED 1"}));
  m.bar(5, 6, kGapUp);
  EXPECT_EQ(m.take(), Trail{});
}

// The deadline is the end of the bar that lets the order out, so its open still
// counts. A bar of B that ends at the same moment comes first.
TEST(ReplaceFromBarCallback, AChangedOrderWithADeadlineAtTheEndOfTheNextBarMeetsThatBar)
{
  const auto fills = [](How how, double price, bool afterABarOfB)
  {
    Market m;
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.inBarCallback(
        [&]
        {
          const OrderId id = how == How::Change ? 1 : 7;
          const Order asked = goodTill(m.order(id, 1.0, price), minuteNs(4));
          if (how == How::Change)
          {
            m.exec.replaceOrder(1, asked);
          }
          else
          {
            m.exec.cancelOrder(1);
            m.exec.submitOrder(asked);
          }
        });
    if (afterABarOfB)
    {
      m.bar(3, 4, flat(50.0), B);
    }
    m.bar(3, 4, kGapUp);
    m.bar(4, 5, flat(50.0));
    return m.fillLines();
  };
  for (const bool afterABarOfB : {false, true})
  {
    SCOPED_TRACE(afterABarOfB ? "after a bar of B" : "one symbol");
    EXPECT_EQ(fills(How::Change, 160.0, afterABarOfB), (Trail{"4: 1@150 taker"}));
    for (const double price : {160.0, 120.0, 100.0})
    {
      EXPECT_EQ(fills(How::Change, price, afterABarOfB),
                fills(How::CancelAndNew, price, afterABarOfB))
          << "changed against cancel and new, at " << price;
    }
  }
}

TEST(ReplaceFromBarCallback, AChangedOrderWithADeadlineInsideTheNextBarExpires)
{
  for (const double price : {160.0, 120.0})
  {
    SCOPED_TRACE("changed to " + std::to_string(price));
    Market m;
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.changeInTheCallback(1, goodTill(m.order(1, 1.0, price), minuteNs(3.5)));
    m.bar(3, 4, kGapUp);
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "EXPIRED 1"}));
    m.bar(4, 5, flat(50.0));
    EXPECT_EQ(m.take(), Trail{});
  }
}

// The fill of order 2 at the open changes order 1, which has not come out yet.
TEST(ReplaceFromBarCallback, AWaitingOrderGivenAPastDeadlineAtTheOpenExpires)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.on("FILLED 2 1@150 taker", [&]
       { m.exec.replaceOrder(1, goodTill(m.order(1, 1.0, 120.0), minuteNs(3.5))); });
  m.inBarCallback(
      [&]
      {
        m.exec.submitOrder(market(2, Side::BUY, 1.0));
        m.exec.replaceOrder(1, m.order(1, 1.0, 100.0));
      });
  m.take();
  m.bar(3, 4, kGapUp);
  EXPECT_EQ(without(m.take(), {"SUBMITTED", "ACCEPTED"}),
            (Trail{"FILLED 2 1@150 taker", "REPLACED 1->1", "EXPIRED 1"}));
}

TEST(ReplaceFromBarCallback, AnOutageThatCancelsTakesAChangedOrder)
{
  Market m;
  m.exec.setVenueAvailability(&m.venue);
  m.venue.scheduleOutage(minuteNs(3.25), kSecondNs, OnOutage::CANCEL_ALL);
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
  m.bar(3, 4, flat(50.0), B);
  EXPECT_EQ(m.take(), (Trail{"CANCELED 1"}));
  m.bar(4, 5, kGapUp);
  EXPECT_EQ(m.take(), Trail{});
}

// The bar that ends at minute 3 is lost in the outage; A was at 101 before it.
TEST(ReplaceFromBarCallback, AChangeBufferedInAnOutageMeetsTheNextOpen)
{
  for (const bool otherSymbolFirst : {false, true})
  {
    SCOPED_TRACE(otherSymbolFirst ? "a bar of the other symbol first" : "a bar of the symbol first");
    Market m;
    m.exec.setVenueAvailability(&m.venue);
    m.venue.scheduleOutage(minuteNs(2.5), kMinuteNs, OnOutage::HOLD);
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
    EXPECT_EQ(m.take(), Trail{});
    if (otherSymbolFirst)
    {
      m.bar(3.5, 4, flat(50.0), B);
      EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
      m.bar(4, 5, kGapUp);
      EXPECT_EQ(m.take(), (Trail{"FILLED 1 1@150 taker"}));
      continue;
    }
    m.bar(3.5, 4, kGapUp);
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "FILLED 1 1@150 taker"}));
  }
}

TEST(ReplaceFromBarCallback, WithoutAnotherBarAChangedOrderNeitherFillsNorCancels)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
  EXPECT_TRUE(m.exec.fills().empty());
  // It is at the venue, unlike an order that was never sent.
  EXPECT_EQ(m.exec.heldOrderCount(), 0u);
  m.inBarCallback([&]
                  { m.exec.submitOrder(m.order(2, 1.0, 60.0)); });
  EXPECT_EQ(m.exec.heldOrderCount(), 1u);
}

TEST(ReplaceFromBarCallback, ResetForgetsAChangedOrder)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  m.exec.reset();
  m.take();
  EXPECT_FALSE(m.listed(1));
  m.bar(3, 4, kGapUp);
  m.bar(4, 5, kGapUp);
  EXPECT_EQ(m.take(), Trail{});
  EXPECT_TRUE(m.exec.fills().empty());
  m.exec.submitOrder(m.order(1, 1.0, 60.0));
  EXPECT_EQ(m.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
}

TEST(ReplaceFromBarCallback, ABarWithoutATimeLetsAChangedOrderOutAtItsOpen)
{
  for (const bool timed : {true, false})
  {
    SCOPED_TRACE(timed ? "the clock moves" : "the clock stands at zero");
    Simulator sim;
    const auto bar = [&](int64_t minute, double price)
    {
      if (timed)
      {
        sim.at(minuteNs(static_cast<double>(minute)));
      }
      sim.flatBar(price);
    };
    bar(1, 100.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 50.0));
    bar(2, 103.0);
    sim.take();
    sim.inBarCallback([&]
                      { sim.exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 200.0)); });
    EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->1"}));
    bar(3, 150.0);
    EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@150 taker"}));
  }
}

// ===== What is changed at once =====

TEST(ReplaceFromBarCallback, AChangeThatKeepsThePlaceIsAppliedAtOnce)
{
  for (const OrderId newId : {1, 9})
  {
    SCOPED_TRACE("new id " + std::to_string(newId));
    const std::string id = std::to_string(newId);
    Market m;
    m.upToTheCallback(m.order(1, 2.0, 95.0));
    m.changeInTheCallback(1, m.order(newId, 0.5, 95.0));
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->" + id}));
    EXPECT_DOUBLE_EQ(m.left(newId), 0.5);
    // A new order at 95 would trade at the open.
    m.bar(3, 4, kGapDown);
    EXPECT_EQ(m.take(), (Trail{"FILLED " + id + " 0.5@95 maker"}));
  }
}

TEST(ReplaceFromBarCallback, OnlyASmallerOrderStaysInFrontOfTheOneBehindIt)
{
  const auto fillsAfter = [](double quantity)
  {
    Market m;
    m.bar(0, 1, flat(100.0));
    m.exec.submitOrder(m.order(1, 2.0, 95.0));
    m.exec.submitOrder(m.order(2, 1.0, 95.0));
    m.changeInTheCallback(1, m.order(1, quantity, 95.0));
    m.take();
    m.bar(1, 2, {100.0, 101.0, 90.0, 100.0});
    return m.take();
  };
  EXPECT_EQ(fillsAfter(1.0), (Trail{"FILLED 1 1@95 maker", "FILLED 2 1@95 maker"}));
  EXPECT_EQ(fillsAfter(3.0), (Trail{"FILLED 2 1@95 maker", "FILLED 1 3@95 maker"}));
}

// Five lots stand in front of the order and three of them trade before the
// change.
TEST(ReplaceFromBarCallback, ASmallerOrderKeepsWhatItWaitedForInTheQueue)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(sideName(side));
    Market m(side, QueueModel::FULL);
    m.at(minuteNs(1)).levels({{99.0, 5.0}}, {{101.0, 5.0}});
    m.rest(m.order(1, 2.0, 99.0));
    m.at(minuteNs(2)).print(99.0, 3.0);
    m.changeInTheCallback(1, m.order(1, 1.0, 99.0));
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
    m.at(minuteNs(3)).print(99.0, 2.0);
    EXPECT_EQ(m.take(), Trail{});
    m.at(minuteNs(4)).print(99.0, 1.0);
    EXPECT_EQ(m.take(), (Trail{"FILLED 1 1@99 maker"}));
  }
}

TEST(ReplaceFromBarCallback, AnOrderThatWaitsOnItsTriggerIsChangedAtOnce)
{
  for (const OrderKind& kind : workingOrderKinds())
  {
    if (!kind.isConditional)
    {
      continue;
    }
    SCOPED_TRACE(kind.name);
    Simulator sim;
    sim.at(1).flatBar(100.0);
    sim.exec.submitOrder(kind.make(1));
    sim.take();
    Order changed = kind.make(1);
    changed.quantity = Quantity::fromDouble(3.0);
    changed.triggerPrice = Price::fromDouble(
        kind.make(1).type == OrderType::TRAILING_STOP ? 85.0 : kind.make(1).triggerPrice.toDouble() + 1.0);
    sim.at(2);
    sim.inBarCallback(
        [&]
        {
          sim.exec.replaceOrder(1, changed);
          ASSERT_EQ(sim.exec.conditionalOrders().size(), 1u);
          EXPECT_EQ(sim.exec.conditionalOrders()[0].quantity, changed.quantity);
          EXPECT_EQ(sim.exec.conditionalOrders()[0].triggerPrice, changed.triggerPrice);
        });
    EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->1"}));
    EXPECT_TRUE(sim.exec.fills().empty());
  }
}

TEST(ReplaceFromBarCallback, OutsideTheCallbackAChangeIsAppliedAtOnce)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(sideName(side));
    Market m(side);
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "FILLED 1 1@103 taker"}));
  }
}

// ===== Refusals at the open =====

TEST(ReplaceFromBarCallback, WhatTheOpenRefusesEndsLikeAChangeOutsideTheCallback)
{
  struct Refused
  {
    const char* name;
    double price;
    TimeInForce tif;
    bool reduces = false;
  };
  for (const Refused& r : {Refused{"post only", 160.0, TimeInForce::POST_ONLY},
                           Refused{"ioc", 90.0, TimeInForce::IOC},
                           Refused{"fok", 160.0, TimeInForce::FOK},
                           Refused{"fok behind the market", 90.0, TimeInForce::FOK},
                           Refused{"nothing to reduce", 90.0, TimeInForce::GTC, true}})
  {
    SCOPED_TRACE(r.name);
    const auto asked = [&](const Market& on)
    { return (r.reduces ? reducing(limitAt(r.price)) : limitAt(r.price, 1.0, r.tif))(on); };
    Market outside;
    outside.upToTheCallback(outside.order(1, 1.0, 60.0));
    outside.exec.replaceOrder(1, asked(outside));
    EXPECT_EQ(outside.take(), (Trail{"REPLACED 1->1", "CANCELED 1"}));

    Market m;
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.changeInTheCallback(1, asked(m));
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
    m.bar(3, 4, kGapUp);
    EXPECT_EQ(m.take(), (Trail{"CANCELED 1"}));
    EXPECT_FALSE(m.listed(1));
  }
}

// ===== Several orders =====

TEST(ReplaceFromBarCallback, NewAndChangedOrdersGoOutInTheOrderTheyWereAskedFor)
{
  Market m;
  m.bar(0, 1, flat(100.0));
  m.exec.submitOrder(m.order(1, 1.0, 60.0));
  m.exec.submitOrder(m.order(2, 1.0, 61.0));
  m.take();
  m.inBarCallback(
      [&]
      {
        m.exec.submitOrder(market(3, Side::BUY, 1.0));
        m.exec.replaceOrder(2, m.order(2, 1.0, 160.0));
        m.exec.submitOrder(market(4, Side::BUY, 1.0));
        m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
      });
  EXPECT_EQ(m.take(), (Trail{"REPLACED 2->2", "REPLACED 1->1"}));
  m.bar(1, 2, flat(150.0));
  EXPECT_EQ(without(m.take(), {"SUBMITTED", "ACCEPTED"}),
            (Trail{"FILLED 3 1@150 taker", "FILLED 2 1@150 taker", "FILLED 4 1@150 taker",
                   "FILLED 1 1@150 taker"}));
}

TEST(ReplaceFromBarCallback, AnOrderChangedToAMarketOrderTradesInItsTurn)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.inBarCallback(
      [&]
      {
        m.exec.replaceOrder(1, market(1, Side::BUY, 1.0));
        m.exec.submitOrder(market(2, Side::BUY, 1.0));
      });
  m.take();
  m.bar(3, 4, kGapUp);
  EXPECT_EQ(without(m.take(), {"SUBMITTED", "ACCEPTED"}),
            (Trail{"FILLED 1 1@150 taker", "FILLED 2 1@150 taker"}));
}

// Both rest at 120, and the one asked for first is in front.
TEST(ReplaceFromBarCallback, NewAndChangedOrdersRestInTheOrderTheyWereAskedFor)
{
  for (const bool newFirst : {true, false})
  {
    SCOPED_TRACE(newFirst ? "new first" : "changed first");
    Market m;
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.inBarCallback(
        [&]
        {
          if (newFirst)
          {
            m.exec.submitOrder(m.order(2, 1.0, 120.0));
          }
          m.exec.replaceOrder(1, m.order(1, 1.0, 120.0));
          if (!newFirst)
          {
            m.exec.submitOrder(m.order(2, 1.0, 120.0));
          }
        });
    m.take();
    m.bar(3, 4, kGapUp);
    const std::string sent = "FILLED 2 1@120 maker";
    const std::string changed = "FILLED 1 1@120 maker";
    EXPECT_EQ(without(m.take(), {"SUBMITTED", "ACCEPTED"}),
              (newFirst ? Trail{sent, changed} : Trail{changed, sent}));
  }
}

// It rests from the open at 100 on. The next book shows five lots at its price.
TEST(ReplaceFromBarCallback, AChangedOrderThatRestsJoinsTheQueue)
{
  for (const Side side : kBothSides)
  {
    for (const How how : {How::Change, How::CancelAndNew})
    {
      SCOPED_TRACE(std::string(sideName(side)) + (how == How::Change ? ", changed" : ", new"));
      Market m(side, QueueModel::FULL);
      m.upToTheCallback(m.order(1, 1.0, 60.0));
      m.inBarCallback(
          [&]
          {
            if (how == How::Change)
            {
              m.exec.replaceOrder(1, m.order(1, 1.0, 95.0));
              return;
            }
            m.exec.cancelOrder(1);
            m.exec.submitOrder(m.order(7, 1.0, 95.0));
          });
      m.bar(3, 4, {100.0, 101.0, 99.0, 100.0});
      m.at(minuteNs(5)).levels({{95.0, 5.0}}, {{97.0, 5.0}});
      m.at(minuteNs(6)).print(95.0, 5.0);
      EXPECT_EQ(m.fillLines(), Trail{});
      m.at(minuteNs(7)).print(95.0, 1.0);
      EXPECT_EQ(m.fillLines(), (Trail{"7: 1@95 maker"}));
    }
  }
}

// The market order has taken what the book shows at 101. The next book shows
// the same five lots, and the changed order at 102 does not get them again.
TEST(ReplaceFromBarCallback, AChangedOrderDoesNotTradeWithWhatWasTakenBefore)
{
  for (const How how : {How::Change, How::CancelAndNew})
  {
    SCOPED_TRACE(how == How::Change ? "changed" : "new");
    Market m;
    m.at(minuteNs(1)).levels({{99.0, 5.0}}, {{101.0, 5.0}, {105.0, 5.0}});
    m.exec.submitOrder(m.order(1, 1.0, 60.0));
    m.inBarCallback(
        [&]
        {
          if (how == How::Change)
          {
            m.exec.replaceOrder(1, m.order(1, 1.0, 102.0));
            return;
          }
          m.exec.cancelOrder(1);
          m.exec.submitOrder(m.order(7, 1.0, 102.0));
        });
    m.exec.submitOrder(market(2, Side::BUY, 5.0));
    m.exec.releaseHeldOrders(A);
    m.at(minuteNs(2)).levels({{99.0, 5.0}}, {{101.0, 5.0}, {105.0, 5.0}});
    EXPECT_EQ(m.fillLines(), (Trail{"1: 5@101 taker"}));
  }
}

// The change to id 9 waits for the end of the fill, and the new order 9 for the
// change. Both are answered before the call is over.
TEST(ReplaceFromBarCallback, WhatIsAskedOnAFillOfAChangedOrderIsAnsweredAtOnce)
{
  Market m;
  m.at(minuteNs(1)).levels({{99.0, 5.0}}, {{101.0, 5.0}});
  m.exec.submitOrder(m.order(1, 8.0, 60.0));
  m.on("PARTIALLY_FILLED 1 5@101 taker", [&]
       {
         m.exec.replaceOrder(1, m.order(9, 3.0, 80.0));
         m.exec.submitOrder(m.order(9, 1.0, 90.0)); });
  m.changeInTheCallback(1, m.order(1, 8.0, 102.0, TimeInForce::IOC));
  m.take();
  m.exec.releaseHeldOrders(A);
  EXPECT_EQ(m.take(), (Trail{"PARTIALLY_FILLED 1 5@101 taker", "CANCELED 1",
                             "REPLACE_REJECTED 1 unknown_order", "SUBMITTED 9", "ACCEPTED 9"}));
}

// Order 3 is changed before it is sent, and keeps the place it was asked in.
TEST(ReplaceFromBarCallback, ANewOrderChangedInTheSameCallbackKeepsItsPlace)
{
  for (const OrderId id : {OrderId{3}, OrderId{9}})
  {
    for (const bool newFirst : {true, false})
    {
      SCOPED_TRACE("id " + std::to_string(id) + (newFirst ? ", sent first" : ", sent second"));
      Market m;
      m.upToTheCallback(m.order(1, 1.0, 60.0));
      m.inBarCallback(
          [&]
          {
            if (newFirst)
            {
              m.exec.submitOrder(m.order(3, 1.0, 155.0));
            }
            m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
            if (!newFirst)
            {
              m.exec.submitOrder(m.order(3, 1.0, 155.0));
            }
            m.exec.replaceOrder(3, m.order(id, 2.0, 158.0));
          });
      m.bar(3, 4, kGapUp);
      const std::string sent = "FILLED " + std::to_string(id) + " 2@150 taker";
      const std::string changed = "FILLED 1 1@150 taker";
      Trail fills = m.take();
      std::erase_if(fills, [](const std::string& line)
                    { return !line.starts_with("FILLED"); });
      EXPECT_EQ(fills, (newFirst ? Trail{sent, changed} : Trail{changed, sent}));
    }
  }
}

// The new order goes out first. The changed one would cross it and still waits.
TEST(ReplaceFromBarCallback, SelfTradePreventionDoesNotSeeAWaitingOrder)
{
  for (const STPMode mode : {STPMode::CancelNewest, STPMode::CancelOldest, STPMode::CancelBoth,
                             STPMode::Decrement})
  {
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)) + ", " + sideName(side));
      Market m(side);
      m.exec.setSTPMode(mode);
      m.upToTheCallback(m.order(1, 1.0, 60.0));
      m.inBarCallback(
          [&]
          {
            m.exec.submitOrder(m.against(2, OrderType::LIMIT, 1.0));
            m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
          });
      EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
      m.bar(3, 4, kGapUp);
      EXPECT_EQ(m.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@150 taker",
                                 "FILLED 1 1@150 taker"}));
    }
  }
}

TEST(ReplaceFromBarCallback, SelfTradePreventionDoesNotSeeAWaitingOrderBetweenBars)
{
  Market m;
  m.exec.setSTPMode(STPMode::CancelNewest);
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  m.exec.submitOrder(m.against(2, OrderType::LIMIT, 1.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1", "SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@103 taker"}));
  m.bar(3, 4, kGapUp);
  EXPECT_EQ(m.take(), (Trail{"FILLED 1 1@150 taker"}));
}

// The changed order goes out first and rests at 120, where the new one would
// trade with it.
TEST(ReplaceFromBarCallback, SelfTradePreventionSeesAChangedOrderThatIsOut)
{
  const auto fills = [](How how, STPMode mode, Side side)
  {
    Market m(side);
    m.exec.setSTPMode(mode);
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.inBarCallback(
        [&]
        {
          if (how == How::Change)
          {
            m.exec.replaceOrder(1, m.order(1, 1.0, 120.0));
          }
          else
          {
            m.exec.cancelOrder(1);
            m.exec.submitOrder(m.order(7, 1.0, 120.0));
          }
          m.exec.submitOrder(m.against(2, OrderType::LIMIT, 2.0, 110.0));
        });
    m.bar(3, 4, kGapUp);
    return m.fillLines();
  };
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(sideName(side));
    EXPECT_EQ(fills(How::Change, STPMode::CancelNewest, side), (Trail{"4: 1@120 maker"}));
    EXPECT_EQ(fills(How::Change, STPMode::CancelOldest, side), (Trail{"4: 2@150 taker"}));
    EXPECT_EQ(fills(How::Change, STPMode::CancelBoth, side), Trail{});
    for (const STPMode mode : {STPMode::CancelNewest, STPMode::CancelOldest, STPMode::CancelBoth,
                               STPMode::Decrement})
    {
      EXPECT_EQ(fills(How::Change, mode, side), fills(How::CancelAndNew, mode, side))
          << "mode " << static_cast<int>(mode) << ": changed against cancel and new";
    }
  }
}

TEST(ReplaceFromBarCallback, AFillOfAChangedOcoLegEndsTheOtherOnce)
{
  Market m;
  m.bar(0, 1, flat(100.0));
  m.exec.submitOCO({.order1 = limit(1, Side::BUY, 1.0, 60.0), .order2 = limit(2, Side::SELL, 1.0, 190.0)});
  m.take();
  m.changeInTheCallback(1, m.order(1, 1.0, 160.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
  m.bar(1, 2, kGapUp);
  EXPECT_EQ(m.take(), (Trail{"FILLED 1 1@150 taker", "CANCELED 2"}));
  m.bar(2, 3, flat(195.0));
  EXPECT_EQ(m.take(), Trail{});
}

TEST(ReplaceFromBarCallback, AFillOfTheOtherOcoLegEndsAWaitingOneOnce)
{
  Market m;
  m.bar(0, 1, flat(100.0));
  m.exec.submitOCO({.order1 = limit(1, Side::BUY, 1.0, 60.0), .order2 = limit(2, Side::SELL, 1.0, 105.0)});
  m.take();
  m.changeInTheCallback(1, m.order(9, 1.0, 160.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->9"}));
  m.trade(106.0, 5.0, Side::BUY);
  EXPECT_EQ(m.take(), (Trail{"FILLED 2 1@105 maker", "CANCELED 9"}));
  m.bar(1, 2, kGapUp);
  EXPECT_EQ(m.take(), Trail{});
}

// The change of order 1 comes with a bar of the other symbol. In its callback
// the other leg trades at once.
TEST(ReplaceFromBarCallback, ALegWhosePairFillsAsItIsChangedEndsAtOnce)
{
  Market m;
  m.bar(0, 1, flat(100.0));
  m.exec.submitOCO({.order1 = limit(1, Side::BUY, 1.0, 60.0), .order2 = limit(2, Side::SELL, 1.0, 190.0)});
  m.exec.setReplaceAckLatency(kSecondNs, 0);
  m.changeInTheCallback(1, m.order(9, 1.0, 95.0));
  m.on("REPLACED 1->9", [&]
       {
         m.exec.setReplaceAckLatency(0, 0);
         m.exec.replaceOrder(2, limit(2, Side::SELL, 1.0, 90.0)); });
  m.take();
  m.bar(1, 2, flat(50.0), B);
  EXPECT_EQ(m.take(), (Trail{"REPLACE_ACCEPTED 1->9", "REPLACED 1->9", "REPLACED 2->2",
                             "FILLED 2 1@100 taker", "CANCELED 9"}));
  EXPECT_FALSE(m.listed(9));
  m.bar(2, 3, kGapDown);
  EXPECT_EQ(m.take(), Trail{});
}

TEST(ReplaceFromBarCallback, AFillOfAChangedBracketLegEndsTheOtherOnce)
{
  Market m;
  m.bar(0, 1, flat(100.0));
  m.exec.submitBracket(bracket(1, 100.0, 190.0, 50.0));
  m.bar(1, 2, {100.0, 103.0, 100.0, 103.0});
  ASSERT_EQ(m.left(4), 1.0) << "the take profit rests";
  m.take();
  m.changeInTheCallback(4, limit(4, Side::SELL, 1.0, 101.0));
  EXPECT_EQ(m.take(), (Trail{"REPLACED 4->4"}));
  m.bar(2, 3, kGapUp);
  EXPECT_EQ(m.take(), (Trail{"FILLED 4 1@150 taker", "CANCELED 5"}));
  m.bar(3, 4, flat(40.0));
  EXPECT_EQ(m.take(), Trail{});
}

// Order 2 is of the other symbol, whose bar comes first.
TEST(ReplaceFromBarCallback, AWaitingOrderChangedFromAnOrderEventStillWaits)
{
  Market m;
  m.upToTheCallback(m.order(1, 1.0, 60.0));
  Order other = market(2, Side::BUY, 1.0);
  other.symbol = B;
  m.on("FILLED 2 1@50 taker", [&]
       { m.exec.replaceOrder(1, m.order(1, 2.0, 170.0)); });
  m.inBarCallback(
      [&]
      {
        m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
        m.exec.submitOrder(other);
      });
  EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
  m.bar(3, 4, flat(50.0), B);
  EXPECT_EQ(m.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@50 taker", "REPLACED 1->1"}));
  m.bar(4, 5, kGapUp);
  EXPECT_EQ(m.take(), (Trail{"FILLED 1 2@150 taker"}));
}

// The change waits for the next bar once its REPLACED has been told, and the
// callback of that event can do anything to the order.
TEST(ReplaceFromBarCallback, TheCallbackOfAChangeMayEndOrChangeTheOrderAgain)
{
  struct Case
  {
    const char* name;
    std::function<void(Market&)> action;
    Trail inTheCallback;
    Trail atTheOpen;
  };
  const std::vector<Case> cases = {
      {"cancel", [](Market& m)
       { m.exec.cancelOrder(9); },
       {"REPLACED 1->9", "CANCELED 9"},
       {}},
      {"cancel all", [](Market& m)
       { m.exec.cancelAllOrders(A); },
       {"REPLACED 1->9", "CANCELED 9"},
       {}},
      {"another id", [](Market& m)
       { m.exec.replaceOrder(9, m.order(7, 2.0, 170.0)); },
       {"REPLACED 1->9", "REPLACED 9->7"},
       {"FILLED 7 2@150 taker"}},
      {"the first id again", [](Market& m)
       { m.exec.replaceOrder(9, m.order(1, 2.0, 170.0)); },
       {"REPLACED 1->9", "REPLACED 9->1"},
       {"FILLED 1 2@150 taker"}},
      {"a new order under its id", [](Market& m)
       { m.exec.submitOrder(m.order(9, 2.0, 170.0)); },
       {"REPLACED 1->9", "REJECTED 9 duplicate_order_id"},
       {"FILLED 9 1@150 taker"}},
      {"reset", [](Market& m)
       { m.exec.reset(); },
       {"REPLACED 1->9"},
       {}},
      // The new run is in no bar callback, so its order goes out at once.
      {"reset and a new order under its id", [](Market& m)
       { m.exec.reset(); m.exec.submitOrder(m.order(9, 2.0, 170.0)); },
       {"REPLACED 1->9", "SUBMITTED 9", "ACCEPTED 9"},
       {"FILLED 9 2@170 maker"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Market m;
    m.upToTheCallback(m.order(1, 1.0, 60.0));
    m.on("REPLACED 1->9", [&]
         { c.action(m); });
    m.changeInTheCallback(1, m.order(9, 1.0, 160.0));
    EXPECT_EQ(m.take(), c.inTheCallback);
    m.bar(3, 4, kGapUp);
    EXPECT_EQ(m.take(), c.atTheOpen);
    m.bar(4, 5, kGapUp);
    EXPECT_EQ(m.take(), Trail{});
  }
}

// Order 3 is the first out at the open. New and changed orders are still to go
// when the callback of its fill does something to one of them.
TEST(ReplaceFromBarCallback, TheCallbackOfAFillAtTheOpenMayEndOrChangeWhatStillWaits)
{
  struct Case
  {
    const char* name;
    std::function<void(Market&)> action;
    Trail rest;
  };
  const std::vector<Case> cases = {
      {"nothing", [](Market&) {}, {"FILLED 1 1@150 taker", "FILLED 4 1@150 taker", "FILLED 2 1@150 taker"}},
      {"cancel the new one", [](Market& m)
       { m.exec.cancelOrder(4); },
       {"CANCELED 4", "FILLED 1 1@150 taker", "FILLED 2 1@150 taker"}},
      {"another id for the new one", [](Market& m)
       { m.exec.replaceOrder(4, market(8, Side::BUY, 2.0)); },
       {"REPLACED 4->8", "FILLED 1 1@150 taker", "FILLED 8 2@150 taker", "FILLED 2 1@150 taker"}},
      {"cancel a changed one", [](Market& m)
       { m.exec.cancelOrder(1); },
       {"CANCELED 1", "FILLED 4 1@150 taker", "FILLED 2 1@150 taker"}},
      // Asked for anew, so after the others.
      {"another id for a changed one", [](Market& m)
       { m.exec.replaceOrder(1, m.order(8, 2.0, 170.0)); },
       {"REPLACED 1->8", "FILLED 4 1@150 taker", "FILLED 2 1@150 taker", "FILLED 8 2@150 taker"}},
      {"cancel all", [](Market& m)
       { m.exec.cancelAllOrders(A); },
       {"CANCELED 4", "CANCELED 1", "CANCELED 2"}},
      {"reset", [](Market& m)
       { m.exec.reset(); },
       {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Market m;
    m.bar(0, 1, flat(100.0));
    m.exec.submitOrder(m.order(1, 1.0, 60.0));
    m.exec.submitOrder(m.order(2, 1.0, 61.0));
    m.take();
    m.inBarCallback(
        [&]
        {
          m.exec.submitOrder(market(3, Side::BUY, 1.0));
          m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
          m.exec.submitOrder(market(4, Side::BUY, 1.0));
          m.exec.replaceOrder(2, m.order(2, 1.0, 160.0));
        });
    m.take();
    m.on("FILLED 3 1@150 taker", [&]
         { c.action(m); });
    m.bar(1, 2, flat(150.0));
    Trail expected = c.rest;
    expected.insert(expected.begin(), "FILLED 3 1@150 taker");
    EXPECT_EQ(without(m.take(), {"SUBMITTED", "ACCEPTED"}), expected);
    m.bar(2, 3, flat(150.0));
    EXPECT_EQ(m.take(), Trail{});
  }
}

// ===== Runs over bars =====

namespace
{

BarEvent bar(SymbolId sym, int from, int to, const Prices& p)
{
  BarEvent ev{};
  ev.symbol = sym;
  ev.barType = BarType::Time;
  ev.bar.open = Price::fromDouble(p.open);
  ev.bar.high = Price::fromDouble(p.high);
  ev.bar.low = Price::fromDouble(p.low);
  ev.bar.close = Price::fromDouble(p.close);
  ev.bar.volume = Volume::fromDouble(1000.0);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{minuteNs(from)}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{minuteNs(to)}};
  return ev;
}

std::string spanOf(const BarEvent& ev)
{
  return std::string(ev.symbol == A ? "A " : "B ") +
         minuteOf(ev.bar.startTime.time_since_epoch().count()) + "-" +
         minuteOf(ev.bar.endTime.time_since_epoch().count());
}

const SymbolRegistry& registry()
{
  static const SymbolRegistry* const reg = []
  {
    auto* r = new SymbolRegistry();
    for (const char* name : {"AAA", "BBB"})
    {
      SymbolInfo info;
      info.exchange = "test";
      info.symbol = name;
      info.type = InstrumentType::Spot;
      info.tickSize = Price::fromDouble(0.01);
      r->registerSymbol(info);
    }
    return r;
  }();
  return *reg;
}

// Sends orders and numbers them from 1 in every run.
class Bot : public Strategy
{
 public:
  Bot() : Strategy(1, {A, B}, registry()) {}

  std::function<void(Bot&, const BarEvent&)> onBarHook;

  void start() override { _sentBefore = _sent; }

  OrderId market(SymbolId sym, Side side, double qty = 1.0)
  {
    ++_sent;
    return side == Side::BUY ? emitMarketBuy(sym, Quantity::fromDouble(qty))
                             : emitMarketSell(sym, Quantity::fromDouble(qty));
  }
  OrderId limit(SymbolId sym, Side side, double price, double qty = 1.0)
  {
    ++_sent;
    return side == Side::BUY
               ? emitLimitBuy(sym, Price::fromDouble(price), Quantity::fromDouble(qty))
               : emitLimitSell(sym, Price::fromDouble(price), Quantity::fromDouble(qty));
  }
  // Order `id` at another price and quantity. The new id is the old one after a
  // change.
  OrderId move(How how, OrderId id, SymbolId sym, Side side, double price, double qty = 1.0)
  {
    if (how == How::Change)
    {
      emitModify(id, Price::fromDouble(price), Quantity::fromDouble(qty));
      return id;
    }
    emitCancel(id);
    return limit(sym, side, price, qty);
  }

  OrderId numberOf(OrderId id) const { return (id & 0xffff'ffffULL) - _sentBefore; }

 protected:
  void onSymbolBar(SymbolContext&, const BarEvent& ev) override { onBarHook(*this, ev); }

 private:
  uint64_t _sent{0};
  uint64_t _sentBefore{0};
};

// A runner with one strategy, and the order events of the last run as lines
// with the minute of the simulated clock: "4: FILLED 1 1@150 taker".
class Rig
{
 public:
  using Action = std::function<void(Bot&)>;

  explicit Rig(VenueStack* stack = nullptr) : runner(withFees()), _listener(*this)
  {
    bot.onBarHook = [this](Bot& b, const BarEvent& ev)
    {
      if (onBar)
      {
        onBar(b, ev);
      }
      if (const auto it = _actions.find(spanOf(ev)); it != _actions.end())
      {
        it->second(b);
      }
    };
    runner.setStrategy(&bot);
    runner.addExecutionListener(&_listener);
    if (stack != nullptr)
    {
      runner.setVenueStack(stack);
    }
  }

  // What the strategy does in the callback of a bar: on("A 0-1", ...), and in
  // an order event: onOrder("FILLED 1 1@95 maker", ...).
  void on(const std::string& span, Action action) { _actions[span] = std::move(action); }
  void onOrder(const std::string& event, Action action)
  {
    _orderActions[event] = std::move(action);
  }

  Trail play(const std::function<BacktestResult(BacktestRunner&)>& how)
  {
    _log.clear();
    stats = how(runner).computeStats();
    return _log;
  }
  Trail run(const std::vector<BarEvent>& bars)
  {
    return play([&](BacktestRunner& r)
                { return r.runBars(bars); });
  }
  static Trail fillsOf(Trail lines)
  {
    std::erase_if(lines, [](const std::string& line)
                  { return line.find("FILLED") == std::string::npos; });
    return lines;
  }

  BacktestRunner runner;
  Bot bot;
  BacktestStats stats{};
  std::function<void(Bot&, const BarEvent&)> onBar;
  std::function<void(const OrderEvent&)> onFill;

 private:
  struct Listener : IOrderExecutionListener
  {
    explicit Listener(Rig& r) : IOrderExecutionListener(2), rig(r) {}
    void onOrderEvent(const OrderEvent& ev) override { rig.heard(ev); }
    Rig& rig;
  };

  void heard(OrderEvent ev)
  {
    if (ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED ||
        ev.status == OrderEventStatus::MARKET_POSITION_CHANGED)
    {
      return;
    }
    if (ev.status == OrderEventStatus::FILLED && onFill)
    {
      onFill(ev);
    }
    ev.order.id = bot.numberOf(ev.order.id);
    ev.newOrder.id = bot.numberOf(ev.newOrder.id);
    const std::string event = describe(ev);
    _log.push_back(minuteOf(runner.clock().nowNs().raw()) + ": " + event);
    if (const auto it = _orderActions.find(event); it != _orderActions.end())
    {
      it->second(bot);
    }
  }

  Listener _listener;
  std::map<std::string, Action> _actions;
  std::map<std::string, Action> _orderActions;
  Trail _log;
};

// Bars of A: the third closes at 103 and the fourth opens at 150.
std::vector<BarEvent> barsOfA()
{
  return {bar(A, 0, 1, {100.0, 101.0, 99.0, 101.0}), bar(A, 1, 2, {101.0, 102.0, 100.0, 102.0}),
          bar(A, 2, 3, {102.0, 103.0, 101.0, 103.0}), bar(A, 3, 4, {150.0, 152.0, 149.0, 151.0}),
          bar(A, 4, 5, {151.0, 153.0, 150.0, 152.0})};
}

}  // namespace

TEST(ReplaceFromBarCallbackRuns, AChangedBuyLimitTradesAtTheNextOpen)
{
  Rig rig;
  OrderId id{};
  rig.on("A 0-1", [&](Bot& b)
         { id = b.limit(A, Side::BUY, 50.0); });
  rig.on("A 2-3", [&](Bot& b)
         { b.move(How::Change, id, A, Side::BUY, 200.0); });
  EXPECT_EQ(rig.run(barsOfA()), (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "3: REPLACED 1->1",
                                       "4: FILLED 1 1@150 taker"}));
  EXPECT_NEAR(rig.stats.totalFees, 150.0 * 0.0005, 1e-9);
}

TEST(ReplaceFromBarCallbackRuns, AChangedSellLimitTradesAtTheNextOpen)
{
  Rig rig;
  OrderId id{};
  rig.on("A 0-1", [&](Bot& b)
         { id = b.limit(A, Side::SELL, 300.0); });
  rig.on("A 2-3", [&](Bot& b)
         { b.move(How::Change, id, A, Side::SELL, 20.0); });
  std::vector<BarEvent> bars = barsOfA();
  bars[3] = bar(A, 3, 4, {70.0, 72.0, 69.0, 71.0});
  EXPECT_EQ(rig.run(bars), (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "3: REPLACED 1->1",
                                  "4: FILLED 1 1@70 taker"}));
  EXPECT_NEAR(rig.stats.totalFees, 70.0 * 0.0005, 1e-9);
}

TEST(ReplaceFromBarCallbackRuns, AChangedLimitInsideTheNextBarTradesAtItsPrice)
{
  Rig rig;
  OrderId id{};
  rig.on("A 0-1", [&](Bot& b)
         { id = b.limit(A, Side::BUY, 50.0); });
  rig.on("A 2-3", [&](Bot& b)
         { b.move(How::Change, id, A, Side::BUY, 149.5); });
  EXPECT_EQ(Rig::fillsOf(rig.run(barsOfA())), (Trail{"4: FILLED 1 1@149.5 maker"}));
  EXPECT_NEAR(rig.stats.totalFees, 149.5 * 0.0002, 1e-9);
}

TEST(ReplaceFromBarCallbackRuns, AChangedAndANewOrderTradeAtTheSameOpen)
{
  Rig rig;
  OrderId id{};
  rig.on("A 0-1", [&](Bot& b)
         { id = b.limit(A, Side::BUY, 50.0); });
  rig.on("A 2-3", [&](Bot& b)
         {
           b.limit(A, Side::BUY, 200.0);
           b.move(How::Change, id, A, Side::BUY, 200.0); });
  EXPECT_EQ(Rig::fillsOf(rig.run(barsOfA())),
            (Trail{"4: FILLED 2 1@150 taker", "4: FILLED 1 1@150 taker"}));
}

TEST(ReplaceFromBarCallbackRuns, AChangeOnTheLastBarNeverFills)
{
  Rig rig;
  OrderId id{};
  rig.on("A 0-1", [&](Bot& b)
         { id = b.limit(A, Side::BUY, 50.0); });
  rig.on("A 2-3", [&](Bot& b)
         { b.move(How::Change, id, A, Side::BUY, 200.0); });
  std::vector<BarEvent> bars = barsOfA();
  bars.resize(3);
  const Trail expected{"2: SUBMITTED 1", "2: ACCEPTED 1", "3: REPLACED 1->1"};
  // The second run starts without the order of the first.
  for (int run = 0; run < 2; ++run)
  {
    EXPECT_EQ(rig.run(bars), expected);
    EXPECT_EQ(rig.runner.executor().heldOrderCount(), 0u);
    EXPECT_TRUE(rig.runner.executor().fills().empty());
  }
}

// The bar of B from minute 2 to 6 is over only after A's callbacks.
TEST(ReplaceFromBarCallbackRuns, AChangeInsideALongerBarOfItsSymbolWaitsForItsClose)
{
  const std::vector<BarEvent> bars{
      bar(A, 0, 1, flat(50.0)), bar(B, 0, 1, flat(100.0)), bar(A, 1, 2, flat(50.0)),
      bar(B, 1, 2, flat(100.0)), bar(A, 2, 3, flat(50.0)), bar(B, 2, 6, {110.0, 130.0, 90.0, 116.0})};
  for (const auto& [span, fill] : {std::pair{"A 1-2", "6: FILLED 1 2@110 taker"},
                                   std::pair{"A 2-3", "6: FILLED 1 2@116 taker"}})
  {
    SCOPED_TRACE(std::string("changed on ") + span);
    Rig rig;
    OrderId id{};
    rig.on("A 0-1", [&](Bot& b)
           { id = b.limit(B, Side::BUY, 50.0); });
    rig.on(span, [&](Bot& b)
           { b.move(How::Change, id, B, Side::BUY, 200.0, 2.0); });
    EXPECT_EQ(Rig::fillsOf(rig.run(bars)), Trail{fill});
  }
}

// The ack of the change comes with a bar of B, and A opens at 150 after it.
TEST(ReplaceFromBarCallbackRuns, AnAckAtABarOfAnotherSymbolDoesNotFillAtAnOldClose)
{
  std::vector<BarEvent> bars = barsOfA();
  bars.resize(3);
  bars.push_back(bar(B, 3, 4, flat(50.0)));
  bars.push_back(bar(A, 4, 5, {150.0, 152.0, 149.0, 151.0}));
  Rig rig;
  rig.runner.executor().setReplaceAckLatency(kSecondNs, 0);
  OrderId id{};
  rig.on("A 0-1", [&](Bot& b)
         { id = b.limit(A, Side::BUY, 50.0); });
  rig.on("A 2-3", [&](Bot& b)
         { b.move(How::Change, id, A, Side::BUY, 200.0); });
  EXPECT_EQ(rig.run(bars),
            (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "3: REPLACE_SUBMITTED 1->1",
                   "4: REPLACE_ACCEPTED 1->1", "4: REPLACED 1->1", "5: FILLED 1 1@150 taker"}));
}

// Order 1 fills at 95 on the way of the fourth bar, whose low is 90. The
// strategy answers the fill from outside a bar callback.
TEST(ReplaceFromBarCallbackRuns, AChangeOnAFillInsideTheBarIsAppliedAtOnce)
{
  std::vector<BarEvent> bars = barsOfA();
  bars[3] = bar(A, 3, 4, {100.0, 104.0, 90.0, 102.0});
  Rig rig;
  OrderId second{};
  rig.on("A 0-1", [&](Bot& b)
         {
           b.limit(A, Side::BUY, 95.0);
           second = b.limit(A, Side::BUY, 50.0); });
  rig.onOrder("FILLED 1 1@95 maker", [&](Bot& b)
              { b.move(How::Change, second, A, Side::BUY, 200.0); });
  EXPECT_EQ(rig.run(bars), (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "2: SUBMITTED 2",
                                  "2: ACCEPTED 2", "4: FILLED 1 1@95 maker", "4: REPLACED 2->2",
                                  "4: FILLED 2 1@90 taker"}));
}

// Order 2 was changed in a callback and waits for the close of the bar it was
// in. The fill of order 1 inside that bar changes it once more.
TEST(ReplaceFromBarCallbackRuns, AWaitingOrderChangedOnAFillInsideTheBarGoesOutAtItsClose)
{
  Rig rig;
  OrderId second{};
  rig.on("A 0-1", [&](Bot& b)
         {
           b.limit(B, Side::BUY, 95.0);
           second = b.limit(B, Side::BUY, 50.0); });
  rig.on("A 2-3", [&](Bot& b)
         { b.move(How::Change, second, B, Side::BUY, 200.0); });
  rig.onOrder("FILLED 1 1@95 maker", [&](Bot& b)
              { b.move(How::Change, second, B, Side::BUY, 201.0, 3.0); });
  EXPECT_EQ(rig.run({bar(A, 0, 1, flat(50.0)), bar(B, 1, 2, flat(120.0)), bar(A, 2, 3, flat(50.0)),
                     bar(B, 2, 6, {110.0, 130.0, 90.0, 116.0}), bar(B, 6, 7, flat(130.0))}),
            (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "2: SUBMITTED 2", "2: ACCEPTED 2",
                   "3: REPLACED 2->2", "6: FILLED 1 1@95 maker", "6: REPLACED 2->2",
                   "6: FILLED 2 3@116 taker"}));
}

// The bar of B is walked price by price for the account, which could not stand
// a fill of the order that waits for the close.
TEST(ReplaceFromBarCallbackRuns, AnAccountDoesNotFillAWaitingOrderOnTheWay)
{
  VenueStack stack = VenueStack::binance_um_futures(7, 60.0);
  Rig rig(&stack);
  OrderId id{};
  rig.on("A 0-1", [&](Bot& b)
         {
           b.market(B, Side::BUY);
           id = b.limit(B, Side::BUY, 50.0); });
  rig.on("A 2-3", [&](Bot& b)
         { b.move(How::Change, id, B, Side::BUY, 95.0, 200.0); });
  EXPECT_EQ(Rig::fillsOf(rig.run({bar(A, 0, 1, flat(50.0)), bar(B, 0, 1, flat(100.0)),
                                  bar(B, 1, 2, flat(100.0)), bar(A, 2, 3, flat(50.0)),
                                  bar(B, 2, 6, {110.0, 130.0, 90.0, 116.0})})),
            (Trail{"2: FILLED 1 1@100 taker"}));
}

TEST(ReplaceFromBarCallbackRuns, TheAccountOfAVenueStackHasTheSameBooks)
{
  struct Books
  {
    Trail fills;
    double entry;
    double equity;
    double fees;
  };
  const auto booksOf = [](How how, double price)
  {
    VenueStack stack = VenueStack::binance_um_futures(7, 10000.0);
    Rig rig(&stack);
    OrderId id{};
    rig.on("A 0-1", [&](Bot& b)
           { id = b.limit(A, Side::BUY, 50.0); });
    rig.on("A 2-3", [&](Bot& b)
           { b.move(how, id, A, Side::BUY, price); });
    rig.run(barsOfA());
    Books books{{}, 0.0, stack.account().equity().toDouble(), rig.stats.totalFees};
    for (const Fill& f : stack.executor().fills())
    {
      books.fills.push_back(std::to_string(f.price.toDouble()) + (f.isMaker ? " maker" : " taker"));
    }
    for (const LeveragedPosition& p : stack.account().positions())
    {
      books.entry = p.entryPrice.toDouble();
    }
    return books;
  };
  EXPECT_DOUBLE_EQ(booksOf(How::Change, 200.0).entry, 150.0);
  EXPECT_DOUBLE_EQ(booksOf(How::Change, 149.5).entry, 149.5);
  for (const double price : {200.0, 149.5, 60.0})
  {
    SCOPED_TRACE("changed to " + std::to_string(price));
    const Books changed = booksOf(How::Change, price);
    const Books fresh = booksOf(How::CancelAndNew, price);
    EXPECT_EQ(changed.fills, fresh.fills);
    EXPECT_DOUBLE_EQ(changed.entry, fresh.entry);
    EXPECT_DOUBLE_EQ(changed.equity, fresh.equity);
    EXPECT_DOUBLE_EQ(changed.fees, fresh.fees);
  }
}

namespace
{

// A bar a minute of A and one every three minutes of B, with gaps between them.
std::vector<BarEvent> randomBars(uint32_t seed)
{
  std::mt19937 rng(seed);
  const auto step = [&]
  { return static_cast<double>(static_cast<int>(rng() % 81) - 40) / 4.0; };
  const auto next = [&](double& last)
  {
    Prices p{};
    p.open = std::max(20.0, last + step());
    p.close = std::max(20.0, p.open + step());
    p.high = std::max(p.open, p.close) + static_cast<double>(rng() % 9) / 4.0;
    p.low = std::min(p.open, p.close) - static_cast<double>(rng() % 9) / 4.0;
    last = p.close;
    return p;
  };
  std::vector<BarEvent> bars;
  double lastA = 100.0;
  double lastB = 100.0;
  for (int minute = 0; minute < 60; ++minute)
  {
    bars.push_back(bar(A, minute, minute + 1, next(lastA)));
    if (minute % 3 == 2)
    {
      bars.push_back(bar(B, minute - 2, minute + 1, next(lastB)));
    }
  }
  return bars;
}

// The fills of a strategy that sends limits and moves them to other prices in
// its bar callbacks, by the number of the order and not by its id.
Trail randomFills(const std::vector<BarEvent>& bars, uint32_t seed, How how)
{
  struct Working
  {
    OrderId id;
    SymbolId sym;
    Side side;
    double price;
    bool live;
  };
  std::vector<Working> orders;
  Trail fills;
  Rig rig;
  uint32_t callbacks = 0;
  rig.onFill = [&](const OrderEvent& ev)
  {
    const auto it = std::ranges::find(orders, ev.order.id, &Working::id);
    ASSERT_NE(it, orders.end());
    it->live = false;
    // "FILLED <id> 1@150 taker" without the id.
    const std::string event = describe(ev);
    fills.push_back(minuteOf(rig.runner.clock().nowNs().raw()) + ": order " +
                    std::to_string(it - orders.begin()) + event.substr(event.find(' ', 7)));
  };
  rig.onBar = [&](Bot& b, const BarEvent& ev)
  {
    // The same draws in both runs, whatever happened to the orders.
    std::mt19937 rng(seed * 1000 + ++callbacks);
    const auto near = [&](double price)
    { return std::max(5.0, price + static_cast<double>(static_cast<int>(rng() % 161) - 80) / 4.0); };
    const double close = ev.bar.close.toDouble();
    for (Working& w : orders)
    {
      const bool moves = rng() % 3 == 0;
      const double price = near(w.price);
      const double qty = 1.0 + static_cast<double>(rng() % 3);
      if (w.live && moves && price != w.price)
      {
        w.price = price;
        w.id = b.move(how, w.id, w.sym, w.side, price, qty);
      }
    }
    if (rng() % 2 == 0)
    {
      const SymbolId sym = rng() % 2 == 0 ? A : B;
      const Side side = rng() % 2 == 0 ? Side::BUY : Side::SELL;
      const double price = near(close);
      orders.push_back({b.limit(sym, side, price), sym, side, price, true});
    }
  };
  rig.run(bars);
  // Orders that trade at one open can trade in another order.
  std::sort(fills.begin(), fills.end());
  return fills;
}

}  // namespace

TEST(ReplaceFromBarCallbackRuns, RandomChangesFillAsCancelsAndNewOrders)
{
  size_t fills = 0;
  for (uint32_t seed = 1; seed <= 200; ++seed)
  {
    const std::vector<BarEvent> bars = randomBars(seed);
    const Trail fresh = randomFills(bars, seed, How::CancelAndNew);
    ASSERT_EQ(randomFills(bars, seed, How::Change), fresh) << "seed " << seed;
    fills += fresh.size();
  }
  EXPECT_GT(fills, 2000u);
}

// ===== Bars built from ticks =====

namespace
{

const std::vector<Case>& nextEventCases()
{
  using enum TimeInForce;
  static const std::vector<Case> all{
      {"limit_that_crosses", limitAt(60.0), limitAt(160.0), {"4: 1@150 taker"}},
      {"limit_reached_later", limitAt(60.0), limitAt(120.0), {"5: 1@120 maker"}},
      {"limit_that_is_never_reached", limitAt(60.0), limitAt(65.0), {}},
      {"limit_the_event_goes_through", limitAt(60.0), limitAt(95.0), {"4: 1@90 taker"}, kGapDown},
      {"limit_moved_out_of_the_way", limitAt(102.0), limitAt(60.0), {}, kGapDown},
      {"bigger_quantity", limitAt(60.0), limitAt(160.0, 3.0), {"4: 3@150 taker"}},
      {"another_id", limitAt(60.0), limitAt(160.0, 1.0, GTC, 9), {"4: 1@150 taker"}},
      {"iceberg", icebergAt(60.0, 3.0, 1.0), icebergAt(160.0, 3.0, 1.0), {"4: 3@150 taker"}},
      {"limit_to_market", limitAt(60.0), [](const Market& m)
       { return market(1, m.side, 1.0); },
       {"4: 1@150 taker"}},
      {"ioc_that_crosses", limitAt(60.0), limitAt(160.0, 1.0, IOC), {"4: 1@150 taker"}},
      {"ioc_short_of_the_price", limitAt(60.0), limitAt(120.0, 1.0, IOC), {}},
      {"post_only_that_rests", limitAt(60.0), limitAt(120.0, 1.0, POST_ONLY), {"5: 1@120 maker"}},
      {"post_only_that_crosses", limitAt(60.0), limitAt(160.0, 1.0, POST_ONLY), {}},
      {"gtd", limitAt(60.0), until(10.0, limitAt(160.0)), {"4: 1@150 taker"}},
  };
  return all;
}

// The market at `price`: the best offer of a book with 20 lots, or a print of
// as many.
void event(SidedSimulator& m, Feed kind, double price)
{
  switch (kind)
  {
    case Feed::Book:
      m.levels({{price - 1.0, 20.0}}, {{price, 20.0}});
      break;
    case Feed::TopOfBook:
      m.top({{price - 1.0, 20.0}}, {{price, 20.0}});
      break;
    default:
      m.print(price, 20.0);
      break;
  }
}

constexpr Feed kTickFeeds[] = {Feed::Trade, Feed::Book, Feed::TopOfBook};

// Order 1 rests in the book and the market has been at 103.
void upToTheTickCallback(Market& m, const Order& resting, Feed kind = Feed::Trade)
{
  event(m.at(minuteNs(1)), kind, 110.0);
  m.exec.submitOrder(resting);
  event(m.at(minuteNs(2)), kind, 103.0);
  m.at(minuteNs(3));
  m.take();
}

Outcome playTicks(const Case& c, Side side, How how, Feed kind, QueueModel queue)
{
  Market m(side, queue);
  upToTheTickCallback(m, c.resting(m), kind);
  Order asked = c.asked(m);
  {
    const SimulatedExecutor::NextEventScope window(m.exec);
    if (how == How::Change)
    {
      m.exec.replaceOrder(1, asked);
    }
    else
    {
      asked.id = 7;
      m.exec.cancelOrder(1);
      m.exec.submitOrder(asked);
    }
  }
  int minute = 3;
  for (const double price : {c.next.open, c.next.low, c.next.close, 86.0})
  {
    event(m.at(minuteNs(++minute)), kind, price);
  }
  Outcome o{m.fillLines(), {}};
  o.rest = {"fees " + std::to_string(m.feesFrom(0)), "left " + std::to_string(m.left(asked.id)),
            std::string("listed ") + (m.listed(asked.id) ? "yes" : "no")};
  return o;
}

class ReplaceFromTickBarCallbackCases : public testing::TestWithParam<SidedCase>
{
};

}  // namespace

TEST_P(ReplaceFromTickBarCallbackCases, FillsAsANewOrderSentInItsPlace)
{
  const auto& [c, side] = GetParam();
  EXPECT_EQ(playTicks(c, side, How::CancelAndNew, Feed::Trade, QueueModel::NONE).fills, c.fills)
      << "the new order";
  EXPECT_EQ(playTicks(c, side, How::Change, Feed::Trade, QueueModel::NONE).fills, c.fills)
      << "the changed order";
  for (const Feed kind : kTickFeeds)
  {
    for (const QueueModel model : kEveryModel)
    {
      SCOPED_TRACE(std::string(test_simulator::nameOf(kind)) + ", " + modelName(model));
      const Outcome fresh = playTicks(c, side, How::CancelAndNew, kind, model);
      const Outcome changed = playTicks(c, side, How::Change, kind, model);
      EXPECT_EQ(changed.fills, fresh.fills);
      EXPECT_EQ(changed.rest, fresh.rest);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Orders, ReplaceFromTickBarCallbackCases,
                         testing::ValuesIn(onBothSides(nextEventCases())), caseName);

TEST(ReplaceFromTickBarCallback, TheVenueTakesAChangeWithTheNextEvent)
{
  Market m;
  upToTheTickCallback(m, m.order(1, 1.0, 60.0));
  {
    const SimulatedExecutor::NextEventScope window(m.exec);
    m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
  }
  EXPECT_EQ(m.take(), (Trail{"REPLACE_SUBMITTED 1->1"}));
  ASSERT_NE(m.exec.findOrder(1), nullptr);
  EXPECT_EQ(m.exec.findOrder(1)->price, m.price(60.0)) << "the original stands";
  EXPECT_EQ(m.exec.heldOrderCount(), 0u);
  event(m.at(minuteNs(4)), Feed::Trade, 150.0);
  EXPECT_EQ(m.take(),
            (Trail{"REPLACE_ACCEPTED 1->1", "REPLACED 1->1", "FILLED 1 1@150 taker"}));
}

TEST(ReplaceFromTickBarCallback, ACancelInTheSameCallbackDropsTheChange)
{
  for (const bool all : {false, true})
  {
    SCOPED_TRACE(all ? "cancel all" : "cancel");
    Market m;
    upToTheTickCallback(m, m.order(1, 1.0, 60.0));
    {
      const SimulatedExecutor::NextEventScope window(m.exec);
      m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
      all ? m.exec.cancelAllOrders(A) : m.exec.cancelOrder(1);
    }
    EXPECT_EQ(without(m.take(), {"REPLACE_REJECTED"}),
              (Trail{"REPLACE_SUBMITTED 1->1", "CANCELED 1"}));
    event(m.at(minuteNs(4)), Feed::Trade, 150.0);
    event(m.at(minuteNs(5)), Feed::Trade, 50.0);
    EXPECT_EQ(without(m.take(), {"REPLACE_REJECTED"}), Trail{});
    EXPECT_TRUE(m.exec.fills().empty());
    EXPECT_FALSE(m.listed(1));
  }
}

// Five lots stand in front of the order and three of them trade before the
// change.
TEST(ReplaceFromTickBarCallback, ASmallerOrderKeepsItsPlaceInTheQueue)
{
  Market m(Side::BUY, QueueModel::FULL);
  m.at(minuteNs(1)).levels({{99.0, 5.0}}, {{101.0, 5.0}});
  m.rest(m.order(1, 2.0, 99.0));
  m.at(minuteNs(2)).print(99.0, 3.0);
  {
    const SimulatedExecutor::NextEventScope window(m.exec);
    m.exec.replaceOrder(1, m.order(1, 1.0, 99.0));
  }
  m.at(minuteNs(3)).print(99.0, 2.0);
  EXPECT_TRUE(m.exec.fills().empty());
  m.at(minuteNs(4)).print(99.0, 1.0);
  EXPECT_EQ(m.fillLines(), (Trail{"4: 1@99 maker"}));
}

TEST(ReplaceFromTickBarCallback, ReplaceLatencyCountsFromTheCallback)
{
  Market m;
  m.exec.setReplaceAckLatency(kMinuteNs + kSecondNs, 0);
  upToTheTickCallback(m, m.order(1, 1.0, 60.0));
  {
    const SimulatedExecutor::NextEventScope window(m.exec);
    m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
  }
  EXPECT_EQ(m.take(), (Trail{"REPLACE_SUBMITTED 1->1"}));
  event(m.at(minuteNs(4)), Feed::Trade, 150.0);
  EXPECT_EQ(m.take(), Trail{});
  event(m.at(minuteNs(5)), Feed::Trade, 140.0);
  EXPECT_EQ(m.take(),
            (Trail{"REPLACE_ACCEPTED 1->1", "REPLACED 1->1", "FILLED 1 1@140 taker"}));
}

// The change reaches the venue a second after the callback, and the book that
// stands then is the one of the callback.
TEST(ReplaceFromTickBarCallback, AChangeWithLatencyMeetsTheBookItArrivesAt)
{
  for (const How how : {How::Change, How::CancelAndNew})
  {
    SCOPED_TRACE(how == How::Change ? "changed" : "new");
    Market m;
    upToTheTickCallback(m, m.order(1, 1.0, 60.0), Feed::Book);
    m.exec.setReplaceAckLatency(kSecondNs, 0);
    m.exec.setSubmitAckLatency(kSecondNs, 0);
    {
      const SimulatedExecutor::NextEventScope window(m.exec);
      if (how == How::Change)
      {
        m.exec.replaceOrder(1, m.order(1, 1.0, 160.0));
      }
      else
      {
        m.exec.cancelOrder(1);
        m.exec.submitOrder(m.order(7, 1.0, 160.0));
      }
    }
    event(m.at(minuteNs(4)), Feed::Book, 150.0);
    EXPECT_EQ(m.fillLines(), (Trail{"4: 1@103 taker"}));
  }
}

TEST(ReplaceFromTickBarCallback, AnOrderThatWaitsOnItsTriggerIsChangedAtOnce)
{
  for (const OrderType type : {OrderType::STOP_MARKET, OrderType::TAKE_PROFIT_MARKET})
  {
    SCOPED_TRACE(type == OrderType::STOP_MARKET ? "stop" : "take profit");
    const bool stops = type == OrderType::STOP_MARKET;
    Market m;
    upToTheTickCallback(m, m.waitingOnTrigger(1, type, stops ? 180.0 : 60.0));
    {
      const SimulatedExecutor::NextEventScope window(m.exec);
      m.exec.replaceOrder(1, m.waitingOnTrigger(1, type, stops ? 145.0 : 95.0));
      ASSERT_EQ(m.exec.conditionalOrders().size(), 1u);
      EXPECT_EQ(m.exec.conditionalOrders()[0].triggerPrice, m.price(stops ? 145.0 : 95.0));
    }
    EXPECT_EQ(m.take(), (Trail{"REPLACED 1->1"}));
    event(m.at(minuteNs(4)), Feed::Trade, stops ? 150.0 : 94.0);
    EXPECT_EQ(m.fillLines(), Trail{stops ? "4: 1@150 taker" : "4: 1@95 taker"});
  }
}

namespace
{

// A tape of prints of A at the given seconds.
class TapeDir
{
 public:
  explicit TapeDir(const std::vector<std::pair<int64_t, double>>& prints)
      : _dir(std::filesystem::temp_directory_path() /
             ("lrvx_replace_from_bar_callback_" + std::to_string(std::random_device{}())))
  {
    std::filesystem::create_directories(_dir);
    replay::WriterConfig cfg;
    cfg.output_dir = _dir;
    replay::BinaryLogWriter writer(cfg);
    uint64_t id = 0;
    for (const auto& [second, price] : prints)
    {
      replay::TradeRecord r{};
      r.exchange_ts_ns = kT0 + second * kSecondNs;
      r.recv_ts_ns = r.exchange_ts_ns;
      r.price_raw = Price::fromDouble(price).raw();
      r.qty_raw = Quantity::fromDouble(10.0).raw();
      r.symbol_id = A;
      r.trade_id = ++id;
      writer.writeTrade(r);
    }
    writer.close();
  }
  ~TapeDir() { std::filesystem::remove_all(_dir); }
  TapeDir(const TapeDir&) = delete;
  TapeDir& operator=(const TapeDir&) = delete;

  const std::filesystem::path& path() const { return _dir; }

 private:
  std::filesystem::path _dir;
};

}  // namespace

// The third bar closes at 103 and the first trade after it prints 150.
TEST(ReplaceFromTickBarCallback, OnATapeAChangedLimitTradesAtTheFirstTradeAfterTheBar)
{
  const TapeDir tape({{10, 100.0}, {50, 101.0}, {70, 101.0}, {110, 102.0}, {130, 102.0}, {170, 103.0}, {190, 150.0}, {200, 110.0}, {250, 155.0}});
  const auto run = [&](How how, double price)
  {
    Rig rig;
    OrderId id{};
    rig.on("A 0-1", [&](Bot& b)
           { id = b.limit(A, Side::BUY, 50.0); });
    rig.on("A 2-3", [&](Bot& b)
           { b.move(how, id, A, Side::BUY, price); });
    return rig.play([&](BacktestRunner& r)
                    { return r.runTapeBarsOnTicks(tape.path(), std::chrono::seconds(60)); });
  };
  EXPECT_EQ(run(How::Change, 200.0),
            (Trail{"1: SUBMITTED 1", "1: ACCEPTED 1", "3: REPLACE_SUBMITTED 1->1",
                   "3: REPLACE_ACCEPTED 1->1", "3: REPLACED 1->1", "3: FILLED 1 1@150 taker"}));
  EXPECT_EQ(Rig::fillsOf(run(How::CancelAndNew, 200.0)), (Trail{"3: FILLED 2 1@150 taker"}));
  EXPECT_EQ(Rig::fillsOf(run(How::Change, 120.0)), (Trail{"3: FILLED 1 1@120 maker"}));
  EXPECT_EQ(Rig::fillsOf(run(How::CancelAndNew, 120.0)), (Trail{"3: FILLED 2 1@120 maker"}));
}

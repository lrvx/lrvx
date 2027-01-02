/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What Strategy::getOrderStatus() and getOrder() answer in a backtest.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/strategy/strategy.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

using S = OrderEventStatus;
using Statuses = std::vector<std::optional<S>>;

constexpr int64_t kStartNs = 1'700'000'000'000'000'000;
constexpr int64_t kSecondNs = 1'000'000'000;
constexpr int64_t kMinuteNs = 60 * kSecondNs;

TimePoint at(int64_t second)
{
  return fromUnixNs(kStartNs + second * kSecondNs);
}

Price px(double v)
{
  return Price::fromDouble(v);
}

Quantity qty(double v)
{
  return Quantity::fromDouble(v);
}

// A book with one lot bid at 99, then one sale a second.
class Tape : public replay::IMultiSegmentReader
{
 public:
  Tape(SymbolId symbol, const std::vector<std::pair<double, double>>& priceAndQty)
  {
    replay::ReplayEvent book{};
    book.type = replay::EventType::BookSnapshot;
    book.timestamp_ns = kStartNs;
    book.book_header.exchange_ts_ns = kStartNs;
    book.book_header.recv_ts_ns = kStartNs;
    book.book_header.symbol_id = symbol;
    book.book_header.bid_count = 1;
    book.book_header.ask_count = 1;
    book.bids = {replay::BookLevel{px(99.0).raw(), qty(1.0).raw()}};
    book.asks = {replay::BookLevel{px(101.0).raw(), qty(5.0).raw()}};
    _events.push_back(book);

    int64_t second = 0;
    for (const auto& [price, quantity] : priceAndQty)
    {
      replay::ReplayEvent ev{};
      ev.type = replay::EventType::Trade;
      ev.timestamp_ns = kStartNs + second++ * kSecondNs;
      ev.trade.exchange_ts_ns = ev.timestamp_ns;
      ev.trade.recv_ts_ns = ev.timestamp_ns;
      ev.trade.symbol_id = symbol;
      ev.trade.side = 1;
      ev.trade.price_raw = px(price).raw();
      ev.trade.qty_raw = qty(quantity).raw();
      _events.push_back(ev);
    }
  }

  uint64_t forEach(EventCallback callback) override
  {
    return forEachFrom(INT64_MIN, std::move(callback));
  }
  uint64_t forEachFrom(int64_t fromNs, EventCallback callback) override
  {
    uint64_t count = 0;
    for (const auto& ev : _events)
    {
      if (ev.timestamp_ns < fromNs)
      {
        continue;
      }
      if (!callback(ev))
      {
        break;
      }
      ++count;
    }
    return count;
  }
  const std::vector<replay::SegmentInfo>& segments() const override { return _segments; }
  uint64_t totalEvents() const override { return _events.size(); }

 private:
  std::vector<replay::ReplayEvent> _events;
  std::vector<replay::SegmentInfo> _segments;
};

BarEvent flatBar(SymbolId symbol, int64_t index)
{
  BarEvent ev{};
  ev.symbol = symbol;
  ev.barType = BarType::Time;
  ev.barTypeParam = static_cast<uint64_t>(kMinuteNs);
  ev.bar.open = ev.bar.high = ev.bar.low = ev.bar.close = px(100.0);
  ev.bar.volume = Volume::fromDouble(10.0);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{kStartNs + index * kMinuteNs}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{kStartNs + (index + 1) * kMinuteNs}};
  return ev;
}

// What a hook got and what the queries said inside it.
struct Heard
{
  OrderEvent event;
  std::optional<OrderState> state;
  std::optional<S> status;
};

// Runs `steps[n]` on the n-th trade or bar of a run, counted from 1.
class ScriptedStrategy : public Strategy
{
 public:
  ScriptedStrategy(SymbolId symbol, const SymbolRegistry& registry)
      : Strategy(1, std::vector<SymbolId>{symbol}, registry)
  {
  }

  using Strategy::emitCancel;
  using Strategy::emitLimitBuy;
  using Strategy::emitMarketBuy;
  using Strategy::emitModify;
  using Strategy::emitStopMarket;
  using Strategy::getOrder;
  using Strategy::getOrderStatus;

  void start() override { _seen = 0; }
  void stop() override {}

  std::map<int, std::function<void()>> steps;
  std::vector<Heard> heard;

  Statuses heardStatuses() const
  {
    Statuses out;
    for (const Heard& h : heard)
    {
      out.push_back(h.status);
    }
    return out;
  }

 protected:
  void onSymbolTrade(SymbolContext&, const TradeEvent&) override { step(); }
  void onSymbolBar(SymbolContext&, const BarEvent&) override { step(); }
  void onSymbolFill(SymbolContext&, const OrderEvent& ev) override { hear(ev); }
  void onSymbolOrderUpdate(SymbolContext&, const OrderEvent& ev) override { hear(ev); }

 private:
  void step()
  {
    if (const auto it = steps.find(++_seen); it != steps.end())
    {
      it->second();
    }
  }
  void hear(const OrderEvent& ev)
  {
    heard.push_back({ev, getOrder(ev.order.id), getOrderStatus(ev.order.id)});
  }

  int _seen{0};
};

class BacktestOrderStatus : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    SymbolInfo info;
    info.exchange = "test";
    info.symbol = "BTCUSDT";
    info.type = InstrumentType::Spot;
    info.tickSize = px(0.5);
    symbol = registry.registerSymbol(info);
    strategy.emplace(symbol, registry);
  }

  void attachTo(BacktestRunner& runner)
  {
    runner.setSymbolRegistry(&registry);
    runner.setStrategy(&*strategy);
  }

  // A resting order fills by the size of the trades at its price.
  static BacktestConfig withQueue()
  {
    BacktestConfig config;
    config.queueModel = QueueModel::TOB;
    config.queueDepth = 1;
    return config;
  }

  SymbolRegistry registry;
  SymbolId symbol{};
  std::optional<ScriptedStrategy> strategy;
  OrderId order{0};
};

}  // namespace

TEST_F(BacktestOrderStatus, HooksAndTheRunAfterThemReadTheStatusTheEventsLeft)
{
  strategy->steps[1] = [&]
  {
    order = strategy->emitLimitBuy(symbol, px(99.0), qty(3.0));
    EXPECT_EQ(strategy->getOrderStatus(order), S::ACCEPTED);
  };
  strategy->steps[5] = [&]
  { EXPECT_EQ(strategy->getOrderStatus(order), S::FILLED); };
  BacktestRunner runner(withQueue());
  attachTo(runner);
  Tape tape(symbol, {{100, 1}, {99, 2}, {99, 1.5}, {99, 5}, {100, 1}});

  runner.run(tape);

  EXPECT_EQ(strategy->heardStatuses(), (Statuses{S::SUBMITTED, S::ACCEPTED, S::PARTIALLY_FILLED,
                                                 S::PARTIALLY_FILLED, S::FILLED}));
  const std::vector<double> filled{0.0, 0.0, 1.0, 2.5, 3.0};
  const std::vector<int64_t> seconds{0, 0, 1, 2, 3};
  ASSERT_EQ(strategy->heard.size(), filled.size());
  for (size_t i = 0; i < filled.size(); ++i)
  {
    SCOPED_TRACE(i);
    const Heard& h = strategy->heard[i];
    ASSERT_TRUE(h.state.has_value());
    EXPECT_EQ(h.status, h.event.status);
    EXPECT_EQ(h.state->status, h.event.status);
    EXPECT_EQ(h.state->filled, qty(filled[i]));
    EXPECT_EQ(h.state->createdAt, at(0));
    EXPECT_EQ(h.state->lastUpdate, at(seconds[i]));
  }

  const auto after = strategy->getOrder(order);
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->status, S::FILLED);
  EXPECT_EQ(after->filled, qty(3.0));
  EXPECT_EQ(after->localOrder.price, px(99.0));
  EXPECT_EQ(after->lastUpdate, at(3));
  EXPECT_EQ(strategy->getOrderStatus(order + 1), std::nullopt);
}

TEST_F(BacktestOrderStatus, ModifiedOrderKeepsItsStatusAndShowsTheNewPrice)
{
  OrderId untouched = 0;
  strategy->steps[1] = [&]
  {
    order = strategy->emitLimitBuy(symbol, px(99.0), qty(3.0));
    untouched = strategy->emitLimitBuy(symbol, px(90.0), qty(1.0));
    strategy->emitModify(untouched, px(91.0), qty(2.0));
    EXPECT_EQ(strategy->getOrderStatus(untouched), S::ACCEPTED);
    EXPECT_EQ(strategy->getOrder(untouched)->localOrder.price, px(91.0));
    EXPECT_EQ(strategy->getOrder(untouched)->localOrder.quantity, qty(2.0));
  };
  strategy->steps[3] = [&]
  {
    ASSERT_EQ(strategy->getOrderStatus(order), S::PARTIALLY_FILLED);
    strategy->emitModify(order, px(99.5), qty(4.0));
    EXPECT_EQ(strategy->getOrderStatus(order), S::PARTIALLY_FILLED);
    EXPECT_EQ(strategy->getOrder(order)->localOrder.price, px(99.5));
    // Four lots are left to fill, and none of them has filled yet.
    EXPECT_EQ(strategy->getOrder(order)->localOrder.quantity, qty(4.0));
    EXPECT_EQ(strategy->getOrder(order)->filled, qty(0.0));
    EXPECT_EQ(strategy->getOrder(order)->createdAt, at(0));
    EXPECT_EQ(strategy->getOrder(order)->lastUpdate, at(2));

    // Off the tick: refused, and the order works on.
    strategy->emitModify(order, px(99.7), qty(4.0));
    EXPECT_EQ(strategy->heard.back().event.status, S::REPLACE_REJECTED);
    EXPECT_EQ(strategy->heard.back().status, S::PARTIALLY_FILLED);
    EXPECT_EQ(strategy->getOrder(order)->localOrder.price, px(99.5));
  };
  strategy->steps[5] = [&]
  {
    EXPECT_EQ(strategy->getOrder(order)->filled, qty(1.5));
    strategy->emitCancel(order);
    EXPECT_EQ(strategy->getOrderStatus(order), S::CANCELED);
    EXPECT_EQ(strategy->heard.back().status, S::CANCELED);
  };
  BacktestRunner runner(withQueue());
  attachTo(runner);
  Tape tape(symbol, {{100, 1}, {99, 2}, {100, 1}, {99.5, 1.5}, {100, 1}, {97, 10}});

  runner.run(tape);

  EXPECT_EQ(strategy->getOrderStatus(order), S::CANCELED);
  EXPECT_EQ(strategy->getOrder(order)->filled, qty(1.5));
  EXPECT_EQ(strategy->getOrder(order)->lastUpdate, at(4));
  EXPECT_EQ(strategy->getOrderStatus(untouched), S::ACCEPTED);
}

TEST_F(BacktestOrderStatus, RefusedOrderIsRejected)
{
  strategy->steps[1] = [&]
  { order = strategy->emitLimitBuy(symbol, px(99.3), qty(1.0)); };
  BacktestRunner runner;
  attachTo(runner);
  Tape tape(symbol, {{100, 1}, {100, 1}});

  runner.run(tape);

  EXPECT_EQ(strategy->heardStatuses(), (Statuses{S::REJECTED}));
  EXPECT_EQ(strategy->getOrderStatus(order), S::REJECTED);
  EXPECT_EQ(strategy->getOrder(order)->filled, qty(0.0));
}

// The one refused is a second order that came under the id of the first.
TEST_F(BacktestOrderStatus, RefusalOfASecondOrderUnderTheIdLeavesTheFirst)
{
  BacktestRunner runner;
  attachTo(runner);
  strategy->steps[1] = [&]
  { order = strategy->emitLimitBuy(symbol, px(99.0), qty(1.0)); };
  strategy->steps[2] = [&]
  {
    Order second;
    second.id = order;
    second.symbol = symbol;
    second.side = Side::BUY;
    second.type = OrderType::LIMIT;
    second.price = px(98.0);
    second.quantity = qty(2.0);
    runner.executor().submitOrder(second);
  };
  strategy->steps[3] = [&]
  {
    EXPECT_EQ(strategy->getOrderStatus(order), S::ACCEPTED);
    EXPECT_EQ(strategy->getOrder(order)->localOrder.price, px(99.0));
  };
  Tape tape(symbol, {{100, 1}, {100, 1}, {100, 1}, {98.5, 5}, {100, 1}});

  runner.run(tape);

  ASSERT_EQ(strategy->heard.size(), 4u);
  EXPECT_EQ(strategy->heard[2].event.status, S::REJECTED);
  EXPECT_EQ(strategy->heard[2].event.rejectReason, "duplicate_order_id");
  EXPECT_EQ(strategy->heardStatuses(),
            (Statuses{S::SUBMITTED, S::ACCEPTED, S::ACCEPTED, S::FILLED}));
  EXPECT_EQ(strategy->getOrder(order)->filled, qty(1.0));
}

TEST_F(BacktestOrderStatus, CancelThatComesAfterTheFillLeavesTheOrderFilled)
{
  strategy->steps[1] = [&]
  { order = strategy->emitLimitBuy(symbol, px(99.0), qty(1.0)); };
  strategy->steps[2] = [&]
  {
    strategy->emitCancel(order);
    EXPECT_EQ(strategy->getOrderStatus(order), S::PENDING_CANCEL);
  };
  BacktestConfig config;
  config.cancelAckLatencyNs = 5 * kSecondNs / 2;
  BacktestRunner runner(config);
  attachTo(runner);
  Tape tape(symbol, {{100, 1}, {100, 1}, {98, 5}, {100, 1}, {100, 1}, {100, 1}});

  runner.run(tape);

  ASSERT_EQ(strategy->heard.size(), 5u);
  EXPECT_EQ(strategy->heard.back().event.status, S::REJECTED);
  EXPECT_EQ(strategy->heard.back().event.rejectReason, "late_cancel_after_fill");
  EXPECT_EQ(strategy->heardStatuses(),
            (Statuses{S::SUBMITTED, S::ACCEPTED, S::PENDING_CANCEL, S::FILLED, S::FILLED}));
  EXPECT_EQ(strategy->getOrderStatus(order), S::FILLED);
  EXPECT_EQ(strategy->getOrder(order)->lastUpdate, at(2));
}

TEST_F(BacktestOrderStatus, StopGoesThroughItsTrigger)
{
  strategy->steps[1] = [&]
  { order = strategy->emitStopMarket(symbol, Side::BUY, px(105.0), qty(1.0)); };
  strategy->steps[2] = [&]
  { EXPECT_EQ(strategy->getOrderStatus(order), S::PENDING_TRIGGER); };
  BacktestRunner runner;
  attachTo(runner);
  Tape tape(symbol, {{100, 1}, {101, 1}, {106, 1}, {106, 1}});

  runner.run(tape);

  EXPECT_EQ(strategy->heardStatuses(), (Statuses{S::SUBMITTED, S::ACCEPTED, S::PENDING_TRIGGER,
                                                 S::TRIGGERED, S::FILLED}));
  EXPECT_EQ(strategy->getOrderStatus(order), S::FILLED);
}

TEST_F(BacktestOrderStatus, SecondRunStartsWithNoOrders)
{
  std::vector<OrderId> ids;
  strategy->steps[1] = [&]
  {
    for (OrderId id : ids)
    {
      EXPECT_EQ(strategy->getOrderStatus(id), std::nullopt);
      EXPECT_FALSE(strategy->getOrder(id).has_value());
    }
    ids.push_back(strategy->emitMarketBuy(symbol, qty(1.0)));
    ids.push_back(strategy->emitLimitBuy(symbol, px(90.0), qty(1.0)));
  };
  BacktestRunner runner;
  attachTo(runner);
  Tape tape(symbol, {{100, 1}, {100, 1}});

  runner.run(tape);
  ASSERT_EQ(ids.size(), 2u);
  EXPECT_EQ(strategy->getOrderStatus(ids[0]), S::FILLED);
  EXPECT_EQ(strategy->getOrderStatus(ids[1]), S::ACCEPTED);

  runner.run(tape);
  ASSERT_EQ(ids.size(), 4u);
  EXPECT_EQ(strategy->getOrderStatus(ids[0]), std::nullopt);
  EXPECT_EQ(strategy->getOrderStatus(ids[1]), std::nullopt);
  EXPECT_EQ(strategy->getOrderStatus(ids[2]), S::FILLED);
  EXPECT_EQ(strategy->getOrderStatus(ids[3]), S::ACCEPTED);
}

// A bar strategy's order goes out at the open of the next bar.
TEST_F(BacktestOrderStatus, OrderSentOnABarIsUnknownUntilTheNextBarOpens)
{
  strategy->steps[1] = [&]
  {
    order = strategy->emitMarketBuy(symbol, qty(1.0));
    EXPECT_EQ(strategy->getOrderStatus(order), std::nullopt);
  };
  strategy->steps[2] = [&]
  {
    EXPECT_EQ(strategy->getOrderStatus(order), S::FILLED);
    ASSERT_FALSE(strategy->heard.empty());
    EXPECT_EQ(strategy->getOrder(order)->lastUpdate,
              fromUnixNs(strategy->heard.back().event.exchangeTsNs));
  };
  BacktestRunner runner;
  attachTo(runner);

  runner.runBars({flatBar(symbol, 0), flatBar(symbol, 1), flatBar(symbol, 2)});

  EXPECT_EQ(strategy->getOrderStatus(order), S::FILLED);
}

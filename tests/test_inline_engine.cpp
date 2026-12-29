/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/engine/inline_engine.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/position/multi_mode_position_tracker.h"
#include "lrvx/risk/abstract_risk_manager.h"

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

struct RecordingExecutor final : IOrderExecutor
{
  void submitOrder(const Order& order) override
  {
    submitted.push_back(order);
    if (onSubmit)
    {
      onSubmit(order);
    }
  }
  void cancelOrder(OrderId id) override { cancelled.push_back(id); }
  void cancelAllOrders(SymbolId symbol) override { cancelledAll.push_back(symbol); }
  void replaceOrder(OrderId id, const Order& order) override { replaced.emplace_back(id, order); }

  std::vector<Order> submitted;
  std::vector<OrderId> cancelled;
  std::vector<SymbolId> cancelledAll;
  std::vector<std::pair<OrderId, Order>> replaced;
  std::function<void(const Order&)> onSubmit;
};

struct MaxQty final : IRiskManager
{
  bool allow(const Order& order) const override
  {
    ++asked;
    return order.quantity <= limit;
  }
  Quantity limit{Quantity::fromDouble(10.0)};
  mutable int asked{0};
};

struct Scripted final : Strategy
{
  using Strategy::ctx;
  using Strategy::emit;
  using Strategy::emitCancel;
  using Strategy::emitCancelAll;
  using Strategy::emitLimitBuy;
  using Strategy::emitMarketBuy;
  using Strategy::emitModify;
  using Strategy::Strategy;

  void start() override { ++starts; }
  void stop() override { ++stops; }
  void onSymbolTrade(SymbolContext&, const TradeEvent& ev) override
  {
    if (onTradeHook)
    {
      onTradeHook(ev);
    }
  }
  void onSymbolFill(SymbolContext& c, const OrderEvent&) override
  {
    ++fills;
    positionAtFill = c.position;
  }

  std::function<void(const TradeEvent&)> onTradeHook;
  int starts{0};
  int stops{0};
  int fills{0};
  Quantity positionAtFill{};
};

TradeEvent trade(SymbolId symbol, double price)
{
  TradeEvent ev;
  ev.trade.symbol = symbol;
  ev.trade.price = Price::fromDouble(price);
  ev.trade.quantity = Quantity::fromDouble(1.0);
  return ev;
}

OrderEvent event(const Order& order, OrderEventStatus status, double fillQty = 0.0)
{
  OrderEvent ev;
  ev.status = status;
  ev.order = order;
  ev.fillQty = Quantity::fromDouble(fillQty);
  ev.fillPrice = order.price;
  return ev;
}

class InlineEngineTest : public ::testing::Test
{
 protected:
  using Host = InlineEngine<Scripted, RecordingExecutor, MaxQty>;

  Price px(double v) { return Price::fromDouble(v); }
  Quantity qty(double v) { return Quantity::fromDouble(v); }

  SymbolRegistry registry;
  SymbolId symbol{registry.registerSymbol("test", "BTC")};
  Scripted strategy{1, symbol, registry};
  RecordingExecutor executor;
  MaxQty risk;
  Host engine{strategy, executor, risk};
};

TEST_F(InlineEngineTest, OrderIsWithTheExecutorWhenOnTradeReturns)
{
  strategy.onTradeHook = [&](const TradeEvent& ev)
  { strategy.emitLimitBuy(symbol, ev.trade.price, qty(2.0)); };
  engine.start();
  engine.onTrade(trade(symbol, 100.0));

  ASSERT_EQ(executor.submitted.size(), 1u);
  EXPECT_EQ(executor.submitted[0].type, OrderType::LIMIT);
  EXPECT_EQ(executor.submitted[0].side, Side::BUY);
  EXPECT_EQ(executor.submitted[0].price, px(100.0));
  EXPECT_EQ(executor.submitted[0].quantity, qty(2.0));
  EXPECT_NE(executor.submitted[0].id, OrderId{});
}

TEST_F(InlineEngineTest, SymbolLockIsOffOnlyWhileRunning)
{
  EXPECT_EQ(strategy.symbolLocking(), Strategy::SymbolLocking::PER_SYMBOL);
  engine.start();
  engine.start();
  EXPECT_EQ(strategy.symbolLocking(), Strategy::SymbolLocking::NONE);
  engine.stop();
  engine.stop();
  EXPECT_EQ(strategy.symbolLocking(), Strategy::SymbolLocking::PER_SYMBOL);
  EXPECT_EQ(strategy.starts, 1);
  EXPECT_EQ(strategy.stops, 1);
}

TEST_F(InlineEngineTest, RiskRefusalReachesTheDropHandlerAndNotTheExecutor)
{
  std::string reason;
  engine.gateway().setDropHandler([&](const Signal&, std::string_view r)
                                  { reason = r; });
  engine.start();
  strategy.emitMarketBuy(symbol, qty(11.0));
  EXPECT_TRUE(executor.submitted.empty());
  EXPECT_EQ(reason, "risk");
  EXPECT_EQ(engine.gateway().dropped(), 1u);
}

TEST_F(InlineEngineTest, UnsupportedSignalIsReportedNotSwallowed)
{
  std::string reason;
  engine.gateway().setDropHandler([&](const Signal&, std::string_view r)
                                  { reason = r; });
  engine.start();
  strategy.emit(Signal::oco(symbol, Side::SELL, px(110.0), px(90.0), qty(1.0), 77));
  EXPECT_TRUE(executor.submitted.empty());
  EXPECT_EQ(reason, "unsupported");
}

TEST_F(InlineEngineTest, CancelsAndReduceOnlyAreNotPutToTheGate)
{
  engine.start();
  strategy.emitCancel(5);
  strategy.emitCancelAll(symbol);
  strategy.emit(Signal::marketSell(symbol, qty(50.0), 9).withReduceOnly());
  EXPECT_EQ(risk.asked, 0);
  EXPECT_EQ(executor.cancelled, std::vector<OrderId>{5});
  EXPECT_EQ(executor.cancelledAll, std::vector<SymbolId>{symbol});
  ASSERT_EQ(executor.submitted.size(), 1u);
  EXPECT_NE(executor.submitted[0].flags.reduceOnly, 0);
}

TEST_F(InlineEngineTest, ModifyIsGatedWhenItAddsRisk)
{
  engine.start();
  const OrderId id = strategy.emitLimitBuy(symbol, px(100.0), qty(5.0));
  EXPECT_EQ(risk.asked, 1);

  strategy.emitModify(id, px(100.0), qty(4.0));  // smaller, same price
  EXPECT_EQ(risk.asked, 1);
  ASSERT_EQ(executor.replaced.size(), 1u);
  EXPECT_EQ(executor.replaced[0].second.side, Side::BUY);

  strategy.emitModify(id, px(100.0), qty(11.0));  // over the limit
  EXPECT_EQ(risk.asked, 2);
  EXPECT_EQ(executor.replaced.size(), 1u);

  // Three of four filled: "still four" now means three more.
  engine.onOrderEvent(event(executor.submitted[0], OrderEventStatus::PARTIALLY_FILLED, 3.0));
  strategy.emitModify(id, px(100.0), qty(4.0));
  EXPECT_EQ(risk.asked, 3);
}

TEST_F(InlineEngineTest, ModifyAfterARefusedReplaceIsPutToTheGateAgain)
{
  engine.start();
  const OrderId id = strategy.emitLimitBuy(symbol, px(100.0), qty(5.0));
  strategy.emitModify(id, px(101.0), qty(5.0));
  EXPECT_EQ(risk.asked, 2);
  engine.onOrderEvent(event(executor.submitted[0], OrderEventStatus::REPLACE_REJECTED));
  strategy.emitModify(id, px(101.0), qty(5.0));
  EXPECT_EQ(risk.asked, 3);
}

TEST_F(InlineEngineTest, RecordFollowsTheOrderNotTheCancelRequest)
{
  engine.start();
  const OrderId id = strategy.emitLimitBuy(symbol, px(100.0), qty(5.0));
  strategy.emitMarketBuy(symbol, qty(1.0));  // cannot rest, not recorded
  EXPECT_EQ(engine.gateway().ordersAtWork(), 1u);
  strategy.emitCancel(id);
  EXPECT_EQ(engine.gateway().ordersAtWork(), 1u);
  engine.onOrderEvent(event(executor.submitted[0], OrderEventStatus::CANCELED));
  EXPECT_EQ(engine.gateway().ordersAtWork(), 0u);
}

// The executor fills inside submitOrder(), which was itself called from the
// strategy's hook. The position tracker hears of the fill first.
TEST_F(InlineEngineTest, SynchronousFillReentersTheStrategy)
{
  MultiModePositionTracker positions(42);
  strategy.setPositionManager(&positions);
  engine.setExecutionListener(&positions);
  executor.onSubmit = [&](const Order& order)
  { engine.onOrderEvent(event(order, OrderEventStatus::FILLED, 2.0)); };
  strategy.onTradeHook = [&](const TradeEvent& ev)
  { strategy.emitLimitBuy(symbol, ev.trade.price, qty(2.0)); };
  engine.start();
  engine.onTrade(trade(symbol, 100.0));
  EXPECT_EQ(strategy.fills, 1);
  EXPECT_EQ(strategy.positionAtFill, qty(2.0));
  EXPECT_EQ(engine.gateway().ordersAtWork(), 0u);
}

TEST_F(InlineEngineTest, RunsBehindInterfaces)
{
  InlineEngine<Strategy, IOrderExecutor, IRiskManager> dynamic(strategy, executor, risk);
  strategy.onTradeHook = [&](const TradeEvent&)
  { strategy.emitMarketBuy(symbol, qty(1.0)); };
  dynamic.start();
  dynamic.onTrade(trade(symbol, 100.0));
  EXPECT_EQ(executor.submitted.size(), 1u);
}

}  // namespace

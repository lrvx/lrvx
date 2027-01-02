/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Tests for BacktestRunner pre-trade gate parity with the
// live Runner. Each test exercises one of the four hooks
// (RiskManager / KillSwitch / OrderValidator / PnLTracker) plus the
// reduce-only bypass contract that the gotchas.json entry advertises.
//
// The tape replay path is shared with run_tape — write a tiny tape,
// run a strategy that emits one entry order on the first tick (and
// optionally an exit later), and assert the gate behaves as expected.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/killswitch/abstract_killswitch.h"
#include "lrvx/metrics/abstract_pnl_tracker.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/strategy/strategy.h"
#include "lrvx/validation/abstract_order_validator.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr OrderId kExitId = 99;

// Strategy that emits one market_buy on the first trade and one
// market_sell on the second (a flatten / exit). We use both signal
// types in different tests to exercise gate behaviour on entries
// vs reduce-only exits.
class TwoStepStrategy : public Strategy
{
 public:
  using Strategy::Strategy;
  size_t trades_seen{0};
  OrderId entry{0};

 protected:
  void onSymbolTrade(SymbolContext& /*ctx*/, const TradeEvent& /*ev*/) override
  {
    ++trades_seen;
    if (trades_seen == 1)
    {
      // Entry: subject to gate.
      entry = emitMarketBuy(_sym, Quantity::fromDouble(0.1));
    }
    else if (trades_seen == 5)
    {
      // Reduce-only exit: must bypass the gate even when the
      // strategy is held by a tightened risk cap. Build a Signal
      // with reduceOnly explicitly so the gate's bypass branch
      // fires.
      Signal sig = Signal::marketSell(_sym, Quantity::fromDouble(0.1),
                                      kExitId);
      sig.reduceOnly = true;
      emit(sig);
    }
  }

 public:
  void set_symbol(SymbolId s) { _sym = s; }

 private:
  SymbolId _sym{0};
};

// Takes the next of its steps on every trade.
class SteppedStrategy : public Strategy
{
 public:
  using Strategy::emitCancel;
  using Strategy::emitClosePosition;
  using Strategy::emitLimitBuy;
  using Strategy::emitMarketBuy;
  using Strategy::Strategy;

  std::vector<std::function<void()>> steps;
  size_t taken{0};

 protected:
  void onSymbolTrade(SymbolContext& /*ctx*/, const TradeEvent& /*ev*/) override
  {
    if (taken < steps.size())
    {
      steps[taken++]();
    }
  }
};

// Every event of every order the executor was given.
class OrderEventLog : public IOrderExecutionListener
{
 public:
  explicit OrderEventLog(SubscriberId id = 77) : IOrderExecutionListener(id) {}

  void onOrderEvent(const OrderEvent& event) override
  {
    events.emplace_back(event.order.id, event.status);
  }
  std::vector<OrderEventStatus> of(OrderId id) const
  {
    std::vector<OrderEventStatus> statuses;
    for (const auto& [order, status] : events)
    {
      if (order == id)
      {
        statuses.push_back(status);
      }
    }
    return statuses;
  }

  std::vector<std::pair<OrderId, OrderEventStatus>> events;
};

// Test risk manager that rejects every entry with quantity > 0.05.
class RejectingRisk : public IRiskManager
{
 public:
  std::atomic<int> calls{0};
  bool allow(const Order& order) const override
  {
    ++const_cast<RejectingRisk*>(this)->calls;
    return order.quantity.toDouble() <= 0.05;
  }
};

class CountingValidator : public IOrderValidator
{
 public:
  std::atomic<int> calls{0};
  bool ok{true};
  bool validate(const Order& /*order*/, std::string& reason) const override
  {
    ++const_cast<CountingValidator*>(this)->calls;
    if (!ok)
    {
      reason = "validator-rejected";
    }
    return ok;
  }
};

class TripWireKill : public IKillSwitch
{
 public:
  std::atomic<int> checks{0};
  bool tripped{false};
  void check(const Order& /*order*/) override
  {
    ++checks;
    // Trip permanently after the first check call.
    tripped = true;
  }
  void trigger(const std::string& /*reason*/) override { tripped = true; }
  bool isTriggered() const override { return tripped; }
  std::string reason() const override { return "test-tripped"; }
};

class CountingPnL : public IPnLTracker
{
 public:
  std::atomic<int> fills{0};
  void onOrderFilled(const Order& /*order*/) override { ++fills; }
};

// Of what TwoStepStrategy sent, a gate refused the entry and the executor the
// exit: there is no position to reduce.
void expectBothAreRefused(const TwoStepStrategy& strategy, const OrderEventLog& orders,
                          const BacktestResult& result)
{
  EXPECT_NE(strategy.entry, 0u);
  EXPECT_EQ(orders.of(strategy.entry), std::vector{OrderEventStatus::REJECTED});
  EXPECT_EQ(orders.of(kExitId), std::vector{OrderEventStatus::REJECTED});
  EXPECT_TRUE(result.fills().empty());
}

SymbolId addSymbol(SymbolRegistry& reg, const std::string& name)
{
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = name;
  info.type = InstrumentType::Spot;
  info.tickSize = Price::fromDouble(0.01);
  return reg.registerSymbol(info);
}

std::filesystem::path writeTinyTape(SymbolId sym, size_t n)
{
  auto td = std::filesystem::temp_directory_path() / "lrvx_bt_hooks_test";
  std::filesystem::remove_all(td);
  std::filesystem::create_directories(td);
  constexpr int64_t base_ns = 1'700'000'000'000'000'000;
  replay::WriterConfig cfg;
  cfg.output_dir = td;
  cfg.create_index = false;
  replay::BinaryLogWriter writer(cfg);
  for (size_t i = 0; i < n; ++i)
  {
    replay::TradeRecord r{};
    r.exchange_ts_ns = base_ns + static_cast<int64_t>(i) * 1'000'000'000;
    r.recv_ts_ns = r.exchange_ts_ns;
    r.price_raw = Price::fromDouble(100.0 + i * 0.1).raw();
    r.qty_raw = Quantity::fromDouble(0.1).raw();
    r.symbol_id = sym;
    r.side = 1;
    r.trade_id = i + 1;
    writer.writeTrade(r);
  }
  writer.close();
  return td;
}

}  // namespace

TEST(BacktestRunnerHooks, RiskManagerRejectsEntryAndDropsToZeroTrades)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTinyTape(sym, 10);

  TwoStepStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);
  RejectingRisk rm;

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setRiskManager(&rm);
  OrderEventLog orders;
  runner.addExecutionListener(&orders);
  const BacktestResult result = runner.runTape(tape);

  EXPECT_EQ(rm.calls.load(), 1) << "the entry, and not the reduce-only exit";
  expectBothAreRefused(strat, orders, result);
  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerHooks, OrderValidatorRejectionDropsTheOrder)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTinyTape(sym, 10);

  TwoStepStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);
  CountingValidator ov;
  ov.ok = false;

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setOrderValidator(&ov);
  OrderEventLog orders;
  runner.addExecutionListener(&orders);
  const BacktestResult result = runner.runTape(tape);

  EXPECT_EQ(ov.calls.load(), 1) << "the entry, and not the reduce-only exit";
  expectBothAreRefused(strat, orders, result);
  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerHooks, KillSwitchHaltsNewEntries)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTinyTape(sym, 10);

  TwoStepStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);
  TripWireKill ks;

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setKillSwitch(&ks);
  OrderEventLog orders;
  runner.addExecutionListener(&orders);
  const BacktestResult result = runner.runTape(tape);

  EXPECT_EQ(ks.checks.load(), 1) << "the entry, and not the reduce-only exit";
  expectBothAreRefused(strat, orders, result);
  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerHooks, AReduceOnlyOrderAndACancelPassEveryGateUnasked)
{
  SymbolRegistry reg;
  const SymbolId sym = addSymbol(reg, "BTCUSDT");
  const auto tape = writeTinyTape(sym, 10);
  const Quantity qty = Quantity::fromDouble(0.1);

  TripWireKill ks;
  ks.tripped = true;
  CountingValidator ov;
  ov.ok = false;
  RejectingRisk rm;
  const auto asked = [&]
  { return std::vector<int>{ks.checks, ov.calls, rm.calls}; };

  BacktestRunner runner;
  SteppedStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  OrderEventLog orders;
  OrderId resting = 0;
  OrderId closing = 0;
  OrderId refused = 0;
  strat.steps = {
      [&]
      {
        strat.emitMarketBuy(sym, qty);
        resting = strat.emitLimitBuy(sym, Price::fromDouble(90.0), qty);
      },
      [&]
      {
        runner.setKillSwitch(&ks);
        runner.setOrderValidator(&ov);
        runner.setRiskManager(&rm);
        closing = strat.emitClosePosition(sym);
        strat.emitCancel(resting);
        EXPECT_EQ(asked(), (std::vector{0, 0, 0}));
      },
      [&]
      {
        refused = strat.emitMarketBuy(sym, qty);
        EXPECT_EQ(asked(), (std::vector{1, 0, 0})) << "the first refusal is the last question";
        runner.setKillSwitch(nullptr);
        strat.emitMarketBuy(sym, qty);
        EXPECT_EQ(asked(), (std::vector{1, 1, 0}));
      },
  };
  runner.setStrategy(&strat);
  runner.addExecutionListener(&orders);
  const BacktestResult result = runner.runTape(tape);

  EXPECT_EQ(strat.taken, 3u);
  ASSERT_NE(closing, 0u) << "there was a position to close";
  EXPECT_EQ(orders.of(resting).back(), OrderEventStatus::CANCELED);
  EXPECT_EQ(orders.of(refused), std::vector{OrderEventStatus::REJECTED});
  ASSERT_EQ(result.fills().size(), 2u);
  EXPECT_EQ(result.fills()[1].orderId, closing);
  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerHooks, EveryExecutionListenerHearsEveryOrderEventOnce)
{
  SymbolRegistry reg;
  const SymbolId sym = addSymbol(reg, "BTCUSDT");
  const auto tape = writeTinyTape(sym, 10);

  TwoStepStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);
  OrderEventLog first(77);
  OrderEventLog second(78);

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.addExecutionListener(&first);
  runner.addExecutionListener(&second);
  runner.runTape(tape);

  const std::vector filled{OrderEventStatus::SUBMITTED, OrderEventStatus::ACCEPTED,
                           OrderEventStatus::FILLED};
  for (const OrderEventLog* log : {&first, &second})
  {
    EXPECT_EQ(log->of(strat.entry), filled) << log->id();
    EXPECT_EQ(log->of(kExitId), filled) << log->id();
  }
  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerHooks, PnLTrackerSeesEveryFill)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTinyTape(sym, 10);

  TwoStepStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);
  CountingPnL pnl;

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setPnLTracker(&pnl);
  runner.runTape(tape);

  // The strategy emits at least one entry market order; the
  // SimulatedExecutor fills it on the next tick. The tracker sees
  // FILLED + (potentially) PARTIALLY_FILLED — so >= 1 is the
  // contract worth pinning here.
  EXPECT_GE(pnl.fills.load(), 1);
  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerHooks, TheStrategyHearsOfItsFills)
{
  class Listening : public TwoStepStrategy
  {
   public:
    using TwoStepStrategy::TwoStepStrategy;
    std::vector<double> held;

   protected:
    void onSymbolFill(SymbolContext& ctx, const OrderEvent& /*ev*/) override
    {
      held.push_back(ctx.position.toDouble());
    }
  };
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTinyTape(sym, 10);

  Listening strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);
  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.runTape(tape);

  EXPECT_EQ(strat.held, (std::vector<double>{0.1, 0.0}));
  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerHooks, NullHooksAreNoops)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTinyTape(sym, 5);

  TwoStepStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);

  BacktestRunner runner;
  runner.setStrategy(&strat);
  // Set then clear — must not crash and must not gate anything.
  RejectingRisk rm;
  runner.setRiskManager(&rm);
  runner.setRiskManager(nullptr);

  runner.runTape(tape);
  EXPECT_EQ(rm.calls.load(), 0)
      << "after detach the runner must stop calling the manager";
  std::filesystem::remove_all(tape);
}

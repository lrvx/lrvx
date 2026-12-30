/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// BacktestRunner driven by a VenueStack executor.
//
// setExecutor() routes order submission to a custom IOrderExecutor but
// keeps feeding market data to the built-in simulator, and the contract
// puts fill reporting on the custom executor — so a VenueStack attached
// that way produced a run with zero trades and a flat equity curve.
// setSimulatedExecutor() closes that gap: the runner feeds the venue
// executor and harvests its fills.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/venue_stack.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/strategy/strategy.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

using namespace lrvx;

namespace
{

SymbolId addSymbol(SymbolRegistry& reg, const std::string& name, double tick = 0.01)
{
  SymbolInfo info;
  info.exchange = "binance";
  info.symbol = name;
  info.tickSize = Price::fromDouble(tick);
  return reg.registerSymbol(info);
}

// Buys on the first trade, sells on the fifth: one closed round trip, so
// both fills and a realised PnL land in the result.
class RoundTripStrategy : public Strategy
{
 public:
  using Strategy::Strategy;
  size_t trades_seen{0};

  void set_symbol(SymbolId s) { _sym = s; }

 protected:
  void onSymbolTrade(SymbolContext& /*ctx*/, const TradeEvent& /*ev*/) override
  {
    ++trades_seen;
    if (trades_seen == 1)
    {
      emitMarketBuy(_sym, Quantity::fromDouble(0.1));
    }
    else if (trades_seen == 5)
    {
      emitMarketSell(_sym, Quantity::fromDouble(0.1));
    }
  }

 private:
  SymbolId _sym{0};
};

std::filesystem::path writeTape(SymbolId sym, size_t n, const char* dir)
{
  auto td = std::filesystem::temp_directory_path() / dir;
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
    r.price_raw = Price::fromDouble(100.0 + static_cast<double>(i) * 0.1).raw();
    r.qty_raw = Quantity::fromDouble(0.1).raw();
    r.symbol_id = sym;
    r.side = 1;
    writer.writeTrade(r);
  }
  writer.close();
  return td;
}

}  // namespace

TEST(BacktestRunnerVenueStack, VenueExecutorProducesFillsInTheResult)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTape(sym, 10, "lrvx_bt_venue_fills");

  RoundTripStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);

  auto stack = VenueStack::binance_um_futures(/*accountId=*/42, /*equity=*/10'000.0);

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setSimulatedExecutor(&stack.executor(), &stack.clock());
  runner.runTape(tape);

  auto res = runner.result();
  auto stats = res.computeStats();

  // The whole point: a venue-stack run is no longer silently empty.
  EXPECT_GT(stack.executor().fills().size(), 0u)
      << "the venue executor must receive market data and fill orders";
  EXPECT_GT(stats.totalTrades, 0u)
      << "fills from the venue executor must reach BacktestResult";

  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerVenueStack, VenueClockAdvancesWithTheReplay)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTape(sym, 10, "lrvx_bt_venue_clock");

  RoundTripStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);

  auto stack = VenueStack::binance_um_futures(42, 10'000.0);
  EXPECT_EQ(stack.clock().nowNs().raw(), 0) << "a fresh stack clock starts at zero";

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setSimulatedExecutor(&stack.executor(), &stack.clock());
  runner.runTape(tape);

  // Without this the venue executor would model ack latency and queue
  // timing against a frozen clock.
  EXPECT_GT(stack.clock().nowNs().raw(), 0)
      << "the runner must advance the venue clock in lockstep";

  std::filesystem::remove_all(tape);
}

TEST(BacktestRunnerVenueStack, RevertingToTheBuiltInExecutorStillWorks)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");
  auto tape = writeTape(sym, 10, "lrvx_bt_venue_revert");

  RoundTripStrategy strat(1, std::vector<SymbolId>{sym}, reg);
  strat.set_symbol(sym);

  auto stack = VenueStack::binance_um_futures(42, 10'000.0);

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setSimulatedExecutor(&stack.executor(), &stack.clock());
  runner.setSimulatedExecutor(nullptr, nullptr);
  runner.runTape(tape);

  EXPECT_EQ(runner.simulatedExecutorOverride(), nullptr);
  EXPECT_EQ(stack.executor().fills().size(), 0u)
      << "a detached venue executor must not see the run";
  EXPECT_GT(runner.result().computeStats().totalTrades, 0u)
      << "the built-in executor must still produce the run's fills";

  std::filesystem::remove_all(tape);
}

namespace
{

// Counts the order events it hears of and keeps the last one.
class EventCounter : public IOrderExecutionListener
{
 public:
  EventCounter() : IOrderExecutionListener(77) {}
  void onOrderEvent(const OrderEvent& ev) override
  {
    ++events;
    last = ev.status;
  }
  size_t events{0};
  std::optional<OrderEventStatus> last;
};

// An order the executor refuses only when it knows the tick of the symbol, 0.5.
Order offTickOrder(OrderId id, SymbolId sym)
{
  Order order{};
  order.id = id;
  order.symbol = sym;
  order.side = Side::BUY;
  order.type = OrderType::LIMIT;
  order.price = Price::fromDouble(90.25);
  order.quantity = Quantity::fromDouble(0.1);
  return order;
}

class SharedVenueStack : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    sym = addSymbol(reg, "BTCUSDT", 0.5);
    const std::string dir =
        std::string("lrvx_bt_shared_") + ::testing::UnitTest::GetInstance()->current_test_info()->name();
    tape = writeTape(sym, 10, dir.c_str());
    first = std::make_unique<RoundTripStrategy>(1, std::vector<SymbolId>{sym}, reg);
    second = std::make_unique<RoundTripStrategy>(2, std::vector<SymbolId>{sym}, reg);
    first->set_symbol(sym);
    second->set_symbol(sym);
  }

  void TearDown() override { std::filesystem::remove_all(tape); }

  void attach(BacktestRunner& runner, RoundTripStrategy& strategy, EventCounter& counter)
  {
    runner.setStrategy(&strategy);
    runner.addExecutionListener(&counter);
    runner.setSimulatedExecutor(&stack.executor(), &stack.clock());
  }

  SymbolRegistry reg;
  SymbolId sym{0};
  std::filesystem::path tape;
  VenueStack stack = VenueStack::binance_um_futures(42, 10'000.0);
  std::unique_ptr<RoundTripStrategy> first;
  std::unique_ptr<RoundTripStrategy> second;
  EventCounter firstEvents;
  EventCounter secondEvents;
};

}  // namespace

TEST_F(SharedVenueStack, TheExecutorCanBeUsedAfterItsRunnerIsGone)
{
  {
    BacktestRunner runner;
    attach(runner, *first, firstEvents);
    EXPECT_EQ(stack.executor().runner(), &runner);
    runner.runTape(tape);
    runner.releaseSimulatedExecutor();
    EXPECT_EQ(runner.simulatedExecutorOverride(), nullptr);
  }
  const size_t heard = firstEvents.events;
  EXPECT_GT(heard, 0u);
  EXPECT_EQ(stack.executor().runner(), nullptr);
  EXPECT_FALSE(stack.executor().orderEventCallback());

  // Without the registry of the runner the executor knows no tick.
  EventCounter own;
  stack.executor().setOrderEventCallback([&own](const OrderEvent& ev)
                                         { own.onOrderEvent(ev); });
  stack.executor().submitOrder(offTickOrder(900, sym));
  EXPECT_EQ(own.last, OrderEventStatus::ACCEPTED);
  EXPECT_EQ(firstEvents.events, heard);
}

TEST_F(SharedVenueStack, EventsOfAnExecutorNobodyReleasedGoNowhereOnceItsRunnerIsGone)
{
  {
    BacktestRunner runner;
    attach(runner, *first, firstEvents);
    runner.runTape(tape);
  }
  const size_t heard = firstEvents.events;
  stack.executor().cancelAllOrders(sym);
  Order order = offTickOrder(901, sym);
  order.price = Price::fromDouble(90.0);
  stack.executor().submitOrder(order);
  EXPECT_EQ(firstEvents.events, heard);
}

TEST_F(SharedVenueStack, ARunnerThatGoesLeavesTheExecutorToTheNextOne)
{
  auto old = std::make_optional<BacktestRunner>();
  BacktestRunner runner;
  attach(*old, *first, firstEvents);
  attach(runner, *second, secondEvents);
  EXPECT_EQ(stack.executor().runner(), &runner);

  old->releaseSimulatedExecutor();
  EXPECT_EQ(stack.executor().runner(), &runner);
  EXPECT_TRUE(stack.executor().orderEventCallback());
  old.reset();

  runner.runTape(tape);
  EXPECT_GT(secondEvents.events, 0u);
  EXPECT_EQ(firstEvents.events, 0u);
  EXPECT_EQ(runner.result().computeStats().totalTrades, 1u);

  // The registry of the second runner is still there.
  stack.executor().submitOrder(offTickOrder(902, sym));
  EXPECT_EQ(secondEvents.last, OrderEventStatus::REJECTED);
}

TEST_F(SharedVenueStack, TheRunnerThatRunsHearsTheEvents)
{
  BacktestRunner one;
  BacktestRunner two;
  attach(one, *first, firstEvents);
  attach(two, *second, secondEvents);

  one.runTape(tape);
  EXPECT_EQ(stack.executor().runner(), &one);
  EXPECT_GT(firstEvents.events, 0u);
  EXPECT_EQ(secondEvents.events, 0u);
  EXPECT_EQ(one.result().computeStats().totalTrades, 1u);

  const size_t heard = firstEvents.events;
  two.runTape(tape);
  EXPECT_EQ(stack.executor().runner(), &two);
  EXPECT_EQ(firstEvents.events, heard);
  EXPECT_EQ(secondEvents.events, heard);
  EXPECT_EQ(two.result().computeStats().totalTrades, 1u);
}

// A strategy of its own registry must not put it into an executor that now
// belongs to another runner.
TEST_F(SharedVenueStack, ANewStrategyLeavesTheExecutorOfTheOtherRunnerAlone)
{
  BacktestRunner one;
  BacktestRunner two;
  attach(one, *first, firstEvents);
  attach(two, *second, secondEvents);

  SymbolRegistry coarse;
  const SymbolId same = addSymbol(coarse, "BTCUSDT", 1.0);
  ASSERT_EQ(same, sym);
  RoundTripStrategy other(3, std::vector<SymbolId>{same}, coarse);
  one.setSymbolRegistry(&coarse);
  one.setStrategy(&other);

  Order order = offTickOrder(903, sym);
  order.price = Price::fromDouble(90.5);
  stack.executor().submitOrder(order);
  EXPECT_EQ(secondEvents.last, OrderEventStatus::ACCEPTED)
      << "90.5 is on the tick of the second runner";
}

TEST_F(SharedVenueStack, ARunnerHearsNothingOfAnExecutorItNoLongerUses)
{
  auto other = VenueStack::binance_um_futures(43, 10'000.0);
  BacktestRunner runner;
  for (const bool replaced : {true, false})
  {
    attach(runner, *first, firstEvents);
    runner.setSimulatedExecutor(replaced ? &other.executor() : nullptr,
                                replaced ? &other.clock() : nullptr);
    const size_t heard = firstEvents.events;
    Order order = offTickOrder(replaced ? 910 : 911, sym);
    order.price = Price::fromDouble(90.0);
    stack.executor().submitOrder(order);
    EXPECT_EQ(firstEvents.events, heard) << "replaced by another stack: " << replaced;
  }
}

TEST_F(SharedVenueStack, ARunLeavesTheClockOfADetachedStackAlone)
{
  for (const bool release : {true, false})
  {
    auto detached = VenueStack::binance_um_futures(43, 10'000.0);
    BacktestRunner runner;
    runner.setStrategy(first.get());
    runner.setSimulatedExecutor(&detached.executor(), &detached.clock());
    if (release)
    {
      runner.releaseSimulatedExecutor();
    }
    else
    {
      runner.setSimulatedExecutor(nullptr, nullptr);
    }
    runner.runTape(tape);
    EXPECT_EQ(detached.clock().nowNs().raw(), 0) << "released: " << release;
  }
}

TEST_F(SharedVenueStack, TheRunnerThatTakesTheExecutorBackAdvancesItsClock)
{
  BacktestRunner one;
  BacktestRunner two;
  attach(one, *first, firstEvents);
  attach(two, *second, secondEvents);
  one.runTape(tape);
  // writeTape(): ten trades, one second apart.
  EXPECT_EQ(stack.clock().nowNs().raw(), 1'700'000'009'000'000'000);
}

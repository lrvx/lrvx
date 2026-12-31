/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A Modify signal carries only the order id and the new price and quantity.
// The runner has to turn it into a replacement that is still the same order:
// same id, same symbol, same side and type. These tests pin that on the
// built-in executor and on a binding-supplied one. Of an order that is gone only
// the symbol is left to be named.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/strategy/strategy.h"
#include "support/partial_executor.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr int64_t kMinuteNs = 60'000'000'000LL;

SymbolId addSymbol(SymbolRegistry& reg, const std::string& name)
{
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = name;
  info.type = InstrumentType::Spot;
  info.tickSize = Price::fromDouble(0.5);
  return reg.registerSymbol(info);
}

BarEvent makeBar(SymbolId sym, size_t index, double high, double low)
{
  const int64_t startNs = 1'700'000'000'000'000'000LL + static_cast<int64_t>(index) * kMinuteNs;
  BarEvent ev{};
  ev.symbol = sym;
  ev.barType = BarType::Time;
  ev.barTypeParam = static_cast<uint64_t>(kMinuteNs);
  ev.bar.open = Price::fromDouble(100.0);
  ev.bar.high = Price::fromDouble(high);
  ev.bar.low = Price::fromDouble(low);
  ev.bar.close = Price::fromDouble(100.0);
  ev.bar.volume = Volume::fromDouble(10.0);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{startNs}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{startNs + kMinuteNs}};
  return ev;
}

// Six bars around 100. Only the fifth leaves the 99.5 .. 100.5 band, and it
// reaches `spikeHigh` and `spikeLow`.
std::vector<BarEvent> makeBars(SymbolId sym, double spikeHigh, double spikeLow)
{
  std::vector<BarEvent> bars;
  for (size_t i = 0; i < 6; ++i)
  {
    const bool spike = i == 4;
    bars.push_back(makeBar(sym, i, spike ? spikeHigh : 100.5, spike ? spikeLow : 99.5));
  }
  return bars;
}

// Sends a limit on the first bar (it reaches the book at the second bar's
// open), modifies it on the third and, when asked to, cancels it by the same
// id on the fourth.
class ModifyStrategy : public Strategy
{
 public:
  ModifyStrategy(SymbolId sym, const SymbolRegistry& reg, Side side, double restPx,
                 double newPx, double newQty, bool cancelAfter = false)
      : Strategy(1, std::vector<SymbolId>{sym}, reg),
        _sym(sym),
        _side(side),
        _restPx(restPx),
        _newPx(newPx),
        _newQty(newQty),
        _cancelAfter(cancelAfter)
  {
  }

  OrderId orderId{0};

 protected:
  void onSymbolBar(SymbolContext& /*ctx*/, const BarEvent& /*ev*/) override
  {
    ++_seen;
    if (_seen == 1)
    {
      const Price px = Price::fromDouble(_restPx);
      const Quantity qty = Quantity::fromDouble(1.0);
      orderId = _side == Side::BUY ? emitLimitBuy(_sym, px, qty) : emitLimitSell(_sym, px, qty);
    }
    else if (_seen == 3)
    {
      emitModify(orderId, Price::fromDouble(_newPx), Quantity::fromDouble(_newQty));
    }
    else if (_seen == 4 && _cancelAfter)
    {
      emitCancel(orderId);
    }
  }

 private:
  SymbolId _sym;
  Side _side;
  double _restPx;
  double _newPx;
  double _newQty;
  bool _cancelAfter;
  size_t _seen{0};
};

class ReplaceRecorder : public IOrderExecutionListener
{
 public:
  ReplaceRecorder() : IOrderExecutionListener(77) {}

  std::vector<std::pair<Order, Order>> replaced;
  std::vector<std::string> replaceRejects;
  std::vector<Order> canceled;

  void onOrderCanceled(const Order& o) override { canceled.push_back(o); }
  void onOrderReplaced(const Order& oldOrder, const Order& newOrder) override
  {
    replaced.emplace_back(oldOrder, newOrder);
  }
  void onOrderReplaceRejected(const Order&, const Order&, const std::string& reason) override
  {
    replaceRejects.push_back(reason);
  }
};

class RecordingExecutor : public IOrderExecutor
{
 public:
  std::vector<Order> submitted;
  std::vector<OCOParams> ocos;
  std::vector<std::pair<OrderId, Order>> replaces;

  void start() override {}
  void stop() override {}
  void submitOrder(const Order& order) override { submitted.push_back(order); }
  void submitOCO(const OCOParams& params) override { ocos.push_back(params); }
  void replaceOrder(OrderId oldOrderId, const Order& newOrder) override
  {
    replaces.emplace_back(oldOrderId, newOrder);
  }
};

}  // namespace

TEST(BacktestRunnerModify, ModifiedBuyKeepsItsIdentityAndFillsAtTheNewPrice)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");

  // The market never comes near the original 90; the fifth bar trades through
  // the modified 99.
  ModifyStrategy strat(sym, reg, Side::BUY, 90.0, 99.0, 2.0);
  ReplaceRecorder rec;

  BacktestRunner runner;
  runner.setSymbolRegistry(&reg);
  runner.setStrategy(&strat);
  runner.addExecutionListener(&rec);
  BacktestResult result = runner.runBars(makeBars(sym, 100.5, 98.0));

  ASSERT_NE(strat.orderId, 0u);
  ASSERT_EQ(rec.replaced.size(), 1u);
  const Order& oldOrder = rec.replaced[0].first;
  const Order& newOrder = rec.replaced[0].second;
  EXPECT_EQ(oldOrder.id, strat.orderId);
  EXPECT_EQ(newOrder.id, strat.orderId) << "the replacement must stay reachable by the strategy's id";
  EXPECT_EQ(newOrder.symbol, sym);
  EXPECT_EQ(newOrder.side, Side::BUY);
  EXPECT_EQ(newOrder.type, OrderType::LIMIT);
  EXPECT_EQ(newOrder.price.raw(), Price::fromDouble(99.0).raw());
  EXPECT_EQ(newOrder.quantity.raw(), Quantity::fromDouble(2.0).raw());

  ASSERT_EQ(result.fills().size(), 1u);
  const Fill& fill = result.fills()[0];
  EXPECT_EQ(fill.orderId, strat.orderId);
  EXPECT_EQ(fill.symbol, sym);
  EXPECT_EQ(fill.side, Side::BUY);
  EXPECT_EQ(fill.price.raw(), Price::fromDouble(99.0).raw());
  EXPECT_EQ(fill.quantity.raw(), Quantity::fromDouble(2.0).raw());
}

TEST(BacktestRunnerModify, ModifiedSellStaysASell)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");

  ModifyStrategy strat(sym, reg, Side::SELL, 110.0, 101.0, 0.5);

  BacktestRunner runner;
  runner.setSymbolRegistry(&reg);
  runner.setStrategy(&strat);
  BacktestResult result = runner.runBars(makeBars(sym, 102.0, 99.5));

  ASSERT_EQ(result.fills().size(), 1u);
  const Fill& fill = result.fills()[0];
  EXPECT_EQ(fill.orderId, strat.orderId);
  EXPECT_EQ(fill.symbol, sym);
  EXPECT_EQ(fill.side, Side::SELL);
  EXPECT_EQ(fill.price.raw(), Price::fromDouble(101.0).raw());
  EXPECT_EQ(fill.quantity.raw(), Quantity::fromDouble(0.5).raw());
}

TEST(BacktestRunnerModify, ModifiedOrderCancelsByTheSameId)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");

  ModifyStrategy strat(sym, reg, Side::BUY, 90.0, 99.0, 2.0, /*cancelAfter=*/true);
  ReplaceRecorder rec;

  BacktestRunner runner;
  runner.setSymbolRegistry(&reg);
  runner.setStrategy(&strat);
  runner.addExecutionListener(&rec);
  BacktestResult result = runner.runBars(makeBars(sym, 100.5, 98.0));

  ASSERT_EQ(rec.canceled.size(), 1u);
  EXPECT_EQ(rec.canceled[0].id, strat.orderId);
  EXPECT_EQ(rec.canceled[0].symbol, sym);
  EXPECT_EQ(rec.canceled[0].price.raw(), Price::fromDouble(99.0).raw());
  EXPECT_TRUE(result.fills().empty());
}

TEST(BacktestRunnerModify, OffTickModifyIsRejectedAgainstTheOrdersOwnTick)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");

  ModifyStrategy strat(sym, reg, Side::BUY, 90.0, 99.25, 2.0);
  ReplaceRecorder rec;

  BacktestRunner runner;
  runner.setSymbolRegistry(&reg);
  runner.setStrategy(&strat);
  runner.addExecutionListener(&rec);
  BacktestResult result = runner.runBars(makeBars(sym, 100.5, 98.0));

  EXPECT_TRUE(rec.replaced.empty());
  ASSERT_EQ(rec.replaceRejects.size(), 1u);
  EXPECT_EQ(rec.replaceRejects[0], "price_off_tick");
  EXPECT_TRUE(result.fills().empty()) << "the original order at 90 stays as it was";
}

TEST(BacktestRunnerModify, CustomExecutorReceivesTheWholeReplacement)
{
  SymbolRegistry reg;
  SymbolId sym = addSymbol(reg, "BTCUSDT");

  ModifyStrategy strat(sym, reg, Side::SELL, 110.0, 101.0, 0.5);
  RecordingExecutor exec;

  BacktestRunner runner;
  runner.setSymbolRegistry(&reg);
  runner.setStrategy(&strat);
  runner.setExecutor(&exec);
  runner.runBars(makeBars(sym, 100.5, 99.5));

  ASSERT_EQ(exec.submitted.size(), 1u);
  ASSERT_EQ(exec.replaces.size(), 1u);
  EXPECT_EQ(exec.replaces[0].first, strat.orderId);
  const Order& repl = exec.replaces[0].second;
  EXPECT_EQ(repl.id, strat.orderId);
  EXPECT_EQ(repl.symbol, sym);
  EXPECT_EQ(repl.side, Side::SELL);
  EXPECT_EQ(repl.type, OrderType::LIMIT);
  EXPECT_EQ(repl.price.raw(), Price::fromDouble(101.0).raw());
  EXPECT_EQ(repl.quantity.raw(), Quantity::fromDouble(0.5).raw());
}

// Order ids are (subscriber id << 32) + n. The runner takes the ids it needs
// itself from a block no strategy may have.
TEST(BacktestRunnerOrderIds, AStrategyThatWouldIssueTheRunnersOwnIdsIsRefused)
{
  SymbolRegistry reg;
  const SymbolId sym = addSymbol(reg, "BTCUSDT");
  Strategy holder(kRunnerOrderIdSubscriber, std::vector<SymbolId>{sym}, reg);
  Strategy zero(0, std::vector<SymbolId>{sym}, reg);
  BacktestRunner runner;
  try
  {
    runner.setStrategy(&holder);
    ADD_FAILURE() << "taken";
  }
  catch (const std::invalid_argument& error)
  {
    EXPECT_NE(std::string(error.what()).find("2097151"), std::string::npos) << error.what();
  }
  EXPECT_NO_THROW(runner.setStrategy(&zero));
}

TEST(BacktestRunnerOrderIds, TheSecondLegOfAnOcoDoesNotTakeAnIdOfStrategyZero)
{
  class OcoStrategy : public Strategy
  {
   public:
    using Strategy::Strategy;
    std::vector<OrderId> own;

   protected:
    void onSymbolBar(SymbolContext& /*ctx*/, const BarEvent& ev) override
    {
      const Quantity qty = Quantity::fromDouble(1.0);
      const Price low = Price::fromDouble(90.0);
      const Price high = Price::fromDouble(110.0);
      own.push_back(emitLimitBuy(ev.symbol, low, qty));
      own.push_back(emitLimitBuy(ev.symbol, low, qty));
      emit(Signal::oco(ev.symbol, Side::SELL, high, low, qty, 1000));
      emit(Signal::oco(ev.symbol, Side::SELL, high, low, qty, 1001));
    }
  };
  SymbolRegistry reg;
  const SymbolId sym = addSymbol(reg, "BTCUSDT");
  OcoStrategy strat(0, std::vector<SymbolId>{sym}, reg);
  RecordingExecutor exec;

  BacktestRunner runner;
  runner.setStrategy(&strat);
  runner.setExecutor(&exec);
  runner.runBars({makeBar(sym, 0, 100.5, 99.5)});

  EXPECT_EQ(strat.own, (std::vector<OrderId>{1, 2}));
  ASSERT_EQ(exec.ocos.size(), 2u);
  EXPECT_EQ(exec.ocos[0].order1.id, 1000u);
  EXPECT_EQ(exec.ocos[0].order2.id, kRunnerOrderIdBase + 1);
  EXPECT_EQ(exec.ocos[1].order1.id, 1001u);
  EXPECT_EQ(exec.ocos[1].order2.id, kRunnerOrderIdBase + 2);

  runner.runBars({makeBar(sym, 0, 100.5, 99.5)});
  ASSERT_EQ(exec.ocos.size(), 4u);
  EXPECT_EQ(exec.ocos[2].order2.id, kRunnerOrderIdBase + 1) << "another run, the same ids";
}

namespace
{

constexpr SymbolId kNoSymbol{};
const Price kPrice = Price::fromDouble(90.0);
const Quantity kOne = Quantity::fromDouble(1.0);

// A runner that is handed signals directly, on the built-in executor or on one
// of the host's, and the symbol under which a Modify reaches that executor.
class ModifyBench : public IOrderExecutionListener
{
 public:
  explicit ModifyBench(bool hostExecutor) : IOrderExecutionListener(78), _hostExecutor(hostExecutor)
  {
    if (hostExecutor)
    {
      runner.setExecutor(&_executor);
    }
    runner.addExecutionListener(this);
  }

  BacktestRunner runner;

  void sendAndCancel(const Signal& signal)
  {
    runner.onSignal(signal);
    runner.onSignal(Signal::cancel(signal.orderId));
  }

  // The id of the second order, which the runner gives out.
  OrderId sendOcoAndCancel(SymbolId symbol, OrderId id)
  {
    runner.onSignal(Signal::oco(symbol, Side::BUY, kPrice, Price::fromDouble(80.0), kOne, id));
    const OrderId second = _hostExecutor ? _executor.ocos.back().order2.id : _lastAccepted;
    runner.onSignal(Signal::cancel(id));
    runner.onSignal(Signal::cancel(second));
    return second;
  }

  // The id of the order sent last.
  OrderId lastSent() const
  {
    // "submit 7"
    return _hostExecutor ? std::stoull(_executor.asked.back().substr(7)) : _lastAccepted;
  }

  // Nothing when the Modify did not reach the executor.
  std::optional<SymbolId> symbolOfModify(OrderId id)
  {
    _replaced.reset();
    _executor.replacements.clear();
    runner.onSignal(Signal::modify(id, Price::fromDouble(91.0), Quantity::fromDouble(2.0)));
    if (!_executor.replacements.empty())
    {
      return _executor.replacements.back().symbol;
    }
    return _replaced;
  }

  void onOrderAccepted(const Order& order) override { _lastAccepted = order.id; }
  void onOrderReplaced(const Order&, const Order& order) override { _replaced = order.symbol; }
  void onOrderReplaceRejected(const Order&, const Order& order, const std::string&) override
  {
    _replaced = order.symbol;
  }

 private:
  bool _hostExecutor;
  test_support::PartialExecutor _executor{
      {ExecutorCall::Cancel, ExecutorCall::CancelAll, ExecutorCall::Replace, ExecutorCall::SubmitOco}};
  OrderId _lastAccepted{};
  std::optional<SymbolId> _replaced;
};

class ModifyOfAnOrderThatIsGone : public ::testing::TestWithParam<bool>
{
 protected:
  ModifyBench bench{GetParam()};
};

class RefusingRisk : public IRiskManager
{
 public:
  bool allow(const Order&) const override { return false; }
};

// Has the order cancelled while it is asked about its replacement.
class CancellingRisk : public IRiskManager
{
 public:
  explicit CancellingRisk(BacktestRunner& runner) : _runner(runner) {}
  bool allow(const Order& order) const override
  {
    _runner.onSignal(Signal::cancel(order.id));
    return true;
  }

 private:
  BacktestRunner& _runner;
};

// Cancels every order once it is accepted, and sends a Modify of it once it is
// cancelled. Keeps the ids and symbols under which the Modify is refused.
class ModifiesWhatIsCanceled : public IOrderExecutionListener
{
 public:
  explicit ModifiesWhatIsCanceled(BacktestRunner& runner)
      : IOrderExecutionListener(79), _runner(runner)
  {
  }

  std::vector<std::pair<OrderId, SymbolId>> named;

  void onOrderAccepted(const Order& order) override
  {
    _runner.onSignal(Signal::cancel(order.id));
  }
  void onOrderCanceled(const Order& order) override
  {
    _runner.onSignal(Signal::modify(order.id, Price::fromDouble(91.0), kOne));
  }
  void onOrderReplaceRejected(const Order&, const Order& order, const std::string&) override
  {
    named.emplace_back(order.id, order.symbol);
  }

 private:
  BacktestRunner& _runner;
};

}  // namespace

INSTANTIATE_TEST_SUITE_P(BothExecutors, ModifyOfAnOrderThatIsGone, ::testing::Bool(),
                         [](const auto& test)
                         { return test.param ? "TheHosts" : "BuiltIn"; });

TEST_P(ModifyOfAnOrderThatIsGone, NamesTheSymbolTheOrderWasSentWith)
{
  bench.sendAndCancel(Signal::limitBuy(5, kPrice, kOne, 1));
  bench.sendAndCancel(Signal::stopMarket(6, Side::SELL, kPrice, kOne, 2));
  const OrderId second = bench.sendOcoAndCancel(7, 3);
  bench.runner.onSignal(Signal::marketBuy(300, kOne, 4));
  for (int time = 0; time < 2; ++time)
  {
    EXPECT_EQ(bench.symbolOfModify(3), SymbolId{7});
    EXPECT_EQ(bench.symbolOfModify(second), SymbolId{7}) << "the second order of the OCO";
    EXPECT_EQ(bench.symbolOfModify(1), SymbolId{5});
    EXPECT_EQ(bench.symbolOfModify(4), SymbolId{300});
    EXPECT_EQ(bench.symbolOfModify(2), SymbolId{6});
    EXPECT_EQ(bench.symbolOfModify(99), kNoSymbol) << "never sent";
  }
  // Orders sent after a Modify, and the ones from before it.
  bench.sendAndCancel(Signal::limitSell(8, kPrice, kOne, 5));
  EXPECT_EQ(bench.symbolOfModify(1), SymbolId{5});
  EXPECT_EQ(bench.symbolOfModify(5), SymbolId{8});
  EXPECT_EQ(bench.symbolOfModify(second), SymbolId{7});
}

TEST_P(ModifyOfAnOrderThatIsGone, NamesTheLastSymbolOfAnIdSentTwice)
{
  bench.sendAndCancel(Signal::limitBuy(5, kPrice, kOne, 1));
  bench.sendAndCancel(Signal::limitBuy(6, kPrice, kOne, 1));
  EXPECT_EQ(bench.symbolOfModify(1), SymbolId{6});
  bench.sendAndCancel(Signal::limitBuy(7, kPrice, kOne, 1));
  EXPECT_EQ(bench.symbolOfModify(1), SymbolId{7});
  EXPECT_EQ(bench.symbolOfModify(1), SymbolId{7});
}

TEST_P(ModifyOfAnOrderThatIsGone, KnowsNothingOfTheRunBefore)
{
  bench.sendAndCancel(Signal::limitBuy(5, kPrice, kOne, 1));
  ASSERT_EQ(bench.symbolOfModify(1), SymbolId{5});
  bench.sendAndCancel(Signal::limitBuy(6, kPrice, kOne, 2));

  bench.runner.runBars({});

  EXPECT_EQ(bench.symbolOfModify(1), kNoSymbol) << "a Modify had asked for it";
  EXPECT_EQ(bench.symbolOfModify(2), kNoSymbol) << "no Modify had come after it";
  bench.sendAndCancel(Signal::limitBuy(8, kPrice, kOne, 1));
  EXPECT_EQ(bench.symbolOfModify(1), SymbolId{8});
}

TEST_P(ModifyOfAnOrderThatIsGone, NamesNoSymbolWhenAGateHeldTheOrderBack)
{
  RefusingRisk refusing;
  bench.runner.setRiskManager(&refusing);
  bench.runner.onSignal(Signal::limitBuy(5, kPrice, kOne, 1));
  bench.runner.onSignal(Signal::oco(6, Side::BUY, kPrice, Price::fromDouble(80.0), kOne, 2));
  bench.runner.setRiskManager(nullptr);
  EXPECT_EQ(bench.symbolOfModify(1), kNoSymbol);
  EXPECT_EQ(bench.symbolOfModify(2), kNoSymbol);
}

TEST_P(ModifyOfAnOrderThatIsGone, NamesItsSymbolWhenAGateHadItCancelled)
{
  CancellingRisk risk{bench.runner};
  bench.runner.onSignal(Signal::limitBuy(5, kPrice, kOne, 1));
  bench.runner.setRiskManager(&risk);
  EXPECT_EQ(bench.symbolOfModify(1), SymbolId{5});
}

TEST_P(ModifyOfAnOrderThatIsGone, NamesTheSymbolOfAnOrderTheRunnerGaveItsId)
{
  bench.runner.onSignal(Signal::limitBuy(5, kPrice, kOne, 1));
  bench.runner.onSignal(Signal::limitBuy(6, kPrice, kOne, 0));
  const OrderId given = bench.lastSent();
  ASSERT_NE(given, OrderId{0});
  bench.runner.onSignal(Signal::cancel(given));
  EXPECT_EQ(bench.symbolOfModify(given), SymbolId{6});
  EXPECT_EQ(bench.symbolOfModify(0), kNoSymbol) << "no order has this id";
}

TEST_P(ModifyOfAnOrderThatIsGone, NamesTheSymbolHoweverManyOrdersCameAfterIt)
{
  constexpr OrderId kOrders = 20'000;
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    bench.sendAndCancel(Signal::limitBuy(static_cast<SymbolId>(1 + id % 7), kPrice, kOne, id));
  }
  for (const OrderId id : {OrderId{1}, OrderId{2}, kOrders / 2, kOrders})
  {
    EXPECT_EQ(bench.symbolOfModify(id), static_cast<SymbolId>(1 + id % 7)) << "id " << id;
  }
}

// The callback of the last event of an order asks for the Modify, and that event
// comes before the signal that sent the order is done.
TEST(BacktestRunnerModify, NamesTheSymbolOfAnOrderThatEndsWhileItIsSent)
{
  BacktestRunner runner;
  ModifiesWhatIsCanceled strategy{runner};
  runner.addExecutionListener(&strategy);
  runner.onSignal(Signal::limitBuy(5, kPrice, kOne, 1));
  runner.onSignal(Signal::oco(6, Side::BUY, kPrice, Price::fromDouble(80.0), kOne, 2));
  ASSERT_EQ(strategy.named.size(), 3u);
  EXPECT_EQ(strategy.named[0], (std::pair{OrderId{1}, SymbolId{5}}));
  EXPECT_EQ(strategy.named[1].second, SymbolId{6});
  EXPECT_EQ(strategy.named[2].second, SymbolId{6});
}

// Few ids, so they are sent again and again, some while the last order under
// the id is still there.
TEST(BacktestRunnerModify, TheSymbolIsRightWhateverWasSentBefore)
{
  for (uint64_t seed = 1; seed <= 10; ++seed)
  {
    std::mt19937_64 rng(seed);
    test_support::PartialExecutor executor{{ExecutorCall::Cancel, ExecutorCall::CancelAll,
                                            ExecutorCall::Replace, ExecutorCall::SubmitOco}};
    BacktestRunner runner;
    runner.setExecutor(&executor);
    std::map<OrderId, SymbolId> sent;
    std::map<OrderId, SymbolId> working;  // a market order never is
    std::vector<OrderId> ids{1, 2, 3, 4, 5, 6, 7, 8};
    for (int step = 0; step < 2000; ++step)
    {
      const OrderId id = ids[rng() % ids.size()];
      const auto symbol = static_cast<SymbolId>(1 + rng() % 300);
      switch (rng() % 6)
      {
        case 0:
          runner.onSignal(Signal::limitBuy(symbol, kPrice, kOne, id));
          sent[id] = working[id] = symbol;
          break;
        case 1:
          runner.onSignal(Signal::marketSell(symbol, kOne, id));
          sent[id] = symbol;
          break;
        case 2:
        {
          runner.onSignal(Signal::oco(symbol, Side::SELL, kPrice, kPrice, kOne, id));
          const OrderId second = executor.ocos.back().order2.id;
          sent[id] = sent[second] = working[id] = working[second] = symbol;
          ids[rng() % ids.size()] = second;
          break;
        }
        case 3:
          runner.onSignal(Signal::cancel(id));
          working.erase(id);
          break;
        default:
        {
          runner.onSignal(Signal::modify(id, Price::fromDouble(91.0), kOne));
          const SymbolId expected = working.contains(id) ? working[id]
                                    : sent.contains(id)  ? sent[id]
                                                         : kNoSymbol;
          ASSERT_EQ(executor.replacements.back().symbol, expected)
              << "id " << id << ", seed " << seed << ", step " << step;
          break;
        }
      }
    }
  }
}

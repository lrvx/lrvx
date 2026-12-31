/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What a signal meets between the strategy that emits it and the venue, and
// what happens to a part that is swapped out while a signal is inside it.

#include "lrvx/live/signal_path.h"

#include "lrvx/run/trace_reader.h"
#include "lrvx/strategy/signal_order.h"
#include "lrvx/strategy/signal_refusal.h"
#include "support/captured_log.h"
#include "support/live_host_parts.h"
#include "support/partial_executor.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace lrvx;
using namespace lrvx::test_support;

constexpr SymbolId kSymbol = 5;
const Quantity kOne = Quantity::fromDouble(1.0);

Price price(double value) { return Price::fromDouble(value); }
Quantity quantity(double value) { return Quantity::fromDouble(value); }

Signal limitBuy(uint64_t n) { return Signal::limitBuy(kSymbol, price(100.0), kOne, orderIdOf(1, n)); }

// Keeps what it is asked to do.
class KeepingExecutor : public IOrderExecutor
{
 public:
  void submitOrder(const Order& order) override { orders.push_back(order); }
  void submitOCO(const OCOParams& params) override { ocos.push_back(params); }
  void replaceOrder(OrderId replaced, const Order& next) override
  {
    replacements.push_back(replaced);
    replacing.push_back(next);
  }
  void cancelOrder(OrderId id) override { cancelled.push_back(id); }
  void cancelAllOrders(SymbolId symbol) override { cancelledSymbols.push_back(symbol); }

  std::vector<Order> orders;
  std::vector<OCOParams> ocos;
  std::vector<OrderId> replacements;
  std::vector<Order> replacing;
  std::vector<OrderId> cancelled;
  std::vector<SymbolId> cancelledSymbols;
};

std::shared_ptr<run::TraceRecorder> traceInto(const std::filesystem::path& directory)
{
  std::filesystem::remove_all(directory);
  run::TraceRecorderOptions options;
  options.strategy_id = "signal-path-test";
  return std::make_shared<run::TraceRecorder>(directory.string(), std::move(options));
}

// The three gates, in the order they are asked.
struct GateSlot
{
  void (SignalPath::*set)(SignalPath::Gate);
  std::string token;
};
const std::vector<GateSlot> kGates = {
    {&SignalPath::setKillSwitch, "kill_switch"},
    {&SignalPath::setOrderValidator, "order_validator"},
    {&SignalPath::setRiskManager, "risk_manager"},
};

// The parts that are shown a signal and give no answer.
struct ObserverSlot
{
  void (SignalPath::*set)(SignalPath::Observer);
  std::string name;
};
const std::vector<ObserverSlot> kObservers = {
    {&SignalPath::setPnLTracker, "pnl tracker"},
    {&SignalPath::setStorageSink, "storage sink"},
};

struct Refused
{
  Signal signal;
  std::string token;
  std::string reason;
};

SignalRefusalHandler keepIn(std::vector<Refused>& refusals)
{
  return [&refusals](const SignalRefusal& refusal)
  {
    refusals.push_back({refusal.signal, std::string(refusal.token), refusal.reason});
  };
}

void expectEndsInToken(const std::string& reason, const std::string& token)
{
  EXPECT_TRUE(reason.ends_with("[" + token + "]")) << reason;
}

std::string line(const std::string& what, uint64_t which)
{
  return what + " " + std::to_string(which);
}

// A signal that needs one call of the executor besides submitOrder.
struct CallNeeded
{
  ExecutorCall call;
  Signal signal;
  std::string request;
  std::string missing;
};

// The Cancel and the Modify are of the order `id`, the OCO is a new one.
std::vector<CallNeeded> callsNeededBy(OrderId id)
{
  const OrderId ocoId = id + 1;
  const Signal oco = Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, ocoId);
  return {
      {ExecutorCall::Cancel, Signal::cancel(id), line("cancel", id), "does not implement cancel"},
      {ExecutorCall::Replace, Signal::modify(id, price(95.0), Quantity::fromDouble(5.0)),
       line("replace", id), "does not implement replace"},
      {ExecutorCall::SubmitOco, oco, line("submit oco", ocoId), "does not implement submit OCO"},
  };
}

// A path that keeps its orders on record for the executor that works them, or
// for a gate alone when on_signal does. The gate lets everything through.
class OrdersOnRecord : public testing::TestWithParam<ForwardedOrders::Route>
{
 protected:
  void SetUp() override
  {
    path.setRefusalHandler(keepIn(refusals));
    path.setRiskManager([this](const Signal& signal)
                        { asked.push_back(signal); return true; });
    if (hasExecutor())
    {
      path.setExecutor(executor);
    }
  }

  static bool hasExecutor() { return GetParam() == ForwardedOrders::Route::Executor; }
  void send(const Signal& signal)
  {
    path.send(signal, [this](const Signal& seen)
              { shown.push_back(seen); });
  }
  void fill(OrderId id, double quantity)
  {
    path.orders().countFill(id, Quantity::fromDouble(quantity));
  }
  bool onRecord(OrderId id) const { return path.orders().find(id).has_value(); }

  std::vector<Signal> asked;  // What the gate was put.
  std::vector<Signal> shown;  // What on_signal saw.
  std::vector<Refused> refusals;
  const std::shared_ptr<KeepingExecutor> executor = std::make_shared<KeepingExecutor>();
  SignalPath path;
};

INSTANTIATE_TEST_SUITE_P(SignalPath, OrdersOnRecord,
                         testing::Values(ForwardedOrders::Route::Executor,
                                         ForwardedOrders::Route::OnSignal),
                         [](const auto& route)
                         { return route.param == ForwardedOrders::Route::Executor
                                      ? "WithAnExecutor"
                                      : "WithAGateAlone"; });

}  // namespace

// The first gate closes the trace, and a closed trace takes nothing more: the
// signal is in it only if it was captured before any gate was asked.
TEST(SignalPath, ASignalTakesItsStepsInOrderOnTheThreadThatEmitsIt)
{
  const auto directory = std::filesystem::temp_directory_path() / "lrvx_signal_path_steps";
  const auto trace = traceInto(directory);
  Journal journal;
  std::vector<std::thread::id> threads;
  const auto step = [&](const std::string& name)
  {
    journal.add(name);
    threads.push_back(std::this_thread::get_id());
  };

  SignalPath path;
  path.setStorageSink([&](const Signal&)
                      { step("storage sink"); });
  path.setPnLTracker([&](const Signal&)
                     { step("pnl tracker"); });
  path.setExecutor(std::make_shared<JournalExecutor>(journal));
  path.startExecutor();
  path.setRiskManager([&](const Signal&)
                      { step("risk manager"); return true; });
  path.setOrderValidator([&](const Signal&)
                         { step("order validator"); return true; });
  path.setKillSwitch([&](const Signal&)
                     { trace->close(); step("kill switch"); return true; });
  path.setTraceRecorder(trace);
  path.setTraceFeedTsNs(777);

  const auto handler = path.handler([&](const Signal&)
                                    { step("on_signal"); });
  std::thread emitter([&]
                      { handler->onSignal(limitBuy(1)); });
  const auto emitterId = emitter.get_id();
  emitter.join();

  EXPECT_EQ(journal.lines(),
            (Lines{"executor start", "kill switch", "order validator", "risk manager",
                   "on_signal", "order " + std::to_string(orderIdOf(1, 1)), "pnl tracker",
                   "storage sink"}));
  EXPECT_EQ(threads, std::vector<std::thread::id>(threads.size(), emitterId));

  run::TraceReader reader(directory.string());
  const auto captured = reader.readAllSignals();
  ASSERT_EQ(captured.size(), 1u);
  EXPECT_EQ(captured[0].name, "limit");
  EXPECT_EQ(captured[0].feed_ts_ns, 777);
  std::filesystem::remove_all(directory);
}

TEST(SignalPath, ARefusalNamesTheGateAndTheSignalGoesNoFurther)
{
  for (size_t refusing = 0; refusing < kGates.size(); ++refusing)
  {
    SCOPED_TRACE(kGates[refusing].token);
    Journal journal;
    std::vector<Refused> refusals;
    SignalPath path;
    path.setRefusalHandler(keepIn(refusals));
    for (size_t i = 0; i < kGates.size(); ++i)
    {
      (path.*kGates[i].set)([&journal, i, refusing](const Signal&)
                            { journal.add(kGates[i].token); return i != refusing; });
    }
    path.setExecutor(std::make_shared<JournalExecutor>(journal));
    path.setPnLTracker([&](const Signal&)
                       { journal.add("pnl tracker"); });
    path.setStorageSink([&](const Signal&)
                        { journal.add("storage sink"); });

    path.send(limitBuy(7), [&](const Signal&)
              { journal.add("on_signal"); });

    Lines asked;
    for (size_t i = 0; i <= refusing; ++i)
    {
      asked.push_back(kGates[i].token);
    }
    EXPECT_EQ(journal.lines(), asked);
    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].token, kGates[refusing].token);
    EXPECT_EQ(refusals[0].signal.type, SignalType::Limit);
    EXPECT_EQ(refusals[0].signal.orderId, orderIdOf(1, 7));
    expectEndsInToken(refusals[0].reason, kGates[refusing].token);
  }
}

TEST(SignalPath, AModifyOfAnUnknownOrderIsRefusedAsOne)
{
  std::vector<Refused> refusals;
  const auto executor = std::make_shared<KeepingExecutor>();
  SignalPath path;
  path.setRefusalHandler(keepIn(refusals));
  path.setExecutor(executor);

  path.send(Signal::modify(orderIdOf(1, 404), price(101.0), kOne), {});

  ASSERT_EQ(refusals.size(), 1u);
  EXPECT_EQ(refusals[0].token, "unknown_order");
  EXPECT_EQ(refusals[0].signal.type, SignalType::Modify);
  EXPECT_EQ(refusals[0].signal.orderId, orderIdOf(1, 404));
  expectEndsInToken(refusals[0].reason, "unknown_order");
  EXPECT_TRUE(executor->replacements.empty());
}

// A Modify itself names neither: without them the caller could not tell what
// was refused.
TEST(SignalPath, ARefusedModifyCarriesTheSymbolAndTheSideOfItsOrder)
{
  std::vector<Refused> refusals;
  SignalPath path;
  path.setRefusalHandler(keepIn(refusals));
  path.setExecutor(std::make_shared<KeepingExecutor>());
  const OrderId id = orderIdOf(1, 1);
  path.send(Signal::limitSell(kSymbol, price(100.0), kOne, id), {});
  path.setRiskManager([](const Signal&)
                      { return false; });

  path.send(Signal::modify(id, price(90.0), kOne), {});

  ASSERT_EQ(refusals.size(), 1u);
  EXPECT_EQ(refusals[0].token, "risk_manager");
  EXPECT_EQ(refusals[0].signal.type, SignalType::Modify);
  EXPECT_EQ(refusals[0].signal.orderId, id);
  EXPECT_EQ(refusals[0].signal.symbol, kSymbol);
  EXPECT_EQ(refusals[0].signal.side, Side::SELL);
}

TEST(SignalPath, WithoutARefusalHandlerEveryReasonIsLoggedAsAWarning)
{
  CapturedLog log;
  SignalPath path;
  path.setExecutor(std::make_shared<KeepingExecutor>());
  path.send(Signal::modify(orderIdOf(1, 404), price(101.0), kOne), {});
  for (const GateSlot& gate : kGates)
  {
    (path.*gate.set)([](const Signal&)
                     { return false; });
    path.send(limitBuy(1), {});
    (path.*gate.set)({});
  }

  path.setExecutor(std::make_shared<PartialExecutor>(std::initializer_list<ExecutorCall>{}));
  path.send(Signal::cancel(orderIdOf(1, 1)), {});

  const auto warnings = log.warnings();
  ASSERT_EQ(warnings.size(), 5u);
  expectEndsInToken(warnings[0], "unknown_order");
  for (size_t i = 0; i < kGates.size(); ++i)
  {
    expectEndsInToken(warnings[i + 1], kGates[i].token);
  }
  expectEndsInToken(warnings[4], "unsupported_by_executor");
  EXPECT_TRUE(log.errors().empty());
}

TEST(SignalPath, AnEmptyFunctionOrANullPointerDetachesAPart)
{
  const auto directory = std::filesystem::temp_directory_path() / "lrvx_signal_path_detach";
  const auto trace = traceInto(directory);
  std::vector<Refused> refusals;
  int observed = 0;
  int shown = 0;
  const auto executor = std::make_shared<KeepingExecutor>();
  SignalPath path;
  path.setRefusalHandler(keepIn(refusals));
  for (const GateSlot& gate : kGates)
  {
    (path.*gate.set)([](const Signal&)
                     { return false; });
  }
  path.setPnLTracker([&](const Signal&)
                     { ++observed; });
  path.setStorageSink([&](const Signal&)
                      { ++observed; });
  path.setExecutor(executor);
  path.setTraceRecorder(trace);

  for (const GateSlot& gate : kGates)
  {
    (path.*gate.set)({});
  }
  path.setPnLTracker({});
  path.setStorageSink({});
  path.setExecutor(nullptr);
  path.setTraceRecorder(nullptr);
  path.handler([&](const Signal&)
               { ++shown; })
      ->onSignal(limitBuy(1));
  path.handler({})->onSignal(limitBuy(2));
  trace->close();

  EXPECT_EQ(shown, 1);
  EXPECT_TRUE(refusals.empty());
  EXPECT_EQ(observed, 0);
  EXPECT_TRUE(executor->orders.empty());
  EXPECT_EQ(path.traceRecorder(), nullptr);
  EXPECT_TRUE(run::TraceReader(directory.string()).readAllSignals().empty());
  std::filesystem::remove_all(directory);
}

TEST(SignalPath, TheExecutorGetsEveryTermOfTheOrder)
{
  const auto executor = std::make_shared<KeepingExecutor>();
  SignalPath path;
  path.setExecutor(executor);

  Signal stop = Signal::stopLimit(kSymbol, Side::SELL, price(95.0), price(94.5),
                                  Quantity::fromDouble(2.0), orderIdOf(1, 1));
  stop.withTimeInForce(TimeInForce::GTD).withReduceOnly();
  path.send(stop, {});
  Signal quote = limitBuy(2);
  quote.withTimeInForce(TimeInForce::FOK).withPostOnly();
  path.send(quote, {});
  Signal trailing = Signal::trailingStopPercent(kSymbol, Side::SELL, 150, kOne, orderIdOf(1, 3));
  trailing.trailingOffset = price(1.25);
  path.send(trailing, {});

  ASSERT_EQ(executor->orders.size(), 3u);
  const Order& first = executor->orders[0];
  EXPECT_EQ(first.id, orderIdOf(1, 1));
  EXPECT_EQ(first.type, OrderType::STOP_LIMIT);
  EXPECT_EQ(first.symbol, kSymbol);
  EXPECT_EQ(first.side, Side::SELL);
  EXPECT_EQ(first.price, price(94.5));
  EXPECT_EQ(first.triggerPrice, price(95.0));
  EXPECT_EQ(first.quantity, Quantity::fromDouble(2.0));
  EXPECT_EQ(first.timeInForce, TimeInForce::GTD);
  EXPECT_EQ(first.flags.reduceOnly, 1);
  EXPECT_EQ(first.flags.postOnly, 0);
  const Order& second = executor->orders[1];
  EXPECT_EQ(second.type, OrderType::LIMIT);
  EXPECT_EQ(second.timeInForce, TimeInForce::FOK);
  EXPECT_EQ(second.flags.reduceOnly, 0);
  EXPECT_EQ(second.flags.postOnly, 1);
  const Order& third = executor->orders[2];
  EXPECT_EQ(third.type, OrderType::TRAILING_STOP);
  EXPECT_EQ(third.trailingCallbackRate, 150);
  EXPECT_EQ(third.trailingOffset, price(1.25));
}

TEST(SignalPath, AnOcoReachesTheExecutorAsTwoLinkedLimitOrders)
{
  const auto executor = std::make_shared<KeepingExecutor>();
  SignalPath path;
  path.setExecutor(executor);
  Signal oco = Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0),
                           Quantity::fromDouble(3.0), orderIdOf(1, 1));
  oco.withTimeInForce(TimeInForce::GTD).withReduceOnly();

  path.send(oco, {});

  EXPECT_TRUE(executor->orders.empty());
  ASSERT_EQ(executor->ocos.size(), 1u);
  const auto& [first, second] = executor->ocos[0];
  EXPECT_EQ(first.id, orderIdOf(1, 1));
  EXPECT_EQ(first.price, price(110.0));
  EXPECT_EQ(second.price, price(90.0));
  for (const Order* leg : {&first, &second})
  {
    SCOPED_TRACE(leg == &first ? "first leg" : "second leg");
    EXPECT_EQ(leg->type, OrderType::LIMIT);
    EXPECT_EQ(leg->triggerPrice, Price{});
    EXPECT_EQ(leg->symbol, kSymbol);
    EXPECT_EQ(leg->side, Side::SELL);
    EXPECT_EQ(leg->quantity, Quantity::fromDouble(3.0));
    EXPECT_EQ(leg->timeInForce, TimeInForce::GTD);
    EXPECT_EQ(leg->flags.reduceOnly, 1);
  }
  EXPECT_EQ(second.id >> 32, kRunnerOrderIdSubscriber) << "no strategy can issue the same id";
  EXPECT_EQ(path.orders().issuerOf(second.id), path.orders().issuerOf(first.id));
}

TEST_P(OrdersOnRecord, AModifyIsPutToTheGateAsTheOrderItWouldBecome)
{
  const OrderId id = orderIdOf(1, 1);
  send(Signal::limitSell(kSymbol, price(100.0), kOne, id)
           .withTimeInForce(TimeInForce::GTD)
           .withPostOnly());
  asked.clear();

  send(Signal::modify(id, price(101.0), quantity(2.0)));

  ASSERT_EQ(asked.size(), 1u);
  EXPECT_EQ(asked[0].type, SignalType::Limit);
  EXPECT_EQ(asked[0].orderId, id);
  EXPECT_EQ(asked[0].symbol, kSymbol);
  EXPECT_EQ(asked[0].side, Side::SELL);
  EXPECT_EQ(asked[0].price, price(101.0));
  EXPECT_EQ(asked[0].quantity, quantity(2.0));
  EXPECT_EQ(asked[0].timeInForce, TimeInForce::GTD);
  EXPECT_TRUE(asked[0].postOnly);
}

TEST_P(OrdersOnRecord, AModifyToNoMoreThanIsLeftAtTheSamePriceIsNotPutToTheGate)
{
  const OrderId id = orderIdOf(1, 1);
  const auto asksFor = [&](double newPrice, double newQuantity)
  {
    asked.clear();
    send(Signal::modify(id, price(newPrice), quantity(newQuantity)));
    return !asked.empty();
  };
  send(limitBuy(1));
  fill(id, 0.2);
  fill(id, 0.3);
  EXPECT_TRUE(asksFor(100.0, 0.6)) << "0.5 is left";
  // The order is for 0.6 now, and its fills are counted from here on.
  EXPECT_FALSE(asksFor(100.0, 0.6));
  fill(id, 0.2);
  EXPECT_FALSE(asksFor(100.0, 0.4));
  EXPECT_TRUE(asksFor(99.0, 0.4));
  EXPECT_TRUE(refusals.empty());
}

TEST_P(OrdersOnRecord, AModifyOfAStopMovesItsTrigger)
{
  const OrderId id = orderIdOf(1, 1);
  send(Signal::stopMarket(kSymbol, Side::SELL, price(90.0), kOne, id));
  asked.clear();

  send(Signal::modify(id, price(90.0), kOne));
  EXPECT_TRUE(asked.empty()) << "it works at its trigger, which stays";
  send(Signal::modify(id, price(91.0), kOne));

  ASSERT_EQ(asked.size(), 1u);
  EXPECT_EQ(asked[0].type, SignalType::StopMarket);
  EXPECT_EQ(asked[0].triggerPrice, price(91.0));
}

// Nothing that only takes risk off can be held up by a gate.
TEST_P(OrdersOnRecord, NeitherAReduceOnlyOrderNorACancelIsPutToTheGate)
{
  const OrderId id = orderIdOf(1, 1);
  send(limitBuy(1).withReduceOnly());
  send(Signal::modify(id, price(101.0), quantity(2.0)));
  send(Signal::cancel(id));
  send(Signal::cancelAll(kSymbol));
  EXPECT_TRUE(asked.empty());
  EXPECT_EQ(shown.size(), 4u);
}

TEST_P(OrdersOnRecord, ACancelTakesItsOrderOffAndACancelAllThoseOfItsSymbol)
{
  constexpr SymbolId other = kSymbol + 1;
  send(limitBuy(1));
  send(limitBuy(2));
  send(Signal::limitBuy(other, price(50.0), kOne, orderIdOf(1, 3)));

  send(Signal::cancel(orderIdOf(1, 1)));
  EXPECT_FALSE(onRecord(orderIdOf(1, 1)));
  EXPECT_TRUE(onRecord(orderIdOf(1, 2)));
  send(Signal::cancelAll(kSymbol));
  EXPECT_FALSE(onRecord(orderIdOf(1, 2)));
  EXPECT_TRUE(onRecord(orderIdOf(1, 3)));

  if (hasExecutor())
  {
    EXPECT_EQ(executor->cancelled, std::vector<OrderId>{orderIdOf(1, 1)});
    EXPECT_EQ(executor->cancelledSymbols, std::vector<SymbolId>{kSymbol});
  }
}

TEST_P(OrdersOnRecord, OnlyAnOrderThatCanRestIsThere)
{
  const auto rests = [this](Signal signal, TimeInForce timeInForce)
  {
    send(signal.withTimeInForce(timeInForce));
    return onRecord(signal.orderId);
  };
  const Signal oco =
      Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, orderIdOf(1, 1));
  EXPECT_FALSE(rests(Signal::marketBuy(kSymbol, kOne, orderIdOf(1, 2)), TimeInForce::GTC));
  for (const TimeInForce answeredAtOnce : {TimeInForce::IOC, TimeInForce::FOK})
  {
    EXPECT_FALSE(rests(limitBuy(3), answeredAtOnce));
    EXPECT_FALSE(rests(oco, answeredAtOnce));
  }
  EXPECT_TRUE(rests(limitBuy(4), TimeInForce::GTD));
  EXPECT_TRUE(rests(limitBuy(5), TimeInForce::POST_ONLY));
  EXPECT_TRUE(rests(oco, TimeInForce::GTC));
}

// The order goes while its Modify is with the gate: what the gate said yes to
// is gone, and must not come back.
TEST_P(OrdersOnRecord, AModifyOfAnOrderThatClosesWhileItIsJudgedIsRefused)
{
  const OrderId id = orderIdOf(1, 1);
  send(limitBuy(1));
  shown.clear();
  path.setRiskManager([&](const Signal&)
                      { path.orders().erase(id); return true; });

  send(Signal::modify(id, price(101.0), kOne));

  ASSERT_EQ(refusals.size(), 1u);
  EXPECT_EQ(refusals[0].token, "unknown_order");
  EXPECT_FALSE(onRecord(id));
  EXPECT_TRUE(executor->replacements.empty());
  EXPECT_EQ(shown.size(), hasExecutor() ? 1u : 0u);
}

TEST(SignalPath, AModifyReachesTheExecutorAsTheWholeOrderOnItsNewTerms)
{
  const auto executor = std::make_shared<KeepingExecutor>();
  SignalPath path;
  path.setExecutor(executor);
  const OrderId id = orderIdOf(1, 1);
  Signal placed = Signal::stopLimit(kSymbol, Side::SELL, price(95.0), price(94.5), kOne, id);
  placed.withTimeInForce(TimeInForce::GTD).withReduceOnly();
  path.send(placed, {});
  path.orders().countFill(id, quantity(0.4));

  path.send(Signal::modify(id, price(94.0), quantity(3.0)), {});

  ASSERT_EQ(executor->replacements, std::vector<OrderId>{id});
  const Order& next = executor->replacing[0];
  EXPECT_EQ(next.id, id);
  EXPECT_EQ(next.type, OrderType::STOP_LIMIT);
  EXPECT_EQ(next.symbol, kSymbol);
  EXPECT_EQ(next.side, Side::SELL);
  EXPECT_EQ(next.price, price(94.0));
  EXPECT_EQ(next.triggerPrice, price(95.0));
  EXPECT_EQ(next.quantity, quantity(3.0));
  EXPECT_EQ(next.filledQuantity, Quantity{});
  EXPECT_EQ(next.timeInForce, TimeInForce::GTD);
  EXPECT_EQ(next.flags.reduceOnly, 1);
  EXPECT_EQ(path.orders().find(id)->price, price(94.0)) << "the next Modify starts from here";
}

// An executor that fills an order, or an on_signal that cancels it, from
// inside the call finds it there.
TEST(SignalPath, AnOrderIsOnRecordBeforeAnybodyIsHandedIt)
{
  class LookingExecutor : public IOrderExecutor
  {
   public:
    LookingExecutor(const ForwardedOrders& orders, std::vector<bool>& found)
        : _orders(orders), _found(found)
    {
    }
    void submitOrder(const Order& order) override { look(order.id); }
    void submitOCO(const OCOParams& params) override
    {
      look(params.order1.id);
      look(params.order2.id);
    }

   private:
    void look(OrderId id) { _found.push_back(_orders.find(id).has_value()); }

    const ForwardedOrders& _orders;
    std::vector<bool>& _found;
  };

  std::vector<bool> found;
  SignalPath path;
  path.setKillSwitch([](const Signal&)
                     { return true; });
  path.send(limitBuy(1), [&](const Signal& signal)
            { found.push_back(path.orders().find(signal.orderId).has_value()); });
  path.setExecutor(std::make_shared<LookingExecutor>(path.orders(), found));
  path.send(limitBuy(2), {});
  path.send(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, orderIdOf(1, 3)),
            {});
  EXPECT_EQ(found, std::vector<bool>(4, true));
}

TEST(SignalPath, TheTwoLegsOfAnOcoLeaveTheRecordTogether)
{
  const auto executor = std::make_shared<KeepingExecutor>();
  SignalPath path;
  path.setExecutor(executor);
  const std::vector<std::function<void(const OCOParams&)>> endings = {
      [&](const OCOParams& legs)
      { path.orders().erase(legs.order1.id); },
      [&](const OCOParams& legs)
      { path.orders().erase(legs.order2.id); },
      [&](const OCOParams& legs)
      { path.send(Signal::cancel(legs.order1.id), {}); },
      [&](const OCOParams& legs)
      { path.send(Signal::cancel(legs.order2.id), {}); },
  };
  // A leg with new terms is still tied to the other one.
  const std::vector<std::function<void(const OCOParams&)>> changes = {
      [](const OCOParams&) {},
      [&](const OCOParams& legs)
      { path.send(Signal::modify(legs.order1.id, price(111.0), kOne), {}); },
      [&](const OCOParams& legs)
      { path.send(Signal::modify(legs.order2.id, price(91.0), kOne), {}); },
  };
  const auto onRecord = [&](OrderId id)
  { return path.orders().find(id).has_value(); };
  const Signal plain = limitBuy(1);
  path.send(plain, {});
  uint64_t n = plain.orderId;
  const auto sendOco = [&]
  {
    path.send(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, ++n), {});
    return executor->ocos.back();
  };
  for (size_t change = 0; change < changes.size(); ++change)
  {
    for (size_t ending = 0; ending < endings.size(); ++ending)
    {
      SCOPED_TRACE(testing::Message() << "change " << change << ", ending " << ending);
      const OCOParams legs = sendOco();
      changes[change](legs);
      EXPECT_TRUE(onRecord(legs.order1.id));
      EXPECT_TRUE(onRecord(legs.order2.id));
      endings[ending](legs);
      EXPECT_FALSE(onRecord(legs.order1.id));
      EXPECT_FALSE(onRecord(legs.order2.id));
      EXPECT_TRUE(onRecord(plain.orderId));
    }
  }
  EXPECT_EQ(executor->replacements.size(), 2 * endings.size());
  EXPECT_EQ(executor->cancelled.size(), 2 * changes.size()) << "the venue is told of one leg only";

  const OCOParams legs = sendOco();
  path.send(Signal::cancelAll(kSymbol), {});
  for (const OrderId id : {legs.order1.id, legs.order2.id, plain.orderId})
  {
    EXPECT_FALSE(onRecord(id)) << id;
  }
}

TEST(SignalPath, WithoutAnExecutorTheRecordLastsFromTheFirstGateToTheLast)
{
  const auto yes = [](const Signal&)
  { return true; };
  const auto onRecord = [](const SignalPath& path, uint64_t n)
  { return path.orders().find(orderIdOf(1, n)).has_value(); };
  SignalPath path;
  path.send(limitBuy(1), {});
  path.setKillSwitch(yes);
  EXPECT_FALSE(onRecord(path, 1)) << "no gate watched when it was sent";

  path.send(limitBuy(2), {});
  path.setRiskManager(yes);
  path.setKillSwitch({});
  path.setExecutor(nullptr);
  EXPECT_TRUE(onRecord(path, 2));
  path.setRiskManager({});
  EXPECT_FALSE(onRecord(path, 2));
}

TEST(SignalPath, EveryExecutorStartsTheRecordOverAndNoGateDoesUnderIt)
{
  const auto yes = [](const Signal&)
  { return true; };
  const auto onRecord = [](const SignalPath& path, uint64_t n)
  { return path.orders().find(orderIdOf(1, n)).has_value(); };
  SignalPath path;
  path.setKillSwitch(yes);
  path.send(limitBuy(1), {});
  path.setExecutor(std::make_shared<KeepingExecutor>());
  EXPECT_FALSE(onRecord(path, 1));

  path.send(limitBuy(2), {});
  path.setKillSwitch({});
  path.setKillSwitch(yes);
  EXPECT_TRUE(onRecord(path, 2));
  path.setExecutor(std::make_shared<KeepingExecutor>());
  EXPECT_FALSE(onRecord(path, 2));

  path.send(limitBuy(3), {});
  path.setExecutor(nullptr);
  EXPECT_FALSE(onRecord(path, 3));
  path.send(limitBuy(4), {});
  EXPECT_TRUE(onRecord(path, 4)) << "for the gate, which judges what on_signal works";
}

TEST(SignalPath, TheExecutorThatIsAttachedAgainStillHasItsOrdersOnRecord)
{
  SignalPath path;
  const auto executor = std::make_shared<KeepingExecutor>();
  path.setExecutor(executor);
  path.send(limitBuy(1), {});

  path.setExecutor(executor);
  path.send(Signal::modify(orderIdOf(1, 1), price(101.0), kOne), {});
  ASSERT_EQ(executor->replacing.size(), 1u);
  EXPECT_EQ(executor->replacing[0].price, price(101.0));
}

// An order sets out for an executor or for on_signal, and by the time it is
// put on record that may no longer be who works it.
TEST(ForwardedOrders, AnOrderIsKeptOnlyForWhoeverWorksTheOrdersNow)
{
  using Route = ForwardedOrders::Route;
  ForwardedOrders orders;
  uint64_t n = 0;
  const auto keeps = [&](Route route)
  {
    const Order order = orderFromSignal(limitBuy(++n));
    orders.put(route, order);
    return orders.find(order.id).has_value();
  };
  EXPECT_FALSE(keeps(Route::Executor));
  EXPECT_FALSE(keeps(Route::OnSignal));
  orders.changeGate(ForwardedOrders::kRiskManager, true, [] {});
  EXPECT_FALSE(keeps(Route::Executor));
  EXPECT_TRUE(keeps(Route::OnSignal));
  orders.changeExecutor(true, [] {});
  EXPECT_TRUE(keeps(Route::Executor));
  EXPECT_FALSE(keeps(Route::OnSignal));
}

// setSlot is the moment signals begin or cease to find the part, so what is
// done inside it stands for a signal of another thread at that moment.
TEST(ForwardedOrders, TheRecordIsKeptBeforeAPartIsFoundAndUntilItNoLongerIs)
{
  using Route = ForwardedOrders::Route;
  const Order first = orderFromSignal(limitBuy(1));
  const Order second = orderFromSignal(limitBuy(2));
  ForwardedOrders orders;

  orders.changeGate(ForwardedOrders::kRiskManager, true, [&]
                    { orders.put(Route::OnSignal, first); });
  EXPECT_TRUE(orders.find(first.id).has_value());
  orders.changeGate(ForwardedOrders::kRiskManager, false, [&]
                    { EXPECT_TRUE(orders.find(first.id).has_value()); });
  EXPECT_FALSE(orders.find(first.id).has_value());
  orders.changeExecutor(true, [&]
                        { orders.put(Route::Executor, second); });
  EXPECT_TRUE(orders.find(second.id).has_value());
}

TEST(ForwardedOrders, ASecondLegIsItsStrategysAndEveryOtherIdNamesItsOwn)
{
  ForwardedOrders orders;
  const OrderId ofThird = orders.nextLegId(orderIdOf(3, 7));
  const OrderId ofFifth = orders.nextLegId(orderIdOf(5, 7));
  EXPECT_EQ(ofThird, kRunnerOrderIdBase + 1);
  EXPECT_EQ(ofFifth, kRunnerOrderIdBase + 2);
  EXPECT_EQ(orders.issuerOf(ofThird), 3u);
  EXPECT_EQ(orders.issuerOf(ofFifth), 5u);

  EXPECT_EQ(orders.issuerOf(orderIdOf(3, 7)), 3u);
  EXPECT_EQ(orders.issuerOf(kRunnerOrderIdBase), kRunnerOrderIdSubscriber);
  EXPECT_EQ(orders.issuerOf(ofFifth + 1), kRunnerOrderIdSubscriber) << "not given out yet";
  EXPECT_EQ(orders.issuerOf(kExplicitFillOrderIdBase + 1), kExplicitFillOrderIdSubscriber);
}

TEST(ForwardedOrders, FillsAreCountedUpToTheWholeQuantity)
{
  ForwardedOrders orders;
  orders.changeExecutor(true, [] {});
  const Order order = orderFromSignal(limitBuy(1));
  orders.put(ForwardedOrders::Route::Executor, order);
  const auto filledAfter = [&](double reported)
  {
    orders.countFill(order.id, quantity(reported));
    return orders.find(order.id)->filledQuantity;
  };
  EXPECT_EQ(filledAfter(0.25), quantity(0.25));
  EXPECT_EQ(filledAfter(-0.25), quantity(0.25));
  EXPECT_EQ(filledAfter(0.5), quantity(0.75));
  EXPECT_EQ(filledAfter(5.0), kOne);
}

TEST(SignalPath, AReasonNamesTheSignalItsOrderItsSymbolAndTheGate)
{
  std::vector<Refused> refusals;
  SignalPath path;
  path.setRefusalHandler(keepIn(refusals));
  path.setOrderValidator([](const Signal&)
                         { return false; });
  const Signal signal = Signal::limitBuy(kSymbol, price(100.0), kOne, 42);
  path.send(signal, {});

  ASSERT_EQ(refusals.size(), 1u);
  EXPECT_EQ(refusals[0].reason,
            "emit: limit signal for order 42 on symbol 5 was dropped by the order validator; it "
            "reached neither on_signal nor the executor [order_validator]");
  EXPECT_EQ(droppedSignalReason(signal, "risk manager", "risk_manager", "too large", "it is gone"),
            "emit: limit signal for order 42 on symbol 5 was dropped by the risk manager (too "
            "large); it is gone [risk_manager]");
}

// The executor and the gate below are let go of by everybody but the call that
// is inside them.
TEST(SignalPath, AReplacedExecutorOutlivesTheCallThatIsInsideIt)
{
  class HeldExecutor : public IOrderExecutor
  {
   public:
    HeldExecutor(HeldCall& call, OrderId& finished) : _call(call), _finished(finished) {}
    void submitOrder(const Order& order) override
    {
      _call.hold();
      _finished = order.id + _offset;
    }

   private:
    HeldCall& _call;
    OrderId& _finished;
    // Read after the hold: gone if the executor is.
    OrderId _offset{1000};
  };

  HeldCall call;
  OrderId finished = 0;
  SignalPath path;
  auto replaced = std::make_shared<HeldExecutor>(call, finished);
  const std::weak_ptr<HeldExecutor> watched = replaced;
  path.setExecutor(std::move(replaced));
  std::thread emitter([&]
                      { path.send(limitBuy(1), {}); });
  call.waitUntilEntered();

  const auto next = std::make_shared<KeepingExecutor>();
  path.setExecutor(next);
  EXPECT_FALSE(watched.expired());
  path.send(limitBuy(2), {});

  call.release();
  emitter.join();
  EXPECT_EQ(finished, orderIdOf(1, 1) + 1000);
  EXPECT_TRUE(watched.expired());
  ASSERT_EQ(next->orders.size(), 1u);
  EXPECT_EQ(next->orders[0].id, orderIdOf(1, 2));
}

TEST(SignalPath, AReplacedGateOutlivesTheCallThatIsInsideItAndItsAnswerCounts)
{
  for (const GateSlot& gate : kGates)
  {
    SCOPED_TRACE(gate.token);
    HeldCall call;
    std::vector<Refused> refusals;
    int shown = 0;
    SignalPath path;
    path.setRefusalHandler(keepIn(refusals));
    auto answer = std::make_shared<bool>(false);
    const std::weak_ptr<bool> watched = answer;
    (path.*gate.set)([&call, answer = std::move(answer)](const Signal&)
                     { call.hold(); return *answer; });
    std::thread emitter([&]
                        { path.send(limitBuy(1), {}); });
    call.waitUntilEntered();

    (path.*gate.set)([](const Signal&)
                     { return true; });
    EXPECT_FALSE(watched.expired());
    path.send(limitBuy(2), [&](const Signal&)
              { ++shown; });

    call.release();
    emitter.join();
    EXPECT_TRUE(watched.expired());
    EXPECT_EQ(shown, 1);
    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].signal.orderId, orderIdOf(1, 1));
  }
}

TEST(SignalPath, ADetachedObserverOutlivesTheCallThatIsInsideIt)
{
  for (const ObserverSlot& observer : kObservers)
  {
    SCOPED_TRACE(observer.name);
    HeldCall call;
    int seen = 0;
    SignalPath path;
    auto step = std::make_shared<int>(1);
    const std::weak_ptr<int> watched = step;
    (path.*observer.set)([&, step = std::move(step)](const Signal&)
                         { call.hold(); seen += *step; });
    std::thread emitter([&]
                        { path.send(limitBuy(1), {}); });
    call.waitUntilEntered();

    (path.*observer.set)({});
    EXPECT_FALSE(watched.expired());
    path.send(limitBuy(2), {});

    call.release();
    emitter.join();
    EXPECT_TRUE(watched.expired());
    EXPECT_EQ(seen, 1);
  }
}

// Every observer counts the calls inside it, and tells when it is destroyed
// before the last of them is out.
TEST(SignalPath, ObserversComeAndGoWhileSignalsAreSent)
{
  constexpr int kSenders = 4;
  constexpr int kSwappers = 4;
  constexpr int kSwaps = 20000;

  struct Watched
  {
    Watched(std::shared_ptr<std::atomic<int>> calls, std::atomic<int>& destroyed)
        : inside(std::move(calls)), cutShort(destroyed)
    {
    }
    Watched(const Watched&) = delete;
    Watched& operator=(const Watched&) = delete;
    ~Watched() { cutShort += inside->load() != 0; }

    std::shared_ptr<std::atomic<int>> inside;
    std::atomic<int>& cutShort;
  };

  std::atomic<int> cutShort{0};
  std::atomic<int> calls{0};
  std::atomic<bool> swapped{false};
  const auto observer = [&]() -> SignalPath::Observer
  {
    auto watched = std::make_shared<Watched>(std::make_shared<std::atomic<int>>(0), cutShort);
    return [&calls, watched = std::move(watched)](const Signal&)
    {
      const auto inside = watched->inside;
      ++*inside;
      ++calls;
      std::this_thread::yield();
      --*inside;
    };
  };

  SignalPath path;
  std::vector<std::thread> senders;
  for (int i = 0; i < kSenders; ++i)
  {
    senders.emplace_back(
        [&]
        {
          while (!swapped)
          {
            path.send(limitBuy(1), {});
          }
        });
  }
  std::vector<std::thread> swappers;
  for (int i = 0; i < kSwappers; ++i)
  {
    swappers.emplace_back(
        [&, set = kObservers[i % kObservers.size()].set]
        {
          for (int swap = 0; swap < kSwaps; ++swap)
          {
            (path.*set)(observer());
            (path.*set)({});
          }
        });
  }
  for (std::thread& swapper : swappers)
  {
    swapper.join();
  }
  swapped = true;
  for (std::thread& sender : senders)
  {
    sender.join();
  }

  EXPECT_GT(calls.load(), 0);
  EXPECT_EQ(cutShort.load(), 0);
}

TEST(SignalPath, AnExecutorThatSaysNothingIsTakenToImplementEveryCall)
{
  const KeepingExecutor executor;
  for (const ExecutorCall call : {ExecutorCall::Cancel, ExecutorCall::CancelAll,
                                  ExecutorCall::Replace, ExecutorCall::SubmitOco})
  {
    EXPECT_TRUE(executor.implements(call)) << static_cast<int>(call);
  }
}

// The record is what a later Modify is made from and what a cancel-all goes
// by: it must not say that an order was cancelled, changed or placed when the
// venue was not told. Everyone but the executor sees the signal all the same.
TEST(SignalPath, ACallTheExecutorLeavesOutIsRefusedAndTheRecordStays)
{
  const OrderId id = orderIdOf(1, 1);
  for (const CallNeeded& needed : callsNeededBy(id))
  {
    SCOPED_TRACE(needed.missing);
    const auto executor = std::make_shared<PartialExecutor>(
        std::initializer_list<ExecutorCall>{ExecutorCall::Cancel, ExecutorCall::CancelAll,
                                            ExecutorCall::Replace, ExecutorCall::SubmitOco});
    executor->implemented.erase(needed.call);
    SignalPath path;
    path.setExecutor(executor);
    path.send(limitBuy(1), {});
    ASSERT_EQ(executor->takeAsked(), Lines{line("submit", id)});

    Journal seen;
    std::vector<Refused> refusals;
    path.setRefusalHandler(
        [&, keep = keepIn(refusals)](const SignalRefusal& refusal)
        {
          seen.add("refusal");
          keep(refusal);
        });
    path.setPnLTracker([&](const Signal&)
                       { seen.add("pnl tracker"); });
    path.setStorageSink([&](const Signal&)
                        { seen.add("storage sink"); });
    const auto onSignal = [&](const Signal&)
    { seen.add("on_signal"); };

    path.send(needed.signal, onSignal);

    EXPECT_TRUE(executor->takeAsked().empty());
    EXPECT_EQ(seen.lines(), (Lines{"on_signal", "refusal", "pnl tracker", "storage sink"}));
    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].token, "unsupported_by_executor");
    EXPECT_EQ(refusals[0].signal.type, needed.signal.type);
    EXPECT_EQ(refusals[0].signal.orderId, needed.signal.orderId);
    EXPECT_NE(refusals[0].reason.find(needed.missing), std::string::npos) << refusals[0].reason;
    expectEndsInToken(refusals[0].reason, "unsupported_by_executor");
    EXPECT_EQ(path.orders().idsOf(kSymbol), std::vector<OrderId>{id});
    const auto onRecord = path.orders().find(id);
    ASSERT_TRUE(onRecord.has_value());
    EXPECT_EQ(onRecord->price, price(100.0));
    EXPECT_EQ(onRecord->quantity, kOne);

    executor->implemented.insert(needed.call);
    path.send(needed.signal, onSignal);

    EXPECT_EQ(executor->takeAsked(), Lines{needed.request});
    EXPECT_EQ(refusals.size(), 1u);
  }
}

TEST(SignalPath, AGateIsAskedBeforeTheExecutorIsFoundToLeaveTheCallOut)
{
  const OrderId id = orderIdOf(1, 1);
  for (const CallNeeded& needed : callsNeededBy(id))
  {
    if (needed.call == ExecutorCall::Cancel)
    {
      continue;  // no gate is asked about a Cancel
    }
    SCOPED_TRACE(needed.missing);
    std::vector<Refused> refusals;
    SignalPath path;
    path.setRefusalHandler(keepIn(refusals));
    path.setExecutor(std::make_shared<PartialExecutor>(std::initializer_list<ExecutorCall>{}));
    path.send(limitBuy(1), {});
    path.setRiskManager([](const Signal&)
                        { return false; });

    path.send(needed.signal, {});

    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].token, "risk_manager");
  }
}

TEST(SignalPath, ACancelAllTheExecutorLeavesOutIsSentAsACancelOfEachOrderOfTheSymbol)
{
  constexpr SymbolId other = kSymbol + 1;
  std::vector<Refused> refusals;
  const auto executor = std::make_shared<PartialExecutor>(
      std::initializer_list<ExecutorCall>{ExecutorCall::Cancel, ExecutorCall::SubmitOco});
  SignalPath path;
  path.setRefusalHandler(keepIn(refusals));
  path.setExecutor(executor);
  for (const uint64_t n : {12, 3, 40})
  {
    path.send(limitBuy(n), {});
  }
  path.send(Signal::limitBuy(other, price(50.0), kOne, orderIdOf(1, 7)), {});
  path.send(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, orderIdOf(1, 5)), {});
  path.send(Signal::marketBuy(kSymbol, kOne, orderIdOf(1, 6)), {});
  ASSERT_EQ(executor->ocos.size(), 1u);
  const OrderId secondLeg = executor->ocos[0].order2.id;
  executor->takeAsked();

  path.send(Signal::cancelAll(kSymbol), {});

  EXPECT_EQ(executor->takeAsked(),
            (Lines{line("cancel", orderIdOf(1, 3)), line("cancel", orderIdOf(1, 5)),
                   line("cancel", orderIdOf(1, 12)), line("cancel", orderIdOf(1, 40)),
                   line("cancel", secondLeg)}));
  EXPECT_TRUE(path.orders().idsOf(kSymbol).empty());
  EXPECT_EQ(path.orders().idsOf(other), std::vector<OrderId>{orderIdOf(1, 7)});

  path.send(Signal::cancelAll(kSymbol), {});
  EXPECT_TRUE(executor->takeAsked().empty());
  EXPECT_TRUE(refusals.empty());
}

TEST(SignalPath, ACancelAllTheExecutorImplementsIsSentAsOne)
{
  std::vector<Refused> refusals;
  const auto executor = std::make_shared<PartialExecutor>(
      std::initializer_list<ExecutorCall>{ExecutorCall::CancelAll});
  SignalPath path;
  path.setRefusalHandler(keepIn(refusals));
  path.setExecutor(executor);
  path.send(limitBuy(1), {});
  executor->takeAsked();

  path.send(Signal::cancelAll(kSymbol), {});

  EXPECT_EQ(executor->takeAsked(), Lines{line("cancel all of", kSymbol)});
  EXPECT_TRUE(path.orders().idsOf(kSymbol).empty());
  EXPECT_TRUE(refusals.empty());
}

TEST(SignalPath, ACancelAllIsRefusedWhenTheExecutorCannotCancelAtAll)
{
  std::vector<Refused> refusals;
  const auto executor = std::make_shared<PartialExecutor>(
      std::initializer_list<ExecutorCall>{ExecutorCall::Replace, ExecutorCall::SubmitOco});
  SignalPath path;
  path.setRefusalHandler(keepIn(refusals));
  path.setExecutor(executor);
  path.send(limitBuy(1), {});
  executor->takeAsked();

  path.send(Signal::cancelAll(kSymbol), {});

  EXPECT_TRUE(executor->takeAsked().empty());
  ASSERT_EQ(refusals.size(), 1u);
  EXPECT_EQ(refusals[0].token, "unsupported_by_executor");
  EXPECT_EQ(refusals[0].signal.type, SignalType::CancelAll);
  EXPECT_EQ(refusals[0].reason,
            "emit: cancel_all signal on symbol " + std::to_string(kSymbol) +
                " was dropped by the executor (it does not implement cancel); nothing was sent to "
                "the venue [unsupported_by_executor]");
  EXPECT_EQ(path.orders().idsOf(kSymbol), std::vector<OrderId>{orderIdOf(1, 1)});
}

// A Cancel names an order and no symbol, a CancelAll the other way round.
TEST(SignalPath, ARefusalNamesOnlyWhatTheSignalNames)
{
  const auto reasonFor = [](const Signal& signal)
  { return droppedSignalReason(signal, "gate", "token", {}, "outcome"); };

  EXPECT_EQ(reasonFor(Signal::cancel(7)),
            "emit: cancel signal for order 7 was dropped by the gate; outcome [token]");
  EXPECT_EQ(reasonFor(Signal::cancelAll(kSymbol)),
            "emit: cancel_all signal on symbol " + std::to_string(kSymbol) +
                " was dropped by the gate; outcome [token]");
  EXPECT_EQ(reasonFor(Signal::marketBuy(kSymbol, kOne, 7)),
            "emit: market signal for order 7 on symbol " + std::to_string(kSymbol) +
                " was dropped by the gate; outcome [token]");
}

TEST(ForwardedOrders, IdsOfNamesTheOrdersOfOneSymbolInTheOrderOfTheirIds)
{
  const auto orderOf = [](OrderId id, SymbolId symbol)
  { return orderFromSignal(Signal::limitBuy(symbol, price(100.0), kOne, id)); };
  constexpr SymbolId other = kSymbol + 1;
  ForwardedOrders orders;
  orders.changeExecutor(true, [] {});
  EXPECT_TRUE(orders.idsOf(kSymbol).empty());

  for (const OrderId id : {90, 10, 50, 70, 30})
  {
    orders.put(ForwardedOrders::Route::Executor, orderOf(id, kSymbol));
  }
  orders.put(ForwardedOrders::Route::Executor, orderOf(20, other));
  orders.putOco(orderOf(60, kSymbol), orderOf(5, kSymbol));

  EXPECT_EQ(orders.idsOf(kSymbol), (std::vector<OrderId>{5, 10, 30, 50, 60, 70, 90}));
  EXPECT_EQ(orders.idsOf(other), std::vector<OrderId>{20});
  EXPECT_TRUE(orders.idsOf(other + 1).empty());

  orders.erase(60);
  orders.erase(50);
  EXPECT_EQ(orders.idsOf(kSymbol), (std::vector<OrderId>{10, 30, 70, 90}));
}

TEST(SignalPath, ATraceThatCannotBeWrittenCostsTheRecordAndNotTheOrder)
{
  const auto directory = std::filesystem::temp_directory_path() / "lrvx_signal_path_broken_trace";
  const auto closed = traceInto(directory / "closed");
  closed->close();
  const auto unwritable = traceInto(directory / "removed");
  std::filesystem::remove_all(directory / "removed");

  for (const auto& [trace, error] :
       {std::pair{closed, "after close"}, std::pair{unwritable, "cannot open"}})
  {
    SCOPED_TRACE(error);
    CapturedLog log;
    Journal journal;
    SignalPath path;
    path.setTraceRecorder(trace);
    path.setExecutor(std::make_shared<JournalExecutor>(journal));
    path.startExecutor();

    EXPECT_NO_THROW(path.send(limitBuy(1), [&](const Signal&)
                              { journal.add("on_signal"); }));

    EXPECT_EQ(journal.lines(), (Lines{"executor start", "on_signal",
                                      "order " + std::to_string(orderIdOf(1, 1))}));
    const auto errors = log.errors();
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_EQ(CapturedLog::mentioning(errors, error), 1u) << errors[0];
  }
  std::filesystem::remove_all(directory);
}

TEST(SignalPath, ATraceThatCannotBeWrittenIsReportedOnce)
{
  const auto directory = std::filesystem::temp_directory_path() / "lrvx_signal_path_failed_trace";
  const auto first = traceInto(directory / "first");
  const auto second = traceInto(directory / "second");
  first->close();
  second->close();
  CapturedLog log;
  SignalPath path;
  const auto sendThree = [&path]
  {
    for (const OrderId id : {1, 2, 3})
    {
      path.send(limitBuy(id), [](const Signal&) {});
    }
  };

  path.setTraceRecorder(first);
  sendThree();
  EXPECT_EQ(log.errors().size(), 1u);
  path.setTraceRecorder(second);
  sendThree();
  EXPECT_EQ(log.errors().size(), 2u) << "another recorder is another trace";
  path.setTraceRecorder(first);
  sendThree();
  EXPECT_EQ(log.errors().size(), 3u) << "attached again";

  std::optional<run::TraceRecorder> sameAddress;
  for (const size_t reported : {4u, 5u})
  {
    path.setTraceRecorder(nullptr);
    sameAddress.emplace((directory / "third").string(), run::TraceRecorderOptions{.overwrite = true});
    sameAddress->close();
    path.setTraceRecorder(std::shared_ptr<run::TraceRecorder>(std::shared_ptr<void>{}, &*sameAddress));
    sendThree();
    EXPECT_EQ(log.errors().size(), reported);
  }
  path.setTraceRecorder(nullptr);
  std::filesystem::remove_all(directory);
}

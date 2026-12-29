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
#include "support/captured_log.h"
#include "support/live_host_parts.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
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

Signal limitBuy(uint64_t n) { return Signal::limitBuy(kSymbol, price(100.0), kOne, orderIdOf(1, n)); }

// Keeps what it is asked to do.
class KeepingExecutor : public IOrderExecutor
{
 public:
  void submitOrder(const Order& order) override { orders.push_back(order); }
  void submitOCO(const OCOParams& params) override { ocos.push_back(params); }
  void replaceOrder(OrderId replaced, const Order&) override { replacements.push_back(replaced); }

  std::vector<Order> orders;
  std::vector<OCOParams> ocos;
  std::vector<OrderId> replacements;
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

  const auto warnings = log.warnings();
  ASSERT_EQ(warnings.size(), 4u);
  expectEndsInToken(warnings[0], "unknown_order");
  for (size_t i = 0; i < kGates.size(); ++i)
  {
    expectEndsInToken(warnings[i + 1], kGates[i].token);
  }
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
  EXPECT_EQ(path.orders().firstLegOf(second.id), first.id);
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

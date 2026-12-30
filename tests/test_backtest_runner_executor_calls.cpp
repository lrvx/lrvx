/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// BacktestRunner with a custom executor that leaves some of its calls out:
// what is dropped, what is sent instead, and what stays on record.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "support/partial_executor.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <string>
#include <vector>

namespace
{

using namespace lrvx;
using namespace lrvx::test_support;

using Asked = std::vector<std::string>;

constexpr SymbolId kSymbol = 5;
constexpr OrderId kFirst = 1;
constexpr OrderId kOco = 2;
const Quantity kOne = Quantity::fromDouble(1.0);

Price price(double value) { return Price::fromDouble(value); }

Signal limitSell(OrderId id, SymbolId symbol = kSymbol)
{
  return Signal::limitSell(symbol, price(100.0), kOne, id);
}

Signal ocoSell(OrderId id)
{
  return Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, id);
}

std::string line(const std::string& what, uint64_t which)
{
  return what + " " + std::to_string(which);
}

struct Dropped
{
  SignalType type;
  OrderId orderId;
  std::string gate;
  std::string token;
  std::string detail;
};

BacktestRunner::SignalDropHandler keepIn(std::vector<Dropped>& drops)
{
  return [&drops](const BacktestRunner::SignalDrop& drop)
  {
    drops.push_back({drop.signal.type, drop.signal.orderId, std::string(drop.gate),
                     std::string(drop.token), std::string(drop.detail)});
  };
}

class RefusingRisk : public IRiskManager
{
 public:
  bool allow(const Order&) const override { return false; }
};

struct CallNeeded
{
  ExecutorCall call;
  Signal signal;
  std::string request;
  std::string missing;
};

// The Cancel and the Modify are of the order kFirst, the OCO is a new one.
const std::vector<CallNeeded> kCallsNeeded = {
    {ExecutorCall::Cancel, Signal::cancel(kFirst), line("cancel", kFirst),
     "it does not implement cancel"},
    {ExecutorCall::Replace, Signal::modify(kFirst, price(95.0), Quantity::fromDouble(5.0)),
     line("replace", kFirst), "it does not implement replace"},
    {ExecutorCall::SubmitOco, ocoSell(kOco), line("submit oco", kOco),
     "it does not implement submit OCO"},
};

}  // namespace

TEST(BacktestRunnerExecutorCalls, ACallTheExecutorLeavesOutIsDroppedWithItsName)
{
  for (const CallNeeded& needed : kCallsNeeded)
  {
    SCOPED_TRACE(needed.missing);
    PartialExecutor executor({ExecutorCall::Cancel, ExecutorCall::CancelAll,
                              ExecutorCall::Replace, ExecutorCall::SubmitOco});
    executor.implemented.erase(needed.call);
    std::vector<Dropped> drops;
    BacktestRunner runner;
    runner.setExecutor(&executor);
    runner.setSignalDropHandler(keepIn(drops));
    runner.onSignal(limitSell(kFirst));
    ASSERT_EQ(executor.takeAsked(), Asked{line("submit", kFirst)});

    runner.onSignal(needed.signal);

    EXPECT_TRUE(executor.takeAsked().empty());
    ASSERT_EQ(drops.size(), 1u);
    EXPECT_EQ(drops[0].type, needed.signal.type);
    EXPECT_EQ(drops[0].orderId, needed.signal.orderId);
    EXPECT_EQ(drops[0].gate, "executor");
    EXPECT_EQ(drops[0].token, "unsupported_by_executor");
    EXPECT_EQ(drops[0].detail, needed.missing);

    runner.setSignalDropHandler({});
    runner.onSignal(needed.signal);
    EXPECT_TRUE(executor.takeAsked().empty());

    executor.implemented.insert(needed.call);
    runner.onSignal(needed.signal);
    EXPECT_EQ(executor.takeAsked(), Asked{needed.request});
    EXPECT_EQ(drops.size(), 1u);
  }
}

// What is on record shows in two ways. A Modify that changes nothing about its
// order is not put to the gates, so it gets past one that refuses everything
// only if the order is on record with the terms it was sent with. And a
// cancel-all that is sent one by one names every order on record.
TEST(BacktestRunnerExecutorCalls, ADroppedSignalLeavesTheOrdersOnRecordAsTheyWere)
{
  RefusingRisk refusing;
  for (const CallNeeded& needed : kCallsNeeded)
  {
    SCOPED_TRACE(needed.missing);
    PartialExecutor lacking({ExecutorCall::Cancel, ExecutorCall::Replace, ExecutorCall::SubmitOco});
    lacking.implemented.erase(needed.call);
    PartialExecutor able({ExecutorCall::Cancel, ExecutorCall::Replace});
    std::vector<Dropped> drops;
    BacktestRunner runner;
    runner.setSignalDropHandler(keepIn(drops));
    runner.setExecutor(&lacking);
    runner.onSignal(limitSell(kFirst));
    runner.onSignal(needed.signal);
    ASSERT_EQ(drops.size(), 1u);

    runner.setExecutor(&able);
    runner.setRiskManager(&refusing);
    runner.onSignal(Signal::modify(kFirst, price(100.0), kOne));
    ASSERT_EQ(able.replacements.size(), 1u);
    EXPECT_EQ(able.replacements[0].id, kFirst);
    EXPECT_EQ(able.replacements[0].symbol, kSymbol);
    EXPECT_EQ(able.replacements[0].side, Side::SELL);
    EXPECT_EQ(able.replacements[0].type, OrderType::LIMIT);

    able.takeAsked();
    runner.onSignal(Signal::cancelAll(kSymbol));
    EXPECT_EQ(able.takeAsked(), Asked{line("cancel", kFirst)});
    EXPECT_EQ(drops.size(), 1u);
  }
}

// The gates are asked first, as in a live runner.
TEST(BacktestRunnerExecutorCalls, ASignalThatAGateRefusesAsWellIsOneDropByTheGate)
{
  RefusingRisk refusing;
  for (const CallNeeded& needed : kCallsNeeded)
  {
    SCOPED_TRACE(needed.missing);
    PartialExecutor executor({});
    std::vector<Dropped> drops;
    BacktestRunner runner;
    runner.setExecutor(&executor);
    runner.onSignal(limitSell(kFirst));
    runner.setRiskManager(&refusing);
    runner.setSignalDropHandler(keepIn(drops));

    runner.onSignal(needed.signal);

    ASSERT_EQ(drops.size(), 1u);
    EXPECT_EQ(drops[0].gate, needed.call == ExecutorCall::Cancel ? "executor" : "risk manager")
        << "no gate is asked about a Cancel";
    EXPECT_EQ(executor.takeAsked(), Asked{line("submit", kFirst)});
  }
}

TEST(BacktestRunnerExecutorCalls, BothLegsOfAnOcoAreSentOnTheTermsOfTheSignal)
{
  PartialExecutor executor({ExecutorCall::SubmitOco});
  BacktestRunner runner;
  runner.setExecutor(&executor);
  Signal signal = ocoSell(kOco);
  signal.timeInForce = TimeInForce::IOC;
  signal.reduceOnly = true;
  signal.postOnly = true;

  runner.onSignal(signal);

  ASSERT_EQ(executor.ocos.size(), 1u);
  const auto& [first, second] = executor.ocos[0];
  EXPECT_EQ(first.id, kOco);
  EXPECT_NE(second.id, first.id);
  EXPECT_EQ(first.price, price(110.0));
  EXPECT_EQ(second.price, price(90.0));
  for (const Order& leg : {first, second})
  {
    SCOPED_TRACE(leg.id == first.id ? "first leg" : "second leg");
    EXPECT_EQ(leg.type, OrderType::LIMIT);
    EXPECT_EQ(leg.triggerPrice, Price{});
    EXPECT_EQ(leg.symbol, kSymbol);
    EXPECT_EQ(leg.side, Side::SELL);
    EXPECT_EQ(leg.quantity, kOne);
    EXPECT_EQ(leg.timeInForce, TimeInForce::IOC);
    EXPECT_TRUE(leg.flags.reduceOnly);
    EXPECT_TRUE(leg.flags.postOnly);
  }
}

TEST(BacktestRunnerExecutorCalls, ACancelAllIsSentAsACancelOfEachOrderOfTheSymbol)
{
  constexpr SymbolId other = kSymbol + 1;
  PartialExecutor executor({ExecutorCall::Cancel, ExecutorCall::SubmitOco});
  std::vector<Dropped> drops;
  BacktestRunner runner;
  runner.setExecutor(&executor);
  runner.setSignalDropHandler(keepIn(drops));
  for (const OrderId id : {12, 3, 40, 21})
  {
    runner.onSignal(limitSell(id));
  }
  runner.onSignal(limitSell(7, other));
  runner.onSignal(ocoSell(5));
  runner.onSignal(Signal::marketSell(kSymbol, kOne, 6));
  runner.onSignal(Signal::cancel(21));
  ASSERT_EQ(executor.ocos.size(), 1u);
  const OrderId secondLeg = executor.ocos[0].order2.id;
  executor.takeAsked();

  runner.onSignal(Signal::cancelAll(kSymbol));

  EXPECT_EQ(executor.takeAsked(), (Asked{"cancel 3", "cancel 5", "cancel 12", "cancel 40",
                                         line("cancel", secondLeg)}));

  runner.onSignal(Signal::cancelAll(kSymbol));
  EXPECT_TRUE(executor.takeAsked().empty()) << "they are off the record";
  runner.onSignal(Signal::cancelAll(other));
  EXPECT_EQ(executor.takeAsked(), Asked{"cancel 7"});
  EXPECT_TRUE(drops.empty());
}

TEST(BacktestRunnerExecutorCalls, ACancelAllTheExecutorImplementsIsSentAsOne)
{
  PartialExecutor executor({ExecutorCall::CancelAll});
  std::vector<Dropped> drops;
  BacktestRunner runner;
  runner.setExecutor(&executor);
  runner.setSignalDropHandler(keepIn(drops));
  runner.onSignal(limitSell(kFirst));
  executor.takeAsked();

  runner.onSignal(Signal::cancelAll(kSymbol));

  EXPECT_EQ(executor.takeAsked(), Asked{line("cancel all of", kSymbol)});
  EXPECT_TRUE(drops.empty());
}

TEST(BacktestRunnerExecutorCalls, ACancelAllIsDroppedWhenTheExecutorCannotCancelAtAll)
{
  PartialExecutor executor({ExecutorCall::Replace, ExecutorCall::SubmitOco});
  std::vector<Dropped> drops;
  BacktestRunner runner;
  runner.setExecutor(&executor);
  runner.setSignalDropHandler(keepIn(drops));
  runner.onSignal(limitSell(kFirst));
  executor.takeAsked();

  runner.onSignal(Signal::cancelAll(kSymbol));

  EXPECT_TRUE(executor.takeAsked().empty());
  ASSERT_EQ(drops.size(), 1u);
  EXPECT_EQ(drops[0].type, SignalType::CancelAll);
  EXPECT_EQ(drops[0].gate, "executor");
  EXPECT_EQ(drops[0].token, "unsupported_by_executor");
  EXPECT_EQ(drops[0].detail, "it does not implement cancel");

  executor.implemented.insert(ExecutorCall::Cancel);
  runner.onSignal(Signal::cancelAll(kSymbol));
  EXPECT_EQ(executor.takeAsked(), Asked{line("cancel", kFirst)});
}

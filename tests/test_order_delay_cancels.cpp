/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The order delay of a latency model holds for every request: a cancel and a
// replace travel to the venue like a submit does. The delay is drawn once for
// each request that is sent, and the venue's own acknowledgement adds to it.

#include "lrvx/backtest/latency_distribution.h"
#include "lrvx/backtest/latency_model.h"
#include "lrvx/engine/symbol_registry.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
const Trail kNothing{};

// Gives the answers in turn and zero after the last one.
class ScriptedDelays final : public LatencyModel
{
 public:
  int64_t feedDelay() override { return 0; }
  int64_t fillDelay() override { return 0; }
  int64_t orderDelay() override
  {
    const size_t call = static_cast<size_t>(calls++);
    if (fails)
    {
      throw std::runtime_error("no delay");
    }
    return call < answers.size() ? answers[call] : 0;
  }

  std::vector<int64_t> answers;
  int calls{0};
  bool fails{false};
};

// A market of 100 to 101. Orders rest without a delay until answer() is called.
struct Desk : Simulator
{
  std::shared_ptr<ScriptedDelays> model = std::make_shared<ScriptedDelays>();

  Desk()
  {
    exec.setLatencyModel(model);
    quote(1);
  }
  void quote(int64_t ns) { at(ns).book(100.0, 101.0); }
  void rest(const Order& order)
  {
    exec.submitOrder(order);
    ASSERT_TRUE(listed(order.id));
    take();
  }
  void restBuy(OrderId id, double price = 95.0) { rest(limit(id, Side::BUY, 1.0, price)); }
  void answer(std::vector<int64_t> answers)
  {
    model->answers = std::move(answers);
    model->calls = 0;
  }
  int calls() const { return model->calls; }

  // Nothing happens before `ns`, and then `expected` does.
  void expectAt(int64_t ns, const Trail& expected)
  {
    SCOPED_TRACE("due at " + std::to_string(ns));
    quote(ns - 1);
    EXPECT_EQ(take(), kNothing);
    quote(ns);
    EXPECT_EQ(take(), expected);
  }
};

// The three requests about order 1, which rests at 95.
struct Request
{
  const char* name;
  std::function<void(SimulatedExecutor&)> send;
  Trail asked;
  Trail done;
  std::string late;  // the answer when the order has filled before
};

const std::vector<Request>& requests()
{
  static const std::vector<Request> all{
      {"cancel", [](SimulatedExecutor& e)
       { e.cancelOrder(1); },
       {"PENDING_CANCEL 1"},
       {"CANCELED 1"},
       "REJECTED 1 late_cancel_after_fill"},
      {"cancel all", [](SimulatedExecutor& e)
       { e.cancelAllOrders(SYM); },
       {"PENDING_CANCEL 1"},
       {"CANCELED 1"},
       "REJECTED 1 late_cancel_after_fill"},
      {"replace", [](SimulatedExecutor& e)
       { e.replaceOrder(1, limit(2, Side::BUY, 1.0, 80.0)); },
       {"REPLACE_SUBMITTED 1->2"},
       {"REPLACE_ACCEPTED 1->2", "REPLACED 1->2"},
       "REPLACE_REJECTED 1 late_replace_after_fill"},
  };
  return all;
}

void forEachRequest(const std::function<void(const Request&)>& test)
{
  for (const Request& request : requests())
  {
    SCOPED_TRACE(request.name);
    test(request);
  }
}
}  // namespace

// === The delay of a request ===

TEST(OrderDelayCancels, ACancelTakesTheDelayOfTheModelAndItsOwnAck)
{
  Desk desk;
  desk.restBuy(1);
  desk.exec.setCancelAckLatency(30, 0);
  desk.exec.setReplaceAckLatency(7, 0);
  desk.answer({100});
  desk.at(10).exec.cancelOrder(1);
  EXPECT_EQ(desk.take(), Trail{"PENDING_CANCEL 1"});
  EXPECT_DOUBLE_EQ(desk.left(1), 1.0);
  desk.expectAt(140, {"CANCELED 1"});
  EXPECT_FALSE(desk.listed(1));
}

TEST(OrderDelayCancels, AReplaceTakesTheDelayOfTheModelAndItsOwnAck)
{
  Desk desk;
  desk.restBuy(1);
  desk.exec.setCancelAckLatency(7, 0);
  desk.exec.setReplaceAckLatency(30, 0);
  desk.answer({100});
  desk.at(10).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  EXPECT_EQ(desk.take(), Trail{"REPLACE_SUBMITTED 1->2"});
  EXPECT_DOUBLE_EQ(desk.left(1), 1.0);
  desk.expectAt(140, {"REPLACE_ACCEPTED 1->2", "REPLACED 1->2"});
  EXPECT_FALSE(desk.listed(1));
  EXPECT_DOUBLE_EQ(desk.left(2), 1.0);
}

TEST(OrderDelayCancels, AnOrderThatFillsBeforeTheRequestArrivesAnswersThatItIsLate)
{
  forEachRequest([](const Request& request)
                 {
                   Desk desk;
                   desk.restBuy(1);
                   desk.answer({100});
                   request.send(desk.at(10).exec);
                   EXPECT_EQ(desk.take(), request.asked);
                   desk.at(50).trade(94.0, 50.0, Side::SELL);
                   desk.quote(110);
                   EXPECT_EQ(desk.take(), (Trail{"FILLED 1 1@95 maker", request.late}));
                   EXPECT_DOUBLE_EQ(desk.filled(1), 1.0);
                   EXPECT_FALSE(desk.listed(2)); });
}

TEST(OrderDelayCancels, AModelThatAnswersZeroOrLessChangesNothingInsideTheCall)
{
  for (const int64_t answer : {0, -5})
  {
    SCOPED_TRACE(answer);
    Desk desk;
    desk.restBuy(1);
    desk.restBuy(2);
    desk.restBuy(3);
    desk.answer({answer, answer, answer});
    desk.at(10).exec.cancelOrder(1);
    EXPECT_EQ(desk.take(), Trail{"CANCELED 1"});
    desk.exec.replaceOrder(2, limit(4, Side::BUY, 1.0, 94.0));
    EXPECT_EQ(desk.take(), Trail{"REPLACED 2->4"});
    desk.exec.cancelAllOrders(SYM);
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 3", "CANCELED 4"}));
  }
}

TEST(OrderDelayCancels, AnAnswerBelowZeroDoesNotShortenTheAck)
{
  forEachRequest([](const Request& request)
                 {
                   Desk desk;
                   desk.restBuy(1);
                   desk.exec.setCancelAckLatency(30, 0);
                   desk.exec.setReplaceAckLatency(30, 0);
                   desk.answer({-20});
                   request.send(desk.at(10).exec);
                   EXPECT_EQ(desk.take(), request.asked);
                   desk.expectAt(40, request.done); });
}

// === One draw for each request ===

TEST(OrderDelayCancels, EveryRequestDrawsOnce)
{
  forEachRequest([](const Request& request)
                 {
                   Desk desk;
                   desk.restBuy(1);
                   desk.answer({40, 500});
                   request.send(desk.at(10).exec);
                   EXPECT_EQ(desk.calls(), 1);
                   desk.take();
                   desk.expectAt(50, request.done);
                   EXPECT_EQ(desk.calls(), 1); });
}

TEST(OrderDelayCancels, EachOfTwoCancelsHasItsOwnDelay)
{
  Desk desk;
  desk.restBuy(1);
  desk.restBuy(2);
  desk.answer({40, 20});
  desk.at(10).exec.cancelOrder(1);
  desk.exec.cancelOrder(2);
  EXPECT_EQ(desk.calls(), 2);
  desk.take();
  desk.expectAt(30, {"CANCELED 2"});
  desk.expectAt(50, {"CANCELED 1"});
}

TEST(OrderDelayCancels, TheOrdersOfACancelAllShareOneDelay)
{
  Desk desk;
  desk.restBuy(1);
  desk.rest(conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
  desk.restBuy(3);
  desk.answer({50, 1, 2});
  desk.at(10).exec.cancelAllOrders(SYM);
  EXPECT_EQ(desk.calls(), 1);
  EXPECT_EQ(desk.take().size(), 3u);
  desk.quote(59);
  EXPECT_EQ(desk.take(), kNothing);
  desk.quote(60);
  Trail done = desk.take();
  std::sort(done.begin(), done.end());
  EXPECT_EQ(done, (Trail{"CANCELED 1", "CANCELED 2", "CANCELED 3"}));
  EXPECT_EQ(desk.calls(), 1);
}

TEST(OrderDelayCancels, TheVenueStillAcknowledgesEachOrderOfACancelAllByItself)
{
  constexpr size_t kOrders = 40;
  Desk desk;
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    desk.restBuy(id);
  }
  desk.exec.setCancelAckLatencyDistribution(LatencyDistribution::empirical({0, 30}));
  desk.answer({100});
  desk.at(10).exec.cancelAllOrders(SYM);
  desk.take();
  desk.quote(109);
  EXPECT_EQ(desk.take(), kNothing);
  desk.quote(110);
  const size_t first = desk.take().size();
  EXPECT_GT(first, 0u);
  EXPECT_LT(first, kOrders);
  desk.quote(139);
  EXPECT_EQ(desk.take(), kNothing);
  desk.quote(140);
  EXPECT_EQ(desk.take().size(), kOrders - first);
  EXPECT_EQ(desk.calls(), 1);
}

// The outage lasts from 10 to 20 and holds the submit of order 2, so the cancel
// of that order leaves behind it.
TEST(OrderDelayCancels, ThePartOfACancelAllThatLeavesLaterKeepsTheDelay)
{
  Desk desk;
  desk.restBuy(1);
  desk.exec.setVenueAvailability(&desk.venue);
  desk.venue.scheduleOutageEx(10, 10, OutageType::SubmitOnlyDown, OnOutage::HOLD);
  desk.at(12).exec.submitOrder(limit(2, Side::BUY, 1.0, 94.0));
  desk.take();
  desk.answer({40, 0, 500});
  desk.exec.cancelAllOrders(SYM);
  EXPECT_EQ(desk.calls(), 1);
  EXPECT_EQ(desk.take(), Trail{"PENDING_CANCEL 1"});
  desk.quote(25);
  EXPECT_EQ(desk.calls(), 2) << "the submit of order 2 draws, its cancel does not";
  EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "PENDING_CANCEL 2"}));
  desk.expectAt(52, {"CANCELED 1"});
  desk.expectAt(65, {"CANCELED 2"});
  EXPECT_EQ(desk.calls(), 2);
}

TEST(OrderDelayCancels, ACancelAllWithADelaySpendsNoToken)
{
  Desk desk;
  desk.restBuy(1);
  desk.restBuy(2);
  desk.exec.setRateLimitPolicy(budget(1));
  desk.answer({40});
  desk.at(10).exec.cancelAllOrders(SYM);
  EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 1", "PENDING_CANCEL 2"}));
  EXPECT_EQ(spent(desk), 0u);
  desk.expectAt(50, {"CANCELED 1", "CANCELED 2"});
}

TEST(OrderDelayCancels, ABracketDrawsForEachLegItCancels)
{
  Desk desk;
  desk.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0));
  ASSERT_TRUE(desk.listed(4));
  ASSERT_TRUE(desk.listed(5));
  desk.take();
  desk.answer({20, 50, 500});
  desk.at(10).exec.cancelBracket(1);
  EXPECT_EQ(desk.calls(), 2);
  EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 4", "PENDING_CANCEL 5"}));
  desk.expectAt(30, {"CANCELED 4"});
  desk.expectAt(60, {"CANCELED 5"});
  EXPECT_EQ(desk.calls(), 2);
}

TEST(OrderDelayCancels, ABracketWhoseEntryWaitsDrawsOnce)
{
  Desk desk;
  desk.exec.submitBracket(bracket(1, 95.0, 110.0, 90.0));
  ASSERT_TRUE(desk.listed(3));
  desk.take();
  desk.answer({20, 500});
  desk.at(10).exec.cancelBracket(1);
  EXPECT_EQ(desk.calls(), 1);
  EXPECT_EQ(desk.take(), Trail{"PENDING_CANCEL 3"});
  desk.expectAt(30, {"CANCELED 3"});
  EXPECT_EQ(desk.calls(), 1);
}

// === No draw for what is not sent ===

TEST(OrderDelayCancels, ARequestThatIsNotSentDoesNotDraw)
{
  struct Case
  {
    const char* name;
    std::function<void(Desk&)> before;
    std::function<void(Desk&)> ask;
    Trail expected;
  };
  const auto nothing = [](Desk&) {};
  const auto resting = [](Desk& d)
  { d.restBuy(1); };
  const auto finished = [](Desk& d)
  {
    d.restBuy(1);
    d.exec.cancelOrder(1);
  };
  // Order 2 takes the whole budget.
  const auto overBudget = [](Desk& d)
  {
    d.restBuy(1);
    d.exec.setRateLimitPolicy(budget(1));
    d.restBuy(2);
  };
  const auto replaceBy = [](const Order& next)
  { return [next](Desk& d)
    { d.exec.replaceOrder(1, next); }; };
  Order postOnlyMarket = market(2, Side::BUY, 1.0);
  postOnlyMarket.flags.postOnly = true;

  const std::vector<Case> cases{
      {"cancel of an unknown order", nothing, [](Desk& d)
       { d.exec.cancelOrder(99); },
       {}},
      {"cancel of a cancelled order", finished, [](Desk& d)
       { d.exec.cancelOrder(1); },
       {}},
      {"cancel of a filled order", [](Desk& d)
       {
         d.restBuy(1);
         d.at(5).trade(94.0, 50.0, Side::SELL);
         ASSERT_DOUBLE_EQ(d.filled(1), 1.0); },
       [](Desk& d)
       { d.exec.cancelOrder(1); },
       {}},
      {"cancel over the rate limit", overBudget, [](Desk& d)
       { d.exec.cancelOrder(1); },
       {"REJECTED_RATE_LIMIT 1"}},
      {"replace over the rate limit", overBudget, replaceBy(limit(3, Side::BUY, 1.0, 94.0)), {"REJECTED_RATE_LIMIT 1"}},
      {"replace by a post-only market order", resting, replaceBy(postOnlyMarket), {"REPLACE_REJECTED 1 post_only_market"}},
      {"replace that changes the type", [](Desk& d)
       { d.rest(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0)); },
       replaceBy(limit(2, Side::SELL, 1.0, 110.0)),
       {"REPLACE_REJECTED 1 replace_changes_order_type"}},
      {"replace of an unknown order", nothing, replaceBy(limit(2, Side::BUY, 1.0, 94.0)), {"REPLACE_REJECTED 1 unknown_order"}},
      {"replace of a finished order", finished, replaceBy(limit(2, Side::BUY, 1.0, 94.0)), {"REPLACE_REJECTED 1 unknown_order"}},
      {"cancel all without an order", nothing, [](Desk& d)
       { d.exec.cancelAllOrders(SYM); },
       {}},
      {"cancel all with a finished order only", finished, [](Desk& d)
       { d.exec.cancelAllOrders(SYM); },
       {}},
      {"cancel all of another symbol", resting, [](Desk& d)
       { d.exec.cancelAllOrders(SYM + 1); },
       {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Desk desk;
    c.before(desk);
    desk.take();
    desk.answer({100, 100});
    desk.at(10);
    c.ask(desk);
    EXPECT_EQ(desk.calls(), 0);
    EXPECT_EQ(desk.take(), c.expected);
    desk.quote(500);
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(desk.calls(), 0);
  }
}

// The strategy hears that order 9 is cancelled while a new book is not applied
// yet.
TEST(OrderDelayCancels, ACancelAllFromACallbackDoesNotDrawForAnOrderThatWaitsForTheNextBar)
{
  Desk desk;
  desk.at(5).flatBar(100.0);
  desk.inBarCallback([&]
                     { desk.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); });
  desk.quote(6);
  desk.restBuy(9);
  ASSERT_EQ(desk.exec.heldOrderCount(), 1u);
  desk.take();
  desk.answer({10, 100});
  desk.at(10).exec.cancelOrder(9);
  desk.take();
  desk.on("CANCELED 9", [&]
          { desk.exec.cancelAllOrders(SYM); });
  desk.quote(30);
  EXPECT_EQ(desk.take(), (Trail{"CANCELED 9", "CANCELED 1"}));
  EXPECT_EQ(desk.calls(), 1) << "the cancel of order 9";
}

TEST(OrderDelayCancels, AReplacementOffTheGridDoesNotDraw)
{
  SymbolRegistry registry;
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = "AAA";
  info.tickSize = Price::fromDouble(0.1);
  info.tickSizeKnown = true;
  info.lotSize = Quantity::fromDouble(0.001);
  ASSERT_EQ(registry.registerSymbol(info), SYM);

  Desk desk;
  desk.exec.setSymbolRegistry(&registry);
  desk.restBuy(1);
  desk.answer({100, 100});
  desk.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.05));
  EXPECT_EQ(desk.take(), Trail{"REPLACE_REJECTED 1 price_off_tick"});
  desk.exec.replaceOrder(1, limit(2, Side::BUY, 1.0005, 94.0));
  EXPECT_EQ(desk.take(), Trail{"REPLACE_REJECTED 1 quantity_off_lot"});
  EXPECT_EQ(desk.calls(), 0);
  EXPECT_DOUBLE_EQ(desk.left(1), 1.0);
}

TEST(OrderDelayCancels, AnOrderThatWaitsForTheNextBarIsChangedOnTheSpot)
{
  const Trail done[] = {{"CANCELED 1"}, {"CANCELED 1"}, {"REPLACED 1->2"}};
  for (size_t i = 0; i < requests().size(); ++i)
  {
    const Request& request = requests()[i];
    SCOPED_TRACE(request.name);
    Desk desk;
    desk.at(5).flatBar(100.0);
    desk.answer({100, 100});
    desk.inBarCallback(
        [&]
        {
          desk.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
          ASSERT_EQ(desk.exec.heldOrderCount(), 1u);
          desk.take();
          request.send(desk.exec);
        });
    EXPECT_EQ(desk.take(), done[i]);
    EXPECT_EQ(desk.calls(), 0);
  }
}

TEST(OrderDelayCancels, TheSecondLegOfAPairThatIsNotSentYetIsDroppedOnTheSpot)
{
  Desk desk;
  desk.answer({0, 100});
  desk.on("ACCEPTED 1", [&]
          {
            EXPECT_EQ(desk.calls(), 1) << "the submit of order 1";
            desk.exec.cancelOrder(2);
            EXPECT_EQ(desk.calls(), 1); });
  desk.exec.submitOCO(restingPair());
  EXPECT_EQ(desk.calls(), 1);
  EXPECT_EQ(desk.trailOf(2), Trail{"CANCELED 2"});
  EXPECT_FALSE(desk.listed(2));
}

// === A request never arrives before its order ===

TEST(OrderDelayCancels, ARequestAboutAnOrderOnItsWayArrivesRightBehindIt)
{
  forEachRequest([](const Request& request)
                 {
                   for (const int64_t delay : {0, 10})
                   {
                     SCOPED_TRACE(delay);
                     Desk desk;
                     desk.answer({100, delay, 500});
                     desk.at(10).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
                     desk.take();
                     request.send(desk.at(15).exec);
                     EXPECT_EQ(desk.calls(), 2);
                     EXPECT_EQ(desk.take(), request.asked);
                     desk.expectAt(110, concat({{"ACCEPTED 1"}, request.done}));
                   } });
}

TEST(OrderDelayCancels, ASlowerRequestAboutAnOrderOnItsWayKeepsItsOwnTime)
{
  forEachRequest([](const Request& request)
                 {
                   Desk desk;
                   desk.answer({100, 300});
                   desk.at(10).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
                   request.send(desk.at(15).exec);
                   desk.take();
                   desk.expectAt(110, {"ACCEPTED 1"});
                   desk.expectAt(315, request.done); });
}

TEST(OrderDelayCancels, OnlyTheOrderOnItsWayHoldsItsPartOfACancelAllBack)
{
  Desk desk;
  desk.restBuy(2);
  desk.answer({100, 10, 500});
  desk.at(10).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  desk.at(15).exec.cancelAllOrders(SYM);
  EXPECT_EQ(desk.calls(), 2);
  desk.take();
  desk.expectAt(25, {"CANCELED 2"});
  desk.expectAt(110, {"ACCEPTED 1", "CANCELED 1"});
}

// === What the venue does itself ===

TEST(OrderDelayCancels, WhatTheVenueEndsItselfIsNotDelayed)
{
  struct Case
  {
    const char* name;
    std::function<void(Desk&)> before;
    std::function<void(Desk&)> happens;
    Trail expected;
    int draws;  // of the submits in `happens`
  };
  const auto owned = [](Order order)
  {
    order.accountId = 1;
    return order;
  };
  const std::vector<Case> cases{
      {"the other leg of a pair", [](Desk& d)
       { d.exec.submitOCO(restingPair()); },
       [](Desk& d)
       { d.trade(94.0, 50.0, Side::SELL); },
       {"FILLED 1 1@95 maker", "CANCELED 2"},
       0},
      {"the other exit of a bracket", [](Desk& d)
       { d.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0)); },
       [](Desk& d)
       { d.trade(111.0, 50.0, Side::BUY); },
       {"FILLED 4 1@110 maker", "CANCELED 5"},
       0},
      {"a deadline", [](Desk& d)
       { d.rest(goodTill(limit(1, Side::BUY, 1.0, 95.0), 8)); },
       [](Desk& d)
       { d.book(100.0, 101.0); },
       {"EXPIRED 1"},
       0},
      {"the rest of an immediate order", [](Desk&) {}, [](Desk& d)
       {
         d.answer({0, 100});
         d.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0, TimeInForce::IOC)); },
       {"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"},
       1},
      {"self-trade prevention", [&](Desk& d)
       {
         d.exec.setSTPMode(STPMode::CancelOldest);
         d.rest(owned(limit(1, Side::SELL, 1.0, 100.5))); },
       [&](Desk& d)
       { d.exec.submitOrder(owned(limit(2, Side::BUY, 1.0, 100.5))); },
       {"CANCELED 1", "SUBMITTED 2"},
       1},
      {"an outage that cancels everything", [](Desk& d)
       {
         d.exec.setVenueAvailability(&d.venue);
         d.venue.scheduleOutage(5, 20, OnOutage::CANCEL_ALL);
         d.restBuy(1); },
       [](Desk& d)
       { d.book(100.0, 101.0); },
       {"CANCELED 1"},
       0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Desk desk;
    c.before(desk);
    desk.take();
    desk.answer({100, 100});
    desk.at(10);
    c.happens(desk);
    EXPECT_EQ(desk.take(), c.expected);
    EXPECT_EQ(desk.calls(), c.draws);
  }
}

// === Outages ===

TEST(OrderDelayCancels, ARequestHeldByAnOutageDrawsWhenItLeaves)
{
  for (const OutageType type : {OutageType::Total, OutageType::CancelOnlyDown})
  {
    SCOPED_TRACE(type == OutageType::Total ? "total" : "cancels only");
    forEachRequest([type](const Request& request)
                   {
                     Desk desk;
                     desk.restBuy(1);
                     desk.exec.setVenueAvailability(&desk.venue);
                     desk.venue.scheduleOutageEx(10, 10, type, OnOutage::HOLD);
                     desk.answer({40, 500});
                     request.send(desk.at(12).exec);
                     EXPECT_EQ(desk.calls(), 0);
                     EXPECT_EQ(desk.take(), kNothing);
                     desk.quote(25);
                     EXPECT_EQ(desk.calls(), 1);
                     EXPECT_EQ(desk.take(), request.asked);
                     desk.expectAt(65, request.done);
                     EXPECT_EQ(desk.calls(), 1); });
  }
}

TEST(OrderDelayCancels, ACancelAllHeldByAnOutageDrawsOnceWhenItLeaves)
{
  Desk desk;
  desk.restBuy(1);
  desk.restBuy(2);
  desk.exec.setVenueAvailability(&desk.venue);
  desk.venue.scheduleOutageEx(10, 10, OutageType::Total, OnOutage::HOLD);
  desk.answer({40, 500, 500});
  desk.at(12).exec.cancelAllOrders(SYM);
  EXPECT_EQ(desk.calls(), 0);
  desk.quote(25);
  EXPECT_EQ(desk.calls(), 1);
  EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 1", "PENDING_CANCEL 2"}));
  desk.expectAt(65, {"CANCELED 1", "CANCELED 2"});
}

TEST(OrderDelayCancels, EachOfTwoCancelAllsThatLeaveTogetherHasItsOwnDelay)
{
  Desk desk;
  desk.restBuy(1);
  desk.exec.setVenueAvailability(&desk.venue);
  desk.venue.scheduleOutageEx(10, 10, OutageType::Total, OnOutage::HOLD);
  desk.answer({40, 10, 500});
  desk.at(12).exec.cancelAllOrders(SYM);
  desk.exec.cancelAllOrders(SYM);
  desk.quote(25);
  EXPECT_EQ(desk.calls(), 2);
  EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 1", "PENDING_CANCEL 1"}));
  desk.expectAt(35, {"CANCELED 1"});
}

TEST(OrderDelayCancels, SlowDegradationMultipliesTheAckAndNotTheDelay)
{
  forEachRequest([](const Request& request)
                 {
                   Desk desk;
                   desk.restBuy(1);
                   desk.exec.setVenueAvailability(&desk.venue);
                   desk.venue.scheduleOutageEx(5, 1000, OutageType::SlowDegradation,
                                               OnOutage::HOLD, 0,
                                               /*degradationLatencyMultiplier=*/3.0);
                   desk.exec.setCancelAckLatency(30, 0);
                   desk.exec.setReplaceAckLatency(30, 0);
                   desk.answer({100});
                   request.send(desk.at(10).exec);
                   EXPECT_EQ(desk.take(), request.asked);
                   desk.expectAt(200, request.done); });
}

// === A model that fails ===

TEST(OrderDelayCancels, AModelThatFailsLeavesTheOrderAsItWas)
{
  forEachRequest([](const Request& request)
                 {
                   Desk desk;
                   desk.restBuy(1);
                   desk.model->fails = true;
                   desk.at(10);
                   EXPECT_THROW(request.send(desk.exec), std::runtime_error);
                   EXPECT_EQ(desk.take(), kNothing);
                   EXPECT_DOUBLE_EQ(desk.left(1), 1.0);
                   desk.quote(20);
                   EXPECT_EQ(desk.take(), kNothing);

                   desk.model->fails = false;
                   desk.answer({40});
                   request.send(desk.exec);
                   EXPECT_EQ(desk.take(), request.asked);
                   desk.expectAt(60, request.done); });
}

TEST(OrderDelayCancels, ACancelAllThatFailsKeepsTheOrdersThatWaitForABar)
{
  Desk desk;
  desk.at(5).flatBar(100.0);
  desk.restBuy(1);
  desk.restBuy(2);
  desk.inBarCallback([&]
                     { desk.exec.submitOrder(limit(3, Side::BUY, 1.0, 95.0)); });
  ASSERT_EQ(desk.exec.heldOrderCount(), 1u);
  desk.take();
  desk.model->fails = true;
  EXPECT_THROW(desk.exec.cancelAllOrders(SYM), std::runtime_error);
  EXPECT_EQ(desk.take(), kNothing);
  EXPECT_DOUBLE_EQ(desk.left(1), 1.0);
  EXPECT_DOUBLE_EQ(desk.left(2), 1.0);
  EXPECT_EQ(desk.exec.heldOrderCount(), 1u);

  desk.model->fails = false;
  desk.answer({});
  desk.exec.cancelAllOrders(SYM);
  Trail done = desk.take();
  std::sort(done.begin(), done.end());
  EXPECT_EQ(done, (Trail{"CANCELED 1", "CANCELED 2", "CANCELED 3"}));
  EXPECT_EQ(desk.exec.heldOrderCount(), 0u);
}

TEST(OrderDelayCancels, AReplaceThatFailsDoesNotTakeTheNewId)
{
  Desk desk;
  desk.restBuy(1);
  desk.model->fails = true;
  EXPECT_THROW(desk.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0)), std::runtime_error);
  desk.model->fails = false;
  desk.exec.submitOrder(limit(2, Side::BUY, 1.0, 93.0));
  EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2"}));
  EXPECT_DOUBLE_EQ(desk.left(1), 1.0);
}

// === Bars ===

namespace
{
constexpr int64_t kBar = 60;

// The bar that ends at `endNs`, from 100 down to `low` and back.
void bar(Simulator& sim, int64_t endNs, double low)
{
  const Price flat = Price::fromDouble(100.0);
  sim.at(endNs).exec.onBar(SYM, flat, flat, Price::fromDouble(low), flat,
                           UnixNanos::fromRaw(endNs - kBar));
}

// Order 1 is sent from the first bar and rests at 95; the request comes from the
// callback of the second.
void askFromTheSecondBar(Desk& desk, const Request& request, int64_t delay)
{
  bar(desk, kBar * 2, 100.0);
  desk.inBarCallback([&]
                     { desk.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); });
  bar(desk, kBar * 3, 100.0);
  ASSERT_DOUBLE_EQ(desk.left(1), 1.0);
  desk.take();
  desk.answer({delay});
  desk.inBarCallback([&]
                     { request.send(desk.exec); });
  EXPECT_EQ(desk.take(), request.asked);
  EXPECT_EQ(desk.calls(), 1);
}
}  // namespace

TEST(OrderDelayCancels, ADelayUpToOneBarIsOverBeforeTheNextBarTrades)
{
  forEachRequest([](const Request& request)
                 {
                   for (const int64_t delay : {int64_t{1}, kBar})
                   {
                     SCOPED_TRACE(delay);
                     Desk desk;
                     askFromTheSecondBar(desk, request, delay);
                     bar(desk, kBar * 4, 90.0);
                     EXPECT_EQ(desk.take(), request.done);
                     EXPECT_TRUE(desk.exec.fills().empty());
                   } });
}

TEST(OrderDelayCancels, ADelayAboveOneBarLosesToAFillInTheNextBar)
{
  forEachRequest([](const Request& request)
                 {
                   Desk desk;
                   askFromTheSecondBar(desk, request, kBar + 1);
                   bar(desk, kBar * 4, 90.0);
                   bar(desk, kBar * 5, 100.0);
                   const Trail trail = desk.take();
                   ASSERT_EQ(trail.size(), 2u) << testing::PrintToString(trail);
                   EXPECT_EQ(trail[0].rfind("FILLED 1 1@95", 0), 0u) << trail[0];
                   EXPECT_EQ(trail[1], request.late); });
}

// === The same run as with the delay in the acks ===

namespace
{
struct Latencies
{
  std::shared_ptr<LatencyModel> model;
  int64_t ackNs{0};
};

// A market and a strategy, both drawn from `seed`: everything that was heard,
// with its times, and the fills.
Trail play(Feed feed, uint32_t seed, const Latencies& latencies)
{
  Simulator sim;
  Trail heard;
  sim.strategy = [&](const OrderEvent& ev)
  {
    heard.push_back(std::to_string(sim.clock.nowNs().raw()) + " " +
                    std::to_string(ev.exchangeTsNs.raw()) + " " + describe(ev));
  };
  if (seed % 2 == 1)
  {
    sim.exec.setVenueAvailability(&sim.venue);
    sim.venue.scheduleOutageEx(1000, 150, OutageType::Total, OnOutage::HOLD);
    sim.venue.scheduleOutageEx(2000, 150, OutageType::SubmitOnlyDown, OnOutage::HOLD);
  }
  sim.exec.setLatencyModel(latencies.model);
  sim.exec.setSubmitAckLatency(latencies.ackNs, 0);
  sim.exec.setCancelAckLatency(latencies.ackNs, 0);
  sim.exec.setReplaceAckLatency(latencies.ackNs, 0);

  std::mt19937 rng(seed);
  const auto pick = [&](uint32_t n)
  { return static_cast<int>(rng() % n); };
  OrderId last = 0;
  double middle = 100.0;
  const auto order = [&]
  {
    const Side side = pick(2) == 0 ? Side::BUY : Side::SELL;
    const double away = pick(4);
    return limit(++last, side, 1.0 + pick(3), side == Side::BUY ? middle - away : middle + away);
  };
  const auto recent = [&]
  { return last > 4 ? last - static_cast<OrderId>(pick(4)) : OrderId{1}; };
  const auto ask = [&]
  {
    for (int i = pick(3); i > 0; --i)
    {
      switch (pick(8))
      {
        case 0:
        case 1:
        case 2:
        case 3:
          sim.exec.submitOrder(order());
          break;
        case 4:
        case 5:
          sim.exec.cancelOrder(recent());
          break;
        case 6:
        {
          const OrderId id = recent();
          sim.exec.replaceOrder(id, order());
          break;
        }
        default:
          sim.exec.cancelAllOrders(SYM);
          break;
      }
    }
  };
  for (int64_t step = 1; step <= 300; ++step)
  {
    sim.at(step * 10);
    middle += pick(3) - 1;
    if (feed == Feed::Bar)
    {
      const auto price = [](double p)
      { return Price::fromDouble(p); };
      sim.exec.onBar(SYM, price(middle), price(middle + pick(3)), price(middle - pick(3)),
                     price(middle), UnixNanos::fromRaw(step * 10 - 10));
      sim.inBarCallback(ask);
    }
    else
    {
      sim.feed(feed, middle);
      ask();
    }
  }
  for (const Fill& fill : sim.exec.fills())
  {
    heard.push_back("fill " + std::to_string(fill.orderId) + " " +
                    std::to_string(fill.timestampNs.raw()) + " " +
                    std::to_string(fill.quantity.toDouble()) + "@" +
                    std::to_string(fill.price.toDouble()));
  }
  return heard;
}

// Both settings give the same runs, and the runs have something of everything.
void comparePlays(const std::function<Latencies()>& one, const std::function<Latencies()>& other)
{
  Trail all;
  for (const Feed feed : kFeeds)
  {
    for (uint32_t seed = 1; seed <= 12; ++seed)
    {
      SCOPED_TRACE(std::string(nameOf(feed)) + ", seed " + std::to_string(seed));
      const Trail trail = play(feed, seed, one());
      ASSERT_EQ(trail, play(feed, seed, other()));
      all.insert(all.end(), trail.begin(), trail.end());
    }
  }
  for (const char* status : {" FILLED ", " CANCELED ", " REPLACED "})
  {
    EXPECT_TRUE(std::any_of(all.begin(), all.end(), [&](const std::string& line)
                            { return line.find(status) != std::string::npos; }))
        << status;
  }
}
}  // namespace

TEST(OrderDelayCancels, AConstantDelayIsTheSameRunAsAllThreeAcksOfThatLength)
{
  // A step of the market is 10 long.
  for (const int64_t delay : {1, 10, 11, 25, 60})
  {
    SCOPED_TRACE(delay);
    comparePlays([delay]
                 { return Latencies{.model = std::make_shared<ConstantLatency>(0, delay, 0)}; },
                 [delay]
                 { return Latencies{.ackNs = delay}; });
  }
}

TEST(OrderDelayCancels, AModelThatAnswersZeroOrLessRepeatsTheRunWithoutAModel)
{
  for (const int64_t ack : {0, 25})
  {
    for (const int64_t answer : {0, -5})
    {
      SCOPED_TRACE("ack " + std::to_string(ack) + ", answer " + std::to_string(answer));
      comparePlays([ack, answer]
                   {
                     auto model = std::make_shared<ScriptedDelays>();
                     model->answers.assign(2000, answer);
                     return Latencies{.model = model, .ackNs = ack}; },
                   [ack]
                   { return Latencies{.ackNs = ack}; });
    }
  }
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An order id names one live order: what the simulator does with a submit or a
// replacement whose id is taken, and when an id is free again.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
std::array<int64_t, 8> stampsOf(const OrderEvent& ev)
{
  const OrderTimestamps& t = ev.timestamps;
  return {t.submittedAtNs.raw(), t.acceptedAtNs.raw(), t.firstFillAtNs.raw(),
          t.lastFillAtNs.raw(), t.canceledAtNs.raw(), t.rejectedAtNs.raw(),
          t.triggeredAtNs.raw(), t.expiredAtNs.raw()};
}

// Order 3 fills while a submit under its id waits for the end of the outage.
void askForTheIdOfAnOrderThatFills(Simulator& sim)
{
  sim.at(1).book(100.0, 101.0);
  refuseSubmits(sim);
  sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 95.0));
  sim.at(11).exec.submitOrder(limit(3, Side::BUY, 2.0, 90.0));
  sim.at(12).trade(94.0, 1.0, Side::SELL);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "FILLED 3 1@95 maker"}));
}

size_t updatesOf(const std::vector<OrderEvent>& updates, OrderId id)
{
  return static_cast<size_t>(std::ranges::count(updates, id, [](const OrderEvent& ev)
                                                { return ev.order.id; }));
}

// Every rule holds with an order event callback and without one.
class DuplicateOrderId : public WithAndWithoutCallback
{
};

INSTANTIATE_TEST_SUITE_P(Callback, DuplicateOrderId, testing::Bool(),
                         [](const auto& info)
                         { return info.param ? "Set" : "None"; });
}  // namespace

// ---------------------------------------------------------------------------
// A submit under a taken id
// ---------------------------------------------------------------------------

TEST_P(DuplicateOrderId, AnyOrderUnderTheIdOfAWorkingOrderIsRefused)
{
  std::vector<OrderKind> sent = workingOrderKinds();
  sent.push_back({"market", false, [](OrderId id)
                  { return market(id, Side::BUY, 3.0); }});
  sent.push_back({"crossing limit", false, [](OrderId id)
                  { return limit(id, Side::BUY, 3.0, 105.0); }});
  for (const OrderKind& first : workingOrderKinds())
  {
    sim.exec.submitOrder(first.make(1));
    sim.take();
    const double left = sim.left(1);
    const int64_t hidden = sim.exec.icebergHiddenRemainingRaw(1);
    for (const OrderKind& second : sent)
    {
      SCOPED_TRACE(std::string(second.name) + " under the id of a " + first.name);
      sim.exec.submitOrder(second.make(1));
      expectEvents({"REJECTED 1 duplicate_order_id"});
      EXPECT_TRUE(sim.listed(1));
      EXPECT_EQ(sim.left(1), left);
      EXPECT_EQ(sim.exec.icebergHiddenRemainingRaw(1), hidden);
      EXPECT_EQ(sim.exec.conditionalOrders().size(), first.isConditional ? 1u : 0u);
    }
    SCOPED_TRACE(first.name);
    sim.exec.cancelOrder(1);
    expectEvents({"CANCELED 1"});
    EXPECT_FALSE(sim.listed(1));
  }
  expectFills({});
}

TEST_P(DuplicateOrderId, TheFirstOrderFillsAtItsOwnPriceForItsOwnQuantity)
{
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 105.0));
  sim.take();

  sim.at(2).trade(98.5, 100.0, Side::SELL);
  expectEvents({});

  sim.at(3).trade(97.0, 100.0, Side::SELL);
  expectEvents({"FILLED 1 2@98 maker"});
  sim.at(4).trade(90.0, 100.0, Side::SELL);
  expectFills({{1, 2.0, 98.0}});
}

TEST_P(DuplicateOrderId, TheFirstOrderKeepsItsPlaceInTheQueue)
{
  sim.exec.setQueueModel(QueueModel::FULL, 4);
  sim.at(2).book(100.0, 101.0, 5.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 100.0));
  sim.at(3).trade(100.0, 3.0, Side::SELL);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 100.0));
  sim.at(4).trade(100.0, 2.0, Side::SELL);
  expectFills({});
  sim.at(5).trade(100.0, 1.0, Side::SELL);
  expectFills({{1, 1.0, 100.0}});
}

TEST_P(DuplicateOrderId, AnOrderThatWaitsForItsTriggerStillTriggers)
{
  sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 2.0, 95.0));
  sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 99.0));
  EXPECT_EQ(sim.exec.conditionalOrders().size(), 1u);
  sim.take();
  sim.at(2).trade(98.0, 1.0, Side::SELL);
  expectEvents({});
  expectFills({});
  sim.at(3).trade(94.0, 1.0, Side::SELL);
  ASSERT_EQ(sim.exec.fills().size(), 1u);
  EXPECT_DOUBLE_EQ(sim.filled(1), 2.0);
  EXPECT_FALSE(sim.listed(1));
}

TEST_P(DuplicateOrderId, AnOrderOnItsWayHoldsItsId)
{
  sim.exec.setSubmitAckLatency(10, 0);
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.at(5).exec.submitOrder(limit(1, Side::BUY, 5.0, 105.0));
  expectEvents({"SUBMITTED 1", "REJECTED 1 duplicate_order_id"});

  sim.at(11).book(100.0, 101.0);
  expectEvents({"ACCEPTED 1"});
  sim.at(30).book(100.0, 101.0);
  expectEvents({});
  EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
  sim.at(31).trade(90.0, 100.0, Side::SELL);
  expectFills({{1, 2.0, 98.0}});
}

TEST_P(DuplicateOrderId, TheFirstOfTwoOrdersHeldDuringABarGoesOut)
{
  sim.at(2).inBarCallback(
      [&]
      {
        sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
        expectEvents({});
        sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 105.0));
        expectEvents({"REJECTED 1 duplicate_order_id"});
      });
  EXPECT_EQ(sim.exec.heldOrderCount(), 1u);
  sim.at(3).flatBar(100.0);
  expectEvents({"SUBMITTED 1", "ACCEPTED 1"});
  EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
  expectFills({});
}

TEST_P(DuplicateOrderId, ATakenIdIsRefusedDuringABarAtOnce)
{
  for (const OrderKind& first : workingOrderKinds())
  {
    SCOPED_TRACE(first.name);
    sim.exec.submitOrder(first.make(1));
    sim.take();
    const double left = sim.left(1);
    sim.at(sim.clock.nowNs().raw() + 1).inBarCallback([&]
                                                      {
          sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 105.0));
          expectEvents({"REJECTED 1 duplicate_order_id"}); });
    EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
    sim.at(sim.clock.nowNs().raw() + 1).flatBar(100.0);
    expectEvents({});
    EXPECT_EQ(sim.left(1), left);
    sim.exec.cancelOrder(1);
    expectEvents({"CANCELED 1"});
  }
  expectFills({});
}

TEST_P(DuplicateOrderId, AnOrderHeldDuringABarHoldsItsId)
{
  sim.at(2).inBarCallback([&]
                          { sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); });
  expectTaken(1);
  sim.at(3).flatBar(100.0);
  expectEvents({"SUBMITTED 1", "ACCEPTED 1"});
  expectTaken(1);
  EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
  expectFills({});
}

TEST_P(DuplicateOrderId, AnOrderCancelledWhileItIsHeldLeavesItsIdFree)
{
  const std::function<void()> cancels[] = {[&]
                                           { sim.exec.cancelOrder(1); },
                                           [&]
                                           { sim.exec.cancelAllOrders(SYM); }};
  for (const auto& cancel : cancels)
  {
    sim.inBarCallback(
        [&]
        {
          sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
          cancel();
          expectEvents({"CANCELED 1"});
          sim.exec.submitOrder(limit(1, Side::BUY, 3.0, 94.0));
          expectEvents({});
        });
    sim.at(sim.clock.nowNs().raw() + 1).flatBar(100.0);
    expectEvents({"SUBMITTED 1", "ACCEPTED 1"});
    EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
    sim.exec.cancelOrder(1);
    expectFree(1);
    sim.exec.cancelOrder(1);
    sim.take();
  }
}

TEST_P(DuplicateOrderId, ACancelNextToARefusedSubmitIsForTheLiveOrder)
{
  sim.exec.setCancelAckLatency(10, 0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.take();
  sim.at(2).inBarCallback(
      [&]
      {
        sim.exec.submitOrder(limit(1, Side::BUY, 3.0, 94.0));
        sim.exec.cancelOrder(1);
      });
  expectEvents({"REJECTED 1 duplicate_order_id", "PENDING_CANCEL 1"});
  expectTaken(1);
  sim.at(20).book(100.0, 101.0);
  expectEvents({"CANCELED 1"});
  EXPECT_FALSE(sim.listed(1));
  sim.at(30).flatBar(90.0);
  expectEvents({});
  expectFills({});
}

TEST_P(DuplicateOrderId, AReplacementNextToARefusedSubmitIsForTheLiveOrder)
{
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.take();
  sim.at(2).inBarCallback(
      [&]
      {
        sim.exec.submitOrder(limit(1, Side::BUY, 3.0, 94.0));
        sim.exec.replaceOrder(1, limit(9, Side::BUY, 2.0, 93.0));
      });
  expectEvents({"REJECTED 1 duplicate_order_id", "REPLACED 1->9"});
  EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
  EXPECT_DOUBLE_EQ(sim.left(9), 2.0);
  expectTaken(9);
  expectFree(1);
}

TEST_P(DuplicateOrderId, OrdersHeldThroughAnOutageAreCheckedWhenTheyGoOut)
{
  sim.exec.setVenueAvailability(&sim.venue);
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.take();
  sim.venue.scheduleOutage(100, 100, OnOutage::HOLD);
  sim.at(150).exec.submitOrder(limit(1, Side::BUY, 5.0, 105.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 96.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 4.0, 105.0));
  expectEvents({});

  sim.at(300).book(100.0, 101.0);
  expectEvents({"REJECTED 1 duplicate_order_id", "SUBMITTED 2", "ACCEPTED 2",
                "REJECTED 2 duplicate_order_id"});
  EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
  EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
  expectFills({});
}

TEST_P(DuplicateOrderId, AnIdIsTakenForEverySymbol)
{
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.take();
  sim.exec.onBar(SYM + 1, Price::fromDouble(50.0));
  Order other = market(1, Side::BUY, 5.0);
  other.symbol = SYM + 1;
  sim.exec.submitOrder(other);
  expectEvents({"REJECTED 1 duplicate_order_id"});
  expectFills({});
  ASSERT_NE(sim.exec.findOrder(1), nullptr);
  EXPECT_EQ(sim.exec.findOrder(1)->symbol, SYM);
}

TEST_P(DuplicateOrderId, ARefusedOrderCancelsNothingForSelfTradePrevention)
{
  for (const STPMode mode : {STPMode::CancelNewest, STPMode::CancelOldest, STPMode::CancelBoth,
                             STPMode::Decrement})
  {
    SCOPED_TRACE(static_cast<int>(mode));
    sim.exec.setSTPMode(mode);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.exec.submitOrder(limit(2, Side::SELL, 1.0, 105.0));
    sim.take();
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 106.0));
    expectEvents({"REJECTED 1 duplicate_order_id"});
    EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
    EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
    sim.exec.cancelAllOrders(SYM);
  }
}

TEST_P(DuplicateOrderId, TheRateLimitRefusesFirst)
{
  sim.exec.setRateLimitPolicy(budget(2, 1000));
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 105.0));
  sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 105.0));
  expectEvents({"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 duplicate_order_id",
                "REJECTED_RATE_LIMIT 1"});
  EXPECT_EQ(spent(sim), 2u);

  EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
  sim.at(5000);
  expectTaken(1);
  sim.trade(90.0, 100.0, Side::SELL);
  expectFills({{1, 2.0, 98.0}});
}

TEST(DuplicateOrderIdEvents, TheRefusalCarriesTheRefusedOrderAndItsOwnTime)
{
  Simulator sim;
  sim.at(10).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.at(20).exec.submitOrder(limit(1, Side::SELL, 5.0, 120.0));

  ASSERT_EQ(sim.trail().back(), "REJECTED 1 duplicate_order_id");
  const OrderEvent& refusal = sim.events.back();
  EXPECT_EQ(refusal.order.side, Side::SELL);
  EXPECT_EQ(refusal.order.quantity, Quantity::fromDouble(5.0));
  EXPECT_EQ(refusal.order.price, Price::fromDouble(120.0));
  EXPECT_EQ(refusal.exchangeTsNs.raw(), 20);
  EXPECT_EQ(stampsOf(refusal), (std::array<int64_t, 8>{0, 0, 0, 0, 0, 20, 0, 0}));
}

TEST(DuplicateOrderIdEvents, TheFirstOrderKeepsItsTimestamps)
{
  Simulator sim;
  sim.exec.setSubmitAckLatency(10, 0);
  sim.at(10).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.at(15).exec.submitOrder(limit(1, Side::BUY, 5.0, 99.0));
  sim.at(20).book(100.0, 101.0);
  sim.at(25).exec.submitOrder(limit(1, Side::BUY, 5.0, 99.0));
  sim.at(30).trade(90.0, 100.0, Side::SELL);

  ASSERT_EQ(sim.trail().back(), "FILLED 1 2@98 maker");
  EXPECT_EQ(stampsOf(sim.events.back()), (std::array<int64_t, 8>{10, 20, 30, 30, 0, 0, 0, 0}));
}

TEST_P(DuplicateOrderId, ARefusalOverTheRateLimitLeavesTheTimestampsOfTheLiveOrder)
{
  sim.exec.setRateLimitPolicy(budget(1, 1'000'000));
  sim.at(10).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.at(20).exec.submitOrder(limit(1, Side::BUY, 2.0, 94.0));
  if (GetParam())
  {
    ASSERT_EQ(sim.trail().back(), "REJECTED_RATE_LIMIT 1");
    EXPECT_EQ(stampsOf(sim.events.back()), (std::array<int64_t, 8>{0, 0, 0, 0, 0, 20, 0, 0}));
  }
  sim.at(30).trade(80.0, 1000.0, Side::SELL);
  expectFills({{1, 1.0, 95.0}});
  if (GetParam())
  {
    ASSERT_EQ(sim.trail().back(), "FILLED 1 1@95 maker");
    EXPECT_EQ(stampsOf(sim.events.back()),
              (std::array<int64_t, 8>{10, 10, 30, 30, 0, 0, 0, 0}));
  }
}

// ---------------------------------------------------------------------------
// A replacement under a taken id
// ---------------------------------------------------------------------------

TEST_P(DuplicateOrderId, AReplacementCannotTakeTheIdOfAnotherWorkingOrder)
{
  for (const OrderKind& holder : workingOrderKinds())
  {
    SCOPED_TRACE(holder.name);
    sim.exec.submitOrder(holder.make(2));
    sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
    sim.take();
    const double left = sim.left(2);

    sim.exec.replaceOrder(1, limit(2, Side::BUY, 5.0, 97.0));
    const Trail events = sim.take();
    if (GetParam())
    {
      ASSERT_FALSE(events.empty());
      EXPECT_EQ(events.back(), "REPLACE_REJECTED 1 duplicate_order_id");
    }
    EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
    EXPECT_EQ(sim.left(2), left);
    ASSERT_NE(sim.exec.findOrder(1), nullptr);
    EXPECT_EQ(sim.exec.findOrder(1)->price, Price::fromDouble(98.0));

    sim.exec.cancelOrder(1);
    expectEvents({"CANCELED 1"});
    sim.exec.cancelOrder(2);
    expectEvents({"CANCELED 2"});
    EXPECT_FALSE(sim.listed(1) || sim.listed(2));
  }
}

TEST_P(DuplicateOrderId, AReplacementCannotTakeTheIdOfAnOrderOnItsWay)
{
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.exec.setSubmitAckLatency(10, 0);
  sim.exec.submitOrder(limit(2, Side::BUY, 3.0, 97.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 5.0, 96.0));
  sim.at(20).book(100.0, 101.0);
  EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
  EXPECT_DOUBLE_EQ(sim.left(2), 3.0);
  sim.at(21).trade(90.0, 100.0, Side::SELL);
  EXPECT_DOUBLE_EQ(sim.filled(1), 2.0);
  EXPECT_DOUBLE_EQ(sim.filled(2), 3.0);
}

TEST_P(DuplicateOrderId, TheIdOfAReplacementIsCheckedWhenItTakesEffect)
{
  sim.exec.setReplaceAckLatency(10, 0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 98.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 2.0, 97.0));
  sim.exec.submitOrder(limit(3, Side::BUY, 3.0, 96.0));
  // 4 is free now and taken later, 2 is taken now and free later.
  sim.exec.replaceOrder(1, limit(4, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(3, limit(2, Side::BUY, 3.0, 94.0));
  sim.at(5).exec.submitOrder(limit(4, Side::BUY, 4.0, 93.0));
  sim.exec.cancelOrder(2);
  sim.at(20).book(100.0, 101.0);

  EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
  EXPECT_DOUBLE_EQ(sim.left(4), 4.0);
  EXPECT_DOUBLE_EQ(sim.left(2), 3.0);
  EXPECT_FALSE(sim.listed(3));
  if (GetParam())
  {
    EXPECT_EQ(sim.trailOf(1).back(), "REPLACE_REJECTED 1 duplicate_order_id");
    EXPECT_EQ(sim.trailOf(3).back(), "REPLACED 3->2");
  }
}

TEST(DuplicateOrderIdEvents, AnIdTakenWhileTheReplacementIsReportedIsTaken)
{
  Simulator sim;
  sim.exec.setReplaceAckLatency(10, 0);
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 5.0, 97.0));
  sim.strategy = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::REPLACE_ACCEPTED)
    {
      sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 96.0));
    }
  };
  sim.take();
  sim.at(20).book(100.0, 101.0);
  EXPECT_EQ(sim.trail(), (Trail{"REPLACE_ACCEPTED 1->2", "SUBMITTED 2", "ACCEPTED 2",
                                "REPLACE_REJECTED 1 duplicate_order_id"}));
  EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
  EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
}

TEST_P(DuplicateOrderId, AReplacementCannotMixUpOrdersOfWhichSomeAreHeldDuringABar)
{
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.take();
  sim.at(2).inBarCallback(
      [&]
      {
        sim.exec.submitOrder(limit(2, Side::BUY, 2.0, 94.0));
        sim.exec.submitOrder(limit(3, Side::BUY, 3.0, 93.0));
        sim.exec.replaceOrder(1, limit(2, Side::BUY, 7.0, 96.0));
        expectEvents({"REPLACE_REJECTED 1 duplicate_order_id"});
        sim.exec.replaceOrder(2, limit(1, Side::BUY, 7.0, 96.0));
        sim.exec.replaceOrder(2, limit(3, Side::BUY, 7.0, 96.0));
        expectEvents({"REPLACE_REJECTED 2 duplicate_order_id",
                      "REPLACE_REJECTED 2 duplicate_order_id"});
        sim.exec.replaceOrder(3, limit(4, Side::BUY, 4.0, 92.0));
        expectEvents({"REPLACED 3->4"});
        sim.exec.submitOrder(limit(4, Side::BUY, 7.0, 96.0));
        expectEvents({"REJECTED 4 duplicate_order_id"});
        sim.exec.submitOrder(limit(3, Side::BUY, 0.5, 91.0));
        expectEvents({});
      });
  sim.at(3).flatBar(100.0);
  if (GetParam())
  {
    EXPECT_EQ(sim.trailOf(1), Trail{});
  }
  sim.take();
  sim.at(4).trade(80.0, 1000.0, Side::SELL);
  EXPECT_DOUBLE_EQ(sim.filled(1), 1.0);
  EXPECT_DOUBLE_EQ(sim.filled(2), 2.0);
  EXPECT_DOUBLE_EQ(sim.filled(3), 0.5);
  EXPECT_DOUBLE_EQ(sim.filled(4), 4.0);
  EXPECT_EQ(sim.exec.fills().size(), 4u);
}

TEST_P(DuplicateOrderId, AReplacementOnItsWayLosesItsIdToAnOrderHeldDuringABar)
{
  sim.exec.setReplaceAckLatency(10, 0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 7.0, 96.0));
  sim.at(5).inBarCallback([&]
                          { sim.exec.submitOrder(limit(2, Side::BUY, 2.0, 94.0)); });
  sim.take();
  sim.at(20).book(100.0, 101.0);
  expectEvents({"REPLACE_REJECTED 1 duplicate_order_id"});
  sim.at(21).flatBar(100.0);
  EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
  EXPECT_DOUBLE_EQ(sim.left(2), 2.0);
}

TEST(DuplicateOrderIdEvents, AReplacementCannotTakeTheIdOfAnOrderFromAnEventOfThatOrder)
{
  using enum OrderEventStatus;
  for (const OrderEventStatus when : {SUBMITTED, ACCEPTED, PENDING_TRIGGER, TRIGGERED})
  {
    SCOPED_TRACE(nameOf(when));
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.order.id == 2 && ev.status == when)
      {
        sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
      }
    };
    sim.exec.submitOrder(conditional(2, OrderType::STOP_LIMIT, Side::SELL, 3.0, 98.0, 99.0));
    sim.at(2).trade(97.5, 1.0, Side::SELL);
    EXPECT_EQ(sim.trailOf(1),
              (Trail{"SUBMITTED 1", "ACCEPTED 1", "REPLACE_REJECTED 1 duplicate_order_id"}));

    sim.at(3).trade(80.0, 1000.0, Side::SELL);
    sim.at(4).trade(120.0, 1000.0, Side::BUY);
    EXPECT_DOUBLE_EQ(sim.filled(1), 1.0);
    EXPECT_DOUBLE_EQ(sim.filled(2), 3.0);
  }
}

TEST_P(DuplicateOrderId, AReplacementMayKeepItsId)
{
  for (const int64_t latencyNs : {0, 10})
  {
    sim.exec.setReplaceAckLatency(latencyNs, 0);
    for (const OrderKind& kind : workingOrderKinds())
    {
      SCOPED_TRACE(std::string(kind.name) + ", latency " + std::to_string(latencyNs));
      sim.exec.submitOrder(kind.make(1));
      Order larger = kind.make(1);
      larger.quantity = Quantity::fromDouble(12.0);
      sim.exec.replaceOrder(1, larger);
      sim.at(sim.clock.nowNs().raw() + 20).book(100.0, 101.0);
      if (GetParam())
      {
        const Trail events = sim.trail();
        EXPECT_EQ(std::count(events.begin(), events.end(), "REPLACED 1->1"), 1);
        EXPECT_EQ(std::count_if(events.begin(), events.end(), [](const std::string& line)
                                { return line.starts_with("REPLACE_REJECTED"); }),
                  0);
      }
      const std::optional<Order> now = sim.exec.orderAsRequested(1);
      ASSERT_TRUE(now.has_value());
      EXPECT_EQ(now->quantity, larger.quantity);
      expectTaken(1);
      sim.exec.cancelOrder(1);
      EXPECT_FALSE(sim.listed(1));
      sim.take();
    }
  }
}

TEST_P(DuplicateOrderId, AReplacementMovesTheIdItTakes)
{
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 98.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 2.0, 97.0));
  expectTaken(2);
  expectFree(1);
  EXPECT_DOUBLE_EQ(sim.left(2), 2.0);
}

// ---------------------------------------------------------------------------
// When an id is free again
// ---------------------------------------------------------------------------

TEST_P(DuplicateOrderId, TheIdOfAnEndedOrderIsFree)
{
  struct End
  {
    const char* name;
    std::function<void()> play;
  };
  int64_t now = 1;
  const auto step = [&]
  { sim.at(now += 10); };
  const End ends[] = {
      {"filled at once", [&]
       { sim.exec.submitOrder(market(1, Side::BUY, 1.0)); }},
      {"filled in the book", [&]
       {
         sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
         step();
         sim.trade(98.0, 5.0, Side::SELL);
       }},
      {"filled after its trigger", [&]
       {
         sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 95.0));
         step();
         sim.trade(94.0, 5.0, Side::SELL);
       }},
      {"cancelled", [&]
       {
         sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
         sim.exec.cancelOrder(1);
       }},
      {"cancelled before its trigger", [&]
       {
         sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 80.0));
         sim.exec.cancelOrder(1);
       }},
      {"cancelled with all", [&]
       {
         sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
         sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 99.0));
         sim.exec.cancelAllOrders(SYM);
       }},
      {"immediate or cancel", [&]
       { sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 90.0, TimeInForce::IOC)); }},
      {"expired", [&]
       {
         sim.exec.submitOrder(goodTill(limit(1, Side::BUY, 1.0, 95.0), now + 5));
         step();
       }},
      {"refused", [&]
       {
         Order exit = limit(1, Side::SELL, 1.0, 105.0);
         exit.symbol = SYM + 1;
         exit.flags.reduceOnly = 1;
         sim.exec.submitOrder(exit);
       }},
      {"reset", [&]
       {
         sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
         sim.exec.reset();
       }},
  };
  for (const End& end : ends)
  {
    SCOPED_TRACE(end.name);
    step();
    sim.book(100.0, 101.0);
    end.play();
    sim.book(100.0, 101.0);
    EXPECT_FALSE(sim.listed(1));
    expectFree(1);
    expectTaken(1);
    sim.exec.cancelOrder(1);
    sim.take();
  }
}

TEST_P(DuplicateOrderId, AnOrderTheRateLimitRefusedLeavesItsIdFree)
{
  sim.exec.setRateLimitPolicy(budget(1, 1000));
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 95.0));
  EXPECT_FALSE(sim.listed(2));
  sim.at(5000);
  expectFree(2);
}

TEST_P(DuplicateOrderId, AnOrderHoldsItsIdUntilItsCancelIsAnswered)
{
  sim.exec.setCancelAckLatency(10, 0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.cancelOrder(1);
  expectTaken(1);
  sim.at(20).book(100.0, 101.0);
  expectFree(1);
}

TEST_P(DuplicateOrderId, AnOrderThatFilledBeforeItsRequestsArrivedLeavesItsIdFree)
{
  sim.exec.setCancelAckLatency(10, 0);
  sim.exec.setReplaceAckLatency(10, 0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.cancelOrder(1);
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  sim.take();
  sim.at(5).trade(90.0, 100.0, Side::SELL);
  expectEvents({"FILLED 1 1@95 maker", "REJECTED 1 late_cancel_after_fill",
                "REPLACE_REJECTED 1 late_replace_after_fill"});
  expectFree(2);
  expectFree(1);
  sim.take();
  // Nothing of the old requests reaches the new orders.
  sim.at(50).book(100.0, 101.0);
  expectEvents({});
  EXPECT_DOUBLE_EQ(sim.left(1), 0.25);
  EXPECT_DOUBLE_EQ(sim.left(2), 0.25);
}

TEST(DuplicateOrderIdEvents, AnOrderUnderAReusedIdStartsWithItsOwnTimestamps)
{
  Simulator sim;
  sim.at(10).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.at(20).exec.cancelOrder(1);
  sim.at(30).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  EXPECT_EQ(stampsOf(sim.events.back()), (std::array<int64_t, 8>{30, 30, 0, 0, 0, 0, 0, 0}));
}

// ---------------------------------------------------------------------------
// From the events of the order itself
// ---------------------------------------------------------------------------

TEST(DuplicateOrderIdEvents, AnOrderHoldsItsIdInEveryEventBeforeItsLast)
{
  using enum OrderEventStatus;
  for (const OrderEventStatus when :
       {SUBMITTED, ACCEPTED, PENDING_TRIGGER, TRIGGERED, PARTIALLY_FILLED})
  {
    SCOPED_TRACE(nameOf(when));
    Simulator sim;
    sim.exec.setQueueModel(QueueModel::TOB, 1);
    sim.at(1).book(100.0, 101.0);
    bool sent = false;
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == when && !sent)
      {
        sent = true;
        sim.exec.submitOrder(limit(1, Side::SELL, 7.0, 120.0));
      }
    };
    sim.exec.submitOrder(conditional(1, OrderType::STOP_LIMIT, Side::SELL, 3.0, 98.0, 99.0));
    sim.at(2).trade(97.5, 1.0, Side::SELL);
    sim.at(3).book(97.0, 99.0, 5.0, 1.0);
    sim.at(4).trade(99.0, 2.0, Side::BUY);
    sim.at(5).trade(100.0, 50.0, Side::BUY);

    EXPECT_TRUE(sent);
    const Trail events = sim.trail();
    EXPECT_EQ(std::count(events.begin(), events.end(), "REJECTED 1 duplicate_order_id"), 1);
    EXPECT_EQ(std::count(events.begin(), events.end(), "SUBMITTED 1"), 1);
    EXPECT_DOUBLE_EQ(sim.filled(1), 3.0);
    EXPECT_FALSE(sim.listed(1));
  }
}

TEST(DuplicateOrderIdEvents, TheLastEventOfAnOrderFreesItsId)
{
  using enum OrderEventStatus;
  for (const OrderEventStatus last : {FILLED, CANCELED, EXPIRED})
  {
    SCOPED_TRACE(nameOf(last));
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(goodTill(limit(1, Side::BUY, 1.0, 95.0), 50));
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == last)
      {
        sim.exec.submitOrder(limit(1, Side::BUY, 4.0, 90.0));
      }
    };
    sim.at(10);
    if (last == FILLED)
    {
      sim.trade(94.0, 1.0, Side::SELL);
    }
    else if (last == CANCELED)
    {
      sim.exec.cancelOrder(1);
    }
    sim.at(60).book(100.0, 101.0);
    sim.strategy = nullptr;

    EXPECT_DOUBLE_EQ(sim.left(1), 4.0);
    EXPECT_EQ(sim.trail().back(), "ACCEPTED 1");
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 90.0));
    EXPECT_EQ(sim.trail().back(), "REJECTED 1 duplicate_order_id");
  }
}

TEST(DuplicateOrderIdEvents, OrdersThatEndTogetherFreeTheirIdsOneByOne)
{
  struct End
  {
    const char* name;
    const char* status;
    std::function<void(Simulator&)> play;
  };
  const End ends[] = {
      {"cancelled", "CANCELED", [](Simulator& sim)
       { sim.exec.cancelAllOrders(SYM); }},
      {"expired", "EXPIRED", [](Simulator& sim)
       { sim.at(60).book(100.0, 101.0); }},
      {"dropped by an outage", "CANCELED", [](Simulator& sim)
       {
         sim.exec.setVenueAvailability(&sim.venue);
         sim.venue.scheduleOutage(10, 10, OnOutage::CANCEL_ALL);
         sim.at(30).book(100.0, 101.0);
       }},
  };
  for (const End& end : ends)
  {
    SCOPED_TRACE(end.name);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(goodTill(limit(1, Side::BUY, 1.0, 95.0), 50));
    sim.exec.submitOrder(goodTill(limit(2, Side::BUY, 1.0, 94.0), 50));
    sim.take();
    const std::string status = end.status;
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (nameOf(ev.status) == status)
      {
        // The one whose event this is, and the other one.
        sim.exec.submitOrder(limit(ev.order.id, Side::BUY, 4.0, 90.0));
        sim.exec.submitOrder(limit(3 - ev.order.id, Side::BUY, 5.0, 90.0));
      }
    };
    end.play(sim);
    EXPECT_EQ(sim.trail(),
              (Trail{status + " 1", "SUBMITTED 1", "ACCEPTED 1", "REJECTED 2 duplicate_order_id",
                     status + " 2", "SUBMITTED 2", "ACCEPTED 2", "REJECTED 1 duplicate_order_id"}));
    EXPECT_DOUBLE_EQ(sim.left(1), 4.0);
    EXPECT_DOUBLE_EQ(sim.left(2), 4.0);
  }
}

TEST(DuplicateOrderIdEvents, AnOrderWhoseRestIsCancelledAtOnceHoldsItsIdUntilThen)
{
  struct Rest
  {
    const char* name;
    const char* fill;
    std::function<void(Simulator&)> play;
  };
  const Rest rests[] = {
      {"immediate or cancel", "PARTIALLY_FILLED 2 5@101 taker", [](Simulator& sim)
       { sim.exec.submitOrder(limit(2, Side::BUY, 7.0, 101.0, TimeInForce::IOC)); }},
      {"nothing left to reduce", "PARTIALLY_FILLED 2 1@110 maker", [](Simulator& sim)
       {
         sim.exec.submitOrder(market(1, Side::BUY, 2.0));
         Order exit = limit(2, Side::SELL, 2.0, 110.0);
         exit.flags.reduceOnly = 1;
         sim.exec.submitOrder(exit);
         sim.exec.submitOrder(market(3, Side::SELL, 1.0));
         sim.at(3).trade(111.0, 5.0, Side::BUY);
       }},
  };
  for (const Rest& rest : rests)
  {
    SCOPED_TRACE(rest.name);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 89.0));
    sim.on(rest.fill, [&]
           { sim.exec.replaceOrder(9, limit(2, Side::BUY, 1.0, 90.0)); });
    sim.on("CANCELED 2", [&]
           { sim.exec.replaceOrder(9, limit(2, Side::BUY, 1.0, 90.0)); });
    rest.play(sim);
    const Trail events = sim.trail();
    ASSERT_GE(events.size(), 4u);
    EXPECT_EQ(Trail(events.end() - 4, events.end()),
              (Trail{rest.fill, "REPLACE_REJECTED 9 duplicate_order_id", "CANCELED 2",
                     "REPLACED 9->2"}));
    EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
  }
}

TEST(DuplicateOrderIdEvents, AFilledOrderHoldsItsIdUntilItsLastLateAnswer)
{
  for (const int cancels : {0, 1, 2})
  {
    for (const int replacements : {0, 1, 2})
    {
      SCOPED_TRACE(std::to_string(cancels) + " cancels, " + std::to_string(replacements) +
                   " replacements");
      Simulator sim;
      sim.exec.setCancelAckLatency(100, 0);
      sim.exec.setReplaceAckLatency(100, 0);
      sim.at(1).book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      for (int i = 0; i < replacements; ++i)
      {
        sim.exec.replaceOrder(1, limit(2 + i, Side::BUY, 1.0, 94.0));
      }
      for (int i = 0; i < cancels; ++i)
      {
        sim.exec.cancelOrder(1);
      }
      sim.take();
      sim.strategy = [&](const OrderEvent& ev)
      {
        if (ev.status == OrderEventStatus::FILLED || ev.rejectReason.starts_with("late_"))
        {
          sim.exec.submitOrder(limit(1, Side::BUY, 4.0, 90.0));
        }
      };
      sim.at(10).trade(94.5, 1.0, Side::SELL);

      Trail answers{"FILLED 1 1@95 maker"};
      answers.insert(answers.end(), cancels, "REJECTED 1 late_cancel_after_fill");
      answers.insert(answers.end(), replacements, "REPLACE_REJECTED 1 late_replace_after_fill");
      Trail expected;
      for (const std::string& answer : answers)
      {
        expected.insert(expected.end(), {answer, "REJECTED 1 duplicate_order_id"});
      }
      expected.back() = "SUBMITTED 1";
      expected.push_back("ACCEPTED 1");
      EXPECT_EQ(sim.take(), expected);

      sim.at(500).book(100.0, 101.0);
      EXPECT_EQ(sim.trail(), Trail{});
      EXPECT_DOUBLE_EQ(sim.left(1), 4.0);
    }
  }
}

TEST(DuplicateOrderIdEvents, AnIdAnotherReplacementAsksForStillNamesItsOwnOrder)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.setReplaceAckLatency(10, 0);
  sim.exec.submitOrder(limit(3, Side::BUY, 3, 95));
  sim.exec.submitOrder(limit(9, Side::BUY, 1, 94));
  sim.exec.replaceOrder(3, limit(9, Side::BUY, 5, 93));
  const std::optional<Order> nine = sim.exec.orderAsRequested(9);
  ASSERT_TRUE(nine.has_value());
  EXPECT_EQ(nine->price.toDouble(), 94.0);
  EXPECT_EQ(nine->quantity.toDouble(), 1.0);
}

TEST(DuplicateOrderIdEvents, ASubmitUnderTheIdOfTheOrderOfThisEventIsRefused)
{
  for (const char* event : {"SUBMITTED 2", "ACCEPTED 2", "PARTIALLY_FILLED 2 5@101 taker"})
  {
    SCOPED_TRACE(event);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    const Order order = limit(2, Side::BUY, 8, 101, TimeInForce::IOC);
    sim.on(event, [&]
           { sim.exec.submitOrder(order); });
    sim.exec.submitOrder(order);
    const Trail trail = sim.trail();
    EXPECT_EQ(std::ranges::count(trail, "SUBMITTED 2"), 1);
    EXPECT_EQ(std::ranges::count(trail, "REJECTED 2 duplicate_order_id"), 1);
  }
}

TEST(DuplicateOrderIdEvents, ASubmitBehindTheCancelOfTheOrderOfThisEventGoesOut)
{
  for (const char* event : {"SUBMITTED 2", "ACCEPTED 2"})
  {
    SCOPED_TRACE(event);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.on(event, [&]
           {
             sim.exec.cancelOrder(2);
             sim.exec.submitOrder(limit(2, Side::BUY, 7, 90)); });
    sim.exec.submitOrder(limit(2, Side::BUY, 1, 95));
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "CANCELED 2", "SUBMITTED 2",
                                 "ACCEPTED 2"}));
    EXPECT_DOUBLE_EQ(sim.left(2), 7.0);
  }
}

// The prices of one event move two trailing stops; the update of the first one
// gives the second another trigger.
TEST(DuplicateOrderIdEvents, ATrailingUpdateIsNotSentAfterTheTriggerWasReplaced)
{
  Simulator sim;
  sim.at(1).trade(100.0, 1.0, Side::BUY);
  sim.exec.submitOrder(trailing(1, Side::SELL, 1, 5));
  sim.exec.submitOrder(trailing(2, Side::SELL, 1, 5));
  sim.on("TRAILING_UPDATED 1 @98", [&]
         {
           Order next = trailing(2, Side::SELL, 1, 4);
           next.triggerPrice = Price::fromDouble(99.0);
           sim.exec.replaceOrder(2, next); });
  sim.take();
  sim.at(2).trade(103.0, 1.0, Side::BUY);
  EXPECT_EQ(std::ranges::count(sim.trailOf(2), "TRAILING_UPDATED 2 @98"), 0);
}

// Cancel-all with late acks asks for the orders one by one.
TEST(DuplicateOrderIdEvents, CancelAllDoesNotAskForTheNextOrderWithAnId)
{
  Simulator sim;
  sim.exec.setSTPMode(STPMode::CancelOldest);
  sim.at(1).book(100.0, 101.0);
  Order first = limit(1, Side::SELL, 1, 110);
  Order second = limit(2, Side::BUY, 1, 95);
  first.accountId = second.accountId = 1;
  sim.exec.submitOrder(first);
  sim.exec.submitOrder(second);
  sim.exec.setCancelAckLatency(10, 0);
  sim.take();
  sim.on("PENDING_CANCEL 1", [&]
         {
           Order taker = limit(3, Side::SELL, 1, 95);
           taker.accountId = 1;
           sim.exec.submitOrder(taker);
           sim.exec.submitOrder(limit(2, Side::BUY, 7, 90)); });
  sim.exec.cancelAllOrders(SYM);
  sim.at(20).book(100.0, 101.0);
  EXPECT_FALSE(sim.listed(1));
  EXPECT_DOUBLE_EQ(sim.left(2), 7.0);
}

// Both wait for the end of the outage, and the order fills before the cancel-all
// has its turn.
TEST(DuplicateOrderIdEvents, CancelAllLeavesTheIdOfAnOrderThatIsDoneFree)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  refuseSubmits(sim);
  sim.at(11).exec.submitOrder(market(1, Side::BUY, 1.0));
  sim.exec.cancelAllOrders(SYM);
  sim.at(21).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@101 taker"}));
  sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 95.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
}

// A replacement is the same order, also when it goes to the back of the queue or
// gets another id on the way.
TEST(DuplicateOrderIdEvents, CancelAllTakesTheOrdersThatItsOwnEventsReplace)
{
  for (const OrderId next : {6, 7})
  {
    SCOPED_TRACE("replaced by " + std::to_string(next));
    Simulator sim;
    sim.exec.setCancelAckLatency(10, 0);
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(6, Side::BUY, 1.0, 95.0));
    sim.on("CANCELED 18", [&]
           { sim.exec.replaceOrder(6, limit(next, Side::BUY, 4.0, 96.0)); });
    sim.take();
    sim.inBarCallback(
        [&]
        {
          sim.exec.submitOrder(limit(18, Side::BUY, 1.0, 94.0));
          sim.exec.cancelAllOrders(SYM);
        });
    const std::string id = std::to_string(next);
    EXPECT_EQ(sim.take(), (Trail{"CANCELED 18", "REPLACED 6->" + id, "PENDING_CANCEL " + id}));
    sim.at(50).book(100.0, 101.0);
    sim.trade(90.0, 50.0, Side::SELL);
    EXPECT_EQ(sim.take(), (Trail{"CANCELED " + id}));
  }
}

// Order 1 is asked for first; its event moves 2 to 4 and 4 to 5, and gives the
// id 2 to an order that was sent after the cancel.
TEST(DuplicateOrderIdEvents, CancelAllFollowsAnOrderAndNotTheIdItHad)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  for (const OrderId id : {1, 2, 3})
  {
    sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 95.0));
  }
  sim.exec.setCancelAckLatency(10, 0);
  sim.take();
  sim.on("PENDING_CANCEL 1", [&]
         {
           sim.exec.replaceOrder(2, limit(4, Side::BUY, 1.0, 94.0));
           sim.exec.replaceOrder(4, limit(5, Side::BUY, 1.0, 93.0));
           sim.exec.submitOrder(limit(2, Side::BUY, 7.0, 92.0)); });
  sim.exec.cancelAllOrders(SYM);
  // The id 2 was free only if the replacement had taken effect.
  EXPECT_TRUE(sim.listed(5));
  sim.at(50).book(100.0, 101.0);
  EXPECT_FALSE(sim.listed(1));
  EXPECT_FALSE(sim.listed(3));
  EXPECT_FALSE(sim.listed(5));
  EXPECT_DOUBLE_EQ(sim.left(2), 7.0);
}

// A cancel-all from an event of another one leaves the first one its orders.
TEST(DuplicateOrderIdEvents, ACancelAllInsideACancelAllAsksForTheOrdersOfItsSymbol)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 95.0));
  Order other = limit(3, Side::BUY, 1.0, 95.0);
  other.symbol = SYM + 1;
  sim.exec.submitOrder(other);
  sim.exec.setCancelAckLatency(10, 0);
  sim.take();
  sim.on("PENDING_CANCEL 1", [&]
         { sim.exec.cancelAllOrders(SYM + 1); });
  sim.on("PENDING_CANCEL 3", [&]
         { sim.exec.replaceOrder(2, limit(4, Side::BUY, 1.0, 94.0)); });
  sim.exec.cancelAllOrders(SYM);
  EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 1", "PENDING_CANCEL 3", "REPLACED 2->4",
                               "PENDING_CANCEL 4"}));
}

TEST(DuplicateOrderIdEvents, ARefusedOrderWasCreatedWhenItWasRefused)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  for (const OrderId id : {1, 3})
  {
    sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 95.0));
  }
  sim.at(500).take();
  sim.inBarCallback([&]
                    { sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); });
  sim.exec.submitOCO(restingPair());
  sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0));
  ASSERT_EQ(sim.trail(),
            (Trail{"REJECTED 1 duplicate_order_id", "REJECTED 1 duplicate_order_id",
                   "REJECTED 2 duplicate_order_id", "REJECTED 3 duplicate_order_id"}));
  for (const OrderEvent& ev : sim.events)
  {
    EXPECT_EQ(ev.order.createdAt, fromUnixNs(500)) << describe(ev);
  }
}

// ---------------------------------------------------------------------------
// Submits that wait for the end of an outage
// ---------------------------------------------------------------------------

TEST(DuplicateOrderIdEvents, AnIdAWaitingSubmitAsksForIsRefusedDuringABar)
{
  Simulator sim;
  askForTheIdOfAnOrderThatFills(sim);
  sim.inBarCallback([&]
                    { sim.exec.submitOrder(limit(3, Side::BUY, 4.0, 85.0)); });
  EXPECT_EQ(sim.take(), (Trail{"REJECTED 3 duplicate_order_id"}));
  sim.at(30).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3"}));
  EXPECT_DOUBLE_EQ(sim.left(3), 2.0);
}

TEST(DuplicateOrderIdEvents, OfTwoWaitingSubmitsTheFirstGetsTheIdThatBecameFree)
{
  Simulator sim;
  askForTheIdOfAnOrderThatFills(sim);
  sim.exec.submitOrder(limit(3, Side::BUY, 4.0, 85.0));
  EXPECT_EQ(sim.take(), Trail{});
  sim.at(30).book(100.0, 101.0);
  EXPECT_EQ(sim.take(),
            (Trail{"SUBMITTED 3", "ACCEPTED 3", "REJECTED 3 duplicate_order_id"}));
  EXPECT_DOUBLE_EQ(sim.left(3), 2.0);
}

TEST_P(DuplicateOrderId, CancelAllEndsAnOrderOnceThoughTwoSubmitsAskedForItsId)
{
  refuseSubmits(sim);
  sim.at(11).exec.submitOrder(limit(3, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(3, Side::BUY, 2.0, 95.0));
  sim.exec.cancelAllOrders(SYM);
  sim.at(30).book(100.0, 101.0);
  expectEvents({"SUBMITTED 3", "ACCEPTED 3", "REJECTED 3 duplicate_order_id", "CANCELED 3"});
  EXPECT_FALSE(sim.listed(3));
}

TEST_P(DuplicateOrderId, CancelAllAsksOnceForAnOrderThoughTwoSubmitsAskedForItsId)
{
  sim.exec.setCancelAckLatency(10, 0);
  refuseSubmits(sim);
  sim.at(11).exec.submitOrder(limit(3, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(3, Side::BUY, 2.0, 95.0));
  sim.exec.cancelAllOrders(SYM);
  sim.at(30).book(100.0, 101.0);
  expectEvents({"SUBMITTED 3", "ACCEPTED 3", "REJECTED 3 duplicate_order_id",
                "PENDING_CANCEL 3"});
  sim.at(60).book(100.0, 101.0);
  expectEvents({"CANCELED 3"});
  EXPECT_FALSE(sim.listed(3));
}

// The first of the two fills on arrival, so its id is free for the second.
TEST_P(DuplicateOrderId, CancelAllTakesTheSecondOfTwoSubmitsWhereTheFirstIsFilled)
{
  refuseSubmits(sim);
  sim.at(11).exec.submitOrder(limit(3, Side::BUY, 1.0, 101.0));
  sim.exec.submitOrder(limit(3, Side::BUY, 2.0, 95.0));
  sim.exec.cancelAllOrders(SYM);
  sim.at(30).book(100.0, 101.0);
  expectFills({{3, 1.0, 101.0}});
  EXPECT_FALSE(sim.listed(3));
}

// Both cancels wait for the venue. Order 7 fills, and the replacement of 6 that
// was on its way takes its id: two cancels for one order.
TEST(DuplicateOrderIdEvents, CancelAllEndsAnOrderOnceThatTakesTheIdOfAnother)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(6, Side::BUY, 1.0, 94.0));
  sim.exec.submitOrder(limit(7, Side::BUY, 1.0, 99.0));
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(10, 10, OutageType::CancelOnlyDown);
  sim.exec.setReplaceAckLatency(8, 0);
  sim.at(5).exec.replaceOrder(6, limit(7, Side::BUY, 1.0, 93.0));
  sim.at(11).exec.cancelAllOrders(SYM);
  sim.at(12).trade(98.5, 50.0, Side::SELL);
  sim.take();
  sim.at(30).book(100.0, 101.0);
  const Trail trail = sim.take();
  EXPECT_EQ(std::ranges::count(trail, "CANCELED 7"), 1);
  EXPECT_FALSE(sim.listed(7));
}

// The handler throws while the cancels of the others are still to be sent.
TEST(DuplicateOrderIdEvents, ACancelAllAfterOneThatThrewAsksForItsOwnOrders)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 95.0));
  Order other = limit(3, Side::BUY, 1.0, 95.0);
  other.symbol = SYM + 1;
  sim.exec.submitOrder(other);
  sim.exec.setCancelAckLatency(10, 0);
  sim.take();
  sim.on("PENDING_CANCEL 1", []
         { throw std::runtime_error("handler"); });
  EXPECT_THROW(sim.exec.cancelAllOrders(SYM), std::runtime_error);
  sim.take();
  sim.exec.cancelAllOrders(SYM + 1);
  EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 3"}));
}

TEST(DuplicateOrderIdEvents, AnIdAWaitingSubmitAsksForIsRefusedToAPairAndABracket)
{
  const std::pair<std::function<void(Simulator&)>, Trail> askers[] = {
      {[](Simulator& sim)
       {
         sim.exec.submitOCO({.order1 = limit(3, Side::BUY, 4.0, 85.0),
                             .order2 = limit(9, Side::SELL, 4.0, 115.0)});
       },
       {"REJECTED 3 duplicate_order_id", "REJECTED 9 duplicate_order_id"}},
      {[](Simulator& sim)
       { sim.exec.submitBracket(bracket(1, 85.0, 110.0, 70.0, 4.0)); },
       {"REJECTED 3 duplicate_order_id"}},
  };
  for (const auto& [ask, refused] : askers)
  {
    SCOPED_TRACE(refused.size() == 2 ? "pair" : "bracket");
    Simulator sim;
    askForTheIdOfAnOrderThatFills(sim);
    ask(sim);
    EXPECT_EQ(sim.take(), refused);
    sim.at(30).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3"}));
    EXPECT_DOUBLE_EQ(sim.left(3), 2.0);
  }
}

TEST(DuplicateOrderIdEvents, ASubmitThatWaitsHoldsItsFreeIdAgainstReplacements)
{
  {
    SCOPED_TRACE("a replacement on its way");
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    refuseSubmits(sim);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.exec.setReplaceAckLatency(10, 0);
    sim.at(5).exec.replaceOrder(1, limit(7, Side::BUY, 1.0, 94.0));
    sim.at(11).exec.submitOrder(limit(7, Side::BUY, 2.0, 90.0));
    sim.take();
    sim.at(16).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"REPLACE_REJECTED 1 duplicate_order_id"}));
    sim.at(30).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 7", "ACCEPTED 7"}));
    EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
    EXPECT_DOUBLE_EQ(sim.left(7), 2.0);
  }
  {
    SCOPED_TRACE("a replacement of an order held during a bar");
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    refuseSubmits(sim);
    sim.at(11).exec.submitOrder(limit(7, Side::BUY, 2.0, 90.0));
    sim.inBarCallback([&]
                      {
                        sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
                        sim.exec.replaceOrder(1, limit(7, Side::BUY, 1.0, 94.0)); });
    EXPECT_EQ(sim.take(), (Trail{"REPLACE_REJECTED 1 duplicate_order_id"}));
    sim.at(30).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 7", "ACCEPTED 7"}));
    EXPECT_DOUBLE_EQ(sim.left(7), 2.0);
  }
}

// ---------------------------------------------------------------------------
// Submits from an event
// ---------------------------------------------------------------------------

TEST(DuplicateOrderIdEvents, ASubmitBehindTheRenamingOfTheOrderOfThisEventGoesOut)
{
  for (const char* event : {"SUBMITTED 1", "ACCEPTED 1"})
  {
    SCOPED_TRACE(event);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.on(event, [&]
           {
             sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
             sim.exec.submitOrder(limit(1, Side::BUY, 3.0, 93.0)); });
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    EXPECT_EQ(sim.take(),
              (Trail{"SUBMITTED 1", "ACCEPTED 1", "REPLACED 1->2", "SUBMITTED 1", "ACCEPTED 1"}));
    EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
    EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
  }
}

TEST(DuplicateOrderIdEvents, AnOrderHeldDuringABarIsSentAgainFromItsRefusalByTheRateLimit)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.setRateLimitPolicy(budget(1, 1000));
  sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 90.0));
  sim.inBarCallback([&]
                    { sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); });
  sim.take();
  sim.on("REJECTED_RATE_LIMIT 1", [&]
         {
           sim.exec.clearRateLimitPolicy();
           sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 95.0)); });
  sim.at(10).flatBar(100.0);
  EXPECT_EQ(sim.take(), (Trail{"REJECTED_RATE_LIMIT 1", "SUBMITTED 1", "ACCEPTED 1"}));
  EXPECT_DOUBLE_EQ(sim.left(1), 2.0);
}

TEST(DuplicateOrderIdEvents, ASubmitBehindAnOrderSelfTradePreventionRefusesGoesOutAtOnce)
{
  Simulator sim;
  sim.exec.setSTPMode(STPMode::CancelBoth);
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(9, Side::SELL, 1.0, 100.5));
  sim.take();
  sim.on("CANCELED 9", [&]
         {
           sim.exec.cancelOrder(1);
           sim.exec.submitOrder(limit(1, Side::BUY, 3.0, 95.0)); });
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 100.5));
  EXPECT_EQ(sim.take(),
            (Trail{"CANCELED 9", "REJECTED 1 stp_cancel_both", "SUBMITTED 1", "ACCEPTED 1"}));
  EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
}

// ---------------------------------------------------------------------------
// Replacements
// ---------------------------------------------------------------------------

TEST(DuplicateOrderIdEvents, AReplacedOrderKeepsItsTimestampsUnderItsNewId)
{
  for (const double price : {95.0, 94.0})
  {
    SCOPED_TRACE(price == 95.0 ? "keeps its place" : "goes to the back");
    Simulator sim;
    sim.exec.setSubmitAckLatency(10, 0);
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.at(11).book(100.0, 101.0);
    sim.take();
    sim.at(20).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, price));
    sim.at(30).exec.cancelOrder(2);
    ASSERT_EQ(sim.trail(), (Trail{"REPLACED 1->2", "CANCELED 2"}));
    for (const OrderEvent& ev : sim.events)
    {
      EXPECT_EQ(ev.timestamps.submittedAtNs.raw(), 1) << describe(ev);
      EXPECT_EQ(ev.timestamps.acceptedAtNs.raw(), 11) << describe(ev);
    }
    EXPECT_EQ(sim.events.back().timestamps.canceledAtNs.raw(), 30);
  }
}

TEST(DuplicateOrderIdEvents, ARefusedReplacementCarriesTheTimestampsOfTheOrder)
{
  Simulator sim;
  sim.exec.setSubmitAckLatency(10, 0);
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 94.0));
  sim.at(11).book(100.0, 101.0);
  sim.take();
  sim.at(20).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 93.0));
  ASSERT_EQ(sim.trail(), (Trail{"REPLACE_REJECTED 1 duplicate_order_id"}));
  EXPECT_EQ(stampsOf(sim.events.back()), (std::array<int64_t, 8>{1, 11, 0, 0, 0, 0, 0, 0}));
}

// Both orders are behind the best bid. The position of the first is not that
// of the second, which has to be told its own.
TEST(DuplicateOrderIdEvents, AReplacementUnderANewIdIsToldItsOwnPosition)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.at(2).book(100.0, 101.0);
  EXPECT_EQ(updatesOf(sim.marketPositions, 1), 1u);
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 90.0));
  sim.at(3).book(100.0, 101.0);
  ASSERT_EQ(updatesOf(sim.marketPositions, 2), 1u);
  EXPECT_EQ(sim.marketPositions.back().marketPosition, MarketPosition::BehindBest);
}

// ---------------------------------------------------------------------------
// Updates of several orders from one event of the market
// ---------------------------------------------------------------------------

namespace
{
// What the callback does with order 2 in the update of order 1. The update of
// order 2 that was due is about an order that is not there any more.
struct NextOrder
{
  const char* name;
  std::function<void(Simulator&)> act;
};

const NextOrder kNextOrders[] = {
    {"cancelled and sent again", [](Simulator& sim)
     {
       sim.exec.cancelOrder(2);
       sim.exec.submitOrder(limit(2, Side::BUY, 7.0, 90.0));
     }},
    {"replaced at another price", [](Simulator& sim)
     { sim.exec.replaceOrder(2, limit(2, Side::BUY, 1.0, 90.0)); }},
    {"cancelled, and another order renamed to its id", [](Simulator& sim)
     {
       sim.exec.cancelOrder(2);
       sim.exec.replaceOrder(3, limit(2, Side::BUY, 1.0, 100.5));
     }},
};
}  // namespace

TEST(DuplicateOrderIdEvents, NoPositionIsSentThatWasTakenBeforeTheOrderGotItsId)
{
  for (const OrderEventStatus status :
       {OrderEventStatus::MARKET_POSITION_CHANGED, OrderEventStatus::QUEUE_POSITION_UPDATED})
  {
    for (const NextOrder& next : kNextOrders)
    {
      const bool market = status == OrderEventStatus::MARKET_POSITION_CHANGED;
      SCOPED_TRACE(std::string(market ? "market, " : "queue, ") + next.name);
      Simulator sim;
      sim.exec.setQueueModel(QueueModel::TOB, 8);
      sim.exec.setQueuePositionMinChangeFraction(0.0);
      sim.at(1).book(100.0, 101.0, 10.0, 10.0);
      for (const OrderId id : {1, 2})
      {
        sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 100.0));
      }
      sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 100.5));
      sim.at(2).book(100.0, 101.0, 10.0, 10.0);

      bool swapped = false;
      size_t late = 0;
      sim.exec.setOrderEventCallback(
          [&](const OrderEvent& ev)
          {
            if (ev.status != status)
            {
              return;
            }
            late += swapped && ev.order.id == 2 ? 1 : 0;
            if (!swapped && ev.order.id == 1)
            {
              swapped = true;
              next.act(sim);
            }
          });
      market ? sim.at(3).book(100.5, 101.0, 10.0, 10.0)
             : sim.at(3).trade(100.0, 3.0, Side::SELL);
      EXPECT_TRUE(swapped);
      EXPECT_EQ(late, 0u);
    }
  }
}

// The new order has the trigger the old one had just been moved to.
TEST(DuplicateOrderIdEvents, NoTrailingUpdateIsSentForAnOrderThatDidNotMove)
{
  const std::pair<const char*, std::function<void(Simulator&)>> cases[] = {
      {"sent again", [](Simulator& sim)
       {
         sim.exec.cancelOrder(2);
         sim.exec.submitOrder(trailing(2, Side::SELL, 7.0, 5.0));
       }},
      {"renamed", [](Simulator& sim)
       {
         sim.exec.cancelOrder(2);
         sim.exec.replaceOrder(3, trailing(2, Side::SELL, 7.0, 5.0));
       }},
  };
  for (const auto& [name, act] : cases)
  {
    SCOPED_TRACE(name);
    Simulator sim;
    sim.at(1).trade(103.0, 1.0, Side::BUY);
    sim.exec.submitOrder(trailing(3, Side::SELL, 7.0, 5.0));
    sim.at(2).trade(100.0, 1.0, Side::BUY);
    sim.exec.submitOrder(trailing(1, Side::SELL, 1.0, 5.0));
    sim.exec.submitOrder(trailing(2, Side::SELL, 1.0, 5.0));
    sim.take();
    sim.on("TRAILING_UPDATED 1 @98", [&]
           { act(sim); });
    sim.at(3).trade(103.0, 1.0, Side::BUY);
    EXPECT_EQ(without(sim.take(), {"CANCELED", "SUBMITTED", "ACCEPTED", "PENDING_TRIGGER", "REPLACED"}),
              (Trail{"TRAILING_UPDATED 1 @98"}));
    ASSERT_TRUE(sim.exec.orderAsRequested(2));
    EXPECT_DOUBLE_EQ(sim.exec.orderAsRequested(2)->quantity.toDouble(), 7.0);
    EXPECT_DOUBLE_EQ(sim.exec.orderAsRequested(2)->triggerPrice.toDouble(), 98.0);
  }
}

// ---------------------------------------------------------------------------
// Random requests against a plain list of the live orders
// ---------------------------------------------------------------------------

namespace
{
// The live orders as the events tell them, and the rule about their ids.
struct LiveOrders
{
  std::map<OrderId, double> left;

  void apply(const OrderEvent& ev)
  {
    const OrderId id = ev.order.id;
    switch (ev.status)
    {
      case OrderEventStatus::SUBMITTED:
        EXPECT_FALSE(left.contains(id)) << describe(ev);
        left[id] = ev.order.quantity.toDouble();
        break;
      case OrderEventStatus::PARTIALLY_FILLED:
        ASSERT_TRUE(left.contains(id)) << describe(ev);
        left[id] -= ev.fillQty.toDouble();
        break;
      case OrderEventStatus::FILLED:
      case OrderEventStatus::CANCELED:
      case OrderEventStatus::EXPIRED:
        EXPECT_EQ(left.erase(id), 1u) << describe(ev);
        break;
      case OrderEventStatus::REJECTED:
        EXPECT_EQ(isRefusedDuplicate(ev), left.contains(id)) << describe(ev);
        break;
      case OrderEventStatus::REPLACED:
        ASSERT_EQ(left.erase(id), 1u) << describe(ev);
        EXPECT_FALSE(left.contains(ev.newOrder.id)) << describe(ev);
        left[ev.newOrder.id] = (ev.newOrder.quantity - ev.newOrder.filledQuantity).toDouble();
        break;
      case OrderEventStatus::REPLACE_REJECTED:
        if (ev.rejectReason == "duplicate_order_id")
        {
          EXPECT_TRUE(left.contains(id)) << describe(ev);
          EXPECT_TRUE(ev.newOrder.id != id && left.contains(ev.newOrder.id)) << describe(ev);
        }
        break;
      default:
        break;
    }
  }
};

struct Requests
{
  int64_t submitNs;
  int64_t cancelNs;
  int64_t replaceNs;
  QueueModel model;
};

void configure(Simulator& sim, const Requests& run)
{
  sim.exec.setQueueModel(run.model, 4);
  sim.exec.setSubmitAckLatency(run.submitNs, 0);
  sim.exec.setCancelAckLatency(run.cancelNs, 0);
  sim.exec.setReplaceAckLatency(run.replaceNs, 0);
}

std::vector<std::tuple<OrderId, int64_t, int64_t, int64_t>> fillsOf(const Simulator& sim)
{
  std::vector<std::tuple<OrderId, int64_t, int64_t, int64_t>> fills;
  for (const auto& f : sim.exec.fills())
  {
    fills.emplace_back(f.orderId, f.price.raw(), f.quantity.raw(), f.timestampNs.raw());
  }
  return fills;
}

std::vector<std::pair<std::string, std::array<int64_t, 8>>> withoutRefusedDuplicates(
    const std::vector<OrderEvent>& events)
{
  std::vector<std::pair<std::string, std::array<int64_t, 8>>> lines;
  for (const auto& ev : events)
  {
    if (!isRefusedDuplicate(ev))
    {
      lines.emplace_back(describe(ev), stampsOf(ev));
    }
  }
  return lines;
}
}  // namespace

// Three simulators get the same requests: one listens, one has no callback,
// and one never sees the submits whose id is taken.
TEST(DuplicateOrderIdRandom, ARefusedDuplicateLeavesNoTrace)
{
  constexpr OrderId kIds = 6;
  size_t refusedSubmits = 0;
  size_t refusedReplacements = 0;
  size_t fills = 0;
  for (uint32_t seed = 0; seed < 300; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    std::mt19937 rng(seed);
    const auto pick = [&](int n)
    { return static_cast<int>(rng() % static_cast<uint32_t>(n)); };
    const Requests run{pick(2) * 15, pick(2) * 15, pick(2) * 15,
                       kEveryModel[pick(static_cast<int>(std::size(kEveryModel)))]};
    Simulator loud;
    Simulator quiet;
    Simulator clean;
    quiet.exec.setOrderEventCallback({});
    LiveOrders live;
    loud.strategy = [&](const OrderEvent& ev)
    { live.apply(ev); };
    Simulator* const all[] = {&loud, &quiet, &clean};
    for (Simulator* sim : all)
    {
      configure(*sim, run);
      sim->at(1).book(100.0, 101.0);
    }

    const auto randomOrder = [&](OrderId id) -> Order
    {
      const Side side = kBothSides[pick(2)];
      const double qty = 1.0 + pick(4);
      const double price = 96.0 + pick(10);
      Order o;
      switch (pick(6))
      {
        case 0:
          o = market(id, side, qty);
          break;
        case 1:
          o = conditional(id, OrderType::STOP_MARKET, side, qty, price);
          break;
        case 2:
          o = conditional(id, OrderType::TAKE_PROFIT_LIMIT, side, qty, price, price);
          break;
        default:
          o = limit(id, side, qty, price);
          break;
      }
      return pick(5) == 0 ? goodTill(o, loud.clock.nowNs().raw() + 1 + pick(60)) : o;
    };

    int64_t now = 1;
    for (int step = 0; step < 120 && !testing::Test::HasFailure(); ++step)
    {
      now += pick(8);
      for (Simulator* sim : all)
      {
        sim->at(now);
      }
      const OrderId id = 1 + pick(static_cast<int>(kIds));
      const int action = pick(10);
      if (action < 4)
      {
        const Order order = randomOrder(id);
        const bool taken = live.left.contains(id);
        loud.exec.submitOrder(order);
        quiet.exec.submitOrder(order);
        if (!taken)
        {
          clean.exec.submitOrder(order);
        }
        ASSERT_FALSE(loud.events.empty());
        EXPECT_EQ(isRefusedDuplicate(loud.events.front()), taken);
        refusedSubmits += taken;
      }
      else if (action < 5)
      {
        for (Simulator* sim : all)
        {
          sim->exec.cancelOrder(id);
        }
      }
      else if (action < 7)
      {
        const OrderId newId = 1 + pick(static_cast<int>(kIds));
        const std::optional<Order> old = loud.exec.orderAsRequested(id);
        Order order = randomOrder(newId);
        if (old)
        {
          order = *old;
          order.id = newId;
          order.quantity = Quantity::fromDouble(1.0 + pick(4));
        }
        for (Simulator* sim : all)
        {
          sim->exec.replaceOrder(id, order);
        }
      }
      else if (action < 9)
      {
        const double price = 97.0 + pick(8);
        const double qty = 1.0 + pick(5);
        const Side aggressor = kBothSides[pick(2)];
        for (Simulator* sim : all)
        {
          sim->trade(price, qty, aggressor);
        }
      }
      else
      {
        const double bid = 97.0 + pick(7);
        const double qty = 1.0 + pick(5);
        for (Simulator* sim : all)
        {
          sim->book(bid, bid + 1.0, qty, qty);
        }
      }

      SCOPED_TRACE("step " + std::to_string(step));
      ASSERT_EQ(withoutRefusedDuplicates(loud.events), withoutRefusedDuplicates(clean.events));
      refusedReplacements += static_cast<size_t>(std::count_if(
          loud.events.begin(), loud.events.end(), [](const OrderEvent& ev)
          { return ev.status == OrderEventStatus::REPLACE_REJECTED &&
                   ev.rejectReason == "duplicate_order_id"; }));
      loud.events.clear();
      clean.events.clear();
      ASSERT_EQ(fillsOf(loud), fillsOf(clean));
      ASSERT_EQ(fillsOf(loud), fillsOf(quiet));
      for (OrderId each = 1; each <= kIds; ++each)
      {
        const auto known = live.left.find(each);
        ASSERT_EQ(loud.listed(each), known != live.left.end()) << "order " << each;
        ASSERT_EQ(quiet.listed(each), known != live.left.end()) << "order " << each;
        if (loud.exec.findOrder(each) != nullptr)
        {
          ASSERT_DOUBLE_EQ(loud.left(each), known->second) << "order " << each;
        }
        ASSERT_DOUBLE_EQ(quiet.left(each), loud.left(each)) << "order " << each;
      }
    }
    fills += loud.exec.fills().size();

    for (Simulator* sim : all)
    {
      sim->exec.cancelAllOrders(SYM);
      sim->at(now + 100).book(100.0, 101.0);
    }
    EXPECT_TRUE(live.left.empty());
    for (OrderId each = 1; each <= kIds; ++each)
    {
      for (Simulator* sim : all)
      {
        EXPECT_FALSE(sim->listed(each)) << "order " << each;
        sim->exec.submitOrder(limit(each, Side::BUY, 7.0, 90.0));
        const std::optional<Order> sent = sim->exec.orderAsRequested(each);
        ASSERT_TRUE(sent.has_value()) << "order " << each;
        EXPECT_EQ(sent->quantity, Quantity::fromDouble(7.0)) << "order " << each;
      }
    }
  }
  EXPECT_GT(refusedSubmits, 1000u);
  EXPECT_GT(refusedReplacements, 100u);
  EXPECT_GT(fills, 1000u);
}

// The strategy acts and feeds books from inside its events too, and the venue
// is down for a while. A cancel-all ends every order that was live when it was
// called, under whatever id the order is by then, and no other one. A cancel of
// an id that a replacement on its way brings ends the order when it has that id.
TEST(DuplicateOrderIdRandom, CancelAllEndsTheOrdersThatWereLiveAndNoOthers)
{
  constexpr OrderId kIds = 12;
  constexpr int64_t kSettled = 80;  // more than all the latencies and a step
  size_t askedInEvents = 0;
  size_t movedWhileAsked = 0;
  size_t cancelledAhead = 0;
  for (uint32_t seed = 0; seed < 600; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    std::mt19937 rng(seed);
    const auto pick = [&](int n)
    { return static_cast<int>(rng() % static_cast<uint32_t>(n)); };
    Simulator sim;
    configure(sim, {pick(2) * 15, pick(2) * 15, pick(2) * 15,
                    kEveryModel[pick(static_cast<int>(std::size(kEveryModel)))]});
    constexpr OutageType kOutages[] = {OutageType::Total, OutageType::SubmitOnlyDown,
                                       OutageType::CancelOnlyDown};
    const int outage = pick(6);
    const bool goesDown = outage < 3;
    const int64_t upAgain = goesDown ? 90 : 0;
    if (goesDown)
    {
      sim.exec.setVenueAvailability(&sim.venue);
      sim.venue.scheduleOutageEx(50, 40, kOutages[outage]);
    }
    sim.at(1).book(100.0, 101.0);

    // Every order by a number of its own, which its replacements keep.
    std::map<OrderId, int> live;
    std::map<int, int64_t> endsBy;
    std::set<int> asked;
    // The submits that still wait, by the number of the request, and the last
    // request to cancel their id or everything.
    std::map<OrderId, std::deque<int>> waiting;
    std::map<OrderId, int> cancelled;
    int allCancelled = 0;
    // The replacements on their way, by the clientOrderId of each, and the ones
    // whose id a cancel named while no order had it.
    std::map<uint64_t, Order> coming;
    std::set<uint64_t> mayEnd;
    std::set<uint64_t> mustEnd;
    uint64_t replacements = 0;
    int requests = 0;
    int orders = 0;
    int budget = 0;
    int cancelAlls = 0;

    const auto act = [&](bool inEvent)
    {
      OrderId id = 1 + pick(static_cast<int>(kIds));
      const OrderId other = 1 + pick(static_cast<int>(kIds));
      const Side side = kBothSides[pick(2)];
      const double price = side == Side::BUY ? 96.0 + pick(5) : 101.0 + pick(5);
      const int action = pick(10);
      if (action < 5)
      {
        waiting[id].push_back(++requests);
        sim.exec.submitOrder(limit(id, side, 1.0 + pick(4), price));
      }
      else if (action < 8)
      {
        std::optional<Order> old = sim.exec.orderAsRequested(id);
        if (!old && !coming.empty() && pick(2) == 0)
        {
          old = coming.rbegin()->second;
          id = old->id;
        }
        if (old)
        {
          Order next = limit(pick(2) == 0 ? id : other, old->side, 1.0 + pick(4),
                             old->side == Side::BUY ? 96.0 + pick(5) : 101.0 + pick(5));
          next.clientOrderId = ++replacements;
          coming.emplace(next.clientOrderId, next);
          sim.exec.replaceOrder(id, next);
        }
      }
      else if (action < 9)
      {
        if (!coming.empty() && pick(2) == 0)
        {
          id = coming.rbegin()->second.id;
        }
        std::vector<uint64_t> named;
        for (const auto& [replacement, order] : coming)
        {
          if (order.id == id)
          {
            named.push_back(replacement);
          }
        }
        const auto it = live.find(id);
        if (it != live.end())
        {
          asked.insert(it->second);
        }
        // A cancel from inside an event may go out after the order that had the
        // id has ended.
        if (it == live.end() || inEvent)
        {
          mayEnd.insert(named.begin(), named.end());
        }
        if (it == live.end() && named.size() == 1 && waiting[id].empty())
        {
          mustEnd.insert(named.front());
        }
        cancelled[id] = ++requests;
        sim.exec.cancelOrder(id);
      }
      else
      {
        for (const auto& [liveId, order] : live)
        {
          asked.insert(order);
          endsBy.try_emplace(order, std::max(sim.clock.nowNs().raw(), upAgain) + kSettled);
        }
        allCancelled = ++requests;
        ++cancelAlls;
        sim.exec.cancelAllOrders(SYM);
        --cancelAlls;
      }
    };

    sim.strategy = [&](const OrderEvent& ev)
    {
      const OrderId id = ev.order.id;
      switch (ev.status)
      {
        case OrderEventStatus::SUBMITTED:
        {
          EXPECT_TRUE(live.emplace(id, ++orders).second) << describe(ev);
          ASSERT_FALSE(waiting[id].empty()) << describe(ev);
          const int request = waiting[id].front();
          waiting[id].pop_front();
          if (request < std::max(allCancelled, cancelled[id]))
          {
            asked.insert(orders);
            endsBy[orders] = std::max(sim.clock.nowNs().raw(), upAgain) + kSettled;
          }
          break;
        }
        case OrderEventStatus::REJECTED:
          if (isRefusedDuplicate(ev))
          {
            ASSERT_FALSE(waiting[id].empty()) << describe(ev);
            waiting[id].pop_front();
          }
          break;
        case OrderEventStatus::CANCELED:
          // A held cancel names an id, and the venue takes the order that has
          // it by then.
          EXPECT_TRUE(goesDown || !live.contains(id) || asked.contains(live[id])) << describe(ev);
          EXPECT_EQ(live.erase(id), 1u) << describe(ev);
          break;
        case OrderEventStatus::FILLED:
        case OrderEventStatus::EXPIRED:
          EXPECT_EQ(live.erase(id), 1u) << describe(ev);
          break;
        case OrderEventStatus::REPLACED:
        {
          ASSERT_TRUE(live.contains(id)) << describe(ev);
          const int order = live[id];
          live.erase(id);
          EXPECT_TRUE(live.emplace(ev.newOrder.id, order).second) << describe(ev);
          movedWhileAsked += cancelAlls > 0 && endsBy.contains(order);
          const uint64_t replacement = ev.newOrder.clientOrderId;
          coming.erase(replacement);
          if (mayEnd.contains(replacement))
          {
            asked.insert(order);
          }
          if (mustEnd.contains(replacement))
          {
            ++cancelledAhead;
            endsBy.try_emplace(order, std::max(sim.clock.nowNs().raw(), upAgain) + kSettled);
          }
          if (ev.newOrder.quantity <= ev.newOrder.filledQuantity)
          {
            asked.insert(order);  // nothing is left of it, so it ends here
          }
          break;
        }
        case OrderEventStatus::REPLACE_REJECTED:
          coming.erase(ev.newOrder.clientOrderId);
          break;
        default:
          break;
      }
      if (budget > 0 && pick(2) == 0)
      {
        --budget;
        askedInEvents += cancelAlls > 0;
        act(/*inEvent=*/true);
        if (pick(4) == 0)
        {
          sim.book(100.0, 101.0);
        }
      }
    };

    int64_t now = 1;
    const auto check = [&]
    {
      for (const auto& [id, order] : live)
      {
        const auto end = endsBy.find(order);
        ASSERT_TRUE(end == endsBy.end() || end->second > now) << "order " << id << " at " << now;
      }
    };
    for (int step = 0; step < 120 && !testing::Test::HasFailure(); ++step)
    {
      SCOPED_TRACE("step " + std::to_string(step));
      now += pick(8);
      sim.at(now);
      budget = 4;
      // The acks arrive with the market data.
      if (pick(4) == 0)
      {
        sim.trade(97.0 + pick(8), 1.0 + pick(5), kBothSides[pick(2)]);
      }
      else
      {
        sim.book(100.0, 101.0);
      }
      check();
      act(/*inEvent=*/false);
    }
    budget = 0;
    now = std::max(now, upAgain) + kSettled;
    sim.at(now).book(100.0, 101.0);
    now += kSettled;
    sim.at(now).book(100.0, 101.0);
    check();
    for (OrderId id = 1; id <= kIds; ++id)
    {
      EXPECT_EQ(sim.listed(id), live.contains(id)) << "order " << id;
    }
  }
  EXPECT_GT(askedInEvents, 1000u);
  EXPECT_GT(movedWhileAsked, 100u);
  EXPECT_GT(cancelledAhead, 100u);
}

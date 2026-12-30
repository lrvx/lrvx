/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/backtest_config.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <random>
#include <set>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
void pushBook(SimulatedExecutor& exec, SymbolId sym, double bid, double bidQty,
              double ask, double askQty)
{
  std::pmr::monotonic_buffer_resource pool(512);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);
  bids.emplace_back(Price::fromDouble(bid), Quantity::fromDouble(bidQty));
  asks.emplace_back(Price::fromDouble(ask), Quantity::fromDouble(askQty));
  exec.onBookUpdate(sym, bids, asks);
}

Order limitBuy(OrderId id, SymbolId sym, double price, double qty)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = Side::BUY;
  o.type = OrderType::LIMIT;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(qty);
  return o;
}

BacktestConfig configWithCancelLatency(int64_t latencyNs, int64_t jitterNs = 0)
{
  BacktestConfig cfg{};
  cfg.queueModel = QueueModel::TOB;
  cfg.queueDepth = 1;
  cfg.cancelAckLatencyNs = latencyNs;
  cfg.cancelAckJitterNs = jitterNs;
  cfg.cancelAckSeed = 42;
  return cfg;
}

constexpr int64_t kMs = 1'000'000;

// Recordings of 1 to 20 ms, each as likely, in long runs of slow and fast.
LatencyDistribution burstyRecording()
{
  std::vector<int64_t> samples;
  for (int64_t ms = 1; ms <= 20; ++ms)
  {
    samples.push_back(ms * kMs);
  }
  auto dist = LatencyDistribution::empirical(samples);
  dist.setBurstCorrelation(0.9);
  return dist;
}

// Three acks of five came at once, so the median is zero.
LatencyDistribution mostlyZeros()
{
  return LatencyDistribution::empirical({0, 30 * kMs, 0, 30 * kMs, 0});
}

// Submits `count` orders and cancels each, one after another. Returns how many
// milliseconds each cancel took; 0 is done inside cancelOrder().
std::vector<int> cancelWaits(SimulatedExecutor& exec, SimulatedClock& clock, int count)
{
  bool done = false;
  exec.setOrderEventCallback([&done](const OrderEvent& ev)
                             { done = done || ev.status == OrderEventStatus::CANCELED; });
  std::vector<int> waits;
  for (OrderId id = 1; id <= static_cast<OrderId>(count); ++id)
  {
    pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
    exec.submitOrder(limitBuy(id, 1, 99.0, 1.0));
    done = false;
    exec.cancelOrder(id);
    int ms = 0;
    while (!done && ms < 100)
    {
      ++ms;
      clock.advanceTo(clock.nowNs() + DurationNs{kMs});
      pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
    }
    waits.push_back(ms);
  }
  exec.setOrderEventCallback({});
  return waits;
}
}  // namespace

TEST(CancelLatency, ZeroLatencyKeepsSynchronousBehavior)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(0));

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 99.0, 1.0));
  exec.cancelOrder(1);

  bool sawCanceled = false;
  bool sawPending = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::PENDING_CANCEL)
    {
      sawPending = true;
    }
    if (ev.status == OrderEventStatus::CANCELED)
    {
      sawCanceled = true;
    }
  }
  EXPECT_TRUE(sawCanceled);
  EXPECT_FALSE(sawPending);
}

TEST(CancelLatency, AsyncCancelEmitsPendingThenCanceledAfterAck)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(10'000'000));  // 10 ms

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 99.0, 1.0));
  exec.cancelOrder(1);

  // Immediately after cancelOrder: PENDING_CANCEL fired, CANCELED has not.
  bool sawPending = false;
  bool sawCanceledEarly = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::PENDING_CANCEL)
    {
      sawPending = true;
    }
    if (ev.status == OrderEventStatus::CANCELED)
    {
      sawCanceledEarly = true;
    }
  }
  EXPECT_TRUE(sawPending);
  EXPECT_FALSE(sawCanceledEarly);

  // Advance the clock past the ack deadline and feed a no-op book update
  // to give the simulator a tick.
  clock.advanceTo(clock.nowNs() + DurationNs{11'000'000});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);

  bool sawCanceledAfter = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::CANCELED)
    {
      sawCanceledAfter = true;
    }
  }
  EXPECT_TRUE(sawCanceledAfter);
}

TEST(CancelLatency, LateCancelAfterFillEmitsRejected)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(10'000'000));

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  pushBook(exec, 1, 100.0, 0.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 100.0, 1.0));
  exec.cancelOrder(1);

  // Aggressive trade arrives within the 10 ms ack window and fills the
  // resting order.
  clock.advanceTo(clock.nowNs() + DurationNs{1'000'000});  // 1 ms in
  exec.onTrade(1, Price::fromDouble(100.0), Quantity::fromDouble(1.0), false);

  bool sawFilled = false;
  bool sawRejected = false;
  std::string rejectReason;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::FILLED)
    {
      sawFilled = true;
    }
    if (ev.status == OrderEventStatus::REJECTED)
    {
      sawRejected = true;
      rejectReason = ev.rejectReason;
    }
  }
  EXPECT_TRUE(sawFilled);
  EXPECT_TRUE(sawRejected);
  EXPECT_EQ(rejectReason, "late_cancel_after_fill");
}

TEST(CancelLatency, AckDeferredBelowBandFinalizedAbove)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(10'000'000, 2'000'000));

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 99.0, 1.0));
  exec.cancelOrder(1);

  // 7 ms is strictly below `base - jitter` (= 8 ms). No CANCELED yet.
  clock.advanceTo(clock.nowNs() + DurationNs{7'000'000});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  for (const auto& ev : events)
  {
    EXPECT_NE(ev.status, OrderEventStatus::CANCELED);
  }

  // 13 ms total is strictly above `base + jitter` (= 12 ms). Now the
  // ack must have fired.
  clock.advanceTo(clock.nowNs() + DurationNs{6'000'000});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  bool sawCanceled = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::CANCELED)
    {
      sawCanceled = true;
    }
  }
  EXPECT_TRUE(sawCanceled);
}

namespace
{
using EventTrail = std::vector<std::pair<OrderEventStatus, OrderId>>;

Order stopSell(OrderId id, SymbolId sym, double trigger, double qty)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = Side::SELL;
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = Price::fromDouble(trigger);
  o.quantity = Quantity::fromDouble(qty);
  return o;
}

// One order of every kind cancel-all reaches on symbol 1 (held for the next
// bar, resting, conditional), plus a resting order on symbol 2 it must leave
// alone. `cancel` runs once the book is set up; the trail records every event
// from that point through an ack window in which the book trades through
// order 1. A NEW event with id 0 marks the return of the cancel call.
EventTrail runCancelScenario(int64_t cancelLatencyNs,
                             const std::function<void(SimulatedExecutor&)>& cancel)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(cancelLatencyNs, cancelLatencyNs / 5));

  EventTrail trail;
  bool recording = false;
  exec.setOrderEventCallback(
      [&](const OrderEvent& ev)
      {
        if (recording && ev.status != OrderEventStatus::MARKET_POSITION_CHANGED &&
            ev.status != OrderEventStatus::QUEUE_POSITION_UPDATED)
        {
          trail.emplace_back(ev.status, ev.order.id);
        }
      });

  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  pushBook(exec, 2, 100.0, 5.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 99.0, 1.0));
  exec.submitOrder(limitBuy(2, 1, 98.0, 1.0));
  exec.submitOrder(limitBuy(5, 2, 98.0, 1.0));
  exec.submitOrder(limitBuy(4, 1, 97.0, 1.0));
  exec.submitOrder(stopSell(3, 1, 90.0, 1.0));
  {
    SimulatedExecutor::BarCallbackScope window(exec);
    exec.submitOrder(limitBuy(6, 1, 96.0, 1.0));
  }

  recording = true;
  cancel(exec);
  trail.emplace_back(OrderEventStatus::NEW, 0);

  clock.advanceTo(clock.nowNs() + DurationNs{1'000'000});
  exec.onTrade(1, Price::fromDouble(98.5), Quantity::fromDouble(5.0), false);
  clock.advanceTo(clock.nowNs() + DurationNs{50'000'000});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  pushBook(exec, 2, 100.0, 5.0, 101.0, 5.0);
  return trail;
}

EventTrail trailBeforeReturn(const EventTrail& trail)
{
  return EventTrail(trail.begin(),
                    std::find(trail.begin(), trail.end(),
                              std::make_pair(OrderEventStatus::NEW, OrderId{0})));
}
}  // namespace

// Pins cancel-all without an ack latency: one synchronous sweep, every order
// of the symbol announced CANCELED before the call returns -- held orders
// first, then resting ones, then conditional ones, each in the order they were
// submitted -- and nothing on symbol 2.
TEST(CancelLatency, CancelAllZeroLatencyIsSynchronousSweep)
{
  const EventTrail trail =
      runCancelScenario(0, [](SimulatedExecutor& e)
                        { e.cancelAllOrders(1); });
  const EventTrail expected{{OrderEventStatus::CANCELED, 6},
                            {OrderEventStatus::CANCELED, 1},
                            {OrderEventStatus::CANCELED, 2},
                            {OrderEventStatus::CANCELED, 4},
                            {OrderEventStatus::CANCELED, 3},
                            {OrderEventStatus::NEW, 0}};
  EXPECT_EQ(trail, expected);
}

// With an ack latency cancel-all is the same request as cancelling every
// order of the symbol one by one: held orders cancel at once (they never
// reached the venue), the rest go PENDING_CANCEL, stay live through the ack
// window, and a fill inside it rejects the late cancel.
TEST(CancelLatency, CancelAllHonoursAckLatencyLikeIndividualCancels)
{
  const EventTrail all =
      runCancelScenario(10'000'000, [](SimulatedExecutor& e)
                        { e.cancelAllOrders(1); });
  const EventTrail each = runCancelScenario(10'000'000,
                                            [](SimulatedExecutor& e)
                                            {
                                              for (OrderId id : {6, 1, 2, 4, 3})
                                              {
                                                e.cancelOrder(id);
                                              }
                                            });
  EXPECT_EQ(all, each);

  const EventTrail expectedBeforeReturn{{OrderEventStatus::CANCELED, 6},
                                        {OrderEventStatus::PENDING_CANCEL, 1},
                                        {OrderEventStatus::PENDING_CANCEL, 2},
                                        {OrderEventStatus::PENDING_CANCEL, 4},
                                        {OrderEventStatus::PENDING_CANCEL, 3}};
  EXPECT_EQ(trailBeforeReturn(all), expectedBeforeReturn);

  const auto has = [&](OrderEventStatus s, OrderId id)
  { return std::find(all.begin(), all.end(), std::make_pair(s, id)) != all.end(); };
  EXPECT_TRUE(has(OrderEventStatus::FILLED, 1));
  EXPECT_TRUE(has(OrderEventStatus::REJECTED, 1));
  EXPECT_FALSE(has(OrderEventStatus::CANCELED, 1));
  EXPECT_TRUE(has(OrderEventStatus::CANCELED, 2));
  EXPECT_TRUE(has(OrderEventStatus::CANCELED, 3));
  EXPECT_TRUE(has(OrderEventStatus::CANCELED, 4));
  for (const auto& entry : all)
  {
    EXPECT_NE(entry.second, OrderId{5}) << "cancel-all on symbol 1 touched symbol 2";
  }
}

// A trailing stop cancelled through the ack path leaves no trailing reference
// behind. The stale one used to stay in the executor: a later trailing stop
// with the same id found it first, armed at the old high-water trigger, and
// fired on a price its own trigger was nowhere near.
TEST(CancelLatency, AsyncCancelOfATrailingStopForgetsItsTrailingReference)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(1'000'000));
  std::vector<std::pair<OrderEventStatus, OrderId>> events;
  exec.setOrderEventCallback([&](const OrderEvent& ev)
                             { events.emplace_back(ev.status, ev.order.id); });

  auto trailingSell = [](OrderId id)
  {
    Order o;
    o.id = id;
    o.symbol = 1;
    o.side = Side::SELL;
    o.type = OrderType::TRAILING_STOP;
    o.quantity = Quantity::fromDouble(1.0);
    o.trailingOffset = Price::fromDouble(5.0);
    return o;
  };

  clock.advanceTo(UnixNanos::fromRaw(1'000));
  exec.onTrade(1, Price::fromDouble(100.0), Quantity::fromDouble(1.0), true);
  exec.submitOrder(trailingSell(7));
  clock.advanceTo(UnixNanos::fromRaw(2'000));
  exec.onTrade(1, Price::fromDouble(120.0), Quantity::fromDouble(1.0), true);  // trigger 115
  exec.cancelOrder(7);
  clock.advanceTo(UnixNanos::fromRaw(5'000'000));
  exec.onTrade(1, Price::fromDouble(118.0), Quantity::fromDouble(1.0), true);  // ack lands
  ASSERT_TRUE(std::any_of(events.begin(), events.end(), [](const auto& e)
                          { return e.first == OrderEventStatus::CANCELED && e.second == 7; }));
  ASSERT_TRUE(exec.conditionalOrders().empty());

  // Same id again, armed at 100: its trigger is 95.
  clock.advanceTo(UnixNanos::fromRaw(6'000'000));
  exec.onTrade(1, Price::fromDouble(100.0), Quantity::fromDouble(1.0), true);
  exec.submitOrder(trailingSell(7));
  clock.advanceTo(UnixNanos::fromRaw(7'000'000));
  exec.onTrade(1, Price::fromDouble(100.0), Quantity::fromDouble(1.0), true);
  EXPECT_TRUE(exec.fills().empty()) << "fired at the cancelled order's trigger";
  ASSERT_EQ(exec.conditionalOrders().size(), 1u);

  clock.advanceTo(UnixNanos::fromRaw(8'000'000));
  exec.onTrade(1, Price::fromDouble(94.0), Quantity::fromDouble(1.0), true);
  ASSERT_EQ(exec.fills().size(), 1u);
  EXPECT_DOUBLE_EQ(exec.fills()[0].price.toDouble(), 94.0);
}

TEST(CancelLatency, ARunAfterResetRepeatsTheDelaysOfABurst)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(0));
  exec.setCancelAckLatencyDistribution(burstyRecording());

  const auto first = cancelWaits(exec, clock, 30);
  EXPECT_GT(std::set<int>(first.begin(), first.end()).size(), 1u);
  exec.reset();
  clock.reset();
  EXPECT_EQ(cancelWaits(exec, clock, 30), first);
}

TEST(CancelLatency, ADistributionDrawnFromBeforeStartsANewSeries)
{
  const auto waitsWith = [](const LatencyDistribution& dist)
  {
    SimulatedClock clock;
    SimulatedExecutor exec(clock);
    exec.applyConfig(configWithCancelLatency(0));
    exec.setCancelAckLatencyDistribution(dist);
    return cancelWaits(exec, clock, 30);
  };
  auto drawnFrom = burstyRecording();
  std::mt19937_64 rng(7);
  for (int i = 0; i < 50; ++i)
  {
    drawnFrom.sample(rng);
  }
  EXPECT_EQ(waitsWith(drawnFrom), waitsWith(burstyRecording()));
}

TEST(CancelLatency, ARecordingOfMostlyZerosStillDelays)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(0));
  exec.setCancelAckLatencyDistribution(mostlyZeros());

  const auto waits = cancelWaits(exec, clock, 200);
  EXPECT_EQ(std::set<int>(waits.begin(), waits.end()), (std::set<int>{0, 30}))
      << "a draw of zero cancels the order inside cancelOrder()";
  EXPECT_NEAR(static_cast<double>(std::count(waits.begin(), waits.end(), 30)), 80.0, 40.0);
}

TEST(CancelLatency, CancelOfAnOrderOnItsWayIsNotAckedBeforeTheOrder)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(0));
  exec.setSubmitAckLatency(10 * kMs, 0);
  exec.setCancelAckLatencyDistribution(mostlyZeros());

  const auto waits = cancelWaits(exec, clock, 50);
  EXPECT_EQ(std::set<int>(waits.begin(), waits.end()), (std::set<int>{10, 30}));
}

TEST(CancelLatency, CancelAllDrawsADelayForEachOrder)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithCancelLatency(0));
  exec.setCancelAckLatencyDistribution(mostlyZeros());

  std::set<OrderId> cancelled;
  std::set<OrderId> pending;
  exec.setOrderEventCallback([&](const OrderEvent& ev)
                             {
                               if (ev.status == OrderEventStatus::CANCELED)
                               {
                                 cancelled.insert(ev.order.id);
                               }
                               if (ev.status == OrderEventStatus::PENDING_CANCEL)
                               {
                                 pending.insert(ev.order.id);
                               } });
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  for (OrderId id = 1; id <= 200; ++id)
  {
    exec.submitOrder(limitBuy(id, 1, 99.0, 1.0));
  }
  exec.cancelAllOrders(1);
  EXPECT_EQ(cancelled.size() + pending.size(), 200u);
  EXPECT_NEAR(static_cast<double>(pending.size()), 80.0, 40.0);

  const size_t atOnce = cancelled.size();
  clock.advanceTo(clock.nowNs() + DurationNs{29 * kMs});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  EXPECT_EQ(cancelled.size(), atOnce);
  clock.advanceTo(clock.nowNs() + DurationNs{1 * kMs});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  EXPECT_EQ(cancelled.size(), 200u);
}

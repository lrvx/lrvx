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
#include <random>
#include <set>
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

Order limitBuy(OrderId id, SymbolId sym, double price, double qty,
               TimeInForce tif = TimeInForce::GTC)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = Side::BUY;
  o.type = OrderType::LIMIT;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(qty);
  o.timeInForce = tif;
  return o;
}

BacktestConfig configWithSubmitLatency(int64_t latencyNs, int64_t jitterNs = 0)
{
  BacktestConfig cfg{};
  cfg.queueModel = QueueModel::TOB;
  cfg.queueDepth = 1;
  cfg.submitAckLatencyNs = latencyNs;
  cfg.submitAckJitterNs = jitterNs;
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

// Submits `count` orders one after another and returns how many milliseconds
// each waited for its ack; 0 is an ack inside submitOrder().
std::vector<int> submitWaits(SimulatedExecutor& exec, SimulatedClock& clock, int count)
{
  bool done = false;
  exec.setOrderEventCallback([&done](const OrderEvent& ev)
                             { done = done || ev.status == OrderEventStatus::ACCEPTED; });
  std::vector<int> waits;
  for (OrderId id = 1; id <= static_cast<OrderId>(count); ++id)
  {
    pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
    done = false;
    exec.submitOrder(limitBuy(id, 1, 99.0, 1.0));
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

TEST(SubmitAckLatency, ZeroLatencyKeepsSynchronousAccept)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithSubmitLatency(0));

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 99.0, 1.0));

  bool sawSubmitted = false;
  bool sawAccepted = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::SUBMITTED)
    {
      sawSubmitted = true;
    }
    if (ev.status == OrderEventStatus::ACCEPTED)
    {
      sawAccepted = true;
    }
  }
  EXPECT_TRUE(sawSubmitted);
  EXPECT_TRUE(sawAccepted);
}

TEST(SubmitAckLatency, AsyncAcceptDeferredUntilDeadline)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithSubmitLatency(10'000'000));  // 10 ms

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 99.0, 1.0));

  // Immediately: SUBMITTED only.
  bool sawAcceptedEarly = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::ACCEPTED)
    {
      sawAcceptedEarly = true;
    }
  }
  EXPECT_FALSE(sawAcceptedEarly);

  // Advance past the ack deadline and feed a book tick.
  clock.advanceTo(clock.nowNs() + DurationNs{11'000'000});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);

  bool sawAccepted = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::ACCEPTED)
    {
      sawAccepted = true;
    }
  }
  EXPECT_TRUE(sawAccepted);
}

TEST(SubmitAckLatency, LatePostOnlyCrossedRejectsWithReason)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithSubmitLatency(10'000'000));

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  // Place POST_ONLY buy at 100.5; ask at 101 — not crossing yet.
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 100.5, 1.0, TimeInForce::POST_ONLY));

  // Market moves: best ask drops to 100.0, below our 100.5 → would cross.
  clock.advanceTo(clock.nowNs() + DurationNs{5'000'000});
  pushBook(exec, 1, 99.0, 5.0, 100.0, 5.0);

  // Advance past ack deadline and tick.
  clock.advanceTo(clock.nowNs() + DurationNs{6'000'000});
  pushBook(exec, 1, 99.0, 5.0, 100.0, 5.0);

  bool sawAccepted = false;
  bool sawRejected = false;
  std::string reason;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::ACCEPTED)
    {
      sawAccepted = true;
    }
    if (ev.status == OrderEventStatus::REJECTED)
    {
      sawRejected = true;
      reason = ev.rejectReason;
    }
  }
  EXPECT_TRUE(sawAccepted);
  EXPECT_TRUE(sawRejected);
  EXPECT_EQ(reason, "late_post_only_crossed");
}

TEST(SubmitAckLatency, OrderDoesNotFillUntilAccepted)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithSubmitLatency(10'000'000));

  std::vector<OrderEvent> events;
  exec.setOrderEventCallback([&events](const OrderEvent& ev)
                             { events.push_back(ev); });

  // Limit buy alone at 100 (queue tracker registers it on accept).
  pushBook(exec, 1, 100.0, 0.0, 101.0, 5.0);
  exec.submitOrder(limitBuy(1, 1, 100.0, 1.0));

  // Aggressive sell at 100 arrives BEFORE the ack deadline. Should not
  // fill our order — it is not yet in the queue tracker.
  clock.advanceTo(clock.nowNs() + DurationNs{1'000'000});
  exec.onTrade(1, Price::fromDouble(100.0), Quantity::fromDouble(2.0), false);

  bool sawFilledEarly = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::FILLED)
    {
      sawFilledEarly = true;
    }
  }
  EXPECT_FALSE(sawFilledEarly);
}

TEST(SubmitAckLatency, ADistributionSetsWhenTheOrderIsAccepted)
{
  constexpr int64_t kAck = 10'000'000;
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithSubmitLatency(0));
  exec.setSubmitAckLatencyDistribution(LatencyDistribution::constant(kAck));

  int accepted = 0;
  exec.setOrderEventCallback([&accepted](const OrderEvent& ev)
                             { accepted += ev.status == OrderEventStatus::ACCEPTED; });

  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  const auto start = clock.nowNs();
  exec.submitOrder(limitBuy(1, 1, 99.0, 1.0));

  clock.advanceTo(start + DurationNs{kAck - 1});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  EXPECT_EQ(accepted, 0);

  clock.advanceTo(start + DurationNs{kAck});
  pushBook(exec, 1, 100.0, 5.0, 101.0, 5.0);
  EXPECT_EQ(accepted, 1);
}

TEST(SubmitAckLatency, ARunAfterResetRepeatsTheDelaysOfABurst)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithSubmitLatency(0));
  exec.setSubmitAckLatencyDistribution(burstyRecording());

  const auto first = submitWaits(exec, clock, 30);
  EXPECT_GT(std::set<int>(first.begin(), first.end()).size(), 1u);
  exec.reset();
  clock.reset();
  EXPECT_EQ(submitWaits(exec, clock, 30), first);
}

TEST(SubmitAckLatency, ADistributionDrawnFromBeforeStartsANewSeries)
{
  const auto waitsWith = [](const LatencyDistribution& dist)
  {
    SimulatedClock clock;
    SimulatedExecutor exec(clock);
    exec.applyConfig(configWithSubmitLatency(0));
    exec.setSubmitAckLatencyDistribution(dist);
    return submitWaits(exec, clock, 30);
  };
  auto drawnFrom = burstyRecording();
  std::mt19937_64 rng(7);
  for (int i = 0; i < 50; ++i)
  {
    drawnFrom.sample(rng);
  }
  EXPECT_EQ(waitsWith(drawnFrom), waitsWith(burstyRecording()));
}

TEST(SubmitAckLatency, ARecordingOfMostlyZerosStillDelays)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  exec.applyConfig(configWithSubmitLatency(0));
  exec.setSubmitAckLatencyDistribution(mostlyZeros());

  const auto waits = submitWaits(exec, clock, 200);
  EXPECT_EQ(std::set<int>(waits.begin(), waits.end()), (std::set<int>{0, 30}))
      << "a draw of zero accepts the order inside submitOrder()";
  EXPECT_NEAR(static_cast<double>(std::count(waits.begin(), waits.end(), 30)), 80.0, 40.0);
}

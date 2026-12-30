/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/backtest/venue_availability.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;

Order makeLimit(uint64_t id, Side side, double price, double qty)
{
  Order o;
  o.id = id;
  o.symbol = BTC;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(qty);
  return o;
}

struct Capture
{
  std::vector<OrderEventStatus> statuses;
  std::vector<OrderId> orderIds;
};

void wire(SimulatedExecutor& ex, Capture& cap)
{
  ex.setOrderEventCallback([&](const OrderEvent& ev)
                           {
                             cap.statuses.push_back(ev.status);
                             cap.orderIds.push_back(ev.order.id); });
}
}  // namespace

TEST(VenueAvailability, ScheduledOutageCancelsAllOpenOrders)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  Capture cap;
  wire(ex, cap);

  VenueAvailability va;
  va.scheduleOutage(/*start=*/1000, /*duration=*/500, OnOutage::CANCEL_ALL);
  ex.setVenueAvailability(&va);

  clock.advanceTo(UnixNanos::fromRaw(0));
  ex.submitOrder(makeLimit(1, Side::BUY, 100.0, 1.0));
  ex.submitOrder(makeLimit(2, Side::BUY, 99.0, 1.0));

  // Step into the outage; the next market event drives the edge detection.
  clock.advanceTo(UnixNanos::fromRaw(1000));
  ex.onBar(BTC, Price::fromDouble(100.0));

  size_t canceled = 0;
  for (auto s : cap.statuses)
  {
    if (s == OrderEventStatus::CANCELED)
    {
      ++canceled;
    }
  }
  EXPECT_EQ(canceled, 2u);
}

TEST(VenueAvailability, HoldKeepsOpenOrdersIntact)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  Capture cap;
  wire(ex, cap);

  VenueAvailability va;
  va.scheduleOutage(1000, 500, OnOutage::HOLD);
  ex.setVenueAvailability(&va);

  clock.advanceTo(UnixNanos::fromRaw(0));
  ex.submitOrder(makeLimit(1, Side::BUY, 100.0, 1.0));

  clock.advanceTo(UnixNanos::fromRaw(1000));
  ex.onBar(BTC, Price::fromDouble(100.0));

  size_t canceled = 0;
  for (auto s : cap.statuses)
  {
    if (s == OrderEventStatus::CANCELED)
    {
      ++canceled;
    }
  }
  EXPECT_EQ(canceled, 0u);
}

// Whoever made the schedule may be gone by the time the outage comes.
TEST(VenueAvailability, AnExecutorOwnsAScheduleItSharesAndNotOneItIsPointedAt)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  Capture cap;
  wire(ex, cap);
  auto schedule = std::make_shared<VenueAvailability>();
  schedule->scheduleOutage(1000, 500, OnOutage::CANCEL_ALL);
  const std::weak_ptr<VenueAvailability> alive = schedule;

  ex.setVenueAvailability(std::move(schedule));
  ASSERT_FALSE(alive.expired());
  EXPECT_EQ(ex.venueAvailability(), alive.lock().get());
  ex.submitOrder(makeLimit(1, Side::BUY, 100.0, 1.0));
  clock.advanceTo(UnixNanos::fromRaw(1000));
  ex.onBar(BTC, Price::fromDouble(100.0));
  EXPECT_EQ(cap.statuses.back(), OrderEventStatus::CANCELED);

  VenueAvailability own;
  ex.setVenueAvailability(&own);
  EXPECT_TRUE(alive.expired()) << "a schedule that was replaced is let go of";
  EXPECT_EQ(ex.venueAvailability(), &own);
  ex.setVenueAvailability(nullptr);
  EXPECT_EQ(ex.venueAvailability(), nullptr);
}

TEST(VenueAvailability, MarketDataGappedDuringOutage)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  Capture cap;
  wire(ex, cap);

  VenueAvailability va;
  va.scheduleOutage(1000, 500, OnOutage::HOLD);
  ex.setVenueAvailability(&va);

  clock.advanceTo(UnixNanos::fromRaw(0));
  ex.submitOrder(makeLimit(1, Side::BUY, 100.0, 1.0));
  const size_t baselineEvents = cap.statuses.size();

  // Trades during outage are silently dropped; no fill events emitted.
  clock.advanceTo(UnixNanos::fromRaw(1100));
  ex.onTrade(BTC, Price::fromDouble(99.0), Quantity::fromDouble(2.0), false);
  EXPECT_EQ(cap.statuses.size(), baselineEvents);
}

TEST(VenueAvailability, BufferedSubmissionsFlushAtRecoveryInFIFOOrder)
{
  SimulatedClock clock;
  SimulatedExecutor ex(clock);
  Capture cap;
  wire(ex, cap);

  VenueAvailability va;
  va.scheduleOutage(1000, 500, OnOutage::HOLD);
  ex.setVenueAvailability(&va);

  // Pre-outage: nothing.
  // During outage: three buffered submits.
  clock.advanceTo(UnixNanos::fromRaw(1100));
  ex.onBar(BTC, Price::fromDouble(100.0));  // transitions to down state
  ex.submitOrder(makeLimit(10, Side::BUY, 99.0, 1.0));
  ex.submitOrder(makeLimit(11, Side::BUY, 98.0, 1.0));
  ex.submitOrder(makeLimit(12, Side::BUY, 97.0, 1.0));
  // No SUBMITTED events during outage.
  for (auto s : cap.statuses)
  {
    EXPECT_NE(s, OrderEventStatus::SUBMITTED);
  }

  // Recovery: edge detection on the next event flushes in FIFO order.
  clock.advanceTo(UnixNanos::fromRaw(2000));
  ex.onBar(BTC, Price::fromDouble(100.0));

  std::vector<OrderId> submittedOrder;
  for (size_t i = 0; i < cap.statuses.size(); ++i)
  {
    if (cap.statuses[i] == OrderEventStatus::SUBMITTED)
    {
      submittedOrder.push_back(cap.orderIds[i]);
    }
  }
  ASSERT_EQ(submittedOrder.size(), 3u);
  EXPECT_EQ(submittedOrder[0], 10u);
  EXPECT_EQ(submittedOrder[1], 11u);
  EXPECT_EQ(submittedOrder[2], 12u);
}

TEST(VenueAvailability, IsUpReflectsScheduledWindow)
{
  VenueAvailability va;
  va.scheduleOutage(100, 50);  // [100, 150)
  EXPECT_TRUE(va.isUp(99));
  EXPECT_FALSE(va.isUp(100));
  EXPECT_FALSE(va.isUp(149));
  EXPECT_TRUE(va.isUp(150));
}

TEST(VenueAvailability, RandomOutagesSamplePoissonProcess)
{
  VenueAvailability va;
  va.autoRandomOutages(/*perDay=*/10.0,
                       /*meanDurationNs=*/100 * 1000 * 1000LL,
                       OnOutage::HOLD,
                       /*seed=*/42);
  // Advance through a 10-day window; expect roughly 100 outages.
  constexpr int64_t kHourNs = 3600LL * 1'000'000'000LL;
  for (int64_t hour = 0; hour < 10 * 24; ++hour)
  {
    va.isUp(hour * kHourNs);
  }
  const auto& out = va.outages();
  EXPECT_GE(out.size(), 60u);  // loose Poisson tolerance
  EXPECT_LE(out.size(), 160u);
}

TEST(VenueAvailability, RecoveryEdgeFiresOnceThenResets)
{
  VenueAvailability va;
  va.scheduleOutage(100, 50);

  // Up before, down during, up after.
  EXPECT_FALSE(va.consumeRecoveryEdge(50));   // up; no transition yet
  EXPECT_FALSE(va.consumeRecoveryEdge(120));  // down
  EXPECT_TRUE(va.consumeRecoveryEdge(200));   // recovery edge
  EXPECT_FALSE(va.consumeRecoveryEdge(300));  // already consumed
}

TEST(VenueAvailability, EmptyConfigStaysUpForever)
{
  VenueAvailability va;
  EXPECT_TRUE(va.isUp(0));
  EXPECT_TRUE(va.isUp(1'000'000'000'000LL));
  EXPECT_TRUE(va.outages().empty());
}

// === Richer downtime pathology ===

TEST(VenueAvailability, OutageTypeTotalKeepsLegacySemantics)
{
  VenueAvailability va;
  va.scheduleOutageEx(100, 100, OutageType::Total);
  EXPECT_FALSE(va.isUp(150));
  EXPECT_FALSE(va.submitsAllowed(150));
  EXPECT_FALSE(va.cancelsAllowed(150));
  EXPECT_FALSE(va.bookUpdatesAllowed(150));
  EXPECT_FALSE(va.tradesAllowed(150));
  EXPECT_DOUBLE_EQ(va.latencyMultiplier(150), 1.0);
}

TEST(VenueAvailability, SubmitOnlyDownGatesSubmitsButNotCancels)
{
  VenueAvailability va;
  va.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown);
  // Binary isUp remains true — the venue is technically reachable.
  EXPECT_TRUE(va.isUp(150));
  EXPECT_FALSE(va.submitsAllowed(150));
  EXPECT_TRUE(va.cancelsAllowed(150));
  EXPECT_TRUE(va.bookUpdatesAllowed(150));
  EXPECT_TRUE(va.tradesAllowed(150));
}

TEST(VenueAvailability, CancelOnlyDownGatesCancelsButNotSubmits)
{
  VenueAvailability va;
  va.scheduleOutageEx(100, 100, OutageType::CancelOnlyDown);
  EXPECT_TRUE(va.submitsAllowed(150));
  EXPECT_FALSE(va.cancelsAllowed(150));
}

TEST(VenueAvailability, StaleBookDropsBookUpdatesButLetsTradesThrough)
{
  VenueAvailability va;
  va.scheduleOutageEx(100, 100, OutageType::StaleBook);
  EXPECT_TRUE(va.submitsAllowed(150));
  EXPECT_TRUE(va.cancelsAllowed(150));
  EXPECT_FALSE(va.bookUpdatesAllowed(150));
  EXPECT_TRUE(va.tradesAllowed(150));
}

TEST(VenueAvailability, SlowDegradationKeepsActionsButRaisesLatencyMultiplier)
{
  VenueAvailability va;
  va.scheduleOutageEx(100, 100, OutageType::SlowDegradation, OnOutage::HOLD,
                      /*gtcTtlNs=*/0,
                      /*degradationLatencyMultiplier=*/50.0);
  EXPECT_TRUE(va.submitsAllowed(150));
  EXPECT_TRUE(va.cancelsAllowed(150));
  EXPECT_TRUE(va.bookUpdatesAllowed(150));
  EXPECT_DOUBLE_EQ(va.latencyMultiplier(150), 50.0);
  // Outside the window the multiplier drops back to 1.0.
  EXPECT_DOUBLE_EQ(va.latencyMultiplier(250), 1.0);
}

TEST(VenueAvailability, WrongSideRecoveryAccumulatesBpsAtRecoveryEdge)
{
  VenueAvailability va;
  va.scheduleOutageEx(100, 100, OutageType::WrongSideRecovery, OnOutage::HOLD,
                      /*gtcTtlNs=*/0,
                      /*degradationLatencyMultiplier=*/1.0,
                      /*wrongSideRecoveryBps=*/25.0);
  // Mid-outage: hard-down behaves like Total for action gates.
  EXPECT_FALSE(va.isUp(150));
  EXPECT_FALSE(va.submitsAllowed(150));
  EXPECT_FALSE(va.cancelsAllowed(150));
  // Walk past the end so we cross the recovery edge.
  EXPECT_FALSE(va.consumeRecoveryEdge(150));
  EXPECT_TRUE(va.consumeRecoveryEdge(250));
  EXPECT_DOUBLE_EQ(va.consumeWrongSideRecoveryBps(), 25.0);
  // Idempotent.
  EXPECT_DOUBLE_EQ(va.consumeWrongSideRecoveryBps(), 0.0);
}

// === The outages themselves ===

namespace
{
constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kMinute = 60 * kSecond;
constexpr int64_t kHour = 60 * kMinute;
constexpr int64_t kDay = 24 * kHour;
constexpr int64_t k2026 = 20454 * kDay;

using Span = std::pair<int64_t, int64_t>;  // from, to

// Time, whether it is a start, and the outage it belongs to.
using End = std::tuple<int64_t, bool, Span>;

std::vector<End> endsWithin(VenueAvailability& va, int64_t afterNs, int64_t untilNs)
{
  std::vector<End> ends;
  for (const auto& t : va.transitions(afterNs, untilNs))
  {
    ends.emplace_back(t.atNs, t.starts, Span{t.outage.startNs, t.outage.endNs});
  }
  return ends;
}

std::vector<Span> startedWithin(VenueAvailability& va, int64_t afterNs, int64_t untilNs)
{
  std::vector<Span> spans;
  for (const auto& [at, starts, span] : endsWithin(va, afterNs, untilNs))
  {
    if (starts)
    {
      spans.push_back(span);
    }
  }
  return spans;
}

std::optional<Span> activeAt(VenueAvailability& va, int64_t nowNs)
{
  const auto* outage = va.activeOutage(nowNs);
  return outage ? std::optional<Span>{{outage->startNs, outage->endNs}} : std::nullopt;
}

VenueAvailability randomly(double perDay, int64_t meanDurationNs, uint64_t seed)
{
  VenueAvailability va;
  va.autoRandomOutages(perDay, meanDurationNs, OnOutage::HOLD, seed);
  return va;
}
}  // namespace

TEST(VenueAvailability, TheSeedGivesTheSameOutagesHoweverTheClockMoves)
{
  const auto fresh = []
  { return randomly(20.0, 30 * kMinute, 7); };
  constexpr int64_t kFrom = k2026;
  constexpr int64_t kTo = k2026 + 3 * kDay;

  // Polled every second, from the day before.
  VenueAvailability polled = fresh();
  std::vector<std::optional<Span>> bySecond;
  for (int64_t t = kFrom - kDay; t < kTo; t += kSecond)
  {
    const auto active = activeAt(polled, t);
    if (t >= kFrom)
    {
      bySecond.push_back(active);
    }
  }
  const std::vector<End> expected = endsWithin(polled, kFrom, kTo);
  ASSERT_GT(expected.size(), 60u);
  const auto expectAsPolled = [&](VenueAvailability& va, int64_t t)
  { EXPECT_EQ(activeAt(va, t), bySecond[static_cast<size_t>((t - kFrom) / kSecond)]) << "at " << t; };

  {
    SCOPED_TRACE("from 1970 by a week, then by hours");
    VenueAvailability va = fresh();
    for (int64_t t = 0; t < kFrom; t += 7 * kDay)
    {
      va.isUp(t);
    }
    for (int64_t t = kFrom; t < kTo; t += 5 * kHour)
    {
      expectAsPolled(va, t);
    }
    EXPECT_EQ(endsWithin(va, kFrom, kTo), expected);
  }
  {
    SCOPED_TRACE("from the last day back to the first");
    VenueAvailability va = fresh();
    for (int64_t t = kTo - kSecond; t >= kFrom; t -= 5 * kHour)
    {
      expectAsPolled(va, t);
    }
    EXPECT_EQ(endsWithin(va, kFrom, kTo), expected);
  }
  SCOPED_TRACE("each instant the first one asked about");
  for (int64_t t = kFrom; t < kTo; t += 17 * kMinute)
  {
    VenueAvailability va = fresh();
    expectAsPolled(va, t);
    // Nothing was drawn for the years since 1970.
    EXPECT_LT(va.outages().size(), 20u * 365u);
  }
}

TEST(VenueAvailability, AnotherSeedOrAnotherDayGivesOtherOutages)
{
  std::set<int64_t> timesOfDay;
  size_t outages = 0;
  for (const uint64_t seed : {uint64_t{0}, uint64_t{1}, uint64_t{2}, uint64_t{0xC0FFEE}})
  {
    VenueAvailability va = randomly(10.0, kMinute, seed);
    for (const auto& [from, to] : startedWithin(va, k2026, k2026 + 30 * kDay))
    {
      timesOfDay.insert(from % kDay);
      ++outages;
    }
  }
  EXPECT_GT(outages, 4u * 30u * 5u);
  EXPECT_EQ(timesOfDay.size(), outages);
}

TEST(VenueAvailability, RandomOutagesFollowTheRateAndTheMeanDuration)
{
  struct Case
  {
    double perDay;
    int64_t mean;
  };
  constexpr int64_t kDays = 5000;
  for (const auto& [perDay, mean] :
       {Case{1.0, 30 * kSecond}, Case{3.0, 20 * kMinute}, Case{24.0, 2 * kHour}})
  {
    SCOPED_TRACE(std::to_string(perDay) + " a day");
    VenueAvailability va = randomly(perDay, mean, 42);
    std::vector<int64_t> onDay(kDays);
    double lasted = 0.0;
    size_t longer = 0;
    const auto spans = startedWithin(va, k2026 - 1, k2026 + kDays * kDay - 1);
    for (const auto& [from, to] : spans)
    {
      ++onDay[static_cast<size_t>((from - k2026) / kDay)];
      lasted += static_cast<double>(to - from);
      longer += to - from > mean ? 1 : 0;
    }
    const double count = static_cast<double>(spans.size());
    EXPECT_NEAR(count / kDays, perDay, 0.05 * perDay);
    EXPECT_NEAR(lasted / count, static_cast<double>(mean), 0.05 * static_cast<double>(mean));
    // An exponential duration exceeds its mean with probability 1/e, and a
    // Poisson count has a variance equal to its mean.
    EXPECT_NEAR(static_cast<double>(longer) / count, std::exp(-1.0), 0.03);
    double variance = 0.0;
    for (const int64_t n : onDay)
    {
      const double off = static_cast<double>(n) - count / kDays;
      variance += off * off / kDays;
    }
    EXPECT_NEAR(variance, perDay, 0.1 * perDay);
  }
}

// The numbers themselves, which are to be the same on every platform.
TEST(VenueAvailability, ASeedNamesItsOutagesToTheNanosecond)
{
  VenueAvailability va = randomly(2.0, 30 * kMinute, 42);
  EXPECT_EQ(startedWithin(va, k2026 - 1, k2026 + 2 * kDay - 1),
            (std::vector<Span>{{1767235275605660035, 1767236222322948991},
                               {1767297068738744993, 1767299404907264311},
                               {1767309163192437709, 1767309953700624997},
                               {1767329517299378945, 1767330741343888955},
                               {1767381154726217086, 1767382151151914801},
                               {1767396737929173310, 1767397142293573806}}));
}

TEST(VenueAvailability, AnOutageFromAnEarlierDayIsActiveOnTheFirstDayAskedAbout)
{
  struct Case
  {
    double perDay;
    int64_t mean;
  };
  for (const auto& [perDay, mean] : {Case{0.2, 3 * kDay}, Case{0.05, 15 * kDay}})
  {
    SCOPED_TRACE(std::to_string(mean / kDay) + " days on average");
    VenueAvailability polled = randomly(perDay, mean, 11);
    for (int64_t t = k2026 - 300 * kDay; t < k2026; t += kHour)
    {
      polled.isUp(t);
    }
    size_t fromBefore = 0;
    for (int64_t t = k2026; t < k2026 + 200 * kDay; t += kDay)
    {
      VenueAvailability late = randomly(perDay, mean, 11);
      const auto active = activeAt(polled, t);
      EXPECT_EQ(activeAt(late, t), active) << "at " << t;
      EXPECT_EQ(late.isUp(t), !active.has_value());
      fromBefore += active && active->first < t - kDay ? 1 : 0;
    }
    EXPECT_GT(fromBefore, 30u);
  }
}

TEST(VenueAvailability, TransitionsOverAJumpAreThoseOfItsSteps)
{
  for (const int64_t days : {1, 4, 30})
  {
    SCOPED_TRACE(std::to_string(days) + " days");
    const int64_t from = k2026 + 5 * kHour;
    const int64_t to = from + days * kDay;
    VenueAvailability jumps = randomly(6.0, 5 * kHour, 3);
    jumps.isUp(from);
    const std::vector<End> atOnce = endsWithin(jumps, from, to);
    EXPECT_GT(atOnce.size(), static_cast<size_t>(4 * days));

    for (const int64_t step : {7 * kMinute, 11 * kHour})
    {
      VenueAvailability walks = randomly(6.0, 5 * kHour, 3);
      std::vector<End> bySteps;
      for (int64_t t = from; t < to; t += step)
      {
        const auto more = endsWithin(walks, t, std::min(t + step, to));
        bySteps.insert(bySteps.end(), more.begin(), more.end());
      }
      EXPECT_EQ(bySteps, atOnce) << "steps of " << step;
    }
  }
}

TEST(VenueAvailability, ASecondCallReplacesTheRandomOutagesOnly)
{
  const int64_t to = k2026 + 10 * kDay;
  const auto schedule = [](VenueAvailability& va, int64_t day)
  { va.scheduleOutageEx(k2026 + day * kDay, kHour, OutageType::StaleBook, OnOutage::HOLD); };
  for (const double perDay : {3.0, 0.0})
  {
    SCOPED_TRACE(std::to_string(perDay) + " a day in the second call");
    VenueAvailability va;
    schedule(va, 1);
    va.autoRandomOutages(5.0, kHour, OnOutage::HOLD, 1);
    schedule(va, 2);
    const std::vector<End> first = endsWithin(va, k2026, to);
    va.autoRandomOutages(perDay, 2 * kHour, OnOutage::HOLD, 2);
    schedule(va, 3);

    VenueAvailability secondOnly;
    secondOnly.autoRandomOutages(perDay, 2 * kHour, OnOutage::HOLD, 2);
    for (const int64_t day : {1, 2, 3})
    {
      schedule(secondOnly, day);
    }
    const std::vector<End> second = endsWithin(va, k2026, to);
    EXPECT_NE(second, first);
    EXPECT_EQ(second, endsWithin(secondOnly, k2026, to));
    if (perDay == 0.0)
    {
      EXPECT_EQ(second.size(), 6u);
    }
    EXPECT_EQ(std::count_if(va.outages().begin(), va.outages().end(),
                            [](const auto& o)
                            { return !o.random; }),
              3);
  }
}

TEST(VenueAvailability, AFullOutageInsideAPartialOneComesFirstWhileItLasts)
{
  constexpr Span kPartial{100, 1000};
  constexpr Span kFull{300, 500};
  for (const OutageType partial : {OutageType::SubmitOnlyDown, OutageType::CancelOnlyDown,
                                   OutageType::SlowDegradation, OutageType::StaleBook})
  {
    for (const OutageType full : {OutageType::Total, OutageType::WrongSideRecovery})
    {
      for (const bool partialFirst : {true, false})
      {
        SCOPED_TRACE("partial " + std::to_string(static_cast<int>(partial)) + ", full " +
                     std::to_string(static_cast<int>(full)) +
                     (partialFirst ? ", partial scheduled first" : ", full scheduled first"));
        VenueAvailability va;
        if (partialFirst)
        {
          va.scheduleOutageEx(100, 900, partial);
        }
        va.scheduleOutageEx(300, 200, full);
        if (!partialFirst)
        {
          va.scheduleOutageEx(100, 900, partial);
        }
        const std::vector<std::pair<int64_t, std::optional<Span>>> expected{
            {99, std::nullopt}, {100, kPartial}, {299, kPartial}, {300, kFull}, {499, kFull}, {500, kPartial}, {999, kPartial}, {1000, std::nullopt}};
        for (const auto& [t, outage] : expected)
        {
          EXPECT_EQ(activeAt(va, t), outage) << "at " << t;
          EXPECT_EQ(va.isUp(t), outage != kFull) << "at " << t;
        }
      }
    }
  }
}

TEST(VenueAvailability, TheLargestOfTheActiveDegradationsCounts)
{
  for (const auto& [first, second] : {std::pair{5.0, 2.0}, std::pair{2.0, 5.0}})
  {
    SCOPED_TRACE(std::to_string(first) + " starts first");
    VenueAvailability va;
    va.scheduleOutageEx(200, 400, OutageType::SlowDegradation, OnOutage::HOLD, 0, second);
    va.scheduleOutageEx(100, 300, OutageType::SlowDegradation, OnOutage::HOLD, 0, first);
    const std::vector<std::pair<int64_t, double>> expected{
        {99, 1.0}, {100, first}, {199, first}, {200, 5.0}, {399, 5.0}, {400, second}, {599, second}, {600, 1.0}};
    for (const auto& [t, multiplier] : expected)
    {
      EXPECT_DOUBLE_EQ(va.latencyMultiplier(t), multiplier) << "at " << t;
    }
  }
}

TEST(VenueAvailability, AnOutageLastsFromItsStartUpToItsEnd)
{
  using Gate = bool (VenueAvailability::*)(int64_t);
  struct Case
  {
    OutageType type;
    std::vector<Gate> closed;
  };
  const std::vector<Gate> all{&VenueAvailability::isUp, &VenueAvailability::submitsAllowed,
                              &VenueAvailability::cancelsAllowed,
                              &VenueAvailability::bookUpdatesAllowed,
                              &VenueAvailability::tradesAllowed};
  const std::vector<Case> cases{
      {OutageType::Total, all},
      {OutageType::WrongSideRecovery, all},
      {OutageType::SubmitOnlyDown, {&VenueAvailability::submitsAllowed}},
      {OutageType::CancelOnlyDown, {&VenueAvailability::cancelsAllowed}},
      {OutageType::StaleBook, {&VenueAvailability::bookUpdatesAllowed}},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(static_cast<int>(c.type));
    VenueAvailability va;
    va.scheduleOutageEx(100, 50, c.type);
    for (const int64_t t : {99, 100, 149, 150})
    {
      const bool active = t == 100 || t == 149;
      EXPECT_EQ(va.activeOutage(t) != nullptr, active) << "at " << t;
      for (const Gate gate : all)
      {
        const bool closed = std::find(c.closed.begin(), c.closed.end(), gate) != c.closed.end();
        EXPECT_EQ((va.*gate)(t), !(active && closed)) << "at " << t;
      }
    }
  }
}

TEST(VenueAvailability, TransitionsAreSortedWithTheEndsFirst)
{
  VenueAvailability va;
  va.scheduleOutage(200, 100);
  va.scheduleOutage(100, 100);
  va.scheduleOutageEx(150, 200, OutageType::StaleBook);

  const End firstStarts{100, true, {100, 200}};
  const End staleStarts{150, true, {150, 350}};
  const End firstEnds{200, false, {100, 200}};
  const End secondStarts{200, true, {200, 300}};
  const End secondEnds{300, false, {200, 300}};
  const End staleEnds{350, false, {150, 350}};
  EXPECT_EQ(endsWithin(va, 0, 1000), (std::vector<End>{firstStarts, staleStarts, firstEnds,
                                                       secondStarts, secondEnds, staleEnds}));
  EXPECT_EQ(endsWithin(va, 100, 200), (std::vector<End>{staleStarts, firstEnds, secondStarts}));
  EXPECT_EQ(endsWithin(va, 99, 100), std::vector<End>{firstStarts});
  EXPECT_EQ(endsWithin(va, 200, 299), std::vector<End>{});
  EXPECT_EQ(endsWithin(va, 200, 200), std::vector<End>{});
}

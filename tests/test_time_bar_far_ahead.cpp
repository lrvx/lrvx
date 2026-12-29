/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// One trade with a timestamp far ahead of the open time bar (#961). It used to
// open a bar a day ahead, and every trade after it was then late and dropped:
// no bars for a day. Now it waits for the next trade. If that one is in an
// earlier interval, the far trade was wrong and is dropped; if not, the market
// really was silent and both are applied.

#include "lrvx/aggregator/bar_aggregator.h"
#include "lrvx/aggregator/bus/bar_bus.h"
#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/aggregator/multi_timeframe_aggregator.h"
#include "lrvx/aggregator/policies/time_bar_policy.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/common.h"
#include "lrvx/strategy/abstract_strategy.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

using namespace lrvx;

namespace
{

constexpr SymbolId SYMBOL = 7;
constexpr int DAY = 86'400;

TradeEvent makeTrade(int sec, double price)
{
  TradeEvent event;
  event.trade.symbol = SYMBOL;
  event.trade.instrument = InstrumentType::Spot;
  event.trade.price = Price::fromDouble(price);
  event.trade.quantity = Quantity::fromDouble(1.0);
  event.trade.isBuy = true;
  event.trade.exchangeTsNs =
      UnixNanos::fromRaw(TimePoint(std::chrono::seconds(sec)).time_since_epoch().count());
  return event;
}

// 60 trades, 10 seconds apart, prices rising so every bar is different.
std::vector<int> evenTimes()
{
  std::vector<int> times;
  for (int i = 0; i < 60; ++i)
  {
    times.push_back(i * 10);
  }
  return times;
}

// Each trade's price is 100 + its position in the series, so the price says
// which trade it was even after one is dropped.
std::vector<TradeEvent> tradesAt(const std::vector<int>& times)
{
  std::vector<TradeEvent> trades;
  for (std::size_t i = 0; i < times.size(); ++i)
  {
    trades.push_back(makeTrade(times[i], 100.0 + static_cast<double>(i)));
  }
  return trades;
}

class Collector : public IStrategy
{
 public:
  SubscriberId id() const override { return 1; }
  void onBar(const BarEvent& event) override { bars[event.barTypeParam].push_back(event.bar); }

  std::map<std::uint64_t, std::vector<Bar>> bars;
};

struct Run
{
  std::map<std::uint64_t, std::vector<Bar>> bars;
  std::uint64_t late = 0;
  std::uint64_t farAhead = 0;
};

Run runAggregator(const std::vector<TradeEvent>& trades)
{
  BarBus bus;
  bus.enableDrainOnStop();
  TimeBarAggregator aggregator(TimeBarPolicy(std::chrono::seconds(60)), &bus);
  Collector collector;
  bus.subscribe(&collector);
  bus.start();
  aggregator.start();
  for (const auto& trade : trades)
  {
    aggregator.onTrade(trade);
  }
  aggregator.stop();
  bus.stop();
  return {collector.bars, aggregator.lateTradeCount(), aggregator.farAheadTradeCount()};
}

Run runMultiTimeframe(const std::vector<TradeEvent>& trades)
{
  BarBus bus;
  bus.enableDrainOnStop();
  MultiTimeframeAggregator<4> aggregator(&bus);
  aggregator.addTimeInterval(std::chrono::seconds(60));
  aggregator.addTimeInterval(std::chrono::seconds(300));
  Collector collector;
  bus.subscribe(&collector);
  bus.start();
  aggregator.start();
  for (const auto& trade : trades)
  {
    aggregator.onTrade(trade);
  }
  aggregator.stop();
  bus.stop();
  return {collector.bars, aggregator.lateTradeCount(), aggregator.farAheadTradeCount()};
}

void expectSameBars(const std::vector<Bar>& actual, const std::vector<Bar>& expected)
{
  ASSERT_EQ(actual.size(), expected.size());
  for (std::size_t i = 0; i < actual.size(); ++i)
  {
    SCOPED_TRACE(i);
    EXPECT_EQ(actual[i].startTime, expected[i].startTime);
    EXPECT_EQ(actual[i].open, expected[i].open);
    EXPECT_EQ(actual[i].high, expected[i].high);
    EXPECT_EQ(actual[i].low, expected[i].low);
    EXPECT_EQ(actual[i].close, expected[i].close);
    EXPECT_EQ(actual[i].tradeCount, expected[i].tradeCount);
    EXPECT_EQ(actual[i].reason, expected[i].reason);
  }
}

// The trades of `times` with the ones at `wrong` given another timestamp, and
// the same series without them: the bars the guarded run should give.
struct Case
{
  std::vector<TradeEvent> trades;
  std::vector<TradeEvent> reference;
};

Case withWrongTimes(std::vector<std::pair<std::size_t, int>> wrong)
{
  const auto times = evenTimes();
  auto trades = tradesAt(times);
  std::vector<std::size_t> indexes;
  for (const auto& [index, sec] : wrong)
  {
    trades[index] = makeTrade(sec, 100.0 + static_cast<double>(index));
    indexes.push_back(index);
  }
  std::vector<TradeEvent> reference;
  for (std::size_t i = 0; i < trades.size(); ++i)
  {
    bool drop = false;
    for (auto j : indexes)
    {
      drop = drop || (i == j);
    }
    if (!drop)
    {
      reference.push_back(trades[i]);
    }
  }
  return {trades, reference};
}

}  // namespace

TEST(TimeBarFarAheadTest, AWrongTimestampInTheMiddleIsDropped)
{
  const auto c = withWrongTimes({{5, DAY}});
  const auto run = runAggregator(c.trades);
  const auto expected = runAggregator(c.reference);
  expectSameBars(run.bars.at(60'000'000'000), expected.bars.at(60'000'000'000));
  EXPECT_EQ(run.bars.at(60'000'000'000).size(), 10u);
  EXPECT_EQ(run.farAhead, 1u);
  EXPECT_EQ(run.late, 0u);
}

TEST(TimeBarFarAheadTest, ARealSilenceAppliesBothTrades)
{
  // Minute 0, then nothing for a day, then trades again.
  auto trades = tradesAt({0, 10, 20, DAY, DAY + 10, DAY + 70});
  const auto run = runAggregator(trades);
  const auto& bars = run.bars.at(60'000'000'000);
  ASSERT_EQ(bars.size(), 3u);
  EXPECT_EQ(bars[0].tradeCount.raw(), 3);
  EXPECT_EQ(bars[1].startTime, TimePoint(std::chrono::seconds(DAY)));
  EXPECT_EQ(bars[1].tradeCount.raw(), 2);
  EXPECT_EQ(bars[1].reason, BarCloseReason::Threshold);
  EXPECT_EQ(bars[2].reason, BarCloseReason::Forced);
  EXPECT_EQ(run.farAhead, 0u);
  EXPECT_EQ(run.late, 0u);
}

TEST(TimeBarFarAheadTest, AWrongTimestampInTheFirstTradeAfterARealSilence)
{
  // The first trade after a day of silence is two days ahead; the ones after
  // it are a day ahead, so it is dropped and the market's real move is kept.
  auto trades = tradesAt({0, 10, 2 * DAY, DAY, DAY + 10, DAY + 70});
  const auto run = runAggregator(trades);
  const auto& bars = run.bars.at(60'000'000'000);
  ASSERT_EQ(bars.size(), 3u);
  EXPECT_EQ(bars[0].tradeCount.raw(), 2);
  EXPECT_EQ(bars[1].startTime, TimePoint(std::chrono::seconds(DAY)));
  EXPECT_EQ(bars[1].open, Price::fromDouble(103.0));
  EXPECT_EQ(bars[1].tradeCount.raw(), 2);
  EXPECT_EQ(bars[2].startTime, TimePoint(std::chrono::seconds(DAY + 60)));
  EXPECT_EQ(run.farAhead, 1u);
  EXPECT_EQ(run.late, 0u);
}

TEST(TimeBarFarAheadTest, TwoWrongTimestampsInARowAreBothDropped)
{
  // Two days ahead, then one day ahead: the second shows the first was wrong,
  // and the next trade shows the second was wrong too.
  const auto c = withWrongTimes({{5, 2 * DAY}, {6, DAY}});
  const auto run = runAggregator(c.trades);
  const auto expected = runAggregator(c.reference);
  expectSameBars(run.bars.at(60'000'000'000), expected.bars.at(60'000'000'000));
  EXPECT_EQ(run.farAhead, 2u);
  EXPECT_EQ(run.late, 0u);
}

TEST(TimeBarFarAheadTest, AWrongTimestampInTheLastTradeIsAppliedAtStop)
{
  // Nothing comes after it, so nothing shows it was wrong: stop() applies it.
  const auto c = withWrongTimes({{59, DAY}});
  const auto run = runAggregator(c.trades);
  const auto& bars = run.bars.at(60'000'000'000);
  ASSERT_EQ(bars.size(), 11u);
  EXPECT_EQ(bars[9].tradeCount.raw(), 5);
  EXPECT_EQ(bars[9].reason, BarCloseReason::Threshold);
  EXPECT_EQ(bars[10].startTime, TimePoint(std::chrono::seconds(DAY)));
  EXPECT_EQ(bars[10].reason, BarCloseReason::Forced);
  EXPECT_EQ(run.farAhead, 0u);
}

TEST(TimeBarFarAheadTest, ATradeWithinTheLimitIsNotHeld)
{
  // 59 minutes past the open bar's end is within the one-hour limit: it is a
  // real gap and closes the bar at once, as before.
  auto trades = tradesAt({0, 10, 60 + 59 * 60, 60 + 59 * 60 + 5});
  const auto run = runAggregator(trades);
  const auto& bars = run.bars.at(60'000'000'000);
  ASSERT_EQ(bars.size(), 2u);
  EXPECT_EQ(bars[0].tradeCount.raw(), 2);
  EXPECT_EQ(bars[1].tradeCount.raw(), 2);
  EXPECT_EQ(run.farAhead, 0u);
}

TEST(TimeBarFarAheadTest, TheLimitIsOneHourOrTheInterval)
{
  EXPECT_EQ(TimeBarPolicy(std::chrono::seconds(60)).farAheadLimit(), std::chrono::hours(1));
  EXPECT_EQ(TimeBarPolicy(std::chrono::hours(4)).farAheadLimit(), std::chrono::hours(4));

  // A shorter limit set where the aggregator is created holds a trade that
  // the default would apply at once.
  TimeBarPolicy policy(std::chrono::seconds(60));
  policy.setFarAheadLimit(std::chrono::minutes(5));
  BarBus bus;
  bus.enableDrainOnStop();
  TimeBarAggregator aggregator(policy, &bus);
  Collector collector;
  bus.subscribe(&collector);
  bus.start();
  aggregator.start();
  for (const auto& trade : tradesAt({0, 10, 1800, 20, 70}))
  {
    aggregator.onTrade(trade);
  }
  aggregator.stop();
  bus.stop();
  EXPECT_EQ(aggregator.farAheadTradeCount(), 1u);
  EXPECT_EQ(aggregator.lateTradeCount(), 0u);
  EXPECT_EQ(collector.bars.at(60'000'000'000).size(), 2u);
}

TEST(TimeBarFarAheadTest, MultiTimeframeAggregatorWithTwoIntervals)
{
  const auto c = withWrongTimes({{5, DAY}});
  const auto run = runMultiTimeframe(c.trades);
  const auto expected = runMultiTimeframe(c.reference);
  for (std::uint64_t interval : {60'000'000'000ull, 300'000'000'000ull})
  {
    SCOPED_TRACE(interval);
    expectSameBars(run.bars.at(interval), expected.bars.at(interval));
  }
  EXPECT_EQ(run.bars.at(60'000'000'000).size(), 10u);
  EXPECT_EQ(run.bars.at(300'000'000'000).size(), 2u);
  // Counted once in each of the two slots.
  EXPECT_EQ(run.farAhead, 2u);
  EXPECT_EQ(run.late, 0u);
}

TEST(TimeBarFarAheadTest, MultiTimeframeAggregatorTakesALimit)
{
  BarBus bus;
  bus.enableDrainOnStop();
  MultiTimeframeAggregator<4> aggregator(&bus);
  aggregator.addTimeInterval(std::chrono::seconds(60), std::chrono::minutes(5));
  bus.start();
  aggregator.start();
  for (const auto& trade : tradesAt({0, 10, 1800, 20, 70}))
  {
    aggregator.onTrade(trade);
  }
  aggregator.stop();
  bus.stop();
  EXPECT_EQ(aggregator.farAheadTradeCount(), 1u);
}

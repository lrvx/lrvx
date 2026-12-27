/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Range, Renko and volume bars carry their threshold as a raw fixed-point
// value (1e-8 units) in BarEvent::barTypeParam and TimeframeId::param. It
// used to be cut to a whole number: 0.5 and 0.2 both became 0, 1.9 and 1.0
// both became 1, and BarMatrix put two series into one. Each test here runs
// two series with thresholds 0.5 and 0.2 into one BarMatrix and reads them
// back separately.

#include "lrvx/aggregator/bar_aggregator.h"
#include "lrvx/aggregator/bar_matrix.h"
#include "lrvx/aggregator/bus/bar_bus.h"
#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/aggregator/multi_timeframe_aggregator.h"
#include "lrvx/aggregator/policies/range_bar_policy.h"
#include "lrvx/aggregator/policies/renko_bar_policy.h"
#include "lrvx/aggregator/policies/volume_bar_policy.h"
#include "lrvx/aggregator/timeframe.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/common.h"
#include "lrvx/strategy/abstract_strategy.h"

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <vector>

using namespace lrvx;

namespace
{

constexpr SymbolId SYMBOL = 7;

TradeEvent trade(double price, double qty, int64_t i)
{
  TradeEvent event;
  event.trade.symbol = SYMBOL;
  event.trade.instrument = InstrumentType::Spot;
  event.trade.price = Price::fromDouble(price);
  event.trade.quantity = Quantity::fromDouble(qty);
  event.trade.isBuy = true;
  event.trade.exchangeTsNs = UnixNanos::fromRaw(1'700'000'000'000'000'000LL + i * 1'000'000'000LL);
  return event;
}

// A price walk up and down in steps of 0.1 around 10, with 0.01 traded each
// time (a notional of about 0.1).
std::vector<TradeEvent> walk()
{
  std::vector<TradeEvent> trades;
  double price = 10.0;
  for (int64_t i = 0; i < 40; ++i)
  {
    price += (i % 20 < 12) ? 0.1 : -0.1;
    trades.push_back(trade(price, 0.01, i));
  }
  return trades;
}

class Collect : public IStrategy
{
 public:
  explicit Collect(std::vector<BarEvent>& out) : _out(out) {}
  SubscriberId id() const override { return 1; }
  void onBar(const BarEvent& event) override { _out.push_back(event); }

 private:
  std::vector<BarEvent>& _out;
};

// The events one policy emits for the walk, on its own.
template <typename Policy>
std::vector<BarEvent> runAlone(Policy policy)
{
  std::vector<BarEvent> out;
  auto bus = std::make_unique<BarBus>();
  bus->enableDrainOnStop();
  auto aggregator = std::make_unique<BarAggregator<Policy>>(policy, bus.get());
  auto collect = std::make_unique<Collect>(out);
  bus->subscribe(collect.get());
  bus->start();
  aggregator->start();
  for (const auto& t : walk())
  {
    aggregator->onTrade(t);
  }
  aggregator->stop();
  bus->stop();
  return out;
}

using Matrix = BarMatrix<16, 4, 64>;

// Two policies of one kind on one bus, into one matrix configured with the
// two ids built from the thresholds alone.
template <typename Policy>
void expectTwoSeriesStaySeparate(double big, double small, TimeframeId (*idOf)(double))
{
  const Policy bigPolicy = Policy::fromDouble(big);
  const Policy smallPolicy = Policy::fromDouble(small);
  ASSERT_NE(bigPolicy.param(), smallPolicy.param());
  // The id built from the threshold is the one the policy's bars carry.
  EXPECT_EQ(idOf(big), TimeframeId(Policy::kBarType, bigPolicy.param()));
  EXPECT_EQ(idOf(small), TimeframeId(Policy::kBarType, smallPolicy.param()));

  const auto bigAlone = runAlone(bigPolicy);
  const auto smallAlone = runAlone(smallPolicy);
  ASSERT_GT(bigAlone.size(), 0u);
  ASSERT_GT(smallAlone.size(), bigAlone.size()) << "the walk must tell the two apart";
  for (const auto& ev : bigAlone)
  {
    EXPECT_EQ(ev.barTypeParam, bigPolicy.param());
  }

  auto bus = std::make_unique<BarBus>();
  bus->enableDrainOnStop();
  auto bigAgg = std::make_unique<BarAggregator<Policy>>(bigPolicy, bus.get());
  auto smallAgg = std::make_unique<BarAggregator<Policy>>(smallPolicy, bus.get());
  auto matrix = std::make_unique<Matrix>();
  std::array<TimeframeId, 2> tfs = {idOf(big), idOf(small)};
  matrix->configure(tfs);
  bus->subscribe(matrix.get());
  bus->start();
  bigAgg->start();
  smallAgg->start();
  for (const auto& t : walk())
  {
    bigAgg->onTrade(t);
    smallAgg->onTrade(t);
  }
  bigAgg->stop();
  smallAgg->stop();
  bus->stop();

  const auto* bigSeries = matrix->series(SYMBOL, idOf(big));
  const auto* smallSeries = matrix->series(SYMBOL, idOf(small));
  ASSERT_NE(bigSeries, nullptr);
  ASSERT_NE(smallSeries, nullptr);
  EXPECT_NE(bigSeries, smallSeries);
  EXPECT_EQ(bigSeries->size(), bigAlone.size());
  EXPECT_EQ(smallSeries->size(), smallAlone.size());
}

}  // namespace

TEST(BarThresholdIds, ParamIsTheRawFixedPointThreshold)
{
  EXPECT_EQ(RangeBarPolicy::fromDouble(0.5).param(), 50'000'000u);
  EXPECT_EQ(RangeBarPolicy::fromDouble(0.2).param(), 20'000'000u);
  EXPECT_EQ(RenkoBarPolicy::fromDouble(1.9).param(), 190'000'000u);
  EXPECT_EQ(RenkoBarPolicy::fromDouble(1.0).param(), 100'000'000u);
  EXPECT_EQ(VolumeBarPolicy::fromDouble(1'000'000.0).param(), 100'000'000'000'000u);
  EXPECT_EQ(TimeframeId::range(0.5).param, 50'000'000u);
  EXPECT_EQ(TimeframeId::renko(1.9).param, 190'000'000u);
  EXPECT_EQ(TimeframeId::volume(300).param, 30'000'000'000u);
  // A whole number is a threshold, not a raw value: 300 is not 0.000003.
  EXPECT_NE(TimeframeId::volume(300), TimeframeId(BarType::Volume, 300));
}

TEST(BarThresholdIds, TwoRangeSeriesStaySeparateInOneMatrix)
{
  expectTwoSeriesStaySeparate<RangeBarPolicy>(0.5, 0.2, &TimeframeId::range);
}

TEST(BarThresholdIds, TwoRenkoSeriesStaySeparateInOneMatrix)
{
  expectTwoSeriesStaySeparate<RenkoBarPolicy>(0.5, 0.2, &TimeframeId::renko);
}

TEST(BarThresholdIds, TwoVolumeSeriesStaySeparateInOneMatrix)
{
  expectTwoSeriesStaySeparate<VolumeBarPolicy>(0.5, 0.2, &TimeframeId::volume);
}

// MultiTimeframeAggregator gives its volume slots the policy's id, scaled
// once: the bars it emits land in the matrix slot TimeframeId::volume(x).
TEST(BarThresholdIds, MultiTimeframeVolumeSlotsMatchTheMatrix)
{
  auto bus = std::make_unique<BarBus>();
  bus->enableDrainOnStop();
  auto agg = std::make_unique<MultiTimeframeAggregator<8>>(bus.get());
  agg->addVolumeInterval(0.5);
  agg->addVolumeInterval(0.2);
  std::vector<BarEvent> seen;
  auto collect = std::make_unique<Collect>(seen);
  auto matrix = std::make_unique<Matrix>();
  std::array<TimeframeId, 2> tfs = {TimeframeId::volume(0.5), TimeframeId::volume(0.2)};
  matrix->configure(tfs);
  bus->subscribe(matrix.get());
  bus->subscribe(collect.get());
  bus->start();
  agg->start();
  for (const auto& t : walk())
  {
    agg->onTrade(t);
  }
  agg->stop();
  bus->stop();

  size_t big = 0;
  size_t small = 0;
  for (const auto& ev : seen)
  {
    ASSERT_EQ(ev.barType, BarType::Volume);
    if (ev.barTypeParam == 50'000'000u)
    {
      ++big;
    }
    else if (ev.barTypeParam == 20'000'000u)
    {
      ++small;
    }
    else
    {
      ADD_FAILURE() << "unexpected barTypeParam " << ev.barTypeParam;
    }
  }
  ASSERT_GT(big, 0u);
  ASSERT_GT(small, big);
  ASSERT_NE(matrix->series(SYMBOL, TimeframeId::volume(0.5)), nullptr);
  ASSERT_NE(matrix->series(SYMBOL, TimeframeId::volume(0.2)), nullptr);
  EXPECT_EQ(matrix->series(SYMBOL, TimeframeId::volume(0.5))->size(), big);
  EXPECT_EQ(matrix->series(SYMBOL, TimeframeId::volume(0.2))->size(), small);
}

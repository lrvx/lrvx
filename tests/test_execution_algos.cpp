/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/execution/algos.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx::execution;

namespace
{
constexpr int64_t kMinute = 60'000'000'000;
constexpr int64_t kInterval = 5 * kMinute;
constexpr int64_t kNow = 1'700'000'000'000'000'000;
constexpr double kLot = 0.001;
constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

// 10 units over an hour in 12 slices, one every five minutes.
TWAPExecutor hourly(int64_t startTimeNs)
{
  return TWAPExecutor(10.0, Side::Buy, 1, OrderType::Market, 0.0, 60 * kMinute, 12, startTimeNs, 1, 0.0);
}

// A twelfth of 10 is not a whole number of 1e-8: every third slice makes up for
// the two before it.
double hourlySlice(uint64_t orderId) { return orderId % 3 == 0 ? 0.83333334 : 0.83333333; }

// How many slices each step gives.
std::vector<size_t> slices(TWAPExecutor& ex, const std::vector<int64_t>& steps)
{
  std::vector<size_t> out;
  for (const int64_t now : steps)
  {
    ex.clearPending();
    ex.step(now);
    for (const auto& child : ex.pending())
    {
      EXPECT_EQ(child.qty, hourlySlice(child.order_id));
      EXPECT_EQ(child.timestamp_ns, now);
    }
    out.push_back(ex.pending().size());
  }
  return out;
}

using Counts = std::vector<size_t>;

void expectOneSlicePerIntervalFrom(int64_t first)
{
  SCOPED_TRACE(first);
  auto ex = hourly(0);
  EXPECT_EQ(slices(ex, {first}), Counts{1});
  EXPECT_EQ(ex.submittedQty(), 0.83333333);

  // Just before and exactly at every later slice.
  std::vector<int64_t> steps{first};
  Counts expected{0};
  for (int64_t k = 1; k < 12; ++k)
  {
    steps.insert(steps.end(), {first + k * kInterval - 1, first + k * kInterval});
    expected.insert(expected.end(), {0, 1});
  }
  steps.push_back(first + 100 * kInterval);
  expected.push_back(0);
  EXPECT_EQ(slices(ex, steps), expected);
  EXPECT_TRUE(ex.isDone());
  EXPECT_EQ(ex.submittedQty(), 10.0);
}

void expectLateStepsKeepTheScheduleFrom(int64_t first)
{
  SCOPED_TRACE(first);
  auto ex = hourly(0);
  // Late by a minute, on time, three intervals at once, just early, all the rest.
  EXPECT_EQ(slices(ex, {first, first + kInterval + kMinute, first + 2 * kInterval,
                        first + 5 * kInterval, first + 6 * kInterval - 1, first + 60 * kInterval}),
            (Counts{1, 1, 1, 3, 0, 6}));
  EXPECT_TRUE(ex.isDone());
}

using Curve = std::vector<std::pair<int64_t, double>>;

// What every constructor takes.
struct Common
{
  double target{10.0};
  double lot{0.0};
  OrderType type{OrderType::Market};
  double price{0.0};
};

// Each algo cuts 10 units into five equal children, one a step.
struct AlgoKind
{
  const char* name;
  std::function<std::unique_ptr<ExecutionAlgo>(uint64_t)> from;
  std::function<std::unique_ptr<ExecutionAlgo>(const Common&)> with;
};

const std::vector<AlgoKind>& algoKinds()
{
  static const Curve curve{{1, 1.0}, {2, 1.0}, {3, 1.0}, {4, 1.0}, {5, 1.0}};
  static const std::vector<AlgoKind> kinds{
      {"twap",
       [](uint64_t first)
       { return std::make_unique<TWAPExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 5, 5, 1,
                                               first, 0.0); },
       [](const Common& c)
       { return std::make_unique<TWAPExecutor>(c.target, Side::Buy, 1, c.type, c.price, 5, 5, 1, 1,
                                               c.lot); }},
      {"vwap",
       [](uint64_t first)
       { return std::make_unique<VWAPExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, curve,
                                               first, 0.0); },
       [](const Common& c)
       { return std::make_unique<VWAPExecutor>(c.target, Side::Buy, 1, c.type, c.price, curve, 1,
                                               c.lot); }},
      {"iceberg",
       [](uint64_t first)
       { return std::make_unique<IcebergExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 2.0,
                                                  first, 0.0); },
       [](const Common& c)
       { return std::make_unique<IcebergExecutor>(c.target, Side::Buy, 1, c.type, c.price, 2.0, 1,
                                                  c.lot); }},
      {"pov",
       [](uint64_t first)
       { return std::make_unique<POVExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 0.5, 0.0,
                                              first, 0.0); },
       [](const Common& c)
       { return std::make_unique<POVExecutor>(c.target, Side::Buy, 1, c.type, c.price, 0.5, 0.0, 1,
                                              c.lot); }},
  };
  return kinds;
}

// The ids of the children of a whole run.
std::vector<uint64_t> childIds(ExecutionAlgo& algo)
{
  std::vector<uint64_t> ids;
  for (int64_t now = 1; now <= 8; ++now)
  {
    algo.observeVolume(4.0);
    algo.step(now);
    for (const auto& child : algo.pending())
    {
      EXPECT_NEAR(child.qty, 2.0, 1e-9);
      ids.push_back(child.order_id);
      algo.reportFill(child.qty);
    }
    algo.clearPending();
  }
  EXPECT_TRUE(algo.isDone());
  return ids;
}

// An algo of the caller's own: one unit a step.
class OneByOne final : public ExecutionAlgo
{
 public:
  using ExecutionAlgo::ExecutionAlgo;
  void step(int64_t now_ns) override { submit(1.0, now_ns, _type, _limit_price); }
  using ExecutionAlgo::submit;
};

// `Own` is what the constructor takes between the price and the first order id.
template <typename Algo, typename... Own>
void expectIdAndLotAreRequired(const char* name)
{
  SCOPED_TRACE(name);
  EXPECT_FALSE((std::is_constructible_v<Algo, double, Side, uint32_t, OrderType, double, Own...>));
  EXPECT_FALSE((std::is_constructible_v<Algo, double, Side, uint32_t, OrderType, double, Own...,
                                        uint64_t>));
  EXPECT_TRUE((std::is_constructible_v<Algo, double, Side, uint32_t, OrderType, double, Own...,
                                       uint64_t, double>));
}

// Slices at 1, 2, 3 and so on.
TWAPExecutor twap(double target, uint32_t count, double lot = 0.0, uint64_t firstOrderId = 1)
{
  return TWAPExecutor(target, Side::Buy, 1, OrderType::Market, 0.0, count, count, 1, firstOrderId,
                      lot);
}

VWAPExecutor vwap(double target, Curve curve, double lot = 0.0, uint64_t firstOrderId = 1)
{
  return VWAPExecutor(target, Side::Buy, 1, OrderType::Market, 0.0, std::move(curve), firstOrderId,
                      lot);
}

IcebergExecutor iceberg(double target, double visible, double lot = 0.0)
{
  return IcebergExecutor(target, Side::Buy, 1, OrderType::Market, 0.0, visible, 1, lot);
}

POVExecutor pov(double target, double rate, double minSlice, double lot = 0.0)
{
  return POVExecutor(target, Side::Buy, 1, OrderType::Market, 0.0, rate, minSlice, 1, lot);
}

using Sizes = std::vector<double>;

// What one step sends.
Sizes sent(ExecutionAlgo& algo, int64_t now)
{
  algo.clearPending();
  algo.step(now);
  Sizes out;
  for (const auto& child : algo.pending())
  {
    EXPECT_EQ(child.timestamp_ns, now);
    out.push_back(child.qty);
  }
  return out;
}

Sizes sentAfterVolume(ExecutionAlgo& algo, double volume)
{
  algo.observeVolume(volume);
  return sent(algo, 1);
}

enum class Fills
{
  Reported,
  NotReported,
};

// What the algos of algoKinds() send in the steps from `first` to 8.
Sizes sentFrom(ExecutionAlgo& algo, int64_t first, Fills fills)
{
  Sizes out;
  for (int64_t now = first; now <= 8; ++now)
  {
    algo.observeVolume(4.0);
    for (const double qty : sent(algo, now))
    {
      out.push_back(qty);
      if (fills == Fills::Reported)
      {
        algo.reportFill(qty);
      }
    }
  }
  return out;
}

void expectAllSent(const ExecutionAlgo& algo, double submitted, double left = 0.0)
{
  EXPECT_TRUE(algo.isDone());
  EXPECT_EQ(algo.submittedQty(), submitted);
  EXPECT_EQ(algo.remainingQty(), left);
}

// The error is about the input called `name`.
void expectRefused(const std::string& name, const std::function<void()>& call)
{
  try
  {
    call();
    ADD_FAILURE() << "accepted, but " << name << " is bad";
  }
  catch (const std::invalid_argument& e)
  {
    EXPECT_EQ(std::string(e.what()).rfind(name, 0), 0u) << e.what();
  }
}
}  // namespace

TEST(TWAPExecutor, WithoutAStartTimeBeginsAtTheFirstStep)
{
  for (const int64_t first : {int64_t{1}, kInterval + 7, kNow})
  {
    expectOneSlicePerIntervalFrom(first);
    expectLateStepsKeepTheScheduleFrom(first);
  }
}

TEST(TWAPExecutor, WithoutAStartTimeTheFirstStepMayBeZero)
{
  expectOneSlicePerIntervalFrom(0);
  expectLateStepsKeepTheScheduleFrom(0);
}

TEST(TWAPExecutor, StartTimeIsKept)
{
  auto ex = hourly(kNow);
  EXPECT_EQ(slices(ex, {0, kNow - 1, kNow + kMinute, kNow + kInterval - 1, kNow + kInterval,
                        kNow + 11 * kInterval}),
            (Counts{0, 0, 1, 0, 1, 10}));
  EXPECT_TRUE(ex.isDone());
}

TEST(TWAPExecutor, StartTimeInThePastCatchesUp)
{
  auto late = hourly(kNow - 3 * kInterval);
  EXPECT_EQ(slices(late, {kNow, kNow + kInterval - 1, kNow + kInterval}), (Counts{4, 0, 1}));

  auto over = hourly(1);
  EXPECT_EQ(slices(over, {kNow}), Counts{12});
  EXPECT_TRUE(over.isDone());

  auto negative = hourly(-kInterval);
  EXPECT_EQ(slices(negative, {0}), Counts{2});
}

TEST(ExecutionAlgo, ALimitOrderNeedsAPositivePrice)
{
  const auto twap = [](OrderType type, double price)
  { return TWAPExecutor(10.0, Side::Buy, 1, type, price, kMinute, 2, kNow, 1, 0.0); };
  EXPECT_THROW(twap(OrderType::Limit, 0.0), std::invalid_argument);
  EXPECT_THROW(twap(OrderType::Limit, -1.0), std::invalid_argument);
  EXPECT_NO_THROW(twap(OrderType::Limit, 1.0));
  EXPECT_NO_THROW(twap(OrderType::Market, 0.0));
}

TEST(VWAPExecutor, ABarWithoutVolumeIsPassedOver)
{
  VWAPExecutor ex(10.0, Side::Buy, 1, OrderType::Market, 0.0,
                  {{kNow, 1.0}, {kNow + kMinute, 0.0}, {kNow + 2 * kMinute, 3.0}}, 1, 0.0);
  ex.step(kNow + 2 * kMinute);
  ASSERT_EQ(ex.pending().size(), 2u);
  EXPECT_DOUBLE_EQ(ex.pending()[0].qty, 2.5);
  EXPECT_DOUBLE_EQ(ex.pending()[1].qty, 7.5);
  EXPECT_TRUE(ex.isDone());
}

TEST(ExecutionAlgos, TheFirstOrderIdAndTheLotAreAlwaysNamed)
{
  expectIdAndLotAreRequired<TWAPExecutor, int64_t, uint32_t, int64_t>("twap");
  expectIdAndLotAreRequired<VWAPExecutor, Curve>("vwap");
  expectIdAndLotAreRequired<IcebergExecutor, double>("iceberg");
  expectIdAndLotAreRequired<POVExecutor, double, double>("pov");
  expectIdAndLotAreRequired<OneByOne>("an algo of the caller's own");
}

TEST(ExecutionAlgos, ChildrenAreNumberedFromTheFirstOrderId)
{
  for (const auto& kind : algoKinds())
  {
    for (const uint64_t first : {uint64_t{1}, uint64_t{2}, uint64_t{1'000'001}, uint64_t{1} << 63})
    {
      SCOPED_TRACE(std::string(kind.name) + " from " + std::to_string(first));
      EXPECT_EQ(childIds(*kind.from(first)),
                (std::vector<uint64_t>{first, first + 1, first + 2, first + 3, first + 4}));
    }
  }
}

TEST(ExecutionAlgos, ChildrenOfOneStepAreNumberedInOrder)
{
  TWAPExecutor ex(10.0, Side::Buy, 1, OrderType::Market, 0.0, 5, 5, 1, /*first_order_id=*/100, 0.0);
  ex.step(3);
  ex.step(50);
  ASSERT_EQ(ex.pending().size(), 5u);
  for (size_t i = 0; i < 5; ++i)
  {
    EXPECT_EQ(ex.pending()[i].order_id, 100 + i);
  }
}

TEST(ExecutionAlgos, AChildSentAgainTakesANewId)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.from(100);
    std::vector<uint64_t> ids;
    for (int64_t now = 1; now <= 3; ++now)
    {
      algo->observeVolume(4.0);
      algo->step(now);
      for (const auto& child : algo->pending())
      {
        ids.push_back(child.order_id);
        algo->reportUnfilled(child.qty);
      }
      algo->clearPending();
    }
    EXPECT_EQ(ids, (std::vector<uint64_t>{100, 101, 102}));
    EXPECT_EQ(algo->submittedQty(), 0.0);
  }
}

TEST(ExecutionAlgos, AFirstOrderIdOfZeroIsRefused)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    EXPECT_THROW(kind.from(0), std::invalid_argument);
  }
}

TEST(ExecutionAlgos, AnAlgoOfYourOwnIsNumberedLikeTheOthers)
{
  OneByOne fromSeven(3.0, Side::Buy, 1, OrderType::Market, 0.0, 7, 0.0);
  fromSeven.step(1);
  fromSeven.step(2);
  ASSERT_EQ(fromSeven.pending().size(), 2u);
  EXPECT_EQ(fromSeven.pending()[0].order_id, 7u);
  EXPECT_EQ(fromSeven.pending()[1].order_id, 8u);
}

TEST(ExecutionAlgos, AChildOfYourOwnGoesOutAsYouAskForIt)
{
  OneByOne algo(10.0, Side::Sell, 7, OrderType::Market, 0.0, 1, 0.0);
  algo.step(1);
  const ChildOrder& child = algo.submit(2.5, 5, OrderType::Limit, 99.5);
  EXPECT_EQ(child.order_id, 2u);
  EXPECT_EQ(child.qty, 2.5);
  EXPECT_EQ(child.timestamp_ns, 5);
  EXPECT_EQ(child.type, OrderType::Limit);
  EXPECT_EQ(child.price, 99.5);

  for (const double bad : {kNan, kInf, -1.0, 1e300})
  {
    SCOPED_TRACE(bad);
    expectRefused("child qty", [&]
                  { algo.submit(bad, 6, OrderType::Market, 0.0); });
  }
  algo.submit(9e10, 6, OrderType::Market, 0.0);
  expectRefused("submitted qty", [&]
                { algo.submit(9e10, 6, OrderType::Market, 0.0); });
  EXPECT_EQ(algo.pending().size(), 3u);
}

TEST(ExecutionAlgos, AChildHasTheSideSymbolTypeAndPriceOfTheAlgo)
{
  const Side side = Side::Sell;
  const OrderType type = OrderType::Limit;
  std::vector<std::unique_ptr<ExecutionAlgo>> algos;
  algos.push_back(std::make_unique<TWAPExecutor>(10.0, side, 7, type, 99.5, 5, 5, 1, 1, 0.0));
  algos.push_back(std::make_unique<VWAPExecutor>(10.0, side, 7, type, 99.5, Curve{{1, 1.0}}, 1, 0.0));
  algos.push_back(std::make_unique<IcebergExecutor>(10.0, side, 7, type, 99.5, 2.0, 1, 0.0));
  algos.push_back(std::make_unique<POVExecutor>(10.0, side, 7, type, 99.5, 0.5, 0.0, 1, 0.0));
  for (const auto& algo : algos)
  {
    algo->observeVolume(4.0);
    algo->step(1);
    ASSERT_EQ(algo->pending().size(), 1u);
    const ChildOrder& child = algo->pending()[0];
    EXPECT_EQ(child.side, side);
    EXPECT_EQ(child.symbol, 7u);
    EXPECT_EQ(child.type, type);
    EXPECT_EQ(child.price, 99.5);
  }
}

TEST(ExecutionAlgos, AShapeThatMakesNoSenseIsRefused)
{
  const auto make = [](int64_t duration, uint32_t count)
  { return TWAPExecutor(10.0, Side::Buy, 1, OrderType::Market, 0.0, duration, count, 1, 1, 0.0); };
  EXPECT_THROW(make(5, 0), std::invalid_argument);
  EXPECT_THROW(make(0, 5), std::invalid_argument);
  EXPECT_THROW(make(-5, 5), std::invalid_argument);
  EXPECT_THROW(vwap(10.0, {}), std::invalid_argument);
  EXPECT_THROW(iceberg(10.0, 0.0), std::invalid_argument);
  EXPECT_THROW(iceberg(10.0, 10.5), std::invalid_argument);
  EXPECT_THROW(pov(10.0, 0.0, 0.0), std::invalid_argument);
  EXPECT_THROW(pov(10.0, 1.001, 0.0), std::invalid_argument);
  EXPECT_NO_THROW(pov(10.0, 1.0, 0.0));
}

TEST(TWAPExecutor, TheIntervalIsRoundedDown)
{
  TWAPExecutor ex(3.0, Side::Buy, 1, OrderType::Market, 0.0, 11, 3, 1, 1, 0.0);
  EXPECT_EQ(ex.sliceIntervalNs(), 3);
  Counts counts;
  for (int64_t now = 1; now <= 8; ++now)
  {
    counts.push_back(sent(ex, now).size());
  }
  EXPECT_EQ(counts, (Counts{1, 0, 0, 1, 0, 0, 1, 0}));
}

TEST(TWAPExecutor, SlicesAreWholeLotsAndAddUpToTheTarget)
{
  auto ex = twap(10.0, 12, kLot);
  EXPECT_DOUBLE_EQ(ex.sliceSize(), 10.0 / 12.0);
  for (int64_t now = 1; now <= 12; ++now)
  {
    EXPECT_FALSE(ex.isDone());
    EXPECT_EQ(sent(ex, now), Sizes{now % 3 == 0 ? 0.834 : 0.833}) << now;
  }
  expectAllSent(ex, 10.0);
  EXPECT_EQ(sent(ex, 100), Sizes{});
}

TEST(TWAPExecutor, ALotFinerThanTheEngineCountsIsTheUnitOfTheEngine)
{
  for (const double lot : {0.0, 1e-8, 1e-9, 1e-300})
  {
    SCOPED_TRACE(lot);
    auto ex = twap(1.0, 3, lot);
    EXPECT_EQ(sent(ex, 3), (Sizes{0.33333333, 0.33333333, 0.33333334}));
    expectAllSent(ex, 1.0);
  }
}

TEST(TWAPExecutor, WithMoreSlicesThanLotsALotGoesOutWhenItIsDue)
{
  auto ex = twap(0.005, 12, kLot);
  std::vector<int64_t> times;
  for (int64_t now = 1; now <= 12; ++now)
  {
    for (const double qty : sent(ex, now))
    {
      EXPECT_EQ(qty, 0.001);
      times.push_back(now);
    }
  }
  EXPECT_EQ(times, (std::vector<int64_t>{3, 5, 8, 10, 12}));
  expectAllSent(ex, 0.005);
}

TEST(TWAPExecutor, AlwaysComesToAnEnd)
{
  for (const double target : {1e6, 1e9})
  {
    for (uint32_t count = 1; count <= 99; ++count)
    {
      auto ex = twap(target, count);
      size_t children = 0;
      for (int64_t now = 1; now <= count; ++now)
      {
        ASSERT_FALSE(ex.isDone()) << target << " in " << count;
        for (const double qty : sent(ex, now))
        {
          ex.reportFill(qty);
          ++children;
        }
      }
      ASSERT_TRUE(ex.isDone()) << target << " in " << count;
      ASSERT_EQ(ex.submittedQty(), target) << count;
      ASSERT_EQ(ex.filledQty(), target) << count;
      ASSERT_EQ(children, count) << target;
    }
  }
}

TEST(VWAPExecutor, SlicesFollowAnUnevenCurveInWholeLots)
{
  // 1, 3, 3.5 and 7 of 7. In a lot of its own the third slice would be 0.714.
  const Curve curve{{1, 1.0}, {2, 2.0}, {3, 0.5}, {4, 3.5}};
  const std::vector<std::pair<double, Sizes>> cases{
      {kLot, {1.428, 2.857, 0.715, 5.0}},
      {0.0, {1.42857143, 2.85714286, 0.71428571, 5.0}},
  };
  for (const auto& [lot, sizes] : cases)
  {
    SCOPED_TRACE(lot);
    auto ex = vwap(10.0, curve, lot);
    for (size_t i = 0; i < sizes.size(); ++i)
    {
      EXPECT_FALSE(ex.isDone());
      EXPECT_EQ(sent(ex, curve[i].first), Sizes{sizes[i]});
    }
    expectAllSent(ex, 10.0);
  }
}

TEST(IcebergExecutor, TheVisibleQuantityIsRoundedDownToALot)
{
  auto ex = iceberg(1.0, 0.3339, kLot);
  for (const double size : {0.333, 0.333, 0.333, 0.001})
  {
    EXPECT_FALSE(ex.isDone());
    EXPECT_EQ(sent(ex, 1), Sizes{size});
    EXPECT_EQ(sent(ex, 1), Sizes{});
    ex.reportFill(size);
  }
  expectAllSent(ex, 1.0);
  EXPECT_EQ(sent(ex, 1), Sizes{});
}

TEST(IcebergExecutor, GoesOnWhenLessThanALotIsUnfilled)
{
  auto ex = iceberg(1.0, 0.5, kLot);
  EXPECT_EQ(sent(ex, 1), Sizes{0.5});
  ex.reportFill(0.499);
  EXPECT_EQ(sent(ex, 1), Sizes{});
  ex.reportFill(0.0005);
  EXPECT_EQ(sent(ex, 1), Sizes{0.5});
  expectAllSent(ex, 1.0);
}

TEST(IcebergExecutor, GoesOnWhenTheVenueFillsWholeUnitsOfTheEngine)
{
  auto ex = iceberg(1.0, 1.0 / 3.0);
  for (const double size : {0.33333333, 0.33333333, 0.33333333, 0.00000001})
  {
    const Sizes child = sent(ex, 1);
    EXPECT_EQ(child, Sizes{size});
    ex.reportFill(size);
  }
  expectAllSent(ex, 1.0);
}

// A double does not hold every whole number of 1e-8 above 2^53 of them, about
// 90 million units.
TEST(IcebergExecutor, ALargeChildIsClosedByTheQuantityThatWasSent)
{
  for (const double target : {3e7, 1e9, 1e10, 9e10})
  {
    for (const int parts : {1, 3, 7, 11, 13})
    {
      for (const double lot : {0.0, kLot})
      {
        SCOPED_TRACE(std::to_string(target) + " in " + std::to_string(parts) + " by " +
                     std::to_string(lot));
        auto ex = iceberg(target, target / parts, lot);
        for (int i = 0; i <= parts && !ex.isDone(); ++i)
        {
          const double before = ex.submittedQty();
          const Sizes first = sent(ex, 1);
          ASSERT_EQ(first.size(), 1u);
          ex.reportUnfilled(first[0]);
          ASSERT_EQ(ex.submittedQty(), before);

          ASSERT_EQ(sent(ex, 1), first);
          ex.reportFill(first[0]);
          ASSERT_EQ(ex.filledQty(), ex.submittedQty());
        }
        EXPECT_TRUE(ex.isDone());
        EXPECT_EQ(ex.filledQty(), target);
      }
    }
  }
}

TEST(IcebergExecutor, ALargeQuantityOfWholeLotsStaysOne)
{
  const auto thousandths = [](int64_t n)
  { return static_cast<double>(n) / 1000.0; };
  for (int64_t i = 0; i < 100; ++i)
  {
    SCOPED_TRACE(i);
    // Nine billion and a few lots, cancelled when a third has filled.
    const double all = thousandths(9'000'000'000'000 + i);
    const double part = thousandths(3'000'000'000'000 + 3 * i);
    const double rest = thousandths(6'000'000'000'000 - 2 * i);
    auto ex = iceberg(all, all, kLot);
    ASSERT_EQ(sent(ex, 1).size(), 1u);
    EXPECT_DOUBLE_EQ(ex.submittedQty(), all);
    EXPECT_EQ(ex.remainingQty(), 0.0);
    if (i < 50)
    {
      ex.reportFill(part);
      ex.reportUnfilled(rest);
    }
    else
    {
      ex.reportUnfilled(rest);
      ex.reportFill(part);
    }

    const Sizes second = sent(ex, 1);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_DOUBLE_EQ(second[0], rest);
    ex.reportFill(second[0]);
    EXPECT_DOUBLE_EQ(ex.filledQty(), all);
    EXPECT_EQ(ex.remainingQty(), 0.0);
  }
}

TEST(IcebergExecutor, ALargeChildFilledInPartIsFollowedByTheNext)
{
  auto ex = iceberg(1e8, 1e8);
  EXPECT_EQ(sent(ex, 1), Sizes{1e8});
  // Together 100 million, but neither is exact as a double.
  ex.reportUnfilled(80000000.00000099);
  ex.reportFill(19999999.99999901);
  const Sizes next = sent(ex, 1);
  ASSERT_EQ(next.size(), 1u);
  EXPECT_NEAR(next[0], 80000000.00000099, 1e-7);
}

// 30 million units are 3e15 of 1e-8, where a double may be off by one of them.
TEST(IcebergExecutor, AReportWithinTheErrorOfADoubleIsAboutTheWholeChild)
{
  const auto child = []
  {
    auto ex = iceberg(3e7, 3e7);
    EXPECT_EQ(sent(ex, 1), Sizes{3e7});
    return ex;
  };
  for (const double whole : {29999999.99999999, 3e7, 30000000.00000001})
  {
    SCOPED_TRACE(std::to_string(whole));
    auto filled = child();
    filled.reportFill(whole);
    EXPECT_EQ(filled.filledQty(), 3e7);
    auto unfilled = child();
    unfilled.reportUnfilled(whole);
    EXPECT_EQ(unfilled.submittedQty(), 0.0);
  }

  auto filled = child();
  filled.reportFill(29999999.99999998);
  EXPECT_EQ(filled.filledQty(), 29999999.99999998);
  auto unfilled = child();
  unfilled.reportUnfilled(29999999.99999998);
  EXPECT_EQ(unfilled.submittedQty(), 0.00000002);
  expectRefused("unfilled qty", []
                { iceberg(3e7, 3e7).reportUnfilled(0.00000002); });
  auto whole = child();
  expectRefused("unfilled qty", [&]
                { whole.reportUnfilled(30000000.00000002); });
}

TEST(ExecutionAlgos, AWholeLotIsRecognizedWithinTheErrorOfADouble)
{
  struct Case
  {
    double target;
    double size;
    double left;
  };
  for (const auto& [target, size, left] : {Case{30000000.99999999, 30000001.0, 0.0},
                                           Case{30000001.00000001, 30000001.0, 0.0},
                                           Case{30000000.99999998, 30000000.0, 0.99999998},
                                           Case{30000001.00000002, 30000001.0, 0.00000002}})
  {
    SCOPED_TRACE(std::to_string(target));
    auto ex = twap(target, 1, 1.0);
    EXPECT_EQ(sent(ex, 1), Sizes{size});
    expectAllSent(ex, size, left);
  }
}

TEST(VWAPExecutor, ALargeLastSliceIsOneChild)
{
  for (int64_t i = 0; i < 100; ++i)
  {
    auto ex = vwap(static_cast<double>(9'000'000'000'000 + i) / 1000.0, {{1, 1.0}}, kLot);
    EXPECT_EQ(sent(ex, 1).size(), 1u) << i;
    EXPECT_TRUE(ex.isDone()) << i;
  }
}

TEST(TWAPExecutor, EveryLargeSliceMayBeReportedUnfilled)
{
  auto ex = twap(1e9, 9);
  const Sizes slices = sent(ex, 9);
  ASSERT_EQ(slices.size(), 9u);
  for (const double qty : slices)
  {
    EXPECT_NO_THROW(ex.reportUnfilled(qty));
  }
  EXPECT_EQ(ex.submittedQty(), 0.0);
  EXPECT_EQ(sent(ex, 10), Sizes{1e9});
}

TEST(POVExecutor, SlicesAreWholeLotsOfTheShare)
{
  const std::vector<std::pair<double, Sizes>> cases{
      {kLot, {1.234, 1.235, 0.0, 0.001, 7.53}},
      {0.0, {1.2345, 1.2345, 0.0005, 0.0005, 7.53}},
  };
  for (const auto& [lot, sizes] : cases)
  {
    SCOPED_TRACE(lot);
    auto ex = pov(10.0, 0.1, 0.0, lot);
    size_t i = 0;
    // A tenth of it: 1.2345, 2.469, 2.4695, 2.47 and more than the target.
    for (const double volume : {12.345, 12.345, 0.005, 0.005, 100.0})
    {
      EXPECT_FALSE(ex.isDone());
      EXPECT_EQ(sentAfterVolume(ex, volume), sizes[i] > 0.0 ? Sizes{sizes[i]} : Sizes{}) << volume;
      ++i;
    }
    expectAllSent(ex, 10.0);
    EXPECT_EQ(sentAfterVolume(ex, 100.0), Sizes{});
  }
}

TEST(POVExecutor, TheSmallestSliceIsComparedWithWholeLots)
{
  auto ex = pov(1.0, 0.1, 0.005, kLot);
  EXPECT_EQ(sentAfterVolume(ex, 0.049), Sizes{});
  EXPECT_EQ(sentAfterVolume(ex, 0.001), Sizes{0.005});

  auto between = pov(1.0, 0.1, 0.0055, kLot);
  EXPECT_EQ(sentAfterVolume(between, 0.055), Sizes{});
  EXPECT_EQ(sentAfterVolume(between, 0.004), Sizes{});
  EXPECT_EQ(sentAfterVolume(between, 0.001), Sizes{0.006});
}

TEST(POVExecutor, ALastSliceBelowTheSmallestGoesOutOnceThePlanIsPastTheTarget)
{
  auto ex = pov(1.0, 0.5, 0.3, 0.1);
  EXPECT_EQ(sentAfterVolume(ex, 1.6), Sizes{0.8});
  EXPECT_EQ(sentAfterVolume(ex, 0.4), Sizes{});  // 1.0, the target itself
  EXPECT_EQ(sentAfterVolume(ex, 0.1), Sizes{});  // 1.05
  EXPECT_FALSE(ex.isDone());
  EXPECT_EQ(sentAfterVolume(ex, 0.1), Sizes{0.2});  // 1.1
  expectAllSent(ex, 1.0);
}

TEST(ExecutionAlgos, ATargetThatIsNotWholeLotsIsRoundedDown)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const std::string name = kind.name;
    const auto algo = kind.with({.target = 10.0057, .lot = kLot});
    const Sizes sizes = name == "twap" || name == "vwap"
                            ? Sizes{2.001, 2.001, 2.001, 2.001, 2.001}
                            : Sizes{2.0, 2.0, 2.0, 2.0, 2.0, 0.005};
    EXPECT_EQ(sentFrom(*algo, 1, Fills::Reported), sizes);
    expectAllSent(*algo, 10.005, 0.0007);
    EXPECT_EQ(algo->targetQty(), 10.0057);
  }
}

TEST(ExecutionAlgos, WhatIsLessThanALotDoesNotMoveTheSlices)
{
  for (const double target : {1.0, 1.0009})
  {
    SCOPED_TRACE(target);
    auto byTime = twap(target, 3, kLot);
    EXPECT_EQ(sent(byTime, 3), (Sizes{0.333, 0.333, 0.334}));
    auto byCurve = vwap(target, {{1, 1.0}, {2, 1.0}, {3, 1.0}}, kLot);
    EXPECT_EQ(sent(byCurve, 3), (Sizes{0.333, 0.333, 0.334}));
  }
}

TEST(ExecutionAlgos, AfterAFillThatIsNotWholeLotsChildrenStillAre)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.target = 10.0009, .lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportUnfilled(2.0);
    algo->reportFill(1.9995);
    EXPECT_EQ(sentFrom(*algo, 2, Fills::Reported), (Sizes{2.0, 2.0, 2.0, 2.0}));
    EXPECT_TRUE(algo->isDone());
    EXPECT_EQ(algo->filledQty(), 9.9995);
    EXPECT_EQ(algo->remainingQty(), 0.0014);
  }

  auto last = iceberg(1.0009, 1.0009, kLot);
  EXPECT_EQ(sent(last, 1), Sizes{1.0});
  last.reportUnfilled(1.0);
  last.reportFill(0.4995);
  EXPECT_EQ(sent(last, 1), Sizes{0.5});
}

TEST(ExecutionAlgos, ADoubleJustBelowAWholeLotIsOne)
{
  const double almost29 = 0.29 * 100;
  ASSERT_LT(almost29, 29.0);

  auto byTime = twap(almost29, 1, 1.0);
  EXPECT_EQ(sent(byTime, 1), Sizes{29.0});
  expectAllSent(byTime, 29.0);

  auto byFill = iceberg(58.0, almost29, 1.0);
  EXPECT_EQ(sent(byFill, 1), Sizes{29.0});
  byFill.reportFill(almost29);
  EXPECT_EQ(byFill.filledQty(), 29.0);
  EXPECT_EQ(sent(byFill, 1), Sizes{29.0});
  byFill.reportUnfilled(almost29);
  EXPECT_EQ(byFill.submittedQty(), 29.0);

  auto byVolume = pov(58.0, 1.0, 29.0, 1.0);
  EXPECT_EQ(sentAfterVolume(byVolume, almost29), Sizes{29.0});
}

TEST(ExecutionAlgos, ALateStepSendsEachSliceAsItsOwnOrder)
{
  const auto ids = [](const ExecutionAlgo& algo)
  {
    std::vector<uint64_t> out;
    for (const auto& child : algo.pending())
    {
      out.push_back(child.order_id);
    }
    return out;
  };

  // Lots are due at 3, 5, 8, 10 and 12. The slices without one take no id.
  auto byTime = twap(0.005, 12, kLot, 100);
  EXPECT_EQ(sent(byTime, 4), Sizes{0.001});
  EXPECT_EQ(ids(byTime), std::vector<uint64_t>{100});
  EXPECT_EQ(sent(byTime, 9), (Sizes{0.001, 0.001}));
  EXPECT_EQ(ids(byTime), (std::vector<uint64_t>{101, 102}));
  EXPECT_EQ(sent(byTime, 50), (Sizes{0.001, 0.001}));
  EXPECT_EQ(ids(byTime), (std::vector<uint64_t>{103, 104}));

  auto byCurve = vwap(10.0, {{1, 1.0}, {2, 2.0}, {3, 0.5}, {4, 3.5}}, kLot, 100);
  EXPECT_EQ(sent(byCurve, 3), (Sizes{1.428, 2.857, 0.715}));
  EXPECT_EQ(ids(byCurve), (std::vector<uint64_t>{100, 101, 102}));
  EXPECT_EQ(sent(byCurve, 50), Sizes{5.0});
  EXPECT_EQ(ids(byCurve), std::vector<uint64_t>{103});
}

TEST(TWAPExecutor, WhatIsReportedUnfilledGoesWithTheNextSlice)
{
  auto ex = twap(10.0, 5, kLot);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  ex.reportUnfilled(2.0);
  EXPECT_EQ(ex.submittedQty(), 0.0);
  EXPECT_EQ(ex.remainingQty(), 10.0);
  EXPECT_EQ(sent(ex, 1), Sizes{});
  EXPECT_EQ(sent(ex, 2), Sizes{4.0});

  // Filled in part. Of the two slices due next the first takes the rest.
  ex.reportFill(1.25);
  ex.reportUnfilled(2.75);
  EXPECT_EQ(ex.submittedQty(), 1.25);
  EXPECT_EQ(sent(ex, 4), (Sizes{4.75, 2.0}));

  // After the last slice there is no other to wait for.
  EXPECT_EQ(sent(ex, 5), Sizes{2.0});
  expectAllSent(ex, 10.0);
  ex.reportUnfilled(0.5);
  EXPECT_FALSE(ex.isDone());
  EXPECT_EQ(sent(ex, 5), Sizes{0.5});
  expectAllSent(ex, 10.0);
}

TEST(VWAPExecutor, WhatIsReportedUnfilledGoesWithTheNextSlice)
{
  auto ex = vwap(10.0, {{1, 1.0}, {2, 3.0}, {3, 0.0}, {4, 6.0}, {9, 0.0}}, kLot);
  EXPECT_EQ(sent(ex, 1), Sizes{1.0});
  ex.reportUnfilled(1.0);
  EXPECT_EQ(ex.submittedQty(), 0.0);
  EXPECT_EQ(sent(ex, 1), Sizes{});
  EXPECT_EQ(sent(ex, 2), Sizes{4.0});

  // Filled in part. A bar without volume has no slice.
  ex.reportFill(1.25);
  ex.reportUnfilled(2.75);
  EXPECT_EQ(sent(ex, 3), Sizes{});
  EXPECT_EQ(sent(ex, 4), Sizes{8.75});

  // After the last slice there is no other to wait for.
  expectAllSent(ex, 10.0);
  ex.reportUnfilled(0.5);
  EXPECT_FALSE(ex.isDone());
  EXPECT_EQ(sent(ex, 5), Sizes{0.5});
  expectAllSent(ex, 10.0);
}

TEST(IcebergExecutor, WhatIsReportedUnfilledGoesWithTheNextStep)
{
  auto ex = iceberg(5.0, 2.0, kLot);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  ex.reportUnfilled(2.0);
  EXPECT_EQ(ex.submittedQty(), 0.0);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});

  // The next child is a whole visible quantity again, not the rest of this one.
  ex.reportFill(0.75);
  EXPECT_EQ(sent(ex, 1), Sizes{});
  ex.reportUnfilled(1.25);
  EXPECT_EQ(ex.submittedQty(), 0.75);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  ex.reportFill(2.0);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  ex.reportFill(2.0);

  EXPECT_EQ(sent(ex, 1), Sizes{0.25});
  expectAllSent(ex, 5.0);
  ex.reportUnfilled(0.25);
  EXPECT_FALSE(ex.isDone());
  EXPECT_EQ(sent(ex, 1), Sizes{0.25});
  expectAllSent(ex, 5.0);
}

TEST(POVExecutor, WhatIsReportedUnfilledGoesWithTheNextStep)
{
  auto ex = pov(10.0, 0.5, 0.0, kLot);
  EXPECT_EQ(sentAfterVolume(ex, 4.0), Sizes{2.0});
  ex.reportUnfilled(2.0);
  EXPECT_EQ(ex.submittedQty(), 0.0);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  EXPECT_EQ(sent(ex, 1), Sizes{});

  ex.reportFill(0.75);
  ex.reportUnfilled(1.25);
  EXPECT_EQ(ex.submittedQty(), 0.75);
  EXPECT_EQ(sentAfterVolume(ex, 1.0), Sizes{1.75});

  EXPECT_EQ(sentAfterVolume(ex, 100.0), Sizes{7.5});
  expectAllSent(ex, 10.0);
  ex.reportUnfilled(7.5);
  EXPECT_FALSE(ex.isDone());
  EXPECT_EQ(sent(ex, 1), Sizes{7.5});
  expectAllSent(ex, 10.0);
}

// A fill can still come for a child that was reported as unfilled, when the two
// cross on the way.
TEST(ExecutionAlgos, ALateFillOfTheLastChildLeavesNothingToSend)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    for (int64_t now = 1; now <= 5; ++now)
    {
      algo->observeVolume(4.0);
      EXPECT_EQ(sent(*algo, now), Sizes{2.0});
      if (now < 5)
      {
        algo->reportFill(2.0);
      }
    }
    algo->reportUnfilled(2.0);
    EXPECT_FALSE(algo->isDone());
    algo->reportFill(2.0);
    EXPECT_NO_THROW(algo->reportUnfilled(0.0));
    EXPECT_TRUE(algo->isDone());
    EXPECT_EQ(algo->submittedQty(), 10.0);
    EXPECT_EQ(algo->filledQty(), 10.0);
    EXPECT_EQ(algo->remainingQty(), 0.0);
    EXPECT_EQ(sentFrom(*algo, 6, Fills::Reported), Sizes{});
  }
}

TEST(ExecutionAlgos, ALateFillIsNotSentAgain)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportUnfilled(2.0);
    algo->reportFill(2.0);
    EXPECT_EQ(algo->remainingQty(), 8.0);
    EXPECT_EQ(sentFrom(*algo, 2, Fills::Reported), (Sizes{2.0, 2.0, 2.0, 2.0}));
    EXPECT_TRUE(algo->isDone());
    EXPECT_EQ(algo->filledQty(), 10.0);
  }
}

TEST(ExecutionAlgos, ChildrenAfterALateFillCountOnTopOfIt)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportUnfilled(2.0);
    algo->reportFill(2.0);
    // Nothing else has filled: an iceberg waits for its second child.
    const Sizes rest = std::string(kind.name) == "iceberg" ? Sizes{2.0} : Sizes{2.0, 2.0, 2.0, 2.0};
    EXPECT_EQ(sentFrom(*algo, 2, Fills::NotReported), rest);
  }
}

TEST(ExecutionAlgos, AChildAfterALateFillMayBeReportedUnfilled)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportUnfilled(2.0);
    algo->reportFill(2.0);
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 2), Sizes{2.0});
    EXPECT_NO_THROW(algo->reportUnfilled(2.0));
    EXPECT_EQ(algo->remainingQty(), 8.0);
  }
}

// Ten in five children. The first is reported unfilled, sent again, and fills
// after all while the second is open.
TEST(ExecutionAlgos, ALateFillWithAnotherChildOpenIsNotSentAgain)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportUnfilled(2.0);
    algo->observeVolume(4.0);
    const Sizes second = sent(*algo, 2);
    const double open = std::accumulate(second.begin(), second.end(), 0.0);
    EXPECT_GE(open, 2.0);

    algo->reportLateFill(1.5);
    EXPECT_EQ(algo->filledQty(), 1.5);
    EXPECT_EQ(algo->submittedQty(), 1.5 + open);
    EXPECT_EQ(algo->remainingQty(), 8.5 - open);
    algo->reportFill(open);

    const Sizes rest = sentFrom(*algo, 3, Fills::Reported);
    EXPECT_EQ(std::accumulate(rest.begin(), rest.end(), 0.0), 8.5 - open);
    EXPECT_EQ(algo->filledQty(), 10.0);
    EXPECT_TRUE(algo->isDone());
  }
}

TEST(ExecutionAlgos, AChildThatIsOpenDuringALateFillMayBeReportedUnfilled)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportUnfilled(2.0);
    algo->observeVolume(4.0);
    const Sizes second = sent(*algo, 2);
    const double open = std::accumulate(second.begin(), second.end(), 0.0);
    algo->reportLateFill(0.5);
    EXPECT_NO_THROW(algo->reportUnfilled(open));
    EXPECT_EQ(algo->submittedQty(), 0.5);

    const Sizes rest = sentFrom(*algo, 3, Fills::Reported);
    EXPECT_EQ(std::accumulate(rest.begin(), rest.end(), 0.0), 9.5);
    EXPECT_TRUE(algo->isDone());
  }
}

TEST(ExecutionAlgos, ALateFillAfterTheWholeTargetIsOutGoesOnTopOfIt)
{
  auto algo = iceberg(4.0, 4.0, kLot);
  EXPECT_EQ(sent(algo, 1), Sizes{4.0});
  algo.reportUnfilled(4.0);
  EXPECT_EQ(sent(algo, 2), Sizes{4.0});
  algo.reportLateFill(1.0);
  EXPECT_EQ(algo.submittedQty(), 5.0);
  EXPECT_EQ(algo.remainingQty(), 0.0);
  EXPECT_TRUE(algo.isDone());

  // Taken off, the second child is sent again without what has filled.
  algo.reportUnfilled(4.0);
  EXPECT_EQ(sent(algo, 3), Sizes{3.0});
}

TEST(ExecutionAlgos, ALateFillIsNoMoreThanWhatWasReportedUnfilled)
{
  auto algo = iceberg(10.0, 2.0, kLot);
  EXPECT_EQ(sent(algo, 1), Sizes{2.0});
  const auto refused = [&](double qty)
  { expectRefused("late fill qty", [&]
                  { algo.reportLateFill(qty); }); };
  refused(0.001);
  algo.reportUnfilled(1.5);
  refused(1.501);
  for (const double bad : {kNan, kInf, -1.0, 1e300})
  {
    SCOPED_TRACE(bad);
    refused(bad);
  }
  EXPECT_EQ(algo.submittedQty(), 0.5);
  EXPECT_EQ(algo.filledQty(), 0.0);

  algo.reportLateFill(0.0);
  algo.reportLateFill(1.0);
  refused(0.501);
  algo.reportLateFill(0.5);
  refused(0.001);
  EXPECT_EQ(algo.submittedQty(), 2.0);
  EXPECT_EQ(algo.filledQty(), 1.5);
}

// A third of these targets is a number a double does not hold: a child comes
// back from the caller a little larger or smaller than the algo counts it.
TEST(ExecutionAlgos, ALargeChildMayFillLate)
{
  for (const double target : {7e10, 8e10})
  {
    SCOPED_TRACE(target);
    auto algo = twap(target, 3);
    const Sizes first = sent(algo, 1);
    ASSERT_EQ(first.size(), 1u);
    algo.reportUnfilled(first[0]);
    EXPECT_NO_THROW(algo.reportLateFill(first[0]));
    for (int64_t now = 2; now <= 3; ++now)
    {
      const Sizes next = sent(algo, now);
      ASSERT_EQ(next.size(), 1u);
      algo.reportFill(next[0]);
    }
    EXPECT_EQ(sent(algo, 4), Sizes{});
    EXPECT_TRUE(algo.isDone());
    EXPECT_EQ(algo.filledQty(), target);
  }
}

TEST(ExecutionAlgos, ALargeChildMayBeRejectedAnyNumberOfTimes)
{
  auto algo = iceberg(9e10, 9e10);
  for (int64_t now = 1; now <= 5; ++now)
  {
    EXPECT_EQ(sent(algo, now), Sizes{9e10});
    algo.reportUnfilled(9e10);
  }
  EXPECT_EQ(sent(algo, 6), Sizes{9e10});
}

TEST(ExecutionAlgos, AChildOfTheCallersOwnAlgoIsWholeLots)
{
  OneByOne algo(10.0, Side::Buy, 1, OrderType::Market, 0.0, 1, 0.3);
  EXPECT_EQ(sent(algo, 1), Sizes{0.9});
  EXPECT_EQ(algo.submittedQty(), 0.9);
  EXPECT_EQ(algo.submit(0.3, 2, OrderType::Market, 0.0).qty, 0.3);
  for (const double small : {0.0, 0.299})
  {
    SCOPED_TRACE(small);
    expectRefused("child qty", [&]
                  { algo.submit(small, 2, OrderType::Market, 0.0); });
  }
  EXPECT_EQ(algo.submittedQty(), 1.2);
}

TEST(TWAPExecutor, AScheduleThatRunsPastTheLastTimeIsNotDueAtOnce)
{
  constexpr int64_t kLast = std::numeric_limits<int64_t>::max();
  TWAPExecutor late(10.0, Side::Buy, 1, OrderType::Market, 0.0, 100, 10, kLast - 25, 1, 0.0);
  EXPECT_EQ(sent(late, kLast - 26), Sizes{});
  EXPECT_EQ(sent(late, kLast), (Sizes{1.0, 1.0, 1.0}));

  TWAPExecutor longAgo(10.0, Side::Buy, 1, OrderType::Market, 0.0, 100, 2, -kLast, 1, 0.0);
  EXPECT_EQ(sent(longAgo, kLast), (Sizes{5.0, 5.0}));
}

TEST(POVExecutor, ALateFillIsNotPartOfTheNextSlice)
{
  auto ex = pov(10.0, 0.5, 0.3, kLot);
  EXPECT_EQ(sentAfterVolume(ex, 4.0), Sizes{2.0});
  ex.reportUnfilled(2.0);
  ex.reportFill(2.0);
  EXPECT_EQ(sentAfterVolume(ex, 0.2), Sizes{});  // 0.1 on top of what has filled
  EXPECT_EQ(sentAfterVolume(ex, 0.4), Sizes{0.3});
}

TEST(IcebergExecutor, ALateFillIsNotPartOfTheLastChild)
{
  auto ex = iceberg(5.0, 2.0, kLot);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  ex.reportFill(2.0);
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  ex.reportUnfilled(2.0);
  ex.reportFill(2.0);
  EXPECT_EQ(sent(ex, 1), Sizes{1.0});
  EXPECT_TRUE(ex.isDone());
}

TEST(ExecutionAlgos, WithMoreFilledThanTheTargetNothingIsLeft)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportFill(10.5);
    EXPECT_EQ(algo->filledQty(), 10.5);
    EXPECT_EQ(algo->remainingQty(), 0.0);
    EXPECT_TRUE(algo->isDone());
    EXPECT_EQ(sentFrom(*algo, 2, Fills::NotReported), Sizes{});
  }
}

TEST(ExecutionAlgos, ABadReportIsRefusedAndChangesNothing)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    const auto algo = kind.with({.lot = kLot});
    algo->observeVolume(4.0);
    EXPECT_EQ(sent(*algo, 1), Sizes{2.0});
    algo->reportFill(0.5);

    const auto expectNothingChanged = [&]
    {
      EXPECT_EQ(algo->submittedQty(), 2.0);
      EXPECT_EQ(algo->filledQty(), 0.5);
      EXPECT_EQ(algo->remainingQty(), 8.0);
      EXPECT_FALSE(algo->isDone());
      EXPECT_EQ(sent(*algo, 1), Sizes{});
    };
    for (const double bad : {kNan, kInf, -kInf, -0.001, 1e300})
    {
      SCOPED_TRACE(bad);
      expectRefused("fill qty", [&]
                    { algo->reportFill(bad); });
      expectRefused("unfilled qty", [&]
                    { algo->reportUnfilled(bad); });
      expectNothingChanged();
    }
    for (const double tooMuch : {1.50000001, 1.501, 2.0})
    {
      SCOPED_TRACE(tooMuch);
      expectRefused("unfilled qty", [&]
                    { algo->reportUnfilled(tooMuch); });
      expectNothingChanged();
    }
    EXPECT_NO_THROW(algo->reportUnfilled(1.5));
    EXPECT_EQ(algo->submittedQty(), 0.5);
  }
}

TEST(ExecutionAlgos, FillsThatDoNotFitTogetherAreRefused)
{
  auto ex = iceberg(10.0, 2.0);
  ex.reportFill(9e10);
  expectRefused("fill qty", [&]
                { ex.reportFill(9e10); });
  EXPECT_EQ(ex.filledQty(), 9e10);

  // 1024 and 1023 below 2^63 make the largest number there is.
  auto largest = iceberg(10.0, 2.0);
  largest.reportFill(0.00001023);
  EXPECT_NO_THROW(largest.reportFill(92233720368.547745));
  expectRefused("fill qty", [&]
                { largest.reportFill(0.00000001); });

  // The lot is 2^20: the next whole one is 2^63.
  auto inLots = iceberg(10.0, 2.0, 0.01048576);
  expectRefused("fill qty", [&]
                { inLots.reportFill(92233720368.547745); });
  EXPECT_EQ(inLots.filledQty(), 0.0);
}

TEST(POVExecutor, WithMoreVolumeThanAQuantityHoldsTheRestGoesOut)
{
  auto ex = pov(10.0, 0.5, 0.0, kLot);
  EXPECT_EQ(sentAfterVolume(ex, 4.0), Sizes{2.0});
  EXPECT_EQ(sentAfterVolume(ex, 1e300), Sizes{8.0});
  expectAllSent(ex, 10.0);
}

TEST(POVExecutor, ABadObservedVolumeIsRefusedAndNotCounted)
{
  auto ex = pov(10.0, 0.5, 0.0);
  ex.observeVolume(4.0);
  for (const double bad : {kNan, kInf, -kInf, -1.0})
  {
    SCOPED_TRACE(bad);
    expectRefused("observed volume", [&]
                  { ex.observeVolume(bad); });
  }
  EXPECT_EQ(sent(ex, 1), Sizes{2.0});
  EXPECT_EQ(sentAfterVolume(ex, 4.0), Sizes{2.0});
}

TEST(ExecutionAlgos, EveryNumberMustBeFinite)
{
  for (const double bad : {kNan, kInf, -kInf})
  {
    SCOPED_TRACE(bad);
    for (const auto& kind : algoKinds())
    {
      SCOPED_TRACE(kind.name);
      expectRefused("target_qty", [&]
                    { kind.with({.target = bad}); });
      expectRefused("lot_size", [&]
                    { kind.with({.lot = bad}); });
      expectRefused("price", [&]
                    { kind.with({.price = bad}); });
      expectRefused("price", [&]
                    { kind.with({.type = OrderType::Limit, .price = bad}); });
    }
    expectRefused("visible_qty", [&]
                  { iceberg(10.0, bad); });
    expectRefused("participation_rate", [&]
                  { pov(10.0, bad, 0.0); });
    expectRefused("min_slice_qty", [&]
                  { pov(10.0, 0.5, bad); });
    expectRefused("volume_curve", [&]
                  { vwap(10.0, {{1, 1.0}, {2, bad}, {3, 1.0}}); });
  }
}

TEST(ExecutionAlgos, ANegativeLotIsRefused)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    expectRefused("lot_size", [&]
                  { kind.with({.lot = -kLot}); });
  }
}

TEST(ExecutionAlgos, LessThanALotIsRefused)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    expectRefused("target_qty", [&]
                  { kind.with({.target = 10.0, .lot = 10.5}); });
  }
  expectRefused("target_qty", []
                { twap(0.0009, 1, kLot); });
  expectRefused("target_qty", []
                { twap(4e-9, 1); });
  expectRefused("visible_qty", []
                { iceberg(1.0, 0.0009, kLot); });
  expectRefused("visible_qty", []
                { iceberg(1.0, 4e-9); });

  auto one = iceberg(kLot, kLot, kLot);
  EXPECT_EQ(sent(one, 1), Sizes{0.001});
  expectAllSent(one, 0.001);
}

// A Quantity holds up to 92233720368.54775807.
TEST(ExecutionAlgos, ATargetThatDoesNotFitIsRefused)
{
  for (const auto& kind : algoKinds())
  {
    for (const double target : {92233720369.0, 1e12, 1e300})
    {
      SCOPED_TRACE(std::string(kind.name) + " of " + std::to_string(target));
      expectRefused("target_qty", [&]
                    { kind.with({.target = target, .lot = kLot}); });
    }
  }
  expectRefused("lot_size", []
                { twap(10.0, 1, 1e300); });
  expectRefused("min_slice_qty", []
                { pov(10.0, 0.5, 1e300); });
  auto largest = twap(92233720368.0, 1, kLot);
  EXPECT_EQ(sent(largest, 1), Sizes{92233720368.0});
  expectAllSent(largest, 92233720368.0);
}

TEST(VWAPExecutor, TheTimesOfTheCurveMustNotDecrease)
{
  expectRefused("volume_curve", []
                { vwap(10.0, {{3, 1.0}, {1, 1.0}, {4, 2.0}}); });
  expectRefused("volume_curve", []
                { vwap(10.0, {{1, 1.0}, {3, 1.0}, {2, 0.0}}); });

  auto same = vwap(10.0, {{-1, 1.0}, {2, 1.0}, {2, 2.0}});
  EXPECT_EQ(sent(same, 1), Sizes{2.5});
  EXPECT_EQ(sent(same, 2), (Sizes{2.5, 5.0}));
  expectAllSent(same, 10.0);
}

TEST(VWAPExecutor, ACurveWithoutAUsableTotalIsRefused)
{
  expectRefused("volume_curve", []
                { vwap(10.0, {{1, 0.0}, {2, 0.0}}); });
  expectRefused("volume_curve", []
                { vwap(10.0, {{1, 1.0}, {2, -0.5}}); });
  expectRefused("volume_curve", []
                { vwap(10.0, {{1, 1e308}, {2, 1e308}}); });
}

// A venue that rejects, fills in part and leaves children open at random. In a
// third of the runs a child reported as unfilled may still fill before anything
// else is sent, and that is an ordinary fill. In another third it may fill at
// any time and is reported as late. If the whole target is out by then, it goes
// on top of the target, and nothing more is sent.
TEST(ExecutionAlgos, RandomRunsSendWholeLotsAndEndAtTheTarget)
{
  std::mt19937_64 rng(20261230);
  const auto upTo = [&](int64_t n)
  { return 1 + static_cast<int64_t>(rng() % static_cast<uint64_t>(n)); };
  const auto qty = [](int64_t raw)
  { return static_cast<double>(raw) / 1e8; };

  for (int run = 0; run < 6000; ++run)
  {
    const int64_t lot = std::vector<int64_t>{1, 1000, 100'000, 5'000'000, 100'000'000}[rng() % 5];
    // Up to a billion units, where a double is off by several of 1e-8.
    const bool large = lot >= 100'000 && rng() % 3 == 0;
    const int64_t goal = upTo(large ? 100'000'000'000'000'000 / lot : 3000) * lot;
    const double target = qty(goal + (large ? lot / 2 : upTo(lot) - 1));
    const int64_t parts = upTo(40);

    Curve curve{{1, 0.7}};
    for (int64_t now = 2; now <= parts; ++now)
    {
      curve.emplace_back(now, 0.7 * static_cast<double>(rng() % 4));
    }
    const size_t kind = rng() % 4;
    std::unique_ptr<ExecutionAlgo> algo;
    switch (kind)
    {
      case 0:
        algo = std::make_unique<TWAPExecutor>(twap(target, static_cast<uint32_t>(parts), qty(lot)));
        break;
      case 1:
        algo = std::make_unique<VWAPExecutor>(vwap(target, curve, qty(lot)));
        break;
      case 2:
        algo = std::make_unique<IcebergExecutor>(
            iceberg(target, qty(upTo(goal / lot) * lot), qty(lot)));
        break;
      default:
        algo = std::make_unique<POVExecutor>(pov(target, 1.0 / static_cast<double>(parts),
                                                 qty((upTo(3) - 1) * lot), qty(lot)));
    }
    SCOPED_TRACE("run " + std::to_string(run) + ", " + algoKinds()[kind].name + " of " +
                 std::to_string(target) + " by " + std::to_string(qty(lot)));

    int64_t filled = 0;
    int64_t unfilled = 0;
    int64_t over = 0;
    std::vector<int64_t> open;
    const auto allOpen = [&]
    { return std::accumulate(open.begin(), open.end(), int64_t{0}); };
    const auto part = [&](int64_t raw)
    { return (upTo(raw / lot + 1) - 1) * lot; };
    const auto fill = [&](int64_t raw)
    {
      const int64_t first = part(raw);
      algo->reportFill(qty(first));
      algo->reportFill(qty(raw - first));
      filled += raw;
    };

    int64_t now = 0;
    while (!algo->isDone() || !open.empty())
    {
      ASSERT_LT(++now, 20'000) << "no end";
      algo->observeVolume(target * 0.3);
      const Sizes sizes = sent(*algo, now);
      for (const double size : sizes)
      {
        const int64_t raw = std::llround(size / qty(lot)) * lot;
        ASSERT_GT(raw, 0);
        ASSERT_EQ(size, qty(raw));
        open.push_back(raw);
      }
      ASSERT_TRUE(sizes.empty() || filled + allOpen() <= goal);

      for (int64_t& raw : open)
      {
        const uint64_t event = rng() % 8;
        if (event == 0)
        {
          continue;
        }
        int64_t done = raw;
        if (event == 1)
        {
          done = 0;
        }
        else if (event == 2)
        {
          done = part(raw);
        }
        const int64_t rest = raw - done;
        raw = 0;
        fill(done);
        algo->reportUnfilled(qty(rest));
        unfilled += rest;

        if (run % 3 == 1 && allOpen() == 0 && rng() % 4 == 0)
        {
          fill(part(rest));
        }
        if (run % 3 == 2 && rng() % 4 == 0)
        {
          const int64_t late = part(unfilled);
          algo->reportLateFill(qty(late));
          unfilled -= late;
          filled += late;
          over += std::max<int64_t>(0, filled + allOpen() - goal - over);
        }
      }
      std::erase(open, 0);
    }
    ASSERT_GE(filled, goal);
    ASSERT_LE(filled, goal + over);
    ASSERT_EQ(algo->filledQty(), qty(filled));
  }
}

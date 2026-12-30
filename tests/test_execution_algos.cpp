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

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx::execution;

namespace
{
constexpr int64_t kMinute = 60'000'000'000;
constexpr int64_t kInterval = 5 * kMinute;
constexpr int64_t kNow = 1'700'000'000'000'000'000;
constexpr double kSlice = 10.0 / 12.0;

// 10 units over an hour in 12 slices, one every five minutes.
TWAPExecutor hourly(int64_t startTimeNs)
{
  return TWAPExecutor(10.0, Side::Buy, 1, OrderType::Market, 0.0, 60 * kMinute, 12, startTimeNs);
}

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
      EXPECT_DOUBLE_EQ(child.qty, kSlice);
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
  EXPECT_DOUBLE_EQ(ex.submittedQty(), kSlice);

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
  EXPECT_NEAR(ex.submittedQty(), 10.0, 1e-9);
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

// Each algo cuts 10 units into five equal children, one a step.
struct AlgoKind
{
  const char* name;
  std::function<std::unique_ptr<ExecutionAlgo>()> byDefault;
  std::function<std::unique_ptr<ExecutionAlgo>(uint64_t)> from;
};

const std::vector<AlgoKind>& algoKinds()
{
  static const std::vector<std::pair<int64_t, double>> curve{
      {1, 1.0}, {2, 1.0}, {3, 1.0}, {4, 1.0}, {5, 1.0}};
  static const std::vector<AlgoKind> kinds{
      {"twap",
       []
       { return std::make_unique<TWAPExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 5, 5, 1); },
       [](uint64_t first)
       { return std::make_unique<TWAPExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 5, 5, 1,
                                               first); }},
      {"vwap",
       []
       { return std::make_unique<VWAPExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, curve); },
       [](uint64_t first)
       { return std::make_unique<VWAPExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, curve,
                                               first); }},
      {"iceberg",
       []
       { return std::make_unique<IcebergExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 2.0); },
       [](uint64_t first)
       { return std::make_unique<IcebergExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 2.0,
                                                  first); }},
      {"pov",
       []
       { return std::make_unique<POVExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 0.5, 0.0); },
       [](uint64_t first)
       { return std::make_unique<POVExecutor>(10.0, Side::Buy, 1, OrderType::Market, 0.0, 0.5, 0.0,
                                              first); }},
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
};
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
  { return TWAPExecutor(10.0, Side::Buy, 1, type, price, kMinute, 2, kNow); };
  EXPECT_THROW(twap(OrderType::Limit, 0.0), std::invalid_argument);
  EXPECT_THROW(twap(OrderType::Limit, -1.0), std::invalid_argument);
  EXPECT_NO_THROW(twap(OrderType::Limit, 1.0));
  EXPECT_NO_THROW(twap(OrderType::Market, 0.0));
}

TEST(VWAPExecutor, ABarWithoutVolumeIsPassedOver)
{
  VWAPExecutor ex(10.0, Side::Buy, 1, OrderType::Market, 0.0,
                  {{kNow, 1.0}, {kNow + kMinute, 0.0}, {kNow + 2 * kMinute, 3.0}});
  ex.step(kNow + 2 * kMinute);
  ASSERT_EQ(ex.pending().size(), 2u);
  EXPECT_DOUBLE_EQ(ex.pending()[0].qty, 2.5);
  EXPECT_DOUBLE_EQ(ex.pending()[1].qty, 7.5);
  EXPECT_TRUE(ex.isDone());
}

TEST(ExecutionAlgos, ChildrenAreNumberedFromOneByDefault)
{
  for (const auto& kind : algoKinds())
  {
    SCOPED_TRACE(kind.name);
    EXPECT_EQ(childIds(*kind.byDefault()), (std::vector<uint64_t>{1, 2, 3, 4, 5}));
  }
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
  TWAPExecutor ex(10.0, Side::Buy, 1, OrderType::Market, 0.0, 5, 5, 1, /*first_order_id=*/100);
  ex.step(3);
  ex.step(50);
  ASSERT_EQ(ex.pending().size(), 5u);
  for (size_t i = 0; i < 5; ++i)
  {
    EXPECT_EQ(ex.pending()[i].order_id, 100 + i);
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
  OneByOne byDefault(3.0, Side::Buy, 1, OrderType::Market, 0.0);
  OneByOne fromSeven(3.0, Side::Buy, 1, OrderType::Market, 0.0, 7);
  for (int64_t now = 1; now <= 2; ++now)
  {
    byDefault.step(now);
    fromSeven.step(now);
  }
  ASSERT_EQ(byDefault.pending().size(), 2u);
  EXPECT_EQ(byDefault.pending()[0].order_id, 1u);
  EXPECT_EQ(byDefault.pending()[1].order_id, 2u);
  EXPECT_EQ(fromSeven.pending()[0].order_id, 7u);
  EXPECT_EQ(fromSeven.pending()[1].order_id, 8u);
}

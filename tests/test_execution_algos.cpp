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

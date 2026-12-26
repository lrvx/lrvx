/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include <gtest/gtest.h>

#include <vector>

#include "lrvx/util/performance/thread_placement.h"

using lrvx::BackoffMode;
using lrvx::performance::placeCurrentThread;
using lrvx::performance::PlacementOutcome;
using lrvx::performance::RtSpinPolicy;
using lrvx::performance::ThreadPlacementRequest;

namespace
{

struct FakeAffinity
{
  bool pinGranted{true};
  bool priorityGranted{true};
  std::vector<int> pins{};
  std::vector<int> priorities{};

  bool pinToCore(int core)
  {
    pins.push_back(core);
    return pinGranted;
  }
  bool setRealTimePriority(int priority)
  {
    priorities.push_back(priority);
    return priorityGranted;
  }
};

ThreadPlacementRequest isolatedRequest()
{
  ThreadPlacementRequest request;
  request.core = 3;
  request.coreIsolated = true;
  request.realTimePriority = 85;
  request.isolatedCoreBoost = 5;
  request.backoffMode = BackoffMode::AGGRESSIVE;
  return request;
}

}  // namespace

TEST(ThreadPlacement, GrantedCoreAndPriorityAreReportedApplied)
{
  FakeAffinity affinity;
  const auto placement = placeCurrentThread(affinity, isolatedRequest());

  EXPECT_EQ(affinity.pins, std::vector<int>{3});
  EXPECT_EQ(affinity.priorities, std::vector<int>{90});
  EXPECT_EQ(placement.pinning, PlacementOutcome::APPLIED);
  EXPECT_EQ(placement.realTime, PlacementOutcome::APPLIED);
  EXPECT_EQ(placement.core, 3);
  EXPECT_EQ(placement.realTimePriority, 90);
  EXPECT_EQ(placement.backoffMode, BackoffMode::AGGRESSIVE);
  EXPECT_TRUE(placement.complete());
}

TEST(ThreadPlacement, RefusedPriorityIsReported)
{
  FakeAffinity affinity;
  affinity.priorityGranted = false;
  const auto placement = placeCurrentThread(affinity, isolatedRequest());

  EXPECT_EQ(placement.pinning, PlacementOutcome::APPLIED);
  EXPECT_EQ(placement.realTime, PlacementOutcome::NOT_APPLIED);
  EXPECT_EQ(placement.realTimePriority, 90);
  EXPECT_FALSE(placement.complete());
}

// A thread that was not pinned is not on the isolated core it asked for: no
// boost, and no spinning at real-time priority wherever it happens to run.
TEST(ThreadPlacement, RefusedPinningIsReportedAndLosesTheIsolatedCoreTerms)
{
  FakeAffinity affinity;
  affinity.pinGranted = false;
  const auto placement = placeCurrentThread(affinity, isolatedRequest());

  EXPECT_EQ(placement.pinning, PlacementOutcome::NOT_APPLIED);
  EXPECT_EQ(placement.realTime, PlacementOutcome::APPLIED);
  EXPECT_EQ(affinity.priorities, std::vector<int>{85});
  EXPECT_EQ(placement.realTimePriority, 85);
  EXPECT_TRUE(placement.spinGuardTriggered);
  EXPECT_EQ(placement.backoffMode, BackoffMode::ADAPTIVE);
  EXPECT_FALSE(placement.complete());
}

TEST(ThreadPlacement, SharedCoreGetsNoBoost)
{
  FakeAffinity affinity;
  auto request = isolatedRequest();
  request.coreIsolated = false;
  request.backoffMode = BackoffMode::ADAPTIVE;
  const auto placement = placeCurrentThread(affinity, request);

  EXPECT_EQ(affinity.priorities, std::vector<int>{85});
  EXPECT_FALSE(placement.spinGuardTriggered);
  EXPECT_TRUE(placement.complete());
}

TEST(ThreadPlacement, GuardThatRefusesRealTimeNeverAsksForIt)
{
  FakeAffinity affinity;
  auto request = isolatedRequest();
  request.coreIsolated = false;
  request.rtSpinPolicy = RtSpinPolicy::REFUSE;
  const auto placement = placeCurrentThread(affinity, request);

  EXPECT_TRUE(affinity.priorities.empty());
  EXPECT_TRUE(placement.spinGuardTriggered);
  EXPECT_EQ(placement.pinning, PlacementOutcome::APPLIED);
  EXPECT_EQ(placement.realTime, PlacementOutcome::NOT_APPLIED);
  EXPECT_EQ(placement.backoffMode, BackoffMode::AGGRESSIVE);
  EXPECT_FALSE(placement.complete());
}

TEST(ThreadPlacement, RealTimeOffIsNotAFailure)
{
  FakeAffinity affinity;
  affinity.priorityGranted = false;
  auto request = isolatedRequest();
  request.realTimePriority.reset();
  const auto placement = placeCurrentThread(affinity, request);

  EXPECT_TRUE(affinity.priorities.empty());
  EXPECT_EQ(placement.realTime, PlacementOutcome::NOT_REQUESTED);
  EXPECT_EQ(placement.realTimePriority, 0);
  EXPECT_TRUE(placement.complete());
}

TEST(ThreadPlacement, NoCoreToGiveIsReportedAndTouchesNothing)
{
  FakeAffinity affinity;
  auto request = isolatedRequest();
  request.core.reset();
  auto placement = placeCurrentThread(affinity, request);

  EXPECT_TRUE(affinity.pins.empty());
  EXPECT_TRUE(affinity.priorities.empty());
  EXPECT_EQ(placement.core, -1);
  EXPECT_EQ(placement.pinning, PlacementOutcome::NOT_APPLIED);
  EXPECT_EQ(placement.realTime, PlacementOutcome::NOT_APPLIED);
  EXPECT_EQ(placement.backoffMode, BackoffMode::AGGRESSIVE);
  EXPECT_FALSE(placement.complete());

  request.realTimePriority.reset();
  placement = placeCurrentThread(affinity, request);
  EXPECT_EQ(placement.realTime, PlacementOutcome::NOT_REQUESTED);
  EXPECT_FALSE(placement.complete());
}

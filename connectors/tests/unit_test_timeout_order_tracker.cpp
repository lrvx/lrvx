/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The submit, the cancel and the replace of one order each wait for an answer of
 * their own. Covered here: what ends each wait, what is reported when it runs
 * out, and the same through the Bybit and Bitget executors.
 */

#include "fake_venue.h"

#include "lrvx-connectors/execution/timeout_order_tracker.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

using Wait = TimeoutOrderTracker::Wait;

struct Operation
{
  std::string name;
  Wait (TimeoutOrderTracker::*track)(OrderId);
  int OrderTimeoutConfig::*limitMs;
};

const Operation kOperations[] = {
    {"submit", &TimeoutOrderTracker::trackSubmit, &OrderTimeoutConfig::submitTimeoutMs},
    {"cancel", &TimeoutOrderTracker::trackCancel, &OrderTimeoutConfig::cancelTimeoutMs},
    {"replace", &TimeoutOrderTracker::trackReplace, &OrderTimeoutConfig::replaceTimeoutMs},
};

// The waits of the three operations, by name.
std::map<std::string, Wait> trackAll(TimeoutOrderTracker& tracker, OrderId id)
{
  std::map<std::string, Wait> waits;
  for (const Operation& op : kOperations)
  {
    waits[op.name] = (tracker.*op.track)(id);
  }
  return waits;
}

using Reports = std::vector<std::pair<OrderId, std::string>>;

// Keeps what a tracker reports. Outlives the tracker.
class Timeouts
{
 public:
  OrderTimeoutConfig config(TimeoutPolicy policy, milliseconds limit)
  {
    OrderTimeoutConfig config;
    config.submitTimeoutMs = config.cancelTimeoutMs = config.replaceTimeoutMs =
        static_cast<int>(limit.count());
    config.checkIntervalMs = 1;
    config.policy = policy;
    auto keep = [this](OrderId id, std::string_view text)
    {
      std::lock_guard lock(_m);
      _reports.emplace_back(id, text);
      _lastAt = Clock::now();
    };
    if (policy == TimeoutPolicy::REJECT)
    {
      config.onReject = keep;
    }
    else
    {
      config.onTimeout = keep;
    }
    return config;
  }

  Reports all() const
  {
    std::lock_guard lock(_m);
    return _reports;
  }

  bool got(std::size_t n) const
  {
    return eventually(
        [&]
        {
          return all().size() >= n;
        });
  }

  Clock::time_point lastAt() const
  {
    std::lock_guard lock(_m);
    return _lastAt;
  }

 private:
  mutable std::mutex _m;
  Reports _reports;
  Clock::time_point _lastAt{};
};

constexpr milliseconds kNever = std::chrono::hours(1);

}  // namespace

// ----- What ends a wait -----

TEST(TimeoutOrderTracker, EachAnswerEndsItsOwnWait)
{
  for (const Operation& answered : kOperations)
  {
    SCOPED_TRACE(answered.name);
    TimeoutOrderTracker tracker{OrderTimeoutConfig{}};
    auto waits = trackAll(tracker, 1);
    ASSERT_EQ(tracker.pendingCount(), 3u);

    tracker.clear(waits[answered.name]);
    EXPECT_EQ(tracker.pendingCount(), 2u);
    tracker.clear(waits[answered.name]);

    std::size_t left = 2;
    for (const Operation& op : kOperations)
    {
      if (op.name != answered.name)
      {
        EXPECT_TRUE(tracker.hasPending(1));
        tracker.clear(waits[op.name]);
        EXPECT_EQ(tracker.pendingCount(), --left) << op.name << " was not waiting any more";
      }
    }
    EXPECT_FALSE(tracker.hasPending(1));
  }
}

TEST(TimeoutOrderTracker, TheEndOfTheOrderEndsEveryWait)
{
  TimeoutOrderTracker tracker{OrderTimeoutConfig{}};
  trackAll(tracker, 1);
  tracker.clearPending(1);
  EXPECT_FALSE(tracker.hasPending(1));
  EXPECT_EQ(tracker.pendingCount(), 0u);

  for (const Operation& op : kOperations)
  {
    SCOPED_TRACE(op.name);
    (tracker.*op.track)(1);
    EXPECT_TRUE(tracker.hasPending(1));
    EXPECT_EQ(tracker.pendingCount(), 1u);
    tracker.clearPending(1);
    EXPECT_FALSE(tracker.hasPending(1));
    EXPECT_EQ(tracker.pendingCount(), 0u);
  }
}

TEST(TimeoutOrderTracker, OtherOrdersKeepWaiting)
{
  constexpr OrderId kLast = std::numeric_limits<OrderId>::max();
  const OrderId ids[] = {0, 1, 2, kLast - 1, kLast};
  for (const OrderId ended : ids)
  {
    SCOPED_TRACE("order " + std::to_string(ended));
    TimeoutOrderTracker alone{OrderTimeoutConfig{}};
    trackAll(alone, ended);
    TimeoutOrderTracker tracker{OrderTimeoutConfig{}};
    std::map<OrderId, std::map<std::string, Wait>> waits;
    for (const OrderId id : ids)
    {
      waits[id] = trackAll(tracker, id);
      if (id != ended)
      {
        EXPECT_FALSE(alone.hasPending(id));
        alone.clearPending(id);
      }
    }
    EXPECT_EQ(alone.pendingCount(), 3u);
    ASSERT_EQ(tracker.pendingCount(), 15u);

    tracker.clearPending(ended);

    std::size_t left = 12;
    EXPECT_EQ(tracker.pendingCount(), left);
    EXPECT_FALSE(tracker.hasPending(ended));
    for (const OrderId id : ids)
    {
      for (const Operation& op : kOperations)
      {
        if (id != ended)
        {
          EXPECT_TRUE(tracker.hasPending(id)) << id;
          tracker.clear(waits[id][op.name]);
          EXPECT_EQ(tracker.pendingCount(), --left) << id << " " << op.name;
        }
      }
    }
  }
}

// The id of a rejected order is used again, or an order is changed twice before
// the first answer.
TEST(TimeoutOrderTracker, ALateAnswerDoesNotEndTheWaitOfALaterRequest)
{
  for (const Operation& op : kOperations)
  {
    SCOPED_TRACE(op.name);
    TimeoutOrderTracker tracker{OrderTimeoutConfig{}};
    const Wait first = (tracker.*op.track)(1);
    const Wait second = (tracker.*op.track)(1);
    EXPECT_EQ(tracker.pendingCount(), 2u);

    tracker.clear(first);
    EXPECT_TRUE(tracker.hasPending(1));
    tracker.clear(first);
    EXPECT_EQ(tracker.pendingCount(), 1u);

    tracker.clear(second);
    EXPECT_FALSE(tracker.hasPending(1));
  }
}

TEST(TimeoutOrderTracker, NoWaitIsTheDefaultValue)
{
  TimeoutOrderTracker tracker{OrderTimeoutConfig{}};
  trackAll(tracker, 1);
  tracker.clear(Wait{});
  EXPECT_EQ(tracker.pendingCount(), 3u);
}

// ----- What is reported when a wait runs out -----

TEST(TimeoutOrderTracker, EachOperationHasItsOwnLimitAndName)
{
  constexpr milliseconds kLimit(5);
  for (const TimeoutPolicy policy : {TimeoutPolicy::CALLBACK, TimeoutPolicy::REJECT})
  {
    for (const Operation& op : kOperations)
    {
      SCOPED_TRACE(op.name + (policy == TimeoutPolicy::REJECT ? ", rejected" : ", reported"));
      Timeouts timeouts;
      OrderTimeoutConfig config = timeouts.config(policy, kNever);
      config.*op.limitMs = static_cast<int>(kLimit.count());
      TimeoutOrderTracker tracker(std::move(config));
      tracker.start();

      const auto sent = Clock::now();
      trackAll(tracker, 1);
      ASSERT_TRUE(timeouts.got(1));
      EXPECT_GE(timeouts.lastAt() - sent, kLimit);
      // By the time a later one runs out the others had their chance.
      (tracker.*op.track)(2);
      ASSERT_TRUE(timeouts.got(2));

      const std::string text = op.name + (policy == TimeoutPolicy::REJECT ? " timeout" : "");
      EXPECT_EQ(timeouts.all(), (Reports{{1, text}, {2, text}}));
      EXPECT_TRUE(eventually(
          [&]
          {
            return tracker.pendingCount() == 2;
          }));
      EXPECT_TRUE(tracker.hasPending(1));
    }
  }
}

TEST(TimeoutOrderTracker, EveryOperationOfAnOrderIsReportedOnce)
{
  Timeouts timeouts;
  TimeoutOrderTracker tracker(timeouts.config(TimeoutPolicy::CALLBACK, milliseconds(2)));
  trackAll(tracker, 1);
  tracker.start();
  ASSERT_TRUE(timeouts.got(3));
  for (OrderId later = 2; later <= 4; ++later)
  {
    tracker.trackSubmit(later);
    ASSERT_TRUE(timeouts.got(later + 2));
  }

  Reports reports = timeouts.all();
  std::sort(reports.begin(), reports.end());
  EXPECT_EQ(reports, (Reports{{1, "cancel"},
                              {1, "replace"},
                              {1, "submit"},
                              {2, "submit"},
                              {3, "submit"},
                              {4, "submit"}}));
  EXPECT_FALSE(tracker.hasPending(1));
}

// Nothing runs out before start(), so the answer is always in time.
TEST(TimeoutOrderTracker, AnAnsweredOperationIsNotReported)
{
  for (const Operation& answered : kOperations)
  {
    SCOPED_TRACE(answered.name);
    Timeouts timeouts;
    TimeoutOrderTracker tracker(timeouts.config(TimeoutPolicy::CALLBACK, milliseconds(2)));
    auto waits = trackAll(tracker, 1);
    trackAll(tracker, 2);
    tracker.clear(waits[answered.name]);
    tracker.clearPending(2);

    tracker.start();
    ASSERT_TRUE(timeouts.got(2));
    tracker.trackSubmit(3);
    ASSERT_TRUE(timeouts.got(3));

    Reports expected{{3, "submit"}};
    for (const Operation& op : kOperations)
    {
      if (op.name != answered.name)
      {
        expected.emplace_back(1, op.name);
      }
    }
    Reports reports = timeouts.all();
    std::sort(expected.begin(), expected.end());
    std::sort(reports.begin(), reports.end());
    EXPECT_EQ(reports, expected);
  }
}

// ----- Through the executors -----

namespace
{

template <typename Route>
struct TimedRig
{
  Timeouts timeouts;
  Rig<Route, WithTimeout> r;

  explicit TimedRig(milliseconds limit)
  {
    r.ex = Route::template make<WithTimeout>(r.venue, r.registry, r.tracker,
                                             timeouts.config(TimeoutPolicy::CALLBACK, limit));
    r.ex->setOrderBus(&r.bus);
    r.ex->setLostOrderTiming(quickTiming());
  }

  // Order 2 is sent now and never answered. By the time its wait runs out, so
  // has every wait that began before it.
  Reports allReports()
  {
    r.answerSubmit(2, held());
    r.submit(2);
    EXPECT_TRUE(eventually(
        [&]
        {
          const Reports reports = timeouts.all();
          return !reports.empty() && reports.back().first == 2;
        }));
    return timeouts.all();
  }
};

// A rig on which `steps` ended before any wait ran out: a stalled machine gets
// another try with a longer limit. Null when none succeeded.
template <typename Route, typename Steps>
std::unique_ptr<TimedRig<Route>> inTime(const Steps& steps)
{
  for (int attempt = 1; attempt <= 20; ++attempt)
  {
    auto rig = std::make_unique<TimedRig<Route>>(milliseconds(10 * attempt));
    steps(rig->r);
    if (rig->timeouts.all().empty())
    {
      return rig;
    }
  }
  return nullptr;
}

}  // namespace

template <typename Route>
class ExecutorWithTimeout : public ::testing::Test
{
};

using TimedRoutes = ::testing::Types<BybitRoute, BitgetRoute>;
TYPED_TEST_SUITE(ExecutorWithTimeout, TimedRoutes);

TYPED_TEST(ExecutorWithTimeout, TheAnswerToTheSubmitDoesNotEndTheWaitOfTheCancel)
{
  const auto rig = inTime<TypeParam>(
      [](auto& r)
      {
        r.answerSubmit(1, held());
        r.answerCancel(held());
        r.submit(1);
        r.ex->cancelOrder(1);
        ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted("EX-1"))));
        EXPECT_EQ(r.exchangeId(1), "EX-1");
      });
  ASSERT_TRUE(rig);

  EXPECT_EQ(rig->allReports(), (Reports{{1, "cancel"}, {2, "submit"}}));
}

TYPED_TEST(ExecutorWithTimeout, ACancelledOrderWaitsForNothing)
{
  const auto rig = inTime<TypeParam>(
      [](auto& r)
      {
        r.answerSubmit(1, held());
        r.submit(1);
        r.ex->cancelOrder(1);
        EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
      });
  ASSERT_TRUE(rig);

  EXPECT_EQ(rig->allReports(), (Reports{{2, "submit"}}));
}

TYPED_TEST(ExecutorWithTimeout, ARefusedCancelLeavesTheWaitOfTheSubmit)
{
  const auto rig = inTime<TypeParam>(
      [](auto& r)
      {
        r.answerSubmit(1, held());
        r.answerCancel(answer(TypeParam::refused()));
        r.submit(1);
        r.ex->cancelOrder(1);
        EXPECT_TRUE(r.tracker.isActive(1));
      });
  ASSERT_TRUE(rig);

  EXPECT_EQ(rig->allReports(), (Reports{{1, "submit"}, {2, "submit"}}));
}

// The venue refuses order 1 on the private stream, the id is used again, and only
// then the answer to the first submit comes.
TYPED_TEST(ExecutorWithTimeout, ALateAnswerLeavesTheWaitOfTheNewOrderUnderTheId)
{
  for (const std::string& late : {TypeParam::accepted("EX-1"), TypeParam::refused()})
  {
    SCOPED_TRACE(late);
    const auto rig = inTime<TypeParam>(
        [&](auto& r)
        {
          r.answerSubmit(1, held());
          r.submit(1);
          ASSERT_TRUE(r.tracker.onRejected(1, "refused on the stream"));
          r.submit(1);
          ASSERT_TRUE(r.venue.answerHeld(answer(late)));
          EXPECT_TRUE(r.tracker.isActive(1));
          EXPECT_EQ(r.exchangeId(1), "");
        });
    ASSERT_TRUE(rig);

    EXPECT_EQ(rig->allReports(), (Reports{{1, "submit"}, {2, "submit"}}));
  }
}

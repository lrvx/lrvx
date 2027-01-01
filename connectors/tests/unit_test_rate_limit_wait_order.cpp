/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * With RateLimitPolicy::WAIT a request that found no token waits in a queue.
 * Requests leave in the order they were made: while one waits or is being sent,
 * the next ones stand behind it, even when a token is there for them.
 */

#include "fake_venue.h"

#include <gtest/gtest.h>

#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

// "place 3", "cancel 3", "leverage": what a request does and to which order.
std::string describe(const Request& r)
{
  if (r.path == BitgetCommon::kLeveragePath)
  {
    return "leverage";
  }
  const bool cancel = r.path.find("/cancel") != std::string::npos;
  const auto idAfter = [&](const std::string& mark) -> std::string
  {
    const auto at = r.body.find(mark);
    return at == std::string::npos
               ? ""
               : std::to_string(std::strtoull(r.body.c_str() + at + mark.size(), nullptr, 10));
  };
  for (const char* mark :
       {"\"EX-", "\"orderLinkId\":\"", "\"clientOid\":\"", "\"stopLossClientOid\":\""})
  {
    if (const std::string id = idAfter(mark); !id.empty())
    {
      return (cancel ? "cancel " : "place ") + id;
    }
  }
  return "? " + r.body;
}

std::vector<std::string> describe(const std::vector<Request>& requests)
{
  std::vector<std::string> out;
  for (const Request& r : requests)
  {
    if (const std::string s = describe(r); s != "leverage")
    {
      out.push_back(s);
    }
  }
  return out;
}

class Gate
{
 public:
  void open()
  {
    {
      std::lock_guard lock(_m);
      _open = true;
    }
    _cv.notify_all();
  }
  void wait()
  {
    std::unique_lock lock(_m);
    _cv.wait_for(lock, std::chrono::seconds(30),
                 [&]
                 {
                   return _open;
                 });
  }

 private:
  std::mutex _m;
  std::condition_variable _cv;
  bool _open{false};
};

void pass(milliseconds time)
{
  const auto until = Clock::now() + time;
  ASSERT_TRUE(eventually(
      [&]
      {
        return Clock::now() >= until;
      }));
}

}  // namespace

template <typename Route>
class RateLimitWaitOrder : public ::testing::Test
{
};

using Routes = ::testing::Types<BybitRoute, BitgetRoute, BitgetPlanRoute, BitgetLeverageRoute,
                                BitgetTpslRoute>;
TYPED_TEST_SUITE(RateLimitWaitOrder, Routes);

// The queued order is inside post() for longer than a token takes to come. The
// next call finds that token and still may not go ahead.
TYPED_TEST(RateLimitWaitOrder, ACallDoesNotOvertakeARequestThatIsBeingSent)
{
  Gate gate;
  Rig<TypeParam, WithRateLimit> r(limitOf(2, 100, RateLimitPolicy::WAIT));
  std::atomic<bool> sending{false};
  std::atomic<bool> sent{false};
  std::atomic<bool> overtaken{false};
  r.setProbe(
      [&](const Request& request)
      {
        if (request.path != TypeParam::kPlacePath)
        {
          return;
        }
        if (request.order() == 5)
        {
          sending = true;
          gate.wait();
          sent = true;
        }
        else if (request.order() > 5 && !sent)
        {
          overtaken = true;
        }
      });

  for (OrderId id = 1; id <= 5; ++id)
  {
    r.submit(id);
  }
  ASSERT_TRUE(eventually(
      [&]
      {
        return sending.load();
      }));
  ASSERT_NO_FATAL_FAILURE(pass(milliseconds(50)));
  r.submit(6);
  r.submit(7);
  r.ex->cancelOrder(6);
  ASSERT_NO_FATAL_FAILURE(pass(milliseconds(20)));
  EXPECT_TRUE(r.cancels().empty()) << "the cancel left before its order";

  gate.open();

  EXPECT_TRUE(eventually(
      [&]
      {
        return !r.tracker.isActive(6) && r.exchangeId(7) == "EX-7";
      }));
  EXPECT_FALSE(overtaken.load());
  std::vector<std::string> expected{"place 1", "place 2", "place 3", "place 4", "place 5"};
  if (TypeParam::kIsHeldBack)
  {
    expected.push_back("place 7");
    expectOnly(r.drain(), OrderEventStatus::CANCELED, 6, "");
  }
  else
  {
    expected.insert(expected.end(), {"place 6", "place 7", "cancel 6"});
    // An event would be a refusal: no answer of this venue publishes one.
    EXPECT_TRUE(r.drain().empty());
  }
  EXPECT_EQ(describe(r.venue.requests()), expected);
}

// Calls come at about the pace of the tokens, so some find one and some do not.
TYPED_TEST(RateLimitWaitOrder, RequestsLeaveInTheOrderOfTheCalls)
{
  constexpr OrderId kOrders = 60;
  Rig<TypeParam, WithRateLimit> r(limitOf(2, 400, RateLimitPolicy::WAIT));
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    r.submit(id);
    if (id % 3 == 0)
    {
      r.ex->cancelOrder(id);
    }
    std::this_thread::sleep_for(std::chrono::microseconds((id * 7 % 5) * 1500));
  }

  EXPECT_TRUE(eventually(
      [&]
      {
        for (OrderId id = 1; id <= kOrders; ++id)
        {
          if (id % 3 == 0 ? !r.tracker.exists(id) || r.tracker.isActive(id)
                          : r.exchangeId(id).empty())
          {
            return false;
          }
        }
        return true;
      }));

  // An order that waits for its leverage is dropped by its cancel, with an event
  // and without a request for either.
  std::set<OrderId> dropped;
  for (const OrderEvent& ev : r.drain())
  {
    ASSERT_EQ(ev.status, OrderEventStatus::CANCELED) << ev.order.id << ": " << ev.rejectReason;
    EXPECT_TRUE(dropped.insert(ev.order.id).second) << "order " << ev.order.id;
    EXPECT_EQ(ev.order.id % 3, 0u);
  }
  EXPECT_TRUE(TypeParam::kIsHeldBack || dropped.empty());

  std::vector<std::string> calls;
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    if (!dropped.contains(id))
    {
      calls.push_back("place " + std::to_string(id));
      if (id % 3 == 0)
      {
        calls.push_back("cancel " + std::to_string(id));
      }
    }
  }
  EXPECT_EQ(describe(r.venue.requests()), calls);
}

TYPED_TEST(RateLimitWaitOrder, ACancelOfAQueuedOrderFollowsIt)
{
  for (const bool answered : {true, false})
  {
    SCOPED_TRACE(answered ? "the submit is answered at once" : "the answer comes later");
    Rig<TypeParam, WithRateLimit> r(limitOf(1, 50, RateLimitPolicy::WAIT));
    if (!answered)
    {
      r.answerSubmit(2, held());
    }

    r.submit(1);
    r.submit(2);
    r.ex->cancelOrder(2);

    EXPECT_TRUE(eventually(
        [&]
        {
          return r.tracker.getStatus(2) == OrderEventStatus::CANCELED;
        }))
        << "the cancel was lost";
    EXPECT_TRUE(r.tracker.isActive(1));
    if (TypeParam::kIsHeldBack)
    {
      EXPECT_EQ(describe(r.venue.requests()), (std::vector<std::string>{"place 1"}));
      expectOnly(r.drain(), OrderEventStatus::CANCELED, 2, "");
      continue;
    }
    EXPECT_EQ(describe(r.venue.requests()),
              (std::vector<std::string>{"place 1", "place 2", "cancel 2"}));
    EXPECT_TRUE(r.drain().empty());
  }
}

// The first of two orders with one id is still in the queue when the second
// comes.
TYPED_TEST(RateLimitWaitOrder, ATakenIdIsRefusedWhileItsHolderIsQueued)
{
  Rig<TypeParam, WithRateLimit> r(limitOf(1, 50, RateLimitPolicy::WAIT));

  r.submit(1);
  r.submit(2);
  r.submit(2);
  r.submit(3);

  ASSERT_TRUE(eventually(
      [&]
      {
        return r.exchangeId(3) == "EX-3";
      }));
  EXPECT_EQ(describe(r.venue.requests()),
            (std::vector<std::string>{"place 1", "place 2", "place 3"}));
  expectOnly(r.drain(), OrderEventStatus::REJECTED, 2, "duplicate_order_id");
  EXPECT_TRUE(r.tracker.isActive(2));
}

template <typename Route>
class RateLimitWaitReplace : public ::testing::Test
{
};

using ReplaceRoutes = ::testing::Types<BybitRoute, BitgetRoute>;
TYPED_TEST_SUITE(RateLimitWaitReplace, ReplaceRoutes);

TYPED_TEST(RateLimitWaitReplace, AReplaceOfAQueuedOrderFollowsIt)
{
  Rig<TypeParam, WithRateLimit> r(limitOf(1, 50, RateLimitPolicy::WAIT));

  r.submit(1);
  r.submit(2);
  r.ex->replaceOrder(2, r.order(3));
  r.ex->cancelOrder(3);

  ASSERT_TRUE(eventually(
      [&]
      {
        return !r.cancels().empty() && !r.tracker.isActive(3);
      }));
  const auto sent = r.venue.requests();
  ASSERT_EQ(sent.size(), 4u);
  EXPECT_EQ(sent[1].path, TypeParam::kPlacePath);
  EXPECT_EQ(sent[2].path, TypeParam::kReplacePath);
  EXPECT_EQ(sent[3].path, TypeParam::kCancelPath);
  EXPECT_EQ(r.tracker.getStatus(2), OrderEventStatus::REPLACED);
  EXPECT_EQ(r.tracker.getStatus(3), OrderEventStatus::CANCELED);
  for (const OrderEvent& ev : r.drain())
  {
    EXPECT_NE(ev.status, OrderEventStatus::REJECTED) << ev.rejectReason;
    EXPECT_NE(ev.status, OrderEventStatus::REPLACE_REJECTED) << ev.rejectReason;
  }
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Bybit and Bitget executors look for lost orders on a thread of their own,
 * and the venue answers on another one. Covered here: many lost orders at once,
 * an executor destroyed at any point of the search and from inside the callbacks
 * the search runs, and answers that come after it is gone.
 */

#include "fake_venue.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

template <typename Route>
class LostOrderShutdown : public ::testing::Test
{
};

using Routes = ::testing::Types<BybitRoute, BitgetRoute, BitgetPlanRoute, BitgetLeverageRoute,
                                BitgetTpslRoute>;
TYPED_TEST_SUITE(LostOrderShutdown, Routes);

// Submitted from several threads. A third of the orders is at the venue, a third
// is not, and a third is cancelled while the venue is being asked.
TYPED_TEST(LostOrderShutdown, ManyLostOrdersAreEachSettledOnce)
{
  constexpr OrderId kOrders = 600;
  constexpr OrderId kThreads = 4;
  Rig<TypeParam> r;
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    r.answerSubmit(id, later(error("Operation timed out")));
    if (id % 3 == 0)
    {
      r.answerLookup(id, later(answer(TypeParam::found(
                             {"V-" + std::to_string(id), std::to_string(id), unixMsNow()}))));
    }
    else if (id % 3 == 1)
    {
      r.answerLookup(id, later(TypeParam::absents().front()));
    }
  }

  std::vector<std::thread> threads;
  for (OrderId t = 0; t < kThreads; ++t)
  {
    threads.emplace_back(
        [&, t]
        {
          for (OrderId id = 1 + t; id <= kOrders; id += kThreads)
          {
            r.submit(id);
          }
        });
  }
  for (std::thread& t : threads)
  {
    t.join();
  }
  for (OrderId id = 2; id <= kOrders; id += 3)
  {
    r.ex->cancelOrder(id);
  }

  EXPECT_TRUE(eventually(
      [&]
      {
        for (OrderId id = 1; id <= kOrders; ++id)
        {
          if (id % 3 == 0 ? r.exchangeId(id).empty() : r.tracker.isActive(id))
          {
            return false;
          }
        }
        return true;
      }));
  r.passRounds();

  std::map<OrderId, int> rejections;
  for (const OrderEvent& ev : r.drain())
  {
    EXPECT_EQ(ev.status, OrderEventStatus::REJECTED);
    EXPECT_TRUE(ev.rejectReason.starts_with("the venue has no such order")) << ev.rejectReason;
    ++rejections[ev.order.id];
  }
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    EXPECT_EQ(rejections[id], id % 3 == 1 ? 1 : 0) << "order " << id;
    if (id % 3 == 0)
    {
      EXPECT_EQ(r.exchangeId(id), "V-" + std::to_string(id));
      EXPECT_TRUE(r.tracker.isActive(id));
    }
  }
}

// After the destructor nothing is asked and nothing is published, whatever the
// venue answers.
TYPED_TEST(LostOrderShutdown, AnExecutorCanGoAtAnyPointOfTheSearch)
{
  constexpr int kRuns = 40;
  for (int run = 0; run < kRuns; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    Rig<TypeParam> r;
    for (OrderId id = 1; id <= 20; ++id)
    {
      const Reply absent = TypeParam::absents().front();
      const Reply found =
          answer(TypeParam::found({"V-" + std::to_string(id), std::to_string(id), unixMsNow()}));
      r.answerLookup(id, id % 4 == 0   ? held()
                         : id % 4 == 1 ? later(error("HTTP 500: "))
                         : id % 4 == 2 ? later(absent)
                                       : found);
      r.lose(id);
    }
    // A different point each time, the very start included.
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.count() >= 20u + static_cast<std::size_t>(run) * 2;
        }));

    r.ex.reset();

    const std::size_t sent = r.venue.count();
    const std::size_t published = r.drain().size();
    while (
        r.venue.answerHeld(run % 2 ? TypeParam::absents().front() : error("Operation timed out")))
    {
    }
    // The transport's thread has worked off what was queued once this comes back.
    std::atomic<bool> through{false};
    r.venue.setHandler(
        [](const Request&)
        {
          return later(answer(""));
        });
    r.venue.get(
        "https://venue.invalid/last", {},
        [&](std::string_view)
        {
          through = true;
        },
        nullptr);
    ASSERT_TRUE(eventually(
        [&]
        {
          return through.load();
        }));
    EXPECT_EQ(r.venue.count(), sent + 1) << "asked after the executor was gone";
    EXPECT_EQ(r.drain().size(), published) << "published after the executor was gone";
  }
}

// The answer to the submit itself comes after the executor is gone.
TYPED_TEST(LostOrderShutdown, AnAnswerToTheSubmitAfterTheExecutorIsHarmless)
{
  const std::vector<Reply> replies = {answer(TypeParam::accepted("EX-1")),
                                      answer(TypeParam::refused()), error("Operation timed out"),
                                      error("request not sent: Transport stopped")};
  for (const Reply& reply : replies)
  {
    SCOPED_TRACE(reply.text);
    Rig<TypeParam> r;
    r.answerSubmit(1, held());
    r.submit(1);
    const std::size_t sent = r.venue.count();

    r.ex.reset();
    ASSERT_TRUE(r.venue.answerHeld(reply));

    EXPECT_TRUE(r.drain().empty());
    EXPECT_EQ(r.venue.count(), sent);
  }
}

// The strategy drops the executor when it hears of the first rejection. Other
// orders are still being asked about.
TYPED_TEST(LostOrderShutdown, AnExecutorCanGoFromTheRejection)
{
  constexpr int kRuns = 40;
  for (int run = 0; run < kRuns; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    Rig<TypeParam> r;
    std::atomic<bool> submitted{false};
    std::atomic<bool> gone{false};
    r.events.setHook(
        [&](const OrderEvent&)
        {
          if (gone)
          {
            return;
          }
          eventually(
              [&]
              {
                return submitted.load();
              });
          r.ex.reset();
          gone = true;
        });
    for (OrderId id = 1; id <= 10; ++id)
    {
      const Reply absent = TypeParam::absents().front();
      r.answerLookup(id, run % 2 ? later(absent) : absent);
      r.lose(id);
    }
    submitted = true;

    ASSERT_TRUE(eventually(
        [&]
        {
          return gone.load();
        }))
        << "the destructor called from the rejection never returned";
    const std::size_t sent = r.venue.count();
    r.drain();
    EXPECT_EQ(r.venue.count(), sent);
  }
}

// The transport destroys the executor on the thread that asks: inside get(),
// before or after the answer.
TYPED_TEST(LostOrderShutdown, AnExecutorCanGoOnTheThreadThatAsks)
{
  enum class At
  {
    BeforeTheAnswer,
    AfterTheAnswer,
    WithoutAnAnswer
  };

  // Forwards to the venue and drops the executor at the given point of a get().
  struct Dropping final : ITransport
  {
    FakeVenue& venue;
    At at;
    std::function<void()> drop;
    std::atomic<bool> submitted{false};
    std::atomic<bool> dropped{false};
    std::vector<MoveOnlyFunction<void(std::string_view)>> kept;

    Dropping(FakeVenue& v, At a) : venue(v), at(a) {}

    void post(std::string_view url, std::string_view body,
              const std::vector<std::pair<std::string_view, std::string_view>>& headers,
              MoveOnlyFunction<void(std::string_view)> onSuccess,
              MoveOnlyFunction<void(std::string_view)> onError) override
    {
      venue.post(url, body, headers, std::move(onSuccess), std::move(onError));
    }

    void get(std::string_view, const std::vector<std::pair<std::string_view, std::string_view>>&,
             MoveOnlyFunction<void(std::string_view)> onSuccess,
             MoveOnlyFunction<void(std::string_view)>) override
    {
      eventually(
          [&]
          {
            return submitted.load();
          });
      if (at == At::BeforeTheAnswer)
      {
        drop();
      }
      if (at == At::WithoutAnAnswer)
      {
        drop();
        kept.push_back(std::move(onSuccess));
      }
      else
      {
        onSuccess(TypeParam::absents().back().text);
      }
      if (at == At::AfterTheAnswer)
      {
        drop();
      }
      dropped = true;
    }
  };

  for (const At at : {At::BeforeTheAnswer, At::AfterTheAnswer, At::WithoutAnAnswer})
  {
    SCOPED_TRACE(static_cast<int>(at));
    Rig<TypeParam> r;
    Dropping transport(r.venue, at);
    transport.drop = [&]
    {
      r.ex.reset();
    };
    r.ex = TypeParam::template make<NoPolicies>(transport, r.registry, r.tracker);
    r.ex->setOrderBus(&r.bus);
    r.ex->setLostOrderTiming(quickTiming());
    r.lose(1);
    transport.submitted = true;

    ASSERT_TRUE(eventually(
        [&]
        {
          return transport.dropped.load();
        }))
        << "the destructor called on the asking thread never returned";
    for (auto& late : transport.kept)
    {
      late(TypeParam::absents().back().text);
    }
    if (at != At::AfterTheAnswer)
    {
      EXPECT_TRUE(r.drain().empty());
    }
  }
}

// The same on the transport's thread, right after it has delivered an answer.
TYPED_TEST(LostOrderShutdown, AnExecutorCanGoOnTheThreadThatAnswers)
{
  for (int run = 0; run < 20; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    Rig<TypeParam> r;
    for (OrderId id = 1; id <= 8; ++id)
    {
      r.answerLookup(id, held());
      r.lose(id);
    }
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.heldCount() >= 4;
        }));

    std::thread transport(
        [&]
        {
          r.venue.answerHeld(TypeParam::absents().front());
          r.venue.answerHeld(error("Operation timed out"));
          r.ex.reset();
          while (r.venue.answerHeld(TypeParam::absents().front()))
          {
          }
        });
    transport.join();
    EXPECT_LE(r.drain().size(), 1u);
  }
}

// The executor waits for a limit token when it goes: questions, submits and
// cancels are queued.
TYPED_TEST(LostOrderShutdown, AnExecutorCanGoWithRequestsQueuedInTheLimit)
{
  for (int run = 0; run < 10; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    Rig<TypeParam, WithRateLimit> r(limitOf(4, 200, RateLimitPolicy::WAIT));
    // Some of them never settle, so requests keep coming.
    for (OrderId id = 1; id <= 6; ++id)
    {
      if (id % 2)
      {
        r.answerLookup(id, later(TypeParam::absents().front()));
      }
      r.lose(id);
    }
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.count() >= 4u + static_cast<std::size_t>(run);
        }));

    r.ex.reset();

    const std::size_t sent = r.venue.count();
    r.drain();
    EXPECT_EQ(r.venue.count(), sent);
  }
}

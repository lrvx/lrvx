/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * With setOrderTracker the private streams of Bybit and Bitget keep the order
 * tracker up to date: the venue's order id, the filled quantity and the end of
 * an order are in the tracker before the event is published.
 */

#include "fake_venue.h"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

std::string venueId(OrderId id) { return "V-" + std::to_string(id); }

// Orders for 3, as the frames say, entered without a venue id.
template <typename Stream>
struct StreamRig
{
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  Events events;
  SymbolId sym;
  PrivateStream<Stream> stream;

  explicit StreamRig(bool withTracker = true)
      : sym(registerBtc(registry, Stream::Route::kExchange)),
        stream(registry, bus, withTracker ? &tracker : nullptr)
  {
    bus.subscribe(&events);
    bus.start();
  }

  ~StreamRig()
  {
    events.setHook(nullptr);
    bus.stop();
  }

  Order order(OrderId id) const
  {
    Order o;
    o.id = id;
    o.symbol = sym;
    o.side = Side::BUY;
    o.type = OrderType::LIMIT;
    o.price = Price::fromDouble(60000);
    o.quantity = Quantity::fromDouble(3);
    return o;
  }

  void enter(OrderId id, const std::string& exchangeId = "")
  {
    ASSERT_TRUE(tracker.onSubmitted(order(id), exchangeId, std::to_string(id)));
  }

  std::vector<OrderEvent> drain()
  {
    bus.flush();
    return events.all();
  }
};

void expectEntry(const OrderTracker& tracker, OrderId id, OrderEventStatus status, double filled,
                 const std::string& exchangeId)
{
  const auto state = tracker.get(id);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, status);
  EXPECT_DOUBLE_EQ(state->filled.toDouble(), filled);
  EXPECT_EQ(state->exchangeOrderId, exchangeId);
}

template <typename Route>
Order sized(const Rig<Route>& r, OrderId id, double quantity)
{
  Order o = r.order(id);
  o.quantity = Quantity::fromDouble(quantity);
  return o;
}

// Order 1 for `size` is at the venue as EX-1, and a change of it is on its way:
// the venue has it, the answer has not come.
template <typename Stream>
struct ReplaceRig : Rig<typename Stream::Route>
{
  using Route = typename Stream::Route;

  PrivateStream<Stream> stream{this->registry, this->bus, &this->tracker};

  ReplaceRig(double size, OrderId newId, double newSize,
             const std::vector<std::string>& before = {})
  {
    this->answerPath(Route::kReplacePath, held());
    this->ex->submitOrder(sized(*this, 1, size));
    send(before);
    this->ex->replaceOrder(1, sized(*this, newId, newSize));
  }

  void send(const std::vector<std::string>& frames)
  {
    for (const std::string& frame : frames)
    {
      stream.send(frame);
    }
  }

  void accept(const std::string& exchangeId)
  {
    ASSERT_TRUE(this->venue.answerHeld(answer(Route::accepted(exchangeId))));
  }

  // The client id that the last request gives the new order.
  std::string newClientId() const
  {
    return this->posts(Route::kReplacePath).back().field("newClientOid").value_or("");
  }
};

bool isEnd(OrderEventStatus s)
{
  return s == OrderEventStatus::FILLED || s == OrderEventStatus::CANCELED ||
         s == OrderEventStatus::REJECTED || s == OrderEventStatus::EXPIRED;
}

}  // namespace

template <typename Stream>
class PrivateStreamTracker : public ::testing::Test
{
};

using Streams = ::testing::Types<BybitStream, BitgetStream>;
TYPED_TEST_SUITE(PrivateStreamTracker, Streams);

// ----- What the tracker holds after a frame -----

TYPED_TEST(PrivateStreamTracker, AnOpenOrderGetsItsVenueId)
{
  StreamRig<TypeParam> r;
  r.enter(7);

  r.stream.send(TypeParam::openFrame("V-7", "7"));

  EXPECT_TRUE(r.tracker.isActive(7));
  EXPECT_EQ(r.tracker.get(7)->exchangeOrderId, "V-7");
  EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId("V-7"), std::make_optional<OrderId>(7));
  EXPECT_EQ(r.tracker.get(7)->filled, Quantity{});
}

TYPED_TEST(PrivateStreamTracker, OneFrameFillsTheOrder)
{
  StreamRig<TypeParam> r;
  r.enter(7);

  r.stream.send(TypeParam::fillFrame("V-7", "7", 3, 3, 3));

  expectEntry(r.tracker, 7, OrderEventStatus::FILLED, 3, "V-7");
}

TYPED_TEST(PrivateStreamTracker, SeveralFramesAddUp)
{
  StreamRig<TypeParam> r;
  r.enter(7);

  r.stream.send(TypeParam::openFrame("V-7", "7"));
  r.stream.send(TypeParam::fillFrame("V-7", "7", 1, 1, 3));
  expectEntry(r.tracker, 7, OrderEventStatus::PARTIALLY_FILLED, 1, "V-7");
  r.stream.send(TypeParam::fillFrame("V-7", "7", 1, 2, 3));
  expectEntry(r.tracker, 7, OrderEventStatus::PARTIALLY_FILLED, 2, "V-7");
  r.stream.send(TypeParam::fillFrame("V-7", "7", 1, 3, 3));
  expectEntry(r.tracker, 7, OrderEventStatus::FILLED, 3, "V-7");
}

TYPED_TEST(PrivateStreamTracker, AnEndIsRecordedWithWhatWasFilledBefore)
{
  for (const OrderEventStatus end : TypeParam::ends())
  {
    SCOPED_TRACE(static_cast<int>(end));
    StreamRig<TypeParam> r;
    r.enter(1);
    r.enter(2);

    r.stream.send(TypeParam::endFrame("V-1", "1", end));
    expectEntry(r.tracker, 1, end, 0, "V-1");

    r.stream.send(TypeParam::fillFrame("V-2", "2", 1, 1, 3));
    r.stream.send(TypeParam::endFrame("V-2", "2", end));
    expectEntry(r.tracker, 2, end, 1, "V-2");
  }
}

// ----- The tracker is ahead of the event -----

TYPED_TEST(PrivateStreamTracker, AListenerFindsTheNewStateInTheTracker)
{
  constexpr OrderId kOrders = 400;
  StreamRig<TypeParam> r;
  std::atomic<int> behind{0};
  std::atomic<int> seen{0};
  r.events.setHook(
      [&](const OrderEvent& ev)
      {
        ++seen;
        const auto state = r.tracker.get(ev.order.id);
        const bool upToDate = state && state->exchangeOrderId == venueId(ev.order.id) &&
                              state->filled >= ev.order.filledQuantity &&
                              (!isEnd(ev.status) || state->status == ev.status);
        behind += !upToDate;
      });

  const auto ends = TypeParam::ends();
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    r.enter(id);
    const std::string ex = venueId(id);
    const std::string client = std::to_string(id);
    if (id % 2)
    {
      r.stream.send(TypeParam::openFrame(ex, client));
    }
    r.stream.send(TypeParam::fillFrame(ex, client, 1, 1, 3));
    if (id % 3)
    {
      r.stream.send(TypeParam::fillFrame(ex, client, 2, 3, 3));
    }
    else
    {
      r.stream.send(TypeParam::endFrame(ex, client, ends[id % ends.size()]));
    }
  }

  r.drain();
  EXPECT_GE(seen.load(), static_cast<int>(2 * kOrders));
  EXPECT_EQ(behind.load(), 0) << "an event came before the tracker knew";
  EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
}

// ----- Repeats -----

TYPED_TEST(PrivateStreamTracker, ARepeatedFrameChangesNothing)
{
  StreamRig<TypeParam> r;
  r.enter(7);
  const std::string first = TypeParam::fillFrame("V-7", "7", 1, 1, 3);
  const std::string second = TypeParam::fillFrame("V-7", "7", 1, 2, 3);

  r.stream.send(first);
  r.stream.send(first);
  expectEntry(r.tracker, 7, OrderEventStatus::PARTIALLY_FILLED, 1, "V-7");
  r.stream.send(second);
  r.stream.send(first);
  r.stream.send(second);
  expectEntry(r.tracker, 7, OrderEventStatus::PARTIALLY_FILLED, 2, "V-7");
  r.stream.send(TypeParam::openFrame("V-7", "7"));
  expectEntry(r.tracker, 7, OrderEventStatus::PARTIALLY_FILLED, 2, "V-7");
}

// Bybit reports one fill on two topics, in either order.
TEST(PrivateStreamTrackerBybit, OneFillOnBothTopicsCountsOnce)
{
  const auto order = [](const char* status, int total)
  {
    return BybitStream::orderFrame("V-7", "7", status, std::to_string(total));
  };
  const auto execution = [](int traded, int total)
  {
    return BybitStream::fillFrame("V-7", "7", traded, total, 3);
  };

  for (const bool orderFirst : {true, false})
  {
    SCOPED_TRACE(orderFirst ? "order, execution" : "execution, order");
    StreamRig<BybitStream> r;
    r.enter(7);
    const auto both = [&](const std::string& a, const std::string& b)
    {
      r.stream.send(orderFirst ? a : b);
      r.stream.send(orderFirst ? b : a);
    };

    both(order("PartiallyFilled", 1), execution(1, 1));
    expectEntry(r.tracker, 7, OrderEventStatus::PARTIALLY_FILLED, 1, "V-7");
    both(order("Filled", 3), execution(2, 3));
    expectEntry(r.tracker, 7, OrderEventStatus::FILLED, 3, "V-7");
  }
}

// ----- Orders that have ended -----

TYPED_TEST(PrivateStreamTracker, AnEndedOrderStaysAsItIs)
{
  const auto late = [](StreamRig<TypeParam>& r)
  {
    r.stream.send(TypeParam::openFrame("V-7", "7"));
    r.stream.send(TypeParam::fillFrame("V-7", "7", 1, 2, 3));
    r.stream.send(TypeParam::fillFrame("V-7", "7", 1, 3, 3));
    for (const OrderEventStatus end : TypeParam::ends())
    {
      r.stream.send(TypeParam::endFrame("V-7", "7", end));
    }
  };

  {
    SCOPED_TRACE("filled");
    StreamRig<TypeParam> r;
    r.enter(7);
    r.stream.send(TypeParam::fillFrame("V-7", "7", 3, 3, 3));
    late(r);
    expectEntry(r.tracker, 7, OrderEventStatus::FILLED, 3, "V-7");
  }
  {
    SCOPED_TRACE("rejected");
    StreamRig<TypeParam> r;
    r.enter(7, "V-7");
    ASSERT_TRUE(r.tracker.onRejected(7, "refused"));
    late(r);
    expectEntry(r.tracker, 7, OrderEventStatus::REJECTED, 0, "V-7");
  }
}

// ----- After the answer to a cancel -----

// The answer says that the venue took the request. The order can have filled by
// then, with the frames still on their way. The submit can be unanswered too:
// the cancel names the order by its client id.
TYPED_TEST(PrivateStreamTracker, FillsReachTheTrackerAfterTheAnswerToACancel)
{
  using Route = typename TypeParam::Route;
  for (const bool isSubmitAnswered : {true, false})
  {
    for (const bool isFull : {true, false})
    {
      SCOPED_TRACE(std::string(isSubmitAnswered ? "submit answered" : "submit unanswered") +
                   (isFull ? ", filled" : ", filled in part"));
      Rig<Route> r;
      PrivateStream<TypeParam> stream(r.registry, r.bus, &r.tracker);
      if (!isSubmitAnswered)
      {
        r.answerSubmit(1, held());
      }
      r.ex->submitOrder(sized(r, 1, 3));
      r.ex->cancelOrder(1);
      expectEntry(r.tracker, 1, OrderEventStatus::CANCELED, 0, isSubmitAnswered ? "EX-1" : "");

      stream.send(TypeParam::fillFrame("EX-1", "1", 1, 1, 3));
      expectEntry(r.tracker, 1, OrderEventStatus::CANCELED, 1, "EX-1");
      stream.send(isFull ? TypeParam::fillFrame("EX-1", "1", 2, 3, 3)
                         : TypeParam::endFrame("EX-1", "1", OrderEventStatus::CANCELED));

      const auto end = isFull ? OrderEventStatus::FILLED : OrderEventStatus::CANCELED;
      expectEntry(r.tracker, 1, end, isFull ? 3 : 1, "EX-1");
      if (!isSubmitAnswered)
      {
        ASSERT_TRUE(r.venue.answerHeld(answer(Route::accepted("EX-1"))));
        expectEntry(r.tracker, 1, end, isFull ? 3 : 1, "EX-1");
      }
    }
  }
}

// ----- Orders of others -----

TYPED_TEST(PrivateStreamTracker, AnUnknownOrderIsPublishedAndLeavesTheTrackerAlone)
{
  StreamRig<TypeParam> r;
  r.enter(7, "V-7");

  r.stream.send(TypeParam::openFrame("V-99", "99"));
  r.stream.send(TypeParam::fillFrame("V-99", "99", 1, 1, 3));
  r.stream.send(TypeParam::endFrame("V-99", "99", TypeParam::ends().front()));

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 3u);
  for (const OrderEvent& ev : events)
  {
    EXPECT_EQ(ev.order.id, 99u);
  }
  EXPECT_EQ(r.tracker.totalOrderCount(), 1u);
  expectEntry(r.tracker, 7, OrderEventStatus::SUBMITTED, 0, "V-7");
}

// An order placed by hand has no client id, and its venue id can look like one
// of our numbers.
TYPED_TEST(PrivateStreamTracker, AnOrderWithoutAClientIdIsNotMistakenForOurs)
{
  StreamRig<TypeParam> r;
  r.enter(7, "V-7");

  r.stream.send(TypeParam::fillFrame("7", "", 1, 1, 3));
  r.stream.send(TypeParam::endFrame("7", "", TypeParam::ends().front()));

  expectEntry(r.tracker, 7, OrderEventStatus::SUBMITTED, 0, "V-7");
}

// An order of an earlier run that used the same client id. Ours is known to the
// venue under another order id.
TYPED_TEST(PrivateStreamTracker, AnotherVenueOrderWithOurClientIdDoesNotEndOurs)
{
  StreamRig<TypeParam> r;
  r.enter(7, "V-7");

  r.stream.send(TypeParam::fillFrame("V-old", "7", 1, 1, 3));
  r.stream.send(TypeParam::endFrame("V-old", "7", TypeParam::ends().front()));

  expectEntry(r.tracker, 7, OrderEventStatus::SUBMITTED, 0, "V-7");
}

// ----- After a replace -----

// An amend at Bybit keeps orderLinkId, so the frames still carry the client id
// of the first order. The venue's total also counts what was filled before.
TEST(PrivateStreamTrackerBybit, FramesAfterAReplaceReachTheReplacement)
{
  for (const bool cancelled : {false, true})
  {
    SCOPED_TRACE(cancelled ? "canceled" : "filled");
    Rig<BybitRoute> r;
    PrivateStream<BybitStream> stream(r.registry, r.bus, &r.tracker);
    r.ex->submitOrder(sized(r, 1, 3));
    stream.send(BybitStream::fillFrame("EX-1", "1", 1, 1, 3));
    r.ex->replaceOrder(1, sized(r, 2, 3));
    ASSERT_TRUE(r.tracker.isActive(2));

    stream.send(BybitStream::fillFrame("EX-1", "1", 1, 2, 3));
    expectEntry(r.tracker, 2, OrderEventStatus::PARTIALLY_FILLED, 2, "EX-1");
    stream.send(cancelled ? BybitStream::endFrame("EX-1", "1", OrderEventStatus::CANCELED)
                          : BybitStream::fillFrame("EX-1", "1", 1, 3, 3));

    expectEntry(r.tracker, 2, cancelled ? OrderEventStatus::CANCELED : OrderEventStatus::FILLED,
                cancelled ? 2 : 3, "EX-1");
    EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::REPLACED);
    EXPECT_DOUBLE_EQ(r.tracker.get(1)->filled.toDouble(), 1);
  }
}

// Bitget cancels the first order, and what it had filled can come after the
// answer.
TEST(PrivateStreamTrackerBitget, FillsOfTheOldOrderReachItAfterTheAnswer)
{
  ReplaceRig<BitgetStream> r(3, 2, 3);
  r.accept("EX-2");

  r.send({BitgetStream::fillFrame("EX-1", "1", 1, 1, 3),
          BitgetStream::endFrame("EX-1", "1", OrderEventStatus::CANCELED)});

  expectEntry(r.tracker, 1, OrderEventStatus::REPLACED, 1, "EX-1");
  expectEntry(r.tracker, 2, OrderEventStatus::SUBMITTED, 0, "EX-2");
}

// ----- Before the answer to a replace -----

// The venue is done with a change before its answer is here, and the stream does
// not wait for the answer. A strategy's modify keeps the id of the order (1).
constexpr OrderId kNewIds[] = {2, 1};

// Bitget places another order. Its frames name an order the tracker has not
// heard of, by the client id that the request gave it.
TEST(PrivateStreamTrackerBitget, TheNewOrderIsReportedBeforeTheReplaceIsAnswered)
{
  using Frames = std::vector<std::string>;
  const auto cancel = [](const std::string& ex, const std::string& client)
  {
    return BitgetStream::endFrame(ex, client, OrderEventStatus::CANCELED);
  };
  struct Case
  {
    std::string name;
    std::function<Frames(const std::string&)> early;
    OrderEventStatus status;
    double filled;
    Frames late;
  };
  const Case cases[] = {
      {"filled at once",
       [&](const std::string& c)
       {
         return Frames{cancel("EX-1", "1"), BitgetStream::openFrame("EX-2", c),
                       BitgetStream::fillFrame("EX-2", c, 3, 3, 3)};
       },
       OrderEventStatus::FILLED,
       3,
       {}},
      {"filled in parts",
       [&](const std::string& c)
       {
         return Frames{cancel("EX-1", "1"), BitgetStream::fillFrame("EX-2", c, 1, 1, 3),
                       BitgetStream::fillFrame("EX-2", c, 2, 3, 3)};
       },
       OrderEventStatus::FILLED,
       3,
       {}},
      {"the end of the old order comes last",
       [&](const std::string& c)
       {
         return Frames{BitgetStream::openFrame("EX-2", c),
                       BitgetStream::fillFrame("EX-2", c, 3, 3, 3), cancel("EX-1", "1")};
       },
       OrderEventStatus::FILLED,
       3,
       {}},
      {"the end of the old order comes after the answer",
       [&](const std::string& c)
       {
         return Frames{BitgetStream::fillFrame("EX-2", c, 3, 3, 3)};
       },
       OrderEventStatus::FILLED,
       3,
       {cancel("EX-1", "1")}},
      {"filled in part",
       [&](const std::string& c)
       {
         return Frames{cancel("EX-1", "1"), BitgetStream::fillFrame("EX-2", c, 1, 1, 3)};
       },
       OrderEventStatus::PARTIALLY_FILLED,
       1,
       {}},
      {"canceled",
       [&](const std::string& c)
       {
         return Frames{cancel("EX-1", "1"), BitgetStream::fillFrame("EX-2", c, 1, 1, 3),
                       cancel("EX-2", c)};
       },
       OrderEventStatus::CANCELED,
       1,
       {}},
      {"only open",
       [&](const std::string& c)
       {
         return Frames{cancel("EX-1", "1"), BitgetStream::openFrame("EX-2", c)};
       },
       OrderEventStatus::SUBMITTED,
       0,
       {}},
      {"another order had the same client id",
       [&](const std::string& c)
       {
         return Frames{BitgetStream::fillFrame("V-old", c, 1, 1, 3), cancel("V-old", c)};
       },
       OrderEventStatus::SUBMITTED,
       0,
       {cancel("V-old", "1")}},
  };
  for (const Case& c : cases)
  {
    for (const OrderId newId : kNewIds)
    {
      SCOPED_TRACE(c.name + ", id " + std::to_string(newId));
      ReplaceRig<BitgetStream> r(3, newId, 3);
      const std::string client = r.newClientId();

      r.send(c.early(client));
      r.accept("EX-2");
      r.send(c.late);

      expectEntry(r.tracker, newId, c.status, c.filled, "EX-2");
      EXPECT_EQ(r.tracker.activeOrderCount(), isEnd(c.status) ? 0u : 1u);
      if (c.status == OrderEventStatus::PARTIALLY_FILLED)
      {
        r.stream.send(BitgetStream::fillFrame("EX-2", client, 2, 3, 3));
        expectEntry(r.tracker, newId, OrderEventStatus::FILLED, 3, "EX-2");
      }
    }
  }
}

// What the first order had filled is no part of the second one, and does not
// hide what that one fills.
TEST(PrivateStreamTrackerBitget, TheNewOrderCountsItsOwnFills)
{
  for (const bool early : {true, false})
  {
    for (const OrderId newId : kNewIds)
    {
      SCOPED_TRACE(std::string(early ? "before" : "after") + " the answer, id " +
                   std::to_string(newId));
      ReplaceRig<BitgetStream> r(3, newId, 3, {BitgetStream::fillFrame("EX-1", "1", 2, 2, 3)});
      const std::string client = r.newClientId();
      const std::string first = BitgetStream::fillFrame("EX-2", client, 1, 1, 3);

      if (early)
      {
        r.send({first});
        r.accept("EX-2");
      }
      else
      {
        r.accept("EX-2");
        r.send({first});
      }
      expectEntry(r.tracker, newId, OrderEventStatus::PARTIALLY_FILLED, 1, "EX-2");

      r.send({BitgetStream::fillFrame("EX-2", client, 2, 3, 3)});
      expectEntry(r.tracker, newId, OrderEventStatus::FILLED, 3, "EX-2");
      EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
    }
  }
}

// The submit has no answer yet either, so the tracker does not know which of the
// two orders at the venue is the first.
TEST(PrivateStreamTrackerBitget, TheNewOrderIsReportedWhileTheOldOneHasNoVenueId)
{
  const std::string end = BitgetStream::endFrame("EX-1", "1", OrderEventStatus::CANCELED);
  for (const OrderId newId : kNewIds)
  {
    for (const bool endFirst : {true, false})
    {
      SCOPED_TRACE("id " + std::to_string(newId) + (endFirst ? ", end first" : ", fill first"));
      Rig<BitgetRoute> r;
      PrivateStream<BitgetStream> stream(r.registry, r.bus, &r.tracker);
      r.answerSubmit(1, held());
      r.answerPath(BitgetRoute::kReplacePath, answer(BitgetRoute::accepted("EX-2")));
      r.setProbe(
          [&](const Request& request)
          {
            if (request.path == BitgetRoute::kReplacePath)
            {
              const std::string fill = BitgetStream::fillFrame(
                  "EX-2", request.field("newClientOid").value_or(""), 3, 3, 3);
              stream.send(endFirst ? end : fill);
              stream.send(endFirst ? fill : end);
            }
          });
      r.ex->submitOrder(sized(r, 1, 3));

      r.ex->replaceOrder(1, sized(r, newId, 3));

      expectEntry(r.tracker, newId, OrderEventStatus::FILLED, 3, "EX-2");
      EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
      ASSERT_TRUE(r.venue.answerHeld(answer(BitgetRoute::accepted("EX-1"))));
      expectEntry(r.tracker, newId, OrderEventStatus::FILLED, 3, "EX-2");
    }
  }
}

TEST(PrivateStreamTrackerBitget, ARefusedReplaceLeavesTheOrderAsItIs)
{
  for (const OrderId newId : kNewIds)
  {
    for (const Reply& refusal :
         {answer(BitgetRoute::refused()), error("HTTP 400: " + BitgetRoute::refused())})
    {
      SCOPED_TRACE("id " + std::to_string(newId) + ", " + refusal.text);
      ReplaceRig<BitgetStream> r(3, newId, 3);

      ASSERT_TRUE(r.venue.answerHeld(refusal));
      expectEntry(r.tracker, 1, OrderEventStatus::SUBMITTED, 0, "EX-1");

      // Another order had the same client id.
      r.send({BitgetStream::fillFrame("EX-2", r.newClientId(), 3, 3, 3)});
      expectEntry(r.tracker, 1, OrderEventStatus::SUBMITTED, 0, "EX-1");
      EXPECT_EQ(r.tracker.totalOrderCount(), 1u);

      r.ex->replaceOrder(1, sized(r, newId, 3));
      r.accept("EX-3");
      expectEntry(r.tracker, newId, OrderEventStatus::SUBMITTED, 0, "EX-3");
    }
  }
}

// Bybit changes the order itself. Until the answer the tracker has the old size,
// and what fills in the meantime can reach it with the order still open.
TEST(PrivateStreamTrackerBybit, TheOrderFillsBeforeTheAmendIsAnswered)
{
  const auto fill = [](int traded, int total, int size)
  {
    return BybitStream::fillFrame("EX-1", "1", traded, total, size);
  };
  const auto order = [](const char* status, const char* total)
  {
    return BybitStream::orderFrame("EX-1", "1", status, total);
  };
  struct Case
  {
    std::string name;
    double size;
    double newSize;
    std::vector<std::string> before;
    std::vector<std::string> early;
    OrderEventStatus status;
    double filled;
  };
  const Case cases[] = {
      {"up, filled in parts",
       1,
       2,
       {},
       {fill(1, 1, 2), fill(1, 2, 2)},
       OrderEventStatus::FILLED,
       2},
      {"up, filled at once", 1, 2, {}, {fill(2, 2, 2)}, OrderEventStatus::FILLED, 2},
      {"up, filled to the old size",
       1,
       3,
       {},
       {fill(1, 1, 3)},
       OrderEventStatus::PARTIALLY_FILLED,
       1},
      {"up, filled past the old size",
       1,
       3,
       {},
       {fill(1, 1, 3), fill(1, 2, 3)},
       OrderEventStatus::PARTIALLY_FILLED,
       2},
      {"up, filled past the old size, then canceled",
       1,
       3,
       {},
       {fill(1, 1, 3), fill(1, 2, 3),
        BybitStream::endFrame("EX-1", "1", OrderEventStatus::CANCELED)},
       OrderEventStatus::CANCELED,
       2},
      {"down to what it has filled",
       3,
       1,
       {fill(1, 1, 3)},
       {order("Filled", "1")},
       OrderEventStatus::FILLED,
       1},
      // The answer says only that the request was taken.
      {"up, but it had filled at the old size",
       1,
       2,
       {},
       {fill(1, 1, 1)},
       OrderEventStatus::FILLED,
       1},
      {"the venue refused the order itself",
       1,
       2,
       {},
       {BybitStream::endFrame("EX-1", "1", OrderEventStatus::REJECTED)},
       OrderEventStatus::REJECTED,
       0},
  };
  for (const Case& c : cases)
  {
    for (const OrderId newId : kNewIds)
    {
      SCOPED_TRACE(c.name + ", id " + std::to_string(newId));
      ReplaceRig<BybitStream> r(c.size, newId, c.newSize, c.before);

      r.send(c.early);
      EXPECT_EQ(r.tracker.isActive(1), !isEnd(c.status)) << "before the answer";
      r.accept("EX-1");

      // An order that is over by then keeps its id.
      expectEntry(r.tracker, isEnd(c.status) ? 1 : newId, c.status, c.filled, "EX-1");
      EXPECT_EQ(r.tracker.activeOrderCount(), isEnd(c.status) ? 0u : 1u);
      if (c.status == OrderEventStatus::PARTIALLY_FILLED)
      {
        r.stream.send(fill(3 - static_cast<int>(c.filled), 3, 3));
        expectEntry(r.tracker, newId, OrderEventStatus::FILLED, 3, "EX-1");
      }
    }
  }
}

// The answer renames the order while the last fill of it is on its way in.
TYPED_TEST(PrivateStreamTracker, TheLastFillAndTheAnswerToAReplaceComeTogether)
{
  using Route = typename TypeParam::Route;
  constexpr OrderId kOrders = 4000;
  const bool kept = Route::kKeepsClientIdOnReplace;
  for (const bool sameId : {false, true})
  {
    SCOPED_TRACE(sameId ? "the same id" : "a new id");
    Rig<Route> r;
    PrivateStream<TypeParam> stream(r.registry, r.bus, &r.tracker);
    r.answerPath(Route::kReplacePath, held());
    std::string client;
    r.setProbe(
        [&](const Request& request)
        {
          if (const auto named = request.field("newClientOid"))
          {
            client = *named;
          }
        });
    std::barrier<> sync(2);
    std::string frame;
    std::thread feed(
        [&]
        {
          for (OrderId i = 0; i < kOrders; ++i)
          {
            sync.arrive_and_wait();
            stream.send(frame);
            sync.arrive_and_wait();
          }
        });
    OrderId stale = 0;
    for (OrderId i = 0; i < kOrders; ++i)
    {
      const OrderId first = 2 * i + 1;
      const OrderId second = sameId ? first : first + 1;
      r.ex->submitOrder(sized(r, first, 3));
      client = std::to_string(first);
      r.ex->replaceOrder(first, sized(r, second, 3));
      const std::string ex = kept ? "EX-" + std::to_string(first) : "NEW-" + std::to_string(first);
      frame = TypeParam::fillFrame(ex, client, 3, 3, 3);

      sync.arrive_and_wait();
      const bool answered = r.venue.answerHeld(answer(Route::accepted(ex)));
      sync.arrive_and_wait();

      EXPECT_TRUE(answered);
      // An order that is over before its amend keeps its id.
      const bool isOver = r.tracker.getStatus(second) == OrderEventStatus::FILLED ||
                          (kept && r.tracker.getStatus(first) == OrderEventStatus::FILLED);
      stale += !isOver || r.tracker.activeOrderCount() != 0;
      r.tracker.pruneTerminal();
    }
    feed.join();
    EXPECT_EQ(stale, 0u) << "orders that are over and still open in the tracker";
  }
}

// ----- With and without the tracker -----

TYPED_TEST(PrivateStreamTracker, TheEventsAreTheSameWithoutATracker)
{
  const auto publishedWith = [](bool tracker)
  {
    StreamRig<TypeParam> r(tracker);
    r.enter(1);
    r.enter(2);
    r.stream.send(TypeParam::openFrame("V-1", "1"));
    r.stream.send(TypeParam::fillFrame("V-1", "1", 1, 1, 3));
    r.stream.send(TypeParam::fillFrame("V-1", "1", 1, 1, 3));
    r.stream.send(TypeParam::fillFrame("V-1", "1", 2, 3, 3));
    r.stream.send(TypeParam::openFrame("V-2", "2"));
    r.stream.send(TypeParam::endFrame("V-2", "2", TypeParam::ends().front()));
    r.stream.send(TypeParam::fillFrame("V-3", "3", 3, 3, 3));
    r.stream.send(TypeParam::fillFrame("40004", "", 3, 3, 3));

    std::vector<std::tuple<OrderEventStatus, OrderId, double, double, double, std::string>> out;
    for (const OrderEvent& ev : r.drain())
    {
      out.emplace_back(ev.status, ev.order.id, ev.order.filledQuantity.toDouble(),
                       ev.fillQty.toDouble(), ev.fillPrice.toDouble(), ev.rejectReason);
    }
    if (!tracker)
    {
      EXPECT_EQ(r.tracker.activeOrderCount(), 2u) << "nobody was to tell this tracker";
    }
    return out;
  };

  const auto without = publishedWith(false);
  EXPECT_GE(without.size(), 7u);
  EXPECT_EQ(publishedWith(true), without);
}

// More orders than the tracker holds, each filled before the next one.
TYPED_TEST(PrivateStreamTracker, FilledOrdersMakeRoomForNewOnes)
{
  using Route = typename TypeParam::Route;
  constexpr OrderId kOrders = 5000;
  constexpr std::size_t kCapacity = 4096;
  for (const bool withTracker : {true, false})
  {
    SCOPED_TRACE(withTracker ? "with setOrderTracker" : "without setOrderTracker");
    Rig<Route> r(kCapacity);
    PrivateStream<TypeParam> stream(r.registry, r.bus, withTracker ? &r.tracker : nullptr);
    for (OrderId id = 1; id <= kOrders; ++id)
    {
      Order o = r.order(id);
      o.quantity = Quantity::fromDouble(3);
      Route::submit(*r.ex, o);
      if (r.tracker.exists(id))
      {
        stream.send(TypeParam::fillFrame("EX-" + std::to_string(id), std::to_string(id), 3, 3, 3));
      }
    }

    std::size_t rejected = 0;
    for (const OrderEvent& ev : r.drain())
    {
      rejected += ev.status == OrderEventStatus::REJECTED;
    }
    EXPECT_EQ(rejected, withTracker ? 0 : kOrders - kCapacity);
    EXPECT_EQ(r.posts(Route::kPlacePath).size(), withTracker ? kOrders : kCapacity);
  }
}

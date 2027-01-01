/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Bybit and Bitget executors enter an order in the tracker right before its
 * request leaves. Covered here, on every way to place an order: what the tracker
 * holds at that moment and after the answer, refusals of the executor and of the
 * venue, a taken order id, a full tracker, cancels and replaces sent before and
 * after the venue has answered, and the id a replacement may have.
 */

#include "fake_venue.h"

#include <gtest/gtest.h>

#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

void expectSameEntry(const std::optional<OrderState>& now, const std::optional<OrderState>& before)
{
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(now.has_value());
  EXPECT_EQ(now->status, before->status);
  EXPECT_EQ(now->exchangeOrderId, before->exchangeOrderId);
  EXPECT_EQ(now->clientOrderId, before->clientOrderId);
  EXPECT_EQ(now->filled, before->filled);
  EXPECT_EQ(now->localOrder.quantity, before->localOrder.quantity);
  EXPECT_EQ(now->localOrder.price, before->localOrder.price);
  EXPECT_EQ(now->createdAt, before->createdAt);
}

template <typename Route>
Order orderOf(const Rig<Route>& r, OrderId id, double price, double quantity)
{
  Order o = r.order(id);
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(quantity);
  return o;
}

template <typename Route>
void expectNothingRefused(Rig<Route>& r)
{
  for (const OrderEvent& ev : r.drain())
  {
    EXPECT_NE(ev.status, OrderEventStatus::REJECTED) << ev.rejectReason;
    EXPECT_NE(ev.status, OrderEventStatus::REPLACE_REJECTED) << ev.rejectReason;
  }
}

}  // namespace

template <typename Route>
class OrderKnownWhenSent : public ::testing::Test
{
};

using Routes = ::testing::Types<BybitRoute, BitgetRoute, BitgetPlanRoute, BitgetLeverageRoute,
                                BitgetTpslRoute>;
TYPED_TEST_SUITE(OrderKnownWhenSent, Routes);

// ----- The tracker at the moment the request leaves -----

TYPED_TEST(OrderKnownWhenSent, TheTrackerHasTheOrderLiveBeforeTheRequestLeaves)
{
  Rig<TypeParam> r;
  std::optional<OrderState> atSend;
  r.setProbe(
      [&](const Request& request)
      {
        if (request.path == TypeParam::kPlacePath)
        {
          atSend = r.tracker.get(7);
        }
      });

  r.submit(7);

  const auto sent = r.posts(TypeParam::kPlacePath);
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(sent[0].field(TypeParam::kClientIdField), "7");
  ASSERT_TRUE(atSend.has_value()) << "the order left before the tracker had it";
  EXPECT_FALSE(atSend->isTerminal());
  EXPECT_EQ(atSend->clientOrderId, "7");
  EXPECT_EQ(atSend->exchangeOrderId, "");
  EXPECT_EQ(atSend->localOrder.id, 7u);
  EXPECT_EQ(atSend->localOrder.symbol, r.sym);
}

TYPED_TEST(OrderKnownWhenSent, TheAnswerAddsTheVenuesIdAndPublishesNothing)
{
  for (const bool inside : {true, false})
  {
    SCOPED_TRACE(inside ? "answered inside post()" : "answered later");
    Rig<TypeParam> r;
    const Reply accepted = answer(TypeParam::accepted("EX-7"));
    r.answerSubmit(7, inside ? accepted : later(accepted));

    r.submit(7);

    ASSERT_TRUE(r.gotExchangeId(7, "EX-7"));
    EXPECT_TRUE(r.tracker.isActive(7));
    EXPECT_EQ(r.tracker.get(7)->clientOrderId, "7");
    EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId("EX-7"), std::make_optional<OrderId>(7));
    r.passRounds();
    EXPECT_TRUE(r.drain().empty());
    EXPECT_TRUE(r.lookups(7).empty()) << "an accepted order needs no question";
  }
}

// ----- Refused before it is sent -----

TYPED_TEST(OrderKnownWhenSent, AnOrderTheExecutorRefusesIsNotSentAndNotTracked)
{
  Rig<TypeParam> r;
  Order offTick = r.order(1);
  TypeParam::misprice(offTick);
  Order unknownSymbol = r.order(2);
  unknownSymbol.symbol = 999;

  TypeParam::submit(*r.ex, offTick);
  TypeParam::submit(*r.ex, unknownSymbol);

  expectOnly(r.eventsOf(1), OrderEventStatus::REJECTED, 1, "off_tick");
  expectOnly(r.eventsOf(2), OrderEventStatus::REJECTED, 2, "");
  EXPECT_EQ(r.venue.count(), 0u);
  EXPECT_FALSE(r.tracker.exists(1));
  EXPECT_FALSE(r.tracker.exists(2));
}

TYPED_TEST(OrderKnownWhenSent, AnOrderTheExecutorRefusesLeavesTheHolderOfItsIdAlone)
{
  Rig<TypeParam> r;
  r.submit(1);
  const auto before = r.tracker.get(1);
  const std::size_t sent = r.venue.count();
  Order offTick = r.order(1);
  TypeParam::misprice(offTick);
  Order unknownSymbol = r.order(1);
  unknownSymbol.symbol = 999;

  TypeParam::submit(*r.ex, offTick);
  TypeParam::submit(*r.ex, unknownSymbol);

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].status, OrderEventStatus::REJECTED);
  EXPECT_EQ(events[1].status, OrderEventStatus::REJECTED);
  EXPECT_EQ(r.venue.count(), sent);
  expectSameEntry(r.tracker.get(1), before);
}

// ----- Refused by the venue -----

TYPED_TEST(OrderKnownWhenSent, ARefusalOfTheVenueIsPublishedOnceAndClosesTheEntry)
{
  const std::string body = TypeParam::refused();
  const std::string text = TypeParam::kRefusalText;
  struct Case
  {
    Reply reply;
    std::string reason;
  };
  const std::vector<Case> cases = {
      {answer(body), text},
      {later(answer(body)), text},
      {later(error("HTTP 400: " + body)), text},
      {later(error("HTTP 400: Bad Request")), "Bad Request"},
      {later(error("HTTP 401: Unauthorized")), "Unauthorized"},
      {later(error("HTTP 403: <html>access too frequent</html>")), "access too frequent"},
      {later(error("HTTP 404: ")), "404"},
      {later(error("HTTP 429: Too Many Requests")), "Too Many Requests"},
  };

  Rig<TypeParam> r;
  OrderId id = 0;
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.reply.text + (c.reply.when == Reply::When::Inside ? " (inside post)" : ""));
    r.answerSubmit(++id, c.reply);
    r.submit(id);
    ASSERT_TRUE(r.gotEvent(id));
    r.passRounds();
    expectOnly(r.eventsOf(id), OrderEventStatus::REJECTED, id, c.reason);
    EXPECT_EQ(r.tracker.getStatus(id), OrderEventStatus::REJECTED);
    EXPECT_TRUE(r.lookups(id).empty()) << "the venue has answered already";
  }
}

// The venue has seen this client order id before, so it did not take this order.
TYPED_TEST(OrderKnownWhenSent, AVenueThatHasSeenTheIdRefuses)
{
  Rig<TypeParam> r;
  OrderId id = 0;
  for (const std::string& code : TypeParam::repeatCodes())
  {
    SCOPED_TRACE(code);
    r.answerSubmit(++id, later(answer(TypeParam::code(code, "duplicate client order id"))));
    r.submit(id);
    ASSERT_TRUE(r.gotEvent(id));
    r.passRounds();
    expectOnly(r.eventsOf(id), OrderEventStatus::REJECTED, id, "duplicate client order id");
    EXPECT_TRUE(r.lookups(id).empty());
  }
}

// An error that says the request never left, or that post() itself reports, is a
// refusal: there is nothing to ask the venue about.
TYPED_TEST(OrderKnownWhenSent, ARequestThatNeverLeftIsRefusedWithoutAQuestion)
{
  const std::vector<Reply> replies = {
      later(error("request not sent: Transport stopped")),
      error("request not sent: queue full"),
      error("Couldn't connect to server"),
      error("Operation timed out"),
  };

  Rig<TypeParam> r;
  OrderId id = 0;
  for (const Reply& reply : replies)
  {
    SCOPED_TRACE(reply.text);
    r.answerSubmit(++id, reply);
    r.submit(id);
    ASSERT_TRUE(r.gotEvent(id));
    r.passRounds();
    expectOnly(r.eventsOf(id), OrderEventStatus::REJECTED, id, reply.text);
    EXPECT_EQ(r.tracker.getStatus(id), OrderEventStatus::REJECTED);
    EXPECT_TRUE(r.lookups(id).empty());
  }
}

// ----- A taken id, a full tracker -----

TYPED_TEST(OrderKnownWhenSent, ATakenIdIsRefusedAndItsHolderIsUntouched)
{
  const std::vector<std::pair<const char*, std::function<void(Rig<TypeParam>&)>>> holders = {
      {"live",
       [](Rig<TypeParam>& r)
       {
         r.submit(1);
       }},
      {"not answered yet",
       [](Rig<TypeParam>& r)
       {
         r.answerSubmit(1, held());
         r.submit(1);
       }},
      {"filled",
       [](Rig<TypeParam>& r)
       {
         r.submit(1);
         ASSERT_TRUE(r.tracker.onFilled(1, r.tracker.get(1)->localOrder.quantity));
       }},
      {"canceled",
       [](Rig<TypeParam>& r)
       {
         r.submit(1);
         ASSERT_TRUE(r.tracker.onCanceled(1));
       }},
      {"expired",
       [](Rig<TypeParam>& r)
       {
         r.submit(1);
         ASSERT_TRUE(r.tracker.onExpired(1));
       }},
  };

  for (const auto& [name, enter] : holders)
  {
    SCOPED_TRACE(name);
    Rig<TypeParam> r;
    enter(r);
    const auto before = r.tracker.get(1);
    const std::size_t sent = r.venue.count();
    Order again = r.order(1);
    again.quantity = Quantity::fromDouble(0.05);

    TypeParam::submit(*r.ex, again);

    expectOnly(r.drain(), OrderEventStatus::REJECTED, 1, "duplicate_order_id");
    EXPECT_EQ(r.venue.count(), sent) << "nothing may be sent for a taken id";
    expectSameEntry(r.tracker.get(1), before);
  }
}

TYPED_TEST(OrderKnownWhenSent, TheIdOfARefusedOrderCanBeSentAgain)
{
  Rig<TypeParam> r;
  r.answerSubmit(1, answer(TypeParam::refused()));
  r.submit(1);
  ASSERT_EQ(r.tracker.getStatus(1), OrderEventStatus::REJECTED);

  r.answerSubmit(1, answer(TypeParam::accepted("EX-second")));
  r.submit(1);

  EXPECT_EQ(r.posts(TypeParam::kPlacePath).size(), 2u);
  EXPECT_TRUE(r.tracker.isActive(1));
  EXPECT_EQ(r.exchangeId(1), "EX-second");
  EXPECT_EQ(r.drain().size(), 1u) << "only the refusal of the first one";
}

// A strategy may answer the rejection with a new order under the same id.
TYPED_TEST(OrderKnownWhenSent, TheIdCanBeSentAgainFromTheRejectionItself)
{
  Rig<TypeParam> r;
  r.answerSubmit(1, later(answer(TypeParam::refused())));
  r.events.setHook(
      [&](const OrderEvent& ev)
      {
        if (ev.status == OrderEventStatus::REJECTED && r.posts(TypeParam::kPlacePath).size() == 1)
        {
          r.answerSubmit(1, answer(TypeParam::accepted("EX-second")));
          r.submit(1);
        }
      });

  r.submit(1);

  ASSERT_TRUE(r.gotExchangeId(1, "EX-second"));
  EXPECT_TRUE(r.tracker.isActive(1));
  EXPECT_EQ(r.drain().size(), 1u);
}

TYPED_TEST(OrderKnownWhenSent, AFullTrackerRefusesAndNothingIsSent)
{
  Rig<TypeParam> r(2);
  r.submit(1);
  r.submit(2);
  const auto first = r.tracker.get(1);
  const auto second = r.tracker.get(2);
  const std::size_t sent = r.venue.count();

  r.submit(3);

  const auto events = r.drain();
  expectOnly(events, OrderEventStatus::REJECTED, 3, "");
  EXPECT_FALSE(events[0].rejectReason.empty());
  EXPECT_EQ(events[0].rejectReason.find("duplicate"), std::string::npos) << events[0].rejectReason;
  EXPECT_EQ(r.venue.count(), sent) << "nothing may be sent for an order nobody would track";
  EXPECT_FALSE(r.tracker.exists(3));
  expectSameEntry(r.tracker.get(1), first);
  expectSameEntry(r.tracker.get(2), second);

  ASSERT_TRUE(r.tracker.onCanceled(1));
  r.submit(4);
  EXPECT_TRUE(r.tracker.isActive(4)) << "an order that has ended makes room";
}

// ----- Cancel -----

TYPED_TEST(OrderKnownWhenSent, ACancelBeforeTheAnswerNamesTheOrderByItsOwnId)
{
  Rig<TypeParam> r;
  r.answerSubmit(1, held());
  r.submit(1);

  r.ex->cancelOrder(1);

  const auto cancels = r.cancels();
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].body.find("\"1\""), std::string::npos) << cancels[0].body;
  EXPECT_EQ(cancels[0].body.find("EX-"), std::string::npos) << cancels[0].body;
  EXPECT_NE(cancels[0].body.find(TypeParam::kCancelClientIdField), std::string::npos)
      << cancels[0].body;
  EXPECT_FALSE(r.tracker.isActive(1));

  // The answer to the submit comes after the cancel was taken.
  ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted("EX-1"))));
  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
}

TYPED_TEST(OrderKnownWhenSent, ACancelAfterTheAnswerNamesTheOrderByTheVenuesId)
{
  Rig<TypeParam> r;
  r.submit(1);

  r.ex->cancelOrder(1);

  const auto cancels = r.cancels();
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].body.find("\"EX-1\""), std::string::npos) << cancels[0].body;
  EXPECT_NE(cancels[0].body.find("\"orderId\""), std::string::npos) << cancels[0].body;
  EXPECT_FALSE(r.tracker.isActive(1));
}

TYPED_TEST(OrderKnownWhenSent, ACancelGoesToTheEndpointThatTakesTheOrder)
{
  if constexpr (std::is_same_v<TypeParam, BitgetTpslRoute>)
  {
    GTEST_SKIP() << "the stop-loss and take-profit of a position are cancelled at the endpoint of "
                    "ordinary orders, which refuses them";
  }
  Rig<TypeParam> r;
  r.submit(1);
  r.answerSubmit(2, held());
  r.submit(2);

  r.ex->cancelOrder(1);
  r.ex->cancelOrder(2);

  const auto cancels = r.cancels();
  ASSERT_EQ(cancels.size(), 2u);
  EXPECT_EQ(cancels[0].path, TypeParam::kCancelPath);
  EXPECT_EQ(cancels[1].path, TypeParam::kCancelPath);
}

TYPED_TEST(OrderKnownWhenSent, ACancelTheVenueRefusesLeavesTheUnansweredOrderLive)
{
  Rig<TypeParam> r;
  r.answerSubmit(1, held());
  r.answerCancel(answer(TypeParam::refused()));
  r.submit(1);

  r.ex->cancelOrder(1);

  expectOnly(r.drain(), OrderEventStatus::REJECTED, 1, "cancel rejected: ");
  EXPECT_TRUE(r.tracker.isActive(1));
  ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted("EX-1"))));
  EXPECT_EQ(r.exchangeId(1), "EX-1");
}

TYPED_TEST(OrderKnownWhenSent, ACancelOfAnUnknownOrderIsRefusedWithoutARequest)
{
  Rig<TypeParam> r;

  r.ex->cancelOrder(77);

  expectOnly(r.drain(), OrderEventStatus::REJECTED, 77, "cancel rejected: unknown_order");
  EXPECT_EQ(r.venue.count(), 0u);
  EXPECT_FALSE(r.tracker.exists(77));
}

// ----- Replace -----

template <typename Route>
class ReplaceKnownWhenSent : public ::testing::Test
{
};

using ReplaceRoutes = ::testing::Types<BybitRoute, BitgetRoute>;
TYPED_TEST_SUITE(ReplaceKnownWhenSent, ReplaceRoutes);

TYPED_TEST(ReplaceKnownWhenSent, AReplaceBeforeTheAnswerNamesTheOrderByItsOwnId)
{
  Rig<TypeParam> r;
  r.answerSubmit(1, held());
  r.submit(1);

  r.ex->replaceOrder(1, r.order(2));

  const auto replaces = r.posts(TypeParam::kReplacePath);
  ASSERT_EQ(replaces.size(), 1u);
  EXPECT_EQ(replaces[0].field(TypeParam::kClientIdField), "1");
  EXPECT_EQ(replaces[0].body.find("EX-"), std::string::npos) << replaces[0].body;
}

TYPED_TEST(ReplaceKnownWhenSent, AReplaceAfterTheAnswerNamesTheOrderByTheVenuesId)
{
  Rig<TypeParam> r;
  r.submit(1);

  r.ex->replaceOrder(1, r.order(2));

  const auto replaces = r.posts(TypeParam::kReplacePath);
  ASSERT_EQ(replaces.size(), 1u);
  EXPECT_EQ(replaces[0].field("orderId"), "EX-1");
}

TYPED_TEST(ReplaceKnownWhenSent, AReplaceOfAnUnknownOrderIsRefusedWithoutARequest)
{
  Rig<TypeParam> r;

  r.ex->replaceOrder(77, r.order(78));

  const auto events = r.drain();
  expectOnly(events, OrderEventStatus::REPLACE_REJECTED, 77, "unknown_order");
  EXPECT_EQ(events[0].newOrder.id, 78u);
  EXPECT_EQ(events[0].newOrder.quantity, r.order(78).quantity);
  EXPECT_EQ(r.venue.count(), 0u);
  EXPECT_FALSE(r.tracker.exists(77));
  EXPECT_FALSE(r.tracker.exists(78));
}

// An amend at Bybit keeps the venue's id and the client id of the first order; a
// modify at Bitget gives both anew. The replacement is cancelled by what the
// venue knows it as.
TYPED_TEST(ReplaceKnownWhenSent, TheReplacementHoldsTheIdsTheVenueKnowsItBy)
{
  for (const bool answered : {true, false})
  {
    SCOPED_TRACE(answered ? "after the answer" : "before the answer");
    Rig<TypeParam> r;
    if (!answered)
    {
      r.answerSubmit(1, held());
    }
    r.submit(1);

    r.ex->replaceOrder(1, r.order(2));
    r.ex->replaceOrder(2, r.order(3));

    const bool kept = TypeParam::kKeepsClientIdOnReplace;
    ASSERT_TRUE(r.tracker.isActive(3));
    EXPECT_FALSE(r.tracker.isActive(1));
    EXPECT_FALSE(r.tracker.isActive(2));
    EXPECT_EQ(r.exchangeId(3), kept ? "EX-1" : "EX-3");
    EXPECT_EQ(r.tracker.get(3)->clientOrderId, kept ? "1" : "3");

    r.ex->cancelOrder(3);
    const auto cancels = r.cancels();
    ASSERT_EQ(cancels.size(), 1u);
    EXPECT_EQ(cancels[0].field("orderId"), kept ? "EX-1" : "EX-3");
    EXPECT_EQ(r.tracker.getStatus(3), OrderEventStatus::CANCELED);
    for (const OrderEvent& ev : r.drain())
    {
      EXPECT_NE(ev.status, OrderEventStatus::REJECTED) << ev.rejectReason;
      EXPECT_NE(ev.status, OrderEventStatus::REPLACE_REJECTED) << ev.rejectReason;
    }
  }
}

// The order is known under its new id. Bybit would take an amend sent for the old
// one and change it there.
TYPED_TEST(ReplaceKnownWhenSent, AReplacedOrderIsNotReplacedAgain)
{
  for (const OrderId newId : {OrderId{1}, OrderId{2}, OrderId{3}})
  {
    SCOPED_TRACE("new id " + std::to_string(newId));
    Rig<TypeParam> r;
    r.submit(1);
    r.ex->replaceOrder(1, orderOf(r, 2, 60000.2, 0.02));
    ASSERT_TRUE(r.tracker.isActive(2));
    const auto first = r.tracker.get(1);
    const auto second = r.tracker.get(2);
    const std::size_t sent = r.venue.count();
    const std::size_t published = r.drain().size();

    r.ex->replaceOrder(1, orderOf(r, newId, 60000.3, 0.03));

    auto events = r.drain();
    events.erase(events.begin(), events.begin() + static_cast<std::ptrdiff_t>(published));
    expectOnly(events, OrderEventStatus::REPLACE_REJECTED, 1, "unknown_order");
    EXPECT_EQ(r.venue.count(), sent);
    expectSameEntry(r.tracker.get(1), first);
    expectSameEntry(r.tracker.get(2), second);
    EXPECT_FALSE(r.tracker.exists(3));

    r.ex->replaceOrder(2, orderOf(r, 3, 60000.3, 0.03));
    EXPECT_EQ(r.venue.count(), sent + 1);
    EXPECT_TRUE(r.tracker.isActive(3));
  }
}

// The answer to a cancel says that the request was taken, not that the order is
// gone, so the venue decides.
TEST(ReplaceKnownWhenSentBybit, AReplaceAfterACancelIsSent)
{
  Rig<BybitRoute> r;
  r.submit(1);
  r.ex->cancelOrder(1);
  ASSERT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
  const std::size_t sent = r.venue.count();

  r.ex->replaceOrder(1, orderOf(r, 2, 60000.2, 0.02));

  EXPECT_EQ(r.venue.count(), sent + 1);
}

// Both amends are sent before the first is answered, and the venue takes both.
// It has one order, and the values of the second amend.
TEST(ReplaceKnownWhenSentBybit, TwoReplacesOnTheirWayLeaveOneOrder)
{
  for (const OrderId firstId : {OrderId{2}, OrderId{1}})
  {
    SCOPED_TRACE("first id " + std::to_string(firstId));
    Rig<BybitRoute> r;
    r.answerPath(BybitRoute::kReplacePath, held());
    r.submit(1);
    r.ex->replaceOrder(1, orderOf(r, firstId, 60000.2, 0.02));
    r.ex->replaceOrder(1, orderOf(r, 3 - firstId, 60000.3, 0.03));

    ASSERT_TRUE(r.venue.answerHeld(answer(BybitRoute::accepted("EX-1"))));
    ASSERT_TRUE(r.venue.answerHeld(answer(BybitRoute::accepted("EX-1"))));

    EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::REPLACED);
    ASSERT_TRUE(r.tracker.isActive(2));
    EXPECT_EQ(r.tracker.activeOrderCount(), 1u);
    EXPECT_EQ(r.tracker.get(2)->localOrder.price, Price::fromDouble(60000.3));
    EXPECT_EQ(r.tracker.get(2)->localOrder.quantity, Quantity::fromDouble(0.03));
    EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId("EX-1"), std::make_optional<OrderId>(2));
    expectNothingRefused(r);

    r.ex->cancelOrder(2);
    ASSERT_EQ(r.cancels().size(), 1u);
    EXPECT_EQ(r.cancels()[0].field("orderId"), "EX-1");
    EXPECT_EQ(r.tracker.activeOrderCount(), 0u);
  }
}

// The amend answer carries no order id: the client id the venue still knows is
// the one of the first order.
TEST(ReplaceKnownWhenSentBybit, AReplacementWithoutAVenueIdIsCancelledByTheFirstClientId)
{
  Rig<BybitRoute> r;
  r.answerSubmit(1, held());
  r.answerPath(BybitRoute::kReplacePath, answer(BybitRoute::code("0", "OK")));
  r.submit(1);

  r.ex->replaceOrder(1, r.order(2));
  ASSERT_TRUE(r.tracker.isActive(2));
  EXPECT_EQ(r.tracker.get(2)->clientOrderId, "1");
  r.ex->cancelOrder(2);

  const auto cancels = r.posts(BybitRoute::kCancelPath);
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_EQ(cancels[0].field("orderLinkId"), "1");
}

// The answer to the submit arrives when the order has been replaced already.
TYPED_TEST(ReplaceKnownWhenSent, ALateAnswerToTheSubmitDoesNotDisturbTheReplacement)
{
  Rig<TypeParam> r;
  r.answerSubmit(1, held());
  r.submit(1);
  r.ex->replaceOrder(1, r.order(2));
  const auto before = r.tracker.get(2);

  ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted("EX-1"))));

  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::REPLACED);
  expectSameEntry(r.tracker.get(2), before);
  EXPECT_TRUE(r.tracker.isActive(2));

  // An amended order has one id at the venue, and it is the live order's now.
  const bool kept = TypeParam::kKeepsClientIdOnReplace;
  EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId("EX-1"),
            std::make_optional<OrderId>(kept ? 2 : 1));
  EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId(kept ? "EX-1" : "EX-2"),
            std::make_optional<OrderId>(2));
  r.ex->cancelOrder(2);
  ASSERT_EQ(r.cancels().size(), 1u);
  EXPECT_EQ(r.cancels()[0].field("orderId"), kept ? "EX-1" : "EX-2");
}

TYPED_TEST(ReplaceKnownWhenSent, ALateAnswerToTheSubmitDoesNotDisturbAReplacementOfTheSameId)
{
  const std::string venueId = TypeParam::kKeepsClientIdOnReplace ? "EX-1" : "EX-new";
  Rig<TypeParam> r;
  r.answerSubmit(1, held());
  r.answerPath(TypeParam::kReplacePath, answer(TypeParam::accepted(venueId)));
  r.submit(1);
  r.ex->replaceOrder(1, orderOf(r, 1, 60000.2, 0.02));
  const auto before = r.tracker.get(1);

  ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted("EX-1"))));

  expectSameEntry(r.tracker.get(1), before);
  EXPECT_TRUE(r.tracker.isActive(1));
  EXPECT_EQ(r.exchangeId(1), venueId);
  EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId(venueId), std::make_optional<OrderId>(1));
  expectNothingRefused(r);
}

// ----- The id of a replacement -----

TYPED_TEST(ReplaceKnownWhenSent, AReplacementCanHaveTheIdOfARefusedOrder)
{
  Rig<TypeParam> r;
  r.answerSubmit(5, answer(TypeParam::refused()));
  r.submit(5);
  ASSERT_EQ(r.tracker.getStatus(5), OrderEventStatus::REJECTED);
  r.submit(4);
  r.answerPath(TypeParam::kReplacePath, held());

  r.ex->replaceOrder(4, orderOf(r, 5, 60000.2, 0.02));

  ASSERT_EQ(r.posts(TypeParam::kReplacePath).size(), 1u);
  EXPECT_TRUE(r.tracker.isActive(4)) << "the venue has not answered yet";

  const std::string venueId = TypeParam::kKeepsClientIdOnReplace ? "EX-4" : "EX-new";
  ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted(venueId))));
  EXPECT_EQ(r.tracker.getStatus(4), OrderEventStatus::REPLACED);
  EXPECT_TRUE(r.tracker.isActive(5));
  EXPECT_EQ(r.tracker.get(5)->localOrder.quantity, Quantity::fromDouble(0.02));
  EXPECT_EQ(r.exchangeId(5), venueId);
  EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId(venueId), std::make_optional<OrderId>(5));
  EXPECT_EQ(r.eventsOf(5).size(), 1u) << "only the refusal of the first order 5";
}

// Strategy::emitModify replaces an order under its own id.
TYPED_TEST(ReplaceKnownWhenSent, AnOrderReplacedUnderItsOwnIdStaysLive)
{
  const bool kept = TypeParam::kKeepsClientIdOnReplace;
  const std::pair<double, double> changes[] = {{60000.2, 0.02}, {60000.3, 0.03}};
  Rig<TypeParam> r;
  r.answerPath(TypeParam::kReplacePath, held());
  r.submit(1);
  ASSERT_TRUE(r.tracker.onFilled(1, Quantity::fromDouble(0.003)));
  std::string venueId = "EX-1";

  for (std::size_t i = 0; i < std::size(changes); ++i)
  {
    SCOPED_TRACE("replace " + std::to_string(i + 1));
    const auto [price, quantity] = changes[i];

    r.ex->replaceOrder(1, orderOf(r, 1, price, quantity));

    const auto replaces = r.posts(TypeParam::kReplacePath);
    ASSERT_EQ(replaces.size(), i + 1);
    EXPECT_EQ(replaces[i].field("orderId"), venueId);

    const std::string answered = kept ? "EX-1" : "EX-new-" + std::to_string(i + 1);
    ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted(answered))));
    const auto state = r.tracker.get(1);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->status,
              kept ? OrderEventStatus::PARTIALLY_FILLED : OrderEventStatus::SUBMITTED);
    EXPECT_EQ(state->filled, Quantity::fromDouble(kept ? 0.003 : 0.0));
    EXPECT_EQ(state->localOrder.price, Price::fromDouble(price));
    EXPECT_EQ(state->localOrder.quantity - state->filled, Quantity::fromDouble(quantity));
    EXPECT_EQ(state->exchangeOrderId, answered);
    EXPECT_EQ(r.tracker.totalOrderCount(), 1u);
    EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId(answered), std::make_optional<OrderId>(1));
    if (!kept)
    {
      EXPECT_FALSE(r.tracker.findLocalIdByExchangeOrderId(venueId).has_value());
    }
    venueId = answered;
  }

  r.ex->cancelOrder(1);
  const auto cancels = r.cancels();
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_EQ(cancels[0].field("orderId"), venueId);
  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
  expectNothingRefused(r);
}

// Bitget cancels the order and places another one, and can report the cancel
// before it answers. At Bybit it is the same order, so its end is the end.
TYPED_TEST(ReplaceKnownWhenSent, TheEndOfTheOrderIsReportedBeforeTheReplaceIsAnswered)
{
  const bool kept = TypeParam::kKeepsClientIdOnReplace;
  Rig<TypeParam> r;
  r.answerPath(TypeParam::kReplacePath, held());
  r.submit(1);
  r.ex->replaceOrder(1, orderOf(r, 1, 60000.2, 0.02));
  ASSERT_TRUE(r.tracker.onCanceled(1));

  ASSERT_TRUE(r.venue.answerHeld(answer(TypeParam::accepted(kept ? "EX-1" : "EX-new"))));

  EXPECT_EQ(r.tracker.getStatus(1),
            kept ? OrderEventStatus::CANCELED : OrderEventStatus::SUBMITTED);
  EXPECT_EQ(r.exchangeId(1), kept ? "EX-1" : "EX-new");
}

TYPED_TEST(ReplaceKnownWhenSent, AReplaceWithATakenIdIsRefusedWithoutARequest)
{
  using Step = std::function<void(Rig<TypeParam>&)>;
  const std::vector<std::pair<const char*, Step>> holders = {
      {"live",
       [](Rig<TypeParam>&)
       {
       }},
      {"partly filled",
       [](Rig<TypeParam>& r)
       {
         ASSERT_TRUE(r.tracker.onFilled(2, Quantity::fromDouble(0.004)));
       }},
      {"filled",
       [](Rig<TypeParam>& r)
       {
         ASSERT_TRUE(r.tracker.onFilled(2, r.tracker.get(2)->localOrder.quantity));
       }},
      {"canceled",
       [](Rig<TypeParam>& r)
       {
         ASSERT_TRUE(r.tracker.onCanceled(2));
       }},
  };

  for (const auto& [name, reach] : holders)
  {
    SCOPED_TRACE(name);
    Rig<TypeParam> r;
    r.submit(1);
    r.submit(2);
    ASSERT_NO_FATAL_FAILURE(reach(r));
    const auto first = r.tracker.get(1);
    const auto second = r.tracker.get(2);
    const std::size_t sent = r.venue.count();

    r.ex->replaceOrder(1, orderOf(r, 2, 60000.2, 0.05));

    const auto events = r.drain();
    expectOnly(events, OrderEventStatus::REPLACE_REJECTED, 1, "duplicate_order_id");
    EXPECT_EQ(events[0].rejectReason, "duplicate_order_id");
    EXPECT_EQ(events[0].newOrder.id, 2u);
    EXPECT_EQ(events[0].newOrder.quantity, Quantity::fromDouble(0.05));
    EXPECT_EQ(r.venue.count(), sent);
    expectSameEntry(r.tracker.get(1), first);
    expectSameEntry(r.tracker.get(2), second);
  }
}

// An amend at Bybit changes the order itself, which keeps what it has filled. A
// modify at Bitget places a new order. Either way 2 is left to fill.
TYPED_TEST(ReplaceKnownWhenSent, OnlyAnAmendCarriesOverWhatWasFilled)
{
  const bool kept = TypeParam::kKeepsClientIdOnReplace;
  Rig<TypeParam> r;
  r.ex->submitOrder(orderOf(r, 1, 60000.1, 1.0));
  ASSERT_TRUE(r.tracker.onFilled(1, Quantity::fromDouble(0.3)));

  r.ex->replaceOrder(1, orderOf(r, 2, 60000.1, 2.0));

  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::REPLACED);
  const auto state = r.tracker.get(2);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, kept ? OrderEventStatus::PARTIALLY_FILLED : OrderEventStatus::SUBMITTED);
  EXPECT_EQ(state->filled, Quantity::fromDouble(kept ? 0.3 : 0.0));
  EXPECT_EQ(state->localOrder.quantity - state->filled, Quantity::fromDouble(2.0));
}

// ----- Bitget: leverage first, then the order -----

TEST(BitgetLeverageSubmit, TheLeverageGoesFirstThenTheOrder)
{
  Rig<BitgetLeverageRoute> r;

  r.submit(1);

  const auto sent = r.venue.requests();
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent[0].path, BitgetCommon::kLeveragePath);
  EXPECT_EQ(sent[0].field("leverage"), "10");
  EXPECT_EQ(sent[0].field("symbol"), "BTCUSDT");
  EXPECT_EQ(sent[1].path, BitgetRoute::kPlacePath);
}

TEST(BitgetLeverageSubmit, TheOrderWaitsForTheAnswerToTheLeverage)
{
  Rig<BitgetLeverageRoute> r;
  r.answerPath(BitgetCommon::kLeveragePath, held());

  r.submit(1);
  EXPECT_TRUE(r.posts(BitgetRoute::kPlacePath).empty());

  ASSERT_TRUE(r.venue.answerHeld(answer(BitgetCommon::code("00000", "success"))));
  EXPECT_EQ(r.posts(BitgetRoute::kPlacePath).size(), 1u);
  EXPECT_EQ(r.exchangeId(1), "EX-1");
  EXPECT_TRUE(r.drain().empty());
}

// The venue has not heard of the order yet, so the executor drops it and says so
// itself, whatever becomes of the leverage.
TEST(BitgetLeverageSubmit, ACancelBeforeTheAnswerToTheLeverageDropsTheOrder)
{
  const Reply answers[] = {
      answer(BitgetCommon::code("00000", "success")),
      answer(BitgetCommon::code("40797", "Exceeded the maximum settable leverage")),
      error("Operation timed out"),
  };
  for (const Reply& leverage : answers)
  {
    SCOPED_TRACE(leverage.text);
    Rig<BitgetLeverageRoute> r;
    r.answerPath(BitgetCommon::kLeveragePath, held());

    r.submit(1);
    r.ex->cancelOrder(1);

    expectOnly(r.drain(), OrderEventStatus::CANCELED, 1, "");
    EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);

    ASSERT_TRUE(r.venue.answerHeld(leverage));
    EXPECT_EQ(r.venue.count(), 1u) << "only the leverage was sent";
    EXPECT_EQ(r.drain().size(), 1u);
    EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
  }
}

TEST(BitgetLeverageSubmit, ASecondCancelOfADroppedOrderIsRefusedByTheVenue)
{
  Rig<BitgetLeverageRoute> r;
  r.answerPath(BitgetCommon::kLeveragePath, held());
  r.answerCancel(answer(BitgetRoute::refused()));
  r.submit(1);
  r.ex->cancelOrder(1);

  r.ex->cancelOrder(1);

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].status, OrderEventStatus::CANCELED);
  EXPECT_EQ(events[1].status, OrderEventStatus::REJECTED);
  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
}

// The cancel comes while the order is on its way out: it may not get ahead of
// it, or the venue refuses the cancel and works the order.
TEST(BitgetLeverageSubmit, ACancelWhileTheOrderLeavesGoesRightAfterIt)
{
  Rig<BitgetLeverageRoute> r;
  r.setProbe(
      [&](const Request& request)
      {
        if (request.path == BitgetRoute::kPlacePath)
        {
          r.ex->cancelOrder(1);
          EXPECT_TRUE(r.cancels().empty()) << "the cancel left while the order was being sent";
        }
      });

  r.submit(1);

  const auto sent = r.venue.requests();
  ASSERT_EQ(sent.size(), 3u);
  EXPECT_EQ(sent[1].path, BitgetRoute::kPlacePath);
  EXPECT_EQ(sent[2].path, BitgetRoute::kCancelPath);
  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_TRUE(r.drain().empty()) << "the private stream reports this cancel";
}

TEST(BitgetLeverageSubmit, AReplaceBeforeTheAnswerToTheLeverageIsRefusedAndTheOrderGoes)
{
  Rig<BitgetLeverageRoute> r;
  r.answerPath(BitgetCommon::kLeveragePath, held());
  r.submit(1);

  r.ex->replaceOrder(1, r.order(2));

  const auto events = r.drain();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].status, OrderEventStatus::REPLACE_REJECTED);
  EXPECT_EQ(events[0].order.id, 1u);
  EXPECT_TRUE(r.tracker.isActive(1));
  EXPECT_FALSE(r.tracker.exists(2));

  ASSERT_TRUE(r.venue.answerHeld(answer(BitgetCommon::code("00000", "success"))));
  EXPECT_EQ(r.posts(BitgetRoute::kPlacePath).size(), 1u);
  EXPECT_EQ(r.exchangeId(1), "EX-1");

  r.ex->replaceOrder(1, r.order(2));
  EXPECT_EQ(r.posts(BitgetRoute::kReplacePath).size(), 1u);
  EXPECT_TRUE(r.tracker.isActive(2));
}

// "No such order" is final once the order can no longer be accepted, counted
// from the moment the order left and not from the leverage before it.
TEST(BitgetLeverageSubmit, TheWaitForALostOrderCountsFromTheOrder)
{
  const milliseconds window(150);
  Rig<BitgetLeverageRoute> r;
  r.ex->setLostOrderTiming(quickTiming(window));
  r.answerPath(BitgetCommon::kLeveragePath, held());
  r.answerLookup(1, later(BitgetRoute::absents().front()));
  r.lose(1);
  const auto submitted = Clock::now();
  ASSERT_TRUE(eventually(
      [&]
      {
        return Clock::now() > submitted + 2 * window;
      }));

  ASSERT_TRUE(r.venue.answerHeld(answer(BitgetCommon::code("00000", "success"))));
  ASSERT_TRUE(r.gotEvent(1));

  const auto placed = r.posts(BitgetRoute::kPlacePath);
  ASSERT_EQ(placed.size(), 1u);
  EXPECT_GE(r.lookups(1).back().at, placed.front().at + window);
  expectOnly(r.eventsOf(1), OrderEventStatus::REJECTED, 1, "Operation timed out");
}

TEST(BitgetLeverageSubmit, AnOrderWhoseLeverageWasNotSetIsRejectedAndNotSent)
{
  const std::vector<std::pair<Reply, std::string>> cases = {
      {answer(BitgetCommon::code("40797", "Exceeded the maximum settable leverage")),
       "Exceeded the maximum settable leverage"},
      {later(answer(BitgetCommon::code("45001", "Unknown error"))), "Unknown error"},
      {later(error("HTTP 400: " +
                   BitgetCommon::code("40797", "Exceeded the maximum settable leverage"))),
       "Exceeded the maximum settable leverage"},
      {later(error("Operation timed out")), "Operation timed out"},
      {later(error("HTTP 502: Bad Gateway")), "Bad Gateway"},
      {error("Couldn't connect to server"), "Couldn't connect to server"},
      {later(answer("<html></html>")), ""},
  };

  for (const auto& [reply, reason] : cases)
  {
    SCOPED_TRACE(reply.text);
    Rig<BitgetLeverageRoute> r;
    r.answerPath(BitgetCommon::kLeveragePath, reply);

    r.submit(1);

    ASSERT_TRUE(r.gotEvent(1));
    expectOnly(r.drain(), OrderEventStatus::REJECTED, 1, reason);
    EXPECT_TRUE(r.posts(BitgetRoute::kPlacePath).empty());
    EXPECT_FALSE(r.tracker.isActive(1));

    // The id is free: this order never worked at the venue.
    r.answerPath(BitgetCommon::kLeveragePath, answer(BitgetCommon::code("00000", "success")));
    r.submit(1);
    EXPECT_TRUE(r.tracker.isActive(1));
    EXPECT_EQ(r.posts(BitgetRoute::kPlacePath).size(), 1u);
  }
}

TEST(BitgetLeverageSubmit, BothRequestsCountAgainstTheLimit)
{
  Rig<BitgetLeverageRoute, WithRateLimit> r(limitOf(1, 1, RateLimitPolicy::REJECT));

  r.submit(1);

  EXPECT_EQ(r.posts(BitgetCommon::kLeveragePath).size(), 1u);
  EXPECT_TRUE(r.posts(BitgetRoute::kPlacePath).empty()) << "the order went out over the limit";
  const auto events = r.drain();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].order.id, 1u);
  EXPECT_TRUE(events[0].status == OrderEventStatus::REJECTED ||
              events[0].status == OrderEventStatus::REJECTED_RATE_LIMIT);
  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::REJECTED);

  // Nothing is held under the id any more: a cancel is a request like any other.
  r.ex->cancelOrder(1);
  EXPECT_NE(r.drain().back().status, OrderEventStatus::CANCELED);
}

// Dropping an order needs no request, and so no token.
TEST(BitgetLeverageSubmit, AnOrderIsDroppedWithoutATokenInTheLimit)
{
  for (const RateLimitPolicy policy : {RateLimitPolicy::REJECT, RateLimitPolicy::WAIT})
  {
    Rig<BitgetLeverageRoute, WithRateLimit> r(limitOf(1, 1, policy));
    r.answerPath(BitgetCommon::kLeveragePath, held());
    r.submit(1);

    r.ex->cancelOrder(1);

    expectOnly(r.drain(), OrderEventStatus::CANCELED, 1, "");
    EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::CANCELED);
  }
}

TEST(BitgetLeverageSubmit, BothRequestsWaitForTheirTurnInTheLimit)
{
  Rig<BitgetLeverageRoute, WithRateLimit> r(limitOf(1, 50, RateLimitPolicy::WAIT));

  const auto start = Clock::now();
  for (OrderId id = 1; id <= 3; ++id)
  {
    r.submit(id);
  }

  ASSERT_TRUE(eventually(
      [&]
      {
        return r.posts(BitgetRoute::kPlacePath).size() == 3;
      }));
  const auto sent = r.venue.requests();
  ASSERT_EQ(sent.size(), 6u);
  // One request at once, one more may have been earned before the start, and the
  // other four take 20 ms each.
  EXPECT_GE(sent.back().at - start, milliseconds(80));
  EXPECT_TRUE(r.drain().empty());
}

// A conditional order cannot carry a preset stop-loss or take-profit.
TEST(BitgetLeverageSubmit, AConditionalOrderWithAPresetIsRefusedBeforeAnythingIsSent)
{
  const std::pair<double, double> presets[] = {{57000.0, 0}, {0, 65000.0}, {57000.0, 65000.0}};
  for (const auto& [stopLoss, takeProfit] : presets)
  {
    SCOPED_TRACE(std::to_string(stopLoss) + " / " + std::to_string(takeProfit));
    Rig<BitgetPlanRoute> r;

    r.ex->submitOrderWithLeverage(r.order(1), 10, stopLoss, takeProfit);

    expectOnly(r.drain(), OrderEventStatus::REJECTED, 1, "");
    EXPECT_EQ(r.venue.count(), 0u);
    EXPECT_FALSE(r.tracker.isActive(1));
  }
}

// ----- Bitget: the stop-loss and take-profit of a position -----

TEST(BitgetPositionTpsl, WithoutEitherPriceItIsRefusedAndNothingIsSent)
{
  Rig<BitgetTpslRoute> r;

  r.ex->placePosTpsl(r.sym, HoldSide::Long, 0, 0, 5);

  expectOnly(r.drain(), OrderEventStatus::REJECTED, 5, "");
  EXPECT_EQ(r.venue.count(), 0u);
  EXPECT_FALSE(r.tracker.exists(5));
}

TEST(BitgetPositionTpsl, OneLegCarriesTheClientId)
{
  struct Case
  {
    double stopLoss;
    double takeProfit;
    std::string named;
    std::string notNamed;
  };
  const Case cases[] = {
      {58000.0, 62000.0, "stopLossClientOid", "stopSurplusClientOid"},
      {58000.0, 0, "stopLossClientOid", "stopSurplusClientOid"},
      {0, 62000.0, "stopSurplusClientOid", "stopLossClientOid"},
  };

  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.named + " " + std::to_string(c.stopLoss) + " / " + std::to_string(c.takeProfit));
    Rig<BitgetTpslRoute> r;

    r.ex->placePosTpsl(r.sym, HoldSide::Long, c.stopLoss, c.takeProfit, 5);

    const auto sent = r.posts(BitgetTpslRoute::kPlacePath);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].field(c.named), "5");
    EXPECT_NE(sent[0].field(c.notNamed), "5");
    EXPECT_FALSE(sent[0].field("clientOid").has_value()) << sent[0].body;
    EXPECT_TRUE(r.tracker.isActive(5));
    EXPECT_EQ(r.exchangeId(5), "EX-5");
  }
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A modify whose answer never came. The venue may have carried it out, so the
 * executor publishes nothing until it knows: from the venue's orderStatus and
 * openOrders, or from the private stream. These tests lose the answer and
 * script what the venue then says.
 *
 * The venue carries out a modify by cancelling the old order (oid 1000 here)
 * and placing the replacement (oid 1500) under the same cloid. orderStatus by
 * the cloid keeps returning the old order until the replacement's own status
 * changes.
 *
 * Offline: no network, no key, no signing.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

#include "hyperliquid_fake_venue.h"

#include <lrvx/common.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_price_rule.h>
#include <lrvx/execution/order_tracker.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hltest;

namespace
{

using Statuses = std::vector<OrderEventStatus>;

constexpr uint64_t kOldOid = 1000;
constexpr uint64_t kNewOid = 1500;
const std::string kUnknownOid = R"({"status":"unknownOid"})";

const Statuses kReplaced{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACED};
const Statuses kRefused{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACE_REJECTED};

// orderStatus of the old order, asked by its oid.
void sayOfOldOrder(Harness& h, const std::string& answer)
{
  h.infoTransport->replyTo(R"("oid":1000)", answer);
}

// orderStatus asked by the cloid.
void sayOfCloid(Harness& h, const std::string& answer)
{
  h.infoTransport->replyTo(R"("oid":"0x)", answer);
}

void sayOpenOrders(Harness& h, const std::string& answer)
{
  h.infoTransport->reply("openOrders", answer);
}

// The venue carried the modify out and the replacement rests.
void sayReplaced(Harness& h, const std::string& cloid)
{
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[" + openOrder(kNewOid, cloid) + "]");
}

// The old order is canceled and there is no replacement anywhere.
void sayCanceledWithoutReplacement(Harness& h, const std::string& cloid)
{
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[]");
}

std::string modifyHead(uint64_t oid)
{
  return R"({"type":"modify","oid":)" + std::to_string(oid) + ",";
}

// Order 1 ended as REPLACED once, order 2 is live under the cloid and oid.
void expectReplacedBy2(Harness& h, const std::string& cloid)
{
  EXPECT_EQ(statusesOf(h, 1), kReplaced);
  EXPECT_EQ(h.eventsFor(1).back().newOrder.id, 2u);
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::REPLACED);
  const auto st = h.tracker.get(2);
  ASSERT_TRUE(st.has_value());
  EXPECT_FALSE(st->isTerminal());
  EXPECT_EQ(st->clientOrderId, cloid);
  EXPECT_EQ(st->exchangeOrderId, std::to_string(kNewOid));
  EXPECT_EQ(h.countFor(2, OrderEventStatus::SUBMITTED), 0u);
  EXPECT_FALSE(h.ledger->replacePending(1));
  EXPECT_FALSE(h.ledger->replacePending(2));
}

// Nothing is published of the modify and it is still in flight.
void expectUndecided(Harness& h)
{
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
  EXPECT_TRUE(h.eventsFor(2).empty());
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_TRUE(h.ledger->replacePending(1));
  EXPECT_TRUE(h.ledger->replacePending(2));
}

// ------------------------------------------------- what counts as lost

TEST(HyperliquidLostModifyAnswer, AnErrorAfterTheRequestLeftPublishesNothingUntilTheVenueIsAsked)
{
  for (const char* error :
       {"HTTP 408: request timeout", "HTTP 500: internal server error", "HTTP 502: bad gateway",
        "HTTP 503: unavailable", "HTTP 504: gateway timeout", "Timeout was reached",
        "Failure when receiving data from the peer"})
  {
    SCOPED_TRACE(error);
    Harness h;
    const std::string cloid = h.rest(h.limit(1));
    sayReplaced(h, cloid);
    h.infoTransport->setHold(true);
    h.loseModify(1, h.limit(2, 59000.0), error);

    ASSERT_TRUE(waitUntil(
        [&]
        {
          return h.infoTransport->heldCount() > 0;
        }))
        << "the venue is not asked";
    expectUndecided(h);

    h.infoTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    expectReplacedBy2(h, cloid);
  }
}

struct Refusal
{
  const char* name;
  std::string answer;
  bool answerLater;  // delivered after post() has returned
};

TEST(HyperliquidLostModifyAnswer, ARefusalEndsTheModifyAtOnceAndAsksNothing)
{
  const std::vector<Refusal> refusals{
      {"an error out of post()", "!Couldn't connect to server", false},
      {"HTTP 502 out of post()", "!HTTP 502: bad gateway", false},
      {"HTTP 400", "!HTTP 400: bad request", true},
      {"HTTP 422", "!HTTP 422: Failed to deserialize the JSON body", true},
      {"HTTP 429", "!HTTP 429: too many requests", true},
      {"refused by the venue",
       R"({"status":"err","response":"Cannot modify canceled or filled order"})", true},
  };
  for (const auto& r : refusals)
  {
    SCOPED_TRACE(r.name);
    Harness h;
    const std::string cloid = h.rest(h.limit(1));
    sayReplaced(h, cloid);
    h.exchangeTransport->queue("modify", r.answer);
    h.exchangeTransport->hold = r.answerLater;
    h.executor->replaceOrder(1, h.limit(2, 59000.0));
    h.exchangeTransport->hold = false;
    h.exchangeTransport->deliver();

    // Published by the time the answer has been handled.
    EXPECT_EQ(statusesOf(h, 1), kRefused);
    EXPECT_FALSE(h.eventsFor(1).back().rejectReason.empty());
    EXPECT_EQ(h.eventsFor(1).back().newOrder.id, 2u);
    EXPECT_TRUE(h.tracker.isActive(1));
    EXPECT_FALSE(h.tracker.exists(2));
    EXPECT_FALSE(h.ledger->replacePending(1));
    EXPECT_FALSE(h.ledger->knows(2));
    EXPECT_EQ(h.questions(), 0u);

    h.executor->replaceOrder(1, h.limit(2, 58000.0));
    EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 2u);
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    EXPECT_TRUE(h.tracker.isActive(2));
  }
}

// An order the tracker holds by its oid alone: nothing the venue says could
// name its replacement.
TEST(HyperliquidLostModifyAnswer, AnOrderWithoutACloidIsNotAskedAbout)
{
  Harness h;
  ASSERT_TRUE(h.tracker.onSubmitted(h.limit(1), "777"));
  h.loseModify(1, h.limit(2, 59000.0));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::REPLACE_REJECTED}));
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_FALSE(h.tracker.exists(2));
  EXPECT_EQ(h.questions(), 0u);
}

// --------------------------------------------------- what the venue is asked

TEST(HyperliquidLostModifyAnswer, TheOldOrderIsAskedForFirstThenTheOpenOrdersThenTheCloid)
{
  Harness h(shortQueryOptions(2));
  const std::string cloid = h.rest(h.limit(1));
  sayCanceledWithoutReplacement(h, cloid);
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));

  const auto asked = h.infoTransport->allRequests();
  ASSERT_EQ(asked.size(), 6u);
  for (size_t round = 0; round < 6; round += 3)
  {
    EXPECT_EQ(asked[round], R"({"type":"orderStatus","user":")" + kUser + R"(","oid":1000})");
    EXPECT_NE(asked[round + 1].find(R"("type":"openOrders")"), std::string::npos)
        << asked[round + 1];
    EXPECT_NE(asked[round + 1].find(kUser), std::string::npos) << asked[round + 1];
    EXPECT_EQ(asked[round + 2],
              R"({"type":"orderStatus","user":")" + kUser + R"(","oid":")" + cloid + R"("})");
  }
}

TEST(HyperliquidLostModifyAnswer, TheOpenOrdersOfTheCoinsOwnDexAreRead)
{
  HyperliquidExecutorOptions options = queryOptions();
  options.assetClasses = HyperliquidAssetClasses::all();
  Harness h(std::move(options));
  const SymbolId xyz = h.addSymbol("xyz:XYZ100");
  Order o = h.limit(1, 25000.0);
  o.symbol = xyz;
  const std::string cloid = h.rest(o);
  ASSERT_FALSE(cloid.empty());
  sayReplaced(h, cloid);
  Order replacement = h.limit(2, 24000.0);
  replacement.symbol = xyz;
  h.loseModify(1, replacement);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));

  const auto asked = h.infoTransport->requestsOfType("openOrders");
  ASSERT_FALSE(asked.empty());
  for (const auto& request : asked)
  {
    EXPECT_NE(request.find(R"("dex":"xyz")"), std::string::npos) << request;
  }
}

TEST(HyperliquidLostModifyAnswer, AVaultsOrdersAreAskedForUnderTheVault)
{
  const std::string vault = addr(7);
  HyperliquidExecutorOptions options = queryOptions();
  options.accountAddress.reset();
  options.vaultAddress = vault;
  Harness h(std::move(options));
  const std::string cloid = h.rest(h.limit(1));
  sayReplaced(h, cloid);
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  for (const auto& request : h.infoTransport->allRequests())
  {
    EXPECT_NE(request.find(vault), std::string::npos) << request;
  }
}

// The order's own answer has not come either, so its oid is unknown.
TEST(HyperliquidLostModifyAnswer, AnOldOrderWithoutAnOidIsAskedForByItsCloid)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->holdType = "modify";
  h.exchangeTransport->queue("modify", "!HTTP 502: bad gateway");
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  sayReplaced(h, cloid);
  h.exchangeTransport->deliver("modify");

  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(h.infoTransport->allRequests().at(0),
            R"({"type":"orderStatus","user":")" + kUser + R"(","oid":")" + cloid + R"("})");
  expectReplacedBy2(h, cloid);

  // The order's answer comes last and still names the old order.
  h.exchangeTransport->deliver("order");
  EXPECT_EQ(h.ledger->findByOid(kOldOid)->id, 1u);
  expectReplacedBy2(h, cloid);
}

// ------------------------------------------------- the replacement is there

TEST(HyperliquidLostModifyAnswer, AReplacementAmongTheOpenOrdersIsLiveUnderItsOid)
{
  Harness h;
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  // Another order of the account is listed first.
  sayOpenOrders(h, "[" + openOrder(1400, "0x00000000000000000000000000000abc") + "," +
                       openOrder(kNewOid, cloid) + "]");
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);

  // A fill that names the oid alone is the replacement's.
  h.feed(
      liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = kNewOid, .sz = "0.2", .px = "59000.0"}}));
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.2"));
  EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
  EXPECT_EQ(h.foreignFills, 0u);

  h.executor->cancelOrder(2);
  EXPECT_EQ(
      h.exchangeTransport->actionsOfType("cancel"),
      (std::vector<std::string>{R"({"type":"cancel","cancels":[{"a":0,"o":1500}],"f":true})"}));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancelByCloid").empty());
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::CANCELED);
}

// The open orders lag behind for good, and the replacement has ended.
TEST(HyperliquidLostModifyAnswer, AnOldOrderListedOpenDoesNotHideAReplacementThatEnded)
{
  Harness h(shortQueryOptions(3));
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[" + openOrder(kOldOid, cloid, "60000.0") + "]");
  sayOfCloid(h, orderStatusAnswer(kNewOid, cloid, "canceled", "0.5", "59000.0"));
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(2, OrderEventStatus::CANCELED));
  EXPECT_EQ(statusesOf(h, 1), kReplaced);
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::CANCELED);
}

// "canceled" is one of the statuses the venue ends an order by itself with.
TEST(HyperliquidLostModifyAnswer, AnyCancelOfTheOldOrderLeadsToTheReplacement)
{
  for (const char* status : {"canceled", "marginCanceled", "scheduledCancel"})
  {
    SCOPED_TRACE(status);
    Harness h;
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, status));
    sayOpenOrders(h, "[" + openOrder(kNewOid, cloid) + "]");
    h.loseModify(1, h.limit(2, 59000.0));
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    expectReplacedBy2(h, cloid);
  }
}

// The open orders lag behind and still show the old order.
TEST(HyperliquidLostModifyAnswer, TheOldOrdersOidIsNeverTakenForTheReplacements)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[" + openOrder(kOldOid, cloid) + "]");
  sayOpenOrders(h, "[" + openOrder(kNewOid, cloid) + "]");
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);
  EXPECT_EQ(h.ledger->findByOid(kOldOid)->id, 1u);
}

TEST(HyperliquidLostModifyAnswer, AReplacementThatHasEndedIsReplacedThenEnds)
{
  struct Case
  {
    const char* status;
    OrderEventStatus end;
  };
  for (const Case& c : {Case{"canceled", OrderEventStatus::CANCELED},
                        Case{"marginCanceled", OrderEventStatus::CANCELED},
                        Case{"badAloPxRejected", OrderEventStatus::REJECTED}})
  {
    SCOPED_TRACE(c.status);
    Harness h;
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
    sayOpenOrders(h, "[]");
    sayOfCloid(h, orderStatusAnswer(kNewOid, cloid, c.status));
    h.loseModify(1, h.limit(2, 59000.0));
    ASSERT_TRUE(h.waitStatus(2, c.end));

    EXPECT_EQ(statusesOf(h, 1), kReplaced);
    EXPECT_EQ(statusesOf(h, 2), (Statuses{c.end}));
    EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
    EXPECT_EQ(h.tracker.getStatus(2), c.end);
    EXPECT_EQ(h.tracker.get(2)->exchangeOrderId, "1500");
    EXPECT_EQ(h.ledger->findByOid(kNewOid)->id, 2u);

    h.bus.flush();
    const auto events = h.log.events();
    ASSERT_GE(events.size(), 2u);
    EXPECT_EQ(events[events.size() - 2].status, OrderEventStatus::REPLACED);
    EXPECT_EQ(events.back().order.id, 2u);
  }
}

// orderStatus carries no price, so a filled replacement ends the way an order
// whose own answer was lost does: with its size on the order and no fill.
TEST(HyperliquidLostModifyAnswer, AReplacementThatFilledEndsAsAnyLostOrderThatFilled)
{
  Harness lost;
  lost.exchangeTransport->queue("order", "!HTTP 504: gateway timeout");
  lost.exchangeTransport->hold = true;
  const std::string lostCloid = lost.rest(lost.limit(1));
  sayOfCloid(lost, orderStatusAnswer(kNewOid, lostCloid, "filled", "0.0"));
  lost.exchangeTransport->deliver();
  ASSERT_TRUE(lost.waitStatus(1, OrderEventStatus::ACCEPTED));

  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[]");
  sayOfCloid(h, orderStatusAnswer(kNewOid, cloid, "filled", "0.0"));
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(2, OrderEventStatus::ACCEPTED));

  EXPECT_EQ(statusesOf(h, 1), kReplaced);
  const auto events = h.eventsFor(2);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].order.filledQuantity, qty("0.5"));
  EXPECT_EQ(events[0].fillQty, Quantity{});
  EXPECT_EQ(h.ledger->oidOf(2), kNewOid);

  // Everything but the SUBMITTED, which a replacement never gets.
  EXPECT_EQ(statusesOf(lost, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::ACCEPTED}));
  EXPECT_EQ(h.tracker.getStatus(2), lost.tracker.getStatus(1));
  EXPECT_EQ(h.tracker.get(2)->filled, lost.tracker.get(1)->filled);
  EXPECT_EQ(h.ledger->terminalStatus(2), lost.ledger->terminalStatus(1));
}

// The first answers still show the old order open: the modify had not been
// carried out yet.
TEST(HyperliquidLostModifyAnswer, AnOldOrderOpenAtFirstAndReplacedLaterIsReplaced)
{
  for (const char* atFirst : {"open", "triggered"})
  {
    SCOPED_TRACE(atFirst);
    Harness h;
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, atFirst));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, atFirst));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
    sayOpenOrders(h, "[" + openOrder(kNewOid, cloid) + "]");
    h.loseModify(1, h.limit(2, 59000.0));
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    expectReplacedBy2(h, cloid);
  }
}

// The old order reads canceled a moment before the replacement shows up.
TEST(HyperliquidLostModifyAnswer, AReplacementThatShowsUpLateIsReplaced)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[]");
  sayOpenOrders(h, "[]");
  sayOpenOrders(h, "[" + openOrder(kNewOid, cloid) + "]");
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);
}

// An answer now and then fails: the next one settles it.
TEST(HyperliquidLostModifyAnswer, AFailedQuestionIsAskedAgain)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, "!HTTP 503: unavailable");
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOfCloid(h, "!Timeout was reached");
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "!HTTP 502: bad gateway");
  sayOpenOrders(h, "[" + openOrder(kNewOid, cloid) + "]");
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);
}

// ------------------------------------------------- there is no replacement

TEST(HyperliquidLostModifyAnswer, AnOldOrderFilledRejectedOrUnknownRefusesTheReplaceAtOnce)
{
  for (const char* status : {"filled", "badAloPxRejected", "unknownOid"})
  {
    SCOPED_TRACE(status);
    Harness h;
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, std::string{status} == "unknownOid"
                         ? kUnknownOid
                         : orderStatusAnswer(kOldOid, cloid, status, "0.0"));
    sayOpenOrders(h, "[]");
    h.loseModify(1, h.limit(2, 59000.0));
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));

    EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACE_REJECTED), 1u);
    EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACED), 0u);
    const auto events = h.eventsFor(1);
    for (const auto& ev : events)
    {
      if (ev.status == OrderEventStatus::REPLACE_REJECTED)
      {
        EXPECT_EQ(ev.newOrder.id, 2u);
        EXPECT_FALSE(ev.rejectReason.empty());
      }
    }
    EXPECT_EQ(h.infoTransport->requestsOfType("orderStatus").size(), 1u);
    EXPECT_FALSE(h.ledger->replacePending(1));

    // The replacement never was: its id is free.
    EXPECT_FALSE(h.tracker.exists(2));
    EXPECT_FALSE(h.ledger->knows(2));
    h.executor->submitOrder(h.limit(2, 59000.0));
    EXPECT_TRUE(h.tracker.isActive(2));
  }
}

TEST(HyperliquidLostModifyAnswer, AnOldOrderOpenToTheLastQuestionStaysAndCanBeModifiedAgain)
{
  constexpr size_t kQuestions = 4;
  Harness h(shortQueryOptions(kQuestions));
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "open"));
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));

  EXPECT_EQ(statusesOf(h, 1), kRefused);
  EXPECT_EQ(h.eventsFor(1).back().newOrder.id, 2u);
  EXPECT_FALSE(h.eventsFor(1).back().rejectReason.empty());
  EXPECT_EQ(h.questions(), kQuestions) << "an open order needs no look at the open orders";
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
  EXPECT_FALSE(h.tracker.exists(2));
  EXPECT_FALSE(h.ledger->replacePending(1));

  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  const auto modifies = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(modifies.size(), 2u);
  EXPECT_EQ(modifies[1].rfind(modifyHead(kOldOid), 0), 0u) << modifies[1];
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACED), 1u);
  EXPECT_TRUE(h.tracker.isActive(2));
}

// The replacement asks for the price and size the order has. The order's oid
// tells them apart.
TEST(HyperliquidLostModifyAnswer, AnOldOrderOfTheSamePriceAndSizeIsKnownByItsOid)
{
  Harness h(shortQueryOptions(3));
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "open"));
  h.loseModify(1, h.limit(2));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  EXPECT_EQ(statusesOf(h, 1), kRefused);
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_FALSE(h.ledger->replacePending(1));
  EXPECT_FALSE(h.tracker.exists(2));
}

TEST(HyperliquidLostModifyAnswer, AnOldOrderCanceledWithNoReplacementToTheLastQuestionIsCanceled)
{
  Harness h(shortQueryOptions(3));
  const std::string cloid = h.rest(h.limit(1));
  sayCanceledWithoutReplacement(h, cloid);
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));

  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACE_REJECTED,
                      OrderEventStatus::CANCELED}));
  EXPECT_EQ(h.infoTransport->requestsOfType("openOrders").size(), 3u);
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::CANCELED);
  EXPECT_FALSE(h.tracker.exists(2));
  EXPECT_TRUE(h.eventsFor(2).empty());
}

// ------------------------------------------------------- nobody could say

// The venue never answers usefully. The modify stays in flight, and the
// stream's frame, whenever it comes, still settles it.
TEST(HyperliquidLostModifyAnswer, WithNoUsableAnswerTheModifyWaitsForTheStream)
{
  for (const char* answer :
       {"!HTTP 503: unavailable", "not json", R"({"status":"new to us"})", "null"})
  {
    SCOPED_TRACE(answer);
    Harness h(shortQueryOptions(3));
    h.openStream();
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, answer);
    sayOfCloid(h, answer);
    sayOpenOrders(h, answer);
    h.infoTransport->setHold(true);
    h.loseModify(1, h.limit(2, 59000.0));
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return h.infoTransport->heldCount() == 1;
        }));
    const size_t errors = h.logger->errors().size();
    h.infoTransport->deliver();
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return h.logger->errors().size() > errors;
        }))
        << "giving up is not logged";
    ASSERT_TRUE(orderStatusAskingStops(h));
    EXPECT_EQ(h.infoTransport->requestsOfType("orderStatus").size(), 3u);
    expectUndecided(h);

    h.feedModify(cloid, kNewOid, kOldOid);
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    expectReplacedBy2(h, cloid);
    EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::ACCEPTED}));
  }
}

// The old order reads canceled, but the venue never says whether there is a
// replacement: it may be live, so the modify is not refused.
TEST(HyperliquidLostModifyAnswer, AReplacementTheVenueCouldNotBeAskedAboutIsNotGivenUp)
{
  for (const char* unanswered : {"openOrders", "orderStatus by cloid"})
  {
    SCOPED_TRACE(unanswered);
    const bool openOrdersFail = std::string{unanswered} == "openOrders";
    Harness h(shortQueryOptions(3));
    h.openStream();
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
    sayOpenOrders(h, openOrdersFail ? "!HTTP 503: unavailable" : "[]");
    sayOfCloid(h, openOrdersFail ? orderStatusAnswer(kOldOid, cloid, "canceled")
                                 : "!HTTP 503: unavailable");
    h.loseModify(1, h.limit(2, 59000.0));
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return h.infoTransport->requestsOfType("openOrders").size() == 3;
        }));
    ASSERT_TRUE(orderStatusAskingStops(h));
    expectUndecided(h);

    h.feedModify(cloid, kNewOid, kOldOid);
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    expectReplacedBy2(h, cloid);
  }
}

TEST(HyperliquidLostModifyAnswer, WithNoAccountToAskForTheModifyWaitsForTheStream)
{
  HyperliquidExecutorOptions options = queryOptions();
  options.accountAddress.reset();
  Harness h(std::move(options));
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  const size_t errors = h.logger->errors().size();
  h.loseModify(1, h.limit(2, 59000.0));
  EXPECT_TRUE(waitUntil(
      [&]
      {
        return h.logger->errors().size() > errors;
      }));
  EXPECT_EQ(h.questions(), 0u);
  expectUndecided(h);

  h.feedModify(cloid, kNewOid, kOldOid);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);
}

// The stream has no tracker and reports the replacement while every question
// fails: the executor still puts the replacement in the tracker.
TEST(HyperliquidLostModifyAnswer, AReplaceOnlyTheStreamKnewOfReachesTheTracker)
{
  Harness h(shortQueryOptions(3));
  h.openStream(false);
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, "!HTTP 503: unavailable");
  sayOpenOrders(h, "[]");
  h.infoTransport->setHold(true);
  h.loseModify(1, h.limit(2, 59000.0));
  h.feedModify(cloid, kNewOid, kOldOid);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_FALSE(h.tracker.exists(2));
  h.infoTransport->deliver();
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(2);
      }));
  expectReplacedBy2(h, cloid);
}

// The venue told nothing of the modify, and then the old order ends with no
// replacement in sight: a modified order cannot end, so the modify failed. That
// is published once, whether the end is heard before or after the last question.
TEST(HyperliquidLostModifyAnswer, AModifyTheVenueToldNothingOfFailsWithTheEndOfItsOrder)
{
  for (const std::string end : {"filled", "canceled", "rejected"})
  {
    for (const bool endsFirst : {false, true})
    {
      SCOPED_TRACE(end + (endsFirst ? ", before the last question" : ", after the last question"));
      Harness h(shortQueryOptions(3));
      h.openStream();
      const std::string cloid = h.rest(h.limit(1));
      sayOfOldOrder(h, "null");
      sayOfCloid(h, "null");
      sayOpenOrders(h, "null");
      h.infoTransport->setHold(true);
      h.loseModify(1, h.limit(2, 59000.0));
      ASSERT_TRUE(waitUntil(
          [&]
          {
            return h.infoTransport->heldCount() == 1;
          }));
      const auto endOrder = [&]
      {
        if (end == "filled")
        {
          h.feed(liveFrame({Fill{.time = kT1,
                                 .tid = kTid1,
                                 .oid = kOldOid,
                                 .sz = "0.5",
                                 .px = "60000.0",
                                 .cloid = cloid}}));
        }
        h.feed(orderUpdatesFrame({{kOldOid, cloid, end}}));
      };
      const auto giveUp = [&]
      {
        h.infoTransport->setHold(false);
        h.infoTransport->deliver();
        EXPECT_TRUE(waitUntil(
            [&]
            {
              return loggedError(h, "did not tell what became of it");
            }));
      };
      if (endsFirst)
      {
        endOrder();
        EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACE_REJECTED), 0u)
            << "the questions still settle it";
        giveUp();
      }
      else
      {
        giveUp();
        expectUndecided(h);
        endOrder();
      }

      ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
      const OrderEventStatus expected = end == "filled"     ? OrderEventStatus::FILLED
                                        : end == "canceled" ? OrderEventStatus::CANCELED
                                                            : OrderEventStatus::REJECTED;
      EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACE_REJECTED), 1u);
      EXPECT_EQ(h.countFor(1, expected), 1u);
      EXPECT_EQ(h.tracker.getStatus(1), expected);
      for (const OrderEvent& ev : h.eventsFor(1))
      {
        if (ev.status == OrderEventStatus::REPLACE_REJECTED)
        {
          EXPECT_EQ(ev.newOrder.id, 2u);
          EXPECT_EQ(ev.rejectReason, HyperliquidOrderLedger::kFailedReplace);
        }
      }
      EXPECT_TRUE(h.eventsFor(2).empty());
      EXPECT_FALSE(h.tracker.exists(2));
      EXPECT_FALSE(h.ledger->knows(2)) << "the replacement's id is free again";
      EXPECT_EQ(h.tracker.activeOrderCount(), 0u);
    }
  }
}

// The order was canceled by its oid before the modify was sent, and that is
// heard last: the cancel's answer is an end like any other.
TEST(HyperliquidLostModifyAnswer, AModifyTheVenueToldNothingOfFailsWithTheCancelOfItsOrder)
{
  Harness h(shortQueryOptions(3));
  h.rest(h.limit(1));
  sayOfOldOrder(h, "null");
  sayOfCloid(h, "null");
  sayOpenOrders(h, "null");
  h.exchangeTransport->hold = true;
  h.executor->cancelOrder(1);
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return loggedError(h, "did not tell what became of it");
      }));
  expectUndecided(h);
  h.exchangeTransport->deliver("cancel");
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  EXPECT_EQ(h.eventsFor(1).back().newOrder.id, 2u);
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, HyperliquidOrderLedger::kFailedReplace);
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_FALSE(h.ledger->knows(2));
}

TEST(HyperliquidLostModifyAnswer, WithNoAccountToAskForTheModifyFailsWithTheEndOfItsOrder)
{
  HyperliquidExecutorOptions options = queryOptions();
  options.accountAddress.reset();
  Harness h(std::move(options));
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.loseModify(1, h.limit(2, 59000.0));
  expectUndecided(h);
  h.feed(orderUpdatesFrame({{kOldOid, cloid, "canceled"}}));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACE_REJECTED,
                      OrderEventStatus::CANCELED}));
  EXPECT_FALSE(h.ledger->knows(2));
}

// ---------------- the old order's oid is unknown: its answer has not come

// Order 1 is sent and stays unanswered. Returns its cloid.
std::string submitUnheard(Harness& h, OrderType type = OrderType::LIMIT)
{
  Order order = h.limit(1);
  order.type = type;
  order.triggerPrice = type == OrderType::LIMIT ? Price{} : Price::fromDouble(61000.0);
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(order);
  h.exchangeTransport->hold = false;
  return cloid;
}

// The modify changes the size alone, so the size tells whose row it is.
TEST(HyperliquidLostModifyOfAnUnheardOrder, ARowIsKnownByItsSizeWhenThePriceIsTheSame)
{
  for (const bool carriedOut : {true, false})
  {
    SCOPED_TRACE(carriedOut);
    Harness h(shortQueryOptions(3));
    const std::string cloid = submitUnheard(h);
    sayOfCloid(h, carriedOut ? orderStatusAnswer(kNewOid, cloid, "open", "0.3", "60000.0", "0.3")
                             : orderStatusAnswer(kOldOid, cloid, "open"));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "open"));
    sayOpenOrders(h, "[" + openOrder(kOldOid, cloid, "60000.0") + "]");
    h.loseModify(1, h.limit(2, 60000.0, 0.3));
    if (carriedOut)
    {
      ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
      EXPECT_EQ(h.ledger->oidOf(2), kNewOid);
      EXPECT_FALSE(h.ledger->oidOf(1).has_value());
      EXPECT_TRUE(h.tracker.isActive(2));
    }
    else
    {
      ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
      EXPECT_EQ(h.ledger->oidOf(1), kOldOid);
      EXPECT_FALSE(h.tracker.exists(2));
    }
  }
}

// Price and size are the same, and the venue shows one canceled order: it may
// be either, so the modify waits for the stream.
TEST(HyperliquidLostModifyOfAnUnheardOrder, OneRowThatFitsBothOrdersDecidesNothing)
{
  Harness h(shortQueryOptions(3));
  h.openStream();
  const std::string cloid = submitUnheard(h);
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[]");
  h.loseModify(1, h.limit(2));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return loggedError(h, "did not tell what became of it");
      }));
  EXPECT_TRUE(statusesOf(h, 1).empty());
  EXPECT_TRUE(statusesOf(h, 2).empty());
  EXPECT_TRUE(h.ledger->replacePending(1));
  EXPECT_FALSE(h.ledger->oidOf(1).has_value());

  h.feedModify(cloid, kNewOid, kOldOid);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);
}

// The same, and the old order then ends alone: the canceled row was its own.
TEST(HyperliquidLostModifyOfAnUnheardOrder, OneRowThatFitsBothIsTheOldOrdersWhenItEndsAlone)
{
  Harness h(shortQueryOptions(3));
  h.openStream();
  const std::string cloid = submitUnheard(h);
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[]");
  h.loseModify(1, h.limit(2));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return loggedError(h, "did not tell what became of it");
      }));
  h.feed(orderUpdatesFrame({{kOldOid, cloid, "canceled"}}));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACE_REJECTED), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACED), 0u);
  EXPECT_TRUE(h.eventsFor(2).empty());
  EXPECT_EQ(h.tracker.activeOrderCount(), 0u);
}

// A stop-limit and a take-profit-limit rest at their own price as well, so an
// open row may be the order's own, never modified.
TEST(HyperliquidLostModifyOfAnUnheardOrder, ARowThatFitsATriggerLimitOrderIsNotTheReplacements)
{
  for (const OrderType type : {OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT})
  {
    SCOPED_TRACE(static_cast<int>(type));
    Harness h(shortQueryOptions(3));
    h.openStream();
    const std::string cloid = submitUnheard(h, type);
    sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "open"));
    sayOpenOrders(h, "[" + openOrder(kOldOid, cloid, "60000.0") + "]");
    h.loseModify(1, h.limit(2));
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return loggedError(h, "did not tell what became of it");
        }));
    EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACED), 0u);
    EXPECT_TRUE(h.ledger->replacePending(1));
    EXPECT_FALSE(h.tracker.exists(2));

    h.feedModify(cloid, kNewOid, kOldOid);
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    expectReplacedBy2(h, cloid);
  }
}

// A stop-market goes out at a price of the connector's own, whatever price the
// order carries: a row at that price is the replacement's.
TEST(HyperliquidLostModifyOfAnUnheardOrder, ARowAtTheUnusedPriceOfAStopMarketIsTheReplacements)
{
  Harness h(shortQueryOptions(3));
  const std::string cloid = submitUnheard(h, OrderType::STOP_MARKET);
  sayOfCloid(h, orderStatusAnswer(kNewOid, cloid, "open"));
  h.loseModify(1, h.limit(2));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(h.ledger->oidOf(2), kNewOid);
  EXPECT_TRUE(h.tracker.isActive(2));
}

// Two rows under the cloid: the canceled one is the old order.
TEST(HyperliquidLostModifyOfAnUnheardOrder, ASecondRowTellsWhichIsTheOldOrder)
{
  Harness h(shortQueryOptions(3));
  const std::string cloid = submitUnheard(h);
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[" + openOrder(kNewOid, cloid, "60000.0") + "]");
  h.loseModify(1, h.limit(2));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);
  EXPECT_EQ(h.ledger->oidOf(1), kOldOid);
}

// --------------------------------------------- the stream gets there first

TEST(HyperliquidLostModifyAnswer, AFrameBetweenTheQuestionsSettlesTheModifyOnce)
{
  Harness h;
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "open"));
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.questions() >= 2;
      }));
  h.feedModify(cloid, kNewOid, kOldOid);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));

  ASSERT_TRUE(orderStatusAskingStops(h));
  expectReplacedBy2(h, cloid);
  EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::ACCEPTED}));
}

// The frame arrives while the executor waits for an answer: whichever
// question that is, and whatever the answer then says, REPLACED is out
// already and nothing is added to it.
TEST(HyperliquidLostModifyAnswer, AFrameAheadOfAnyAnswerLeavesNothingToPublish)
{
  struct Case
  {
    const char* name;
    std::string question;
    std::string oldStatus;
    bool listed;  // the replacement is among the open orders
  };
  const std::vector<Case> cases{
      {"open, the last question", R"("oid":1000)", "open", false},
      {"canceled", R"("oid":1000)", "canceled", true},
      {"listed", "openOrders", "canceled", true},
      {"not listed", "openOrders", "canceled", false},
      {"by cloid", R"("oid":"0x)", "canceled", false},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Harness h(shortQueryOptions(1));
    h.openStream();
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, c.oldStatus));
    sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
    sayOpenOrders(h, c.listed ? "[" + openOrder(kNewOid, cloid) + "]" : "[]");
    std::atomic<bool> fed{false};
    h.infoTransport->setOnRequest(
        [&](const std::string& body)
        {
          if (body.find(c.question) != std::string::npos && !fed.exchange(true))
          {
            h.feedModify(cloid, kNewOid, kOldOid);
          }
        });
    h.loseModify(1, h.limit(2, 59000.0));
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    ASSERT_TRUE(fed);
    ASSERT_TRUE(orderStatusAskingStops(h));
    expectReplacedBy2(h, cloid);
    EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::ACCEPTED}));
  }
}

// The frame comes after the executor found the replacement itself.
TEST(HyperliquidLostModifyAnswer, AFrameAfterTheAnswersAddsNoSecondReplaced)
{
  Harness h;
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  sayReplaced(h, cloid);
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  h.feedModify(cloid, kNewOid, kOldOid);
  expectReplacedBy2(h, cloid);
  EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::ACCEPTED}));
}

// ------------------------------------------------- while it is undecided

// A harness with a lost modify the venue has not been heard on: order 1 rests
// under kOldOid, order 2 is its replacement, and the first question is held.
struct Undecided : Harness
{
  std::string cloid;

  explicit Undecided(size_t questions = 400) : Harness(shortQueryOptions(questions))
  {
    openStream();
    cloid = rest(limit(1));
  }

  // What the venue will say must be set before.
  void lose()
  {
    infoTransport->setHold(true);
    loseModify(1, limit(2, 59000.0));
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return infoTransport->heldCount() == 1;
        }));
  }
};

TEST(HyperliquidUndecidedModify, ACancelOfTheOldOrderGoesByCloid)
{
  Undecided h;
  sayReplaced(h, h.cloid);
  h.lose();
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid"),
            (std::vector<std::string>{R"({"type":"cancelByCloid","cancels":[{"asset":0,"cloid":")" +
                                      h.cloid + R"("}],"f":true})"}));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancel").empty());
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 0u);
}

TEST(HyperliquidUndecidedModify, ACancelOfTheReplacementIsRefusedUnsent)
{
  Undecided h;
  sayReplaced(h, h.cloid);
  h.lose();
  const size_t sent = h.exchangeTransport->allActions().size();
  h.executor->cancelOrder(2);
  ASSERT_TRUE(h.waitStatus(2, OrderEventStatus::REJECTED));
  const std::string why = h.eventsFor(2)[0].rejectReason;
  EXPECT_NE(why.find("REPLACED"), std::string::npos) << why;
  EXPECT_EQ(why.find(kRejectUnknownOrder), std::string::npos) << why;
  EXPECT_EQ(h.exchangeTransport->allActions().size(), sent);
  EXPECT_FALSE(h.ledger->terminalStatus(2).has_value());

  // Once it is confirmed the same cancel goes out.
  h.infoTransport->deliver();
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  h.executor->cancelOrder(2);
  EXPECT_EQ(
      h.exchangeTransport->actionsOfType("cancel"),
      (std::vector<std::string>{R"({"type":"cancel","cancels":[{"a":0,"o":1500}],"f":true})"}));
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::CANCELED);
}

TEST(HyperliquidUndecidedModify, AnotherModifyOfTheOrderIsRefusedUnsentAndChangesNothing)
{
  Undecided h;
  sayReplaced(h, h.cloid);
  h.lose();
  h.executor->replaceOrder(1, h.limit(3, 58000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  EXPECT_EQ(h.eventsFor(1).back().newOrder.id, 3u);
  EXPECT_FALSE(h.eventsFor(1).back().rejectReason.empty());
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  EXPECT_FALSE(h.ledger->knows(3));
  EXPECT_TRUE(h.ledger->replacePending(1));

  h.infoTransport->deliver();
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(h.eventsFor(1).back().newOrder.id, 2u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACED), 1u);
  EXPECT_TRUE(h.tracker.isActive(2));
}

// The replacement's id is taken while the venue may hold it.
TEST(HyperliquidUndecidedModify, TheReplacementsIdIsNotFreeForAnotherOrder)
{
  Undecided h;
  sayReplaced(h, h.cloid);
  h.lose();
  const size_t sent = h.exchangeTransport->allActions().size();
  h.executor->submitOrder(h.limit(2, 58000.0, 0.1));
  ASSERT_TRUE(h.waitStatus(2, OrderEventStatus::REJECTED));
  EXPECT_EQ(h.exchangeTransport->allActions().size(), sent);

  h.infoTransport->deliver();
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  ASSERT_TRUE(h.tracker.isActive(2));
  EXPECT_EQ(h.tracker.get(2)->localOrder.price, Price::fromDouble(59000.0));
  EXPECT_EQ(h.tracker.get(2)->exchangeOrderId, "1500");
}

// The cancel went out naming the old order. By the time it is confirmed the
// cloid is the replacement's, so the venue canceled the replacement.
TEST(HyperliquidUndecidedModify, ACancelConfirmedAfterTheReplaceEndsTheReplacement)
{
  Undecided h;
  sayReplaced(h, h.cloid);
  h.lose();
  h.exchangeTransport->hold = true;
  h.executor->cancelOrder(1);
  h.exchangeTransport->hold = false;
  ASSERT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid").size(), 1u);

  h.feedModify(h.cloid, kNewOid, kOldOid);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  h.exchangeTransport->deliver();
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::CANCELED);
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);

  h.feed(orderUpdatesFrame({{kNewOid, h.cloid, "canceled", "0.5"}}));
  h.infoTransport->deliver();
  EXPECT_EQ(statusesOf(h, 1), kReplaced);
  EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::ACCEPTED, OrderEventStatus::CANCELED}));
}

// Loses the modify's answer, then confirms a cancel of the old order while
// nobody knows which of the two it ended. The venue says the modify was
// carried out or that it was not, and has nothing open.
void cancelWhileUndecided(Undecided& h, bool carriedOut)
{
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, h.cloid, "canceled"));
  sayOpenOrders(h, "[]");
  sayOfCloid(h, orderStatusAnswer(carriedOut ? kNewOid : kOldOid, h.cloid, "canceled"));
  h.lose();
  h.executor->cancelOrder(1);
  ASSERT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid").size(), 1u);
  h.infoTransport->deliver();
}

TEST(HyperliquidUndecidedModify, ACancelConfirmedFirstEndsTheReplacementOfAModifyCarriedOut)
{
  Undecided h(3);
  cancelWhileUndecided(h, /*carriedOut=*/true);
  ASSERT_TRUE(h.waitStatus(2, OrderEventStatus::CANCELED));
  EXPECT_EQ(statusesOf(h, 1), kReplaced);
  EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::CANCELED}));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::CANCELED);
}

TEST(HyperliquidUndecidedModify, ACancelConfirmedFirstEndsTheOldOrderOfAModifyNotCarriedOut)
{
  Undecided h(3);
  cancelWhileUndecided(h, /*carriedOut=*/false);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACE_REJECTED,
                      OrderEventStatus::CANCELED}));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_FALSE(h.tracker.exists(2));
}

// ------------------------------------- the order's own answer is lost too

// Loses the answer to order 1 and to its modify. Until both are lost no
// question is answered.
void loseBoth(Harness& h)
{
  h.infoTransport->setHold(true);
  h.exchangeTransport->hold = false;
  h.exchangeTransport->deliver("order");
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.infoTransport->heldCount() > 0;
      }))
      << "the lost order is not asked for";
  h.loseModify(1, h.limit(2, 59000.0));
  h.infoTransport->deliver();
}

std::string submitUnanswered(Harness& h)
{
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.exchangeTransport->hold = true;
  return h.rest(h.limit(1));
}

TEST(HyperliquidLostOrderAndModify, AReplacementThatIsThereEndsTheOrderReplaced)
{
  Harness h;
  const std::string cloid = submitUnanswered(h);
  sayReplaced(h, cloid);
  loseBoth(h);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  ASSERT_TRUE(orderStatusAskingStops(h));
  expectReplacedBy2(h, cloid);
  EXPECT_EQ(h.ledger->findByOid(kOldOid)->id, 1u);
}

// The open orders lag behind and still show the old order, whose oid the
// executor has only just learned.
TEST(HyperliquidLostOrderAndModify, TheOldOrdersOidIsNeverTakenForTheReplacements)
{
  Harness h;
  const std::string cloid = submitUnanswered(h);
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
  sayOpenOrders(h, "[" + openOrder(kOldOid, cloid) + "]");
  sayOpenOrders(h, "[" + openOrder(kNewOid, cloid) + "]");
  loseBoth(h);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  expectReplacedBy2(h, cloid);
  EXPECT_EQ(h.ledger->findByOid(kOldOid)->id, 1u);
}

TEST(HyperliquidLostOrderAndModify, ACanceledOrderWithNoReplacementIsCanceledAfterTheRefusal)
{
  Harness h(shortQueryOptions(4));
  const std::string cloid = submitUnanswered(h);
  sayCanceledWithoutReplacement(h, cloid);
  loseBoth(h);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
  ASSERT_TRUE(orderStatusAskingStops(h));
  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACE_REJECTED,
                      OrderEventStatus::CANCELED}));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_FALSE(h.tracker.exists(2));
}

TEST(HyperliquidLostOrderAndModify, AnOpenOrderStaysAliveAfterTheRefusal)
{
  Harness h(shortQueryOptions(4));
  const std::string cloid = submitUnanswered(h);
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "open"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "open"));
  sayOpenOrders(h, "[" + openOrder(kOldOid, cloid) + "]");
  loseBoth(h);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  ASSERT_TRUE(orderStatusAskingStops(h));
  EXPECT_EQ(statusesOf(h, 1), kRefused);
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
  EXPECT_FALSE(h.tracker.exists(2));
}

TEST(HyperliquidLostOrderAndModify, AFilledOrderRefusesTheReplaceOnce)
{
  Harness h(shortQueryOptions(4));
  const std::string cloid = submitUnanswered(h);
  sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "filled", "0.0"));
  sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "filled", "0.0"));
  sayOpenOrders(h, "[]");
  loseBoth(h);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  ASSERT_TRUE(orderStatusAskingStops(h));
  const Statuses seen = statusesOf(h, 1);
  EXPECT_EQ(seen.front(), OrderEventStatus::SUBMITTED);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::SUBMITTED), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACE_REJECTED), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACED), 0u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::CANCELED), 0u);
  EXPECT_FALSE(h.tracker.exists(2));
}

// The order never reached the venue, so neither did anything to replace.
TEST(HyperliquidLostOrderAndModify, AnOrderTheVenueNeverHadIsRejectedAndItsReplaceRefused)
{
  Harness h(shortQueryOptions(4));
  const std::string cloid = submitUnanswered(h);
  sayOfCloid(h, kUnknownOid);
  sayOpenOrders(h, "[]");
  loseBoth(h);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  ASSERT_TRUE(orderStatusAskingStops(h));
  EXPECT_EQ(h.eventsFor(1).size(), 2u);
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REJECTED);
  EXPECT_FALSE(h.tracker.exists(2));
  EXPECT_FALSE(h.ledger->knows(2));
}

// ------------------------------------------------------------- destruction

// Destroys the executor on a thread of its own, and says whether that ended
// without anybody answering.
bool destroyedInTime(Harness& h, const std::function<void()>& unblock)
{
  std::atomic<bool> done{false};
  std::thread t(
      [&]
      {
        h.executor.reset();
        done = true;
      });
  const bool inTime = waitUntil(
      [&]
      {
        return done.load();
      },
      std::chrono::milliseconds(2000));
  if (!inTime)
  {
    unblock();
  }
  t.join();
  return inTime;
}

TEST(HyperliquidLostModifyTeardown, DestructionDoesNotWaitForAnAnswer)
{
  Undecided h;
  sayReplaced(h, h.cloid);
  h.lose();
  EXPECT_TRUE(destroyedInTime(h,
                              [&]
                              {
                                h.infoTransport->deliver();
                              }));
  // The answer comes to nobody.
  h.infoTransport->deliver();
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
  EXPECT_TRUE(h.eventsFor(2).empty());
}

TEST(HyperliquidLostModifyTeardown, DestructionDoesNotWaitForTheNextQuestion)
{
  HyperliquidExecutorOptions options = queryOptions();
  options.venueQueryBackoff.assign(3, std::chrono::seconds{20});
  Harness h(std::move(options));
  const std::string cloid = h.rest(h.limit(1));
  sayReplaced(h, cloid);
  h.loseModify(1, h.limit(2, 59000.0));
  EXPECT_TRUE(destroyedInTime(h,
                              []
                              {
                              }));
  EXPECT_EQ(h.questions(), 0u);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
}

TEST(HyperliquidLostModifyTeardown, TheExecutorCanBeDestroyedWhileItIsAsking)
{
  for (int i = 0; i < 50; ++i)
  {
    Harness h;
    const std::string cloid = h.rest(h.limit(1));
    sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
    sayOfCloid(h, orderStatusAnswer(kOldOid, cloid, "canceled"));
    sayOpenOrders(h, "[]");
    h.loseModify(1, h.limit(2, 59000.0));
    const size_t enough = static_cast<size_t>(i % 5);
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return h.questions() >= enough;
        }));
    ASSERT_TRUE(destroyedInTime(h,
                                []
                                {
                                }))
        << i;
    const size_t asked = h.questions();
    EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED})) << i;
    EXPECT_EQ(h.questions(), asked) << i;
  }
}

TEST(HyperliquidLostModifyTeardown, AListenerCanDestroyTheExecutorFromTheOutcome)
{
  for (const OrderEventStatus outcome :
       {OrderEventStatus::REPLACED, OrderEventStatus::REPLACE_REJECTED})
  {
    SCOPED_TRACE(outcome == OrderEventStatus::REPLACED ? "REPLACED" : "REPLACE_REJECTED");
    for (int i = 0; i < 20; ++i)
    {
      std::atomic<bool> destroyed{false};
      Harness h(shortQueryOptions(2));
      h.log.onEvent = [&](const OrderEvent& ev)
      {
        if (ev.status == outcome)
        {
          h.executor.reset();
          destroyed = true;
        }
      };
      const std::string cloid = h.rest(h.limit(1));
      if (outcome == OrderEventStatus::REPLACED)
      {
        sayReplaced(h, cloid);
      }
      else
      {
        sayOfOldOrder(h, orderStatusAnswer(kOldOid, cloid, "open"));
      }
      h.loseModify(1, h.limit(2, 59000.0));
      ASSERT_TRUE(waitUntil(
          [&]
          {
            return destroyed.load();
          }))
          << i;
      EXPECT_EQ(h.countFor(1, outcome), 1u) << i;
    }
  }
}

}  // namespace

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A modify whose replacement keeps the engine id of the order it replaces, which
 * is what Strategy::emitModify sends. The venue cancels the old order (oid 1000
 * here) and places a new one (oid 1500) under the same cloid. Under the one
 * engine id there are then two venue orders, and every answer and every frame is
 * about one of them: the id names the new one from REPLACED on.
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
#include <lrvx/strategy/own_orders.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hltest;

namespace
{

using S = OrderEventStatus;
using Statuses = std::vector<OrderEventStatus>;

constexpr uint64_t kOldOid = 1000;
constexpr uint64_t kNewOid = 1500;
constexpr uint64_t kThirdOid = 1700;
constexpr const char* kVenueRefusal =
    R"({"status":"err","response":"Cannot modify canceled or filled order"})";

HyperliquidExecutorOptions noQueries()
{
  HyperliquidExecutorOptions o;
  o.venueQueryBackoff.clear();
  return o;
}

std::string cancelByOid(uint64_t oid)
{
  return R"({"type":"cancel","cancels":[{"a":0,"o":)" + std::to_string(oid) + R"(}],"f":true})";
}

std::string cancelByCloid(const std::string& cloid)
{
  return R"({"type":"cancelByCloid","cancels":[{"asset":0,"cloid":")" + cloid + R"("}],"f":true})";
}

std::string cancelRefused(const std::string& why)
{
  return R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[{"error":")" + why +
         R"("}]}}})";
}

Order trailingStop(const Harness& h, OrderId id)
{
  Order o = h.limit(id, 59000.0);
  o.side = Side::SELL;
  o.type = OrderType::TRAILING_STOP;
  o.trailingCallbackRate = 100;
  return o;
}

// The fills of the order by the venue's oid.
std::string fillOf(const std::string& cloid, uint64_t oid, uint64_t tid, const std::string& size,
                   const std::string& price)
{
  Fill f{.time = kT1, .tid = tid};
  f.oid = oid;
  f.sz = size;
  f.px = price;
  f.cloid = cloid;
  return liveFrame({f});
}

// Order 1 in the tracker: its price, and the oid it is known by.
void expectLive(Harness& h, double price, const std::string& oid, const char* filled = "0")
{
  const auto state = h.tracker.get(1);
  ASSERT_TRUE(state.has_value());
  EXPECT_FALSE(state->isTerminal());
  EXPECT_EQ(state->localOrder.price, Price::fromDouble(price));
  EXPECT_EQ(state->exchangeOrderId, oid);
  EXPECT_EQ(state->filled, qty(filled));
}

// ------------------------------------------------------------- the answer

TEST(HyperliquidModifySameId, TheModifyIsSentAndTheIdNamesTheNewOrder)
{
  Harness h(noQueries());
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(1, 59000.0, 0.3));

  const auto sent = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(sent[0].rfind(R"({"type":"modify","oid":1000,)", 0), 0u) << sent[0];
  EXPECT_EQ(firstCloid(sent[0]), cloid);

  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED}));
  const OrderEvent replaced = h.eventsFor(1).back();
  EXPECT_EQ(replaced.order.price, Price::fromDouble(60000.0));
  EXPECT_EQ(replaced.order.quantity, qty("0.5"));
  EXPECT_EQ(replaced.newOrder.id, 1u);
  EXPECT_EQ(replaced.newOrder.price, Price::fromDouble(59000.0));
  EXPECT_EQ(replaced.newOrder.quantity, qty("0.3"));

  expectLive(h, 59000.0, "");
  EXPECT_EQ(h.tracker.get(1)->clientOrderId, cloid);
  EXPECT_EQ(h.tracker.get(1)->localOrder.quantity, qty("0.3"));
}

TEST(HyperliquidModifySameId, TheNewOidIsReadFromTheOpenOrders)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("openOrders", "[" + openOrder(kNewOid, cloid, "59000.0") + "]");
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.get(1)->exchangeOrderId == "1500";
      }));
  expectLive(h, 59000.0, "1500");

  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel"),
            (std::vector<std::string>{cancelByOid(kNewOid)}));
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
}

// The open orders asked for after the first modify are told after the second.
TEST(HyperliquidModifySameId, TheOpenOrderIsNotTheOneReplacedMeanwhile)
{
  Harness h(shortQueryOptions(3));
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->setHold(true);
  h.infoTransport->reply("openOrders", "[" + openOrder(kThirdOid, cloid, "58000.0") + "]");
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.infoTransport->heldCount() == 1;
      }));
  h.executor->replaceOrder(1, h.limit(1, 58000.0));
  ASSERT_EQ(h.countFor(1, S::REPLACED), 2u);
  h.infoTransport->setHold(false);
  h.infoTransport->deliver();
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.ledger->findByOid(kThirdOid) || loggedError(h, "did not show in openOrders");
      }));
  const auto named = h.ledger->findByOid(kThirdOid);
  EXPECT_TRUE(!named || named->price == Price::fromDouble(58000.0)) << named->price.toDouble();
}

// The id an order goes by survives any number of modifies, and each one names
// the order the last one placed.
TEST(HyperliquidModifySameId, EveryModifyNamesTheOrderTheLastOnePlaced)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.executor->replaceOrder(1, h.limit(1, 58000.0));  // the oid is not heard yet
  h.feedModify(cloid, kThirdOid, kNewOid);
  h.executor->replaceOrder(1, h.limit(1, 57000.0));

  const auto sent = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(sent.size(), 3u);
  EXPECT_EQ(sent[0].rfind(R"({"type":"modify","oid":1000,)", 0), 0u) << sent[0];
  EXPECT_EQ(sent[1].rfind(R"({"type":"modify","oid":")" + cloid + R"(",)", 0), 0u) << sent[1];
  EXPECT_EQ(sent[2].rfind(R"({"type":"modify","oid":1700,)", 0), 0u) << sent[2];
  for (const auto& action : sent)
  {
    EXPECT_EQ(cloidsOf(action), (std::vector<std::string>{cloid}));
  }

  std::vector<std::pair<Price, Price>> replaced;
  for (const auto& e : h.eventsFor(1))
  {
    if (e.status == S::REPLACED)
    {
      replaced.emplace_back(e.order.price, e.newOrder.price);
    }
  }
  const auto at = [](double p)
  {
    return Price::fromDouble(p);
  };
  EXPECT_EQ(replaced, (std::vector<std::pair<Price, Price>>{{at(60000.0), at(59000.0)},
                                                            {at(59000.0), at(58000.0)},
                                                            {at(58000.0), at(57000.0)}}));
  expectLive(h, 57000.0, "");
}

// ------------------------------------------------- the answer and the frame

// The venue tells of a modify twice, in its answer and in the private stream.
// Whichever comes first, the strategy hears of it once.
TEST(HyperliquidModifySameId, TheAnswerAndTheFrameAreOneModify)
{
  for (const bool frameFirst : {false, true})
  {
    SCOPED_TRACE(frameFirst ? "the frame first" : "the answer first");
    Harness h(noQueries());
    h.openStream();
    const std::string cloid = h.rest(h.limit(1));
    h.feed(orderUpdatesFrame({{kOldOid, cloid, "open"}}));
    h.feed(fillOf(cloid, kOldOid, kTid1, "0.2", "60000.0"));
    if (frameFirst)
    {
      h.exchangeTransport->hold = true;
    }
    h.executor->replaceOrder(1, h.limit(1, 59000.0, 0.3));
    h.feedModify(cloid, kNewOid, kOldOid);
    h.exchangeTransport->deliver("modify");

    EXPECT_EQ(statusesOf(h, 1),
              (Statuses{S::SUBMITTED, S::ACCEPTED, S::PARTIALLY_FILLED, S::REPLACED, S::ACCEPTED}));
    const auto events = h.eventsFor(1);
    EXPECT_EQ(events[3].order.price, Price::fromDouble(60000.0));
    EXPECT_EQ(events[3].order.filledQuantity, qty("0.2"));
    EXPECT_EQ(events[3].newOrder.price, Price::fromDouble(59000.0));
    EXPECT_EQ(events[4].order.price, Price::fromDouble(59000.0));
    expectLive(h, 59000.0, "1500");

    // The new size is what is left to fill.
    h.feed(fillOf(cloid, kNewOid, kTid2, "0.3", "59000.0"));
    const auto filled = h.eventsFor(1).back();
    EXPECT_EQ(filled.status, S::FILLED);
    EXPECT_EQ(filled.fillQty, qty("0.3"));
    EXPECT_EQ(filled.order.price, Price::fromDouble(59000.0));
    EXPECT_EQ(filled.order.filledQuantity, qty("0.3"));
    EXPECT_EQ(h.tracker.getStatus(1), S::FILLED);
  }
}

// A fill of the old order that is reported after REPLACED moves the position
// and nothing else: the order the id names now has not filled.
TEST(HyperliquidModifySameId, ALateFillOfTheOldOrderIsNotAFillOfTheNewOne)
{
  for (const char* size : {"0.2", "0.5"})
  {
    SCOPED_TRACE(size);
    Harness h(noQueries());
    h.openStream();
    const std::string cloid = h.rest(h.limit(1));
    h.executor->replaceOrder(1, h.limit(1, 59000.0, 0.3));
    h.feedModify(cloid, kNewOid, kOldOid);
    h.feed(fillOf(cloid, kOldOid, kTid1, size, "60000.0"));

    EXPECT_EQ(statusesOf(h, 1),
              (Statuses{S::SUBMITTED, S::REPLACED, S::ACCEPTED, S::PARTIALLY_FILLED}));
    const auto late = h.eventsFor(1).back();
    EXPECT_EQ(late.fillQty, qty(size));
    EXPECT_EQ(late.fillPrice, price("60000.0"));
    EXPECT_EQ(late.order.price, Price::fromDouble(60000.0));
    EXPECT_TRUE(late.isOfEarlierOrder);
    expectLive(h, 59000.0, "1500");

    h.feed(fillOf(cloid, kNewOid, kTid2, "0.1", "59000.0"));
    EXPECT_EQ(h.eventsFor(1).back().order.filledQuantity, qty("0.1"));
    EXPECT_FALSE(h.eventsFor(1).back().isOfEarlierOrder);
    expectLive(h, 59000.0, "1500", "0.1");

    OwnOrders heard;
    for (const OrderEvent& ev : h.eventsFor(1))
    {
      heard.note(ev);
    }
    EXPECT_EQ(heard.get(1)->filled, qty("0.1"));
  }
}

// The answer to the submit can come after the one to the modify, and tell of a
// fill at once.
TEST(HyperliquidModifySameId, AFillInALateAnswerToTheSubmitIsOfTheOldOrder)
{
  for (const OrderId newId : {1, 2})
  {
    SCOPED_TRACE("new id " + std::to_string(newId));
    Harness h(noQueries());
    h.exchangeTransport->hold = true;
    h.exchangeTransport->holdType = "order";
    h.exchangeTransport->queue("order", orderAnswer({filled(kOldOid, "0.2")}));
    h.executor->submitOrder(h.limit(1));
    h.executor->replaceOrder(1, h.limit(newId, 59000.0));
    ASSERT_TRUE(h.waitStatus(1, S::REPLACED));

    h.exchangeTransport->deliver("order");

    const OrderEvent late = h.eventsFor(1).back();
    EXPECT_EQ(late.status, S::PARTIALLY_FILLED);
    EXPECT_EQ(late.fillQty, qty("0.2"));
    EXPECT_EQ(late.isOfEarlierOrder, newId == 1);
    EXPECT_EQ(h.tracker.get(newId)->filled, Quantity{});
  }
}

// The new order's end is the id's end, and no frame of the old one is.
TEST(HyperliquidModifySameId, OnlyTheEndOfTheNewOrderEndsTheId)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.feedModify(cloid, kNewOid, kOldOid);
  h.feed(orderUpdatesFrame({{kOldOid, cloid, "canceled"}}));
  expectLive(h, 59000.0, "1500");
  EXPECT_EQ(h.countFor(1, S::CANCELED), 0u);

  h.feed(orderUpdatesFrame({{kNewOid, cloid, "canceled"}}));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED, S::ACCEPTED, S::CANCELED}));
  EXPECT_EQ(h.eventsFor(1).back().order.price, Price::fromDouble(59000.0));
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
}

// A stream with no tracker of its own leaves the tracker to the executor, so
// until the modify is answered the tracker still holds the old order. A cancel
// and the next modify name the order the venue has.
TEST(HyperliquidModifySameId, TheNewOrderIsNamedWhileTheTrackerStillHoldsTheOldOne)
{
  Harness h(noQueries());
  h.openStream(/*withTracker=*/false);
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "modify";
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.feedModify(cloid, kNewOid, kOldOid);
  ASSERT_EQ(h.countFor(1, S::REPLACED), 1u);
  ASSERT_EQ(h.tracker.get(1)->localOrder.price, Price::fromDouble(60000.0));

  h.executor->replaceOrder(1, h.limit(1, 58000.0));
  const auto sent = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent[1].rfind(R"({"type":"modify","oid":1500,)", 0), 0u) << sent[1];
  h.feedModify(cloid, kThirdOid, kNewOid);

  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel"),
            (std::vector<std::string>{cancelByOid(kThirdOid)}));
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(h.countFor(1, S::REPLACED), 2u);
  EXPECT_EQ(h.countFor(1, S::REPLACE_REJECTED), 0u);
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
  EXPECT_EQ(h.tracker.get(1)->localOrder.price, Price::fromDouble(58000.0));
}

// The answer to the first modify is the last to come.
TEST(HyperliquidModifySameId, AnAnswerToAnEarlierModifyLeavesTheLastOrderInTheTracker)
{
  Harness h(noQueries());
  h.openStream(/*withTracker=*/false);
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "modify";
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.feedModify(cloid, kNewOid, kOldOid);
  h.executor->replaceOrder(1, h.limit(1, 58000.0));
  h.feedModify(cloid, kThirdOid, kNewOid);

  for (const size_t second : {1, 0})
  {
    h.exchangeTransport->deliverAt(second);
    expectLive(h, 58000.0, "1700");
  }
  EXPECT_EQ(h.countFor(1, S::REPLACED), 2u);
}

// The stream without a tracker tells the oid to the ledger alone.
TEST(HyperliquidModifySameId, TheOidHeardBeforeTheAnswerToTheSubmitIsUsed)
{
  Harness h(noQueries());
  h.openStream(/*withTracker=*/false);
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  h.executor->submitOrder(h.limit(1));
  const std::string cloid = firstCloid(h.exchangeTransport->actionsOfType("order").at(0));
  h.feed(orderUpdatesFrame({{kOldOid, cloid, "open"}}));
  ASSERT_EQ(h.tracker.get(1)->exchangeOrderId, "");

  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  const auto sent = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(sent[0].rfind(R"({"type":"modify","oid":1000,)", 0), 0u) << sent[0];
}

// A ledger that keeps no finished order forgets the old one at once.
TEST(HyperliquidModifySameId, ALedgerThatForgetsTheOldOrderKeepsTheNewOne)
{
  HyperliquidExecutorOptions options = noQueries();
  options.ledger = std::make_shared<HyperliquidOrderLedger>(std::chrono::hours{24}, 0);
  Harness h(std::move(options));
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.feedModify(cloid, kNewOid, kOldOid);
  h.feed(fillOf(cloid, kNewOid, kTid1, "0.2", "59000.0"));
  expectLive(h, 59000.0, "1500", "0.2");
  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{S::SUBMITTED, S::REPLACED, S::ACCEPTED, S::PARTIALLY_FILLED}));
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel"),
            (std::vector<std::string>{cancelByOid(kNewOid)}));
}

// ------------------------------------------------------------- refused, lost

TEST(HyperliquidModifySameId, ARefusedModifyLeavesTheOrderAsItWas)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->queue("modify", kVenueRefusal);
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACE_REJECTED}));
  EXPECT_EQ(h.eventsFor(1).back().order.price, Price::fromDouble(60000.0));
  EXPECT_EQ(h.eventsFor(1).back().newOrder.price, Price::fromDouble(59000.0));
  expectLive(h, 60000.0, "1000");

  h.feed(fillOf(cloid, kOldOid, kTid1, "0.1", "60000.0"));
  expectLive(h, 60000.0, "1000", "0.1");

  // The id is free for the next try.
  h.executor->replaceOrder(1, h.limit(1, 58000.0));
  const auto sent = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent[1].rfind(R"({"type":"modify","oid":1000,)", 0), 0u) << sent[1];
  EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
  expectLive(h, 58000.0, "");
}

TEST(HyperliquidModifySameId, AModifyThatCouldNotBeSignedIsNotInFlight)
{
  for (const OrderId newId : {1, 2})
  {
    SCOPED_TRACE(newId);
    Harness h(noQueries());
    h.rest(h.limit(1));
    h.signer->refuse = true;
    h.executor->replaceOrder(1, h.limit(newId, 59000.0));
    EXPECT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
    EXPECT_TRUE(h.exchangeTransport->actionsOfType("modify").empty());

    h.signer->refuse = false;
    h.executor->replaceOrder(1, h.limit(newId, 59000.0));
    EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
    EXPECT_EQ(h.tracker.get(newId)->localOrder.price, Price::fromDouble(59000.0));
  }
}

TEST(HyperliquidModifySameId, ASecondModifyBeforeTheFirstIsAnsweredIsRefusedUnsent)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.executor->replaceOrder(1, h.limit(1, 58000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACE_REJECTED}));
  EXPECT_EQ(h.eventsFor(1).back().newOrder.price, Price::fromDouble(58000.0));

  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACE_REJECTED, S::REPLACED}));
  expectLive(h, 59000.0, "");
}

TEST(HyperliquidModifySameId, AnotherOrderIsNotSentUnderTheId)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.executor->submitOrder(h.limit(1, 50000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("order").size(), 1u);
  EXPECT_EQ(h.countFor(1, S::REJECTED), 1u);
  expectLive(h, 59000.0, "");
}

TEST(HyperliquidModifySameId, ALostAnswerIsSettledByTheOrdersTheVenueHas)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->replyTo(R"("oid":1000)", orderStatusAnswer(kOldOid, cloid, "canceled"));
  h.infoTransport->replyTo(R"("oid":"0x)", orderStatusAnswer(kOldOid, cloid, "canceled"));
  h.infoTransport->reply("openOrders", "[" + openOrder(kNewOid, cloid, "59000.0") + "]");
  h.loseModify(1, h.limit(1, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, S::REPLACED));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED}));
  expectLive(h, 59000.0, "1500");
}

TEST(HyperliquidModifySameId, ALostAnswerOfAModifyNotCarriedOutLeavesTheOrderAsItWas)
{
  Harness h(shortQueryOptions(2));
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->replyTo(R"("oid":1000)", orderStatusAnswer(kOldOid, cloid, "open"));
  h.loseModify(1, h.limit(1, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, S::REPLACE_REJECTED));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACE_REJECTED}));
  expectLive(h, 60000.0, "1000");
}

// The replacement filled before anyone could be asked.
TEST(HyperliquidModifySameId, ALostAnswerOfAReplacementThatEndedEndsTheId)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->replyTo(R"("oid":1000)", orderStatusAnswer(kOldOid, cloid, "canceled"));
  h.infoTransport->replyTo(R"("oid":"0x)",
                           orderStatusAnswer(kNewOid, cloid, "canceled", "0.5", "59000.0"));
  h.infoTransport->reply("openOrders", "[]");
  h.loseModify(1, h.limit(1, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, S::CANCELED));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED, S::CANCELED}));
  EXPECT_EQ(h.eventsFor(1).back().order.price, Price::fromDouble(59000.0));
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
}

// An id is free again once its order was rejected, here the one a modify placed.
// What the venue still says of the first two is not about the third.
TEST(HyperliquidModifySameId, AnIdWhoseNewOrderWasRejectedIsFreeAgain)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.feed(orderUpdatesFrame({{kNewOid, cloid, "rejected"}, {kOldOid, cloid, "canceled"}}));
  ASSERT_EQ(h.tracker.getStatus(1), S::REJECTED);

  const std::string next = h.rest(h.limit(1, 58000.0, 0.4));
  ASSERT_EQ(h.exchangeTransport->actionsOfType("order").size(), 2u);
  ASSERT_NE(next, cloid);
  expectLive(h, 58000.0, "1001");
  const size_t before = h.eventsFor(1).size();
  h.feed(orderUpdatesFrame({{kNewOid, cloid, "rejected"}, {kOldOid, cloid, "canceled"}}));
  EXPECT_EQ(h.eventsFor(1).size(), before);
  expectLive(h, 58000.0, "1001");

  h.feed(fillOf(next, 1001, kTid2, "0.4", "58000.0"));
  EXPECT_EQ(h.eventsFor(1).back().status, S::FILLED);
  EXPECT_EQ(h.tracker.getStatus(1), S::FILLED);
}

// ----------------------------------------------------------------- cancels

// The cancel goes by the cloid, which names whichever of the two the venue has.
TEST(HyperliquidModifySameId, ACancelWhileTheModifyIsInFlightEndsTheNewOrder)
{
  for (const char* first : {"cancelByCloid", "modify"})
  {
    SCOPED_TRACE(first);
    Harness h(noQueries());
    h.openStream();
    const std::string cloid = h.rest(h.limit(1));
    h.exchangeTransport->hold = true;
    h.executor->replaceOrder(1, h.limit(1, 59000.0));
    h.executor->cancelOrder(1);
    EXPECT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid"),
              (std::vector<std::string>{cancelByCloid(cloid)}));
    EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancel").empty());

    h.exchangeTransport->deliver(first);
    h.exchangeTransport->deliver();
    EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
    EXPECT_EQ(h.tracker.get(1)->localOrder.price, Price::fromDouble(59000.0));

    h.feedModify(cloid, kNewOid, kOldOid);
    h.feed(orderUpdatesFrame({{kNewOid, cloid, "canceled"}}));
    EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
    EXPECT_EQ(h.countFor(1, S::CANCELED), 1u);
    EXPECT_EQ(h.eventsFor(1).back().status, S::CANCELED);
    EXPECT_EQ(h.eventsFor(1).back().order.price, Price::fromDouble(59000.0));
  }
}

TEST(HyperliquidModifySameId, ACancelWhileARefusedModifyIsInFlightEndsTheOldOrder)
{
  for (const char* first : {"cancelByCloid", "modify"})
  {
    SCOPED_TRACE(first);
    Harness h(noQueries());
    h.rest(h.limit(1));
    h.exchangeTransport->queue("modify", kVenueRefusal);
    h.exchangeTransport->hold = true;
    h.executor->replaceOrder(1, h.limit(1, 59000.0));
    h.executor->cancelOrder(1);
    h.exchangeTransport->deliver(first);
    h.exchangeTransport->deliver();
    EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
    EXPECT_EQ(h.tracker.get(1)->localOrder.price, Price::fromDouble(60000.0));
    EXPECT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
    EXPECT_EQ(h.countFor(1, S::REPLACED), 0u);
  }
}

// The refusal is about the order the strategy knows by now.
TEST(HyperliquidModifySameId, ACancelRefusedAfterTheReplaceTellsOfTheNewOrder)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.exchangeTransport->queue("cancelByCloid", cancelRefused("Order was never placed"));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.executor->cancelOrder(1);
  h.exchangeTransport->deliver("modify");
  h.exchangeTransport->deliver("cancelByCloid");
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED, S::REJECTED}));
  EXPECT_EQ(h.eventsFor(1).back().order.price, Price::fromDouble(59000.0));
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, "cancel rejected: Order was never placed");
  expectLive(h, 59000.0, "");
}

// The old order has its end, REPLACED, and the refusal says nothing of the new one.
TEST(HyperliquidModifySameId, ACancelRefusedAfterAReplaceByAnotherIdIsNotAboutTheNewOrder)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.exchangeTransport->queue("cancelByCloid", cancelRefused("Order was never placed"));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.executor->cancelOrder(1);
  h.exchangeTransport->deliver("modify");
  h.exchangeTransport->deliver("cancelByCloid");
  EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
  EXPECT_EQ(h.countFor(1, S::REJECTED), 0u);
  EXPECT_EQ(h.countFor(2, S::REJECTED), 0u);
}

// The same, for an id that names another order by the time the answer comes: the
// refusal is about neither of them.
TEST(HyperliquidModifySameId, ACancelRefusedAfterTheIdWasSentAgainIsNotAboutTheNewOrder)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->queue("cancelByCloid", cancelRefused("Order was never placed"));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  h.executor->cancelOrder(1);
  h.exchangeTransport->deliver("modify");
  h.feed(orderUpdatesFrame({{kNewOid, cloid, "rejected"}, {kOldOid, cloid, "canceled"}}));
  ASSERT_EQ(h.tracker.getStatus(1), S::REJECTED);
  h.exchangeTransport->hold = false;
  h.rest(h.limit(1, 58000.0));
  expectLive(h, 58000.0, "1001");
  const size_t before = h.eventsFor(1).size();
  h.exchangeTransport->deliver("cancelByCloid");
  for (size_t i = before; i < h.eventsFor(1).size(); ++i)
  {
    EXPECT_NE(h.eventsFor(1)[i].order.price, Price::fromDouble(58000.0));
  }
  expectLive(h, 58000.0, "1001");
}

// ------------------------------------------------------------ trailing stops

// A trailing stop rests at the venue under no cloid. The order that replaces it
// gets one, so the venue's frames and a cancel can name it.
TEST(HyperliquidModifySameId, TheReplacementOfATrailingStopHasACloid)
{
  for (const OrderId newId : {OrderId{1}, OrderId{2}})
  {
    SCOPED_TRACE(newId);
    Harness h(noQueries());
    h.openStream();
    h.executor->submitOrder(trailingStop(h, 1));
    ASSERT_EQ(h.tracker.get(1)->clientOrderId, "");
    const std::string oid = h.tracker.get(1)->exchangeOrderId;
    h.executor->replaceOrder(1, h.limit(newId, 59000.0));
    const auto sent = h.exchangeTransport->actionsOfType("modify");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].rfind(R"({"type":"modify","oid":)" + oid + ",", 0), 0u) << sent[0];
    const std::string cloid = firstCloid(sent[0]);
    ASSERT_FALSE(cloid.empty());
    EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
    EXPECT_EQ(h.tracker.get(newId)->clientOrderId, cloid);

    h.feed(fillOf(cloid, kNewOid, kTid1, "0.2", "59000.0"));
    EXPECT_EQ(h.tracker.get(newId)->filled, qty("0.2"));
    h.executor->cancelOrder(newId);
    EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel"),
              (std::vector<std::string>{cancelByOid(kNewOid)}));
  }
}

// The cancel can name a trailing stop by its oid only. When the modify sent
// before it went through, the venue knows no such order any more, and the
// cancel goes out again for the one that replaced it.
TEST(HyperliquidModifySameId, ACancelThatMissesATrailingStopReachesItsReplacement)
{
  for (const bool modifyFirst : {false, true})
  {
    SCOPED_TRACE(modifyFirst ? "the modify is answered first" : "the cancel is answered first");
    Harness h(noQueries());
    h.executor->submitOrder(trailingStop(h, 1));
    const std::string oid = h.tracker.get(1)->exchangeOrderId;
    h.exchangeTransport->queue("cancel", cancelRefused("Order was already canceled"));
    h.exchangeTransport->hold = true;
    h.executor->replaceOrder(1, h.limit(1, 59000.0));
    h.executor->cancelOrder(1);
    ASSERT_EQ(
        h.exchangeTransport->actionsOfType("cancel"),
        (std::vector<std::string>{R"({"type":"cancel","cancels":[{"a":0,"o":)" + oid + "}]}"}));
    const std::string cloid = firstCloid(h.exchangeTransport->actionsOfType("modify").at(0));
    if (modifyFirst)
    {
      h.exchangeTransport->deliver("modify");
    }
    h.exchangeTransport->deliver("cancel");
    const auto again = h.exchangeTransport->actionsOfType("cancelByCloid");
    ASSERT_EQ(again.size(), 1u);
    EXPECT_NE(again[0].find(cloid), std::string::npos) << again[0];
    h.exchangeTransport->deliver();
    EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
    EXPECT_EQ(h.tracker.get(1)->localOrder.price, Price::fromDouble(59000.0));
    EXPECT_EQ(h.countFor(1, S::REJECTED), 0u);
    EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
  }
}

// Once the modify is known the cancel names the right order, and a refusal is
// the venue's last word.
TEST(HyperliquidModifySameId, ARefusedCancelWithNoModifyInFlightIsNotSentAgain)
{
  Harness h(noQueries());
  h.executor->submitOrder(trailingStop(h, 1));
  h.exchangeTransport->queue("cancel", cancelRefused("Order was already canceled"));
  h.executor->cancelOrder(1);
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancelByCloid").empty());
  EXPECT_EQ(h.countFor(1, S::REJECTED), 1u);
}

// ------------------------------------------------- what the venue has no room for

// The modify of the venue takes no trigger order, and the one that would place
// it anyway leaves the old one standing when its cancel fails.
TEST(HyperliquidModifySameId, AModifyIntoATriggerOrderIsRefusedUnsentWithTheWayToDoIt)
{
  Harness h(noQueries());
  h.executor->submitOrder(h.stopMarket(1));
  h.executor->replaceOrder(1, h.stopMarket(1, 57000.0));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("modify").empty());
  ASSERT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
  const std::string why = h.eventsFor(1).back().rejectReason;
  EXPECT_NE(why.find("cancel the trigger order and submit a new one"), std::string::npos) << why;
  ASSERT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->localOrder.triggerPrice, Price::fromDouble(58000.0));
}

TEST(HyperliquidModifySameId, AModifyAndACancelOverTheRateLimitTellOfTheNewOrder)
{
  HyperliquidExecutorOptions o = noQueries();
  RateLimitConfig& limit = o.rateLimit.emplace();
  limit.capacity = 2;
  limit.refillRate = 1;
  limit.policy = RateLimitPolicy::REJECT;
  HarnessT<HyperliquidOrderExecutorWithRateLimit> h(std::move(o));
  h.executor->submitOrder(h.limit(1));
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  ASSERT_EQ(h.countFor(1, S::REPLACED), 1u);
  h.executor->replaceOrder(1, h.limit(1, 58000.0));
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->allActions().size(), 2u);
  EXPECT_EQ(h.countFor(1, S::REJECTED_RATE_LIMIT), 2u);
  for (const auto& e : h.eventsFor(1))
  {
    if (e.status == S::REJECTED_RATE_LIMIT)
    {
      EXPECT_EQ(e.order.price, Price::fromDouble(59000.0));
    }
  }
  ASSERT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->localOrder.price, Price::fromDouble(59000.0));

  // One that no order has.
  h.executor->replaceOrder(7, h.limit(8, 58000.0));
  EXPECT_EQ(statusesOf(h, 7), Statuses{S::REJECTED_RATE_LIMIT});
}

// A request that waited for the limit is refused when the executor goes, and
// the id names another order by then.
TEST(HyperliquidModifySameId, ARequestThatWaitedForTheLimitTellsOfTheNewOrder)
{
  HyperliquidExecutorOptions o = noQueries();
  RateLimitConfig& limit = o.rateLimit.emplace();
  limit.capacity = 2;
  limit.refillRate = 1;
  limit.policy = RateLimitPolicy::WAIT;
  HarnessT<HyperliquidOrderExecutorWithRateLimit> h(std::move(o));
  h.executor->submitOrder(h.limit(1));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(1, 59000.0));
  // Ahead in the queue: one a second.
  for (int i = 0; i < 60; ++i)
  {
    h.executor->cancelOrder(99);
  }
  h.executor->cancelOrder(1);
  h.executor->replaceOrder(1, h.limit(1, 58000.0));
  h.exchangeTransport->deliver("modify");
  ASSERT_EQ(h.countFor(1, S::REPLACED), 1u);

  h.executor.reset();

  std::vector<Price> told;
  for (const auto& e : h.eventsFor(1))
  {
    if (e.status == S::REJECTED_RATE_LIMIT)
    {
      told.push_back(e.order.price);
    }
  }
  EXPECT_EQ(told, std::vector<Price>(2, Price::fromDouble(59000.0)));
}

}  // namespace

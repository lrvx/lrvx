/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What the executor does with an answer that comes after the user stream has
 * moved the order on: the answer of an order whose id names another one by
 * now, the answers of two modifies in a row, and frames that name an oid
 * nobody has heard before.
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
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hltest;

namespace
{

using S = OrderEventStatus;
using Statuses = std::vector<OrderEventStatus>;

const std::string kUnknownOid = R"({"status":"unknownOid"})";
const std::string kVenueRefusal =
    R"({"status":"err","response":"Cannot modify canceled or filled order"})";

// No account address: only the answers and the stream's frames move an order.
HyperliquidExecutorOptions noQueries()
{
  HyperliquidExecutorOptions o;
  o.venueQueryBackoff.clear();
  return o;
}

std::string refusedOrder(const std::string& why)
{
  return orderAnswer({R"({"error":")" + why + R"("})"});
}

std::string cancelByOid(uint64_t oid)
{
  return R"({"type":"cancel","cancels":[{"a":0,"o":)" + std::to_string(oid) + R"(}],"f":true})";
}

// Holds an order's turn on the calling thread while `other` runs on one of its
// own, gives `other` time to come to the turn, runs `meanwhile`, and lets go.
void whileHoldingTheTurn(Harness& h, OrderId id, const std::function<void()>& other,
                         const std::function<void()>& meanwhile)
{
  std::thread t;
  {
    const auto turn = h.ledger->turn(id);
    ASSERT_TRUE(turn.held());
    t = std::thread(other);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    meanwhile();
  }
  t.join();
}

// A ledger whose turns are waited for as long as a test may hold them.
HyperliquidExecutorOptions patientLedger()
{
  HyperliquidExecutorOptions o = noQueries();
  o.ledger = std::make_shared<HyperliquidOrderLedger>(std::chrono::hours{24}, 250'000,
                                                      std::chrono::seconds{60});
  return o;
}

// The order is alive in the tracker under this oid.
void expectAlive(Harness& h, OrderId id, const std::string& oid)
{
  SCOPED_TRACE("order " + std::to_string(id));
  const auto st = h.tracker.get(id);
  ASSERT_TRUE(st.has_value());
  EXPECT_FALSE(st->isTerminal());
  EXPECT_EQ(st->exchangeOrderId, oid);
}

// ------------------------------------------- the id names another order

// Order 5 is sent and unanswered, the stream reports it rejected, and a second
// order takes the id. Returns the first one's cloid; the second rests under
// oid 1000.
std::string rejectAndReuse5(Harness& h, const std::string& firstAnswer)
{
  h.exchangeTransport->queue("order", firstAnswer);
  h.exchangeTransport->hold = true;
  const std::string first = h.rest(h.limit(5));
  h.exchangeTransport->hold = false;
  h.feed(orderUpdatesFrame({{700, first, "badAloPxRejected"}}));
  EXPECT_TRUE(h.waitStatus(5, S::REJECTED));
  const std::string second = h.rest(h.limit(5, 59000.0));
  EXPECT_NE(first, second);
  return first;
}

void expectTheSecond5Lives(Harness& h)
{
  expectAlive(h, 5, "1000");
  EXPECT_EQ(statusesOf(h, 5), (Statuses{S::SUBMITTED, S::REJECTED, S::SUBMITTED}));
  ASSERT_TRUE(h.ledger->findByOid(1000).has_value());
  EXPECT_EQ(h.ledger->oidOf(5), 1000u);
  EXPECT_EQ(h.tracker.get(5)->localOrder.price, h.limit(5, 59000.0).price);

  // It fills and ends as any order does.
  h.feed(liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.2", .px = "59000.0"}}));
  EXPECT_EQ(h.tracker.get(5)->filled, qty("0.2"));
  h.executor->cancelOrder(5);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel").back(), cancelByOid(1000));
  EXPECT_EQ(h.tracker.getStatus(5), S::CANCELED);
}

TEST(HyperliquidReusedId, ALateAnswerToTheRejectedOrderLeavesTheNextOneAlone)
{
  for (const std::string& answer :
       {refusedOrder("Post only order would have immediately matched"),
        std::string{R"({"status":"err","response":"nope"})"}, std::string{"!HTTP 400: bad request"},
        std::string{"!HTTP 502: bad gateway"}, orderAnswer({resting(700)}),
        orderAnswer({filled(700, "0.5")}), orderAnswer({})})
  {
    SCOPED_TRACE(answer);
    Harness h(noQueries());
    h.openStream();
    rejectAndReuse5(h, answer);
    h.exchangeTransport->deliver("order");
    expectTheSecond5Lives(h);
  }
}

TEST(HyperliquidReusedId, WhatTheVenueSaysOfTheRejectedOrderLeavesTheNextOneAlone)
{
  for (const bool known : {false, true})
  {
    SCOPED_TRACE(known);
    Harness h(shortQueryOptions(3));
    h.openStream();
    h.infoTransport->setHold(true);
    const std::string first = rejectAndReuse5(h, "!HTTP 502: bad gateway");
    h.infoTransport->reply("orderStatus",
                           known ? orderStatusAnswer(700, first, "rejected") : kUnknownOid);
    h.exchangeTransport->deliver("order");
    waitUntil(
        [&]
        {
          return h.infoTransport->heldCount() > 0;
        },
        std::chrono::milliseconds(200));
    h.infoTransport->deliver();
    ASSERT_TRUE(orderStatusAskingStops(h));
    expectTheSecond5Lives(h);
  }
}

// An order placed before a restart has an oid and no cloid here.
TEST(HyperliquidReusedId, ALateAnswerToAModifyOfARecoveredOrderLeavesTheNextOneAlone)
{
  Harness h(noQueries());
  ASSERT_TRUE(h.tracker.onSubmitted(h.limit(5), "777"));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(5, h.limit(6, 59000.0));
  ASSERT_TRUE(h.tracker.onRejected(5, "gone"));
  h.exchangeTransport->hold = false;
  h.rest(h.limit(5, 58000.0));
  ASSERT_TRUE(h.tracker.isActive(5));
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(h.countFor(5, S::REPLACED), 0u);
  EXPECT_EQ(h.countFor(5, S::REPLACE_REJECTED), 1u);
  EXPECT_TRUE(h.tracker.isActive(5));
  EXPECT_FALSE(h.tracker.exists(6));
}

TEST(HyperliquidReusedId, ALateAnswerToACancelOfTheRejectedOrderLeavesTheNextOneAlone)
{
  for (
      const std::string& answer :
      {std::string{
           R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}})"},
       std::string{
           R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[{"error":"gone"}]}}})"},
       std::string{R"({"status":"err","response":"nope"})"}, std::string{"!HTTP 400: bad"}})
  {
    SCOPED_TRACE(answer);
    Harness h(noQueries());
    h.openStream();
    h.exchangeTransport->nextOid = 700;
    const std::string first = h.rest(h.limit(5));
    h.exchangeTransport->nextOid = 1000;
    h.exchangeTransport->queue("cancel", answer);
    h.exchangeTransport->hold = true;
    h.executor->cancelOrder(5);
    h.exchangeTransport->hold = false;
    h.feed(orderUpdatesFrame({{700, first, "badAloPxRejected"}}));
    ASSERT_TRUE(h.waitStatus(5, S::REJECTED));
    h.rest(h.limit(5, 59000.0));
    h.exchangeTransport->deliver("cancel");
    expectTheSecond5Lives(h);
  }
}

TEST(HyperliquidReusedId, ALateAnswerToAModifyOfTheRejectedOrderEndsThatModifyOnly)
{
  for (const std::string& answer : {std::string{R"({"status":"ok","response":{"type":"default"}})"},
                                    kVenueRefusal, std::string{"!HTTP 400: bad request"}})
  {
    SCOPED_TRACE(answer);
    Harness h(noQueries());
    h.openStream();
    h.exchangeTransport->nextOid = 700;
    const std::string first = h.rest(h.limit(5));
    h.exchangeTransport->nextOid = 1000;
    h.exchangeTransport->queue("modify", answer);
    h.exchangeTransport->hold = true;
    h.executor->replaceOrder(5, h.limit(6, 58000.0));
    h.exchangeTransport->hold = false;
    h.feed(orderUpdatesFrame({{700, first, "badAloPxRejected"}}));
    ASSERT_TRUE(h.waitStatus(5, S::REJECTED));
    h.rest(h.limit(5, 59000.0));
    h.exchangeTransport->deliver("modify");

    expectAlive(h, 5, "1000");
    EXPECT_EQ(statusesOf(h, 5),
              (Statuses{S::SUBMITTED, S::REJECTED, S::SUBMITTED, S::REPLACE_REJECTED}));
    EXPECT_EQ(h.eventsFor(5).back().newOrder.id, 6u);
    EXPECT_FALSE(h.tracker.exists(6));
    EXPECT_FALSE(h.ledger->knows(6));

    // The id it was to take is free, and the second order can be modified.
    h.executor->replaceOrder(5, h.limit(6, 58000.0));
    EXPECT_EQ(h.tracker.getStatus(5), S::REPLACED);
    EXPECT_TRUE(h.tracker.isActive(6));
  }
}

// The frame about the first order 5 waits for its turn while that order is
// rejected and the id goes to the next one.
TEST(HyperliquidReusedId, AFrameThatWaitedForTheTurnLeavesTheNextOrderAlone)
{
  Harness h(patientLedger());
  h.openStream();
  h.exchangeTransport->queue("order", refusedOrder("nope"));
  h.exchangeTransport->hold = true;
  const std::string first = h.rest(h.limit(5));
  h.exchangeTransport->hold = false;
  whileHoldingTheTurn(
      h, 5,
      [&]
      {
        h.feed(orderUpdatesFrame({{700, first, "canceled"}}));
      },
      [&]
      {
        h.exchangeTransport->deliver("order");
        h.rest(h.limit(5, 59000.0));
      });
  expectTheSecond5Lives(h);
}

TEST(HyperliquidReusedId, ARefusalWaitsForTheOrdersTurn)
{
  Harness h(patientLedger());
  h.exchangeTransport->queue("order", refusedOrder("nope"));
  h.exchangeTransport->hold = true;
  h.rest(h.limit(1));
  whileHoldingTheTurn(
      h, 1,
      [&]
      {
        h.exchangeTransport->deliver("order");
      },
      [&]
      {
        EXPECT_TRUE(h.tracker.isActive(1));
        EXPECT_EQ(h.countFor(1, S::REJECTED), 0u);
      });
  EXPECT_EQ(h.tracker.getStatus(1), S::REJECTED);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REJECTED}));
}

// The answer to a modify of the first order 5 is lost, that order is rejected
// and the id taken again: whatever the venue says or fails to say, the modify
// ends once, and nothing is heard of its replacement.
TEST(HyperliquidReusedId, ALostModifyOfTheRejectedOrderEndsThatModifyOnly)
{
  for (const std::string& answer : {std::string{"badAloPxRejected"}, std::string{}})
  {
    SCOPED_TRACE(answer.empty() ? "every question fails" : answer);
    Harness h(shortQueryOptions(3));
    h.openStream();
    h.exchangeTransport->nextOid = 700;
    const std::string first = h.rest(h.limit(5));
    h.exchangeTransport->nextOid = 1000;
    h.infoTransport->setHold(true);
    h.infoTransport->reply("orderStatus", answer.empty() ? "!HTTP 503: unavailable"
                                                         : orderStatusAnswer(700, first, answer));
    h.loseModify(5, h.limit(6, 58000.0));
    h.feed(orderUpdatesFrame({{700, first, "badAloPxRejected"}}));
    ASSERT_TRUE(h.waitStatus(5, S::REJECTED));
    h.rest(h.limit(5, 59000.0));
    h.infoTransport->setHold(false);
    h.infoTransport->deliver();
    ASSERT_TRUE(h.waitStatus(5, S::REPLACE_REJECTED));
    ASSERT_TRUE(orderStatusAskingStops(h));
    EXPECT_EQ(statusesOf(h, 5),
              (Statuses{S::SUBMITTED, S::REJECTED, S::SUBMITTED, S::REPLACE_REJECTED}));
    EXPECT_TRUE(statusesOf(h, 6).empty());
    EXPECT_FALSE(h.tracker.exists(6));
    expectAlive(h, 5, "1000");
  }
}

// The replacement is rejected and its id taken again while the open orders are
// being read for its oid.
TEST(HyperliquidReusedId, AnOidReadForTheRejectedReplacementIsNotTheNextOrders)
{
  Harness h(shortQueryOptions(3));
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->setHold(true);
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.infoTransport->heldCount() > 0;
      }));
  h.feed(orderUpdatesFrame({{1400, cloid, "badAloPxRejected"}}));
  ASSERT_TRUE(h.waitStatus(2, S::REJECTED));
  h.exchangeTransport->hold = true;
  h.rest(h.limit(2, 57000.0));
  h.infoTransport->reply("openOrders", "[" + openOrder(1500, cloid, "59000.0") + "]");
  h.infoTransport->setHold(false);
  h.infoTransport->deliver();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(h.ledger->oidOf(2).has_value());
  EXPECT_EQ(h.tracker.get(2)->exchangeOrderId, "");
}

// A trailing stop goes out without a cloid: its oid tells the two apart.
TEST(HyperliquidReusedId, ALateAnswerToACancelOfARejectedTrailingStopLeavesTheNextOneAlone)
{
  const auto trailing = [](const Harness& h)
  {
    Order o = h.limit(5, 59000.0);
    o.side = Side::SELL;
    o.type = OrderType::TRAILING_STOP;
    o.trailingCallbackRate = 100;
    return o;
  };
  const auto accepted = [](uint64_t oid)
  {
    return R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":)" +
           std::to_string(oid) + "}}}";
  };
  for (const std::string& answer :
       {std::string{
            R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}})"},
        std::string{R"({"status":"err","response":"nope"})"}})
  {
    SCOPED_TRACE(answer);
    Harness h(noQueries());
    h.openStream();
    h.exchangeTransport->queue("trailingStop", accepted(900));
    h.exchangeTransport->queue("trailingStop", accepted(901));
    h.executor->submitOrder(trailing(h));
    expectAlive(h, 5, "900");
    h.exchangeTransport->queue("cancel", answer);
    h.exchangeTransport->hold = true;
    h.executor->cancelOrder(5);
    h.exchangeTransport->hold = false;
    h.feed(orderUpdatesFrame({{900, std::nullopt, "rejected"}}));
    ASSERT_TRUE(h.waitStatus(5, S::REJECTED));

    h.executor->submitOrder(trailing(h));
    const Statuses before = statusesOf(h, 5);
    h.exchangeTransport->deliver("cancel");
    expectAlive(h, 5, "901");
    EXPECT_EQ(statusesOf(h, 5), before);
  }
}

// ------------------------------------- an order sent again from REJECTED

TEST(HyperliquidReusedId, AnOrderSentAgainFromItsRejectionLives)
{
  enum class By
  {
    Answer,
    Signer,
    Stream
  };
  for (const By by : {By::Answer, By::Signer, By::Stream})
  {
    SCOPED_TRACE(static_cast<int>(by));
    std::atomic<int> left{3};
    Harness h(noQueries());
    h.openStream();
    h.log.onEvent = [&](const OrderEvent& ev)
    {
      if (ev.status == S::REJECTED && left.fetch_sub(1) > 0)
      {
        h.signer->refuse = by == By::Signer && left > 0;
        if (by == By::Answer && left > 0)
        {
          h.exchangeTransport->queue("order", refusedOrder("nope"));
        }
        h.executor->submitOrder(h.limit(5, 59000.0));
      }
    };
    if (by == By::Answer)
    {
      h.exchangeTransport->queue("order", refusedOrder("nope"));
    }
    h.signer->refuse = by == By::Signer;
    h.exchangeTransport->hold = by == By::Stream;
    const std::string first = h.rest(h.limit(5));
    if (by == By::Stream)
    {
      left = 1;
      h.exchangeTransport->hold = false;
      h.feed(orderUpdatesFrame({{700, first, "badAloPxRejected"}}));
    }
    ASSERT_TRUE(waitUntil(
        [&]
        {
          const auto st = h.tracker.get(5);
          return left <= 0 && st && !st->isTerminal() && !st->exchangeOrderId.empty();
        }));
    const Statuses seen = statusesOf(h, 5);
    EXPECT_EQ(seen.back(), S::SUBMITTED);
    const uint64_t oid = *h.ledger->oidOf(5);
    h.feed(liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = oid, .sz = "0.5", .px = "59000.0"}}));
    EXPECT_EQ(h.tracker.getStatus(5), S::FILLED);
    EXPECT_EQ(statusesOf(h, 5).back(), S::FILLED);
    EXPECT_EQ(h.foreignFills, 0u);
  }
}

// The answer and the stream report the rejection at once, and the order goes
// out again from whichever is heard. One rejection, one new order, and it
// lives.
TEST(HyperliquidReusedId, ARejectionFromBothSidesAtOnceIsOneAndTheNextOrderLives)
{
  for (int round = 0; round < 100; ++round)
  {
    SCOPED_TRACE(round);
    std::atomic<int> rejections{0};
    Harness h(noQueries());
    h.openStream();
    h.log.onEvent = [&](const OrderEvent& ev)
    {
      if (ev.status == S::REJECTED && rejections.fetch_add(1) == 0)
      {
        h.executor->submitOrder(h.limit(5, 59000.0));
      }
    };
    h.exchangeTransport->queue("order", refusedOrder("nope"));
    h.exchangeTransport->hold = true;
    const std::string first = h.rest(h.limit(5));
    h.exchangeTransport->hold = false;

    std::atomic<bool> go{false};
    std::thread answer(
        [&]
        {
          while (!go.load())
          {
          }
          h.exchangeTransport->deliver("order");
        });
    std::thread frame(
        [&]
        {
          while (!go.load())
          {
          }
          h.feed(orderUpdatesFrame({{700, first, "badAloPxRejected"}}));
        });
    go.store(true);
    answer.join();
    frame.join();
    ASSERT_TRUE(waitUntil(
        [&]
        {
          const auto st = h.tracker.get(5);
          return st && !st->isTerminal() && st->exchangeOrderId == "1000";
        }));
    ASSERT_EQ(statusesOf(h, 5), (Statuses{S::SUBMITTED, S::REJECTED, S::SUBMITTED}));
    ASSERT_EQ(h.exchangeTransport->actionsOfType("order").size(), 2u);
  }
}

// -------------------------------------- oids first heard from the stream

// The stream's oid serves the cancel before the order's answer has come.
TEST(HyperliquidOidFromTheStream, ACancelBeforeTheAnswerGoesByTheOidOfTheFrame)
{
  Harness h(noQueries());
  h.openStream();
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string cloid = h.rest(h.limit(1));
  h.feed(orderUpdatesFrame({{1000, cloid, "open"}}));
  expectAlive(h, 1, "1000");
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->allActions().back(), cancelByOid(1000));
}

// Order 1 is modified before anything named its oid, and its own frame comes
// after the modify's answer.
TEST(HyperliquidOidFromTheStream, AnOldOrdersFrameAfterItsReplaceStaysItsOwn)
{
  for (const bool byFill : {false, true})
  {
    SCOPED_TRACE(byFill);
    Harness h(noQueries());
    h.openStream();
    h.exchangeTransport->hold = true;
    h.exchangeTransport->holdType = "order";
    const std::string cloid = h.rest(h.limit(1));
    h.executor->replaceOrder(1, h.limit(2, 59000.0));
    ASSERT_TRUE(h.waitStatus(1, S::REPLACED));

    h.feed(byFill ? liveFrame({Fill{.time = kT1,
                                    .tid = kTid1,
                                    .oid = 1000,
                                    .sz = "0.2",
                                    .px = "60000.0",
                                    .cloid = cloid}})
                  : orderUpdatesFrame({{1000, cloid, "open"}}));
    // A fill does not tell which of the two its oid is of: it waits.
    EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
    EXPECT_EQ(h.ledger->oidOf(1), byFill ? std::nullopt : std::optional<uint64_t>{1000});
    EXPECT_FALSE(h.ledger->oidOf(2).has_value());
    EXPECT_EQ(h.tracker.get(2)->filled, Quantity{});

    h.feedModify(cloid, 1500, 1000);
    EXPECT_EQ(h.tracker.get(1)->filled, byFill ? qty("0.2") : Quantity{});
    expectAlive(h, 2, "1500");
    h.exchangeTransport->deliver();
    expectAlive(h, 2, "1500");
    EXPECT_EQ(h.tracker.getStatus(1), S::REPLACED);
    EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
    EXPECT_EQ(statusesOf(h, 1), byFill ? (Statuses{S::SUBMITTED, S::REPLACED, S::PARTIALLY_FILLED})
                                       : (Statuses{S::SUBMITTED, S::REPLACED}));
    EXPECT_EQ(statusesOf(h, 2), (Statuses{S::ACCEPTED}));

    h.executor->cancelOrder(2);
    EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel"),
              (std::vector<std::string>{cancelByOid(1500)}));
    EXPECT_EQ(h.foreignFills, 0u);
  }
}

// Two modifies answered before any frame: each frame finds its own order.
TEST(HyperliquidOidFromTheStream, FramesOfTwoModifiesAfterTheirAnswersFindTheirOrders)
{
  Harness h(noQueries());
  h.openStream();
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.executor->replaceOrder(2, h.limit(3, 58000.0));
  ASSERT_TRUE(h.waitStatus(2, S::REPLACED));

  h.feed(orderUpdatesFrame({{1000, cloid, "open"}}));
  h.feedModify(cloid, 1500, 1000);
  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = 1500, .sz = "0.1", .px = "59000.0", .cloid = cloid}}));
  h.feedModify(cloid, 2000, 1500);
  EXPECT_EQ(h.ledger->oidOf(1), 1000u);
  EXPECT_EQ(h.ledger->oidOf(2), 1500u);
  EXPECT_EQ(h.ledger->oidOf(3), 2000u);
  expectAlive(h, 3, "2000");
  EXPECT_EQ(h.tracker.getStatus(1), S::REPLACED);
  EXPECT_EQ(h.tracker.getStatus(2), S::REPLACED);
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.1"));
  EXPECT_EQ(h.tracker.get(3)->filled, Quantity{});
  EXPECT_EQ(statusesOf(h, 3), (Statuses{S::ACCEPTED}));
}

// The replacement fills before any frame or answer tells of the modify.
TEST(HyperliquidOidFromTheStream, AFillOfTheReplacementAheadOfEverythingCommitsTheReplace)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = 1500, .sz = "0.2", .px = "59000.0", .cloid = cloid}}));
  EXPECT_EQ(h.foreignFills, 0u);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED}));
  EXPECT_EQ(statusesOf(h, 2), (Statuses{S::PARTIALLY_FILLED}));
  EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.2"));
  expectAlive(h, 2, "1500");
}

// A fill names the oid of an order nothing else has named: the tracker learns
// it, and the cancel goes by it.
TEST(HyperliquidOidFromTheStream, AFillNamesTheOidOfAnOrderStillUnanswered)
{
  Harness h(noQueries());
  h.openStream();
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string cloid = h.rest(h.limit(1));
  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.2", .px = "60000.0", .cloid = cloid}}));
  expectAlive(h, 1, "1000");
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.2"));
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->allActions().back(), cancelByOid(1000));
}

// Without a modify in flight the cloid does not make an oid older than the
// order's own its own.
TEST(HyperliquidOidFromTheStream, AFillUnderAnOlderOidIsNotTheOrders)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.feed(liveFrame(
      {Fill{.time = kT1, .tid = kTid1, .oid = 900, .sz = "0.2", .px = "60000.0", .cloid = cloid}}));
  EXPECT_EQ(h.foreignFills, 1u);
  EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
  EXPECT_FALSE(h.ledger->findByOid(900).has_value());
  expectAlive(h, 1, "1000");
}

// The modify is in flight and nothing has named the old order's oid: a fill
// alone does not say whose oid it carries, and waits for the frame that does.
TEST(HyperliquidOidFromTheStream, AFillDuringAModifyNamesNoOidOfAnOrderWithoutOne)
{
  Harness h(noQueries());
  h.openStream();
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = 1500, .sz = "0.2", .px = "59000.0", .cloid = cloid}}));
  EXPECT_FALSE(h.ledger->oidOf(1).has_value());
  EXPECT_TRUE(statusesOf(h, 1).empty());

  h.feedModify(cloid, 1500, 1000);
  EXPECT_EQ(h.ledger->oidOf(1), 1000u);
  EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.2"));
  expectAlive(h, 2, "1500");
  h.feed(liveFrame({Fill{.time = kT2, .tid = kTid2, .oid = 1500, .sz = "0.1", .px = "59000.0"}}));
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.3"));
}

TEST(HyperliquidOidFromAnAnswer, AnOidOfAnotherOrderIsNotTaken)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.exchangeTransport->nextOid = 1000;
  const std::string cloid = h.rest(h.limit(2, 59000.0));
  expectAlive(h, 1, "1000");
  expectAlive(h, 2, "");
  h.executor->cancelOrder(2);
  EXPECT_EQ(cloidsOf(h.exchangeTransport->allActions().back()).size(), 0u);
  EXPECT_NE(h.exchangeTransport->allActions().back().find(cloid), std::string::npos);
  expectAlive(h, 1, "1000");
}

// The open orders still show the old order, which nobody has named the oid of.
TEST(HyperliquidOidFromAnAnswer, TheOldOrdersRowIsNotTheReplacements)
{
  Harness h(shortQueryOptions(6));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("openOrders", "[" + openOrder(1000, cloid, "60000.0") + "]");
  h.infoTransport->reply("openOrders", "[" + openOrder(1500, cloid, "59000.0") + "]");
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.tracker.get(2)->exchangeOrderId.empty();
      }));
  expectAlive(h, 2, "1500");
  h.exchangeTransport->deliver();
  EXPECT_EQ(h.ledger->oidOf(1), 1000u);
}

// The venue shows the order open while its modify is unanswered: the order is
// known to rest, whatever comes of the modify.
TEST(HyperliquidOidFromAnAnswer, ALostOrderFoundOpenDoesNotWaitForItsModify)
{
  Harness h;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "open"));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.exchangeTransport->deliver("order");
  ASSERT_TRUE(h.waitStatus(1, S::SUBMITTED));
  expectAlive(h, 1, "1000");
  EXPECT_TRUE(h.ledger->replacePending(1));
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED}));
}

// The venue names the replacement to the question about the lost order, before
// the modify's own answer: the replacement is in the tracker with REPLACED.
TEST(HyperliquidOidFromAnAnswer, ALostOrderFoundReplacedPutsTheReplacementInTheTracker)
{
  Harness h;
  h.openStream(false);
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(h.limit(1));
  h.feed(orderUpdatesFrame({{1000, cloid, "open"}}));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1500, cloid, "open", "0.5", "59000.0"));
  h.exchangeTransport->deliver("order");
  ASSERT_TRUE(h.waitStatus(1, S::REPLACED));
  EXPECT_EQ(h.tracker.getStatus(1), S::REPLACED);
  expectAlive(h, 2, "1500");
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
  expectAlive(h, 2, "1500");
}

// The modify is carried out and its replacement filled before anything names the
// first order's oid. The fill waits for that, and is the replacement's.
TEST(HyperliquidOidFromTheStream, AFillAheadOfTheFramesIsTheReplacements)
{
  for (const std::string heard : {"the open frame", "the modify's frame", "the order's answer"})
  {
    SCOPED_TRACE(heard);
    Harness h(noQueries());
    h.openStream();
    h.exchangeTransport->hold = true;
    h.exchangeTransport->holdType = "order";
    const std::string cloid = h.rest(h.limit(1));
    h.executor->replaceOrder(1, h.limit(2, 59000.0));
    ASSERT_EQ(h.tracker.getStatus(1), S::REPLACED);
    h.feed(liveFrame({Fill{
        .time = kT1, .tid = kTid1, .oid = 1500, .sz = "0.2", .px = "59000.0", .cloid = cloid}}));
    EXPECT_FALSE(h.ledger->findByOid(1500).has_value());
    EXPECT_EQ(h.countFor(1, S::PARTIALLY_FILLED) + h.countFor(2, S::PARTIALLY_FILLED), 0u);

    if (heard == "the open frame")
    {
      h.feed(orderUpdatesFrame({{1000, cloid, "open"}}));
    }
    if (heard == "the order's answer")
    {
      h.exchangeTransport->deliver();
    }
    h.feedModify(cloid, 1500, 1000);
    h.exchangeTransport->deliver();
    EXPECT_EQ(h.ledger->oidOf(1), 1000u);
    EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
    EXPECT_EQ(h.tracker.get(2)->filled, qty("0.2"));
    expectAlive(h, 2, "1500");
    EXPECT_EQ(h.countFor(2, S::CANCELED), 0u);
    EXPECT_EQ(h.foreignFills, 0u);

    h.feed(liveFrame({Fill{.time = kT2, .tid = kTid2, .oid = 1500, .sz = "0.1", .px = "59000.0"}}));
    EXPECT_EQ(h.tracker.get(2)->filled, qty("0.3"));
    h.executor->cancelOrder(2);
    EXPECT_NE(h.exchangeTransport->allActions().back().find("1500"), std::string::npos);
    EXPECT_EQ(h.tracker.getStatus(2), S::CANCELED);
    EXPECT_EQ(h.tracker.activeOrderCount(), 0u);
  }
}

// A replacement that ends at once is in the modify's frame with its end, in
// either place. The older oid is the old order's.
TEST(HyperliquidOidFromTheStream, AReplacementThatEndsInTheModifysFrameHasTheNewerOid)
{
  for (const std::string end : {"filled", "badAloPxRejected"})
  {
    for (const bool newFirst : {true, false})
    {
      for (const bool answered : {true, false})
      {
        SCOPED_TRACE(end + (newFirst ? ", new row first" : ", old row first") +
                     (answered ? ", modify answered" : ", modify in flight"));
        Harness h(noQueries());
        h.openStream();
        h.exchangeTransport->hold = true;
        h.exchangeTransport->holdType = answered ? "order" : "";
        const std::string cloid = h.rest(h.limit(1));
        h.executor->replaceOrder(1, h.limit(2, 59000.0));
        const bool isFilled = end == "filled";
        if (isFilled)
        {
          h.feed(liveFrame({Fill{.time = kT1,
                                 .tid = kTid1,
                                 .oid = 1500,
                                 .sz = "0.5",
                                 .px = "59000.0",
                                 .cloid = cloid}}));
        }
        h.feed(newFirst ? orderUpdatesFrame({{1500, cloid, end}, {1000, cloid, "canceled"}})
                        : orderUpdatesFrame({{1000, cloid, "canceled"}, {1500, cloid, end}}));
        h.exchangeTransport->deliver();

        EXPECT_EQ(h.ledger->oidOf(1), 1000u);
        EXPECT_EQ(h.ledger->oidOf(2), 1500u);
        EXPECT_EQ(h.tracker.getStatus(1), S::REPLACED);
        EXPECT_EQ(h.tracker.getStatus(2), isFilled ? S::FILLED : S::REJECTED);
        EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
        EXPECT_EQ(h.tracker.get(2)->filled, isFilled ? qty("0.5") : Quantity{});
        EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
        EXPECT_EQ(h.countFor(1, S::CANCELED), 0u);
        EXPECT_EQ(h.countFor(2, S::CANCELED), 0u);
        EXPECT_EQ(h.tracker.activeOrderCount(), 0u);
      }
    }
  }
}

// ------------------------------------------- fills after the order's end

TEST(HyperliquidLateFill, AFillAfterAConfirmedCancelIsCounted)
{
  Harness h(noQueries());
  h.openStream();
  h.rest(h.limit(1));
  h.executor->cancelOrder(1);
  ASSERT_EQ(h.tracker.getStatus(1), S::CANCELED);
  const std::string frame =
      liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.2", .px = "60000.0"}});
  h.feed(frame);
  h.feed(frame);
  EXPECT_EQ(h.countFor(1, S::PARTIALLY_FILLED), 1u);
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.2"));
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
}

// The stream has no tracker, and the order is canceled and filled in part before
// its own answer comes: the answer, or the question asked for a lost one, brings
// the tracker the oid and the fill.
TEST(HyperliquidLateFill, TheAnswerToAnEndedOrderBringsTheTrackerItsFills)
{
  for (const bool lost : {false, true})
  {
    SCOPED_TRACE(lost);
    Harness h;
    h.openStream(false);
    if (lost)
    {
      h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
    }
    h.exchangeTransport->hold = true;
    h.exchangeTransport->holdType = "order";
    const std::string cloid = h.rest(h.limit(1));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
    h.executor->cancelOrder(1);
    ASSERT_EQ(h.tracker.getStatus(1), S::CANCELED);
    h.feed(liveFrame({Fill{
        .time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.2", .px = "60000.0", .cloid = cloid}}));
    ASSERT_EQ(h.tracker.get(1)->filled, Quantity{});
    h.exchangeTransport->deliver("order");
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return h.tracker.get(1)->exchangeOrderId == "1000";
        }));
    EXPECT_TRUE(waitUntil(
        [&]
        {
          return h.tracker.get(1)->filled == qty("0.2");
        }));
    EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
  }
}

// The same of a replacement, whose oid is read from the open orders.
TEST(HyperliquidLateFill, TheOidOfAnEndedReplacementBringsTheTrackerItsFills)
{
  Harness h;
  h.openStream(false);
  h.infoTransport->setHold(true);
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.infoTransport->heldCount() > 0;
      }));
  h.executor->cancelOrder(2);
  ASSERT_EQ(h.tracker.getStatus(2), S::CANCELED);
  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = 1500, .sz = "0.2", .px = "59000.0", .cloid = cloid}}));
  ASSERT_EQ(h.tracker.get(2)->filled, Quantity{});
  h.infoTransport->deliver();
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.get(2)->exchangeOrderId == "1500";
      }));
  EXPECT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.get(2)->filled == qty("0.2");
      }));
  EXPECT_EQ(h.tracker.getStatus(2), S::CANCELED);
}

// Two modifies of a partly filled order. An order is FILLED when its own fills
// reach its own size, whatever its predecessors filled.
TEST(HyperliquidLateFill, EachOrderOfTwoModifiesFillsAgainstItsOwnSize)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1, 60000.0, 0.5));
  h.feed(liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.3", .px = "60000.0"}}));
  h.executor->replaceOrder(1, h.limit(2, 59000.0, 0.2));
  h.feedModify(cloid, 1500, 1000);
  h.executor->replaceOrder(2, h.limit(3, 58000.0, 0.4));
  h.feedModify(cloid, 2000, 1500);

  h.feed(liveFrame({Fill{.time = kT2, .tid = kTid2, .oid = 2000, .sz = "0.2", .px = "58000.0"}}));
  EXPECT_EQ(h.tracker.getStatus(3), S::PARTIALLY_FILLED);
  h.feed(liveFrame({Fill{.time = kT3, .tid = kTid3, .oid = 2000, .sz = "0.2", .px = "58000.0"}}));
  EXPECT_EQ(h.tracker.getStatus(3), S::FILLED);
  EXPECT_EQ(statusesOf(h, 3), (Statuses{S::ACCEPTED, S::PARTIALLY_FILLED, S::FILLED}));
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.3"));
  EXPECT_EQ(h.tracker.get(2)->filled, Quantity{});
  EXPECT_EQ(h.tracker.get(3)->filled, qty("0.4"));
}

// ------------------------------------ two modifies, answers out of order

const std::string kDone = R"({"status":"ok","response":{"type":"default"}})";

// The stream confirms 1 -> 2 before its answer, which is held, and 2 -> 3 is
// sent. Its answer is held as well.
std::string twoModifiesInFlight(Harness& h, const std::string& first, const std::string& second)
{
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->queue("modify", first);
  h.exchangeTransport->queue("modify", second);
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feedModify(cloid, 1500, 1000);
  EXPECT_TRUE(h.waitStatus(1, S::REPLACED));
  h.executor->replaceOrder(2, h.limit(3, 58000.0));
  EXPECT_TRUE(h.ledger->replacePending(2));
  h.exchangeTransport->hold = false;
  return cloid;
}

TEST(HyperliquidTwoModifies, TheFirstAnswerSettlesNothingOfTheSecond)
{
  for (const std::string& first :
       {kDone, kVenueRefusal, std::string{"!HTTP 400: bad request"}, std::string{"!HTTP 502: bad"}})
  {
    for (const bool carriedOut : {true, false})
    {
      SCOPED_TRACE(first + (carriedOut ? ", second done" : ", second refused"));
      Harness h(noQueries());
      const std::string cloid = twoModifiesInFlight(h, first, carriedOut ? kDone : kVenueRefusal);

      h.exchangeTransport->deliverAt(0);
      EXPECT_TRUE(h.ledger->replacePending(2)) << "the second is still in flight";
      expectAlive(h, 2, "1500");
      EXPECT_FALSE(h.tracker.exists(3));
      EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED}));
      EXPECT_EQ(statusesOf(h, 2), (Statuses{S::ACCEPTED}));

      h.exchangeTransport->deliverAt(0);
      EXPECT_FALSE(h.ledger->replacePending(2));
      EXPECT_EQ(statusesOf(h, 2),
                (Statuses{S::ACCEPTED, carriedOut ? S::REPLACED : S::REPLACE_REJECTED}));
      EXPECT_EQ(h.eventsFor(2).back().newOrder.id, 3u);
      if (carriedOut)
      {
        EXPECT_EQ(h.tracker.getStatus(2), S::REPLACED);
        h.feedModify(cloid, 2000, 1500);
        expectAlive(h, 3, "2000");
      }
      else
      {
        expectAlive(h, 2, "1500");
        EXPECT_FALSE(h.tracker.exists(3));
        EXPECT_FALSE(h.ledger->knows(3));
      }
      EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
    }
  }
}

TEST(HyperliquidTwoModifies, AnswersInReverseOrderEndWithTheSameOrders)
{
  for (const std::string& first :
       {kDone, kVenueRefusal, std::string{"!HTTP 400: bad request"}, std::string{"!HTTP 502: bad"}})
  {
    for (const bool frameBetween : {true, false})
    {
      SCOPED_TRACE(first + (frameBetween ? ", frame between" : ", frame last"));
      Harness h(noQueries());
      const std::string cloid = twoModifiesInFlight(h, first, kDone);
      h.exchangeTransport->deliverAt(1);
      EXPECT_EQ(h.tracker.getStatus(2), S::REPLACED);
      EXPECT_TRUE(h.tracker.isActive(3));
      if (frameBetween)
      {
        h.feedModify(cloid, 2000, 1500);
      }
      h.exchangeTransport->deliverAt(0);
      if (!frameBetween)
      {
        h.feedModify(cloid, 2000, 1500);
      }
      EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED}));
      EXPECT_EQ(statusesOf(h, 2), (Statuses{S::ACCEPTED, S::REPLACED}));
      EXPECT_EQ(statusesOf(h, 3), (Statuses{S::ACCEPTED}));
      EXPECT_EQ(h.tracker.getStatus(1), S::REPLACED);
      EXPECT_EQ(h.tracker.getStatus(2), S::REPLACED);
      expectAlive(h, 3, "2000");
      EXPECT_EQ(h.tracker.activeOrderCount(), 1u);
      EXPECT_EQ(h.tracker.get(3)->localOrder.price, h.limit(3, 58000.0).price);
    }
  }
}

// ----------------------------------------- a modify of a replaced order

TEST(HyperliquidTwoModifies, AModifyOfAReplacedOrderIsRefusedUnsent)
{
  Harness h(noQueries());
  h.openStream();
  h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_EQ(h.tracker.getStatus(1), S::REPLACED);
  const size_t sent = h.exchangeTransport->allActions().size();
  h.executor->replaceOrder(1, h.limit(3, 58000.0));
  EXPECT_EQ(h.exchangeTransport->allActions().size(), sent);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED, S::REPLACE_REJECTED}));
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectUnknownOrder);
  EXPECT_EQ(h.eventsFor(1).back().newOrder.id, 3u);
  // Whatever else is wrong with the request, this comes first.
  for (const Order& next : {h.limit(2, 58000.0), h.stopMarket(3, 58000.0)})
  {
    h.executor->replaceOrder(1, next);
    EXPECT_EQ(h.exchangeTransport->allActions().size(), sent);
    EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectUnknownOrder);
    EXPECT_EQ(h.eventsFor(1).back().newOrder.id, next.id);
  }
  EXPECT_TRUE(h.tracker.isActive(2));
  EXPECT_FALSE(h.tracker.exists(3));
  EXPECT_FALSE(h.ledger->knows(3));
}

// The stream has no tracker, so the ledger alone knows of the replace until
// the modify is answered.
TEST(HyperliquidTwoModifies, AModifyOfAnOrderTheStreamSawReplacedIsRefusedUnsent)
{
  Harness h(noQueries());
  h.openStream(false);
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feedModify(cloid, 1500, 1000);
  ASSERT_TRUE(h.waitStatus(1, S::REPLACED));
  ASSERT_TRUE(h.tracker.isActive(1));
  h.executor->replaceOrder(1, h.limit(3, 58000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  ASSERT_TRUE(h.waitStatus(1, S::REPLACE_REJECTED));
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectUnknownOrder);
  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  EXPECT_EQ(h.countFor(1, S::REPLACE_REJECTED), 2u);
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectUnknownOrder);
  EXPECT_FALSE(h.ledger->replacePending(2));
  EXPECT_FALSE(h.ledger->knows(3));
}

// A trailing stop has no cloid, so the tracker alone knows of its replace.
TEST(HyperliquidTwoModifies, AModifyOfAReplacedTrailingStopIsRefusedUnsent)
{
  Harness h(noQueries());
  Order trailing = h.limit(1, 59000.0);
  trailing.side = Side::SELL;
  trailing.type = OrderType::TRAILING_STOP;
  trailing.trailingCallbackRate = 100;
  h.executor->submitOrder(trailing);
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_EQ(h.tracker.getStatus(1), S::REPLACED);
  h.executor->replaceOrder(1, h.limit(3, 58000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  EXPECT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectUnknownOrder);
  EXPECT_FALSE(h.tracker.exists(3));
}

// Placed before a restart: the tracker has its oid, and the ledger nothing.
TEST(HyperliquidTwoModifies, AModifyOfAReplacedRecoveredOrderIsRefusedUnsent)
{
  Harness h(noQueries());
  ASSERT_TRUE(h.tracker.onSubmitted(h.limit(1), "777"));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_EQ(h.tracker.getStatus(1), S::REPLACED);
  h.executor->replaceOrder(1, h.limit(3, 58000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
  ASSERT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectUnknownOrder);
}

TEST(HyperliquidTwoModifies, AReplacementCannotTakeTheIdOfARecoveredOrder)
{
  Harness h(noQueries());
  ASSERT_TRUE(h.tracker.onSubmitted(h.limit(6), "777"));
  h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(6, 59000.0));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("modify").empty());
  ASSERT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
  EXPECT_NE(h.eventsFor(1).back().rejectReason.find("6 already names another order"),
            std::string::npos);
  expectAlive(h, 6, "777");
  expectAlive(h, 1, "1000");
}

// Until the modify is answered the ledger alone knows the id.
TEST(HyperliquidTwoModifies, AReplacementCannotTakeTheIdOfAnotherReplacement)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.rest(h.limit(5));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.executor->replaceOrder(5, h.limit(2, 58000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  ASSERT_EQ(h.countFor(5, S::REPLACE_REJECTED), 1u);
  EXPECT_NE(h.eventsFor(5).back().rejectReason.find("2 already names another order"),
            std::string::npos);
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(h.countFor(1, S::REPLACED), 1u);
  expectAlive(h, 5, "1001");
}

// Another thread is publishing about one of the two orders: the replace is not
// told of until it is done.
TEST(HyperliquidTwoModifies, AModifyIsSettledInTheTurnsOfBothOrders)
{
  for (const OrderId busy : {OrderId{1}, OrderId{2}})
  {
    for (const bool lost : {false, true})
    {
      SCOPED_TRACE(testing::Message() << "order " << busy << (lost ? ", the answer is lost" : ""));
      HyperliquidExecutorOptions options = shortQueryOptions(lost ? 6 : 0);
      options.ledger = patientLedger().ledger;
      Harness h(std::move(options));
      const std::string cloid = h.rest(h.limit(1));
      const auto untold = [&]
      {
        EXPECT_FALSE(h.ledger->replaced(1));
        EXPECT_EQ(h.countFor(1, S::REPLACED), 0u);
      };
      if (lost)
      {
        h.infoTransport->setHold(true);
        h.infoTransport->reply("orderStatus",
                               orderStatusAnswer(1500, cloid, "open", "0.5", "59000.0"));
        h.infoTransport->reply("openOrders", "[]");
        h.loseModify(1, h.limit(2, 59000.0));
        whileHoldingTheTurn(
            h, busy,
            [&]
            {
              h.infoTransport->setHold(false);
              h.infoTransport->deliver();
            },
            untold);
      }
      else
      {
        h.exchangeTransport->hold = true;
        h.executor->replaceOrder(1, h.limit(2, 59000.0));
        whileHoldingTheTurn(
            h, busy,
            [&]
            {
              h.exchangeTransport->deliver("modify");
            },
            untold);
      }
      ASSERT_TRUE(h.waitStatus(1, S::REPLACED));
      EXPECT_TRUE(waitUntil(
          [&]
          {
            return h.tracker.isActive(2);
          }));
    }
  }
}

// The cancel named the order by its oid, so it ended that order, whatever the
// modify sent after it is answered with.
TEST(HyperliquidModifyAndCancel, ACancelByOidEndsTheOrderWithTheModifyUnanswered)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.exchangeTransport->queue("modify", kVenueRefusal);
  h.exchangeTransport->hold = true;
  h.executor->cancelOrder(1);
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.exchangeTransport->deliver("cancel");
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACE_REJECTED}));
  EXPECT_FALSE(h.tracker.exists(2));
}

// The cancel went by the cloid while the modify was unanswered, and the modify
// was refused: the canceled order is the old one.
TEST(HyperliquidModifyAndCancel, ACancelByCloidEndsTheOrderOnceTheModifyIsRefused)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.exchangeTransport->queue("modify", kVenueRefusal);
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "modify";
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.executor->cancelOrder(1);
  ASSERT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid").size(), 1u);
  ASSERT_TRUE(h.tracker.isActive(1));
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(h.tracker.getStatus(1), S::CANCELED);
  EXPECT_FALSE(h.tracker.exists(2));

  h.executor->replaceOrder(1, h.limit(3, 58000.0));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACE_REJECTED, S::REPLACE_REJECTED}));
}

TEST(HyperliquidTwoModifies, AModifyOfACanceledOrderIsRefusedUnsent)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.executor->cancelOrder(1);
  ASSERT_EQ(h.tracker.getStatus(1), S::CANCELED);
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("modify").empty());
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACE_REJECTED}));
  EXPECT_FALSE(h.ledger->knows(2));
}

// The order ends while its modify is in flight, and the ledger forgets it at
// once: the refusal is still the modify's only answer.
TEST(HyperliquidTwoModifies, AModifyRefusedAfterItsOrderWasForgottenIsStillAnswered)
{
  HyperliquidExecutorOptions options = noQueries();
  options.ledger = std::make_shared<HyperliquidOrderLedger>(std::chrono::hours{24}, 0);
  Harness h(std::move(options));
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->queue("modify", kVenueRefusal);
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feed(orderUpdatesFrame({{1000, cloid, "canceled"}}));
  h.exchangeTransport->deliver("modify");
  EXPECT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
  EXPECT_EQ(h.countFor(1, S::REPLACED), 0u);
  EXPECT_FALSE(h.tracker.exists(2));
}

// The order ends while its modify is in flight: the modify still gets its
// answer, once.
TEST(HyperliquidTwoModifies, AModifyRefusedAfterItsOrderEndedIsStillAnswered)
{
  for (const char* end : {"canceled", "filled"})
  {
    SCOPED_TRACE(end);
    Harness h(noQueries());
    h.openStream();
    const std::string cloid = h.rest(h.limit(1));
    h.exchangeTransport->queue("modify", kVenueRefusal);
    h.exchangeTransport->hold = true;
    h.executor->replaceOrder(1, h.limit(2, 59000.0));
    h.feed(orderUpdatesFrame({{1000, cloid, end}}));
    h.exchangeTransport->deliver("modify");
    EXPECT_EQ(h.countFor(1, S::REPLACE_REJECTED), 1u);
    EXPECT_EQ(h.countFor(1, S::REPLACED), 0u);
    EXPECT_FALSE(h.tracker.exists(2));
  }
}

// ------------------------- the second modify is lost, 2's oid is unknown

// 1 -> 2 is done and nothing has named 2's oid when the answer to 2 -> 3 is
// lost. Prices: 1 is 60000, 2 is 59000, 3 is 58000.
std::string loseTheSecond(Harness& h, const std::function<void(const std::string&)>& venue)
{
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->setHold(true);
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.loseModify(2, h.limit(3, 58000.0));
  venue(cloid);
  EXPECT_TRUE(waitUntil(
      [&]
      {
        return h.infoTransport->heldCount() > 0;
      }));
  // What was asked before the venue had its say is asked again.
  h.infoTransport->deliver();
  h.infoTransport->setHold(false);
  return cloid;
}

TEST(HyperliquidTwoModifies, ALostSecondModifyThatWasNotCarriedOutIsRefused)
{
  Harness h(shortQueryOptions(6));
  loseTheSecond(h,
                [&](const std::string& cloid)
                {
                  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
                  h.infoTransport->reply("openOrders",
                                         "[" + openOrder(1500, cloid, "59000.0") + "]");
                });
  ASSERT_TRUE(h.waitStatus(2, S::REPLACE_REJECTED));
  EXPECT_EQ(h.countFor(2, S::REPLACED), 0u);
  expectAlive(h, 2, "1500");
  EXPECT_EQ(h.ledger->oidOf(2), 1500u);
  EXPECT_FALSE(h.tracker.exists(3));
  h.executor->cancelOrder(2);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel").back(), cancelByOid(1500));
}

TEST(HyperliquidTwoModifies, ALostSecondModifyThatWasCarriedOutIsReplaced)
{
  Harness h(shortQueryOptions(6));
  loseTheSecond(h,
                [&](const std::string& cloid)
                {
                  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
                  h.infoTransport->reply("openOrders",
                                         "[" + openOrder(2000, cloid, "58000.0") + "]");
                });
  ASSERT_TRUE(h.waitStatus(2, S::REPLACED));
  EXPECT_EQ(h.countFor(2, S::REPLACE_REJECTED), 0u);
  expectAlive(h, 3, "2000");
  EXPECT_FALSE(h.ledger->oidOf(2).has_value()) << "2000 is not the order's in between";
  EXPECT_EQ(h.tracker.getStatus(2), S::REPLACED);
}

// The cloid still names order 1, two orders back: that says nothing of 2 or 3.
TEST(HyperliquidTwoModifies, WhatTheVenueSaysOfTheFirstOrderDoesNotSettleTheSecondModify)
{
  Harness h(shortQueryOptions(4));
  loseTheSecond(h,
                [&](const std::string& cloid)
                {
                  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
                  h.infoTransport->reply("openOrders", "[]");
                });
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return loggedError(h, "did not tell what became of it");
      }));
  EXPECT_TRUE(h.ledger->replacePending(2));
  EXPECT_FALSE(h.ledger->oidOf(2).has_value());
  expectAlive(h, 2, "");
  EXPECT_EQ(h.countFor(2, S::REPLACE_REJECTED), 0u);
  EXPECT_EQ(h.countFor(2, S::REPLACED), 0u);
}

// The same with 2's oid known: 2 is canceled, nothing rests, and the order the
// cloid names is not 3.
TEST(HyperliquidTwoModifies, TheFirstOrderUnderTheCloidIsNotTheLastReplacement)
{
  Harness h(shortQueryOptions(3));
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feedModify(cloid, 1500, 1000);
  h.infoTransport->replyTo(R"("oid":1500)",
                           orderStatusAnswer(1500, cloid, "canceled", "0.5", "59000.0"));
  h.infoTransport->replyTo(R"("oid":"0x)", orderStatusAnswer(1000, cloid, "canceled"));
  h.infoTransport->reply("openOrders", "[]");
  h.loseModify(2, h.limit(3, 58000.0));
  ASSERT_TRUE(h.waitStatus(2, S::CANCELED));
  EXPECT_EQ(statusesOf(h, 2), (Statuses{S::ACCEPTED, S::REPLACE_REJECTED, S::CANCELED}));
  EXPECT_FALSE(h.tracker.exists(3));
  EXPECT_FALSE(h.ledger->knows(3));
}

// The answers to an order and to its modify are lost, and the venue names the
// replacement when asked by the cloid.
TEST(HyperliquidTwoModifies, TheCloidMayNameTheReplacementOfAnOrderWhoseAnswerWasLost)
{
  using T = OrderType;
  for (const auto& [type, status] :
       {std::pair{T::LIMIT, "open"}, std::pair{T::LIMIT, "canceled"},
        std::pair{T::STOP_LIMIT, "open"}, std::pair{T::TAKE_PROFIT_LIMIT, "open"}})
  {
    SCOPED_TRACE(testing::Message() << static_cast<int>(type) << " " << status);
    Harness h(shortQueryOptions(6));
    h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
    h.exchangeTransport->hold = true;
    Order order = h.limit(1);
    order.type = type;
    order.triggerPrice = type == T::LIMIT ? Price{} : Price::fromDouble(61000.0);
    const std::string cloid = h.rest(order);
    h.infoTransport->setHold(true);
    h.exchangeTransport->hold = false;
    h.exchangeTransport->deliver("order");
    h.loseModify(1, h.limit(2, 59000.0));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(1500, cloid, status, "0.5", "59000.0"));
    h.infoTransport->reply("openOrders", "[]");
    h.infoTransport->setHold(false);
    h.infoTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, S::REPLACED));
    ASSERT_TRUE(orderStatusAskingStops(h));
    EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED, S::REPLACED}));
    EXPECT_FALSE(h.ledger->oidOf(1).has_value());
    EXPECT_EQ(h.ledger->oidOf(2), 1500u);
    EXPECT_EQ(h.tracker.getStatus(2), std::string{status} == "open" ? S::SUBMITTED : S::CANCELED);
  }
}

// The modify is answered first, and the lookup of the order finds what took its
// place.
TEST(HyperliquidTwoModifies, TheReplacementsRowIsNotTheReplacedOrders)
{
  Harness h(shortQueryOptions(6));
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->setHold(true);
  h.exchangeTransport->hold = false;
  h.exchangeTransport->deliver("order");
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, S::REPLACED));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1500, cloid, "open", "0.5", "59000.0"));
  h.infoTransport->reply("openOrders", "[]");
  h.infoTransport->setHold(false);
  h.infoTransport->deliver();
  ASSERT_TRUE(orderStatusAskingStops(h));
  EXPECT_FALSE(h.ledger->oidOf(1).has_value());
}

// An early "open" proves nothing once later questions fail.
TEST(HyperliquidTwoModifies, AnAnswerFollowedByFailedQuestionsLeavesTheModifyPending)
{
  Harness h(shortQueryOptions(3));
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "open"));
  h.infoTransport->reply("orderStatus", "!HTTP 500: internal server error");
  h.loseModify(1, h.limit(2, 59000.0));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return loggedError(h, "did not tell what became of it");
      }));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{S::SUBMITTED}));
  EXPECT_TRUE(h.ledger->replacePending(1));
  expectAlive(h, 1, "1000");
}

}  // namespace

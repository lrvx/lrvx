/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Hyperliquid executor where it must ask the venue afterwards: an order
 * whose answer was lost, the oid of a modified order's replacement, the
 * clients pointing at one network, and status events shared with the user
 * stream through the ledger.
 *
 * The transports and the harness are hyperliquid_fake_venue.h: /exchange
 * answers on the caller's thread, or holds the answer for the test to deliver
 * later from its own thread; /info answers meta from a fixture (BTC = 0,
 * ETH = 1, ATOM = 2) and every other request from what the test set, or fails
 * it.
 *
 * Offline: no network, no key, no signing.
 */

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

#include "hyperliquid_fake_venue.h"

#include <lrvx/common.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hltest;

namespace
{

TEST(HyperliquidExecutorClients, ClientsOnDifferentHostsRefuseEveryCall)
{
  Harness h(queryOptions(), "https://api.hyperliquid.xyz", "https://api.hyperliquid-testnet.xyz");
  EXPECT_FALSE(h.executor->assetsLoaded());
  const std::string why = h.executor->assetLoadError(HyperliquidAssetClass::Perp);
  EXPECT_NE(why.find("api.hyperliquid.xyz"), std::string::npos) << why;
  EXPECT_NE(why.find("api.hyperliquid-testnet.xyz"), std::string::npos) << why;

  h.executor->submitOrder(h.limit(1));
  std::optional<std::string> twap;
  h.executor->submitTwap(
      HyperliquidTwapRequest{h.btc, Side::BUY, Quantity::fromDouble(0.01), false, 30, false},
      [&](hl::Result<uint64_t> r)
      {
        twap = r.error;
      });
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  EXPECT_EQ(h.eventsFor(1)[0].rejectReason, why);
  ASSERT_TRUE(twap);
  EXPECT_EQ(*twap, why);
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("order").empty());
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("twapOrder").empty());
}

TEST(HyperliquidExecutorClients, TheNetworkSignedForMustBeTheHostsNetwork)
{
  {
    Harness h(queryOptions(), "https://api.hyperliquid-testnet.xyz",
              "https://api.hyperliquid-testnet.xyz", /*mainnet=*/true);
    EXPECT_FALSE(h.executor->assetsLoaded());
    EXPECT_NE(h.executor->assetLoadError(HyperliquidAssetClass::Perp).find("signs for mainnet"),
              std::string::npos);
    h.executor->submitOrder(h.limit(1));
    EXPECT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
    EXPECT_TRUE(h.exchangeTransport->actionsOfType("order").empty());
  }
  {
    Harness h(queryOptions(), "https://api.hyperliquid.xyz", "https://api.hyperliquid.xyz",
              /*mainnet=*/false);
    EXPECT_FALSE(h.executor->assetsLoaded());
    EXPECT_NE(h.executor->assetLoadError(HyperliquidAssetClass::Perp).find("signs for the testnet"),
              std::string::npos);
  }
  for (const bool mainnet : {true, false})
  {
    const std::string url =
        mainnet ? "https://api.hyperliquid.xyz" : "https://API.hyperliquid-testnet.xyz";
    Harness h(queryOptions(), url, url, mainnet);
    EXPECT_TRUE(h.executor->assetsLoaded()) << url;
  }
}

TEST(HyperliquidExecutorLostAnswer, AnErrorBeforeTheRequestLeftRejectsAtOnce)
{
  Harness h;
  h.exchangeTransport->queue("order", "!websocket is not connected");
  h.executor->submitOrder(h.limit(1));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::REJECTED);
  EXPECT_NE(evs[0].rejectReason.find("websocket is not connected"), std::string::npos);
  EXPECT_FALSE(h.tracker.isActive(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.infoTransport->requestsOfType("orderStatus").empty());
}

TEST(HyperliquidExecutorLostAnswer, AnAnswerLostAfterSendingLeavesTheOrderPendingUntilTheVenueSays)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  ASSERT_FALSE(cloid.empty());
  h.exchangeTransport->deliver();

  // Pending: no event, the tracker holds it by its cloid, a cancel reaches it.
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.infoTransport->requestsOfType("orderStatus").size() >= 2;
      }));
  EXPECT_TRUE(h.eventsFor(1).empty()) << "the order may be live: nothing ends it yet";
  ASSERT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->clientOrderId, cloid);
  EXPECT_TRUE(h.tracker.get(1)->exchangeOrderId.empty());
  const std::string ask = h.infoTransport->requestsOfType("orderStatus")[0];
  EXPECT_NE(ask.find(kUser), std::string::npos) << ask;
  EXPECT_NE(ask.find("\"oid\":\"" + cloid + "\""), std::string::npos) << ask;

  h.infoTransport->reply("orderStatus", R"({"status":"unknownOid"})");
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_NE(evs[0].rejectReason.find("never reached the venue"), std::string::npos)
      << evs[0].rejectReason;
  EXPECT_NE(evs[0].rejectReason.find("HTTP 502"), std::string::npos) << evs[0].rejectReason;
  EXPECT_FALSE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REJECTED);
}

TEST(HyperliquidExecutorLostAnswer, WhilePendingACancelGoesByCloid)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!post request timed out after 5000 ms");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1);
      }));
  h.executor->cancelOrder(1);
  const auto cancels = h.exchangeTransport->actionsOfType("cancelByCloid");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find(cloid), std::string::npos) << cancels[0];
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
}

TEST(HyperliquidExecutorLostAnswer, AnOrderTheVenueHoldsGetsItsOidAndIsSubmitted)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!Recv failure: Connection reset by peer");
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(4242, cloid, "open"));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;

  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::SUBMITTED));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.get(1)->exchangeOrderId == "4242";
      }));
  EXPECT_EQ(h.ledger->oidOf(1), 4242u);
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("4242"), 1u);
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.eventsFor(1).size(), 1u);

  h.executor->cancelOrder(1);
  const auto cancels = h.exchangeTransport->actionsOfType("cancel");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find("\"o\":4242"), std::string::npos) << cancels[0];
}

TEST(HyperliquidExecutorLostAnswer, AnOrderTheVenueCanceledOrFilledEndsAsTheVenueSays)
{
  {
    Harness h;
    h.exchangeTransport->hold = true;
    h.exchangeTransport->queue("order", "!HTTP 504: gateway timeout");
    const std::string cloid = h.rest(h.limit(1));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(77, cloid, "marginCanceled"));
    h.exchangeTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
    const auto evs = h.eventsFor(1);
    ASSERT_EQ(evs.size(), 2u);
    EXPECT_EQ(evs[0].status, OrderEventStatus::SUBMITTED);
    EXPECT_EQ(evs[1].rejectReason, "marginCanceled");
    EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
    EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::CANCELED);
  }
  {
    Harness h;
    h.exchangeTransport->hold = true;
    h.exchangeTransport->queue("order", "!HTTP 504: gateway timeout");
    const std::string cloid = h.rest(h.limit(1));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(78, cloid, "filled", "0.0"));
    h.exchangeTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::ACCEPTED));
    const auto evs = h.eventsFor(1);
    ASSERT_EQ(evs.size(), 2u);
    // orderStatus carries no price: the size goes out on the order, not as a
    // fill that would move a position at price 0.
    EXPECT_EQ(evs[1].order.filledQuantity, Quantity::fromDouble(0.5));
    EXPECT_EQ(evs[1].fillQty.raw(), 0);
    EXPECT_EQ(h.ledger->oidOf(1), 78u);
  }
  {
    Harness h;
    h.exchangeTransport->hold = true;
    h.exchangeTransport->queue("order", "!HTTP 504: gateway timeout");
    const std::string cloid = h.rest(h.limit(1));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(79, cloid, "badAloPxRejected"));
    h.exchangeTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
    // The venue had the order and refused it: SUBMITTED leads, as it would
    // have had the answer come.
    const auto evs = h.eventsFor(1);
    ASSERT_EQ(evs.size(), 2u);
    EXPECT_EQ(evs[0].status, OrderEventStatus::SUBMITTED);
    EXPECT_EQ(evs[1].status, OrderEventStatus::REJECTED);
    EXPECT_EQ(evs[1].rejectReason, "badAloPxRejected");
    EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REJECTED);
  }
}

TEST(HyperliquidExecutorLostAnswer, WithNoAccountToAskForTheOrderStaysPending)
{
  HyperliquidExecutorOptions options = queryOptions();
  options.accountAddress.reset();
  Harness h(std::move(options));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.infoTransport->requestsOfType("orderStatus").empty());
  EXPECT_TRUE(h.eventsFor(1).empty());
  EXPECT_TRUE(h.tracker.isActive(1));
}

TEST(HyperliquidExecutorLostAnswer, AVaultsOrdersAreAskedForUnderTheVault)
{
  constexpr const char* kVault = "0xabcdef0123456789abcdef0123456789abcdef01";
  HyperliquidExecutorOptions options = queryOptions();
  options.vaultAddress = kVault;
  Harness h(std::move(options));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  EXPECT_NE(h.infoTransport->requestsOfType("orderStatus")[0].find(kVault), std::string::npos);
}

TEST(HyperliquidExecutorLostAnswer, ALostTrailingStopCannotBeAskedForAndIsNotEnded)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("trailingStop", "!HTTP 502: bad gateway");
  Order o;
  o.id = 3;
  o.symbol = h.btc;
  o.side = Side::SELL;
  o.type = OrderType::TRAILING_STOP;
  o.quantity = Quantity::fromDouble(0.5);
  o.trailingOffset = Price::fromDouble(100.0);
  h.executor->submitOrder(o);
  h.exchangeTransport->deliver();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.eventsFor(3).empty());
  EXPECT_TRUE(h.infoTransport->requestsOfType("orderStatus").empty());
  EXPECT_FALSE(h.ledger->terminalStatus(3).has_value());
}

TEST(HyperliquidExecutorModify, TheReplacementLearnsItsOidFromOpenOrdersNeverTheOldOne)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  ASSERT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
  // The venue's view can lag: first only the old order under the cloid.
  h.infoTransport->reply("openOrders", "[" + openOrder(1000, cloid) + "]");
  h.infoTransport->reply("openOrders", "[" + openOrder(31, "0x0000000000000000000000000000abcd") +
                                           "," + openOrder(5555, cloid) + "]");
  Order n = h.limit(2, 58000.0);
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);

  ASSERT_TRUE(h.tracker.get(2).has_value());
  EXPECT_NE(h.tracker.get(2)->exchangeOrderId, "1000") << "the old oid names the old order";
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.get(2)->exchangeOrderId == "5555";
      }));
  EXPECT_EQ(h.ledger->findByOid(5555)->id, 2u);
  EXPECT_EQ(h.ledger->findByOid(1000)->id, 1u);
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("5555"), 2u);
  const auto asked = h.infoTransport->requestsOfType("openOrders");
  ASSERT_GE(asked.size(), 2u);
  EXPECT_NE(asked[0].find(kUser), std::string::npos) << asked[0];

  h.executor->cancelOrder(2);
  const auto cancels = h.exchangeTransport->actionsOfType("cancel");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find("\"o\":5555"), std::string::npos) << cancels[0];
}

TEST(HyperliquidExecutorModify, AnOidTheStreamBoundFirstIsTakenWithoutAsking)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->onPost = [&](const std::string& action)
  {
    if (actionType(action) == "modify")
    {
      // The venue's frame for the modify, before its answer.
      h.ledger->bindOid(cloid, 6000);
    }
  };
  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  EXPECT_EQ(h.tracker.get(2)->exchangeOrderId, "6000");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.infoTransport->requestsOfType("openOrders").empty());
  // The bind committed the replace; nothing took its REPLACED, so the
  // modify's answer publishes it, once.
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  const auto evs = h.eventsFor(1);
  EXPECT_EQ(std::count_if(evs.begin(), evs.end(),
                          [](const OrderEvent& e)
                          {
                            return e.status == OrderEventStatus::REPLACED;
                          }),
            1);
  EXPECT_EQ(evs.back().newOrder.id, 2u);
}

TEST(HyperliquidExecutorModify, UntilItsOidIsKnownTheReplacementIsCancelledByCloid)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  ASSERT_TRUE(h.tracker.get(2).has_value());
  ASSERT_TRUE(h.tracker.get(2)->exchangeOrderId.empty());
  h.executor->cancelOrder(2);
  const auto cancels = h.exchangeTransport->actionsOfType("cancelByCloid");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find(cloid), std::string::npos) << cancels[0];
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancel").empty());
  // The replacement has ended in the tracker: the oid is no longer looked for.
  const size_t asked = h.infoTransport->requestsOfType("openOrders").size();
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  EXPECT_LE(h.infoTransport->requestsOfType("openOrders").size(), asked + 1);
}

TEST(HyperliquidExecutorModify, AnOrderWithoutACloidNeverHandsItsOidToTheReplacement)
{
  Harness h;
  // An order this executor did not place: the tracker has its oid only.
  h.tracker.onSubmitted(h.limit(1), "777");
  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  ASSERT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  ASSERT_TRUE(h.tracker.get(2).has_value());
  EXPECT_TRUE(h.tracker.get(2)->exchangeOrderId.empty());
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("777"), 1u);
  // Not in the ledger, so not claimed there: the answer publishes the
  // REPLACED itself.
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].newOrder.id, 2u);
}

// While an order whose answer was lost is asked for by cloid, a modify of it
// goes through, and the answer under the cloid names the replacement. The
// order ends with one REPLACED; the replacement's status is not applied to it.
TEST(HyperliquidExecutorLostAnswer,
     AnAnswerUnderTheCloidThatNamesTheReplacementEndsTheOrderReplaced)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1) && !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  // The user stream bound the order's own oid from its "open" report.
  ASSERT_TRUE(h.ledger->bindOid(cloid, 4000));

  h.exchangeTransport->hold = true;
  Order n = h.limit(2, 58000.0);
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);
  ASSERT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  h.infoTransport->reply("orderStatus", orderStatusAnswer(6000, cloid, "canceled"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(h.ledger->findByOid(6000)->id, 2u);
  EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::REPLACED);
  EXPECT_FALSE(h.tracker.get(1)->exchangeOrderId == "6000")
      << "the replacement's oid was given to the order it replaced";
  EXPECT_NE(h.tracker.getStatus(1), OrderEventStatus::CANCELED);

  h.exchangeTransport->deliver();
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  // The venue had the order (it modified it), and nothing of it went out
  // before: its sequence is SUBMITTED, then its end.
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 2u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(evs[1].status, OrderEventStatus::REPLACED);
  EXPECT_EQ(evs[1].newOrder.id, 2u);
  EXPECT_TRUE(h.eventsFor(2).empty());
}

// A modify refused while the order's answer is lost is about the request,
// not the order: when the venue later reports the order, its SUBMITTED still
// goes out.
TEST(HyperliquidExecutorLostAnswer, ARefusedModifyOfAPendingOrderDoesNotCostItsSubmitted)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1);
      }));
  // A trigger order cannot be a modify's replacement: refused locally.
  Order stop = h.limit(2, 58000.0);
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = stop.price;
  h.executor->replaceOrder(1, stop);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));

  h.infoTransport->reply("orderStatus", orderStatusAnswer(4242, cloid, "open"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::SUBMITTED));
  std::vector<OrderEventStatus> statuses;
  for (const auto& e : h.eventsFor(1))
  {
    statuses.push_back(e.status);
  }
  EXPECT_EQ(statuses, (std::vector<OrderEventStatus>{OrderEventStatus::REPLACE_REJECTED,
                                                     OrderEventStatus::SUBMITTED}));
}

// The answer under the cloid names another order's oid while the order has
// none of its own: the executor has nothing else to ask by, logs it, and
// leaves the order pending.
TEST(HyperliquidExecutorLostAnswer, AnAnswerNamingAnotherOrdersOidWithNoOwnOidIsLoggedAndPending)
{
  Harness h;
  h.rest(h.limit(5));
  ASSERT_EQ(h.ledger->findByOid(1000)->id, 5u);

  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return loggedError(h, "names oid 1000");
      }));
  ASSERT_TRUE(orderStatusAskingStops(h));

  for (const auto& ask : h.infoTransport->requestsOfType("orderStatus"))
  {
    EXPECT_NE(ask.find("\"oid\":\"" + cloid + "\""), std::string::npos)
        << "asked by something other than the cloid: " << ask;
  }
  EXPECT_TRUE(loggedError(h, "stays pending"));
  EXPECT_TRUE(h.eventsFor(1).empty());
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_TRUE(h.tracker.get(1)->exchangeOrderId.empty());
  EXPECT_FALSE(h.ledger->oidOf(1).has_value());
  EXPECT_EQ(h.ledger->findByOid(1000)->id, 5u);
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("1000"), 5u);
  EXPECT_TRUE(h.tracker.isActive(5));
}

// The answer under the cloid names another order's oid, but the user stream
// had bound an oid of the order's own: the executor asks by that oid and
// settles the order from that answer.
TEST(HyperliquidExecutorLostAnswer, AnAnswerNamingAnotherOrdersOidSendsTheAskToTheOrdersOwnOid)
{
  Harness h;
  h.rest(h.limit(5));
  ASSERT_EQ(h.ledger->findByOid(1000)->id, 5u);

  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1) && !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  ASSERT_TRUE(h.ledger->bindOid(cloid, 4000));

  h.infoTransport->replyTo("\"oid\":4000", orderStatusAnswer(4000, cloid, "open"));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::SUBMITTED));
  ASSERT_TRUE(orderStatusAskingStops(h));

  EXPECT_EQ(statusesOf(h, 1), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED}));
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "4000");
  EXPECT_EQ(h.ledger->findByOid(1000)->id, 5u);
  EXPECT_TRUE(h.tracker.isActive(5));
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("1000"), 5u);
}

// A modify of the pending order was given up on an HTTP refusal, but the venue
// had carried it out and the replacement was since cancelled by cloid. The answer under the cloid names the replacement's oid, which the
// order refuses; the executor asks by the order's own oid and settles it from
// that answer.
TEST(HyperliquidExecutorLostAnswer, AnAnswerNamingAGivenUpModifysOidSendsTheAskToTheOrdersOwnOid)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1) && !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  ASSERT_TRUE(h.ledger->bindOid(cloid, 4000));

  h.exchangeTransport->queue("modify", "!HTTP 400: bad request");
  Order n = h.limit(2, 58000.0);
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  ASSERT_FALSE(h.ledger->replaced(1));

  h.infoTransport->replyTo("\"oid\":4000", orderStatusAnswer(4000, cloid, "canceled"));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(6000, cloid, "canceled"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
  ASSERT_TRUE(orderStatusAskingStops(h));

  EXPECT_FALSE(h.ledger->findByOid(6000).has_value());
  EXPECT_EQ(h.ledger->oidOf(1), 4000u);
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "4000");
  EXPECT_FALSE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_EQ(statusesOf(h, 1), (std::vector<OrderEventStatus>{OrderEventStatus::REPLACE_REJECTED,
                                                             OrderEventStatus::SUBMITTED,
                                                             OrderEventStatus::CANCELED}));
  EXPECT_FALSE(loggedError(h, "stays pending"));
}

TEST(HyperliquidExecutorStatus, NoSubmittedAfterTheStreamsAccepted)
{
  Harness h;
  h.exchangeTransport->onPost = [&](const std::string& action)
  {
    if (actionType(action) == "order")
    {
      EXPECT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::ACCEPTED));
    }
  };
  h.rest(h.limit(1));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::SUBMITTED), 0u);
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
}

TEST(HyperliquidExecutorStatus, ARefusalTheStreamReportedFirstIsNotRepeated)
{
  {
    Harness h;
    h.exchangeTransport->queue("order",
                               R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                               R"({"error":"Order has invalid price."}]}}})");
    h.exchangeTransport->onPost = [&](const std::string&)
    {
      EXPECT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::REJECTED));
    };
    h.rest(h.limit(1));
    EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 0u);
  }
  {
    Harness h;
    h.exchangeTransport->queue("order",
                               R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                               R"({"error":"Order has invalid price."}]}}})");
    h.rest(h.limit(1));
    EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 1u);
    EXPECT_FALSE(h.ledger->claimStatus(1, OrderEventStatus::REJECTED))
        << "the stream's reject status of the same order must not go out again";
  }
}

TEST(HyperliquidExecutorStatus, ATrailingStopIsPendingAndNeverAccepted)
{
  Harness h;
  Order o;
  o.id = 3;
  o.symbol = h.btc;
  o.side = Side::SELL;
  o.type = OrderType::TRAILING_STOP;
  o.quantity = Quantity::fromDouble(0.5);
  o.trailingOffset = Price::fromDouble(100.0);
  h.executor->submitOrder(o);
  EXPECT_EQ(h.countFor(3, OrderEventStatus::SUBMITTED), 1u);
  EXPECT_EQ(h.countFor(3, OrderEventStatus::PENDING_TRIGGER), 1u);
  EXPECT_FALSE(h.ledger->claimStatus(3, OrderEventStatus::ACCEPTED));
}

TEST(HyperliquidExecutorStatus, AFillAfterAnotherEndIsAFillNotASecondEnd)
{
  Harness h;
  h.exchangeTransport->queue("order",
                             R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                             R"({"filled":{"totalSz":"0.5","avgPx":"60000.0","oid":1234}}]}}})");
  h.exchangeTransport->onPost = [&](const std::string&)
  {
    EXPECT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::CANCELED));
  };
  h.rest(h.limit(1));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(evs[0].fillQty, Quantity::fromDouble(0.5));
  EXPECT_EQ(evs[0].order.filledQuantity, Quantity::fromDouble(0.5));
}

TEST(HyperliquidExecutorStatus, ACompletingFillClaimsTheEnd)
{
  Harness h;
  h.exchangeTransport->queue("order",
                             R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                             R"({"filled":{"totalSz":"0.5","avgPx":"60000.0","oid":1234}}]}}})");
  h.rest(h.limit(1));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::FILLED), 1u);
  EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::FILLED);
  EXPECT_FALSE(h.ledger->claimStatus(1, OrderEventStatus::CANCELED));
}

TEST(HyperliquidExecutorStatus, ARefusedCancelOfAnEndedOrderIsNotPublished)
{
  Harness h;
  h.rest(h.limit(1));
  ASSERT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::FILLED));
  h.exchangeTransport->queue(
      "cancel", R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[)"
                R"({"error":"Order was never placed, already canceled, or filled."}]}}})");
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel").size(), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 0u);

  // While the order has not ended, the refusal is reported.
  h.rest(h.limit(2));
  h.exchangeTransport->queue(
      "cancel", R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[)"
                R"({"error":"Order was never placed, already canceled, or filled."}]}}})");
  h.executor->cancelOrder(2);
  ASSERT_EQ(h.countFor(2, OrderEventStatus::REJECTED), 1u);
  EXPECT_FALSE(h.ledger->terminalStatus(2).has_value())
      << "a refused cancel is not the order's end";
}

}  // namespace

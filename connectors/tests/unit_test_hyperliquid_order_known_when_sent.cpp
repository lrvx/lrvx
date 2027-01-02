/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Hyperliquid executor knows an order from the moment it is sent: it can
 * be cancelled and replaced before the venue has answered, a refusal leaves it
 * in the tracker as REJECTED, and the answer adds the oid. An id the tracker
 * does not hold is refused without a request. A replace is in the tracker by
 * the time REPLACED is heard, whether the modify's answer or the private
 * stream reported it first.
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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hltest;

namespace
{

using Statuses = std::vector<OrderEventStatus>;

// No account address: the executor asks /info for no order, so nothing but
// the answers and the stream's frames can move one.
HyperliquidExecutorOptions noQueries()
{
  HyperliquidExecutorOptions o;
  o.venueQueryBackoff.clear();
  return o;
}

Order trailingStop(const Harness& h, OrderId id)
{
  Order o = h.limit(id, 59000.0);
  o.side = Side::SELL;
  o.type = OrderType::TRAILING_STOP;
  o.trailingCallbackRate = 100;
  return o;
}

// What the tracker holds for each id while the first request is on its way.
class AtPost
{
 public:
  AtPost(Harness& h, std::vector<OrderId> ids)
  {
    h.exchangeTransport->onPost = [this, &h, ids = std::move(ids)](const std::string& action)
    {
      if (!_action.empty())
      {
        return;
      }
      _action = action;
      for (const OrderId id : ids)
      {
        _seen[id] = h.tracker.get(id);
      }
    };
  }

  const std::string& action() const { return _action; }

  void expectAliveWithoutOid(OrderId id, const std::string& cloid) const
  {
    SCOPED_TRACE("order " + std::to_string(id));
    const auto it = _seen.find(id);
    ASSERT_TRUE(it != _seen.end()) << "nothing was sent";
    ASSERT_TRUE(it->second.has_value()) << "not in the tracker when the request left";
    EXPECT_FALSE(it->second->isTerminal());
    EXPECT_EQ(it->second->localOrder.id, id);
    EXPECT_EQ(it->second->clientOrderId, cloid);
    EXPECT_EQ(it->second->exchangeOrderId, "");
  }

 private:
  std::string _action;
  std::map<OrderId, std::optional<OrderState>> _seen;
};

void expectOid(const Harness& h, OrderId id, const std::string& oid)
{
  const auto st = h.tracker.get(id);
  ASSERT_TRUE(st.has_value()) << id;
  EXPECT_EQ(st->exchangeOrderId, oid) << id;
  EXPECT_FALSE(st->isTerminal()) << id;
}

// ------------------------------------------------- known when it is sent

TEST(HyperliquidOrderKnownWhenSent, ALimitOrderIsInTheTrackerBeforeTheVenueAnswers)
{
  Harness h(noQueries());
  AtPost seen(h, {1});
  h.exchangeTransport->hold = true;
  h.executor->submitOrder(h.limit(1));

  const std::string cloid = firstCloid(seen.action());
  ASSERT_FALSE(cloid.empty()) << seen.action();
  seen.expectAliveWithoutOid(1, cloid);
  expectOid(h, 1, "");

  h.exchangeTransport->deliver();
  expectOid(h, 1, "1000");
  EXPECT_EQ(h.tracker.get(1)->clientOrderId, cloid);
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("1000"), 1u);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
}

TEST(HyperliquidOrderKnownWhenSent, AMarketOrderIsInTheTrackerBeforeTheVenueAnswers)
{
  Harness h(noQueries());
  AtPost seen(h, {1});
  h.exchangeTransport->queue("order", orderAnswer({filled(1000, "0.5")}));
  Order o = h.limit(1);
  o.type = OrderType::MARKET;
  h.executor->submitOrder(o);

  seen.expectAliveWithoutOid(1, firstCloid(seen.action()));
  const auto st = h.tracker.get(1);
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(st->exchangeOrderId, "1000");
  EXPECT_EQ(st->status, OrderEventStatus::FILLED);
  EXPECT_EQ(st->filled, qty("0.5"));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::FILLED}));
}

TEST(HyperliquidOrderKnownWhenSent, EveryOrderOfABatchIsInTheTrackerBeforeTheVenueAnswers)
{
  Harness h(noQueries());
  AtPost seen(h, {1, 2, 3});
  h.executor->submitOrders(
      std::vector<Order>{h.limit(1), h.limit(2, 59000.0), h.limit(3, 58000.0)});

  const auto cloids = cloidsOf(seen.action());
  ASSERT_EQ(cloids.size(), 3u) << seen.action();
  for (OrderId id = 1; id <= 3; ++id)
  {
    seen.expectAliveWithoutOid(id, cloids[id - 1]);
    expectOid(h, id, std::to_string(999 + id));
    EXPECT_EQ(h.tracker.get(id)->clientOrderId, cloids[id - 1]);
    EXPECT_EQ(statusesOf(h, id), (Statuses{OrderEventStatus::SUBMITTED})) << id;
  }
}

TEST(HyperliquidOrderKnownWhenSent, BothLegsOfAPositionBracketAreInTheTrackerBeforeTheVenueAnswers)
{
  Harness h(noQueries());
  AtPost seen(h, {21, 22});
  h.executor->placePosTpsl(h.btc, Side::BUY, Price::fromDouble(58000.0), Price::fromDouble(65000.0),
                           Quantity::fromDouble(0.5), 21, 22);

  const auto cloids = cloidsOf(seen.action());
  ASSERT_EQ(cloids.size(), 2u) << seen.action();
  seen.expectAliveWithoutOid(21, cloids[0]);
  seen.expectAliveWithoutOid(22, cloids[1]);
  expectOid(h, 21, "1000");
  expectOid(h, 22, "1001");
  for (const OrderId id : {21u, 22u})
  {
    EXPECT_EQ(statusesOf(h, id),
              (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::PENDING_TRIGGER}))
        << id;
  }
}

TEST(HyperliquidOrderKnownWhenSent, ATriggerOrderIsInTheTrackerBeforeTheVenueAnswers)
{
  for (const OrderType type : {OrderType::STOP_MARKET, OrderType::STOP_LIMIT,
                               OrderType::TAKE_PROFIT_MARKET, OrderType::TAKE_PROFIT_LIMIT})
  {
    SCOPED_TRACE(static_cast<int>(type));
    Harness h(noQueries());
    AtPost seen(h, {1});
    Order o = h.stopMarket(1);
    o.type = type;
    if (type == OrderType::STOP_LIMIT || type == OrderType::TAKE_PROFIT_LIMIT)
    {
      o.price = o.triggerPrice;
    }
    h.executor->submitOrder(o);

    const std::string cloid = firstCloid(seen.action());
    ASSERT_FALSE(cloid.empty()) << seen.action();
    seen.expectAliveWithoutOid(1, cloid);
    expectOid(h, 1, "1000");
    EXPECT_EQ(statusesOf(h, 1),
              (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::PENDING_TRIGGER}));
  }
}

// The venue acknowledges a trigger order without an oid: the order stays
// reachable by its cloid.
TEST(HyperliquidOrderKnownWhenSent, ATriggerOrderAcknowledgedWithoutAnOidKeepsItsCloid)
{
  Harness h(noQueries());
  AtPost seen(h, {1});
  h.exchangeTransport->queue("order", orderAnswer({R"("waitingForTrigger")"}));
  h.executor->submitOrder(h.stopMarket(1));

  const std::string cloid = firstCloid(seen.action());
  seen.expectAliveWithoutOid(1, cloid);
  expectOid(h, 1, "");
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid"),
            (std::vector<std::string>{R"({"type":"cancelByCloid","cancels":[{"asset":0,"cloid":")" +
                                      cloid + R"("}]})"}));
}

TEST(HyperliquidOrderKnownWhenSent, ATrailingStopIsInTheTrackerWithNeitherIdBeforeTheVenueAnswers)
{
  Harness h(noQueries());
  AtPost seen(h, {1});
  h.executor->submitOrder(trailingStop(h, 1));

  ASSERT_EQ(actionType(seen.action()), "trailingStop") << seen.action();
  seen.expectAliveWithoutOid(1, "");
  expectOid(h, 1, "900");
  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::PENDING_TRIGGER}));
  h.executor->cancelOrder(1);
  const auto cancels = h.exchangeTransport->actionsOfType("cancel");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find(R"({"a":0,"o":900})"), std::string::npos) << cancels[0];
}

// ------------------------------------------- cancel and replace, unanswered

std::string cancelByCloid(const std::vector<std::string>& cloids, bool fast)
{
  std::string list;
  for (const auto& c : cloids)
  {
    list += list.empty() ? "" : ",";
    list += R"({"asset":0,"cloid":")" + c + "\"}";
  }
  return R"({"type":"cancelByCloid","cancels":[)" + list + "]" + (fast ? R"(,"f":true})" : "}");
}

TEST(HyperliquidOrderKnownWhenSent, ACancelBeforeTheAnswerGoesByCloidAndAfterItByOid)
{
  Harness h(noQueries());
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string first = h.rest(h.limit(1));
  const std::string second = h.rest(h.limit(2));

  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid"),
            (std::vector<std::string>{cancelByCloid({first}, true)}));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancel").empty());

  h.exchangeTransport->deliver();
  h.executor->cancelOrder(2);
  EXPECT_EQ(
      h.exchangeTransport->actionsOfType("cancel"),
      (std::vector<std::string>{R"({"type":"cancel","cancels":[{"a":0,"o":1001}],"f":true})"}));
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid").size(), 1u);
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::CANCELED);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 0u);
  EXPECT_EQ(h.countFor(2, OrderEventStatus::REJECTED), 0u);
}

TEST(HyperliquidOrderKnownWhenSent, ABatchOfCancelsBeforeTheAnswersNamesEveryCloid)
{
  Harness h(noQueries());
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  h.executor->submitOrders(std::vector<Order>{h.limit(1), h.limit(2)});
  const auto cloids = cloidsOf(h.exchangeTransport->actionsOfType("order").at(0));
  ASSERT_EQ(cloids.size(), 2u);

  h.executor->cancelOrders(std::vector<OrderId>{1, 2});
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid"),
            (std::vector<std::string>{cancelByCloid(cloids, true)}));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancel").empty());
}

// The venue's fast cancel cannot reach a trigger order.
TEST(HyperliquidOrderKnownWhenSent, AStopCancelledBeforeTheAnswerCarriesNoFastFlag)
{
  Harness h(noQueries());
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string cloid = h.rest(h.stopMarket(1));
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancelByCloid"),
            (std::vector<std::string>{cancelByCloid({cloid}, false)}));
}

// The order's answer comes after the cancel's: it does not bring the order
// back.
TEST(HyperliquidOrderKnownWhenSent, ACancelConfirmedBeforeTheOrdersAnswerStands)
{
  Harness h(noQueries());
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  h.rest(h.limit(1));
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);

  h.exchangeTransport->deliver();
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_EQ(h.tracker.activeOrderCount(), 0u);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
}

TEST(HyperliquidOrderKnownWhenSent, AReplaceBeforeTheAnswerGoesByCloidAndAfterItByOid)
{
  Harness h(noQueries());
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string first = h.rest(h.limit(1));
  h.rest(h.limit(2));

  h.executor->replaceOrder(1, h.limit(11, 59000.0));
  auto modifies = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(modifies.size(), 1u);
  EXPECT_EQ(modifies[0].rfind(R"({"type":"modify","oid":")" + first + "\",", 0), 0u) << modifies[0];

  h.exchangeTransport->deliver();
  h.executor->replaceOrder(2, h.limit(12, 59000.0));
  modifies = h.exchangeTransport->actionsOfType("modify");
  ASSERT_EQ(modifies.size(), 2u);
  EXPECT_EQ(modifies[1].rfind(R"({"type":"modify","oid":1001,)", 0), 0u) << modifies[1];
}

// ----------------------------------------------------- refused by the venue

struct Refusal
{
  const char* name;
  std::string answer;
  bool answerLater;  // delivered after post() has returned
  bool signerRefuses;
  Statuses events;
};

TEST(HyperliquidOrderKnownWhenSent, ARefusedOrderIsRejectedInTheTrackerAndOnTheBus)
{
  const Statuses venueSawIt{OrderEventStatus::SUBMITTED, OrderEventStatus::REJECTED};
  const Statuses neverThere{OrderEventStatus::REJECTED};
  const std::vector<Refusal> refusals{
      {"a status with an error",
       orderAnswer({R"({"error":"Insufficient margin to place order. asset=0"})"}), true, false,
       venueSawIt},
      {"the whole action refused",
       R"({"status":"err","response":"User or API Wallet 0x00 does not exist."})", true, false,
       neverThere},
      {"no status for the order", orderAnswer({}), true, false, neverThere},
      {"no signature", "", false, true, neverThere},
      {"an error out of post()", "!Couldn't connect to server", false, false, neverThere},
  };
  for (const auto& r : refusals)
  {
    SCOPED_TRACE(r.name);
    Harness h(noQueries());
    h.signer->refuse = r.signerRefuses;
    if (!r.answer.empty())
    {
      h.exchangeTransport->queue("order", r.answer);
    }
    h.exchangeTransport->hold = r.answerLater;
    h.executor->submitOrder(h.limit(1));
    h.exchangeTransport->deliver();

    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
    EXPECT_EQ(statusesOf(h, 1), r.events);
    EXPECT_FALSE(h.eventsFor(1).back().rejectReason.empty());
    EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REJECTED);
    EXPECT_EQ(h.tracker.activeOrderCount(), 0u);
  }
}

TEST(HyperliquidOrderKnownWhenSent, OneOrderOfABatchTheVenueRefusedLeavesTheOthersAlive)
{
  Harness h(noQueries());
  h.exchangeTransport->queue(
      "order",
      orderAnswer({resting(1000), R"({"error":"Order has invalid size."})", resting(1002)}));
  h.executor->submitOrders(std::vector<Order>{h.limit(1), h.limit(2), h.limit(3)});

  expectOid(h, 1, "1000");
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::REJECTED);
  expectOid(h, 3, "1002");
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
  EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REJECTED}));
  EXPECT_EQ(statusesOf(h, 3), (Statuses{OrderEventStatus::SUBMITTED}));
}

// The answer covers the first order only: nothing says the venue looked at
// the second one.
TEST(HyperliquidOrderKnownWhenSent, AnOrderOfABatchWithNoStatusIsRejectedAlone)
{
  Harness h(noQueries());
  h.exchangeTransport->queue("order", orderAnswer({resting(1000)}));
  h.executor->submitOrders(std::vector<Order>{h.limit(1), h.limit(2)});

  expectOid(h, 1, "1000");
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::REJECTED);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
  EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::REJECTED}));
}

TEST(HyperliquidOrderKnownWhenSent, ARefusedTrailingStopIsRejectedInTheTracker)
{
  Harness h(noQueries());
  h.exchangeTransport->queue("trailingStop",
                             R"({"status":"err","response":"Trailing stop has invalid size."})");
  h.executor->submitOrder(trailingStop(h, 1));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REJECTED);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::PENDING_TRIGGER), 0u);
}

// --------------------------------------------------------- refused locally

TEST(HyperliquidOrderKnownWhenSent, AnOrderRefusedBeforeSendingNeverReachesTheTracker)
{
  HyperliquidExecutorOptions options = noQueries();
  options.assetClasses = HyperliquidAssetClasses::all();
  Harness h(std::move(options));
  const SymbolId delisted = h.addSymbol("flx:TSLA");
  const SymbolId unlisted = h.addSymbol("NOSUCHCOIN");

  Order offGrid = h.limit(1, 60000.5);
  Order offLot = h.limit(2, 60000.0, 0.123456);
  Order noSymbol = h.limit(3);
  noSymbol.symbol = 9999;
  Order noCoin = h.limit(4);
  noCoin.symbol = unlisted;
  Order gone = h.limit(5, 100.0, 1.0);
  gone.symbol = delisted;

  for (const Order& o : {offGrid, offLot, noSymbol, noCoin, gone})
  {
    SCOPED_TRACE("order " + std::to_string(o.id));
    h.executor->submitOrder(o);
    ASSERT_TRUE(h.waitStatus(o.id, OrderEventStatus::REJECTED));
    EXPECT_EQ(statusesOf(h, o.id), (Statuses{OrderEventStatus::REJECTED}));
    EXPECT_FALSE(h.eventsFor(o.id)[0].rejectReason.empty());
    EXPECT_FALSE(h.tracker.exists(o.id));
  }
  EXPECT_NE(h.eventsFor(5)[0].rejectReason.find("delisted"), std::string::npos)
      << h.eventsFor(5)[0].rejectReason;
  EXPECT_EQ(h.tracker.totalOrderCount(), 0u);
  EXPECT_TRUE(h.exchangeTransport->allActions().empty());
}

// ------------------------------------------------ a taken id, a full tracker

// Order 1 is live at 60000 under oid 1000: whatever was tried under its id
// must have left it as it was.
void expectUntouched(Harness& h, const std::string& cloid)
{
  const auto st = h.tracker.get(1);
  ASSERT_TRUE(st.has_value());
  EXPECT_FALSE(st->isTerminal());
  EXPECT_EQ(st->exchangeOrderId, "1000");
  EXPECT_EQ(st->clientOrderId, cloid);
  EXPECT_EQ(st->localOrder.type, OrderType::LIMIT);
  EXPECT_EQ(st->localOrder.price, Price::fromDouble(60000.0));
  EXPECT_EQ(st->localOrder.quantity, qty("0.5"));
  ASSERT_TRUE(h.ledger->findByCloid(cloid).has_value());
  EXPECT_EQ(h.ledger->findByCloid(cloid)->id, 1u);
  EXPECT_FALSE(h.ledger->terminalStatus(1).has_value());
}

TEST(HyperliquidOrderKnownWhenSent, TheIdOfALiveOrderIsRefusedUnsentAndTheOrderIsUntouched)
{
  Harness h(noQueries());
  const std::string cloid = h.rest(h.limit(1));
  const size_t sent = h.exchangeTransport->allActions().size();

  const std::vector<std::pair<const char*, std::function<void()>>> attempts{
      {"limit",
       [&]
       {
         h.executor->submitOrder(h.limit(1, 58000.0, 0.1));
       }},
      {"batch",
       [&]
       {
         h.executor->submitOrders(std::vector<Order>{h.limit(1, 58000.0, 0.1)});
       }},
      {"stop",
       [&]
       {
         h.executor->submitOrder(h.stopMarket(1));
       }},
      {"trailing stop",
       [&]
       {
         h.executor->submitOrder(trailingStop(h, 1));
       }},
  };
  size_t refused = 0;
  for (const auto& [name, submit] : attempts)
  {
    SCOPED_TRACE(name);
    submit();
    ++refused;
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return h.countFor(1, OrderEventStatus::REJECTED) == refused;
        }));
    EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectDuplicateOrderId);
    EXPECT_EQ(h.exchangeTransport->allActions().size(), sent);
    expectUntouched(h, cloid);
  }

  // A strategy takes none of the refusals for the end of the live order.
  OwnOrders orders;
  for (const OrderEvent& ev : h.eventsFor(1))
  {
    orders.note(ev);
  }
  EXPECT_EQ(orders.getStatus(1), OrderEventStatus::SUBMITTED);

  // It can still be cancelled under its own oid.
  h.executor->cancelOrder(1);
  EXPECT_EQ(
      h.exchangeTransport->actionsOfType("cancel"),
      (std::vector<std::string>{R"({"type":"cancel","cancels":[{"a":0,"o":1000}],"f":true})"}));
}

TEST(HyperliquidOrderKnownWhenSent, TheIdOfAnOrderStillUnansweredIsRefusedUnsent)
{
  Harness h(noQueries());
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(h.limit(1));
  h.executor->submitOrder(h.limit(1, 58000.0, 0.1));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  EXPECT_EQ(h.eventsFor(1).back().rejectReason, kRejectDuplicateOrderId);
  EXPECT_EQ(h.exchangeTransport->allActions().size(), 1u);

  h.exchangeTransport->deliver();
  expectUntouched(h, cloid);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::REJECTED, OrderEventStatus::SUBMITTED}));
}

TEST(HyperliquidOrderKnownWhenSent, AFullTrackerRefusesTheOrderUnsentAndSaysWhy)
{
  Harness h(noQueries(), kApiUrl, kApiUrl, true, 2);
  h.rest(h.limit(1));
  h.rest(h.limit(2));

  h.executor->submitOrder(h.limit(3));
  h.executor->submitOrder(trailingStop(h, 4));
  for (const OrderId id : {3u, 4u})
  {
    SCOPED_TRACE("order " + std::to_string(id));
    ASSERT_TRUE(h.waitStatus(id, OrderEventStatus::REJECTED));
    EXPECT_EQ(statusesOf(h, id), (Statuses{OrderEventStatus::REJECTED}));
    const std::string why = h.eventsFor(id)[0].rejectReason;
    EXPECT_NE(why.find("tracker"), std::string::npos) << why;
    EXPECT_NE(why.find("full"), std::string::npos) << why;
    EXPECT_FALSE(h.tracker.exists(id));
  }
  EXPECT_EQ(h.exchangeTransport->allActions().size(), 2u);
  expectOid(h, 1, "1000");
  expectOid(h, 2, "1001");

  // An ended order makes room.
  h.executor->cancelOrder(1);
  h.executor->submitOrder(h.limit(5));
  expectOid(h, 5, "1002");
}

TEST(HyperliquidOrderKnownWhenSent, OneBadOrderInABatchDoesNotHoldTheOthersBack)
{
  Harness h(noQueries());
  const std::string cloid = h.rest(h.limit(1));
  Order noSymbol = h.limit(4);
  noSymbol.symbol = 9999;
  h.executor->submitOrders(std::vector<Order>{h.limit(2), h.limit(1, 58000.0, 0.1),
                                              h.limit(3, 60000.5), noSymbol, h.limit(5, 59000.0)});

  const auto orders = h.exchangeTransport->actionsOfType("order");
  ASSERT_EQ(orders.size(), 2u);
  EXPECT_EQ(countOf(orders[1], "{\"a\":"), 2u) << orders[1];
  const auto cloids = cloidsOf(orders[1]);
  ASSERT_EQ(cloids.size(), 2u);

  expectOid(h, 2, "1001");
  expectOid(h, 5, "1002");
  EXPECT_EQ(h.tracker.get(2)->clientOrderId, cloids[0]);
  EXPECT_EQ(h.tracker.get(5)->clientOrderId, cloids[1]);
  EXPECT_EQ(statusesOf(h, 2), (Statuses{OrderEventStatus::SUBMITTED}));
  EXPECT_EQ(statusesOf(h, 3), (Statuses{OrderEventStatus::REJECTED}));
  EXPECT_EQ(statusesOf(h, 4), (Statuses{OrderEventStatus::REJECTED}));
  EXPECT_EQ(statusesOf(h, 5), (Statuses{OrderEventStatus::SUBMITTED}));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REJECTED}));
  expectUntouched(h, cloid);
}

TEST(HyperliquidOrderKnownWhenSent, AnIdTwiceInOneBatchGoesOutOnce)
{
  Harness h(noQueries());
  h.executor->submitOrders(std::vector<Order>{h.limit(1), h.limit(1, 58000.0, 0.1), h.limit(2)});
  const auto orders = h.exchangeTransport->actionsOfType("order");
  ASSERT_EQ(orders.size(), 1u);
  EXPECT_EQ(countOf(orders[0], "{\"a\":"), 2u) << orders[0];
  expectUntouched(h, cloidsOf(orders[0]).at(0));
  expectOid(h, 2, "1001");
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::SUBMITTED), 1u);
}

TEST(HyperliquidOrderKnownWhenSent, ABatchLargerThanTheTrackersRoomSendsWhatFits)
{
  Harness h(noQueries(), kApiUrl, kApiUrl, true, 2);
  h.executor->submitOrders(std::vector<Order>{h.limit(1), h.limit(2), h.limit(3)});
  const auto orders = h.exchangeTransport->actionsOfType("order");
  ASSERT_EQ(orders.size(), 1u);
  EXPECT_EQ(countOf(orders[0], "{\"a\":"), 2u) << orders[0];
  expectOid(h, 1, "1000");
  expectOid(h, 2, "1001");
  EXPECT_EQ(statusesOf(h, 3), (Statuses{OrderEventStatus::REJECTED}));
  EXPECT_FALSE(h.tracker.exists(3));
}

// ------------------------------------------------ the answer comes last

// The modify went by cloid and was confirmed first. The order's own answer
// names the order it was given for, not whoever holds the cloid now.
TEST(HyperliquidOrderKnownWhenSent, AnAnswerAfterTheOrdersReplaceGivesItsOidToTheOldOrder)
{
  Harness h(noQueries());
  h.openStream();
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));

  h.exchangeTransport->deliver();
  ASSERT_TRUE(h.ledger->findByOid(1000).has_value());
  EXPECT_EQ(h.ledger->findByOid(1000)->id, 1u);
  EXPECT_FALSE(h.ledger->oidOf(2).has_value());
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
  ASSERT_TRUE(h.tracker.get(2).has_value());
  EXPECT_EQ(h.tracker.get(2)->exchangeOrderId, "");
  EXPECT_EQ(h.tracker.get(2)->clientOrderId, cloid);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACED}));

  // The venue's frame then names the replacement's own oid.
  h.feedModify(cloid, 1500, 1000);
  EXPECT_EQ(h.ledger->findByOid(1500)->id, 2u);
  h.executor->cancelOrder(2);
  EXPECT_EQ(
      h.exchangeTransport->actionsOfType("cancel"),
      (std::vector<std::string>{R"({"type":"cancel","cancels":[{"a":0,"o":1500}],"f":true})"}));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REPLACED), 1u);
}

TEST(HyperliquidOrderKnownWhenSent, AFillTheStreamReportsAheadOfTheAnswerIsCountedOnce)
{
  Harness h(noQueries());
  h.openStream();
  h.exchangeTransport->queue("order", orderAnswer({filled(1000, "0.5")}));
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(h.limit(1));

  const Fill first{
      .time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.2", .px = "60000.0", .cloid = cloid};
  h.feed(liveFrame({first}));
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.2"));
  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::PARTIALLY_FILLED}));

  // The answer counts that fill in its total.
  h.exchangeTransport->deliver();
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.5"));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::FILLED);
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");

  // The rest of it arrives on the stream too.
  Fill second = first;
  second.time = kT2;
  second.tid = kTid2;
  second.sz = "0.3";
  h.feed(liveFrame({second}));
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.5"));

  Quantity published{};
  for (const auto& ev : h.eventsFor(1))
  {
    published += ev.fillQty;
  }
  EXPECT_EQ(published, qty("0.5"));
  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::PARTIALLY_FILLED,
                      OrderEventStatus::FILLED}));
  EXPECT_EQ(h.foreignFills, 0u);
}

TEST(HyperliquidOrderKnownWhenSent, AnAnswerRepeatingAFillTheStreamReportedAddsNothing)
{
  Harness h(noQueries());
  h.openStream();
  h.exchangeTransport->queue("order", orderAnswer({filled(1000, "0.5")}));
  h.exchangeTransport->hold = true;
  const std::string cloid = h.rest(h.limit(1));

  // No cloid on the fill: the oid is unknown here, so the frame of the order
  // itself has to come first.
  h.feed(orderUpdatesFrame({{1000, cloid, "open", "0.5"}}));
  h.feed(liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.5", .px = "60000.0"}}));
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.5"));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::FILLED);

  h.exchangeTransport->deliver();
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.5"));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::FILLED), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::SUBMITTED), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::PARTIALLY_FILLED), 0u);
}

// ------------------------------------------------- a trailing stop's answer

TEST(HyperliquidOrderKnownWhenSent,
     ATrailingStopWhoseAnswerWasLostStaysAliveWithNothingToCancelItBy)
{
  Harness h;
  h.exchangeTransport->queue("trailingStop", "!HTTP 502: bad gateway");
  h.exchangeTransport->hold = true;
  h.executor->submitOrder(trailingStop(h, 1));
  h.exchangeTransport->hold = false;

  // Neither id is known before the answer either.
  h.executor->cancelOrder(1);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  h.exchangeTransport->deliver();

  EXPECT_TRUE(h.tracker.isActive(1));
  h.executor->cancelOrder(1);
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.countFor(1, OrderEventStatus::REJECTED) == 2u;
      }));
  const auto events = h.eventsFor(1);
  ASSERT_EQ(events.size(), 2u);
  for (const auto& ev : events)
  {
    EXPECT_NE(ev.rejectReason.find("cancel rejected"), std::string::npos) << ev.rejectReason;
    EXPECT_NE(ev.rejectReason, "cancel rejected: unknown_order")
        << "the order is known, only its ids are missing";
  }
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.exchangeTransport->allActions().size(), 1u);
  EXPECT_TRUE(h.infoTransport->allRequests().empty());
}

// ------------------------------------------------------------- unknown ids

TEST(HyperliquidUnknownOrder, ACancelOfAnUnknownIdIsRejectedUnsent)
{
  Harness h(noQueries());
  h.executor->cancelOrder(77);
  ASSERT_TRUE(h.waitStatus(77, OrderEventStatus::REJECTED));
  const auto events = h.eventsFor(77);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].rejectReason, "cancel rejected: unknown_order");
  EXPECT_TRUE(h.exchangeTransport->allActions().empty());
  EXPECT_FALSE(h.tracker.exists(77));
  EXPECT_FALSE(h.ledger->knows(77));
}

TEST(HyperliquidUnknownOrder, UnknownIdsInABatchOfCancelsDoNotHoldTheKnownOnesBack)
{
  Harness h(noQueries());
  h.rest(h.limit(1));
  h.rest(h.limit(2));
  h.executor->cancelOrders(std::vector<OrderId>{77, 1, 78, 2});

  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel"),
            (std::vector<std::string>{
                R"({"type":"cancel","cancels":[{"a":0,"o":1000},{"a":0,"o":1001}],"f":true})"}));
  for (const OrderId id : {77u, 78u})
  {
    ASSERT_TRUE(h.waitStatus(id, OrderEventStatus::REJECTED)) << id;
    const auto events = h.eventsFor(id);
    ASSERT_EQ(events.size(), 1u) << id;
    EXPECT_EQ(events[0].rejectReason, "cancel rejected: unknown_order") << id;
  }
  for (const OrderId id : {1u, 2u})
  {
    EXPECT_EQ(h.tracker.getStatus(id), OrderEventStatus::CANCELED) << id;
    EXPECT_EQ(h.countFor(id, OrderEventStatus::REJECTED), 0u) << id;
  }
}

TEST(HyperliquidUnknownOrder, OnlyUnknownIdsInABatchOfCancelsSendNothing)
{
  Harness h(noQueries());
  h.executor->cancelOrders(std::vector<OrderId>{77, 78});
  EXPECT_TRUE(h.waitStatus(77, OrderEventStatus::REJECTED));
  EXPECT_TRUE(h.waitStatus(78, OrderEventStatus::REJECTED));
  EXPECT_TRUE(h.exchangeTransport->allActions().empty());
}

TEST(HyperliquidUnknownOrder, AReplaceOfAnUnknownIdIsRefusedOnThatIdUnsent)
{
  Harness h(noQueries());
  const Order replacement = h.limit(78, 59000.0);
  h.executor->replaceOrder(77, replacement);
  ASSERT_TRUE(h.waitStatus(77, OrderEventStatus::REPLACE_REJECTED));
  const auto events = h.eventsFor(77);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].rejectReason, kRejectUnknownOrder);
  EXPECT_EQ(events[0].newOrder.id, 78u);
  EXPECT_EQ(events[0].newOrder.price, replacement.price);
  EXPECT_TRUE(h.eventsFor(78).empty());
  EXPECT_TRUE(h.exchangeTransport->allActions().empty());
  EXPECT_FALSE(h.tracker.exists(77));
  EXPECT_FALSE(h.tracker.exists(78));

  // The refused replacement's id is still free.
  h.executor->submitOrder(replacement);
  expectOid(h, 78, "1000");
}

struct TimedOut
{
  std::mutex m;
  std::vector<std::pair<OrderId, std::string>> seen;

  bool has(OrderId id, const std::string& op)
  {
    std::lock_guard lk(m);
    return std::ranges::find(seen, std::pair{id, op}) != seen.end();
  }
};

HyperliquidExecutorOptions reportTimeouts(const std::shared_ptr<TimedOut>& out)
{
  HyperliquidExecutorOptions o = noQueries();
  OrderTimeoutConfig& timeout = o.timeout.emplace();
  timeout.submitTimeoutMs = 500;
  timeout.checkIntervalMs = 5;
  timeout.policy = TimeoutPolicy::CALLBACK;
  timeout.onTimeout = [out](OrderId id, std::string_view op)
  {
    std::lock_guard lk(out->m);
    out->seen.emplace_back(id, std::string{op});
  };
  return o;
}

// The answer to the order never comes, but the venue confirmed its cancel.
TEST(HyperliquidUnknownOrder, ACanceledOrderIsNoLongerWaitedFor)
{
  const auto timedOut = std::make_shared<TimedOut>();
  HarnessT<HyperliquidOrderExecutorWithTimeout> h(reportTimeouts(timedOut));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->holdType = "order";
  h.executor->submitOrder(h.limit(1));
  h.executor->cancelOrder(1);
  ASSERT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  h.executor->submitOrder(h.limit(2));  // times out after order 1 would have
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return timedOut->has(2, "submit");
      }));
  EXPECT_FALSE(timedOut->has(1, "submit"));
}

// ----------------------------------------------- waiting for the rate limit

struct WaitingHarness : HarnessT<HyperliquidOrderExecutorWithRateLimit>
{
  WaitingHarness() : HarnessT(options()) {}

  static HyperliquidExecutorOptions options()
  {
    HyperliquidExecutorOptions o = noQueries();
    RateLimitConfig& limit = o.rateLimit.emplace();
    limit.capacity = 1;
    limit.refillRate = 50;
    limit.policy = RateLimitPolicy::WAIT;
    return o;
  }

  bool waitActions(size_t n)
  {
    return waitUntil(
        [&]
        {
          return exchangeTransport->allActions().size() >= n;
        });
  }
};

TEST(HyperliquidUnknownOrder, ACancelOfAnOrderStillWaitingForTheRateLimitGoesOutAfterIt)
{
  WaitingHarness h;
  h.executor->submitOrder(h.limit(9));  // takes the only token
  h.executor->submitOrder(h.limit(1));
  h.executor->cancelOrder(1);
  ASSERT_TRUE(h.waitActions(3));

  const auto actions = h.exchangeTransport->allActions();
  ASSERT_EQ(actions.size(), 3u);
  EXPECT_EQ(actionType(actions[0]), "order");
  ASSERT_EQ(actionType(actions[1]), "order");
  const std::string cloid = firstCloid(actions[1]);
  const bool namesOrder1 =
      actions[2] == cancelByCloid({cloid}, true) ||
      actions[2] == R"({"type":"cancel","cancels":[{"a":0,"o":1001}],"f":true})";
  EXPECT_TRUE(namesOrder1) << actions[2];
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.getStatus(1) == OrderEventStatus::CANCELED;
      }));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED}));
  EXPECT_TRUE(h.tracker.isActive(9));
}

TEST(HyperliquidUnknownOrder, AReplaceOfAnOrderStillWaitingForTheRateLimitGoesOutAfterIt)
{
  WaitingHarness h;
  h.executor->submitOrder(h.limit(9));  // takes the only token
  h.executor->submitOrder(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  ASSERT_TRUE(h.waitActions(3));

  const auto actions = h.exchangeTransport->allActions();
  ASSERT_EQ(actions.size(), 3u);
  ASSERT_EQ(actionType(actions[1]), "order");
  EXPECT_EQ(actionType(actions[2]), "modify");
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACED}));
}

// ------------------------------------------------------ a confirmed replace

// Which door hears of the replace first.
enum class Door
{
  Answer,
  Stream
};

const char* nameOf(Door door) { return door == Door::Answer ? "answer" : "stream"; }

// One replace of a resting order, heard of at `door` first. The old order is
// oldId, the replacement oldId + 1.
void replaceThrough(Harness& h, Door door, OrderId oldId, uint64_t newOid)
{
  const std::string cloid = h.rest(h.limit(oldId));
  const uint64_t oldOid = *h.ledger->oidOf(oldId);
  if (door == Door::Answer)
  {
    h.executor->replaceOrder(oldId, h.limit(oldId + 1, 59000.0));
    return;
  }
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(oldId, h.limit(oldId + 1, 59000.0));
  h.exchangeTransport->hold = false;
  h.feedModify(cloid, newOid, oldOid);
  h.exchangeTransport->deliver();
}

// The bus calls the listener on its own thread at once, so a tracker written
// after the event is caught by some of the many replaces.
TEST(HyperliquidConfirmedReplace, TheTrackerHasTheReplaceWhenReplacedIsHeard)
{
  constexpr size_t kReplaces = 300;
  for (const Door door : {Door::Answer, Door::Stream})
  {
    SCOPED_TRACE(nameOf(door));
    Harness h(noQueries());
    std::mutex m;
    std::map<OrderId, std::pair<std::optional<OrderState>, std::optional<OrderState>>> heard;
    h.log.onReplaced = [&](const Order& oldOrder, const Order& newOrder)
    {
      auto states = std::pair{h.tracker.get(oldOrder.id), h.tracker.get(newOrder.id)};
      std::lock_guard lock(m);
      heard[oldOrder.id] = std::move(states);
    };
    h.openStream();
    for (size_t i = 0; i < kReplaces; ++i)
    {
      replaceThrough(h, door, 10 + 2 * i, 500'000 + i);
    }
    h.bus.flush();

    std::lock_guard lock(m);
    ASSERT_EQ(heard.size(), kReplaces);
    for (size_t i = 0; i < kReplaces; ++i)
    {
      const OrderId oldId = 10 + 2 * i;
      const auto& [oldState, newState] = heard.at(oldId);
      ASSERT_TRUE(oldState.has_value()) << oldId;
      ASSERT_EQ(oldState->status, OrderEventStatus::REPLACED) << oldId;
      ASSERT_TRUE(newState.has_value()) << oldId;
      ASSERT_FALSE(newState->isTerminal()) << oldId;
      ASSERT_FALSE(newState->clientOrderId.empty()) << oldId;
      ASSERT_EQ(newState->clientOrderId, oldState->clientOrderId) << oldId;
      ASSERT_EQ(newState->exchangeOrderId,
                door == Door::Stream ? std::to_string(500'000 + i) : std::string{})
          << oldId;
    }
  }
}

TEST(HyperliquidConfirmedReplace, AListenerCanCancelTheReplacementFromTheReplacedEvent)
{
  constexpr size_t kReplaces = 100;
  for (const Door door : {Door::Answer, Door::Stream})
  {
    SCOPED_TRACE(nameOf(door));
    Harness h(noQueries());
    h.log.onReplaced = [&](const Order&, const Order& newOrder)
    {
      h.executor->cancelOrder(newOrder.id);
    };
    h.openStream();
    for (size_t i = 0; i < kReplaces; ++i)
    {
      const OrderId oldId = 10 + 2 * i;
      replaceThrough(h, door, oldId, 500'000 + i);
      // Two threads send here: let the cancel through before the next round.
      ASSERT_TRUE(waitUntil(
          [&]
          {
            return h.tracker.getStatus(oldId + 1) == OrderEventStatus::CANCELED;
          }))
          << oldId;
      ASSERT_EQ(h.tracker.getStatus(oldId), OrderEventStatus::REPLACED) << oldId;
      ASSERT_EQ(h.countFor(oldId + 1, OrderEventStatus::REJECTED), 0u) << oldId;

      const std::string cloid = h.tracker.get(oldId + 1)->clientOrderId;
      const auto actions = h.exchangeTransport->allActions();
      const std::string byOid = R"({"type":"cancel","cancels":[{"a":0,"o":)" +
                                std::to_string(500'000 + i) + R"(}],"f":true})";
      ASSERT_TRUE(actions.back() == cancelByCloid({cloid}, true) || actions.back() == byOid)
          << actions.back();
    }
  }
}

// Everything the venue has to say comes in one frame: the replacement open
// and filled, the old order canceled.
TEST(HyperliquidConfirmedReplace, ReplacedComesOnceAndAheadOfEverythingOfTheReplacement)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feed(orderUpdatesFrame({{1500, cloid, "open", "0.5"},
                            {1500, cloid, "filled", "0.0"},
                            {1000, cloid, "canceled", "0.5"}}));
  const Fill fill{
      .time = kT1, .tid = kTid1, .oid = 1500, .sz = "0.5", .px = "59000.0", .cloid = cloid};
  h.feed(liveFrame({fill}));
  h.exchangeTransport->hold = false;
  h.exchangeTransport->deliver();
  // The venue repeats fills when the stream is subscribed again.
  h.feed(liveFrame({fill}));

  h.bus.flush();
  const auto events = h.log.events();
  std::vector<size_t> replacedAt;
  std::optional<size_t> firstOfReplacement;
  for (size_t i = 0; i < events.size(); ++i)
  {
    if (events[i].status == OrderEventStatus::REPLACED)
    {
      replacedAt.push_back(i);
      EXPECT_EQ(events[i].order.id, 1u);
      EXPECT_EQ(events[i].newOrder.id, 2u);
    }
    if (events[i].order.id == 2 && !firstOfReplacement)
    {
      firstOfReplacement = i;
    }
  }
  ASSERT_EQ(replacedAt.size(), 1u);
  ASSERT_TRUE(firstOfReplacement.has_value());
  EXPECT_LT(replacedAt[0], *firstOfReplacement);
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACED}));
  EXPECT_EQ(h.countFor(2, OrderEventStatus::SUBMITTED), 0u);

  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  EXPECT_EQ(h.tracker.get(1)->filled, Quantity{});
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.5"));
  EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::FILLED);
  EXPECT_EQ(h.tracker.get(2)->exchangeOrderId, "1500");
  EXPECT_EQ(h.foreignFills, 0u);
}

// Fills of both orders around the modify's frame, all ahead of the answer. A
// late fill of the old order is published and counted, it stays REPLACED.
TEST(HyperliquidConfirmedReplace, FillsOfBothOrdersAheadOfTheAnswerGoToTheirOwnOrderOnce)
{
  Harness h(noQueries());
  h.openStream();
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = 1000, .sz = "0.1", .px = "60000.0", .cloid = cloid}}));
  h.feedModify(cloid, 1500, 1000);
  const std::string both = liveFrame(
      {Fill{.time = kT2, .tid = kTid2, .oid = 1000, .sz = "0.05", .px = "60000.0", .cloid = cloid},
       Fill{.time = kT3, .tid = kTid3, .oid = 1500, .sz = "0.2", .px = "59000.0", .cloid = cloid}});
  h.feed(both);
  h.exchangeTransport->hold = false;
  h.exchangeTransport->deliver();
  h.feed(both);

  EXPECT_EQ(statusesOf(h, 1),
            (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::PARTIALLY_FILLED,
                      OrderEventStatus::REPLACED, OrderEventStatus::PARTIALLY_FILLED}));
  EXPECT_EQ(h.eventsFor(1).at(1).fillQty, qty("0.1"));
  EXPECT_EQ(h.eventsFor(1).at(3).fillQty, qty("0.05"));
  EXPECT_EQ(statusesOf(h, 2),
            (Statuses{OrderEventStatus::ACCEPTED, OrderEventStatus::PARTIALLY_FILLED}));
  EXPECT_EQ(h.eventsFor(2).at(1).fillQty, qty("0.2"));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  EXPECT_EQ(h.tracker.get(1)->filled, qty("0.15"));
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.2"));
  expectOid(h, 2, "1500");
  EXPECT_EQ(h.foreignFills, 0u);
}

// The stream publishes REPLACED and the replacement's fill, but has no tracker
// to write to. The executor enters the replacement when the answer comes, with
// what was already published for it.
TEST(HyperliquidConfirmedReplace, WithoutATrackerOnTheStreamTheAnswerEntersTheReplacement)
{
  Harness h(noQueries());
  h.openStream(/*withTracker=*/false);
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->hold = true;
  h.executor->replaceOrder(1, h.limit(2, 59000.0));
  h.feedModify(cloid, 1500, 1000);
  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = 1500, .sz = "0.2", .px = "59000.0", .cloid = cloid}}));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(h.countFor(2, OrderEventStatus::PARTIALLY_FILLED), 1u);
  EXPECT_FALSE(h.tracker.exists(2));

  h.exchangeTransport->hold = false;
  h.exchangeTransport->deliver();
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  expectOid(h, 2, "1500");
  EXPECT_EQ(h.tracker.get(2)->clientOrderId, cloid);
  EXPECT_EQ(h.tracker.get(2)->filled, qty("0.2"));
  EXPECT_EQ(statusesOf(h, 1), (Statuses{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACED}));
}

// The tracker is full of live orders: a replace ends one of them, so it needs
// no room of its own.
TEST(HyperliquidConfirmedReplace, AFullTrackerStillTakesTheReplacement)
{
  for (const Door door : {Door::Answer, Door::Stream})
  {
    SCOPED_TRACE(nameOf(door));
    Harness h(noQueries(), kApiUrl, kApiUrl, true, 1);
    h.openStream();
    replaceThrough(h, door, 1, 1500);
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
    ASSERT_TRUE(h.tracker.isActive(2));
    h.executor->cancelOrder(2);
    EXPECT_EQ(h.tracker.getStatus(2), OrderEventStatus::CANCELED);
    EXPECT_EQ(h.countFor(2, OrderEventStatus::REJECTED), 0u);
  }
}

}  // namespace

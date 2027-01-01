/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Bybit's private stream, offline: frames with the fields Bybit V5 documents go
 * into handlePrivateMessage, and the events are read from a real
 * OrderExecutionBus, with a real PositionTracker on the same bus.
 *
 * Covered here: the venue's timestamps, every order status, an order that ends
 * before its fills are reported, the reason it ended, the price of a fill taken
 * from the average price of the order, executions that are not trades, and how long
 * the fills of an order are remembered. One execution announced on both topics is
 * covered in unit_test_bybit_fill_contract.cpp.
 */

#include "lrvx-connectors/bybit/bybit_exchange_connector.h"

#include <lrvx/book/bus/book_update_bus.h>
#include <lrvx/book/bus/trade_bus.h>
#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_execution_listener.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/log/abstract_logger.h>
#include <lrvx/position/position_tracker.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace lrvx;

namespace
{

constexpr OrderId kOrderId = 4242;

Quantity qty(double v) { return Quantity::fromDouble(v); }
Price px(double v) { return Price::fromDouble(v); }

class EventListener final : public IOrderExecutionListener
{
 public:
  EventListener() : IOrderExecutionListener(51) {}

  void onOrderEvent(const OrderEvent& ev) override
  {
    std::lock_guard<std::mutex> lk(_m);
    _events.push_back(ev);
  }

  std::vector<OrderEvent> events()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _events;
  }

 private:
  std::mutex _m;
  std::vector<OrderEvent> _events;
};

class CapturingLogger final : public ILogger
{
 public:
  void info(std::string_view) override {}
  void warn(std::string_view msg) override
  {
    std::lock_guard<std::mutex> lk(_m);
    _warnings.emplace_back(msg);
  }
  void error(std::string_view) override {}

  std::vector<std::string> warnings()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _warnings;
  }

 private:
  std::mutex _m;
  std::vector<std::string> _warnings;
};

struct Fixture
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  OrderExecutionBus orderBus;
  SymbolRegistry registry;
  std::shared_ptr<CapturingLogger> logger = std::make_shared<CapturingLogger>();
  std::unique_ptr<BybitExchangeConnector> connector;
  EventListener listener;
  PositionTracker positions{52, CostBasisMethod::AVERAGE};

  Fixture()
  {
    BybitConfig cfg;
    cfg.publicEndpoint = "wss://unused.invalid";
    cfg.privateEndpoint = "wss://unused.invalid";
    cfg.enablePrivate = true;
    cfg.symbols = {{"BTCUSDT", InstrumentType::Future, BybitConfig::BookDepth::Top50}};
    connector = std::make_unique<BybitExchangeConnector>(cfg, &bookBus, &tradeBus, &orderBus,
                                                         &registry, logger);
    orderBus.subscribe(&listener);
    orderBus.subscribe(&positions);
    bookBus.start();
    tradeBus.start();
    orderBus.start();
  }

  ~Fixture()
  {
    bookBus.stop();
    tradeBus.stop();
    orderBus.stop();
  }

  void send(const std::string& frame) { connector->handlePrivateMessage(frame); }

  std::vector<OrderEvent> events()
  {
    orderBus.flush();
    return listener.events();
  }

  Quantity position()
  {
    orderBus.flush();
    return positions.getPosition(connector->resolveSymbolId("BTCUSDT"));
  }

  Price entryPrice()
  {
    orderBus.flush();
    return positions.getAvgEntryPrice(connector->resolveSymbolId("BTCUSDT"));
  }
};

// The time fields are raw JSON text, so a test can send a string, a number or
// anything else; nullopt leaves the field out.
struct OrderRecord
{
  std::string status = "New";
  std::string cumExecQty = "0";
  std::string avgPrice = "";
  std::string orderLinkId = std::to_string(kOrderId);
  std::string side = "Buy";
  std::string qty = "1";
  std::optional<std::string> updatedTime = R"("1672364262457")";
  std::optional<std::string> rejectReason = R"("EC_NoError")";
  std::string category = "linear";
  std::string orderType = "Limit";
  std::optional<std::string> marketUnit;
};

// Each order has an id of its own at the venue.
std::string venueIdOf(const std::string& orderLinkId) { return "9988" + orderLinkId; }

std::string json(const OrderRecord& r)
{
  std::string s =
      R"({"symbol":"BTCUSDT","orderId":")" + venueIdOf(r.orderLinkId) + R"(","side":")" + r.side +
      R"(","orderType":")" + r.orderType + R"(","cancelType":"UNKNOWN","price":"60000","qty":")" +
      r.qty + R"(","timeInForce":"GTC","orderStatus":")" + r.status + R"(","orderLinkId":")" +
      r.orderLinkId + R"(","reduceOnly":false,"leavesQty":"","cumExecQty":")" + r.cumExecQty +
      R"(","avgPrice":")" + r.avgPrice + R"(","positionIdx":0,"createdTime":"1672364262444")";
  if (r.updatedTime)
  {
    s += R"(,"updatedTime":)" + *r.updatedTime;
  }
  if (r.rejectReason)
  {
    s += R"(,"rejectReason":)" + *r.rejectReason;
  }
  if (r.marketUnit)
  {
    s += R"(,"marketUnit":")" + *r.marketUnit + R"(")";
  }
  s += R"(,"triggerPrice":"","category":")" + r.category + R"("})";
  return s;
}

struct ExecRecord
{
  std::string execId = "E1";
  std::string execQty = "1";
  std::string execPrice = "60000";
  std::string leavesQty = "0";
  std::string orderQty = "1";
  std::string execType = "Trade";
  std::string orderLinkId = std::to_string(kOrderId);
  std::string side = "Buy";
  std::optional<std::string> execTime = R"("1746270400353")";
  std::string category = "linear";
  std::string orderType = "Limit";
};

std::string json(const ExecRecord& r)
{
  std::string s =
      R"({"category":")" + r.category + R"(","symbol":"BTCUSDT","closedSize":"0","execId":")" +
      r.execId + R"(","execPrice":")" + r.execPrice + R"(","execQty":")" + r.execQty +
      R"(","execType":")" + r.execType + R"(","leavesQty":")" + r.leavesQty + R"(","orderId":")" +
      venueIdOf(r.orderLinkId) + R"(","orderLinkId":")" + r.orderLinkId +
      R"(","orderPrice":"60000","orderQty":")" + r.orderQty + R"(","orderType":")" + r.orderType +
      R"(","stopOrderType":"UNKNOWN","side":")" + r.side + R"(")";
  if (r.execTime)
  {
    s += R"(,"execTime":)" + *r.execTime;
  }
  s += R"(,"isLeverage":"0","isMaker":false,"seq":140612148849382})";
  return s;
}

std::string frame(const char* topic, const std::vector<std::string>& records)
{
  std::string s = R"({"id":"5923240c6880ab","topic":")";
  s += topic;
  s += R"(","creationTime":1672364262474,"data":[)";
  for (size_t i = 0; i < records.size(); ++i)
  {
    s += (i ? "," : "") + records[i];
  }
  return s + "]}";
}

std::string frame(const OrderRecord& r) { return frame("order", {json(r)}); }
std::string frame(const ExecRecord& r) { return frame("execution", {json(r)}); }

void expectFill(const OrderEvent& ev, OrderEventStatus status, Quantity fillQty, Price fillPrice)
{
  EXPECT_EQ(ev.status, status);
  EXPECT_EQ(ev.order.id, kOrderId);
  EXPECT_EQ(ev.fillQty, fillQty);
  EXPECT_EQ(ev.fillPrice, fillPrice);
}

struct EndStatus
{
  const char* venue;
  OrderEventStatus event;
};

constexpr EndStatus kEndStatuses[] = {
    {"Cancelled", OrderEventStatus::CANCELED},
    {"PartiallyFilledCanceled", OrderEventStatus::CANCELED},
    {"Deactivated", OrderEventStatus::CANCELED},
    {"Rejected", OrderEventStatus::REJECTED},
    {"Expired", OrderEventStatus::EXPIRED},
};

}  // namespace

// ----- Time -----

TEST(BybitPrivateTime, TheVenuesStringOfMillisecondsBecomesTheExchangeTime)
{
  Fixture f;
  f.send(frame(OrderRecord{.updatedTime = R"("1672364262457")"}));
  f.send(frame(ExecRecord{.execTime = R"("1746270400353")"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(events[0].exchangeTsNs.raw(), 1672364262457000000);
  expectFill(events[1], OrderEventStatus::FILLED, qty(1), px(60000));
  EXPECT_EQ(events[1].exchangeTsNs.raw(), 1746270400353000000);
}

TEST(BybitPrivateTime, ANumberIsReadToo)
{
  Fixture f;
  f.send(frame(OrderRecord{.updatedTime = "1672364262457"}));
  f.send(frame(ExecRecord{.execTime = "1746270400353"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].exchangeTsNs.raw(), 1672364262457000000);
  expectFill(events[1], OrderEventStatus::FILLED, qty(1), px(60000));
  EXPECT_EQ(events[1].exchangeTsNs.raw(), 1746270400353000000);
}

// The event matters more than its time: a fill with no readable time is still a
// fill.
TEST(BybitPrivateTime, AnUnreadableTimeIsZeroAndTheEventStillArrives)
{
  const std::optional<std::string> unreadable[] = {std::nullopt,           R"("")",  R"("soon")",
                                                   R"("1672364262457ms")", R"(" ")", "null"};

  for (const auto& time : unreadable)
  {
    SCOPED_TRACE(time.value_or("no field"));
    Fixture f;
    f.send(frame(OrderRecord{.updatedTime = time}));
    f.send(frame(ExecRecord{.execTime = time}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].status, OrderEventStatus::SUBMITTED);
    EXPECT_EQ(events[0].order.id, kOrderId);
    EXPECT_EQ(events[0].exchangeTsNs.raw(), 0);
    expectFill(events[1], OrderEventStatus::FILLED, qty(1), px(60000));
    EXPECT_EQ(events[1].exchangeTsNs.raw(), 0);
    EXPECT_EQ(f.position(), qty(1));
  }
}

TEST(BybitPrivateTime, AnUnreadableTimeDoesNotStopTheNextRecordOfTheFrame)
{
  const std::optional<std::string> unreadable[] = {std::nullopt, R"("")", R"("soon")"};

  for (const auto& time : unreadable)
  {
    SCOPED_TRACE(time.value_or("no field"));
    Fixture f;
    f.send(frame("order", {json(OrderRecord{.orderLinkId = "1", .updatedTime = time}),
                           json(OrderRecord{.orderLinkId = "2"})}));
    f.send(frame("execution", {json(ExecRecord{.orderLinkId = "1", .execTime = time}),
                               json(ExecRecord{.execId = "E2", .orderLinkId = "2"})}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events[0].order.id, 1u);
    EXPECT_EQ(events[0].exchangeTsNs.raw(), 0);
    EXPECT_EQ(events[1].order.id, 2u);
    EXPECT_EQ(events[1].exchangeTsNs.raw(), 1672364262457000000);
    EXPECT_EQ(events[2].order.id, 1u);
    EXPECT_EQ(events[2].fillQty, qty(1));
    EXPECT_EQ(events[2].exchangeTsNs.raw(), 0);
    EXPECT_EQ(events[3].order.id, 2u);
    EXPECT_EQ(events[3].fillQty, qty(1));
    EXPECT_EQ(events[3].exchangeTsNs.raw(), 1746270400353000000);
  }
}

// Latency is measured from these two stamps, so every event carries both.
TEST(BybitPrivateTime, EveryEventSaysWhenItCameAndWhenItWasPublished)
{
  Fixture f;
  const int64_t before = nowNsMonotonic();
  f.send(frame(OrderRecord{}));
  f.send(frame(OrderRecord{.status = "PartiallyFilled", .cumExecQty = "0.1", .avgPrice = "0"}));
  f.send(frame(OrderRecord{.status = "PartiallyFilled", .cumExecQty = "0.1", .avgPrice = "60000"}));
  f.send(frame(ExecRecord{.execType = "AdlTrade"}));
  f.send(frame(ExecRecord{.execId = "E2", .execQty = "0.1", .execPrice = "0", .leavesQty = "0.8"}));
  f.send(
      frame("execution", {json(ExecRecord{.execId = "E1", .execQty = "0.1", .leavesQty = "0.9"}),
                          json(ExecRecord{.execId = "E2", .execQty = "0.1", .leavesQty = "0.8"})}));
  f.send(frame(OrderRecord{.status = "Cancelled", .cumExecQty = "0.3", .avgPrice = "60000"}));
  const int64_t after = nowNsMonotonic();

  const auto events = f.events();
  const OrderEventStatus expected[] = {
      OrderEventStatus::SUBMITTED,        OrderEventStatus::ACCEPTED,
      OrderEventStatus::PARTIALLY_FILLED, OrderEventStatus::SUBMITTED,
      OrderEventStatus::ACCEPTED,         OrderEventStatus::PARTIALLY_FILLED,
      OrderEventStatus::PARTIALLY_FILLED, OrderEventStatus::CANCELED};
  ASSERT_EQ(events.size(), std::size(expected));
  int64_t last = before;
  for (size_t i = 0; i < events.size(); ++i)
  {
    SCOPED_TRACE(i);
    EXPECT_EQ(events[i].status, expected[i]);
    const auto received = static_cast<int64_t>(events[i].recvNs.raw());
    const auto published = static_cast<int64_t>(events[i].publishNs.raw());
    EXPECT_GE(received, before);
    EXPECT_GE(published, received);
    EXPECT_GE(published, last) << "published after the event before it";
    EXPECT_LE(published, after);
    last = published;
  }
}

// ----- An order that ends before its fills are reported -----

TEST(BybitOrderEnd, AnUnreportedFillGoesOutBeforeTheEnd)
{
  for (const auto& end : kEndStatuses)
  {
    SCOPED_TRACE(end.venue);
    Fixture f;
    f.send(frame(OrderRecord{}));
    f.send(frame(OrderRecord{.status = end.venue, .cumExecQty = "0.4", .avgPrice = "60010"}));

    auto events = f.events();
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0].status, OrderEventStatus::SUBMITTED);
    expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60010));
    EXPECT_EQ(events[2].status, end.event);
    EXPECT_EQ(events[2].order.id, kOrderId);
    EXPECT_TRUE(events[2].fillQty.isZero());
    for (size_t i = 1; i < 3; ++i)
    {
      EXPECT_EQ(events[i].order.filledQuantity, qty(0.4));
      EXPECT_EQ(events[i].order.quantity, qty(1));
      EXPECT_EQ(events[i].exchangeTsNs.raw(), 1672364262457000000);
      EXPECT_NE(events[i].recvNs.raw(), 0);
    }

    // The execution topic reports the same fill afterwards.
    f.send(frame(ExecRecord{.execQty = "0.4", .execPrice = "60010", .leavesQty = "0.6"}));
    EXPECT_EQ(f.events().size(), 3u);
    EXPECT_EQ(f.position(), qty(0.4));
    EXPECT_EQ(f.entryPrice(), px(60010));
  }
}

TEST(BybitOrderEnd, AFillAlreadyReportedIsNotRepeatedAtTheEnd)
{
  for (const auto& end : kEndStatuses)
  {
    SCOPED_TRACE(end.venue);
    Fixture f;
    f.send(frame(ExecRecord{.execQty = "0.4", .execPrice = "60010", .leavesQty = "0.6"}));
    f.send(frame(OrderRecord{.status = end.venue, .cumExecQty = "0.4", .avgPrice = "60010"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60010));
    EXPECT_EQ(events[1].status, end.event);
    EXPECT_EQ(events[1].order.id, kOrderId);
    EXPECT_TRUE(events[1].fillQty.isZero());
    EXPECT_EQ(f.position(), qty(0.4));
    EXPECT_EQ(f.entryPrice(), px(60010));
  }
}

TEST(BybitOrderEnd, OnlyTheMissingPartOfTheFillsGoesOutAtTheEnd)
{
  for (const auto& end : kEndStatuses)
  {
    SCOPED_TRACE(end.venue);
    Fixture f;
    // Trades of 0.4 at 60000 and 0.5 at 60090; the order topic knows of both,
    // the execution topic has reported only the first.
    f.send(frame(ExecRecord{.execQty = "0.4", .execPrice = "60000", .leavesQty = "0.6"}));
    f.send(frame(OrderRecord{.status = end.venue, .cumExecQty = "0.9", .avgPrice = "60050"}));
    f.send(frame(
        ExecRecord{.execId = "E2", .execQty = "0.5", .execPrice = "60090", .leavesQty = "0.1"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 3u);
    expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
    expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.5), px(60090));
    EXPECT_EQ(events[2].status, end.event);
    EXPECT_TRUE(events[2].fillQty.isZero());
    EXPECT_EQ(f.position(), qty(0.9));
    EXPECT_EQ(f.entryPrice(), px(60050));
  }
}

// The order frame is behind: more has been published than it knows of.
TEST(BybitOrderEnd, AnEndWithLessThanWasPublishedIsOneEvent)
{
  for (const auto& end : kEndStatuses)
  {
    SCOPED_TRACE(end.venue);
    Fixture f;
    f.send(frame(ExecRecord{.execQty = "0.9", .execPrice = "60010", .leavesQty = "0.1"}));
    f.send(frame(OrderRecord{.status = end.venue, .cumExecQty = "0.4", .avgPrice = "60000"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.9), px(60010));
    EXPECT_EQ(events[1].status, end.event);
    EXPECT_TRUE(events[1].fillQty.isZero());
    EXPECT_EQ(f.position(), qty(0.9));
  }
}

// A spot market buy is sized in the quote coin, so what it bought can be more
// than its size: 10 dollars buy 100 coins at 0.1. The status says the order was
// not filled in full, and the fill before the end is a part whatever its size.
TEST(BybitOrderEnd, TheFillBeforeTheEndIsAPartialOneWhateverItsSize)
{
  for (const auto& end : kEndStatuses)
  {
    for (const char* filled : {"10", "100"})
    {
      SCOPED_TRACE(std::string(end.venue) + " filled " + filled);
      Fixture f;
      f.send(frame(
          OrderRecord{.status = end.venue, .cumExecQty = filled, .avgPrice = "0.1", .qty = "10"}));

      const auto events = f.events();
      ASSERT_EQ(events.size(), 2u);
      expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(std::stod(filled)), px(0.1));
      EXPECT_EQ(events[1].status, end.event);
      EXPECT_TRUE(events[1].fillQty.isZero());
      EXPECT_EQ(f.position(), qty(std::stod(filled)));
    }
  }
}

// With no average price there is nothing to publish the fill at, so it waits
// for the execution topic.
TEST(BybitOrderEnd, WithoutAnAveragePriceTheFillComesFromTheExecutionTopic)
{
  for (const auto& end : kEndStatuses)
  {
    for (const char* noPrice : {"", "0"})
    {
      SCOPED_TRACE(std::string(end.venue) + " avgPrice \"" + noPrice + "\"");
      Fixture f;
      f.send(frame(OrderRecord{.status = end.venue, .cumExecQty = "0.4", .avgPrice = noPrice}));

      auto events = f.events();
      ASSERT_EQ(events.size(), 1u);
      EXPECT_EQ(events[0].status, end.event);
      EXPECT_EQ(events[0].order.id, kOrderId);
      EXPECT_TRUE(events[0].fillQty.isZero());
      EXPECT_TRUE(f.position().isZero());

      f.send(frame(ExecRecord{.execQty = "0.4", .execPrice = "60010", .leavesQty = "0.6"}));
      events = f.events();
      ASSERT_EQ(events.size(), 2u);
      expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60010));
      EXPECT_EQ(f.position(), qty(0.4));
      EXPECT_EQ(f.entryPrice(), px(60010));
    }
  }
}

TEST(BybitOrderEnd, WithoutAnAveragePriceTheMissingPartWaitsToo)
{
  for (const auto& end : kEndStatuses)
  {
    for (const char* noPrice : {"", "0"})
    {
      SCOPED_TRACE(std::string(end.venue) + " avgPrice \"" + noPrice + "\"");
      Fixture f;
      f.send(frame(ExecRecord{.execQty = "0.4", .execPrice = "60000", .leavesQty = "0.6"}));
      f.send(frame(OrderRecord{.status = end.venue, .cumExecQty = "0.9", .avgPrice = noPrice}));
      f.send(frame(
          ExecRecord{.execId = "E2", .execQty = "0.5", .execPrice = "60090", .leavesQty = "0.1"}));

      const auto events = f.events();
      ASSERT_EQ(events.size(), 3u);
      expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
      EXPECT_EQ(events[1].status, end.event);
      EXPECT_TRUE(events[1].fillQty.isZero());
      expectFill(events[2], OrderEventStatus::PARTIALLY_FILLED, qty(0.5), px(60090));
      EXPECT_EQ(f.position(), qty(0.9));
      EXPECT_EQ(f.entryPrice(), px(60050));
    }
  }
}

TEST(BybitOrderEnd, AnOrderThatNeverTradedEndsWithOneEvent)
{
  for (const auto& end : kEndStatuses)
  {
    SCOPED_TRACE(end.venue);
    Fixture f;
    f.send(frame(OrderRecord{.status = end.venue}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].status, end.event);
    EXPECT_EQ(events[0].order.id, kOrderId);
    EXPECT_TRUE(events[0].fillQty.isZero());
  }
}

TEST(BybitOrderEnd, ASellMovesThePositionDown)
{
  Fixture f;
  f.send(frame(OrderRecord{
      .status = "Cancelled", .cumExecQty = "0.4", .avgPrice = "60010", .side = "Sell"}));
  f.send(frame(
      ExecRecord{.execQty = "0.4", .execPrice = "60010", .leavesQty = "0.6", .side = "Sell"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].order.side, Side::SELL);
  EXPECT_EQ(events[1].order.side, Side::SELL);
  EXPECT_EQ(f.position(), qty(-0.4));
}

TEST(BybitOrderEnd, OneOrdersEndDoesNotTouchAnother)
{
  Fixture f;
  f.send(frame(OrderRecord{
      .status = "Cancelled", .cumExecQty = "0.4", .avgPrice = "60010", .orderLinkId = "1"}));
  f.send(frame(
      ExecRecord{.execQty = "0.4", .execPrice = "60020", .leavesQty = "0.6", .orderLinkId = "2"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[2].order.id, 2u);
  EXPECT_EQ(events[2].fillQty, qty(0.4));
  EXPECT_EQ(events[2].fillPrice, px(60020));
  EXPECT_EQ(f.position(), qty(0.8));
}

// ----- Why an order ended -----

TEST(BybitEndReason, TheVenuesReasonComesWithEveryEnd)
{
  for (const auto& end : kEndStatuses)
  {
    SCOPED_TRACE(end.venue);
    Fixture f;
    f.send(frame(OrderRecord{.status = end.venue,
                             .cumExecQty = "0.4",
                             .avgPrice = "60010",
                             .rejectReason = R"("EC_PostOnlyWillTakeLiquidity")"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].status, OrderEventStatus::PARTIALLY_FILLED);
    EXPECT_EQ(events[0].rejectReason, "") << "a fill is not refused";
    EXPECT_EQ(events[1].status, end.event);
    EXPECT_EQ(events[1].rejectReason, "EC_PostOnlyWillTakeLiquidity");
  }
}

TEST(BybitEndReason, NoReasonIsAnEmptyOne)
{
  for (const std::optional<std::string>& none :
       {std::optional<std::string>{}, std::optional<std::string>{R"("EC_NoError")"},
        std::optional<std::string>{R"("")"}, std::optional<std::string>{"null"}})
  {
    SCOPED_TRACE(none.value_or("no field"));
    Fixture f;
    f.send(frame(OrderRecord{.status = "Rejected", .rejectReason = none}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].status, OrderEventStatus::REJECTED);
    EXPECT_EQ(events[0].rejectReason, "");
  }
}

TEST(BybitEndReason, AnOrderThatIsStillAliveHasNone)
{
  Fixture f;
  f.send(frame(OrderRecord{.rejectReason = R"("EC_Others")"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(events[0].rejectReason, "");
}

// ----- Statuses -----

TEST(BybitOrderStatus, EveryStatusHasItsEvent)
{
  struct Case
  {
    const char* venue;
    const char* cumExecQty;
    const char* avgPrice;
    OrderEventStatus event;
    double fillQty;
  };
  const Case cases[] = {
      {"New", "0", "", OrderEventStatus::SUBMITTED, 0},
      {"Created", "0", "", OrderEventStatus::SUBMITTED, 0},
      {"PartiallyFilled", "0.4", "60000", OrderEventStatus::PARTIALLY_FILLED, 0.4},
      {"Filled", "1", "60000", OrderEventStatus::FILLED, 1},
      {"Cancelled", "0", "", OrderEventStatus::CANCELED, 0},
      {"PartiallyFilledCanceled", "0", "", OrderEventStatus::CANCELED, 0},
      {"Deactivated", "0", "", OrderEventStatus::CANCELED, 0},
      {"Rejected", "0", "", OrderEventStatus::REJECTED, 0},
      {"Expired", "0", "", OrderEventStatus::EXPIRED, 0},
      {"Untriggered", "0", "", OrderEventStatus::PENDING_TRIGGER, 0},
      {"Triggered", "0", "", OrderEventStatus::TRIGGERED, 0},
  };

  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.venue);
    Fixture f;
    f.send(
        frame(OrderRecord{.status = c.venue, .cumExecQty = c.cumExecQty, .avgPrice = c.avgPrice}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].status, c.event);
    EXPECT_EQ(events[0].order.id, kOrderId);
    EXPECT_EQ(events[0].fillQty, qty(c.fillQty));
    EXPECT_TRUE(f.logger->warnings().empty());
  }
}

// Only the fill statuses and the ends publish a fill. A quantity on any other
// frame waits for the topic that reports the trade.
TEST(BybitOrderStatus, AWorkingOrdersFilledQuantityComesFromTheExecutionTopic)
{
  struct Case
  {
    const char* venue;
    OrderEventStatus event;
  };
  for (const Case& c :
       {Case{"New", OrderEventStatus::SUBMITTED}, Case{"Created", OrderEventStatus::SUBMITTED},
        Case{"Untriggered", OrderEventStatus::PENDING_TRIGGER},
        Case{"Triggered", OrderEventStatus::TRIGGERED}})
  {
    SCOPED_TRACE(c.venue);
    Fixture f;
    f.send(frame(OrderRecord{.status = c.venue, .cumExecQty = "0.4", .avgPrice = "60010"}));
    f.send(frame(ExecRecord{.execQty = "0.4", .execPrice = "60020", .leavesQty = "0.6"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].status, c.event);
    EXPECT_TRUE(events[0].fillQty.isZero());
    expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60020));
    EXPECT_EQ(f.position(), qty(0.4));
  }
}

TEST(BybitOrderStatus, AConditionalOrderGoesThroughItsWholeLife)
{
  Fixture f;
  f.send(frame(OrderRecord{.status = "Untriggered"}));
  f.send(frame(OrderRecord{.status = "Triggered"}));
  f.send(frame(OrderRecord{.status = "New"}));
  f.send(frame(OrderRecord{.status = "Filled", .cumExecQty = "1", .avgPrice = "60000"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 4u);
  EXPECT_EQ(events[0].status, OrderEventStatus::PENDING_TRIGGER);
  EXPECT_EQ(events[1].status, OrderEventStatus::TRIGGERED);
  EXPECT_EQ(events[2].status, OrderEventStatus::SUBMITTED);
  expectFill(events[3], OrderEventStatus::FILLED, qty(1), px(60000));
}

// A status this connector does not know says nothing about the order, but what
// traded is known from the execution topic.
TEST(BybitOrderStatus, AnUnknownStatusIsLoggedAndTheFillStillArrivesInFull)
{
  for (const char* status : {"PendingCancel", "SomethingNew", "filled", ""})
  {
    SCOPED_TRACE(std::string("status \"") + status + "\"");
    Fixture f;
    f.send(frame(OrderRecord{.status = status, .cumExecQty = "0.4", .avgPrice = "60010"}));

    EXPECT_TRUE(f.events().empty());
    const auto warnings = f.logger->warnings();
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find(status), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find(std::to_string(kOrderId)), std::string::npos) << warnings[0];

    f.send(frame(ExecRecord{.execQty = "0.4", .execPrice = "60020", .leavesQty = "0.6"}));
    const auto events = f.events();
    ASSERT_EQ(events.size(), 1u);
    expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60020));
    EXPECT_EQ(f.position(), qty(0.4));
  }
}

TEST(BybitOrderStatus, AnUnknownStatusDoesNotStopTheNextRecordOfTheFrame)
{
  Fixture f;
  f.send(frame("order", {json(OrderRecord{.status = "SomethingNew", .orderLinkId = "1"}),
                         json(OrderRecord{.status = "Cancelled", .orderLinkId = "2"})}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].status, OrderEventStatus::CANCELED);
  EXPECT_EQ(events[0].order.id, 2u);
}

// ----- The price of a fill taken from the order topic -----

TEST(BybitAveragePrice, TheRestIsPricedSoThatEverythingAveragesOut)
{
  for (const bool firstFromExecution : {true, false})
  {
    SCOPED_TRACE(firstFromExecution ? "first fill from execution" : "first fill from order");
    Fixture f;
    if (firstFromExecution)
    {
      f.send(frame(ExecRecord{.execPrice = "100", .leavesQty = "2", .orderQty = "3"}));
    }
    else
    {
      f.send(frame(OrderRecord{
          .status = "PartiallyFilled", .cumExecQty = "1", .avgPrice = "100", .qty = "3"}));
    }
    f.send(frame(OrderRecord{
        .status = "PartiallyFilled", .cumExecQty = "2", .avgPrice = "105", .qty = "3"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(100));
    expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(110));
    EXPECT_EQ(f.position(), qty(2));
    EXPECT_EQ(f.entryPrice(), px(105));
  }
}

// Trades 1 at 100, 1 at 110, 2 at 95, 4 at 120: the averages after each are
// 100, 105, 100 and 110.
TEST(BybitAveragePrice, EveryStepOfAnOrderReportedByTheOrderTopicGetsItsOwnPrice)
{
  Fixture f;
  f.send(frame(
      OrderRecord{.status = "PartiallyFilled", .cumExecQty = "1", .avgPrice = "100", .qty = "8"}));
  f.send(frame(
      OrderRecord{.status = "PartiallyFilled", .cumExecQty = "2", .avgPrice = "105", .qty = "8"}));
  f.send(frame(
      OrderRecord{.status = "PartiallyFilled", .cumExecQty = "4", .avgPrice = "100", .qty = "8"}));
  f.send(frame(OrderRecord{.status = "Filled", .cumExecQty = "8", .avgPrice = "110", .qty = "8"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 4u);
  expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(100));
  expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(110));
  expectFill(events[2], OrderEventStatus::PARTIALLY_FILLED, qty(2), px(95));
  expectFill(events[3], OrderEventStatus::FILLED, qty(4), px(120));
  EXPECT_EQ(f.position(), qty(8));
  EXPECT_EQ(f.entryPrice(), px(110));
}

// The same trades, with the topics taking turns at being first.
TEST(BybitAveragePrice, FillsFromBothTopicsCountTowardsTheAverage)
{
  Fixture f;
  f.send(frame(ExecRecord{.execPrice = "100", .leavesQty = "7", .orderQty = "8"}));
  f.send(frame(
      OrderRecord{.status = "PartiallyFilled", .cumExecQty = "2", .avgPrice = "105", .qty = "8"}));
  f.send(frame(ExecRecord{.execId = "E2", .execPrice = "110", .leavesQty = "6", .orderQty = "8"}));
  f.send(frame(ExecRecord{
      .execId = "E3", .execQty = "2", .execPrice = "95", .leavesQty = "4", .orderQty = "8"}));
  f.send(frame(OrderRecord{.status = "Filled", .cumExecQty = "8", .avgPrice = "110", .qty = "8"}));
  f.send(frame(ExecRecord{
      .execId = "E4", .execQty = "4", .execPrice = "120", .leavesQty = "0", .orderQty = "8"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 4u);
  expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(100));
  expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(110));
  expectFill(events[2], OrderEventStatus::PARTIALLY_FILLED, qty(2), px(95));
  expectFill(events[3], OrderEventStatus::FILLED, qty(4), px(120));
  EXPECT_EQ(f.position(), qty(8));
  EXPECT_EQ(f.entryPrice(), px(110));
}

TEST(BybitAveragePrice, ARestThatWouldNotBePositiveIsPricedAtTheAverage)
{
  // 1 at 100, then 2 in total: at an average of 40 the rest would be -20, at 50
  // it would be 0.
  for (const char* average : {"40", "50"})
  {
    SCOPED_TRACE(average);
    Fixture f;
    f.send(frame(ExecRecord{.execPrice = "100", .leavesQty = "2", .orderQty = "3"}));
    f.send(frame(OrderRecord{
        .status = "PartiallyFilled", .cumExecQty = "2", .avgPrice = average, .qty = "3"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(std::stod(average)));
  }
}

TEST(BybitAveragePrice, LargeOrdersKeepTheirPrices)
{
  {
    // 400 at 100000 and 600 at 100100.
    Fixture f;
    f.send(frame(ExecRecord{
        .execQty = "400", .execPrice = "100000", .leavesQty = "600", .orderQty = "1000"}));
    f.send(frame(OrderRecord{
        .status = "Filled", .cumExecQty = "1000", .avgPrice = "100060", .qty = "1000"}));
    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    expectFill(events[1], OrderEventStatus::FILLED, qty(600), px(100100));
    EXPECT_EQ(f.position(), qty(1000));
    EXPECT_EQ(f.entryPrice(), px(100060));
  }
  {
    // 400 million at 0.00001 and 600 million at 0.00002.
    Fixture f;
    f.send(frame(ExecRecord{.execQty = "400000000",
                            .execPrice = "0.00001",
                            .leavesQty = "600000000",
                            .orderQty = "1000000000"}));
    f.send(frame(OrderRecord{.status = "Filled",
                             .cumExecQty = "1000000000",
                             .avgPrice = "0.000016",
                             .qty = "1000000000"}));
    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    expectFill(events[1], OrderEventStatus::FILLED, qty(6e8), px(0.00002));
    EXPECT_EQ(f.position(), qty(1e9));
    EXPECT_EQ(f.entryPrice(), px(0.000016));
  }
}

// Orders of one to six trades, each trade reported on both topics, the topics
// interleaved at random and the order filled or cancelled at the end. Whatever
// the interleaving, what is published adds up to what traded.
TEST(BybitAveragePrice, AnyInterleavingOfTheTopicsAddsUpToWhatTraded)
{
  std::mt19937 rng(20260101);
  const auto pick = [&rng](int lo, int hi)
  {
    return std::uniform_int_distribution<int>(lo, hi)(rng);
  };

  for (int run = 0; run < 300; ++run)
  {
    const int trades = pick(1, 6);
    const bool cancelled = pick(0, 1) == 1;

    std::vector<int64_t> size(trades);
    std::vector<int64_t> price(trades);
    int64_t total = 0;
    for (int i = 0; i < trades; ++i)
    {
      size[i] = pick(1, 50);
      price[i] = pick(59000, 61000);
      total += size[i];
    }
    const int64_t orderQty = cancelled ? total + 1 : total;

    std::vector<std::string> executions;
    std::vector<std::string> orders;
    int64_t cumulative = 0;
    int64_t notional = 0;
    for (int i = 0; i < trades; ++i)
    {
      cumulative += size[i];
      notional += size[i] * price[i];
      executions.push_back(frame(ExecRecord{.execId = "E" + std::to_string(i),
                                            .execQty = std::to_string(size[i]),
                                            .execPrice = std::to_string(price[i]),
                                            .leavesQty = std::to_string(orderQty - cumulative),
                                            .orderQty = std::to_string(orderQty)}));
      const Price average = Price::fromRaw(static_cast<int64_t>(
          static_cast<double>(notional) / static_cast<double>(cumulative) * Price::Scale + 0.5));
      orders.push_back(frame(OrderRecord{.status = i + 1 < trades ? "PartiallyFilled"
                                                   : cancelled    ? "Cancelled"
                                                                  : "Filled",
                                         .cumExecQty = std::to_string(cumulative),
                                         .avgPrice = average.toExactString(),
                                         .qty = std::to_string(orderQty)}));
    }

    Fixture f;
    std::string sequence;
    for (size_t e = 0, o = 0; e < executions.size() || o < orders.size();)
    {
      const bool execution = o == orders.size() || (e < executions.size() && pick(0, 1) == 1);
      sequence += execution ? 'E' : 'O';
      f.send(execution ? executions[e++] : orders[o++]);
    }
    SCOPED_TRACE("run " + std::to_string(run) + ", topics " + sequence);

    int64_t publishedRaw = 0;
    double publishedNotional = 0;
    int ends = 0;
    for (const auto& ev : f.events())
    {
      publishedRaw += ev.fillQty.raw();
      publishedNotional += ev.fillQty.toDouble() * ev.fillPrice.toDouble();
      if (!ev.fillQty.isZero())
      {
        EXPECT_GT(ev.fillPrice.raw(), 0);
      }
      ends += ev.status == OrderEventStatus::CANCELED || ev.status == OrderEventStatus::FILLED;
    }
    EXPECT_EQ(publishedRaw, qty(static_cast<double>(total)).raw());
    EXPECT_NEAR(publishedNotional, static_cast<double>(notional), 0.001);
    EXPECT_EQ(ends, 1);
    EXPECT_EQ(f.position(), qty(static_cast<double>(total)));
    EXPECT_NEAR(f.entryPrice().toDouble(),
                static_cast<double>(notional) / static_cast<double>(total), 0.001);
  }
}

// ----- Executions that are not trades -----

TEST(BybitExecType, AnythingButATradeCarriesNoFillAndLeavesTheNextOneWhole)
{
  for (const char* type : {"AdlTrade", "Funding", "BustTrade", "Delivery", "Settle", "BlockTrade",
                           "MovePosition", "ForwardSplitSettle", "ForwardSplitOpen",
                           "ReverseSplitSettle", "ReverseSplitOpen", "UNKNOWN"})
  {
    SCOPED_TRACE(type);
    const ExecRecord notATrade{
        .execPrice = "60000", .leavesQty = "2", .orderQty = "3", .execType = type};

    // The next trade reported by the execution topic, then by the order topic.
    for (const bool tradeOnOrderTopic : {false, true})
    {
      SCOPED_TRACE(tradeOnOrderTopic ? "trade on order" : "trade on execution");
      Fixture f;
      f.send(frame(notATrade));

      auto events = f.events();
      ASSERT_EQ(events.size(), 1u);
      EXPECT_EQ(events[0].status, OrderEventStatus::SUBMITTED);
      EXPECT_EQ(events[0].order.id, kOrderId);
      EXPECT_TRUE(events[0].fillQty.isZero());
      EXPECT_TRUE(f.position().isZero());

      if (tradeOnOrderTopic)
      {
        f.send(frame(OrderRecord{
            .status = "PartiallyFilled", .cumExecQty = "1", .avgPrice = "60020", .qty = "3"}));
      }
      else
      {
        f.send(frame(
            ExecRecord{.execId = "E2", .execPrice = "60020", .leavesQty = "2", .orderQty = "3"}));
      }
      events = f.events();
      ASSERT_EQ(events.size(), 2u);
      expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(1), px(60020));
      EXPECT_EQ(f.position(), qty(1));
      EXPECT_EQ(f.entryPrice(), px(60020));
    }
  }
}

// ----- One execution, one event -----

TEST(BybitOneEventPerExecution, WhicheverTopicIsFirst)
{
  const std::string execution =
      frame(ExecRecord{.execPrice = "60000", .leavesQty = "0", .orderQty = "1"});
  const std::string order =
      frame(OrderRecord{.status = "Filled", .cumExecQty = "1", .avgPrice = "60000"});

  for (const bool executionFirst : {true, false})
  {
    SCOPED_TRACE(executionFirst ? "execution first" : "order first");
    Fixture f;
    f.send(executionFirst ? execution : order);
    f.send(executionFirst ? order : execution);

    const auto events = f.events();
    ASSERT_EQ(events.size(), 1u);
    expectFill(events[0], OrderEventStatus::FILLED, qty(1), px(60000));
    EXPECT_EQ(f.position(), qty(1));
  }
}

// What Bybit sends for a cancel that came too late: the order as it is.
TEST(BybitOneEventPerExecution, ARepeatedFilledPublishesNothing)
{
  Fixture f;
  const std::string filled =
      frame(OrderRecord{.status = "Filled", .cumExecQty = "1", .avgPrice = "60000"});
  f.send(filled);
  f.send(filled);
  f.send(filled);

  EXPECT_EQ(f.events().size(), 1u);
  EXPECT_EQ(f.position(), qty(1));
}

TEST(BybitOneEventPerExecution, AnUnpricedFillIsAnAcceptedOrderUntilThePriceComes)
{
  struct Case
  {
    const char* status;
    const char* cumExecQty;
    const char* leavesQty;
    OrderEventStatus fill;
  };
  const Case cases[] = {{"PartiallyFilled", "0.4", "0.6", OrderEventStatus::PARTIALLY_FILLED},
                        {"Filled", "1", "0", OrderEventStatus::FILLED}};

  for (const auto& c : cases)
  {
    for (const char* noPrice : {"0", ""})
    {
      SCOPED_TRACE(std::string(c.status) + " avgPrice \"" + noPrice + "\"");
      Fixture f;
      f.send(
          frame(OrderRecord{.status = c.status, .cumExecQty = c.cumExecQty, .avgPrice = noPrice}));

      auto events = f.events();
      ASSERT_EQ(events.size(), 1u);
      EXPECT_EQ(events[0].status, OrderEventStatus::ACCEPTED);
      EXPECT_EQ(events[0].order.id, kOrderId);
      EXPECT_TRUE(events[0].fillQty.isZero());
      EXPECT_EQ(events[0].order.filledQuantity, qty(std::stod(c.cumExecQty)));

      f.send(frame(
          ExecRecord{.execQty = c.cumExecQty, .execPrice = "60010", .leavesQty = c.leavesQty}));
      events = f.events();
      ASSERT_EQ(events.size(), 2u);
      expectFill(events[1], c.fill, qty(std::stod(c.cumExecQty)), px(60010));
      EXPECT_EQ(f.position(), qty(std::stod(c.cumExecQty)));
    }
  }
}

// The order topic can repeat a fill, or be behind, without a price: there is
// nothing left to wait for, so there is nothing to say.
TEST(BybitOneEventPerExecution, AnUnpricedReportOfAKnownFillPublishesNothing)
{
  for (const char* cumExecQty : {"0.4", "0.2"})
  {
    for (const char* noPrice : {"0", ""})
    {
      SCOPED_TRACE(std::string("total ") + cumExecQty + " avgPrice \"" + noPrice + "\"");
      Fixture f;
      f.send(frame(ExecRecord{.execQty = "0.4", .leavesQty = "0.6"}));
      f.send(frame(
          OrderRecord{.status = "PartiallyFilled", .cumExecQty = cumExecQty, .avgPrice = noPrice}));

      const auto events = f.events();
      ASSERT_EQ(events.size(), 1u);
      expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
    }
  }
}

// Without the order's size and what is left of it, a trade counts from what has
// been published so far.
TEST(BybitOneEventPerExecution, ATradeWithoutTheOrdersTotalsAddsToWhatWasPublished)
{
  Fixture f;
  f.send(frame(ExecRecord{.execQty = "0.4", .leavesQty = "", .orderQty = ""}));
  f.send(frame(ExecRecord{
      .execId = "E2", .execQty = "0.3", .execPrice = "60070", .leavesQty = "", .orderQty = ""}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
  expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.3), px(60070));

  f.send(frame(OrderRecord{.status = "PartiallyFilled", .cumExecQty = "0.7", .avgPrice = "60030"}));
  EXPECT_EQ(f.events().size(), 2u) << "the order topic knows of nothing more";
  EXPECT_EQ(f.position(), qty(0.7));
}

// The venue puts several records into one frame. One that is held or adds
// nothing must not take the rest with it.
TEST(BybitOneEventPerExecution, ARecordWithoutAFillDoesNotStopTheNextOneOfTheFrame)
{
  const OrderRecord orderFill{
      .status = "Filled", .cumExecQty = "1", .avgPrice = "60000", .orderLinkId = "2"};
  const ExecRecord execFill{.execId = "E2", .orderLinkId = "2"};
  const std::string repeated =
      frame(OrderRecord{.status = "Filled", .cumExecQty = "1", .avgPrice = "60000"});

  struct Case
  {
    const char* name;
    std::string frame;
    size_t events;
  };
  const Case cases[] = {
      {"order, a repeat",
       frame("order",
             {json(OrderRecord{.status = "Filled", .cumExecQty = "1", .avgPrice = "60000"}),
              json(orderFill)}),
       2},
      {"order, no price",
       frame("order",
             {json(OrderRecord{
                  .status = "Filled", .cumExecQty = "1", .avgPrice = "0", .orderLinkId = "3"}),
              json(orderFill)}),
       3},
      {"execution, a repeat", frame("execution", {json(ExecRecord{}), json(execFill)}), 2},
      {"execution, no price",
       frame("execution", {json(ExecRecord{.execPrice = "0", .orderLinkId = "3"}), json(execFill)}),
       3},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Fixture f;
    f.send(repeated);
    f.send(c.frame);

    const auto events = f.events();
    ASSERT_EQ(events.size(), c.events);
    EXPECT_EQ(events.back().order.id, 2u);
    EXPECT_EQ(events.back().status, OrderEventStatus::FILLED);
    EXPECT_EQ(events.back().fillQty, qty(1));
  }
}

// Engine ids are 64-bit: a subscriber id in the high half, a counter below.
TEST(BybitOrderIdentity, OrderLinkIdIsTheOrderIdOnBothTopics)
{
  for (const OrderId id : {OrderId{(7ULL << 32) + 5}, OrderId{13216462667009105052ULL}})
  {
    SCOPED_TRACE(id);
    Fixture f;
    f.send(frame(OrderRecord{.orderLinkId = std::to_string(id)}));
    f.send(
        frame(ExecRecord{.execQty = "0.4", .leavesQty = "0.6", .orderLinkId = std::to_string(id)}));
    f.send(frame(OrderRecord{.status = "PartiallyFilled",
                             .cumExecQty = "0.5",
                             .avgPrice = "60000",
                             .orderLinkId = std::to_string(id)}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 3u);
    for (const auto& ev : events)
    {
      EXPECT_EQ(ev.order.id, id);
    }
  }
}

// The fills of an order that is over are remembered while the next 4096 end, and
// no longer: a repeat after that is a fill again.
TEST(BybitFillHistory, AnOrderThatIsOverIsForgottenInTheEnd)
{
  constexpr OrderId kOthers = 4096;
  const auto over = [](bool onOrderTopic, OrderId id)
  {
    const std::string name = std::to_string(id);
    return onOrderTopic ? frame(OrderRecord{.status = "Filled",
                                            .cumExecQty = "1",
                                            .avgPrice = "60000",
                                            .orderLinkId = name})
                        : frame(ExecRecord{.execQty = "1", .leavesQty = "0", .orderLinkId = name});
  };
  for (const bool onOrderTopic : {true, false})
  {
    SCOPED_TRACE(onOrderTopic ? "order" : "execution");
    Fixture f;
    for (OrderId id = 1; id <= kOthers; ++id)
    {
      f.send(over(onOrderTopic, id));
    }
    f.send(over(onOrderTopic, 1));
    EXPECT_EQ(f.events().size(), kOthers);

    f.send(over(onOrderTopic, kOthers + 1));
    f.send(over(onOrderTopic, 1));
    EXPECT_EQ(f.events().size(), kOthers + 2);
  }
}

TEST(BybitFillHistory, AnOrderIsForgottenWhicheverWayItEnded)
{
  constexpr OrderId kOthers = 4096;
  const std::string repeat = frame(ExecRecord{.execQty = "0.4", .leavesQty = "0.6"});

  for (const auto& end : kEndStatuses)
  {
    SCOPED_TRACE(end.venue);
    const auto over = [&end](OrderId id)
    {
      return frame(OrderRecord{.status = end.venue, .orderLinkId = std::to_string(id)});
    };
    Fixture f;
    f.send(frame(OrderRecord{.status = end.venue, .cumExecQty = "0.4", .avgPrice = "60000"}));
    for (OrderId id = 1; id < kOthers; ++id)
    {
      f.send(over(kOrderId + id));
    }
    f.send(repeat);
    EXPECT_EQ(f.events().size(), 2 + (kOthers - 1)) << "still remembered";

    f.send(over(kOrderId + kOthers));
    f.send(repeat);
    EXPECT_EQ(f.events().size(), 2 + kOthers + 1) << "forgotten, so the repeat is a fill again";
  }
}

// Trades without the order's totals do not say that the order is full. The
// Filled after them adds no fill, and still ends the order.
TEST(BybitFillHistory, AFilledThatAddsNothingEndsTheOrderToo)
{
  constexpr OrderId kOthers = 4096;
  Fixture f;
  const auto filled = [](OrderId id)
  {
    return frame(OrderRecord{.status = "Filled",
                             .cumExecQty = "1",
                             .avgPrice = "60000",
                             .orderLinkId = std::to_string(id)});
  };
  const auto over = [&](OrderId id)
  {
    f.send(frame(ExecRecord{.leavesQty = "", .orderQty = "", .orderLinkId = std::to_string(id)}));
    f.send(filled(id));
  };

  for (OrderId id = 1; id <= kOthers; ++id)
  {
    over(id);
  }
  f.send(filled(1));
  EXPECT_EQ(f.events().size(), 2 * kOthers) << "still remembered";

  over(kOthers + 1);
  f.send(filled(1));
  EXPECT_EQ(f.events().size(), 2 * kOthers + 3) << "forgotten, so the repeat is a fill again";
}

// Only an order that is over may be forgotten: one that rests while thousands
// of others end still knows what it has published.
TEST(BybitFillHistory, AnOrderThatStillWorksIsNeverForgotten)
{
  const auto order = [](OrderId id, const char* status, const char* filled, const char* average)
  {
    return frame(OrderRecord{.status = status,
                             .cumExecQty = filled,
                             .avgPrice = average,
                             .orderLinkId = std::to_string(id)});
  };
  const auto execution = [](OrderId id, const char* type = "Trade")
  {
    return frame(ExecRecord{
        .execQty = "0.4", .leavesQty = "0.6", .execType = type, .orderLinkId = std::to_string(id)});
  };
  const std::vector<std::vector<std::string>> alive = {
      {order(1, "PartiallyFilled", "0.4", "60000")},
      {execution(2)},
      {order(3, "New", "0", ""), execution(3)},
      {order(4, "Triggered", "0", ""), execution(4)},
      {order(5, "SomethingNew", "0", ""), execution(5)},
      {order(6, "PartiallyFilled", "0.4", "0"), execution(6)},
      {execution(7, "AdlTrade"), execution(7)},
      {frame(
           ExecRecord{.execQty = "0.4", .execPrice = "0", .leavesQty = "0.6", .orderLinkId = "8"}),
       execution(8)},
  };

  Fixture f;
  for (const auto& frames : alive)
  {
    for (const auto& one : frames)
    {
      f.send(one);
    }
  }
  for (OrderId id = 1; id <= 4097; ++id)
  {
    f.send(order(1000 + id, "Filled", "1", "60000"));
  }
  const size_t published = f.events().size();

  for (OrderId id = 1; id <= alive.size(); ++id)
  {
    SCOPED_TRACE(id);
    f.send(execution(id));
    f.send(order(id, "PartiallyFilled", "0.4", "60000"));
    EXPECT_EQ(f.events().size(), published) << "a repeat of a known fill";
  }
}

// ----- A spot market order given in the quote currency -----

// A buy for 1000 USDT that traded 0.016666 BTC at 60000. The venue gives the
// size, and what is left of it, in USDT.
namespace
{

OrderRecord quoteBuy(std::string status)
{
  return {.status = std::move(status),
          .cumExecQty = "0.016666",
          .avgPrice = "60000",
          .qty = "1000",
          .category = "spot",
          .orderType = "Market",
          .marketUnit = "quoteCoin"};
}

ExecRecord quoteBuyTrade(std::string execId, std::string execQty, std::string leavesQty)
{
  return {.execId = std::move(execId),
          .execQty = std::move(execQty),
          .leavesQty = std::move(leavesQty),
          .orderQty = "1000",
          .category = "spot",
          .orderType = "Market"};
}

}  // namespace

TEST(BybitQuoteSizedOrder, WhatTradedIsInTheBaseCurrencyInWhateverOrderTheTopicsCome)
{
  using enum OrderEventStatus;
  struct Expected
  {
    OrderEventStatus status;
    double fillQty;
    double filled;
  };
  struct Case
  {
    const char* name;
    std::vector<std::string> frames;
    std::vector<Expected> events;
  };
  const std::string trade = frame(quoteBuyTrade("E1", "0.016666", "0"));
  const std::string first = frame(quoteBuyTrade("E1", "0.01", "400"));
  const std::string second = frame(quoteBuyTrade("E2", "0.006666", "0"));
  const std::string filled = frame(quoteBuy("Filled"));
  const std::string canceled = frame(quoteBuy("PartiallyFilledCanceled"));
  const Case cases[] = {
      {"one execution", {trade}, {{PARTIALLY_FILLED, 0.016666, 0.016666}}},
      {"an execution, then Filled",
       {trade, filled},
       {{PARTIALLY_FILLED, 0.016666, 0.016666}, {FILLED, 0, 0.016666}}},
      {"Filled, then the execution", {filled, trade}, {{FILLED, 0.016666, 0.016666}}},
      {"two executions, then Filled",
       {first, second, filled},
       {{PARTIALLY_FILLED, 0.01, 0.01},
        {PARTIALLY_FILLED, 0.006666, 0.016666},
        {FILLED, 0, 0.016666}}},
      {"Filled between two executions",
       {first, filled, second},
       {{PARTIALLY_FILLED, 0.01, 0.01}, {FILLED, 0.006666, 0.016666}}},
      {"cancelled with 0.04 USDT left, then the execution",
       {canceled, frame(quoteBuyTrade("E1", "0.016666", "0.04"))},
       {{PARTIALLY_FILLED, 0.016666, 0.016666}, {CANCELED, 0, 0.016666}}},
      {"the execution, then cancelled with 0.04 USDT left",
       {frame(quoteBuyTrade("E1", "0.016666", "0.04")), canceled},
       {{PARTIALLY_FILLED, 0.016666, 0.016666}, {CANCELED, 0, 0.016666}}},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Fixture f;
    for (const auto& one : c.frames)
    {
      f.send(one);
    }

    const auto events = f.events();
    ASSERT_EQ(events.size(), c.events.size());
    for (size_t i = 0; i < events.size(); ++i)
    {
      SCOPED_TRACE(i);
      EXPECT_EQ(events[i].status, c.events[i].status);
      EXPECT_EQ(events[i].fillQty, qty(c.events[i].fillQty));
      EXPECT_EQ(events[i].order.filledQuantity, qty(c.events[i].filled));
      EXPECT_EQ(events[i].order.quantity, Quantity{}) << "1000 is no quantity of BTC";
      if (events[i].status != CANCELED)
      {
        EXPECT_EQ(events[i].fillPrice, px(60000));
      }
    }
    EXPECT_EQ(f.position(), qty(0.016666));
    EXPECT_EQ(f.entryPrice(), px(60000));
  }
}

// marketUnit can come back empty or not at all, and a market buy is given in
// the quote currency by default. A market sell is given in the base currency.
TEST(BybitQuoteSizedOrder, TheSizeOfTheOrderIsReportedOnlyInTheBaseCurrency)
{
  struct Case
  {
    const char* name;
    const char* category;
    const char* orderType;
    const char* side;
    std::optional<std::string> marketUnit;
    bool known;
  };
  const Case cases[] = {
      {"buy, quoteCoin", "spot", "Market", "Buy", "quoteCoin", false},
      {"buy, empty", "spot", "Market", "Buy", "", false},
      {"buy, no field", "spot", "Market", "Buy", std::nullopt, false},
      {"buy, baseCoin", "spot", "Market", "Buy", "baseCoin", true},
      {"sell, quoteCoin", "spot", "Market", "Sell", "quoteCoin", false},
      {"sell, empty", "spot", "Market", "Sell", "", true},
      {"sell, no field", "spot", "Market", "Sell", std::nullopt, true},
      {"sell, baseCoin", "spot", "Market", "Sell", "baseCoin", true},
      {"a limit buy", "spot", "Limit", "Buy", "", true},
      {"a limit buy with a unit", "spot", "Limit", "Buy", "quoteCoin", true},
      {"a contract", "linear", "Market", "Buy", "", true},
      {"a contract with a unit", "linear", "Market", "Buy", "quoteCoin", true},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Fixture f;
    f.send(frame(OrderRecord{.side = c.side,
                             .qty = "1000",
                             .category = c.category,
                             .orderType = c.orderType,
                             .marketUnit = c.marketUnit}));

    const auto events = f.events();
    ASSERT_GE(events.size(), 1u);
    EXPECT_EQ(events.front().order.quantity, c.known ? qty(1000) : Quantity{});
  }
}

// The engine's own market orders are sent in the base currency. The execution
// topic does not name the unit, and the numbers of the record show it.
TEST(BybitQuoteSizedOrder, ABaseSizedMarketOrderIsFilledByItsExecutions)
{
  for (const char* side : {"Buy", "Sell"})
  {
    SCOPED_TRACE(side);
    Fixture f;
    const auto trade = [&](const char* id, const char* execQty, const char* leaves)
    {
      return frame(ExecRecord{.execId = id,
                              .execQty = execQty,
                              .leavesQty = leaves,
                              .orderQty = "0.5",
                              .side = side,
                              .category = "spot",
                              .orderType = "Market"});
    };
    f.send(trade("E1", "0.2", "0.3"));
    f.send(trade("E2", "0.3", "0"));
    f.send(frame(OrderRecord{.status = "Filled",
                             .cumExecQty = "0.5",
                             .avgPrice = "60000",
                             .side = side,
                             .qty = "0.5",
                             .category = "spot",
                             .orderType = "Market",
                             .marketUnit = "baseCoin"}));

    const auto events = f.events();
    ASSERT_EQ(events.size(), 2u);
    expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.2), px(60000));
    expectFill(events[1], OrderEventStatus::FILLED, qty(0.3), px(60000));
    for (const auto& ev : events)
    {
      EXPECT_EQ(ev.order.quantity, qty(0.5));
    }
    EXPECT_EQ(events[0].order.filledQuantity, qty(0.2));
    EXPECT_EQ(events[1].order.filledQuantity, qty(0.5));
  }
}

// ----- What the executions of an order add up to -----

TEST(BybitExecutionSum, AnExecutionCountsOnceByItsId)
{
  Fixture f;
  const std::string first = frame(ExecRecord{.execId = "E1", .execQty = "0.4", .leavesQty = ""});
  f.send(first);
  f.send(first);
  f.send(frame(ExecRecord{.execId = "E2", .execQty = "0.4", .leavesQty = ""}));
  f.send(first);

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
  expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
  EXPECT_EQ(events[1].order.filledQuantity, qty(0.8));
}

TEST(BybitExecutionSum, WithoutTheTotalsAFillTheOrderTopicToldOfIsNotCountedAgain)
{
  Fixture f;
  f.send(frame(OrderRecord{.status = "PartiallyFilled", .cumExecQty = "0.4", .avgPrice = "60000"}));
  f.send(frame(ExecRecord{.execId = "E1", .execQty = "0.4", .leavesQty = "", .orderQty = ""}));
  f.send(frame(ExecRecord{.execId = "E2", .execQty = "0.1", .leavesQty = "", .orderQty = ""}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.1), px(60000));
  EXPECT_EQ(f.position(), qty(0.5));
}

// Nothing works any more, and yet 0.6 of the order has not traded.
TEST(BybitExecutionSum, NothingLeftOfACancelledOrderDoesNotMakeItFull)
{
  Fixture f;
  f.send(frame(ExecRecord{.execQty = "0.4", .leavesQty = "0"}));
  f.send(frame(
      OrderRecord{.status = "PartiallyFilledCanceled", .cumExecQty = "0.4", .avgPrice = "60000"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
  EXPECT_EQ(events[1].status, OrderEventStatus::CANCELED);
  EXPECT_EQ(f.position(), qty(0.4));
}

// E1 never came. The order topic knows the total and the average, so the
// missing part gets its own price.
TEST(BybitExecutionSum, AnExecutionThatNeverCameIsMadeUpForByTheOrderTopic)
{
  Fixture f;
  f.send(
      frame(ExecRecord{.execId = "E2", .execQty = "0.6", .execPrice = "60000", .leavesQty = "0"}));
  f.send(frame(OrderRecord{.status = "Filled", .cumExecQty = "1", .avgPrice = "60400"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.6), px(60000));
  EXPECT_EQ(events[0].order.quantity, qty(1)) << "the size of the order, whatever has come of it";
  EXPECT_EQ(events[0].order.filledQuantity, qty(0.6));
  expectFill(events[1], OrderEventStatus::FILLED, qty(0.4), px(61000));
  EXPECT_EQ(f.position(), qty(1));
}

// Only the price of E1 was missing, not E1: the same execution again brings it.
TEST(BybitExecutionSum, AnExecutionWithoutAPriceIsPublishedOnceItHasOne)
{
  Fixture f;
  f.send(frame(ExecRecord{.execId = "E1", .execQty = "0.4", .execPrice = "0", .leavesQty = "0.6"}));
  f.send(frame(ExecRecord{.execId = "E1", .execQty = "0.4", .leavesQty = "0.6"}));
  f.send(frame(ExecRecord{.execId = "E2", .execQty = "0.6", .leavesQty = "0"}));

  const auto events = f.events();
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[0].status, OrderEventStatus::ACCEPTED);
  EXPECT_EQ(events[0].fillQty, Quantity{});
  expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
  expectFill(events[2], OrderEventStatus::FILLED, qty(0.6), px(60000));
  EXPECT_EQ(f.position(), qty(1));
}

// ----- The end of an order that brings no fill -----

// 0.4 of 1 has traded and the order is amended down to 0.4: it trades no more,
// and Filled is the only word about its end.
TEST(BybitFilledWithoutAFill, EndsTheOrderOnce)
{
  Fixture f;
  f.send(frame(ExecRecord{.execQty = "0.4", .leavesQty = "0.6"}));
  const std::string filled = frame(
      OrderRecord{.status = "Filled", .cumExecQty = "0.4", .avgPrice = "60000", .qty = "0.4"});
  f.send(filled);
  f.send(filled);

  const auto events = f.events();
  ASSERT_EQ(events.size(), 2u);
  expectFill(events[0], OrderEventStatus::PARTIALLY_FILLED, qty(0.4), px(60000));
  expectFill(events[1], OrderEventStatus::FILLED, Quantity{}, px(60000));
  EXPECT_EQ(events[1].order.quantity, qty(0.4));
  EXPECT_EQ(events[1].order.filledQuantity, qty(0.4));
  EXPECT_EQ(f.position(), qty(0.4));
  EXPECT_EQ(f.entryPrice(), px(60000));
}

// The venue has said Filled without a price, and the execution that brings the
// price does not know that it is the last one.
TEST(BybitFilledWithoutAFill, AnUnpricedFilledIsRememberedForTheExecution)
{
  auto unpriced = quoteBuy("Filled");
  unpriced.avgPrice = "0";
  const std::string first = frame(quoteBuyTrade("E1", "0.01", "400"));
  const std::string second = frame(quoteBuyTrade("E2", "0.006666", "0"));
  {
    SCOPED_TRACE("before both executions");
    Fixture f;
    f.send(frame(unpriced));
    f.send(first);
    f.send(second);
    f.send(second);

    const auto events = f.events();
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0].status, OrderEventStatus::ACCEPTED);
    expectFill(events[1], OrderEventStatus::PARTIALLY_FILLED, qty(0.01), px(60000));
    expectFill(events[2], OrderEventStatus::FILLED, qty(0.006666), px(60000));
  }
  {
    SCOPED_TRACE("a partial fill without a price ends nothing");
    unpriced.status = "PartiallyFilled";
    Fixture f;
    f.send(frame(unpriced));
    f.send(first);
    f.send(second);

    const auto events = f.events();
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[2].status, OrderEventStatus::PARTIALLY_FILLED);
  }
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// BacktestConfig::strategyTime Receive, the orders: a request gets to the
// exchange later than it was sent, and the strategy hears later what came of
// it. In the names of the tests and in the comments the times are milliseconds.

#include "lrvx/backtest/account.h"
#include "lrvx/backtest/venue_stack.h"

#include "support/receive_rig.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>

using namespace lrvx;
using namespace lrvx::test_receive;

namespace
{

// Does it at the first price of the symbol that the strategy sees.
void atFirst(Rig& rig, SymbolId symbol, std::function<void()> act)
{
  rig.strategy.onPrice = [symbol, act = std::move(act), done = false](SymbolId seen, double) mutable
  {
    if (seen == symbol && !std::exchange(done, true))
    {
      act();
    }
  };
}

// Does each at the price named.
void atPrices(Rig& rig, std::map<double, std::function<void()>> acts)
{
  rig.strategy.onPrice = [acts = std::move(acts)](SymbolId, double price) mutable
  {
    if (const auto it = acts.find(price); it != acts.end())
    {
      const auto act = std::move(it->second);
      acts.erase(it);
      act();
    }
  };
}

// Off until told.
struct Gate : IKillSwitch
{
  void check(const Order&) override {}
  void trigger(const std::string&) override {}
  bool isTriggered() const override { return on; }
  std::string reason() const override { return "off"; }
  bool on{false};
};

Log since(const Log& lines, size_t first)
{
  return {lines.begin() + static_cast<ptrdiff_t>(std::min(first, lines.size())), lines.end()};
}

}  // namespace

// ── The way of an order ─────────────────────────────────────────────

TEST(BacktestReceiveOrders, AnOrderMeetsTheMarketOfTheMomentItArrives)
{
  Rig rig(ways(10, 20, 30));
  atFirst(rig, 1, [&]
          { rig.strategy.emitMarketBuy(1, qty(1)); });
  std::optional<OrderEvent> filled;
  rig.strategy.onOrder = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::FILLED)
    {
      filled = ev;
    }
  };
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(5), 104, 105)
      .book(1, at(25), 109, 110)
      .book(1, at(31), 119, 120);
  const BacktestResult result = rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"10 1 SUBMITTED", "60 1 ACCEPTED", "60 1 FILLED 110x1"}));
  ASSERT_EQ(result.fills().size(), 1u);
  EXPECT_EQ(result.fills()[0].timestampNs.raw(), at(30));
  ASSERT_TRUE(filled.has_value());
  EXPECT_EQ(filled->exchangeTsNs.raw(), at(30));
  EXPECT_EQ(filled->timestamps.submittedAtNs.raw(), at(10));
}

TEST(BacktestReceiveOrders, NoRecordIsNeededForARequestToArrive)
{
  // Bought and sold again before the market falls at 11000.
  Rig rig(ways(0, 50, 50));
  atFirst(rig, 1, [&]
          { rig.strategy.emitMarketBuy(1, qty(1)); });
  rig.strategy.onOrder = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::FILLED && ev.order.side == Side::BUY)
    {
      rig.strategy.emitMarketSell(1, qty(1));
    }
  };
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(11'000), 89, 90);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(),
            (Log{"0 1 SUBMITTED", "100 1 ACCEPTED", "100 1 FILLED 100x1", "100 2 SUBMITTED",
                 "200 2 ACCEPTED", "200 2 FILLED 99x1"}));
}

TEST(BacktestReceiveOrders, OfOneMomentTheRecordIsFirstThenTheRequestThenTheStrategy)
{
  Rig rig(ways(10, 10, 10));
  atFirst(rig, 1, [&]
          { rig.strategy.emitMarketBuy(1, qty(1)); });
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(20), 104, 105).book(1, at(20), 105, 106);
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log,
            (Log{"start", "10 book 1 | 99x5 | 100x5 seq 1 at 0", "10 1 SUBMITTED",
                 "30 book 1 | 104x5 | 105x5 seq 2 at 20", "30 book 1 | 105x5 | 106x5 seq 3 at 20",
                 "30 1 ACCEPTED", "30 1 FILLED 106x1", "30 stop"}));
}

TEST(BacktestReceiveOrders, OfOneMomentTheRequestIsFirstEvenIfTheRecordSetOutBeforeIt)
{
  // The limit of the one simulator takes one order: of a, sent at 60 and there
  // at 110, or of the instant b, sent at the record of a that left at 50 and
  // is seen at 110.
  Rig rig(Models{{"a", ways(60, 50, 0)}, {"b", ways(0, 0, 0)}});
  RateLimitPolicy limit;
  limit.addBucket("orders", kSec, 1);
  rig.runner.executor().setRateLimitPolicy(limit);
  atPrices(rig, {{100, [&]
                  { rig.strategy.emitLimitBuy(1, px(90), qty(1)); }},
                 {101, [&]
                  { rig.strategy.emitLimitBuy(3, px(90), qty(1)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(50), 99, 101).book(1, at(1000), 99, 102);
  rig.runner.run(tape);
  EXPECT_TRUE(std::ranges::contains(rig.orders(), "110 1 ACCEPTED"))
      << testing::PrintToString(rig.orders());
  EXPECT_TRUE(std::ranges::contains(rig.orders(), "110 2 REJECTED_RATE_LIMIT"));
}

TEST(BacktestReceiveOrders, WhatIsDueAtTheExchangeIsDoneBeforeARequestOfThatMoment)
{
  // Expires at 100, when its cancel arrives.
  Rig rig(ways(0, 20, 30));
  const auto expiring = [&](int64_t ms)
  {
    Order order{.id = 7,
                .side = Side::BUY,
                .price = px(90),
                .quantity = qty(1),
                .type = OrderType::LIMIT,
                .symbol = 1,
                .timeInForce = TimeInForce::GTD};
    order.expiresAfter = fromUnixNs(UnixNanos::fromRaw(at(ms)));
    rig.runner.executor().submitOrder(order);
  };
  atPrices(rig, {{100, [&]
                  { expiring(100); }},
                 {101, [&]
                  { rig.strategy.emitCancel(7); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(80), 99, 101).book(1, at(1000), 99, 102);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(),
            (Log{"30 7 SUBMITTED", "30 7 ACCEPTED", "80 7 PENDING_CANCEL", "130 7 EXPIRED",
                 "130 7 REJECTED cancel rejected: unknown_order"}));
}

TEST(BacktestReceiveOrders, TheTimeOfTheExchangeItselfComesOnTop)
{
  Rig rig(ways(10, 20, 30));
  rig.runner.executor().setSubmitAckLatency(7 * kMs, 0);
  rig.runner.executor().setCancelAckLatency(12 * kMs, 0);
  atFirst(rig, 1, [&]
          { rig.strategy.emitCancel(rig.strategy.emitLimitBuy(1, px(90), qty(1))); });
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"10 1 SUBMITTED", "10 1 PENDING_CANCEL", "67 1 ACCEPTED",
                               "72 1 CANCELED"}));
}

TEST(BacktestReceiveOrders, AStopThatArrivesPastItsPriceFiresThen)
{
  Rig rig(ways(10, 20, 30));
  atFirst(rig, 1, [&]
          { rig.strategy.emitStopMarket(1, Side::SELL, px(98), qty(1)); });
  Tape tape;
  tape.trade(1, at(0), 100)
      .book(1, at(1), 99, 100)
      .trade(1, at(15), 97)
      .book(1, at(16), 96, 97)
      .book(1, at(1000), 50, 51);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  ASSERT_FALSE(orders.empty());
  EXPECT_EQ(orders.back(), "60 1 FILLED 96x1");
}

TEST(BacktestReceiveOrders, WhatIsDoneInOnStartIsDoneWhenTheTapeBegins)
{
  Rig rig(ways(10, 20, 30));
  rig.strategy.onStart = [&]
  {
    rig.strategy.emitCancel(rig.strategy.emitLimitBuy(1, px(90), qty(1)));
    rig.strategy.emitMarketBuy(1, qty(1));
  };
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(19), 104, 105).book(1, at(21), 109, 110);
  rig.runner.run(tape);
  ASSERT_EQ(rig.strategy.fills.size(), 1u);
  EXPECT_EQ(rig.strategy.fills[0], (std::pair<int64_t, double>{50, 105}));
  EXPECT_TRUE(std::ranges::contains(rig.strategy.log, "50 1 CANCELED"));
}

TEST(BacktestReceiveOrders, WhatIsSentAfterOnStartOvertakesNothingSentInIt)
{
  auto model = std::make_shared<Delays>(std::deque<int64_t>{0}, 100 * kMs);
  Rig rig(model);
  std::map<OrderEventStatus, int64_t> sentNs;
  rig.strategy.onStart = [&]
  {
    rig.strategy.emit(Signal::limitBuy(1, px(90), qty(1), 7));
    rig.strategy.emitLimitBuy(2, px(90), qty(1));
    rig.strategy.emitCancelAll(2);
  };
  atFirst(rig, 1, [&]
          {
            model->order = 10 * kMs;
            rig.strategy.emitCancel(7);
            rig.strategy.emit(Signal::limitBuy(2, px(91), qty(1), 8)); });
  rig.strategy.onOrder = [&](const OrderEvent& ev)
  {
    if (ev.status != OrderEventStatus::SUBMITTED && ev.order.id == 7)
    {
      sentNs[ev.status] = ev.timestamps.submittedAtNs.raw();
      EXPECT_EQ(ev.order.createdAt, fromUnixNs(UnixNanos::fromRaw(at(0))));
    }
  };
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  // The times of the requests of on_start are those of the first record.
  EXPECT_EQ(sentNs, (std::map<OrderEventStatus, int64_t>{
                        {OrderEventStatus::PENDING_CANCEL, at(0)},
                        {OrderEventStatus::ACCEPTED, at(0)},
                        {OrderEventStatus::CANCELED, at(0)}}));
  const Log orders = rig.orders();
  EXPECT_TRUE(std::ranges::contains(orders, "100 7 CANCELED")) << testing::PrintToString(orders);
  EXPECT_TRUE(std::ranges::contains(orders, "100 8 ACCEPTED")) << testing::PrintToString(orders);
}

TEST(BacktestReceiveOrders, ACancelAllAfterOnStartWaitsForTheOrdersSentInIt)
{
  auto model = std::make_shared<Delays>(std::deque<int64_t>{0}, 100 * kMs);
  Rig rig(model);
  rig.strategy.onStart = [&]
  { rig.strategy.emitLimitBuy(1, px(90), qty(1)); };
  atFirst(rig, 1, [&]
          {
            model->order = 10 * kMs;
            rig.strategy.emitCancelAll(1); });
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders().back(), "100 1 CANCELED") << testing::PrintToString(rig.orders());
}

// ── Cancels and replaces ────────────────────────────────────────────

TEST(BacktestReceiveOrders, AJumpIsSeenTooLateToCancel)
{
  // The exchange a jumps at 0. Seen at 52, an order on b cancelled then. It is
  // taken at 80, the cancel gets there at 102, and all is known at 130.
  Rig rig(ways(52, 50, 50));
  atPrices(rig, {{101, [&]
                  { rig.strategy.emitLimitBuy(3, px(100), qty(1)); }},
                 {90, [&]
                  { rig.strategy.emitCancelAll(3); }}});
  Tape tape;
  tape.book(3, at(-1000), 99, 101).book(1, at(0), 89, 90).trade(3, at(80), 95, 0, 1, false);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"-948 1 SUBMITTED", "-848 1 ACCEPTED", "52 1 PENDING_CANCEL",
                               "130 1 FILLED 100x1"}));
  EXPECT_EQ(rig.stats("b").fillsDuringCancel, 1u);
  EXPECT_EQ(rig.stats("a").fillsDuringCancel, 0u);
}

TEST(BacktestReceiveOrders, ACancelThatComesAfterTheFillIsRefusedLate)
{
  for (const int64_t way : {50, 20})
  {
    Rig rig(ways(52, way, 50));
    OrderId id = 0;
    atPrices(rig, {{101, [&]
                    { id = rig.strategy.emitLimitBuy(3, px(100), qty(1)); }},
                   {90, [&]
                    { rig.strategy.emitCancel(id); }}});
    Tape tape;
    tape.book(3, at(-1000), 99, 101).book(1, at(0), 89, 90).trade(3, at(80), 95, 0, 1, false);
    rig.runner.run(tape);
    Log orders = rig.orders();
    orders.erase(orders.begin(), orders.begin() + 2);
    EXPECT_EQ(orders, way == 50 ? (Log{"52 1 PENDING_CANCEL", "130 1 FILLED 100x1",
                                       "152 1 REJECTED late_cancel_after_fill"})
                                : (Log{"52 1 PENDING_CANCEL", "122 1 CANCELED"}));
    EXPECT_EQ(rig.stats("b").fillsDuringCancel, way == 50 ? 1u : 0u);
  }
}

TEST(BacktestReceiveOrders, ALateReplaceIsRefusedWhenTheExchangeIsBack)
{
  VenueAvailability venue;
  venue.scheduleOutage(at(100), 50 * kMs);
  Rig rig(ways(52, 50, 50));
  rig.runner.executor().setVenueAvailability(&venue);
  OrderId id = 0;
  atPrices(rig, {{101, [&]
                  { id = rig.strategy.emitLimitBuy(3, px(100), qty(1)); }},
                 {90, [&]
                  { rig.strategy.emitModify(id, px(99), qty(1)); }}});
  Tape tape;
  // Filled at 80; the replace comes at 102, and the next record is at 200.
  tape.book(3, at(-1000), 99, 101)
      .book(1, at(0), 89, 90)
      .trade(3, at(80), 95, 0, 1, false)
      .trade(1, at(200), 89);
  rig.runner.run(tape);
  Log orders = rig.orders();
  orders.erase(orders.begin(), orders.begin() + 2);
  EXPECT_EQ(orders, (Log{"52 1 REPLACE_SUBMITTED", "130 1 FILLED 100x1",
                         "250 1 REPLACE_REJECTED late_replace_after_fill"}));
}

TEST(BacktestReceiveOrders, TheRateLimitCountsRequestsAboutOrdersThatAreOver)
{
  for (const uint32_t allowed : {3u, 4u})
  {
    SCOPED_TRACE(allowed);
    Rig rig(ways(10, 20, 30));
    RateLimitPolicy limit;
    limit.addBucket("orders", kSec, allowed);
    rig.runner.executor().setRateLimitPolicy(limit);
    OrderId id = 0;
    const auto cancel = [&]
    { rig.strategy.emitCancel(id); };
    atPrices(rig, {{101, [&]
                    { id = rig.strategy.emitMarketBuy(1, qty(1)); }},
                   // Over at 30, and the strategy hears of it at 60.
                   {102, cancel},
                   {103, cancel},
                   {104, [&]
                    { rig.strategy.emitMarketBuy(1, qty(2)); }}});
    Tape tape;
    tape.book(1, at(0), 99, 101)
        .trade(1, at(30), 102)
        .trade(1, at(100), 103)
        .trade(1, at(150), 104)
        .trade(1, at(1000), 105);
    rig.runner.run(tape);
    EXPECT_EQ(rig.orders().back(),
              allowed == 3 ? "210 2 REJECTED_RATE_LIMIT" : "210 2 FILLED 101x2");
  }
}

TEST(BacktestReceiveOrders, ARequestThatWaitsOutAnOutageDoesNotHideTheNextOnes)
{
  VenueAvailability venue;
  venue.scheduleOutage(at(95), 50 * kMs);
  Rig rig(ways(10, 90, 30));
  rig.runner.executor().setVenueAvailability(&venue);
  atPrices(rig, {{101, [&]
                  { rig.strategy.emitMarketBuy(1, qty(1)); }},
                 {102, [&]
                  { rig.strategy.emitMarketBuy(2, qty(2)); }}});
  Tape tape;
  tape.book(2, at(-10), 49, 51)
      .book(1, at(0), 99, 101)
      .trade(1, at(80), 102)
      .trade(1, at(1000), 103);
  rig.runner.run(tape);
  // The first comes at 100, in the outage, and the second at 180.
  EXPECT_EQ(rig.orders(), (Log{"10 1 SUBMITTED", "90 2 SUBMITTED", "210 1 ACCEPTED",
                               "210 1 FILLED 101x1", "210 2 ACCEPTED", "210 2 FILLED 51x2"}));
}

TEST(BacktestReceiveOrders, ACancelSentAfterTheWordOfTheFillDoesNothing)
{
  Rig rig(ways(0, 10, 10));
  OrderId id = 0;
  atPrices(rig, {{100, [&]
                  { id = rig.strategy.emitMarketBuy(1, qty(1)); }},
                 {105, [&]
                  {
                    rig.strategy.emitCancel(id);
                    rig.strategy.emitModify(id, px(90), qty(1));
                    rig.strategy.emitCancel(12345);
                  }}});
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(50), 104, 105).book(1, at(100), 104, 106);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"0 1 SUBMITTED", "20 1 ACCEPTED", "20 1 FILLED 100x1",
                               "50 1 REPLACE_REJECTED unknown_order"}));
}

TEST(BacktestReceiveOrders, ACancelThatArrivesAfterTheWordOfTheFillHasItsAnswer)
{
  // Filled at 100, known at 110; the cancel is on its way from 105 to 155.
  Rig rig(ways(0, 50, 10));
  atPrices(rig, {{100, [&]
                  { rig.strategy.emit(Signal::limitBuy(1, px(95), qty(1), 7)); }},
                 {101, [&]
                  { rig.strategy.emitCancel(7); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .trade(1, at(100), 94, 0, 1, false)
      .book(1, at(105), 99, 101)
      .book(1, at(1000), 99, 102);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"0 7 SUBMITTED", "60 7 ACCEPTED", "105 7 PENDING_CANCEL",
                               "110 7 FILLED 95x1"}));
  EXPECT_EQ(rig.stats("a").fillsDuringCancel, 0u);
}

TEST(BacktestReceiveOrders, ALateRefusalKeepsTheTimesOfTheOrder)
{
  Rig rig(ways(10, 20, 30));
  OrderId id = 0;
  OrderTimestamps filled;
  OrderTimestamps refused;
  atPrices(rig, {{101, [&]
                  { id = rig.strategy.emitLimitBuy(1, px(100), qty(1)); }},
                 {102, [&]
                  { rig.strategy.emitModify(id, px(99), qty(1)); }}});
  rig.strategy.onOrder = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::FILLED)
    {
      filled = ev.timestamps;
    }
    if (ev.status == OrderEventStatus::REPLACE_REJECTED)
    {
      refused = ev.timestamps;
    }
  };
  Tape tape;
  tape.book(1, at(0), 99, 101).book(1, at(100), 99, 102).trade(1, at(120), 95, 0, 1, false);
  rig.runner.run(tape);
  EXPECT_EQ(filled.acceptedAtNs.raw(), at(30));
  EXPECT_EQ(refused.acceptedAtNs.raw(), at(30));
  EXPECT_EQ(refused.submittedAtNs.raw(), at(10));
}

TEST(BacktestReceiveOrders, ACancelOfAnOverOrderIsCountedWhenTheExchangeIsBack)
{
  // One request in 100. The cancel comes at 120, in the outage: counted then, it
  // would leave room for the order that comes at 225.
  VenueAvailability venue;
  venue.scheduleOutage(at(110), 40 * kMs);
  Rig rig(ways(0, 20, 0));
  rig.runner.executor().setVenueAvailability(&venue);
  RateLimitPolicy limit;
  limit.addBucket("orders", 100 * kMs, 1);
  rig.runner.executor().setRateLimitPolicy(limit);
  OrderId id = 0;
  atPrices(rig, {{100, [&]
                  { id = rig.strategy.emitMarketBuy(1, qty(1)); }},
                 {101, [&]
                  { rig.strategy.emitCancel(id); }},
                 {102, [&]
                  { rig.strategy.emitMarketBuy(1, qty(2)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .book(1, at(151), 99, 100)
      .book(1, at(205), 99, 102)
      .book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  // Counted at 151, it fills the window of 100 that ends at 251.
  EXPECT_EQ(rig.orders().back(), "225 2 REJECTED_RATE_LIMIT")
      << testing::PrintToString(rig.orders());
}

TEST(BacktestReceiveOrders, AReplaceThatComesAfterTheFillIsRefusedLate)
{
  Rig rig(ways(10, 20, 30));
  OrderId id = 0;
  atPrices(rig, {{101, [&]
                  { id = rig.strategy.emitLimitBuy(1, px(100), qty(1)); }},
                 {102, [&]
                  { rig.strategy.emitModify(id, px(99), qty(1)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 101).book(1, at(100), 99, 102).trade(1, at(120), 95, 0, 1, false);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(),
            (Log{"10 1 SUBMITTED", "60 1 ACCEPTED", "110 1 REPLACE_SUBMITTED", "150 1 FILLED 100x1",
                 "160 1 REPLACE_REJECTED late_replace_after_fill"}));
}

TEST(BacktestReceiveOrders, AReplaceCountsTheFillsItsSenderHadNotHeardOf)
{
  // 2 wanted, 0.5 taken at 105, changed to 3 in all at 110 by one who did not
  // know it: 2.5 is left, and it was asked for as 3 more.
  BacktestConfig config = Rig::receive(ways(10, 20, 30));
  config.queueModel = QueueModel::TOB;
  Rig rig(config);
  OrderId id = 0;
  atPrices(rig, {{101, [&]
                  { id = rig.strategy.emitLimitBuy(1, px(100), qty(2)); }},
                 {102, [&]
                  { rig.strategy.emitModify(id, px(99.5), qty(3)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 101)
      .book(1, at(100), 99, 102)
      .trade(1, at(105), 100, 0, 0.5, false)
      .trade(1, at(300), 95, 0, 100, false);
  const BacktestResult result = rig.runner.run(tape);
  double total = 0;
  for (const Fill& fill : result.fills())
  {
    total += fill.quantity.toDouble();
  }
  EXPECT_DOUBLE_EQ(total, 3.0);
  EXPECT_EQ(rig.orders(),
            (Log{"10 1 SUBMITTED", "60 1 ACCEPTED", "110 1 REPLACE_SUBMITTED",
                 "135 1 PARTIALLY_FILLED 100x0.5", "160 1 REPLACED",
                 "330 1 FILLED 99.5x2.5"}));
}

TEST(BacktestReceiveOrders, AReplaceCountsNoFillItsSenderKnewOf)
{
  // 0.5 is known when 3 more are asked for; 0.25 of those is taken at 205.
  BacktestConfig config = Rig::receive(ways(10, 20, 30));
  config.queueModel = QueueModel::TOB;
  Rig rig(config);
  OrderId id = 0;
  atPrices(rig, {{101, [&]
                  { id = rig.strategy.emitLimitBuy(1, px(100), qty(2)); }},
                 {102, [&]
                  { rig.strategy.emitModify(id, px(99.5), qty(3)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 101)
      .trade(1, at(105), 100, 0, 0.5, false)
      .book(1, at(200), 99, 102)
      .trade(1, at(205), 100, 0, 0.25, false)
      .trade(1, at(400), 95, 0, 100, false);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders().back(), "430 1 FILLED 99.5x2.75") << testing::PrintToString(rig.orders());
}

TEST(BacktestReceiveOrders, AReplaceHeldInAnOutageKeepsWhatItsSenderHadNotHeardOf)
{
  // As above, and both changes come at 230, in the outage. The first of them
  // takes 0.5 at 102 when it is over, which counts for the second too.
  VenueAvailability venue;
  venue.scheduleOutage(at(220), 80 * kMs, OnOutage::HOLD);
  BacktestConfig config = Rig::receive(ways(10, 20, 30));
  config.queueModel = QueueModel::TOB;
  Rig rig(config);
  rig.runner.executor().setVenueAvailability(&venue);
  OrderId id = 0;
  atPrices(rig, {{101, [&]
                  { id = rig.strategy.emitLimitBuy(1, px(100), qty(2)); }},
                 {102, [&]
                  {
                    rig.strategy.emitModify(id, px(102), qty(3));
                    rig.strategy.emitModify(id, px(99.5), qty(3));
                  }}});
  std::optional<Order> held;
  rig.strategy.onOrder = [&](const OrderEvent&)
  {
    if (rig.strategy.ms() == 235)
    {
      held = rig.runner.executor().orderAsRequested(id);
    }
  };
  Tape tape;
  tape.book(1, at(0), 99, 101)
      .trade(1, at(105), 100, 0, 0.5, false)
      .book(1, at(200), 99, 102)
      .trade(1, at(205), 100, 0, 0.25, false)
      .book(1, at(310), 99, 102, 0, replay::EventType::BookSnapshot, 0.5)
      .book(1, at(320), 99, 103)
      .trade(1, at(400), 95, 0, 100, false);
  rig.runner.run(tape);
  ASSERT_TRUE(held.has_value());
  EXPECT_EQ(held->price, px(99.5));
  EXPECT_EQ(held->filledQuantity, qty(0.25));
  const Log orders = rig.orders();
  EXPECT_TRUE(has(testing::PrintToString(orders), "340 1 PARTIALLY_FILLED 102x0.5"))
      << testing::PrintToString(orders);
  EXPECT_EQ(orders.back(), "430 1 FILLED 99.5x2.25") << testing::PrintToString(orders);
}

TEST(BacktestReceiveOrders, AnExchangeThatIsDownAnswersNothing)
{
  // Both come at 100. The order is accepted at once, the cancel would be at 120.
  VenueAvailability venue;
  venue.scheduleOutage(at(110), 40 * kMs, OnOutage::HOLD);
  Rig rig(ways(0, 100, 30));
  rig.runner.executor().setVenueAvailability(&venue);
  rig.runner.executor().setCancelAckLatency(20 * kMs, 0);
  rig.strategy.onStart = [&]
  { rig.strategy.emitCancel(rig.strategy.emitLimitBuy(1, px(90), qty(1))); };
  Tape tape;
  tape.book(1, at(0), 99, 101).book(1, at(200), 99, 101);
  rig.runner.run(tape);
  EXPECT_EQ(since(rig.orders(), 2), (Log{"130 1 ACCEPTED", "230 1 CANCELED"}));
}

TEST(BacktestReceiveOrders, AnExchangeWithOnlyItsAnswersLateIsNotInstant)
{
  Rig rig(ways(0, 0, 5));
  rig.strategy.onStart = [&]
  { rig.strategy.emitMarketBuy(1, qty(1)); };
  Tape tape;
  tape.book(1, at(0), 99, 101).book(1, at(100), 99, 102);
  rig.runner.run(tape);
  EXPECT_EQ(since(rig.orders(), 1), (Log{"5 1 ACCEPTED", "5 1 FILLED 101x1"}));
}

TEST(BacktestReceiveOrders, AChangeIsJudgedByWhatTheStrategyHasAskedFor)
{
  // With the gate shut only a change that adds nothing passes it.
  BacktestConfig config = Rig::receive(ways(0, 50, 0));
  config.queueModel = QueueModel::TOB;
  Rig rig(config);
  Gate gate;
  rig.runner.setKillSwitch(&gate);
  const auto change = [&](double price, double quantity)
  { rig.strategy.emitModify(7, px(price), qty(quantity)); };
  atPrices(rig, {{100, [&]
                  { rig.strategy.emit(Signal::limitBuy(1, px(99.5), qty(2), 7)); }},
                 {101, [&]
                  {
                    change(99.25, 3);
                    gate.on = true;
                    change(99.25, 3);
                    change(99.5, 2);
                  }},
                 // 0.5 of it is taken and known since.
                 {102, [&]
                  {
                    change(99.25, 3);
                    change(99.25, 2.5);
                  }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .trade(1, at(110), 99.5, 0, 0.5, false)
      .book(1, at(120), 99, 102)
      .book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  EXPECT_EQ(since(orders, 2),
            (Log{"100 7 REPLACE_SUBMITTED", "100 7 REPLACE_SUBMITTED",
                 "100 7 REPLACE_REJECTED kill_switch", "110 7 PARTIALLY_FILLED 99.5x0.5",
                 "120 7 REPLACE_SUBMITTED", "120 7 REPLACE_REJECTED kill_switch", "150 7 REPLACED",
                 "150 7 REPLACED", "170 7 REPLACED"}));
}

TEST(BacktestReceiveOrders, AnAnswerIsOfTheRequestItAnswers)
{
  // Of two changes the exchange takes the first, which needs its time, and
  // refuses the second at once: the strategy hears of that one first.
  Rig rig(ways(0, 20, 30));
  rig.runner.executor().setReplaceAckLatency(200 * kMs, 0);
  RateLimitPolicy limit;
  limit.addBucket("orders", 50 * kMs, 1, 1, 1, 1);
  rig.runner.executor().setRateLimitPolicy(limit);
  Gate gate;
  rig.runner.setKillSwitch(&gate);
  atPrices(rig, {{100, [&]
                  { rig.strategy.emit(Signal::limitBuy(1, px(90), qty(1), 7)); }},
                 {101, [&]
                  {
                    rig.strategy.emitModify(7, px(91), qty(1));
                    rig.strategy.emitModify(7, px(92), qty(1));
                  }},
                 {102, [&]
                  {
                    gate.on = true;
                    rig.strategy.emitModify(7, px(91), qty(1));
                  }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .book(1, at(200), 99, 102)
      .book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  EXPECT_EQ(since(orders, 2), (Log{"100 7 REPLACE_SUBMITTED", "100 7 REPLACE_SUBMITTED",
                                   "150 7 REJECTED_RATE_LIMIT", "200 7 REPLACE_SUBMITTED",
                                   "350 7 REPLACE_ACCEPTED", "350 7 REPLACED",
                                   "450 7 REPLACE_ACCEPTED", "450 7 REPLACED"}))
      << testing::PrintToString(orders);
}

TEST(BacktestReceiveOrders, AChangeIsJudgedByTheAnswersToTheOnesBefore)
{
  // The gate passes only what the order is already.
  Rig rig(ways(0, 20, 30));
  Gate gate;
  rig.runner.setKillSwitch(&gate);
  SymbolRegistry halves;
  SymbolInfo info{.exchange = "a", .symbol = "BTC"};
  info.tickSize = px(0.5);
  halves.registerSymbol(info);
  rig.runner.executor().setSymbolRegistry(&halves);
  const auto change = [&](double price)
  { rig.strategy.emitModify(7, px(price), qty(1)); };
  atPrices(rig, {{100, [&]
                  { rig.strategy.emit(Signal::limitBuy(1, px(90), qty(1), 7)); }},
                 {101, [&]
                  { change(91); }},
                 {102, [&]
                  {
                    gate.on = true;
                    change(91);
                    gate.on = false;
                    // Off the grid.
                    change(92.2);
                  }},
                 {103, [&]
                  {
                    gate.on = true;
                    change(91);
                  }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .book(1, at(200), 99, 102)
      .book(1, at(300), 99, 103)
      .book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  ASSERT_EQ(orders.size(), 10u) << testing::PrintToString(orders);
  EXPECT_EQ(orders[3], "150 7 REPLACED");
  EXPECT_EQ(orders[4], "200 7 REPLACE_SUBMITTED");
  EXPECT_EQ(orders[5], "200 7 REPLACE_SUBMITTED");
  EXPECT_EQ(orders[6], "250 7 REPLACED");
  EXPECT_TRUE(orders[7].starts_with("250 7 REPLACE_REJECTED")) << orders[7];
  EXPECT_EQ(orders[8], "300 7 REPLACE_SUBMITTED");
  EXPECT_EQ(orders[9], "350 7 REPLACED");
}

TEST(BacktestReceiveOrders, ATrailingStopIsWhereTheStrategyHasHeardItToBe)
{
  Rig rig(ways(0, 20, 30));
  Gate gate;
  rig.runner.setKillSwitch(&gate);
  const auto change = [&](double trigger)
  { rig.strategy.emitModify(7, px(trigger), qty(1)); };
  std::vector<double> triggers;
  rig.strategy.onOrder = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::TRAILING_UPDATED)
    {
      triggers.push_back(ev.newTrailingPrice.toDouble());
    }
  };
  atPrices(rig, {{100, [&]
                  { rig.strategy.emit(Signal::trailingStop(1, Side::SELL, px(5), qty(1), 7)); }},
                 {101, [&]
                  { change(96); }},
                 // The stop is at 105 by now, and the strategy has yet to hear.
                 {110, [&]
                  {
                    gate.on = true;
                    change(105);
                  }},
                 {109, [&]
                  { change(105); }}});
  Tape tape;
  tape.trade(1, at(0), 100)
      .trade(1, at(100), 101)
      .trade(1, at(200), 110)
      .trade(1, at(300), 109)
      .trade(1, at(1000), 108);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  ASSERT_FALSE(triggers.empty()) << testing::PrintToString(orders);
  EXPECT_EQ(triggers.back(), 105);
  EXPECT_TRUE(std::ranges::contains(orders, "200 7 REPLACE_REJECTED kill_switch"))
      << testing::PrintToString(orders);
  EXPECT_TRUE(std::ranges::contains(orders, "300 7 REPLACE_SUBMITTED"))
      << testing::PrintToString(orders);
}

TEST(BacktestReceiveOrders, NothingSentLaterAboutAnOrderOvertakesIt)
{
  struct Once : Delays
  {
    std::deque<int64_t> each{50 * kMs, 1 * kMs, 30 * kMs, 2 * kMs};
    Once() : Delays({0}) {}
    int64_t orderDelay() override
    {
      const int64_t next = each.empty() ? 0 : each.front();
      if (!each.empty())
      {
        each.pop_front();
      }
      return next;
    }
  };
  Rig rig(std::make_shared<Once>());
  atFirst(rig, 1, [&]
          {
            const OrderId id = rig.strategy.emitLimitBuy(1, px(90), qty(1));
            rig.strategy.emitCancel(id);
            // Of another order, which waits for nobody, until a cancel-all.
            rig.strategy.emitLimitBuy(1, px(91), qty(1));
            rig.strategy.emitCancelAll(1);
            rig.strategy.emitLimitBuy(1, px(92), qty(1)); });
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  Log orders = rig.orders();
  orders.erase(orders.begin(), orders.begin() + 6);
  EXPECT_EQ(orders, (Log{"30 2 ACCEPTED", "50 1 ACCEPTED", "50 1 CANCELED", "50 2 CANCELED",
                         "50 3 ACCEPTED"}));
}

TEST(BacktestReceiveOrders, ACancelAllTakesWhatIsThereWhenItArrives)
{
  Rig rig(ways(0, 20, 30));
  atPrices(rig, {{100, [&]
                  {
                    rig.strategy.emitLimitBuy(1, px(90), qty(1));
                    rig.strategy.emitLimitBuy(1, px(95), qty(1));
                    rig.strategy.emitLimitBuy(2, px(90), qty(1));
                  }},
                 {101, [&]
                  { rig.strategy.emitCancelAll(1); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .trade(1, at(110), 94, 0, 1, false)
      .book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  Log orders = rig.orders();
  orders.erase(orders.begin(), orders.begin() + 6);
  EXPECT_EQ(orders, (Log{"100 1 PENDING_CANCEL", "100 2 PENDING_CANCEL", "140 2 FILLED 95x1",
                         "150 1 CANCELED"}));
  EXPECT_EQ(rig.stats("a").fillsDuringCancel, 1u);
}

TEST(BacktestReceiveOrders, ACancelAllWithNothingToCancelIsNotSent)
{
  auto model = std::make_shared<Delays>(std::deque<int64_t>{0}, 20 * kMs);
  Rig rig(model);
  atFirst(rig, 1, [&]
          { rig.strategy.emitCancelAll(1); });
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(model->sent, 0);
}

TEST(BacktestReceiveOrders, TheIdOfAWorkingOrderIsRefusedAtOnce)
{
  Rig rig(ways(0, 20, 30));
  const auto limit = [&](double price)
  { rig.strategy.emit(Signal::limitBuy(1, px(price), qty(1), 7)); };
  atPrices(rig, {{100, [&]
                  {
                    limit(90);
                    limit(91);
                  }},
                 {101, [&]
                  {
                    rig.strategy.emitCancel(7);
                    limit(92);
                  }},
                 {102, [&]
                  { limit(93); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .book(1, at(200), 99, 102)
      .book(1, at(300), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(),
            (Log{"0 7 SUBMITTED", "0 7 REJECTED duplicate_order_id", "50 7 ACCEPTED",
                 "100 7 PENDING_CANCEL", "100 7 REJECTED duplicate_order_id", "150 7 CANCELED",
                 "200 7 SUBMITTED", "250 7 ACCEPTED"}));
}

TEST(BacktestReceiveOrders, ARequestOfAnOrderThatIsOverDoesNotTouchTheNextOfItsId)
{
  // Filled at 110 and known at 110 already, while its replace is on the way
  // until 130. The id is used again at once.
  Rig rig(ways(0, 30, 0));
  const auto limit = [&](double price)
  { rig.strategy.emit(Signal::limitBuy(1, px(price), qty(1), 7)); };
  atPrices(rig, {{100, [&]
                  { limit(95); }},
                 {101, [&]
                  { rig.strategy.emitModify(7, px(94), qty(1)); }}});
  rig.strategy.onOrder = [&, done = false](const OrderEvent& ev) mutable
  {
    if (ev.status == OrderEventStatus::FILLED && !std::exchange(done, true))
    {
      limit(90);
    }
  };
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .trade(1, at(110), 94.5, 0, 1, false)
      .trade(1, at(200), 93, 0, 1, false)
      .trade(1, at(300), 89, 0, 1, false);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(),
            (Log{"0 7 SUBMITTED", "30 7 ACCEPTED", "100 7 REPLACE_SUBMITTED", "110 7 FILLED 95x1",
                 "110 7 SUBMITTED", "130 7 REPLACE_REJECTED unknown_order", "140 7 ACCEPTED",
                 "300 7 FILLED 90x1"}));
}

TEST(BacktestReceiveOrders, AnIdUsedAgainWaitsForWhatWasSentAboutTheOneBefore)
{
  // The first 7 is filled at 110 and known at once. Its cancel, sent at 100, is
  // on its way until 200. The second, sent at 110, could be there at 120.
  for (const bool isCancel : {true, false})
  {
    SCOPED_TRACE(isCancel);
    auto model = std::make_shared<Delays>(std::deque<int64_t>{0}, 10 * kMs);
    // No exchange but these two has a model.
    Rig rig(Models{{"a", model}, {"b", model}});
    Gate gate;
    rig.runner.setKillSwitch(&gate);
    const auto limit = [&](double price)
    { rig.strategy.emit(Signal::limitBuy(1, px(price), qty(1), 7)); };
    atPrices(rig, {{100, [&]
                    { limit(95); }},
                   {101, [&]
                    {
                      model->order = 100 * kMs;
                      isCancel ? rig.strategy.emitCancel(7)
                               : rig.strategy.emitModify(7, px(94), qty(1));
                      model->order = 10 * kMs;
                    }},
                   {102, [&]
                    {
                      // Sent at 150 and there at 350, when the order has been
                      // filled, at 300, and the strategy knows it.
                      model->order = 200 * kMs;
                      rig.strategy.emitModify(7, px(89), qty(1));
                    }},
                   // The change is still the last word.
                   {103, [&]
                    {
                      gate.on = true;
                      rig.strategy.emitModify(7, px(89), qty(1));
                      gate.on = false;
                    }}});
    rig.strategy.onOrder = [&, done = false](const OrderEvent& ev) mutable
    {
      if (ev.status == OrderEventStatus::FILLED && !std::exchange(done, true))
      {
        limit(90);
      }
    };
    Tape tape;
    tape.book(1, at(0), 99, 100)
        .book(1, at(100), 99, 101)
        .trade(1, at(110), 94.5, 0, 1, false)
        .book(1, at(150), 99, 102)
        .book(1, at(250), 99, 103)
        .trade(1, at(300), 89.5, 0, 1, false)
        .book(1, at(1000), 99, 100);
    rig.runner.run(tape);
    Log expected{"100 7 PENDING_CANCEL", "110 7 FILLED 95x1", "110 7 SUBMITTED",
                 "150 7 REPLACE_SUBMITTED", "200 7 ACCEPTED", "250 7 REPLACE_SUBMITTED",
                 "300 7 FILLED 90x1", "350 7 REPLACE_REJECTED late_replace_after_fill",
                 "450 7 REPLACE_REJECTED late_replace_after_fill"};
    if (!isCancel)
    {
      expected[0] = "100 7 REPLACE_SUBMITTED";
      expected.insert(expected.begin() + 4, "200 7 REPLACE_REJECTED unknown_order");
    }
    EXPECT_EQ(since(rig.orders(), 2), expected);
  }
}

TEST(BacktestReceiveOrders, AnOcoWithAnIdThatIsTakenIsRefusedAtOnce)
{
  // The runner numbers the second leg itself.
  constexpr OrderId kSecond = kRunnerOrderIdBase;
  Rig rig(ways(0, 20, 30));
  const auto oco = [&](OrderId id)
  { rig.strategy.emit(Signal::oco(1, Side::BUY, px(95), px(90), qty(1), id)); };
  atPrices(rig, {{100, [&]
                  { oco(kSecond + 1); }},
                 {101, [&]
                  { rig.strategy.emit(Signal::limitBuy(1, px(80), qty(1), kSecond + 2)); }},
                 {102, [&]
                  { oco(7); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .book(1, at(200), 99, 102)
      .book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(),
            (Log{"0 1 REJECTED duplicate_order_id", "0 1 REJECTED duplicate_order_id",
                 "100 2 SUBMITTED", "150 2 ACCEPTED", "200 7 REJECTED duplicate_order_id",
                 "200 2 REJECTED duplicate_order_id"}));
}

TEST(BacktestReceiveOrders, NothingOvertakesAnOcoOnItsWay)
{
  for (const bool isCancel : {true, false})
  {
    SCOPED_TRACE(isCancel);
    auto model = std::make_shared<Delays>(std::deque<int64_t>{0}, 50 * kMs);
    Rig rig(model);
    // The second leg, which the runner numbers 1, fills as it arrives or not.
    atFirst(rig, 1, [&]
            { rig.strategy.emit(
                  Signal::oco(1, Side::BUY, px(90), px(isCancel ? 91 : 100), qty(1), 7)); });
    rig.strategy.onOrder = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::SUBMITTED && ev.order.id != 7)
      {
        model->order = (isCancel ? 10 : 200) * kMs;
        isCancel ? rig.strategy.emitCancel(ev.order.id)
                 : rig.strategy.emitModify(ev.order.id, px(89), qty(1));
      }
    };
    Tape tape;
    tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
    rig.runner.run(tape);
    const Log orders = rig.orders();
    EXPECT_TRUE(std::ranges::contains(orders, isCancel ? "50 1 CANCELED" : "50 1 FILLED 100x1"))
        << testing::PrintToString(orders);
    EXPECT_EQ(orders.back(), isCancel ? "50 7 CANCELED"
                                      : "200 1 REPLACE_REJECTED late_replace_after_fill")
        << testing::PrintToString(orders);
  }
}

TEST(BacktestReceiveOrders, AnOcoIsOneRequestAndItsLegsAreTheExchangesOwn)
{
  Rig rig(ways(10, 20, 30));
  atFirst(rig, 1, [&]
          { rig.strategy.emit(Signal::oco(1, Side::BUY, px(95), px(90), qty(1), 7)); });
  Tape tape;
  tape.book(1, at(0), 99, 100).trade(1, at(100), 94, 0, 1, false).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  ASSERT_EQ(orders.size(), 6u) << testing::PrintToString(orders);
  EXPECT_EQ(orders[0], "10 7 SUBMITTED");
  EXPECT_TRUE(has(orders[1], "10 ") && has(orders[1], " SUBMITTED")) << orders[1];
  EXPECT_EQ(orders[2], "60 7 ACCEPTED");
  EXPECT_TRUE(has(orders[3], "60 ") && has(orders[3], " ACCEPTED")) << orders[3];
  EXPECT_EQ(orders[4], "130 7 FILLED 95x1");
  EXPECT_TRUE(has(orders[5], "130 ") && has(orders[5], " CANCELED")) << orders[5];
}

// ── Reports ─────────────────────────────────────────────────────────

TEST(BacktestReceiveOrders, ReportsOfAnExchangeComeInTheirOrder)
{
  struct Faster : Delays
  {
    std::deque<int64_t> back{90 * kMs, 1 * kMs, 1 * kMs, 1 * kMs};
    Faster() : Delays({0}) {}
    int64_t fillDelay() override
    {
      const int64_t next = back.front();
      if (back.size() > 1)
      {
        back.pop_front();
      }
      return next;
    }
  };
  Rig rig(std::make_shared<Faster>());
  atPrices(rig, {{100, [&]
                  { rig.strategy.emitLimitBuy(1, px(95), qty(1)); }},
                 {200, [&]
                  { rig.strategy.emitLimitBuy(2, px(195), qty(1)); }},
                 {300, [&]
                  { rig.strategy.emitLimitBuy(3, px(295), qty(1)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(2, at(10), 199, 200)
      .book(3, at(20), 299, 300)
      .trade(1, at(50), 101)
      .trade(1, at(500), 101);
  rig.runner.run(tape);
  // Symbol 3 is of the other exchange, and the record of 50 overtakes them.
  EXPECT_EQ(rig.orders(), (Log{"0 1 SUBMITTED", "10 2 SUBMITTED", "20 3 SUBMITTED", "21 3 ACCEPTED",
                               "90 1 ACCEPTED", "90 2 ACCEPTED"}));
  EXPECT_TRUE(std::ranges::contains(rig.strategy.log, "50 trade 1 101"));
}

TEST(BacktestReceiveOrders, TheQueueAheadOfAnOrderHoldsUpNoReport)
{
  struct Counted : Delays
  {
    std::deque<int64_t> back{90 * kMs, 1 * kMs};
    Counted() : Delays({0}) {}
    int64_t fillDelay() override
    {
      const int64_t next = back.at(0);
      back.pop_front();
      return next;
    }
  };
  BacktestConfig config = Rig::receive(std::make_shared<Counted>());
  config.queueModel = QueueModel::TOB;
  Rig rig(config);
  atPrices(rig, {{101, [&]
                  { rig.strategy.emitLimitBuy(1, px(99), qty(1)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 101);
  for (int i = 1; i <= 4; ++i)
  {
    tape.trade(1, at(50 * i), 99, 0, 1, false);
  }
  tape.trade(1, at(250), 99, 0, 2, false).trade(1, at(400), 102);
  rig.runner.run(tape);
  // Two draws: the order is at work, and it is filled. What is left of the queue
  // takes as long as the first and is not told of an order that is over.
  EXPECT_EQ(rig.orders(), (Log{"0 1 SUBMITTED", "90 1 ACCEPTED", "251 1 FILLED 99x1"}));
  EXPECT_EQ(rig.strategy.estimates,
            (Log{"140 1 QUEUE_POSITION_UPDATED", "140 1 MARKET_POSITION_CHANGED",
                 "190 1 QUEUE_POSITION_UPDATED", "240 1 QUEUE_POSITION_UPDATED"}));
}

TEST(BacktestReceiveOrders, NoWordOfTheQueueComesBeforeTheOrderOrAfterItsEnd)
{
  // 7 is at work at 0, and its strategy told so at 90. The queue at 50 takes 1,
  // as the report of 8 did, and waits for 90. That of 200 takes 90, as the
  // report of 9 did, and 7 is over at 201, known at 240.
  struct Counted : Delays
  {
    std::deque<int64_t> back{90 * kMs, 1 * kMs, 90 * kMs, 1 * kMs, 1 * kMs};
    Counted() : Delays({0}) {}
    int64_t fillDelay() override
    {
      const int64_t next = back.at(0);
      back.pop_front();
      return next;
    }
  };
  auto model = std::make_shared<Counted>();
  BacktestConfig config = Rig::receive(model);
  config.queueModel = QueueModel::TOB;
  Rig rig(config);
  atPrices(rig, {{101, [&]
                  {
                    rig.strategy.emit(Signal::limitBuy(1, px(99), qty(1), 7));
                    rig.strategy.emit(Signal::limitBuy(2, px(50), qty(1), 8));
                  }},
                 {55, [&]
                  { rig.strategy.emit(Signal::limitBuy(2, px(51), qty(1), 9)); }},
                 {56, [&]
                  {
                    rig.strategy.emitCancel(7);
                    model->order = 100 * kMs;
                    rig.strategy.emitModify(7, px(98), qty(1));
                  }}});
  Tape tape;
  tape.book(1, at(0), 99, 101)
      .trade(1, at(50), 99, 0, 1, false)
      .book(2, at(150), 49, 55)
      .trade(1, at(200), 99, 0, 1, false)
      .book(2, at(201), 49, 56)
      .book(2, at(1000), 49, 57);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"0 7 SUBMITTED", "0 8 SUBMITTED", "90 7 ACCEPTED", "90 8 ACCEPTED",
                               "150 9 SUBMITTED", "201 7 PENDING_CANCEL",
                               "201 7 REPLACE_SUBMITTED", "240 9 ACCEPTED", "240 7 CANCELED",
                               "302 7 REPLACE_REJECTED unknown_order"}));
  EXPECT_EQ(rig.strategy.estimates,
            (Log{"90 7 QUEUE_POSITION_UPDATED", "90 7 MARKET_POSITION_CHANGED",
                 "90 8 MARKET_POSITION_CHANGED", "151 8 MARKET_POSITION_CHANGED",
                 "290 9 MARKET_POSITION_CHANGED"}));
}

TEST(BacktestReceiveOrders, ARecordedReportTakesAsLongAsTheLastBookDid)
{
  Rig rig(Models{{"a", recorded(20)}, {"b", recorded(20)}});
  atPrices(rig, {{100, [&]
                  { rig.strategy.emitMarketBuy(1, qty(1)); }},
                 {110, [&]
                  { rig.strategy.emitMarketSell(1, qty(1)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100, at(7))
      // A trade sent again 20 minutes late, and a slow book of the other one.
      .trade(1, at(10), 101, at(1'200'010))
      .book(3, at(11), 999, 1000, at(500))
      .book(2, at(100), 109, 110, at(113))
      .trade(1, at(200), 101, at(201));
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"7 1 SUBMITTED", "34 1 ACCEPTED", "34 1 FILLED 100x1",
                               "113 2 SUBMITTED", "146 2 ACCEPTED", "146 2 FILLED 99x1"}));
}

TEST(BacktestReceiveOrders, ARecordedReportWithoutABookFailsTheRun)
{
  Rig rig(Models{{"a", recorded(20)}, {"b", recorded(20)}});
  atFirst(rig, 1, [&]
          { rig.strategy.emitLimitBuy(1, px(90), qty(1)); });
  Tape tape;
  tape.trade(1, at(0), 100, at(7)).book(3, at(1), 99, 100, at(3)).trade(1, at(100), 100, at(107));
  const std::string text = rig.refusal(tape);
  EXPECT_TRUE(has(text, "a report of 'a' takes as long as its last book did")) << text;
  EXPECT_TRUE(has(text, std::to_string(at(27)))) << text;
  EXPECT_FALSE(rig.runner.state().isRunning);
}

TEST(BacktestReceiveOrders, RefusalsOfTheExchangeComeLateAndOursAtOnce)
{
  Gate gate;
  Rig rig(ways(0, 20, 30));
  rig.runner.setKillSwitch(&gate);
  atPrices(rig, {{100, [&]
                  {
                    // Nothing to reduce.
                    Signal signal = Signal::marketSell(1, qty(1), 7);
                    signal.reduceOnly = true;
                    rig.strategy.emit(signal);
                  }},
                 {101, [&]
                  {
                    gate.on = true;
                    rig.strategy.emitMarketBuy(1, qty(1));
                  }}});
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(100), 99, 101).book(1, at(200), 99, 100);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  ASSERT_EQ(orders.size(), 3u) << testing::PrintToString(orders);
  EXPECT_EQ(orders[0], "0 7 SUBMITTED");
  EXPECT_TRUE(has(orders[1], "50 7 REJECTED")) << orders[1];
  EXPECT_TRUE(has(orders[2], "100 1 REJECTED")) << orders[2];
}

TEST(BacktestReceiveOrders, OurRefusalBetweenTwoRecordsIsHeardThen)
{
  // The instant a answers at 7 by itself, and the gate refuses what the
  // strategy does about it.
  Rig rig(Models{{"a", ways(0, 0, 0)}, {"b", ways(10, 20, 30)}});
  rig.runner.executor().setSubmitAckLatency(7 * kMs, 0);
  Gate gate;
  rig.runner.setKillSwitch(&gate);
  atFirst(rig, 1, [&]
          { rig.strategy.emitLimitBuy(1, px(90), qty(1)); });
  rig.strategy.onOrder = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::ACCEPTED)
    {
      gate.on = true;
      rig.strategy.emitMarketBuy(1, qty(1));
    }
  };
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  ASSERT_EQ(orders.size(), 3u) << testing::PrintToString(orders);
  EXPECT_EQ(orders[1], "7 1 ACCEPTED");
  EXPECT_TRUE(orders[2].starts_with("7 2 REJECTED")) << orders[2];
}

TEST(BacktestReceiveOrders, ARequestOverTheLimitOfTheExchangeIsRefusedLate)
{
  Rig rig(ways(0, 20, 30));
  RateLimitPolicy policy;
  policy.addBucket("all", kSec, 3, 1, 1, 1);
  rig.runner.executor().setRateLimitPolicy(policy);
  OrderId id = 0;
  atPrices(rig, {{100, [&]
                  { id = rig.strategy.emitLimitBuy(1, px(90), qty(1)); }},
                 {101, [&]
                  {
                    rig.strategy.emitModify(id, px(91), qty(1));
                    rig.strategy.emitModify(id, px(92), qty(1));
                    rig.strategy.emitCancel(id);
                  }},
                 {102, [&]
                  { rig.strategy.emitCancel(id); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      .book(1, at(2000), 99, 102)
      .book(1, at(3000), 99, 100);
  rig.runner.run(tape);
  const Log orders = rig.orders();
  EXPECT_EQ(std::ranges::count_if(orders, [](const std::string& line)
                                  { return has(line, "REJECTED_RATE_LIMIT"); }),
            1)
      << testing::PrintToString(orders);
  EXPECT_EQ(orders[orders.size() - 2], "2000 1 PENDING_CANCEL") << testing::PrintToString(orders);
  EXPECT_EQ(orders.back(), "2050 1 CANCELED");
}

// ── Orders that the strategy did not send ───────────────────────────

TEST(BacktestReceiveOrders, AnOrderExpiresAtTheExchangeAndTheStrategyHearsOfItLater)
{
  Rig rig(ways(10, 20, 30));
  atFirst(rig, 1, [&]
          {
            Order order{.id = 7,
                        .side = Side::BUY,
                        .price = px(90),
                        .quantity = qty(1),
                        .type = OrderType::LIMIT,
                        .symbol = 1,
                        .timeInForce = TimeInForce::GTD};
            order.expiresAfter = fromUnixNs(UnixNanos::fromRaw(at(50)));
            rig.runner.executor().submitOrder(order);
            // Not heard of yet, so there is nothing to cancel.
            rig.strategy.emitCancel(7); });
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(1000), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"40 7 SUBMITTED", "40 7 ACCEPTED", "80 7 EXPIRED"}));
}

TEST(BacktestReceiveOrders, AnOrderTheStrategyHasNotHeardOfIsNoneItCanChange)
{
  // Sent by another, in an outage the one time. The gate would refuse the
  // change of an order that is known, and tell so; of this one nothing is told.
  for (const bool isOutage : {false, true})
  {
    SCOPED_TRACE(isOutage);
    VenueAvailability venue;
    venue.scheduleOutage(at(0), 50 * kMs);
    Rig rig(ways(10, 20, 30));
    if (isOutage)
    {
      rig.runner.executor().setVenueAvailability(&venue);
    }
    Gate gate;
    rig.runner.setKillSwitch(&gate);
    atFirst(rig, 1, [&]
            {
              rig.runner.executor().submitOrder({.id = 7,
                                                 .side = Side::BUY,
                                                 .price = px(90),
                                                 .quantity = qty(1),
                                                 .type = OrderType::LIMIT,
                                                 .symbol = 1});
              gate.on = true;
              rig.strategy.emitModify(7, px(91), qty(1)); });
    Tape tape;
    tape.book(1, at(-5), 99, 100).book(1, at(1000), 99, 100);
    rig.runner.run(tape);
    EXPECT_EQ(rig.orders(), isOutage ? (Log{"1030 7 SUBMITTED", "1030 7 ACCEPTED"})
                                     : (Log{"35 7 SUBMITTED", "35 7 ACCEPTED"}));
  }
}

// ── What the strategy can read ──────────────────────────────────────

TEST(BacktestReceiveOrders, NothingTheStrategyReadsKnowsOfAFillOnItsWay)
{
  struct Seen
  {
    int64_t ms;
    double position, last, bid, ask;
    std::optional<double> entry;
    std::optional<OrderEventStatus> status;
    OrderId close;
    size_t orders;
    auto operator<=>(const Seen&) const = default;
  };
  struct Count : IOrderExecutionListener
  {
    size_t fills{0};
    Count() : IOrderExecutionListener(78) {}
    void onOrderFilled(const Order&) override { ++fills; }
  } listener;
  struct Pnl : IPnLTracker
  {
    size_t fills{0};
    void onOrderFilled(const Order&) override { ++fills; }
  } pnl;

  Rig rig(ways(10, 20, 30));
  rig.runner.addExecutionListener(&listener);
  rig.runner.setPnLTracker(&pnl);
  std::vector<Seen> all;
  std::vector<std::pair<size_t, size_t>> told;
  OrderId id = 0;
  rig.strategy.onPrice = [&](SymbolId, double price)
  {
    const SymbolContext& ctx = rig.strategy.ctx(1);
    if (price == 100)
    {
      id = rig.strategy.emitLimitBuy(1, px(99.5), qty(1));
    }
    const auto state = rig.strategy.getOrder(id);
    all.push_back({.ms = rig.strategy.ms(),
                   .position = rig.strategy.position(1).toDouble(),
                   .last = ctx.lastTradePrice.toDouble(),
                   .bid = ctx.book.bestBid().value_or(Price{}).toDouble(),
                   .ask = ctx.book.bestAsk().value_or(Price{}).toDouble(),
                   .entry = ctx.entryPrice ? std::optional{ctx.entryPrice->toDouble()} : std::nullopt,
                   .status = rig.strategy.getOrderStatus(id),
                   .close = price == 103 ? rig.strategy.emitClosePosition(1) : 0,
                   .orders = state && state->filled.raw() > 0 ? 1u : 0u});
    told.emplace_back(listener.fills, pnl.fills);
  };
  Tape tape;
  tape.book(1, at(0), 99, 100)
      .book(1, at(100), 99, 101)
      // Filled at 200, known at 230; the strategy acts at 220 in between.
      .trade(1, at(200), 95, 0, 1, false)
      .book(1, at(210), 94, 103)
      .book(1, at(300), 94, 104);
  rig.runner.run(tape);
  ASSERT_EQ(all.size(), 5u);
  using enum OrderEventStatus;
  const Seen before{210, 0, 95, 99, 101, std::nullopt, ACCEPTED, 0, 0};
  Seen later = before;
  later.ms = 220;
  later.bid = 94;
  later.ask = 103;
  EXPECT_EQ(all[2], before);
  EXPECT_EQ(all[3], later);
  EXPECT_EQ(told[3], (std::pair<size_t, size_t>{0, 0}));
  EXPECT_EQ(all[4], (Seen{310, 1, 95, 94, 104, 99.5, FILLED, 0, 1}));
  EXPECT_EQ(told[4].second, 1u);
}

// ── The end of the tape ─────────────────────────────────────────────

TEST(BacktestReceiveOrders, WhatIsOnItsWayAtTheEndArrivesBeforeTheStop)
{
  Rig rig(ways(40, 10, 20));
  atPrices(rig, {{105, [&]
                  { rig.strategy.emitMarketBuy(1, qty(1)); }},
                 {110, [&]
                  { rig.strategy.emitMarketBuy(1, qty(1)); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(10), 104, 105).book(1, at(30), 109, 110);
  rig.runner.run(tape);
  // The one sent at 70 finds the exchange closed: the last record got here
  // then.
  EXPECT_EQ(rig.orders(), (Log{"50 1 SUBMITTED", "70 2 SUBMITTED", "80 1 ACCEPTED",
                               "80 1 FILLED 110x1"}));
  EXPECT_EQ(rig.strategy.log.back(), "80 stop");
}

TEST(BacktestReceiveOrders, ARequestThatArrivesAfterTheLastRecordIsSeenIsNotCarriedOut)
{
  // The last record is seen at 40; one request is there at 40, the other at 41.
  auto model = std::make_shared<Delays>(std::deque<int64_t>{10 * kMs}, 30 * kMs);
  Rig rig(model);
  atFirst(rig, 1, [&]
          {
            rig.strategy.emitLimitBuy(1, px(90), qty(1));
            model->order = 31 * kMs;
            rig.strategy.emitLimitBuy(1, px(91), qty(1)); });
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(30), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"10 1 SUBMITTED", "10 2 SUBMITTED", "40 1 ACCEPTED"}));
}

TEST(BacktestReceiveOrders, WhatIsDueWhenTheLastRecordIsSeenIsDone)
{
  // Seen at 110, when the order expires: its cancel, there at once, is too late.
  Rig rig(ways(10, 0, 30));
  atPrices(rig, {{100, [&]
                  {
            Order order{.id = 7,
                        .side = Side::BUY,
                        .price = px(90),
                        .quantity = qty(1),
                        .type = OrderType::LIMIT,
                        .symbol = 1,
                        .timeInForce = TimeInForce::GTD};
            order.expiresAfter = fromUnixNs(UnixNanos::fromRaw(at(110)));
            rig.runner.executor().submitOrder(order); }},
                 {55, [&]
                  { rig.strategy.emitCancel(7); }}});
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(20), 99, 100).book(2, at(100), 50, 55);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"40 7 SUBMITTED", "40 7 ACCEPTED", "110 7 PENDING_CANCEL", "140 7 EXPIRED", "140 7 REJECTED cancel rejected: unknown_order"}));
}

TEST(BacktestReceiveOrders, NothingSentInOnStopGetsToTheExchange)
{
  Rig rig(ways(10, 20, 30));
  atFirst(rig, 1, [&]
          { rig.strategy.emitLimitBuy(1, px(90), qty(1)); });
  rig.strategy.onStop = [&]
  {
    rig.strategy.emitCancelAll(1);
    rig.strategy.emitMarketBuy(1, qty(1));
  };
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(100), 99, 100);
  const BacktestResult result = rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"10 1 SUBMITTED", "60 1 ACCEPTED", "130 1 PENDING_CANCEL",
                               "130 2 SUBMITTED"}));
  EXPECT_TRUE(result.fills().empty());
  // And the next run begins without them.
  rig.strategy.log.clear();
  rig.strategy.onStop = nullptr;
  Tape next;
  next.book(1, at(2000), 99, 100).book(1, at(3000), 99, 100);
  rig.runner.run(next);
  EXPECT_TRUE(rig.orders().empty()) << testing::PrintToString(rig.orders());
}

TEST(BacktestReceiveOrders, ARequestThatIsNotSentDrawsNoDelay)
{
  auto model = std::make_shared<Delays>(std::deque<int64_t>{0}, 20 * kMs);
  Rig rig(model);
  atFirst(rig, 1, [&]
          { rig.strategy.emitLimitBuy(1, px(90), qty(1)); });
  rig.strategy.onStop = [&]
  {
    rig.strategy.emitMarketBuy(1, qty(1));
    rig.strategy.emitCancelAll(1);
  };
  Tape tape;
  tape.book(1, at(0), 99, 100).book(1, at(100), 99, 100);
  rig.runner.run(tape);
  EXPECT_EQ(model->sent, 1);
}

// ── A venue stack ───────────────────────────────────────────────────

TEST(BacktestReceiveOrders, TheAccountLivesAtTheExchangeAndTheStrategyHearsLater)
{
  Rig rig(ways(10, 20, 30));
  VenueStack stack = VenueStack::binance_um_futures(7, 120.0);
  stack.executor().setSubmitAckLatency(0, 0);
  rig.runner.setVenueStack(&stack);
  atFirst(rig, 1, [&]
          {
            rig.strategy.emitMarketBuy(1, qty(10));
            rig.strategy.emitLimitBuy(1, px(50), qty(1)); });
  Tape tape;
  tape.book(1, at(0), 99.9, 100, 0, replay::EventType::BookSnapshot, 50)
      .trade(1, at(1), 100)
      .book(1, at(100), 86, 86.1, 0, replay::EventType::BookSnapshot, 50)
      .trade(1, at(101), 86)
      .trade(1, at(200), 86);
  const BacktestResult result = rig.runner.run(tape);
  const Log orders = rig.orders();
  ASSERT_GE(result.fills().size(), 2u) << testing::PrintToString(orders);
  const int64_t closedAt = result.fills().back().timestampNs.raw();
  EXPECT_GE(closedAt, at(100));
  EXPECT_LE(closedAt, at(101));
  const std::string heard = std::to_string((closedAt - kStart) / kMs + 30) + " ";
  EXPECT_TRUE(std::ranges::contains(orders, heard + "2 CANCELED")) << testing::PrintToString(orders);
  ASSERT_EQ(rig.strategy.fills.size(), 2u) << testing::PrintToString(orders);
  EXPECT_EQ(rig.strategy.fills.back().first, (closedAt - kStart) / kMs + 30);
}

TEST(BacktestReceiveOrders, FundingDueOnTheWayIsPaidAtItsTime)
{
  Rig rig(ways(10, 0, 0));
  VenueStack stack = VenueStack::binance_um_futures(7, 10'000.0);
  stack.executor().setSubmitAckLatency(0, 0);
  stack.funding() = FundingSchedule::tape({{at(15), 0.01}});
  rig.runner.setVenueStack(&stack);
  std::vector<double> equity;
  rig.strategy.onPrice = [&](SymbolId symbol, double price)
  {
    equity.push_back(stack.account().equity().toDouble());
    if (price == 100)
    {
      rig.strategy.emitMarketBuy(symbol, qty(1));
    }
  };
  Tape tape;
  // At 10 it buys, at 13 nothing is due, at 16 it is.
  tape.book(1, at(0), 99, 100).trade(1, at(3), 99).trade(1, at(6), 99);
  rig.runner.run(tape);
  ASSERT_EQ(equity.size(), 3u);
  EXPECT_NEAR(equity[2], equity[1] - 0.99, 1e-6);
}

// ── The same as without the mode ────────────────────────────────────

namespace
{

// A tape of two venues with all kinds of records, many of them in one moment.
// `step` is the longest time between two.
Tape mixedTape(uint32_t seed, int n, uint32_t step = 2, int64_t least = 0)
{
  std::mt19937 rng(seed);
  Tape tape;
  int64_t ms = 0;
  std::map<SymbolId, double> price{{1, 100}, {2, 50}, {3, 100}, {4, 50}};
  for (const auto& [symbol, p] : price)
  {
    tape.book(symbol, at(0), p - 0.1, p + 0.1);
  }
  for (int i = 0; i < n; ++i)
  {
    ms += least + static_cast<int64_t>(rng() % (step + 1));
    const SymbolId symbol = 1 + rng() % 4;
    double& p = price[symbol];
    p += (static_cast<int>(rng() % 21) - 10) * 0.01;
    switch (rng() % 8)
    {
      case 0:
        tape.book(symbol, at(ms), p - 0.1, p + 0.1);
        break;
      case 1:
      case 2:
        tape.book(symbol, at(ms), p - 0.05, p + 0.05, 0, replay::EventType::BookDelta);
        break;
      case 3:
        tape.book(symbol, at(ms), p - 0.02, p + 0.02, 0, replay::EventType::BookTop);
        break;
      case 4:
        tape.optionQuote(symbol, at(ms));
        break;
      default:
        tape.trade(symbol, at(ms), p, 0, 0.5, rng() % 2 == 0);
        break;
    }
  }
  return tape;
}

// Orders of every kind a strategy has, picked by what it has seen so far.
std::function<void(SymbolId, double)> busy(Watcher& strategy)
{
  return [&strategy, rng = std::mt19937(3), resting = std::vector<OrderId>{}](SymbolId symbol,
                                                                              double price) mutable
  {
    if (price < 2)
    {
      return;
    }
    const Quantity qty = Quantity::fromDouble(0.1 * (1 + rng() % 5));
    const Price near = Price::fromDouble(std::round(price * 100 + (rng() % 11) - 5) / 100);
    switch (rng() % 12)
    {
      case 0:
        strategy.emitMarketBuy(symbol, qty);
        break;
      case 1:
        strategy.emitMarketSell(symbol, qty);
        break;
      case 2:
      case 3:
        resting.push_back(strategy.emitLimitBuy(symbol, near, qty));
        break;
      case 4:
      case 5:
        resting.push_back(strategy.emitLimitSell(symbol, near, qty));
        break;
      case 6:
        if (!resting.empty())
        {
          strategy.emitCancel(resting[rng() % resting.size()]);
        }
        break;
      case 7:
        if (!resting.empty())
        {
          strategy.emitModify(resting[rng() % resting.size()], near, qty);
        }
        break;
      default:
        break;
    }
  };
}

struct Outcome
{
  Log log;
  std::vector<std::string> fills;
  double equity{0};
  double pnl{0};
};

enum class Venue
{
  BuiltIn,
  Stack,
  TrackedStack
};

Outcome outcome(const BacktestConfig& config, Venue venue, Tape tape, bool isPlain = true)
{
  Rig rig(config);
  // So thin that the run liquidates it.
  VenueStack stack = VenueStack::binance_um_futures(7, 400.0);
  stack.executor().setSubmitAckLatency(0, 0);
  if (isPlain)
  {
    stack.funding() = FundingSchedule::constant(kSec / 2, 0.001);
    stack.venue().scheduleOutage(at(900), 200 * kMs);
  }
  else
  {
  }
  if (venue != Venue::BuiltIn)
  {
    rig.runner.setVenueStack(&stack, venue == Venue::TrackedStack);
    if (config.strategyTime == StrategyTime::Exchange)
    {
      // Nothing lends the stack the runner's model.
      stack.executor().setLatencyModel(config.latency);
    }
  }
  rig.strategy.onPrice = busy(rig.strategy);
  const BacktestResult result = rig.runner.run(tape);
  Outcome out;
  out.log = rig.strategy.log;
  for (const Fill& fill : result.fills())
  {
    std::ostringstream text;
    text << fill.orderId << " " << fill.symbol << " " << fill.price.raw() << " "
         << fill.quantity.raw();
    if (isPlain)
    {
      text << " " << fill.timestampNs.raw();
    }
    // The run numbers the orders of its liquidations on from run to run.
    else if (fill.orderId >= OrderId{1} << 62)
    {
      text.str("liquidation " + std::to_string(fill.symbol));
    }
    out.fills.push_back(text.str());
  }
  out.equity = stack.account().equity().toDouble();
  out.pnl = result.computeStats().netPnl;
  return out;
}

}  // namespace

TEST(BacktestReceiveOrders, WithNoDelayARunIsTheSameBitForBit)
{
  for (const Venue venue : {Venue::BuiltIn, Venue::Stack, Venue::TrackedStack})
  {
    for (const uint32_t seed : {1u, 2u, 3u})
    {
      SCOPED_TRACE(testing::Message() << "venue " << static_cast<int>(venue) << " seed " << seed);
      const Outcome off = outcome({}, venue, mixedTape(seed, 4000));
      const Outcome on = outcome(Rig::receive(ways(0, 0, 0)), venue, mixedTape(seed, 4000));
      EXPECT_GT(off.fills.size(), 20u);
      EXPECT_EQ(off.fills, on.fills);
      EXPECT_EQ(off.log, on.log);
      EXPECT_EQ(off.equity, on.equity);
      EXPECT_EQ(off.pnl, on.pnl);
    }
  }
}

TEST(BacktestReceiveOrders, ADelayOfNothingIsAWayTooAndEndsTheSame)
{
  for (const Venue venue : {Venue::BuiltIn, Venue::Stack, Venue::TrackedStack})
  {
    for (const uint32_t seed : {1u, 2u, 3u})
    {
      SCOPED_TRACE(testing::Message() << "venue " << static_cast<int>(venue) << " seed " << seed);
      const Tape tape = mixedTape(seed, 4000, 2, 1);
      const Outcome off = outcome({}, venue, tape);
      const Outcome on =
          outcome(Rig::receive(std::make_shared<Delays>(std::deque<int64_t>{0})), venue, tape);
      EXPECT_EQ(off.fills, on.fills);
      EXPECT_EQ(off.equity, on.equity);
      EXPECT_EQ(off.pnl, on.pnl);
    }
  }
}

TEST(BacktestReceiveOrders, ConstantDelaysPutTheStrategyBehindAndChangeNothingElse)
{
  // A strategy 20.5 behind in records and reports whose requests take 15.25 is
  // one that sees all at once and whose requests take 35.75.
  const int64_t behind = 20 * kMs + kMs / 2;
  const int64_t there = 15 * kMs + kMs / 4;
  BacktestConfig late;
  late.latency = std::make_shared<ConstantLatency>(0, behind + there, 0);
  const BacktestConfig receive =
      Rig::receive(std::make_shared<ConstantLatency>(behind, there, behind));
  for (const Venue venue : {Venue::BuiltIn, Venue::Stack, Venue::TrackedStack})
  {
    for (const uint32_t seed : {1u, 2u, 3u, 4u, 5u, 6u})
    {
      SCOPED_TRACE(testing::Message() << "venue " << static_cast<int>(venue) << " seed " << seed);
      Tape tape = mixedTape(seed, 4000, 9);
      // Lets the last requests arrive, and is no price to trade at.
      tape.trade(1, at(1'000'000), 1);
      const Outcome off = outcome(late, venue, tape, false);
      const Outcome on = outcome(receive, venue, tape, false);
      EXPECT_GT(off.fills.size(), 20u);
      const auto apart = std::ranges::mismatch(off.fills, on.fills);
      EXPECT_TRUE(apart.in1 == off.fills.end() && apart.in2 == on.fills.end())
          << "fill " << apart.in1 - off.fills.begin() << " of " << off.fills.size() << ": "
          << (apart.in1 == off.fills.end() ? "none" : *apart.in1) << " and "
          << (apart.in2 == on.fills.end() ? "none" : *apart.in2);
    }
  }
}

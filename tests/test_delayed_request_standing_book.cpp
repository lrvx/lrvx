/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Which market a request with latency meets. One that is due before a book
// record meets the book that stood until then, and what it leaves working
// meets the new one. A print or a bar does not stand, and neither does a book
// from before an outage of the whole venue.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/strategy/strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
constexpr SymbolId OTHER = 2;

constexpr Feed kBookFeeds[] = {Feed::Book, Feed::TopOfBook};

// Unless a test says otherwise the market stands at 99/101 from 1 on, a
// request is sent at 3 and due at 5, and the next record comes at 9.
constexpr int64_t kSent = 3;
constexpr int64_t kLatency = 2;
constexpr int64_t kRecord = 9;

struct DelayedSimulator : Simulator
{
  DelayedSimulator() { latency(kLatency); }

  void latency(int64_t ns)
  {
    exec.setSubmitAckLatency(ns, 0);
    exec.setCancelAckLatency(ns, 0);
    exec.setReplaceAckLatency(ns, 0);
  }

  DelayedSimulator& at(int64_t ns)
  {
    Simulator::at(ns);
    return *this;
  }

  void quote(Feed feed, double bid, double ask)
  {
    feed == Feed::Book ? book(bid, ask) : topOfBook(bid, ask);
  }
  void stand(Feed feed = Feed::Book) { at(1).quote(feed, 99.0, 101.0); }
  // Away from the buyer: what 101 would have bought before is gone.
  void rise(Feed feed = Feed::Book) { at(kRecord).quote(feed, 102.0, 103.0); }
  // Towards the buyer: the offer comes down to what rests at 100.
  void fall(Feed feed = Feed::Book) { at(kRecord).quote(feed, 98.0, 99.5); }

  void bookOfOther(double bid, double ask)
  {
    const std::pmr::vector<BookLevel> bids{{Price::fromDouble(bid), Quantity::fromDouble(5.0)}};
    const std::pmr::vector<BookLevel> asks{{Price::fromDouble(ask), Quantity::fromDouble(5.0)}};
    exec.onBookUpdate(OTHER, bids, asks);
  }

  // Sent without latency, it waits for the next event of the market.
  void sendForTheNextEvent(const Order& order)
  {
    exec.setSubmitAckLatency(0, 0);
    const SimulatedExecutor::NextEventScope window(exec);
    exec.submitOrder(order);
  }

  // The best bid at every event of the given status.
  std::vector<double> bidsAt(OrderEventStatus status) const
  {
    std::vector<double> bids;
    for (const auto& [at, bid] : _bids)
    {
      if (at == status)
      {
        bids.push_back(bid);
      }
    }
    return bids;
  }
  void noteBids()
  {
    strategy = [this](const OrderEvent& ev)
    { _bids.emplace_back(ev.status, exec.bestBidPrice(SYM).toDouble()); };
  }

  void send(const Order& order, int64_t ns = kSent)
  {
    at(ns).exec.submitOrder(order);
    EXPECT_EQ(take(), Trail{"SUBMITTED " + std::to_string(order.id)});
  }

  // An order that is working before anything is delayed.
  void rest(const Order& order)
  {
    latency(0);
    exec.submitOrder(order);
    latency(kLatency);
    events.clear();
  }

  void outage(OutageType type, int64_t startNs, int64_t endNs, OnOutage policy = OnOutage::HOLD,
              double latencyMultiplier = 1.0)
  {
    exec.setVenueAvailability(&venue);
    venue.scheduleOutageEx(startNs, endNs - startNs, type, policy, 0, latencyMultiplier);
  }

  // The best prices: "99/101".
  std::string touch(SymbolId symbol = SYM) const
  {
    std::ostringstream text;
    text << exec.bestBidPrice(symbol).toDouble() << '/' << exec.bestAskPrice(symbol).toDouble();
    return text.str();
  }

  // The trail with the time stamped on every event: "9 FILLED 1 1@101 taker".
  Trail takeTimed()
  {
    Trail lines;
    for (const auto& ev : events)
    {
      lines.push_back(std::to_string(ev.exchangeTsNs.raw()) + " " + describe(ev));
    }
    events.clear();
    return lines;
  }

 private:
  std::vector<std::pair<OrderEventStatus, double>> _bids;
};

Order ofOther(Order order)
{
  order.symbol = OTHER;
  return order;
}

std::string lastOf(const DelayedSimulator& sim, OrderId id)
{
  const Trail trail = sim.trailOf(id);
  return trail.empty() ? "" : trail.back();
}

void throwOnFillOf(OrderId id, DelayedSimulator& sim)
{
  sim.strategy = [id](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::FILLED && ev.order.id == id)
    {
      throw std::runtime_error("the strategy gives up");
    }
  };
}

void onEveryBookFeed(const std::function<void(DelayedSimulator&, Feed)>& test)
{
  for (const Feed feed : kBookFeeds)
  {
    SCOPED_TRACE(nameOf(feed));
    DelayedSimulator sim;
    test(sim, feed);
  }
}
}  // namespace

// === Submits due before the record ===

TEST(DelayedRequestStandingBook, AMarketOrderTakesTheStandingBookWhateverRecordReplacesIt)
{
  for (const Feed standing : kBookFeeds)
  {
    for (const Feed next : kBookFeeds)
    {
      SCOPED_TRACE(std::string(nameOf(standing)) + ", then " + nameOf(next));
      DelayedSimulator sim;
      sim.stand(standing);
      sim.send(market(1, Side::BUY, 1.0));
      sim.exec.submitOrder(market(2, Side::SELL, 1.0));
      sim.take();
      sim.rise(next);
      EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@101 taker", "9 ACCEPTED 2",
                                        "9 FILLED 2 1@99 taker"}));
    }
  }
}

TEST(DelayedRequestStandingBook, AMarketOrderWalksTheStandingLadder)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.at(1).depth({{99.0, 5.0}}, {{101.0, 1.0}, {102.0, 1.0}, {103.0, 5.0}});
        sim.send(market(1, Side::BUY, 3.0));
        sim.at(kRecord).quote(feed, 109.0, 110.0);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 3@102 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AMarketOrderPaysTheLastTradeWhenTheStandingSideIsGone)
{
  for (const bool byATrade : {true, false})
  {
    SCOPED_TRACE(byATrade ? "a trade brings it in" : "a book does");
    DelayedSimulator sim;
    sim.stand();
    sim.at(2).trade(100.0, 1.0, Side::BUY);
    sim.rest(market(1, Side::BUY, 5.0));
    sim.take();
    sim.latency(kLatency);
    sim.send(market(2, Side::BUY, 1.0));
    sim.at(kRecord);
    byATrade ? sim.trade(100.5, 1.0, Side::BUY) : sim.book(102.0, 103.0);
    EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 2", byATrade ? "9 FILLED 2 1@100.5 taker" : "9 FILLED 2 1@100 taker"}));
  }
}

TEST(DelayedRequestStandingBook, AMarketOrderWalksTheDepthUnderTheStandingTop)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.at(1).depth({{99.0, 5.0}}, {{101.0, 1.0}, {102.0, 1.0}, {103.0, 5.0}});
        sim.at(2).topOfBook(99.0, 101.5, 5.0, 1.0);
        sim.send(market(1, Side::BUY, 2.0));
        sim.at(kRecord).quote(feed, 109.0, 110.0);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 2@101.75 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ALimitThatCrossesTheStandingBookTakesIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 102.0));
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ALimitThatRestsOnTheStandingBookIsAMakerForTheNextOne)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 100.0));
        sim.fall(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@100 maker"}));
      });
}

TEST(DelayedRequestStandingBook, ALimitThatNeitherBookReachesRests)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 97.0));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), Trail{"ACCEPTED 1"});
        EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
      });
}

TEST(DelayedRequestStandingBook, WhatAnIocLeavesOnTheStandingBookIsCanceled)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 101.0, TimeInForce::IOC));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
      });
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 100.0, TimeInForce::IOC));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "CANCELED 1"}));
      });
}

TEST(DelayedRequestStandingBook, AFokIsDecidedByTheStandingBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 5.0, 101.0, TimeInForce::FOK));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 5@101 taker"}));
      });
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 5.0, 100.0, TimeInForce::FOK));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "REJECTED 1 fok_not_fillable"}));
      });
}

TEST(DelayedRequestStandingBook, APostOnlyOrderIsRefusedOrTakenByTheStandingBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 101.0, TimeInForce::POST_ONLY));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "REJECTED 1 late_post_only_crossed"}));
      });
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 100.0, TimeInForce::POST_ONLY));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@100 maker"}));
      });
}

// The last print is past the trigger already, so the first record the order
// waits through fires it.
TEST(DelayedRequestStandingBook, AStopOrTakeProfitArrivesOnTheStandingBookAndFiresOnTheNextOne)
{
  for (const OrderType type : {OrderType::STOP_MARKET, OrderType::TAKE_PROFIT_MARKET})
  {
    onEveryBookFeed(
        [type](DelayedSimulator& sim, Feed feed)
        {
          std::vector<double> bidOnArrival;
          sim.strategy = [&](const OrderEvent& ev)
          {
            if (ev.status == OrderEventStatus::PENDING_TRIGGER)
            {
              bidOnArrival.push_back(sim.exec.bestBidPrice(SYM).toDouble());
            }
          };
          sim.stand();
          sim.at(2).trade(100.0, 1.0, Side::SELL);
          sim.send(conditional(1, type, Side::SELL, 1.0, 100.0));
          sim.fall(feed);
          EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 PENDING_TRIGGER 1", "9 TRIGGERED 1",
                                            "9 FILLED 1 1@98 taker"}));
          EXPECT_EQ(bidOnArrival, std::vector<double>{99.0});
        });
  }
}

TEST(DelayedRequestStandingBook, ATrailingStopStartsFromTheStandingTouch)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(trailing(1, Side::SELL, 1.0, 5.0));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "PENDING_TRIGGER 1"}));
        EXPECT_DOUBLE_EQ(sim.exec.orderAsRequested(1)->triggerPrice.toDouble(), 94.0);

        sim.at(10).trade(96.0, 1.0, Side::SELL);
        EXPECT_EQ(sim.take(), Trail{});
        sim.at(11).trade(94.0, 1.0, Side::SELL);
        EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1", "FILLED 1 1@94 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnIcebergThatRestsOnTheStandingBookShowsItsSlicesToTheNextOne)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(iceberg(1, Side::BUY, 4.0, 2.0, 100.0));
        sim.fall(feed);
        EXPECT_EQ(sim.take(),
                  (Trail{"ACCEPTED 1", "PARTIALLY_FILLED 1 2@100 maker", "FILLED 1 2@100 maker"}));
      });
}

TEST(DelayedRequestStandingBook, AnOrderThatRunsOutBeforeTheRecordIsNotFilledByIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(goodTill(limit(1, Side::BUY, 1.0, 100.0), 7));
        sim.fall(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 EXPIRED 1"}));
        EXPECT_DOUBLE_EQ(sim.filled(1), 0.0);
      });
}

TEST(DelayedRequestStandingBook, AnOrderThatRunsOutBeforeTheRecordTakesTheStandingBookBeforeThat)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(goodTill(limit(1, Side::BUY, 1.0, 101.0), 7));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnOrderThatRanOutBeforeItWasDueMeetsNoBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(goodTill(limit(1, Side::BUY, 1.0, 101.0), 4));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "EXPIRED 1"}));
      });
}

TEST(DelayedRequestStandingBook, AStandingBookWithoutAnOfferSellsNothing)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.at(1).depth({{99.0, 5.0}}, {});
        sim.send(limit(1, Side::BUY, 1.0, 101.0));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 maker"}));
      });
}

// === A delayed request is an instant one sent when it is due ===

namespace
{
struct NamedOrder
{
  const char* name;
  Order order;
};

std::vector<NamedOrder> ordersOfEveryKind()
{
  constexpr OrderId id = 1;
  constexpr Side buy = Side::BUY;
  constexpr Side sell = Side::SELL;
  return {
      {"market buy", market(id, buy, 2.0)},
      {"market sell", market(id, sell, 2.0)},
      {"market larger than the touch", market(id, buy, 7.0)},
      {"limit at the offer", limit(id, buy, 2.0, 101.0)},
      {"limit inside the spread", limit(id, buy, 2.0, 100.0)},
      {"limit at the bid", limit(id, buy, 2.0, 99.0)},
      {"limit behind the bid", limit(id, buy, 2.0, 97.0)},
      {"sell limit inside the spread", limit(id, sell, 2.0, 100.0)},
      {"ioc at the offer", limit(id, buy, 7.0, 101.0, TimeInForce::IOC)},
      {"ioc inside the spread", limit(id, buy, 2.0, 100.0, TimeInForce::IOC)},
      {"fok at the offer", limit(id, buy, 2.0, 101.0, TimeInForce::FOK)},
      {"fok inside the spread", limit(id, buy, 2.0, 100.0, TimeInForce::FOK)},
      {"post only inside the spread", limit(id, buy, 2.0, 100.0, TimeInForce::POST_ONLY)},
      {"iceberg inside the spread", iceberg(id, buy, 6.0, 2.0, 100.0)},
      {"iceberg at the offer", iceberg(id, buy, 6.0, 2.0, 101.0)},
      {"stop market", conditional(id, OrderType::STOP_MARKET, sell, 2.0, 96.0)},
      {"stop limit", conditional(id, OrderType::STOP_LIMIT, sell, 2.0, 96.0, 95.0)},
      {"take profit market", conditional(id, OrderType::TAKE_PROFIT_MARKET, sell, 2.0, 102.0)},
      {"take profit limit",
       conditional(id, OrderType::TAKE_PROFIT_LIMIT, sell, 2.0, 102.0, 101.0)},
      {"trailing stop", trailing(id, sell, 2.0, 3.0)},
      {"good till before the record", goodTill(limit(id, buy, 2.0, 100.0), 7)},
      {"good till after the record", goodTill(limit(id, buy, 2.0, 100.0), 11)},
  };
}

// The order reaches the venue at 5, either after a latency or at once, and
// lives through a book, prints on both sides and another book.
Trail playedFrom(const Order& order, bool delayed, Feed feed, bool rises)
{
  DelayedSimulator sim;
  sim.stand();
  if (!delayed)
  {
    sim.latency(0);
  }
  sim.at(delayed ? kSent : kSent + kLatency).exec.submitOrder(order);
  rises ? sim.rise(feed) : sim.fall(feed);
  sim.at(10).trade(96.0, 3.0, Side::SELL);
  sim.at(11).trade(104.0, 3.0, Side::BUY);
  sim.at(12).quote(feed, 99.0, 101.0);
  return sim.take();
}
}  // namespace

TEST(DelayedRequestStandingBook, ADelayedOrderLivesLikeAnInstantOneSentWhenItIsDue)
{
  for (const NamedOrder& kind : ordersOfEveryKind())
  {
    for (const Feed feed : kBookFeeds)
    {
      for (const bool rises : {true, false})
      {
        SCOPED_TRACE(std::string(kind.name) + ", " + nameOf(feed) + (rises ? ", up" : ", down"));
        EXPECT_EQ(playedFrom(kind.order, true, feed, rises),
                  playedFrom(kind.order, false, feed, rises));
      }
    }
  }
}

TEST(DelayedRequestStandingBook, ADelayedOrderIsMeasuredAgainstTheNewBookLikeAnInstantOne)
{
  const auto updatesOf = [](const Order& order, bool delayed, Feed feed)
  {
    DelayedSimulator sim;
    sim.exec.setQueueModel(QueueModel::FULL, 8);
    sim.exec.setQueuePositionMinChangeFraction(0.0);
    sim.stand();
    sim.latency(delayed ? kLatency : 0);
    sim.at(delayed ? kSent : kSent + kLatency).exec.submitOrder(order);
    sim.fall(feed);
    return std::pair{sim.queueUpdates.size(), sim.marketPositions.size()};
  };
  for (const NamedOrder& kind : ordersOfEveryKind())
  {
    for (const Feed feed : kBookFeeds)
    {
      SCOPED_TRACE(std::string(kind.name) + ", " + nameOf(feed));
      EXPECT_EQ(updatesOf(kind.order, true, feed), updatesOf(kind.order, false, feed));
    }
  }
}

// === Cancels and replaces due before the record ===

TEST(DelayedRequestStandingBook, ACancelDueBeforeABookThatWouldFillTheOrderWins)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 100.0));
        sim.at(kSent).exec.cancelOrder(1);
        sim.fall(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"3 PENDING_CANCEL 1", "9 CANCELED 1"}));
        EXPECT_DOUBLE_EQ(sim.filled(1), 0.0);
      });
}

TEST(DelayedRequestStandingBook, AnOrderCanceledBeforeTheRecordIsNotMeasuredAgainstIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.exec.setQueueModel(QueueModel::FULL, 8);
        sim.exec.setQueuePositionMinChangeFraction(0.0);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 99.0));
        sim.at(kSent).exec.cancelOrder(1);
        sim.queueUpdates.clear();
        sim.marketPositions.clear();
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 1", "CANCELED 1"}));
        EXPECT_EQ(sim.queueUpdates.size(), 0u);
        EXPECT_EQ(sim.marketPositions.size(), 0u);
      });
}

TEST(DelayedRequestStandingBook, AReplacementThatCrossesTheStandingBookTakesIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 98.0));
        sim.at(kSent).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 102.0));
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"3 REPLACE_SUBMITTED 1->2", "9 REPLACE_ACCEPTED 1->2",
                                          "9 REPLACED 1->2", "9 FILLED 2 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AReplacementThatRestsOnTheStandingBookIsAMakerForTheNextOne)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 98.0));
        sim.at(kSent).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 100.0));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"REPLACE_SUBMITTED 1->2", "REPLACE_ACCEPTED 1->2",
                                     "REPLACED 1->2", "FILLED 2 1@100 maker"}));
      });
}

TEST(DelayedRequestStandingBook, AnOrderReplacedAwayBeforeTheRecordIsNotFilledByIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 100.0));
        sim.at(kSent).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 97.0));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"REPLACE_SUBMITTED 1->2", "REPLACE_ACCEPTED 1->2",
                                     "REPLACED 1->2"}));
        EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
      });
}

TEST(DelayedRequestStandingBook, ARequestAboutAnOrderOnItsWayMeetsTheStandingBookBehindIt)
{
  for (const int64_t ackNs : {0, 2})
  {
    SCOPED_TRACE(ackNs);
    onEveryBookFeed(
        [ackNs](DelayedSimulator& sim, Feed feed)
        {
          sim.exec.setReplaceAckLatency(ackNs, 0);
          sim.stand();
          sim.send(limit(1, Side::BUY, 1.0, 98.0));
          sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 102.0));
          sim.rise(feed);
          EXPECT_EQ(sim.take(), (Trail{"REPLACE_SUBMITTED 1->2", "ACCEPTED 1",
                                       "REPLACE_ACCEPTED 1->2", "REPLACED 1->2",
                                       "FILLED 2 1@101 taker"}));
        });
    onEveryBookFeed(
        [ackNs](DelayedSimulator& sim, Feed feed)
        {
          sim.exec.setCancelAckLatency(ackNs, 0);
          sim.noteBids();
          sim.stand();
          sim.send(limit(1, Side::BUY, 1.0, 98.0));
          sim.exec.cancelOrder(1);
          sim.rise(feed);
          EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 1", "ACCEPTED 1", "CANCELED 1"}));
          EXPECT_EQ(sim.bidsAt(OrderEventStatus::CANCELED), std::vector<double>{99.0});
        });
  }
}

// === Several requests ===

TEST(DelayedRequestStandingBook, RequestsAreCarriedOutInTheOrderTheyAreDue)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.at(1).depth({{99.0, 5.0}}, {{101.0, 1.0}, {102.0, 1.0}});
        sim.latency(4);
        sim.send(market(1, Side::BUY, 1.0), 2);  // due at 6
        sim.latency(1);
        sim.send(market(2, Side::BUY, 1.0), 3);  // due at 4
        sim.at(kRecord).quote(feed, 109.0, 110.0);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 2", "FILLED 2 1@101 taker", "ACCEPTED 1",
                                     "FILLED 1 1@102 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ACancelDueAfterAReplacementThatTookTheStandingBookIsLate)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 98.0));
        sim.at(3).exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 101.0));
        sim.at(4).exec.cancelOrder(1);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(),
                  (Trail{"3 REPLACE_SUBMITTED 1->1", "4 PENDING_CANCEL 1",
                         "9 REPLACE_ACCEPTED 1->1", "9 REPLACED 1->1", "9 FILLED 1 1@101 taker",
                         "9 REJECTED 1 late_cancel_after_fill"}));
      });
}

TEST(DelayedRequestStandingBook, ARequestDueAtTheTimeOfTheRecordMeetsTheNewBook)
{
  struct Case
  {
    int64_t dueNs;
    const char* fill;
  };
  for (const Case& c : {Case{8, "9 FILLED 1 1@101 taker"}, Case{9, "9 FILLED 1 1@103 taker"},
                        Case{10, "12 FILLED 1 1@103 taker"}, Case{12, "12 FILLED 1 1@106 taker"}})
  {
    SCOPED_TRACE(c.dueNs);
    onEveryBookFeed(
        [&c](DelayedSimulator& sim, Feed feed)
        {
          sim.stand();
          sim.latency(c.dueNs - kSent);
          sim.send(market(1, Side::BUY, 1.0));
          sim.rise(feed);
          sim.at(12).quote(feed, 105.0, 106.0);
          const Trail trail = sim.takeTimed();
          ASSERT_EQ(trail.size(), 2u);
          EXPECT_EQ(trail[1], c.fill);
        });
  }
}

TEST(DelayedRequestStandingBook, OneRecordPartsTheRequestsDueBeforeItFromThoseDueAtIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.latency(5);
        sim.send(market(1, Side::BUY, 1.0), 3);  // due at 8
        sim.send(market(2, Side::BUY, 1.0), 4);  // due at 9
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@101 taker", "9 ACCEPTED 2",
                                          "9 FILLED 2 1@103 taker"}));
      });
}

// === Records of another symbol ===

TEST(DelayedRequestStandingBook, ARecordOfAnotherSymbolInBetweenDoesNotChangeTheFill)
{
  for (const bool inBetween : {false, true})
  {
    SCOPED_TRACE(inBetween);
    onEveryBookFeed(
        [inBetween](DelayedSimulator& sim, Feed feed)
        {
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));
          if (inBetween)
          {
            sim.at(7).bookOfOther(199.0, 201.0);
          }
          sim.rise(feed);
          const std::string time = inBetween ? "7" : "9";
          EXPECT_EQ(sim.takeTimed(),
                    (Trail{time + " ACCEPTED 1", time + " FILLED 1 1@101 taker"}));
        });
  }
}

TEST(DelayedRequestStandingBook, ARecordCarriesOutTheRequestsOfEverySymbolInTheOrderTheyAreDue)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.at(1).depth({{99.0, 5.0}}, {{101.0, 1.0}, {102.0, 1.0}});
        sim.bookOfOther(199.0, 201.0);
        sim.send(market(1, Side::BUY, 1.0), 2);
        sim.send(ofOther(market(2, Side::BUY, 1.0)), 3);
        sim.send(market(3, Side::BUY, 1.0), 4);
        sim.at(kRecord).quote(feed, 109.0, 110.0);
        EXPECT_EQ(sim.take(),
                  (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker", "ACCEPTED 2", "FILLED 2 1@201 taker",
                         "ACCEPTED 3", "FILLED 3 1@102 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ARequestOfAnotherSymbolIsCarriedOutBeforeTheRecordToo)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          }
        };
        sim.stand();
        sim.bookOfOther(199.0, 201.0);
        sim.send(ofOther(market(1, Side::BUY, 1.0)));
        sim.exec.setSubmitAckLatency(0, 0);
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@201 taker", "SUBMITTED 2",
                                     "ACCEPTED 2", "FILLED 2 1@101 taker"}));
      });
}

// === The queue ===

TEST(DelayedRequestStandingBook, AnOrderJoinsTheQueueOfTheStandingLevel)
{
  struct Case
  {
    double nextQty;   // at the level of the order, in the new book
    double printQty;  // what the print sells there
  };
  // Three lots stand when the order joins. Lots that come later are behind it,
  // and lots that leave the level were ahead of it.
  for (const Case& c : {Case{10.0, 3.5}, Case{2.0, 2.5}})
  {
    for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
    {
      SCOPED_TRACE(std::string(modelName(model)) + ", " + std::to_string(c.nextQty));
      onEveryBookFeed(
          [&](DelayedSimulator& sim, Feed feed)
          {
            sim.exec.setQueueModel(model, 8);
            sim.at(1).book(100.0, 102.0, 3.0);
            sim.send(limit(1, Side::BUY, 1.0, 100.0));
            sim.at(kRecord);
            feed == Feed::Book ? sim.book(100.0, 102.0, c.nextQty)
                               : sim.topOfBook(100.0, 102.0, c.nextQty);
            EXPECT_EQ(sim.take(), Trail{"ACCEPTED 1"});

            sim.at(10).trade(100.0, c.printQty, Side::SELL);
            EXPECT_EQ(sim.take(), Trail{"PARTIALLY_FILLED 1 0.5@100 maker"});
          });
    }
  }
}

// === Without a standing book ===

TEST(DelayedRequestStandingBook, ARequestDueBeforeTheFirstBookMeetsThatBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ATouchThatIsAPrintOrABarDoesNotStand)
{
  for (const Feed touch : {Feed::Trade, Feed::Bar})
  {
    SCOPED_TRACE(nameOf(touch));
    onEveryBookFeed(
        [touch](DelayedSimulator& sim, Feed feed)
        {
          sim.at(1).feed(touch, 100.0);
          sim.send(market(1, Side::BUY, 1.0));
          sim.rise(feed);
          EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
        });
  }
}

TEST(DelayedRequestStandingBook, ABarAfterTheBookTakesItsPlace)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.at(2).bar(100.0);
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, APrintAfterTheBookLeavesItStanding)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.at(2).trade(100.5, 1.0, Side::BUY);
        sim.send(market(1, Side::BUY, 1.0));
        sim.at(4).trade(100.7, 1.0, Side::BUY);
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ABookOfAnotherSymbolDoesNotStandForThisOne)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.at(1).bookOfOther(199.0, 201.0);
        sim.send(limit(1, Side::BUY, 1.0, 104.0));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ABookFromBeforeAResetDoesNotStand)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.exec.reset();
        sim.clock.reset();
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@103 taker"}));
      });
}

// === Prints and bars that carry a request out ===

TEST(DelayedRequestStandingBook, WithoutABookARequestMeetsTheFirstPrintOrBarFromItsDueTimeOn)
{
  for (const Feed feed : {Feed::Trade, Feed::Bar})
  {
    SCOPED_TRACE(nameOf(feed));
    DelayedSimulator sim;
    sim.at(1).feed(feed, 100.0);
    sim.send(market(1, Side::BUY, 1.0));
    sim.at(4).feed(feed, 101.0);
    EXPECT_EQ(sim.take(), Trail{});
    sim.at(7).feed(feed, 102.0);
    sim.at(9).feed(feed, 103.0);
    EXPECT_EQ(sim.takeTimed(), (Trail{"7 ACCEPTED 1", "7 FILLED 1 1@102 taker"}));
  }
}

TEST(DelayedRequestStandingBook, APrintCarriesARequestOutOnTheBookThatStands)
{
  DelayedSimulator sim;
  sim.stand();
  sim.send(market(1, Side::BUY, 1.0));
  sim.at(7).trade(100.5, 1.0, Side::BUY);
  EXPECT_EQ(sim.takeTimed(), (Trail{"7 ACCEPTED 1", "7 FILLED 1 1@101 taker"}));
}

TEST(DelayedRequestStandingBook, ABarCarriesARequestOutAtItsOwnPrice)
{
  DelayedSimulator sim;
  sim.stand();
  sim.send(market(1, Side::BUY, 1.0));
  sim.at(7).bar(105.0);
  EXPECT_EQ(sim.takeTimed(), (Trail{"7 ACCEPTED 1", "7 FILLED 1 1@105 taker"}));
}

TEST(DelayedRequestStandingBook, ATrailingStopThatAPrintCarriesOutStartsFromThatPrint)
{
  DelayedSimulator sim;
  sim.stand();
  sim.send(trailing(1, Side::SELL, 1.0, 5.0));
  sim.at(7).trade(100.5, 1.0, Side::BUY);
  EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "PENDING_TRIGGER 1"}));
  EXPECT_DOUBLE_EQ(sim.exec.orderAsRequested(1)->triggerPrice.toDouble(), 95.5);
}

// === Outages of the whole venue ===

namespace
{
struct Window
{
  OutageType type;
  int64_t startNs;
  int64_t endNs;
};

struct OutageCase
{
  const char* name;
  int64_t dueNs;
  std::vector<Window> outages;
};

constexpr OutageType kVenueDown[] = {OutageType::Total, OutageType::WrongSideRecovery};

// Stands at 99/101 from 1 on, buys at the market, and gets the record of 9.
void expectFill(const std::vector<OutageCase>& cases, const std::string& fill)
{
  for (const OutageCase& c : cases)
  {
    SCOPED_TRACE(c.name);
    onEveryBookFeed(
        [&](DelayedSimulator& sim, Feed feed)
        {
          for (const Window& w : c.outages)
          {
            sim.outage(w.type, w.startNs, w.endNs);
          }
          sim.stand();
          sim.latency(c.dueNs - kSent);
          sim.send(market(1, Side::BUY, 1.0));
          sim.rise(feed);
          EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 " + fill}));
        });
  }
}
}  // namespace

TEST(DelayedRequestStandingBook, ARequestDueAfterTheVenueWentDownMeetsTheFirstBookAfterThat)
{
  for (const OutageType type : kVenueDown)
  {
    SCOPED_TRACE(static_cast<int>(type));
    expectFill({{"due while it is down", 5, {{type, 4, 7}}},
                {"due when it is back", 5, {{type, 4, 5}}},
                {"due after it is back", 7, {{type, 4, 5}}},
                {"down until the record", 5, {{type, 4, 9}}}},
               "1@103 taker");
  }
}

TEST(DelayedRequestStandingBook, ARequestDueBeforeTheVenueWentDownTakesTheStandingBook)
{
  for (const OutageType type : kVenueDown)
  {
    SCOPED_TRACE(static_cast<int>(type));
    expectFill({{"back before the record", 5, {{type, 6, 8}}},
                {"still down at the record", 5, {{type, 6, 20}}},
                {"goes down at the record", 5, {{type, 9, 20}}}},
               "1@101 taker");
  }
}

TEST(DelayedRequestStandingBook, AnOutageBeforeTheStandingBookDoesNotMatter)
{
  for (const OutageType type : kVenueDown)
  {
    SCOPED_TRACE(static_cast<int>(type));
    onEveryBookFeed(
        [type](DelayedSimulator& sim, Feed feed)
        {
          sim.outage(type, 1, 2);
          sim.at(0).book(89.0, 91.0);
          sim.at(2).book(99.0, 101.0);
          sim.send(market(1, Side::BUY, 1.0));
          sim.rise(feed);
          EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
        });
  }
}

TEST(DelayedRequestStandingBook, TheFirstBookAfterAnOutageStandsAgain)
{
  for (const OutageType type : kVenueDown)
  {
    SCOPED_TRACE(static_cast<int>(type));
    onEveryBookFeed(
        [type](DelayedSimulator& sim, Feed feed)
        {
          sim.outage(type, 4, 5);
          sim.stand();
          sim.latency(8);
          sim.send(market(1, Side::BUY, 1.0), 3);  // due at 11
          sim.rise(feed);
          EXPECT_EQ(sim.take(), Trail{});
          sim.at(14).quote(feed, 105.0, 106.0);
          EXPECT_EQ(sim.takeTimed(), (Trail{"14 ACCEPTED 1", "14 FILLED 1 1@103 taker"}));
        });
  }
}

TEST(DelayedRequestStandingBook, AnOutageTakesTheBooksOfEverySymbolAwayUntilTheirNextOnes)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 5);
        sim.stand();
        sim.bookOfOther(199.0, 201.0);
        sim.at(2).bookOfOther(198.0, 202.0);
        sim.send(market(1, Side::BUY, 1.0));  // due at 5
        sim.latency(8);
        sim.send(market(2, Side::BUY, 1.0));  // due at 11
        sim.rise(feed);
        sim.at(14).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker",
                                          "14 ACCEPTED 2", "14 FILLED 2 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnOutageDeclaredWhileItIsOnTakesTheBookAway)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.exec.setVenueAvailability(&sim.venue);
        sim.stand();
        sim.latency(5);
        sim.send(market(1, Side::BUY, 1.0));  // due at 8
        sim.at(5).trade(100.0, 1.0, Side::BUY);
        sim.venue.scheduleOutageEx(4, 3, OutageType::Total, OnOutage::HOLD, 0, 1.0);
        sim.at(6).quote(feed, 104.0, 105.0);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ABookStandsAfterAResetAlthoughAnOutageCameBeforeIt)
{
  for (const bool fromTheStart : {false, true})
  {
    SCOPED_TRACE(fromTheStart ? "the clock starts over" : "the clock goes on");
    onEveryBookFeed(
        [fromTheStart](DelayedSimulator& sim, Feed feed)
        {
          sim.outage(OutageType::Total, 2, 3);
          sim.stand();
          sim.at(4).trade(100.0, 1.0, Side::BUY);
          sim.exec.reset();
          sim.exec.setVenueAvailability(nullptr);
          if (fromTheStart)
          {
            sim.clock.reset();
          }
          sim.at(fromTheStart ? 1 : 5).quote(feed, 99.0, 101.0);
          sim.send(market(1, Side::BUY, 1.0), 6);  // due at 8
          sim.rise(feed);
          EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@101 taker"}));
        });
  }
}

TEST(DelayedRequestStandingBook, AnOutageOfTheRunBeforeSaysNothingAboutTheNextOne)
{
  for (const OnOutage policy : {OnOutage::HOLD, OnOutage::CANCEL_ALL})
  {
    SCOPED_TRACE(policy == OnOutage::HOLD ? "hold" : "cancel all");
    onEveryBookFeed(
        [policy](DelayedSimulator& sim, Feed feed)
        {
          sim.outage(OutageType::Total, 60, 70);
          sim.stand();
          sim.at(80).trade(100.0, 1.0, Side::BUY);
          sim.exec.reset();
          sim.clock.reset();

          sim.exec.setVenueAvailability(nullptr);
          sim.stand(feed);
          sim.latency(5);
          sim.send(market(1, Side::BUY, 1.0), 2);  // due at 7
          sim.at(4);
          VenueAvailability venue;
          venue.scheduleOutageEx(3, 3, OutageType::Total, policy, 0, 1.0);
          sim.exec.setVenueAvailability(&venue);
          sim.rise(feed);
          EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@103 taker"}));
          sim.exec.setVenueAvailability(nullptr);
        });
  }
}

TEST(DelayedRequestStandingBook, ABookTheOutageSwallowedDoesNotStand)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 7);
        sim.stand();
        sim.latency(5);
        sim.send(market(1, Side::BUY, 1.0));  // due at 8
        sim.at(6).quote(feed, 104.0, 105.0);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ARequestSentAfterTheOutageMeetsTheFirstBookAfterIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 5);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0), 6);  // due at 8
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

// === Nothing but a price from after the outage ends the wait ===

namespace
{
struct OtherRecord
{
  const char* name;
  std::function<void(DelayedSimulator&)> come;
};

// None of them says what this symbol is worth after the outage.
const std::vector<OtherRecord>& recordsWithoutABook()
{
  static const std::vector<OtherRecord> records{
      {"a print", [](DelayedSimulator& sim)
       { sim.trade(100.5, 1.0, Side::BUY); }},
      {"a print of another symbol", [](DelayedSimulator& sim)
       { sim.exec.onTrade(OTHER, Price::fromDouble(50.0), Quantity::fromDouble(1.0), true); }},
      {"a bar of another symbol", [](DelayedSimulator& sim)
       { sim.exec.onBar(OTHER, Price::fromDouble(50.0)); }},
      {"a book of another symbol", [](DelayedSimulator& sim)
       { sim.bookOfOther(199.0, 201.0); }},
  };
  return records;
}

// The venue is down from 4 to 5, `record` comes at 7 and the first book at 9.
void afterAnOutage(const std::function<void(DelayedSimulator&)>& send, const Trail& atTheRecord,
                   const Trail& atTheBook)
{
  for (const OutageType type : kVenueDown)
  {
    for (const OtherRecord& record : recordsWithoutABook())
    {
      SCOPED_TRACE(std::string(record.name) + ", outage type " +
                   std::to_string(static_cast<int>(type)));
      onEveryBookFeed(
          [&](DelayedSimulator& sim, Feed feed)
          {
            sim.outage(type, 4, 5);
            sim.stand();
            send(sim);
            sim.take();
            record.come(sim.at(7));
            EXPECT_EQ(sim.takeTimed(), atTheRecord);
            sim.rise(feed);
            EXPECT_EQ(sim.takeTimed(), atTheBook);
          });
    }
  }
}
}  // namespace

TEST(DelayedRequestStandingBook, AfterAnOutageAnOrderWaitsForTheBookWhateverComesBeforeIt)
{
  const Trail taken{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"};
  for (const int64_t dueNs : {5, 6, 7, 8})
  {
    SCOPED_TRACE("due at " + std::to_string(dueNs));
    afterAnOutage(
        [dueNs](DelayedSimulator& sim)
        {
          sim.latency(dueNs - kSent);
          sim.send(market(1, Side::BUY, 1.0));
        },
        {}, taken);
  }
  // Sent when the outage is over.
  afterAnOutage([](DelayedSimulator& sim)
                {
                  sim.latency(1);
                  sim.send(market(1, Side::BUY, 1.0), 6); },
                {}, taken);
}

TEST(DelayedRequestStandingBook, AfterAnOutageASymbolThatHadNoBookDoesNotWaitForOne)
{
  for (const OutageType type : kVenueDown)
  {
    SCOPED_TRACE(static_cast<int>(type));
    const auto afterThePrint = [type](const std::function<void(DelayedSimulator&)>& record)
    {
      DelayedSimulator sim;
      sim.outage(type, 4, 5);
      sim.at(1).trade(100.0, 1.0, Side::BUY);
      sim.send(market(1, Side::BUY, 1.0));  // due at 5
      record(sim.at(7));
      return sim.takeTimed();
    };
    EXPECT_EQ(afterThePrint([](DelayedSimulator& sim)
                            { sim.trade(105.0, 1.0, Side::BUY); }),
              (Trail{"7 ACCEPTED 1", "7 FILLED 1 1@105 taker"}));
    EXPECT_EQ(afterThePrint([](DelayedSimulator& sim)
                            { sim.bar(106.0); }),
              (Trail{"7 ACCEPTED 1", "7 FILLED 1 1@106 taker"}));
    // As without an outage: the last price of its own symbol.
    EXPECT_EQ(afterThePrint([](DelayedSimulator& sim)
                            { sim.bookOfOther(199.0, 201.0); }),
              (Trail{"7 ACCEPTED 1", "7 FILLED 1 1@100 taker"}));
  }
}

TEST(DelayedRequestStandingBook, AfterAnOutageEveryOrderTypeMeetsTheFirstBook)
{
  struct Case
  {
    const char* name;
    Order order;
    Trail atTheBook;  // 102/103; the one before the outage was 99/101
  };
  const std::vector<Case> cases{
      {"a limit the old book would have filled", limit(1, Side::BUY, 1.0, 102.5), {"9 ACCEPTED 1"}},
      {"a limit the new book fills", limit(1, Side::SELL, 1.0, 101.5), {"9 ACCEPTED 1", "9 FILLED 1 1@102 taker"}},
      {"post-only over the old ask", limit(1, Side::BUY, 1.0, 102.0, TimeInForce::POST_ONLY), {"9 ACCEPTED 1"}},
      {"post-only under the new bid", limit(1, Side::SELL, 1.0, 101.5, TimeInForce::POST_ONLY), {"9 ACCEPTED 1", "9 REJECTED 1 late_post_only_crossed"}},
      {"immediate or cancel", limit(1, Side::BUY, 1.0, 102.0, TimeInForce::IOC), {"9 ACCEPTED 1", "9 CANCELED 1"}},
      {"a stop", conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0), {"9 ACCEPTED 1", "9 PENDING_TRIGGER 1"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    afterAnOutage([&](DelayedSimulator& sim)
                  { sim.send(c.order); },
                  {}, c.atTheBook);
  }
}

TEST(DelayedRequestStandingBook, ARecordTheStaleBookHidesDoesNotEndTheWaitAfterAnOutage)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 5);
        sim.outage(OutageType::StaleBook, 5, 8);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));  // due at 5
        sim.at(7).quote(feed, 104.0, 105.0);
        EXPECT_EQ(sim.take(), Trail{});
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ABarAfterAnOutageCarriesARequestOutAtItsOwnPrice)
{
  DelayedSimulator sim;
  sim.outage(OutageType::Total, 4, 5);
  sim.stand();
  sim.send(market(1, Side::BUY, 1.0));
  sim.at(7).bar(105.0);
  EXPECT_EQ(sim.takeTimed(), (Trail{"7 ACCEPTED 1", "7 FILLED 1 1@105 taker"}));
}

TEST(DelayedRequestStandingBook, WhatWaitsForABookAfterAnOutageDoesNotHoldAnotherSymbol)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 5);
        sim.stand();
        sim.bookOfOther(199.0, 201.0);
        sim.send(market(1, Side::BUY, 1.0));           // due at 5
        sim.send(ofOther(market(2, Side::BUY, 1.0)));  // due at 5
        sim.latency(4);
        sim.send(ofOther(market(3, Side::BUY, 1.0)));  // due at 7
        sim.at(6).bookOfOther(209.0, 211.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"6 ACCEPTED 2", "6 FILLED 2 1@211 taker"}));
        sim.at(8).bookOfOther(219.0, 221.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"8 ACCEPTED 3", "8 FILLED 3 1@211 taker"}));
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

// At 7 its own price trades, and by then it is off the venue.
TEST(DelayedRequestStandingBook, AfterAnOutageACancelIsCarriedOutByTheFirstRecord)
{
  for (const bool all : {false, true})
  {
    SCOPED_TRACE(all ? "cancel all" : "cancel");
    afterAnOutage(
        [all](DelayedSimulator& sim)
        {
          sim.rest(limit(1, Side::BUY, 1.0, 100.5));
          sim.at(kSent);
          all ? sim.exec.cancelAllOrders(SYM) : sim.exec.cancelOrder(1);
        },
        {"7 CANCELED 1"}, {});
  }
}

TEST(DelayedRequestStandingBook, AfterAnOutageAReplaceWaitsForTheBook)
{
  afterAnOutage(
      [](DelayedSimulator& sim)
      {
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 102.5));
      },
      {}, {"9 REPLACE_ACCEPTED 1->2", "9 REPLACED 1->2"});
}

TEST(DelayedRequestStandingBook, AReplaceDueAsTheVenueGoesDownTakesTheStandingBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 5, 6);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.latency(kLatency);
        sim.at(kSent).exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 110.0));  // due at 5
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 REPLACE_ACCEPTED 1->1", "9 REPLACED 1->1", "9 FILLED 1 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AfterAnOutageACancelDoesNotOvertakeAnEarlierRequestAboutItsOrder)
{
  // The order itself is on its way.
  afterAnOutage(
      [](DelayedSimulator& sim)
      {
        sim.send(limit(1, Side::BUY, 1.0, 100.5));
        sim.exec.cancelOrder(1);
      },
      {}, {"9 ACCEPTED 1", "9 CANCELED 1"});
  // The new price is, and due at 5; the cancel is due at 6.
  afterAnOutage(
      [](DelayedSimulator& sim)
      {
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 91.0));
        sim.exec.setCancelAckLatency(3, 0);
        sim.exec.cancelOrder(1);
      },
      {}, {"9 REPLACE_ACCEPTED 1->1", "9 REPLACED 1->1", "9 CANCELED 1"});
  // Both due at 5, the replace sent first.
  afterAnOutage(
      [](DelayedSimulator& sim)
      {
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 91.0));
        sim.exec.cancelOrder(1);
      },
      {}, {"9 REPLACE_ACCEPTED 1->1", "9 REPLACED 1->1", "9 CANCELED 1"});
}

TEST(DelayedRequestStandingBook, AfterAnOutageACancelGoesAheadOfALaterRequestAboutItsOrder)
{
  // The cancel is due at 5, the replace at 6.
  afterAnOutage(
      [](DelayedSimulator& sim)
      {
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.exec.setReplaceAckLatency(3, 0);
        sim.at(kSent).exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 91.0));
        sim.exec.cancelOrder(1);
      },
      {"7 CANCELED 1", "7 REPLACE_REJECTED 1 unknown_order"}, {});
  // What waits is about another order.
  afterAnOutage(
      [](DelayedSimulator& sim)
      {
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.rest(limit(2, Side::BUY, 1.0, 89.0));
        sim.at(kSent).exec.replaceOrder(2, limit(2, Side::BUY, 1.0, 88.0));
        sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 87.0));
        sim.exec.cancelOrder(1);
      },
      {"7 CANCELED 1"}, {"9 REPLACE_ACCEPTED 2->2", "9 REPLACED 2->2", "9 ACCEPTED 3"});
}

// The order waited for this book and the cancel for any record.
TEST(DelayedRequestStandingBook, WhatTheFirstBookAfterAnOutageCarriesOutGoesInTheOrderItWasDue)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 5);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.send(market(2, Side::BUY, 1.0));  // due at 5
        sim.exec.setCancelAckLatency(3, 0);
        sim.exec.cancelOrder(1);  // due at 6
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 2", "9 FILLED 2 1@103 taker", "9 CANCELED 1"}));
      });
}

TEST(DelayedRequestStandingBook, AnOrderThatRunsOutBeforeTheFirstBookAfterAnOutageIsNotFilledByIt)
{
  // The deadline is 8, the book of 9 would fill it.
  afterAnOutage([](DelayedSimulator& sim)
                { sim.send(goodTill(limit(1, Side::BUY, 1.0, 110.0), 8)); },
                {}, {"9 ACCEPTED 1", "9 EXPIRED 1"});
  afterAnOutage([](DelayedSimulator& sim)
                { sim.send(goodTill(limit(1, Side::BUY, 1.0, 110.0), 9)); },
                {}, {"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"});
  afterAnOutage(
      [](DelayedSimulator& sim)
      {
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.replaceOrder(1, goodTill(limit(1, Side::BUY, 1.0, 110.0), 8));
      },
      {}, {"9 REPLACE_ACCEPTED 1->1", "9 REPLACED 1->1", "9 EXPIRED 1"});
}

TEST(DelayedRequestStandingBook, AnOrderThatRunsOutBeforeTheFirstBookOfTheRunIsNotFilledByIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.at(1).bookOfOther(199.0, 201.0);
        sim.latency(kLatency);
        sim.send(goodTill(limit(1, Side::BUY, 1.0, 110.0), 8));
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 EXPIRED 1"}));
      });
}

TEST(DelayedRequestStandingBook, AnOrderDueBeforeTheVenueWentDownIsWorkingWhenItsOrdersAreCanceled)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 6, 8, OnOutage::CANCEL_ALL);
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 100.0));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "CANCELED 1"}));
      });
}

TEST(DelayedRequestStandingBook, AfterSeveralOutagesOfTheVenueTheOldBookIsGone)
{
  constexpr OutageType total = OutageType::Total;
  constexpr OutageType wrongSide = OutageType::WrongSideRecovery;
  expectFill({{"due between them", 6, {{total, 4, 5}, {wrongSide, 7, 8}}},
              {"due as the second begins", 7, {{total, 4, 5}, {total, 7, 8}}},
              {"due between the last two", 7, {{total, 4, 5}, {total, 5, 6}, {total, 8, 9}}},
              {"due after both", 8, {{total, 4, 5}, {wrongSide, 6, 7}}},
              {"due in the second", 7, {{total, 4, 5}, {total, 6, 8}}},
              {"overlapping, due in both", 6, {{total, 4, 7}, {wrongSide, 5, 8}}},
              {"overlapping, due after the first", 7, {{total, 4, 6}, {wrongSide, 5, 8}}},
              {"one inside the other, due after both", 8, {{total, 4, 7}, {wrongSide, 5, 6}}}},
             "1@103 taker");
}

TEST(DelayedRequestStandingBook, ARequestDueBeforeTheFirstOfSeveralOutagesTakesTheStandingBook)
{
  constexpr OutageType total = OutageType::Total;
  constexpr OutageType wrongSide = OutageType::WrongSideRecovery;
  expectFill({{"one after the other", 5, {{total, 6, 7}, {wrongSide, 7, 8}}},
              {"overlapping", 5, {{total, 6, 8}, {wrongSide, 7, 20}}}},
             "1@101 taker");
}

TEST(DelayedRequestStandingBook, ASecondOutageThatIsStillOnDoesNotBringTheOldBookBack)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 5);
        sim.outage(OutageType::Total, 7, 12);
        sim.stand();
        sim.latency(3);
        sim.send(market(1, Side::BUY, 1.0));  // due at 6
        sim.rise(feed);
        EXPECT_EQ(sim.take(), Trail{});
        sim.at(14).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"14 ACCEPTED 1", "14 FILLED 1 1@106 taker"}));
      });
}

// No record came while they lasted.
TEST(DelayedRequestStandingBook, OutagesThatWereDeclaredAfterTheyBeganTakeTheBookAway)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        const auto declare = [&](int64_t startNs, int64_t endNs)
        { sim.venue.scheduleOutageEx(startNs, endNs - startNs, OutageType::Total, OnOutage::HOLD, 0, 1.0); };
        sim.exec.setVenueAvailability(&sim.venue);
        sim.stand();
        sim.latency(3);
        sim.send(market(1, Side::BUY, 1.0), 3);  // due at 6
        sim.latency(5);
        sim.send(market(2, Side::BUY, 1.0), 3);  // due at 8
        sim.at(5).trade(100.0, 1.0, Side::BUY);
        declare(4, 7);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker",
                                          "9 ACCEPTED 2", "9 FILLED 2 1@103 taker"}));
        sim.send(market(3, Side::BUY, 1.0), 9);  // due at 14
        sim.at(11).trade(100.0, 1.0, Side::BUY);
        declare(10, 13);
        sim.at(15).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"15 ACCEPTED 3", "15 FILLED 3 1@106 taker"}));
      });
}

// The first outage is only known from 6 on. The second takes nothing the first
// has left.
TEST(DelayedRequestStandingBook, ASecondOutageAfterOneDeclaredLateDoesNotBringTheOldBookBack)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.exec.setVenueAvailability(&sim.venue);
        sim.stand();
        sim.at(5).quote(feed, 98.0, 100.0);
        sim.venue.scheduleOutageEx(4, 4, OutageType::Total, OnOutage::HOLD, 0, 1.0);
        sim.at(6).trade(100.0, 1.0, Side::BUY);
        sim.venue.scheduleOutageEx(20, 5, OutageType::Total, OnOutage::HOLD, 0, 1.0);
        sim.latency(5);
        sim.send(market(1, Side::BUY, 1.0), 10);  // due at 15
        sim.at(30).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"30 ACCEPTED 1", "30 FILLED 1 1@106 taker"}));
      });
}

// It is at the venue when the second outage begins, though it has met no book.
TEST(DelayedRequestStandingBook, ASecondOutageCancelsAnOrderThatStillWaitsForABook)
{
  for (const bool endsAll : {true, false})
  {
    SCOPED_TRACE(endsAll ? "cancel all" : "expire after 5");
    onEveryBookFeed(
        [endsAll](DelayedSimulator& sim, Feed feed)
        {
          const OnOutage policy = endsAll ? OnOutage::CANCEL_ALL : OnOutage::EXPIRE_GTC_AFTER;
          sim.outage(OutageType::Total, 4, 5);
          sim.venue.scheduleOutageEx(10, 2, OutageType::Total, policy, 5, 1.0);
          sim.stand();
          sim.latency(4);
          sim.send(limit(1, Side::BUY, 1.0, 104.0));  // due at 7
          sim.exec.submitOCO({limit(2, Side::BUY, 1.0, 90.0), limit(3, Side::BUY, 1.0, 80.0)});
          sim.take();
          sim.latency(7);
          sim.send(limit(4, Side::BUY, 1.0, 90.0));  // due at 10
          sim.latency(9);
          sim.send(limit(5, Side::BUY, 1.0, 90.0));  // due at 12
          sim.at(13).bookOfOther(199.0, 201.0);
          EXPECT_EQ(sim.takeTimed(), (Trail{"13 CANCELED 1", "13 CANCELED 2", "13 CANCELED 3", "13 CANCELED 4"}));
          sim.at(14).quote(feed, 102.0, 103.0);
          EXPECT_EQ(sim.takeTimed(), Trail{"14 ACCEPTED 5"});
        });
  }
}

// It was due while the venue was down already, so the venue does not have it.
TEST(DelayedRequestStandingBook, AnOutageInsideAnotherDoesNotCancelWhatIsStillOnItsWay)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 8);
        sim.outage(OutageType::Total, 6, 10, OnOutage::CANCEL_ALL);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));  // due at 5
        sim.at(11).quote(feed, 102.0, 103.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"11 ACCEPTED 1", "11 FILLED 1 1@103 taker"}));
      });
}

// The callback finds the outage and what it ends, while order 2 is still to
// come in.
TEST(DelayedRequestStandingBook, AnOutageFoundInACallbackEndsNoOrderThatIsStillComingIn)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.exec.setVenueAvailability(&sim.venue);
        sim.venue.scheduleOutageEx(6, 6, OutageType::Total, OnOutage::EXPIRE_GTC_AFTER, 1, 1.0);
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 90.0));
        sim.send(limit(2, Side::BUY, 1.0, 91.0));
        sim.on("ACCEPTED 1", [&]
               { sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 92.0)); });
        sim.rise(feed);
        EXPECT_EQ(sim.trailOf(2), (Trail{"ACCEPTED 2", "CANCELED 2"}));
      });
}

TEST(DelayedRequestStandingBook, ABookBetweenTwoOutagesStandsUntilTheSecond)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 4, 5);
        sim.outage(OutageType::Total, 11, 12);
        sim.stand();
        sim.latency(8);
        sim.send(market(1, Side::BUY, 1.0), 2);  // due at 10
        sim.latency(10);
        sim.send(market(2, Side::BUY, 1.0), 3);  // due at 13
        sim.rise(feed);
        sim.at(14).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"14 ACCEPTED 1", "14 FILLED 1 1@103 taker",
                                          "14 ACCEPTED 2", "14 FILLED 2 1@106 taker"}));
      });
}

// The record of 9 brings the outage of 6 to 7 with it, and first carries out what
// was due by 6. The callback feeds a book of its own.
TEST(DelayedRequestStandingBook, ABookFedAsTheVenueGoesDownDoesNotBringTheOldBookBack)
{
  for (const bool sameSymbol : {true, false})
  {
    SCOPED_TRACE(sameSymbol ? "the same symbol" : "another symbol");
    onEveryBookFeed(
        [sameSymbol](DelayedSimulator& sim, Feed feed)
        {
          sim.outage(OutageType::Total, 6, 7);
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));  // due at 5
          sim.send(market(2, Side::BUY, 1.0));  // due at 5
          sim.latency(5);
          sim.send(market(3, Side::BUY, 1.0));  // due at 8
          sim.strategy = [&](const OrderEvent& ev)
          {
            if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
            {
              sameSymbol ? sim.quote(feed, 104.0, 105.0) : sim.bookOfOther(199.0, 201.0);
            }
          };
          sim.at(kRecord).bookOfOther(189.0, 191.0);
          EXPECT_EQ(lastOf(sim, 1), "FILLED 1 1@101 taker");
          EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@101 taker");
          EXPECT_EQ(lastOf(sim, 3), sameSymbol ? "FILLED 3 1@105 taker" : "");
          sim.at(10).quote(feed, 105.0, 106.0);
          EXPECT_EQ(lastOf(sim, 3),
                    sameSymbol ? "FILLED 3 1@105 taker" : "FILLED 3 1@106 taker");
        });
  }
}

// === Outages of a part of the venue ===

TEST(DelayedRequestStandingBook, AnOutageOfAPartOfTheVenueLeavesTheBookStanding)
{
  for (const OutageType type : {OutageType::StaleBook, OutageType::SubmitOnlyDown,
                                OutageType::CancelOnlyDown, OutageType::SlowDegradation})
  {
    SCOPED_TRACE(static_cast<int>(type));
    expectFill({{"over before the request is due", 7, {{type, 4, 6}}},
                {"over between the two", 5, {{type, 4, 7}}},
                {"begun after the request was due", 5, {{type, 6, 8}}},
                {"still on at the record", 5, {{type, 4, 20}}}},
               "1@101 taker");
  }
}

TEST(DelayedRequestStandingBook, OverlappingOutagesOfPartsOfTheVenueLeaveTheBookStanding)
{
  expectFill({{"stale book and submits",
               6,
               {{OutageType::StaleBook, 4, 8}, {OutageType::SubmitOnlyDown, 5, 7}}}},
             "1@101 taker");
}

TEST(DelayedRequestStandingBook, AnOutageOfTheVenueInsideOneOfAPartTakesTheBookAway)
{
  expectFill({{"stale book around it",
               7,
               {{OutageType::StaleBook, 4, 8}, {OutageType::Total, 5, 6}}},
              {"submits around it",
               7,
               {{OutageType::SubmitOnlyDown, 4, 8}, {OutageType::Total, 5, 6}}}},
             "1@103 taker");
}

TEST(DelayedRequestStandingBook, AnOutageThatBeginsInsideAnotherDoesNotBringTheBookBack)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::Total, 10, 20);
        sim.outage(OutageType::Total, 15, 25);
        sim.stand();
        sim.latency(12 - kSent);
        sim.send(market(1, Side::BUY, 1.0));
        sim.at(30).quote(feed, 102.0, 103.0);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AVenueAttachedAndDetachedInsideItsOutageTakesTheBookAway)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.at(12).outage(OutageType::Total, 10, 20);
        sim.at(13).trade(100.0, 1.0, Side::BUY);
        sim.exec.setVenueAvailability(nullptr);
        sim.send(market(1, Side::BUY, 1.0), 15);  // due at 17
        sim.at(18).quote(feed, 102.0, 103.0);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ARecordTheStaleBookHidesCarriesARequestOutOnTheBookThatStands)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::StaleBook, 4, 8);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.at(6).quote(feed, 104.0, 105.0);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"6 ACCEPTED 1", "6 FILLED 1 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ASlowedDownRequestMeetsTheBookThatStandsWhenItArrives)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::SlowDegradation, 2, 8, OnOutage::HOLD, 4.0);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));  // due at 11
        sim.rise(feed);
        EXPECT_EQ(sim.take(), Trail{});
        sim.at(12).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"12 ACCEPTED 1", "12 FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ARequestTheOutageHeldTakesItsLatencyFromTheRecordThatLetItGo)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::SubmitOnlyDown, 2, 8);
        sim.stand();
        sim.at(kSent).exec.submitOrder(market(1, Side::BUY, 1.0));
        sim.rise(feed);  // due at 11
        sim.take();
        sim.at(12).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"12 ACCEPTED 1", "12 FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, WhatAnOutageHeldMeetsTheRecordThatLetsItGo)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::SubmitOnlyDown, 2, 8);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 97.0));
        sim.exec.setSubmitAckLatency(0, 0);
        sim.at(kSent).exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.exec.cancelOrder(1);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"3 PENDING_CANCEL 1", "9 CANCELED 1", "9 SUBMITTED 2",
                                          "9 ACCEPTED 2", "9 FILLED 2 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ARecordTheStaleBookHidesLeavesTheBookStanding)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.outage(OutageType::StaleBook, 2, 5);
        sim.stand();
        sim.at(3).quote(feed, 104.0, 105.0);
        sim.send(market(1, Side::BUY, 1.0), 6);  // due at 8
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@101 taker"}));
      });
}

// === Requests a callback makes ===

TEST(DelayedRequestStandingBook, ADelayedOrderOfACallbackWaitsForItsOwnDueTime)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          }
        };
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);  // the second order is sent here and due at 11
        EXPECT_EQ(sim.takeTimed(),
                  (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@101 taker", "9 SUBMITTED 2"}));
        sim.at(12).quote(feed, 105.0, 106.0);
        EXPECT_EQ(sim.takeTimed(), (Trail{"12 ACCEPTED 2", "12 FILLED 2 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnInstantOrderOfACallbackMeetsTheMarketOfThatMoment)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::CANCELED)
          {
            sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          }
        };
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 98.0));
        sim.exec.setSubmitAckLatency(0, 0);
        sim.at(kSent).exec.cancelOrder(1);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"3 PENDING_CANCEL 1", "9 CANCELED 1", "9 SUBMITTED 2",
                                          "9 ACCEPTED 2", "9 FILLED 2 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnInstantCancelOfACallbackComesBeforeTheNewBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.exec.setCancelAckLatency(0, 0);
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::ACCEPTED)
          {
            sim.exec.cancelOrder(ev.order.id);
          }
        };
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 100.0));
        sim.fall(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "CANCELED 1"}));
      });
}

// The request of the callback does not pass the one that was held before it.
TEST(DelayedRequestStandingBook, AnInstantOrderOfACallbackGoesOutBehindTheHeldOneAheadOfTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::CANCELED)
          {
            sim.exec.submitOrder(market(3, Side::BUY, 1.0));
          }
        };
        sim.outage(OutageType::SubmitOnlyDown, 2, 8);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 97.0));
        sim.exec.setSubmitAckLatency(0, 0);
        sim.at(kSent).exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.exec.cancelOrder(1);
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 1", "CANCELED 1", "SUBMITTED 2", "ACCEPTED 2",
                                     "FILLED 2 1@101 taker", "SUBMITTED 3", "ACCEPTED 3",
                                     "FILLED 3 1@101 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnInstantCancelOfACallbackGoesOutBehindTheHeldOneAheadOfTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        std::vector<double> bids;
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED)
          {
            sim.exec.cancelOrder(2);
          }
          else if (ev.status == OrderEventStatus::CANCELED)
          {
            bids.push_back(sim.exec.bestBidPrice(SYM).toDouble());
          }
        };
        sim.outage(OutageType::CancelOnlyDown, 2, 8);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 97.0));
        sim.rest(limit(2, Side::BUY, 1.0, 96.0));
        sim.exec.setCancelAckLatency(0, 0);
        sim.at(kSent).exec.cancelOrder(1);
        sim.exec.submitOrder(market(3, Side::BUY, 1.0));
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.take(),
                  (Trail{"ACCEPTED 3", "FILLED 3 1@101 taker", "CANCELED 1", "CANCELED 2"}));
        EXPECT_EQ(bids, (std::vector<double>{99.0, 99.0}));
      });
}

// === Books a callback feeds ===

TEST(DelayedRequestStandingBook, ABookThatACallbackFeedsIsNewerThanTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.quote(feed, 104.0, 105.0);
          }
        };
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
        EXPECT_DOUBLE_EQ(sim.exec.bestBidPrice(SYM).toDouble(), 104.0);
        EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), 105.0);
      });
}

TEST(DelayedRequestStandingBook, ABookOfAnotherSymbolThatACallbackFeedsLeavesTheRecordAsItIs)
{
  DelayedSimulator sim;
  sim.strategy = [&sim](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
    {
      const auto level = [](double price)
      { return BookLevel{Price::fromDouble(price), Quantity::fromDouble(5.0)}; };
      const std::pmr::vector<BookLevel> bids{level(198.0), level(199.0)};
      const std::pmr::vector<BookLevel> asks{level(202.0), level(201.0)};
      sim.exec.onBookUpdate(OTHER, bids, asks);
    }
  };
  sim.stand();
  sim.send(market(1, Side::BUY, 1.0));
  // Neither book comes with its best level first.
  sim.at(kRecord).depth({{101.0, 5.0}, {102.0, 5.0}}, {{104.0, 5.0}, {103.0, 5.0}});
  EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
  EXPECT_DOUBLE_EQ(sim.exec.bestBidPrice(SYM).toDouble(), 102.0);
  EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), 103.0);
  EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(OTHER).toDouble(), 201.0);
}

TEST(DelayedRequestStandingBook, ABookThatACallbackFeedsFindsTheRecordStanding)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.quote(feed, 104.0, 105.0);
          }
        };
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@103 taker", "ACCEPTED 2",
                                     "FILLED 2 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, WhatACallbackFeedsComesAfterTheRecord)
{
  struct Fed
  {
    const char* name;
    std::function<void(DelayedSimulator&)> feed;
  };
  const std::vector<Fed> everyFeed{
      {"a book", [](DelayedSimulator& sim)
       { sim.depth({{99.0, 10.0}}, {{101.0, 5.0}, {101.5, 5.0}}); }},
      {"a top of book", [](DelayedSimulator& sim)
       { sim.topOfBook(99.0, 100.4, 10.0, 1.0); }},
      {"a print", [](DelayedSimulator& sim)
       { sim.trade(99.0, 1.0, Side::SELL); }},
      {"a bar", [](DelayedSimulator& sim)
       { sim.bar(105.0); }},
      {"a book of another symbol", [](DelayedSimulator& sim)
       { sim.bookOfOther(199.0, 201.0); }},
  };
  for (const Feed record : kBookFeeds)
  {
    for (const Fed& fed : everyFeed)
    {
      SCOPED_TRACE(std::string(nameOf(record)) + ", then " + fed.name);
      const auto play = [&](bool byCallback)
      {
        DelayedSimulator sim;
        sim.exec.setQueueModel(QueueModel::FULL, 8);
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (byCallback && ev.status == OrderEventStatus::CANCELED)
          {
            fed.feed(sim);
          }
        };
        sim.at(1).depth({{99.0, 10.0}}, {{101.0, 1.0}, {102.0, 5.0}, {110.0, 5.0}});
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.rest(limit(2, Side::BUY, 1.0, 99.0));
        sim.at(kSent).exec.cancelOrder(1);
        sim.at(kRecord);
        record == Feed::Book
            ? sim.depth({{99.0, 2.0}}, {{100.5, 1.0}, {100.6, 1.0}, {100.7, 5.0}})
            : sim.topOfBook(99.0, 100.5, 2.0, 1.0);
        if (!byCallback)
        {
          fed.feed(sim);
        }
        const std::string touch = sim.touch();
        sim.latency(0);
        sim.at(kRecord + 1).trade(99.0, 2.5, Side::SELL);
        sim.exec.submitOrder(market(3, Side::BUY, 6.0));
        Trail lines = sim.take();
        lines.push_back(touch);
        return lines;
      };
      EXPECT_EQ(play(true), play(false));
    }
  }
}

TEST(DelayedRequestStandingBook, WhatIsStillDueWhenACallbackFeedsMeetsTheStandingBook)
{
  struct Fed
  {
    const char* name;
    std::function<void(DelayedSimulator&)> feed;
  };
  const std::vector<Fed> everyFeed{
      {"a book", [](DelayedSimulator& sim)
       { sim.book(104.0, 105.0); }},
      {"a top of book", [](DelayedSimulator& sim)
       { sim.topOfBook(104.0, 105.0); }},
      {"a print", [](DelayedSimulator& sim)
       { sim.trade(104.0, 1.0, Side::BUY); }},
      {"a bar", [](DelayedSimulator& sim)
       { sim.bar(105.0); }},
      {"a bar with its range", [](DelayedSimulator& sim)
       { sim.exec.onBar(SYM, Price::fromDouble(106.0), Price::fromDouble(104.0), Price::fromDouble(105.0)); }},
      {"a bar with its open", [](DelayedSimulator& sim)
       { sim.flatBar(105.0); }},
      {"a book of another symbol", [](DelayedSimulator& sim)
       { sim.bookOfOther(199.0, 201.0); }},
  };
  for (const Fed& fed : everyFeed)
  {
    SCOPED_TRACE(fed.name);
    onEveryBookFeed(
        [&](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&](const OrderEvent& ev)
          {
            if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
            {
              fed.feed(sim);
            }
          };
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));
          sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          sim.latency(kRecord - kSent);
          sim.exec.submitOrder(market(3, Side::BUY, 1.0));
          sim.take();
          sim.rise(feed);
          EXPECT_EQ(sim.trailOf(2), (Trail{"ACCEPTED 2", "FILLED 2 1@101 taker"}));
          // Due at the time of the record.
          EXPECT_EQ(sim.trailOf(3), (Trail{"ACCEPTED 3", "FILLED 3 1@103 taker"}));
        });
  }
}

TEST(DelayedRequestStandingBook, BooksThatCallbacksFeedTakeEffectInTheOrderTheyCame)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id <= 2)
          {
            const double bid = ev.order.id == 1 ? 104.0 : 106.0;
            sim.quote(feed, bid, bid + 1.0);
          }
        };
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.exec.submitOrder(market(3, Side::BUY, 1.0));
        sim.take();
        sim.rise(feed);
        for (const OrderId id : {1, 2, 3})
        {
          EXPECT_EQ(lastOf(sim, id), "FILLED " + std::to_string(id) + " 1@101 taker");
        }
        EXPECT_DOUBLE_EQ(sim.exec.bestBidPrice(SYM).toDouble(), 106.0);
        EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), 107.0);
      });
}

// The caller may keep one pair of buffers for everything it feeds.
TEST(DelayedRequestStandingBook, TheRecordIsWhatItWasWhenItCame)
{
  for (const bool feeds : {false, true})
  {
    SCOPED_TRACE(feeds ? "a callback feeds another book" : "a callback clears the buffers");
    DelayedSimulator sim;
    std::pmr::vector<BookLevel> bids;
    std::pmr::vector<BookLevel> asks;
    const auto feed = [&](SymbolId symbol, double bid, double ask)
    {
      bids.assign(1, BookLevel{Price::fromDouble(bid), Quantity::fromDouble(5.0)});
      asks.assign(1, BookLevel{Price::fromDouble(ask), Quantity::fromDouble(5.0)});
      sim.exec.onBookUpdate(symbol, bids, asks);
    };
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status != OrderEventStatus::FILLED)
      {
        return;
      }
      if (feeds)
      {
        feed(OTHER, 199.0, 201.0);
        return;
      }
      bids.clear();
      asks.clear();
    };
    sim.at(1);
    feed(SYM, 99.0, 101.0);
    sim.send(market(1, Side::BUY, 1.0));
    sim.at(kRecord);
    feed(SYM, 102.0, 103.0);
    EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
    EXPECT_DOUBLE_EQ(sim.exec.bestBidPrice(SYM).toDouble(), 102.0);
    EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), 103.0);
    EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(OTHER).toDouble(), feeds ? 201.0 : 0.0);
  }
}

TEST(DelayedRequestStandingBook, ABookThatACallbackFeedsIsWhatItWasWhenItCame)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed kind)
      {
        std::pmr::vector<BookLevel> bids;
        std::pmr::vector<BookLevel> asks;
        const auto feed = [&](SymbolId symbol, double bid, double ask)
        {
          bids.assign(1, BookLevel{Price::fromDouble(bid), Quantity::fromDouble(5.0)});
          asks.assign(1, BookLevel{Price::fromDouble(ask), Quantity::fromDouble(5.0)});
          kind == Feed::Book ? sim.exec.onBookUpdate(symbol, bids, asks)
                             : sim.exec.onTopOfBook(symbol, bids, asks);
        };
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED)
          {
            ev.order.id == 1 ? feed(SYM, 104.0, 105.0) : feed(OTHER, 199.0, 201.0);
          }
        };
        const auto play = [&](int64_t start, const std::vector<OrderId>& ids)
        {
          sim.at(start + 1);
          feed(SYM, 99.0, 101.0);
          sim.at(start + kSent);
          for (const OrderId id : ids)
          {
            sim.exec.submitOrder(market(id, Side::BUY, 1.0));
          }
          sim.at(start + kRecord);
          feed(SYM, 102.0, 103.0);
        };
        play(0, {1, 2});
        EXPECT_EQ(sim.touch(SYM), "104/105");
        EXPECT_EQ(sim.touch(OTHER), "199/201");
        play(20, {4});
        EXPECT_EQ(sim.touch(SYM), "102/103");
      });
}

TEST(DelayedRequestStandingBook, ARecordDoesNotComeBackAfterAResetInACallback)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::CANCELED)
          {
            sim.exec.reset();
          }
        };
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.cancelOrder(1);
        sim.rise(feed);
        EXPECT_EQ(sim.touch(), "0/0");
        sim.at(20).bookOfOther(99.0, 101.0);
        EXPECT_EQ(sim.touch(), "0/0");
      });
}

TEST(DelayedRequestStandingBook, WhatAnOutageHeldGoesOutWithTheRecordAlthoughACallbackFeeds)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::CANCELED)
          {
            sim.quote(feed, 98.0, 100.0);
          }
        };
        sim.outage(OutageType::SubmitOnlyDown, 2, 8);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.cancelOrder(1);
        sim.latency(0);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@100 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AStopACallbackSendsPastItsTriggerFiresAtTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::CANCELED)
          {
            sim.quote(feed, 98.0, 100.0);
            sim.latency(0);
            sim.exec.submitOrder(conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 98.5));
          }
        };
        sim.stand();
        sim.trade(98.0, 1.0, Side::SELL);
        sim.rest(limit(1, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.cancelOrder(1);
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@98 taker");
      });
}

TEST(DelayedRequestStandingBook, ABookFedBeforeAnOutageIsNotedIsTheFirstAfterIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.quote(feed, 104.0, 105.0);
          }
        };
        sim.outage(OutageType::Total, 6, 7);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.latency(5);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));  // due at 8
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker", "ACCEPTED 2",
                                     "FILLED 2 1@105 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ABookFedWhileAnOutageCancelsTheOrdersIsTheFirstAfterIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::CANCELED)
          {
            sim.quote(feed, 104.0, 105.0);
          }
        };
        sim.outage(OutageType::Total, 4, 5, OnOutage::CANCEL_ALL);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 97.0));
        sim.latency(4);
        sim.send(market(2, Side::BUY, 1.0));  // due at 7
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "ACCEPTED 2", "FILLED 2 1@105 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ARecordOfAnyKindKeepsItsPlaceAmongWhatCallbacksFeed)
{
  for (const bool bar : {false, true})
  {
    SCOPED_TRACE(bar ? "a bar, then a book" : "a print, then a book");
    DelayedSimulator sim;
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status != OrderEventStatus::FILLED)
      {
        return;
      }
      if (ev.order.id == 1)
      {
        bar ? sim.bar(50.0) : sim.trade(50.0, 1.0, Side::SELL);
      }
      else if (ev.order.id == 2)
      {
        sim.book(104.0, 105.0);
      }
    };
    sim.stand();
    sim.send(market(1, Side::BUY, 1.0));
    sim.exec.submitOrder(market(2, Side::BUY, 1.0));
    sim.exec.submitOrder(market(3, Side::BUY, 1.0));
    sim.rise();
    for (const OrderId id : {1, 2, 3})
    {
      EXPECT_EQ(lastOf(sim, id), "FILLED " + std::to_string(id) + " 1@101 taker");
    }
    EXPECT_EQ(sim.touch(), "104/105");
  }
}

// The events in the middle of a request: it still ends on the standing book.
// As one without latency does.
TEST(DelayedRequestStandingBook, ARequestWhoseOwnEventFeedsABookGoesOnWithThatBook)
{
  struct Case
  {
    const char* name;
    OrderEventStatus feedsOn;
    std::function<void(DelayedSimulator&)> send;
    Trail trail;
  };
  const auto replace = [](DelayedSimulator& sim)
  { sim.exec.replaceOrder(9, limit(1, Side::BUY, 1.0, 101.0)); };
  const std::vector<Case> cases{
      {"accepted", OrderEventStatus::ACCEPTED, [](DelayedSimulator& sim)
       { sim.exec.submitOrder(market(1, Side::BUY, 1.0)); },
       {"ACCEPTED 1", "FILLED 1 1@105 taker"}},
      {"an IOC between its fills", OrderEventStatus::PARTIALLY_FILLED, [](DelayedSimulator& sim)
       { sim.exec.submitOrder(limit(1, Side::BUY, 9.0, 101.0, TimeInForce::IOC)); },
       {"ACCEPTED 1", "PARTIALLY_FILLED 1 5@101 taker", "CANCELED 1"}},
      {"a post-only one", OrderEventStatus::ACCEPTED, [](DelayedSimulator& sim)
       { sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 101.0, TimeInForce::POST_ONLY)); },
       {"ACCEPTED 1"}},
      {"a replacement being accepted", OrderEventStatus::REPLACE_ACCEPTED, replace, {"REPLACE_ACCEPTED 9->1", "REPLACED 9->1"}},
      {"a replacement in force", OrderEventStatus::REPLACED, replace, {"REPLACE_ACCEPTED 9->1", "REPLACED 9->1"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    onEveryBookFeed(
        [&](DelayedSimulator& sim, Feed feed)
        {
          sim.stand();
          sim.rest(limit(9, Side::BUY, 1.0, 90.0));
          sim.strategy = [&](const OrderEvent& ev)
          {
            if (ev.status == c.feedsOn)
            {
              sim.quote(feed, 104.0, 105.0);
            }
          };
          sim.at(kSent);
          c.send(sim);
          sim.take();
          sim.rise(feed);
          EXPECT_EQ(sim.take(), c.trail);
          EXPECT_EQ(sim.touch(), "104/105");
        });
  }
}

TEST(DelayedRequestStandingBook, AnOrderTakesTheBookThatItsAcceptanceFeeds)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::ACCEPTED)
          {
            sim.quote(feed, 96.0, 97.0);
          }
        };
        sim.stand();
        sim.send(limit(1, Side::BUY, 1.0, 98.0));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@97 taker"}));
        EXPECT_EQ(sim.touch(), "96/97");
      });
}

TEST(DelayedRequestStandingBook, AnInstantOrderOfACallbackTakesTheBookTheCallbackFed)
{
  for (const OrderEventStatus feedsOn : {OrderEventStatus::REPLACE_ACCEPTED,
                                         OrderEventStatus::REPLACED, OrderEventStatus::FILLED})
  {
    SCOPED_TRACE(static_cast<int>(feedsOn));
    onEveryBookFeed(
        [feedsOn](DelayedSimulator& sim, Feed feed)
        {
          sim.stand();
          sim.rest(limit(9, Side::BUY, 1.0, 90.0));
          sim.strategy = [&sim, feedsOn, feed](const OrderEvent& ev)
          {
            if (ev.status == feedsOn && ev.order.id != 2)
            {
              sim.quote(feed, 104.0, 105.0);
              sim.latency(0);
              sim.exec.submitOrder(market(2, Side::BUY, 1.0));
            }
          };
          sim.at(kSent).exec.replaceOrder(9, limit(1, Side::BUY, 1.0, 101.0));
          sim.rise(feed);
          EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@105 taker");
        });
  }
}

TEST(DelayedRequestStandingBook, ABookOfAnotherSymbolThatACallbackFeedsFillsTheOrdersThere)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.bookOfOther(188.0, 189.0);
          }
        };
        sim.stand();
        sim.bookOfOther(199.0, 201.0);
        sim.rest(ofOther(limit(2, Side::BUY, 1.0, 195.0)));
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.trailOf(2), Trail{"FILLED 2 1@195 maker"});
      });
}

TEST(DelayedRequestStandingBook, TheRecordThatEndsAnOutageIsWhatItWasWhenItCame)
{
  for (const bool cancels : {false, true})
  {
    SCOPED_TRACE(cancels ? "the outage cancels the order" : "the order is canceled before it");
    DelayedSimulator sim;
    std::pmr::vector<BookLevel> bids;
    std::pmr::vector<BookLevel> asks;
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::CANCELED)
      {
        bids.assign(1, BookLevel{Price::fromDouble(1.0), Quantity::fromDouble(1.0)});
        asks.assign(1, BookLevel{Price::fromDouble(2.0), Quantity::fromDouble(1.0)});
      }
    };
    sim.outage(OutageType::Total, 6, 7, cancels ? OnOutage::CANCEL_ALL : OnOutage::HOLD);
    sim.stand();
    sim.rest(limit(1, Side::BUY, 1.0, 97.0));
    if (!cancels)
    {
      sim.at(kSent).exec.cancelOrder(1);
    }
    bids.assign(1, BookLevel{Price::fromDouble(102.0), Quantity::fromDouble(5.0)});
    asks.assign(1, BookLevel{Price::fromDouble(103.0), Quantity::fromDouble(5.0)});
    sim.at(kRecord).exec.onBookUpdate(SYM, bids, asks);
    EXPECT_EQ(lastOf(sim, 1), "CANCELED 1");
    EXPECT_EQ(sim.touch(), "102/103");
  }
}

TEST(DelayedRequestStandingBook, WhatWasDueBeforeAnOutageMeetsTheOldBookAlthoughACallbackFeeds)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.quote(feed, 104.0, 105.0);
          }
        };
        sim.outage(OutageType::Total, 6, 7);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.latency(3);
        sim.exec.submitOrder(market(3, Side::BUY, 1.0));  // due as the outage begins
        sim.latency(5);
        sim.exec.submitOrder(market(4, Side::BUY, 1.0));  // due after it
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@101 taker");
        EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@101 taker");
        EXPECT_EQ(lastOf(sim, 4), "FILLED 4 1@105 taker");
      });
}

TEST(DelayedRequestStandingBook, ABookFedBetweenTwoOutagesIsLostWithTheSecond)
{
  DelayedSimulator sim;
  sim.strategy = [&sim](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
    {
      sim.at(26).bookOfOther(199.0, 201.0);
      sim.at(45).book(106.0, 107.0);
    }
  };
  sim.outage(OutageType::Total, 10, 20);
  sim.outage(OutageType::Total, 30, 40);
  sim.stand();
  sim.send(market(1, Side::BUY, 1.0));
  sim.at(25).book(102.0, 103.0);
  sim.at(46).exec.submitOrder(ofOther(market(2, Side::BUY, 1.0)));  // due at 48
  sim.at(50).bookOfOther(299.0, 301.0);
  EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@301 taker");
}

TEST(DelayedRequestStandingBook, ABookOfAnotherSymbolFedWhileAnOutageIsNotedStands)
{
  for (const bool cancels : {false, true})
  {
    SCOPED_TRACE(cancels ? "the outage cancels the order" : "the order is canceled before it");
    DelayedSimulator sim;
    sim.strategy = [&sim](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::CANCELED)
      {
        sim.bookOfOther(199.0, 201.0);
      }
    };
    sim.outage(OutageType::Total, 6, 7, cancels ? OnOutage::CANCEL_ALL : OnOutage::HOLD);
    sim.stand();
    sim.rest(limit(1, Side::BUY, 1.0, 97.0));
    if (!cancels)
    {
      sim.at(kSent).exec.cancelOrder(1);
    }
    sim.rise();
    sim.at(10).exec.submitOrder(ofOther(market(2, Side::BUY, 1.0)));  // due at 12
    sim.at(20).bookOfOther(299.0, 301.0);
    EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@201 taker");
  }
}

// The callback starts another run on the same executor and feeds it.
TEST(DelayedRequestStandingBook, ARunACallbackStartsHasNothingOfTheOneBefore)
{
  for (const bool byOutage : {false, true})
  {
    SCOPED_TRACE(byOutage ? "the outage cancels the order" : "a delayed cancel");
    onEveryBookFeed(
        [byOutage](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&sim, feed, started = false](const OrderEvent& ev) mutable
          {
            if (ev.status == OrderEventStatus::CANCELED && !std::exchange(started, true))
            {
              sim.exec.reset();
              sim.quote(feed, 49.0, 51.0);
              // As many as the run before had on their way.
              for (const OrderId id : {21, 22, 23})
              {
                sim.exec.submitOrder(market(id, Side::BUY, 1.0));
              }
            }
          };
          if (byOutage)
          {
            sim.outage(OutageType::Total, 6, 7, OnOutage::CANCEL_ALL);
          }
          sim.stand();
          sim.rest(limit(1, Side::BUY, 1.0, 90.0));
          if (!byOutage)
          {
            sim.at(kSent).exec.cancelOrder(1);
            sim.exec.submitOrder(market(2, Side::BUY, 1.0));
            sim.exec.submitOrder(market(3, Side::BUY, 1.0));
            sim.take();
          }
          sim.rise(feed);
          EXPECT_EQ(sim.take(),
                    (Trail{"CANCELED 1", "SUBMITTED 21", "SUBMITTED 22", "SUBMITTED 23"}));
          EXPECT_EQ(sim.touch(), "49/51");
          sim.at(30).quote(feed, 209.0, 211.0);
          for (const OrderId id : {21, 22, 23})
          {
            EXPECT_EQ(lastOf(sim, id), "FILLED " + std::to_string(id) + " 1@51 taker");
          }
        });
  }
}

TEST(DelayedRequestStandingBook, ABookBeforeAnOutageOfARunThatWasResetDoesNotLoseTheNextOnes)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::CANCELED)
          {
            sim.exec.reset();
          }
        };
        sim.outage(OutageType::Total, 6, 7, OnOutage::CANCEL_ALL);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 97.0));
        sim.rise(feed);
        EXPECT_EQ(sim.touch(), "0/0");
        sim.at(20).quote(feed, 109.0, 111.0);
        sim.at(21).exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.at(30).quote(feed, 209.0, 211.0);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@111 taker");
      });
}

// The callback goes on to the next record by itself, clock and all.
TEST(DelayedRequestStandingBook, WhatIsDueBetweenTheRecordAndALaterOneMeetsTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.at(20).quote(feed, 104.0, 105.0);
          }
        };
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        const std::pair<int64_t, const char*> later[] = {
            {5, "101"}, {kRecord, "103"}, {13, "103"}, {20, "105"}};
        OrderId id = 1;
        for (const auto& [dueNs, price] : later)
        {
          sim.latency(dueNs - kSent);
          sim.exec.submitOrder(market(++id, Side::BUY, 1.0));
        }
        sim.rise(feed);
        id = 1;
        for (const auto& [dueNs, price] : later)
        {
          SCOPED_TRACE(dueNs);
          ++id;
          EXPECT_EQ(lastOf(sim, id),
                    "FILLED " + std::to_string(id) + " 1@" + price + " taker");
        }
      });
}

TEST(DelayedRequestStandingBook, ABookThatACallbackFedIsInForceWhenTheCallReturns)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        std::string touch;
        sim.strategy = [&sim, &touch, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.quote(feed, 104.0, 105.0);
            touch = sim.touch();
          }
        };
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(touch, "104/105");
      });
}

TEST(DelayedRequestStandingBook, ARequestDueAtTheRecordMeetsItWhateverIsFed)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::ACCEPTED && ev.order.id == 1)
          {
            sim.quote(feed, 104.0, 105.0);
          }
        };
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.latency(kRecord - kSent);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 1), "FILLED 1 1@105 taker");
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@103 taker");
      });
}

// A queue position is reported while the record takes effect.
TEST(DelayedRequestStandingBook, ABookFedWhileTheRecordMovesAQueueComesAfterIt)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.exec.setQueueModel(QueueModel::FULL, 8);
        sim.at(1).depth({{99.0, 10.0}}, {{101.0, 5.0}});
        sim.rest(limit(1, Side::BUY, 1.0, 99.0));
        sim.rest(limit(2, Side::BUY, 1.0, 90.0));
        sim.at(kSent).exec.cancelOrder(2);
        int fed = 0;
        Trail trail;
        sim.exec.setOrderEventCallback(
            [&](const OrderEvent& ev)
            {
              if (ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED)
              {
                if (fed++ == 0)
                {
                  sim.quote(feed, 104.0, 105.0);
                }
              }
              else if (ev.status != OrderEventStatus::MARKET_POSITION_CHANGED)
              {
                trail.push_back(describe(ev));
              }
            });
        sim.at(kRecord);
        feed == Feed::Book ? sim.depth({{99.0, 2.0}}, {{100.5, 1.0}})
                           : sim.topOfBook(99.0, 100.5, 2.0, 1.0);
        EXPECT_GT(fed, 0);
        EXPECT_EQ(trail, Trail{"CANCELED 2"});
        EXPECT_EQ(sim.touch(), "104/105");
      });
}

// The fill of what was due feeds one book and the fill by the record another.
// Nothing is due by then, and the second still comes after the first.
TEST(DelayedRequestStandingBook, ABookFedWhileAnotherWaitsComesAfterItAlthoughNothingIsDue)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.rest(limit(2, Side::BUY, 1.0, 100.0));
        std::vector<std::string> found;
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.status != OrderEventStatus::FILLED)
          {
            return;
          }
          found.push_back(sim.touch());
          ev.order.id == 1 ? sim.quote(feed, 96.0, 97.0) : sim.quote(feed, 94.0, 95.0);
          found.push_back(sim.touch());
        };
        sim.send(market(1, Side::BUY, 1.0));
        sim.fall(feed);
        EXPECT_EQ(found, (std::vector<std::string>{"99/101", "98/99.5", "94/95", "94/95"}));
        EXPECT_EQ(sim.touch(), "94/95");
      });
}

// The feed of books is out by then, the venue goes on with the requests.
TEST(DelayedRequestStandingBook, ABookThatIsHiddenWhenACallbackFeedsItDoesNotOvertakeTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.at(20).quote(feed, 104.0, 105.0);
          }
        };
        sim.outage(OutageType::StaleBook, 15, 25);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.latency(13 - kSent);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@103 taker");
        EXPECT_EQ(sim.touch(), "102/103");
      });
}

TEST(DelayedRequestStandingBook, ARecordIsWhatItWasWhenAnOutageAttachedWhileItLastsCancels)
{
  DelayedSimulator sim;
  std::pmr::vector<BookLevel> bids;
  std::pmr::vector<BookLevel> asks;
  const auto fill = [&](double bid, double ask)
  {
    bids.assign(1, BookLevel{Price::fromDouble(bid), Quantity::fromDouble(5.0)});
    asks.assign(1, BookLevel{Price::fromDouble(ask), Quantity::fromDouble(5.0)});
  };
  sim.strategy = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::CANCELED)
    {
      fill(1.0, 2.0);
    }
  };
  sim.stand();
  sim.rest(limit(1, Side::BUY, 1.0, 97.0));
  sim.at(4).outage(OutageType::Total, 3, 6, OnOutage::CANCEL_ALL);
  fill(102.0, 103.0);
  sim.at(kRecord).exec.onBookUpdate(SYM, bids, asks);
  EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
  EXPECT_EQ(sim.touch(), "102/103");
}

// What a callback can feed around a price.
using FeedAt = void (*)(DelayedSimulator&, double);
constexpr FeedAt kAnyFeed[] = {
    [](DelayedSimulator& sim, double at)
    { sim.depth({{at - 1.0, 5.0}, {at, 2.0}}, {{at + 1.0, 3.0}, {at + 2.0, 50.0}}); },
    [](DelayedSimulator& sim, double at)
    { sim.topOfBook(at, at + 1.0, 4.0, 4.0); },
    [](DelayedSimulator& sim, double at)
    { sim.trade(at, 1.0, Side::SELL); },
    [](DelayedSimulator& sim, double at)
    { sim.bar(at); },
    [](DelayedSimulator& sim, double at)
    { sim.exec.onBar(SYM, Price::fromDouble(at + 1.0), Price::fromDouble(at - 1.0), Price::fromDouble(at)); },
    [](DelayedSimulator& sim, double at)
    { sim.flatBar(at); },
    [](DelayedSimulator& sim, double at)
    { sim.bookOfOther(at, at + 1.0); },
    [](DelayedSimulator& sim, double at)
    { sim.exec.onTrade(OTHER, Price::fromDouble(at), Quantity::fromDouble(1.0), true); },
};

// Whatever due request feeds at its last event, the requests meet the standing
// book and the market ends as if the records had come one after another.
TEST(DelayedRequestStandingBook, WhatCallbacksFeedEqualsTheSameRecordsInARow)
{
  enum Kind
  {
    SUBMIT,
    CANCEL,
    REPLACE
  };
  constexpr int kLastEventOf[] = {1, 0, 2};
  constexpr OrderId kReplacedBy = 100;
  struct Request
  {
    int kind;
    std::vector<std::pair<FeedAt, double>> feeds;
  };

  std::mt19937 rng(7);
  const auto pick = [&rng](size_t n)
  { return static_cast<int>(rng() % n); };
  int fed = 0;
  for (int round = 0; round < 3000; ++round)
  {
    std::vector<Request> requests(1 + pick(5));
    for (Request& request : requests)
    {
      request.kind = pick(3);
      for (int n = pick(3); n > 0; --n)
      {
        request.feeds.emplace_back(kAnyFeed[pick(std::size(kAnyFeed))], 150.0 + pick(40));
      }
    }
    const bool topOfBook = pick(2) == 1;

    std::vector<std::pair<FeedAt, double>> calls;
    const auto play = [&](bool byCallbacks)
    {
      DelayedSimulator sim;
      sim.at(1).depth({{99.0, 5.0}}, {{101.0, 100.0}});
      const auto idOf = [](size_t i)
      { return static_cast<OrderId>(1 + i); };
      for (size_t i = 0; i < requests.size(); ++i)
      {
        if (requests[i].kind != SUBMIT)
        {
          sim.rest(limit(idOf(i), Side::BUY, 1.0, 10.0));
        }
      }
      sim.at(kSent);
      for (size_t i = 0; i < requests.size(); ++i)
      {
        switch (requests[i].kind)
        {
          case SUBMIT:
            sim.exec.submitOrder(market(idOf(i), Side::BUY, 1.0));
            break;
          case CANCEL:
            sim.exec.cancelOrder(idOf(i));
            break;
          default:
            sim.exec.replaceOrder(idOf(i), limit(kReplacedBy + idOf(i), Side::BUY, 1.0, 120.0));
        }
      }
      sim.take();
      std::vector<int> seen(requests.size());
      sim.strategy = [&](const OrderEvent& ev)
      {
        const size_t i = ev.order.id % kReplacedBy - 1;
        if (seen[i]++ != kLastEventOf[requests[i].kind] || !byCallbacks)
        {
          return;
        }
        for (const auto& [feed, at] : requests[i].feeds)
        {
          calls.emplace_back(feed, at);
          feed(sim, at);
        }
      };
      sim.at(kRecord);
      topOfBook ? sim.topOfBook(102.0, 103.0)
                : sim.depth({{102.0, 5.0}, {101.0, 9.0}}, {{103.0, 1.0}, {104.0, 7.0}});
      sim.strategy = nullptr;
      if (!byCallbacks)
      {
        for (const auto& [feed, at] : calls)
        {
          feed(sim, at);
        }
      }
      Trail lines;
      for (size_t i = 0; i < requests.size(); ++i)
      {
        for (const OrderId id : {idOf(i), kReplacedBy + idOf(i)})
        {
          std::ranges::copy(sim.trailOf(id), std::back_inserter(lines));
        }
      }
      sim.take();
      lines.push_back(sim.touch() + " " + sim.touch(OTHER));
      sim.latency(0);
      sim.at(20).exec.submitOrder(market(50, Side::BUY, 12.0));
      sim.exec.submitOrder(market(51, Side::SELL, 6.0));
      sim.exec.submitOrder(ofOther(market(52, Side::BUY, 1.0)));
      std::ranges::copy(sim.take(), std::back_inserter(lines));
      return lines;
    };
    const Trail nested = play(true);
    ASSERT_EQ(nested, play(false)) << "round " << round;
    fed += static_cast<int>(calls.size());
  }
  EXPECT_GT(fed, 1000);
}

// It is triggered with the record, like any order sent past its trigger.
TEST(DelayedRequestStandingBook, AStopThatItsAcceptanceSendsPastItsTriggerFires)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("ACCEPTED 1", [&sim]
               { sim.trade(106.0, 1.0, Side::BUY); });
        sim.stand();
        sim.send(conditional(1, OrderType::STOP_MARKET, Side::BUY, 1.0, 105.0));
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "PENDING_TRIGGER 1", "TRIGGERED 1", "FILLED 1 1@105 taker"}));
      });
}

// Half way through its request a delayed order meets what its callback feeds as
// one without latency does that was sent on the standing book, when the
// callback feeds the record first.
TEST(DelayedRequestStandingBook, AnOrderGoesOnAfterWhatItsEventFeedsLikeAnInstantOne)
{
  std::mt19937 rng(11);
  const auto pick = [&rng](size_t n)
  { return static_cast<int>(rng() % n); };
  int fedHalfWay = 0;
  for (int round = 0; round < 6000; ++round)
  {
    const Side side = pick(2) == 1 ? Side::BUY : Side::SELL;
    const double price = 97.0 + pick(8);
    const double qty = 1.0 + pick(9);
    const int kind = pick(8);
    const auto order = [&](OrderId id)
    {
      Order o = limit(id, side, qty, price);
      switch (kind)
      {
        case 0:
          return market(id, side, qty);
        case 1:
          o.timeInForce = TimeInForce::IOC;
          return o;
        case 2:
          o.timeInForce = TimeInForce::FOK;
          return o;
        case 3:
          o.timeInForce = TimeInForce::POST_ONLY;
          return o;
        case 4:
          return iceberg(id, side, qty, 1.0, price);
        case 5:
          return trailing(id, side, qty, 1.0 + pick(3));
        default:
          return o;
      }
    }(1);
    const bool replaces = kind == 7;
    const bool topOfBook = pick(2) == 1;
    const double recordAt = 96.0 + pick(9);
    const int feedsOn = pick(4);
    std::vector<std::pair<FeedAt, double>> feeds;
    for (int n = pick(4); n > 0; --n)
    {
      feeds.emplace_back(kAnyFeed[pick(std::size(kAnyFeed))], 95.0 + pick(11));
    }

    const auto play = [&](bool delayed)
    {
      DelayedSimulator sim;
      sim.at(1).depth({{99.0, 3.0}, {98.0, 4.0}}, {{101.0, 3.0}, {102.0, 4.0}});
      sim.bookOfOther(99.0, 101.0);
      sim.rest(limit(7, Side::BUY, 1.0, 97.0));
      sim.rest(limit(8, Side::SELL, 1.0, 103.0));
      sim.rest(limit(9, side, 1.0, side == Side::BUY ? 90.0 : 110.0));

      bool recorded = false;
      const auto record = [&]
      {
        if (std::exchange(recorded, true))
        {
          return;
        }
        topOfBook ? sim.topOfBook(recordAt, recordAt + 1.0, 2.0, 2.0)
                  : sim.depth({{recordAt, 2.0}, {recordAt - 1.0, 9.0}},
                              {{recordAt + 1.0, 2.0}, {recordAt + 2.0, 9.0}});
      };
      const auto send = [&]
      { replaces ? sim.exec.replaceOrder(9, order) : sim.exec.submitOrder(order); };
      int seen = 0;
      const auto strategy = [&](const OrderEvent& ev)
      {
        if (feeds.empty() || ev.order.id != 1 || ev.status == OrderEventStatus::SUBMITTED ||
            ev.status == OrderEventStatus::REPLACE_ACCEPTED || seen++ != feedsOn)
        {
          return;
        }
        fedHalfWay += delayed ? 1 : 0;
        record();
        for (const auto& [feed, at] : feeds)
        {
          feed(sim, at);
        }
      };

      if (delayed)
      {
        sim.at(kSent);
        send();
        sim.take();
      }
      sim.strategy = strategy;
      sim.at(kRecord).latency(0);
      if (!delayed)
      {
        send();
      }
      record();
      sim.strategy = nullptr;
      Trail lines = sim.takeTimed();
      // Only one of the two has them at this time.
      std::erase(lines, "9 SUBMITTED 1");
      std::erase(lines, "9 REPLACE_ACCEPTED 9->1");
      // The instant one is refused without a reason.
      std::ranges::replace(lines, "9 REJECTED 1 late_post_only_crossed", "9 REJECTED 1 ");
      lines.push_back(sim.touch() + " " + sim.touch(OTHER));
      sim.at(20).exec.submitOrder(market(50, Side::BUY, 12.0));
      sim.exec.submitOrder(market(51, Side::SELL, 12.0));
      sim.at(21).depth({{104.0, 50.0}}, {{105.0, 50.0}});
      sim.at(22).depth({{95.0, 50.0}}, {{96.0, 50.0}});
      std::ranges::copy(sim.takeTimed(), std::back_inserter(lines));
      return lines;
    };
    const Trail delayed = play(true);
    ASSERT_EQ(delayed, play(false)) << "round " << round;
  }
  EXPECT_GT(fedHalfWay, 1000);
}

// === A callback that throws ===

TEST(DelayedRequestStandingBook, ARecordWhoseCallbackThrowsStands)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        throwOnFillOf(1, sim);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        EXPECT_THROW(sim.rise(feed), std::runtime_error);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
        EXPECT_EQ(sim.touch(), "102/103");
        sim.latency(0);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@103 taker");
      });
}

TEST(DelayedRequestStandingBook, ARecordWhoseCallbackThrowsStandsWithItsWholeDepth)
{
  DelayedSimulator sim;
  throwOnFillOf(1, sim);
  sim.stand();
  sim.send(market(1, Side::BUY, 1.0));
  EXPECT_THROW(sim.at(kRecord).depth({{102.0, 5.0}}, {{103.0, 1.0}, {105.0, 5.0}}),
               std::runtime_error);
  sim.take();
  sim.latency(0);
  sim.exec.submitOrder(market(2, Side::BUY, 2.0));
  EXPECT_EQ(lastOf(sim, 2), "FILLED 2 2@104 taker");
}

TEST(DelayedRequestStandingBook, ARecordWhoseCallbackThrewIsFromBeforeALaterOutage)
{
  // Also when the callback has moved the clock over the outage.
  for (const int64_t clockNs : {kRecord, int64_t{25}})
  {
    SCOPED_TRACE(clockNs);
    onEveryBookFeed(
        [clockNs](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&sim, clockNs](const OrderEvent& ev)
          {
            if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
            {
              sim.at(clockNs);
              throw std::runtime_error("the strategy gives up");
            }
          };
          sim.outage(OutageType::Total, 10, 20);
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));
          sim.latency(15 - kSent);
          sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          EXPECT_THROW(sim.rise(feed), std::runtime_error);
          sim.at(30).quote(feed, 106.0, 107.0);
          EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@107 taker");
        });
  }
}

TEST(DelayedRequestStandingBook, ARecordWhoseCallbackThrewIsNotTakenUpAgain)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        throwOnFillOf(1, sim);
        sim.stand();
        sim.rest(limit(9, Side::SELL, 1.0, 102.0));
        sim.send(market(1, Side::BUY, 1.0));
        EXPECT_THROW(sim.rise(feed), std::runtime_error);
        sim.take();
        sim.at(10).bookOfOther(99.0, 101.0);
        EXPECT_EQ(sim.take(), Trail{});
        sim.at(11).quote(feed, 102.0, 103.0);
        EXPECT_EQ(sim.take(), Trail{"FILLED 9 1@102 maker"});
      });
}

TEST(DelayedRequestStandingBook, ABookTheVenueHidesDoesNotStandWhenACallbackThrows)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        throwOnFillOf(2, sim);
        sim.on("FILLED 1 1@101 taker", [&sim, feed]
               { sim.at(12).quote(feed, 106.0, 107.0); });
        sim.outage(OutageType::StaleBook, 10, 20);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        EXPECT_THROW(sim.rise(feed), std::runtime_error);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@101 taker");
        EXPECT_EQ(sim.touch(), "102/103");
      });
}

TEST(DelayedRequestStandingBook, NothingWaitsAfterACallbackThrew)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        throwOnFillOf(1, sim);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        EXPECT_THROW(sim.rise(feed), std::runtime_error);
        sim.take();
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::ACCEPTED && ev.order.id == 2)
          {
            sim.at(11).quote(feed, 106.0, 107.0);
          }
        };
        sim.latency(0);
        sim.at(10).exec.submitOrder(market(2, Side::BUY, 1.0));
        EXPECT_EQ(sim.touch(), "106/107");
        sim.exec.submitOrder(market(3, Side::BUY, 1.0));
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@107 taker");
        EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@107 taker");
      });
}

// Order 1 feeds a book, and on the way to it order 2 throws.
TEST(DelayedRequestStandingBook, BooksBehindARecordWhoseCallbackThrowsStandInTheirOrder)
{
  for (const bool caught : {false, true})
  {
    SCOPED_TRACE(caught ? "the callback that feeds catches" : "nobody catches");
    onEveryBookFeed(
        [caught](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&sim, caught, feed](const OrderEvent& ev)
          {
            if (ev.status != OrderEventStatus::FILLED)
            {
              return;
            }
            if (ev.order.id == 2)
            {
              throw std::runtime_error("the strategy gives up");
            }
            try
            {
              sim.quote(feed, 104.0, 105.0);
            }
            catch (const std::runtime_error&)
            {
              if (!caught)
              {
                throw;
              }
            }
          };
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));
          sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          if (caught)
          {
            EXPECT_NO_THROW(sim.rise(feed));
          }
          else
          {
            EXPECT_THROW(sim.rise(feed), std::runtime_error);
          }
          EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@101 taker");
          EXPECT_EQ(sim.touch(), "104/105");
          sim.take();
          sim.strategy = nullptr;
          sim.latency(0);
          sim.at(10).exec.submitOrder(market(3, Side::BUY, 1.0));
          EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@105 taker");
        });
  }
}

// === A callback that moves the clock ===

TEST(DelayedRequestStandingBook, AnOutageBetweenTheRecordAndALaterOneComesAfterTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.at(25).quote(feed, 106.0, 107.0);
          }
        };
        sim.outage(OutageType::Total, 10, 20);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.latency(kRecord - kSent);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.latency(15 - kSent);
        sim.exec.submitOrder(market(3, Side::BUY, 1.0));
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker", "ACCEPTED 2",
                                     "FILLED 2 1@103 taker", "ACCEPTED 3", "FILLED 3 1@107 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ARecordIsAppliedAsOfItsOwnTimeWhereverTheClockGoes)
{
  for (const OrderEventStatus feedsOn : {OrderEventStatus::ACCEPTED, OrderEventStatus::FILLED})
  {
    SCOPED_TRACE(feedsOn == OrderEventStatus::ACCEPTED ? "half way" : "at the end");
    onEveryBookFeed(
        [feedsOn](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&sim, feedsOn, feed](const OrderEvent& ev)
          {
            if (ev.status == feedsOn && ev.order.id == 1)
            {
              sim.at(12).quote(feed, 96.0, 97.0);
              sim.at(20).quote(feed, 106.0, 107.0);
            }
          };
          sim.stand();
          sim.rest(goodTill(limit(9, Side::BUY, 1.0, 98.0), 15));
          sim.send(market(1, Side::BUY, 1.0));
          for (const auto& [id, dueNs] : {std::pair<OrderId, int64_t>{2, 15}, {3, 20}})
          {
            sim.latency(dueNs - kSent);
            sim.exec.submitOrder(market(id, Side::BUY, 1.0));
          }
          sim.take();
          sim.rise(feed);
          EXPECT_EQ(sim.trailOf(9), Trail{"FILLED 9 1@98 maker"});
          EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@97 taker");
          EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@107 taker");
        });
  }
}

// The callback of order 2 moves the clock on while the book of order 1 still
// waits for what is due before the record.
TEST(DelayedRequestStandingBook, ABookThatWaitsIsAppliedAsOfItsOwnTimeToo)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status != OrderEventStatus::FILLED)
          {
            return;
          }
          if (ev.order.id == 1)
          {
            sim.at(12).quote(feed, 96.0, 97.0);
          }
          else if (ev.order.id == 2)
          {
            sim.at(30).quote(feed, 106.0, 107.0);
          }
        };
        sim.outage(OutageType::Total, 20, 25);
        sim.stand();
        sim.rest(goodTill(limit(9, Side::BUY, 1.0, 98.0), 15));
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        const std::tuple<OrderId, int64_t, const char*> later[] = {
            {3, 10, "103"}, {4, 12, "97"}, {5, 15, "97"}, {6, 22, "107"}, {7, 30, "107"}};
        for (const auto& [id, dueNs, price] : later)
        {
          sim.latency(dueNs - kSent);
          sim.exec.submitOrder(market(id, Side::BUY, 1.0));
        }
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.trailOf(9), Trail{"FILLED 9 1@98 maker"});
        for (const auto& [id, dueNs, price] : later)
        {
          SCOPED_TRACE(dueNs);
          EXPECT_EQ(lastOf(sim, id),
                    "FILLED " + std::to_string(id) + " 1@" + price + " taker");
        }
        EXPECT_EQ(sim.touch(), "106/107");
      });
}

// The same for a print and for a bar of any kind.
TEST(DelayedRequestStandingBook, APrintOrABarThatWaitsIsAppliedAsOfItsOwnTimeToo)
{
  for (const FeedAt feed : {kAnyFeed[2], kAnyFeed[3], kAnyFeed[4], kAnyFeed[5]})
  {
    SCOPED_TRACE(&feed - kAnyFeed);
    DelayedSimulator sim;
    sim.on("FILLED 1 1@101 taker", [&sim, feed]
           { feed(sim.at(12), 96.0); });
    sim.on("FILLED 2 1@101 taker", [&sim]
           { sim.at(30); });
    sim.stand();
    sim.send(market(1, Side::BUY, 1.0));
    sim.exec.submitOrder(market(2, Side::BUY, 1.0));
    for (const auto& [id, dueNs] : {std::pair<OrderId, int64_t>{3, 12}, {4, 13}})
    {
      sim.latency(dueNs - kSent);
      sim.exec.submitOrder(market(id, Side::BUY, 1.0));
    }
    sim.rise();
    EXPECT_EQ(sim.filled(3), 1.0);
    EXPECT_EQ(sim.trailOf(4), Trail{"SUBMITTED 4"});
  }
}

TEST(DelayedRequestStandingBook, ABarThatWaitsEndsAtTheTimeOfItsCall)
{
  for (const FeedAt feed : {kAnyFeed[3], kAnyFeed[4], kAnyFeed[5]})
  {
    const auto barAt12 = [feed](DelayedSimulator& sim)
    {
      sim.on("FILLED 1 1@101 taker", [&sim, feed]
             { feed(sim.at(12), 96.0); });
      sim.on("FILLED 2 1@101 taker", [&sim]
             { sim.at(30); });
      sim.stand();
      sim.rest(limit(9, Side::SELL, 1.0, 120.0));
      sim.send(market(1, Side::BUY, 1.0));
      sim.exec.submitOrder(market(2, Side::BUY, 1.0));
      sim.rise();
      sim.take();
    };
    {
      DelayedSimulator sim;
      barAt12(sim);
      const auto at = [](double price)
      { return Price::fromDouble(price); };
      sim.at(40).exec.onBar(SYM, at(100.0), at(125.0), at(99.0), at(101.0), UnixNanos::fromRaw(20));
      EXPECT_EQ(sim.take(), Trail{"FILLED 9 1@120 maker"});
    }
    {
      // Nothing says that a bar has ended at 30 before this one.
      DelayedSimulator sim;
      barAt12(sim);
      sim.latency(0);
      sim.inBarCallback([&sim]
                        { sim.exec.submitOrder(market(3, Side::BUY, 1.0)); });
      sim.flatBar(100.0);
      EXPECT_EQ(sim.take(), Trail{});
      sim.at(31).flatBar(100.0);
      EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@100 taker");
    }
  }
}

TEST(DelayedRequestStandingBook, ABookThatIsHiddenWhileItWaitsCarriesOutWhatIsDueByItsTime)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("FILLED 1 1@101 taker", [&sim, feed]
               { sim.at(12).quote(feed, 106.0, 107.0); });
        sim.on("FILLED 2 1@101 taker", [&sim]
               { sim.at(18); });
        sim.outage(OutageType::StaleBook, 10, 20);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        for (const auto& [id, dueNs] : {std::pair<OrderId, int64_t>{3, 12}, {4, 13}})
        {
          sim.latency(dueNs - kSent);
          sim.exec.submitOrder(market(id, Side::BUY, 1.0));
        }
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@103 taker");
        EXPECT_EQ(sim.trailOf(4), Trail{"SUBMITTED 4"});
        EXPECT_EQ(sim.touch(), "102/103");
      });
}

TEST(DelayedRequestStandingBook, WhatIsFedWhileAHiddenBookCarriesARequestOutIsNotHidden)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("FILLED 1 1@101 taker", [&sim, feed]
               { sim.at(12).quote(feed, 106.0, 107.0); });
        sim.on("FILLED 2 1@103 taker", [&sim]
               { sim.bar(110.0); });
        sim.outage(OutageType::StaleBook, 10, 20);
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.latency(11 - kSent);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@103 taker");
        EXPECT_EQ(sim.touch(), "110/110");
      });
}

TEST(DelayedRequestStandingBook, WhatIsFedWhileAWaitingBookFindsAnOutageComesAfterThatBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("FILLED 1 1@101 taker", [&sim, feed]
               { sim.at(12).quote(feed, 106.0, 107.0); });
        sim.on("CANCELED 9", [&sim, feed]
               { sim.quote(feed, 108.0, 109.0); });
        sim.outage(OutageType::Total, 10, 11, OnOutage::CANCEL_ALL);
        sim.stand();
        sim.rest(limit(9, Side::BUY, 1.0, 90.0));
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.trailOf(9), Trail{"CANCELED 9"});
        EXPECT_EQ(sim.touch(), "108/109");
        sim.latency(0);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@109 taker");
      });
}

TEST(DelayedRequestStandingBook, ARecordRefreshesAnIcebergByItsTimeAndNotByTheClock)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("FILLED 1 1@101 taker", [&sim]
               { sim.at(12); });
        sim.exec.setIcebergRefreshLatency(8);
        sim.stand();
        sim.rest(iceberg(9, Side::SELL, 10.0, 2.0, 102.0));
        sim.at(2).book(102.0, 103.0);  // the next slice is due at 10
        EXPECT_EQ(sim.take(), Trail{"PARTIALLY_FILLED 9 2@102 maker"});
        sim.book(99.0, 101.0);
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.trailOf(9), Trail{});
        sim.at(13).quote(feed, 102.0, 103.0);
        EXPECT_EQ(sim.trailOf(9), Trail{"PARTIALLY_FILLED 9 2@102 maker"});
      });
}

TEST(DelayedRequestStandingBook, ABarThatACallbackFeedsEndsAtTheTimeOfItsCall)
{
  DelayedSimulator sim;
  sim.strategy = [&sim](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::ACCEPTED && ev.order.id == 1)
    {
      sim.at(10).flatBar(100.0);
      sim.at(18);
    }
  };
  sim.stand();
  sim.rest(limit(9, Side::SELL, 1.0, 120.0));
  sim.send(market(1, Side::BUY, 1.0));
  sim.rise();
  sim.take();
  sim.at(20).exec.onBar(SYM, Price::fromDouble(100.0), Price::fromDouble(125.0),
                        Price::fromDouble(99.0), Price::fromDouble(101.0), UnixNanos::fromRaw(10));
  EXPECT_EQ(sim.take(), Trail{"FILLED 9 1@120 maker"});
}

TEST(DelayedRequestStandingBook, ABarThatACallbackFeedsIsInForceBeforeTheNextOne)
{
  for (const bool range : {false, true})
  {
    SCOPED_TRACE(range ? "then a bar with its range" : "then a bar with its close");
    DelayedSimulator sim;
    sim.strategy = [&sim, range](const OrderEvent& ev)
    {
      if (ev.status != OrderEventStatus::ACCEPTED || ev.order.id != 1)
      {
        return;
      }
      const auto at = [](double price)
      { return Price::fromDouble(price); };
      sim.at(10).exec.onBar(SYM, at(103.0), at(125.0), at(102.0), at(104.0), UnixNanos::fromRaw(2));
      sim.at(12);
      range ? sim.exec.onBar(SYM, at(105.0), at(103.0), at(104.0)) : sim.bar(104.0);
    };
    sim.stand();
    sim.rest(limit(9, Side::SELL, 1.0, 120.0));
    sim.send(market(1, Side::BUY, 1.0));
    sim.rise();
    EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "10 FILLED 9 1@120 maker",
                                      "12 FILLED 1 1@104 taker"}));
  }
}

TEST(DelayedRequestStandingBook, ARecordCarriesOutWhatIsDueByItsTimeAndNotByTheClock)
{
  for (const bool outage : {false, true})
  {
    SCOPED_TRACE(outage ? "over an outage" : "over nothing");
    onEveryBookFeed(
        [outage](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&sim](const OrderEvent& ev)
          {
            if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
            {
              sim.at(25);
            }
          };
          if (outage)
          {
            sim.outage(OutageType::Total, 10, 20);
          }
          sim.stand();
          sim.rest(goodTill(limit(9, Side::BUY, 1.0, 90.0), 15));
          sim.send(market(1, Side::BUY, 1.0));
          sim.latency(15 - kSent);
          sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          sim.take();
          sim.rise(feed);
          EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker"}));
          sim.at(30).quote(feed, 209.0, 211.0);
          EXPECT_EQ(sim.trailOf(9), Trail{"EXPIRED 9"});
          EXPECT_EQ(lastOf(sim, 2),
                    outage ? "FILLED 2 1@211 taker" : "FILLED 2 1@103 taker");
        });
  }
}

TEST(DelayedRequestStandingBook, ARequestACallbackMakesLaterThanTheRecordMeetsTheRecord)
{
  for (const int64_t clockNs : {kRecord, kRecord + 1})
  {
    SCOPED_TRACE(clockNs);
    onEveryBookFeed(
        [clockNs](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&sim, clockNs](const OrderEvent& ev)
          {
            if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
            {
              sim.latency(0);
              sim.at(clockNs).exec.submitOrder(market(3, Side::BUY, 1.0));
            }
          };
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));
          sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          sim.rise(feed);
          EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@101 taker");
          EXPECT_EQ(lastOf(sim, 3), clockNs == kRecord ? "FILLED 3 1@101 taker"
                                                       : "FILLED 3 1@103 taker");
        });
  }
}

TEST(DelayedRequestStandingBook, AnOutageThatARequestOfACallbackFindsComesAfterTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.at(25).exec.cancelOrder(9);
          }
        };
        sim.outage(OutageType::Total, 10, 20);
        sim.stand();
        sim.rest(limit(9, Side::BUY, 1.0, 90.0));
        sim.send(market(1, Side::BUY, 1.0));
        sim.latency(15 - kSent);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.rise(feed);
        sim.at(30).quote(feed, 209.0, 211.0);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@211 taker");
      });
}

// The records that wait can end what a request is about, or let its id go.
TEST(DelayedRequestStandingBook, ABarIsWalkedToItsEndBeforeTheBookBehindIt)
{
  // Order 5 is filled inside the bar, and its callback asks for something at a
  // time when the book behind the bar has come already.
  const std::function<void(DelayedSimulator&)> bars[] = {
      [](DelayedSimulator& sim)
      { sim.flatBar(95.0); },
      [](DelayedSimulator& sim)
      {
        sim.exec.onBar(SYM, Price::fromDouble(97.0), Price::fromDouble(94.0),
                       Price::fromDouble(95.0));
      },
      [](DelayedSimulator& sim)
      { sim.bar(95.0); },
  };
  const std::function<void(DelayedSimulator&)> requests[] = {
      [](DelayedSimulator& sim)
      { sim.exec.submitOrder(limit(30, Side::BUY, 1.0, 50.0)); },
      [](DelayedSimulator& sim)
      { sim.exec.cancelOrder(9); },
      [](DelayedSimulator& sim)
      { sim.exec.cancelAllOrders(OTHER); },
  };
  for (const auto& bar : bars)
  {
    for (const auto& request : requests)
    {
      SCOPED_TRACE(std::to_string(&bar - bars) + " " + std::to_string(&request - requests));
      onEveryBookFeed(
          [&](DelayedSimulator& sim, Feed feed)
          {
            std::string after;
            sim.on("FILLED 1 1@101 taker", [&]
                   { bar(sim.at(11)); });
            sim.on("FILLED 2 1@101 taker", [&]
                   {
                     sim.at(12).quote(feed, 200.0, 201.0);
                     after = sim.touch(); });
            sim.strategy = [&, before = std::move(sim.strategy)](const OrderEvent& ev)
            {
              before(ev);
              if (ev.status == OrderEventStatus::FILLED && ev.order.id == 5)
              {
                request(sim.at(13));
              }
            };
            sim.stand();
            sim.rest(limit(5, Side::BUY, 1.0, 96.0));
            sim.rest(limit(9, Side::BUY, 1.0, 40.0));
            sim.send(market(1, Side::BUY, 1.0));
            sim.exec.submitOrder(market(2, Side::BUY, 1.0));
            sim.latency(0);
            sim.rise(feed);
            EXPECT_DOUBLE_EQ(sim.filled(5), 1.0);
            EXPECT_EQ(after, "200/201");
            EXPECT_EQ(sim.touch(), "200/201");
          });
    }
  }
}

TEST(DelayedRequestStandingBook, ABarThatIsOverKeepsNoRequestFromTheBookBehindTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("FILLED 1 1@101 taker", [&]
               { sim.at(12).quote(feed, 200.0, 201.0); });
        sim.on("FILLED 2 1@101 taker", [&]
               { sim.at(13).exec.submitOrder(market(3, Side::BUY, 1.0)); });
        sim.at(1).bar(100.0);
        sim.at(2).quote(feed, 99.0, 101.0);
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.latency(0);
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@201 taker");
      });
}

TEST(DelayedRequestStandingBook, ABarThatWaitedKeepsNoRequestFromTheBookThatFollowsIt)
{
  // Three records are taken in a row: the book of 9, a bar of 11 and a book of
  // the other symbol at 13, which finds order 3 due at 12.
  DelayedSimulator sim;
  sim.on("FILLED 1 1@101 taker", [&]
         { sim.at(11).bar(95.0); });
  sim.on("FILLED 2 1@101 taker", [&]
         { sim.at(13).bookOfOther(60.0, 61.0); });
  sim.on("FILLED 3 1@51 taker", [&]
         { sim.at(14).exec.submitOrder(ofOther(market(4, Side::BUY, 1.0))); });
  sim.stand();
  sim.bookOfOther(49.0, 51.0);
  sim.send(market(1, Side::BUY, 1.0));
  sim.exec.submitOrder(market(2, Side::BUY, 1.0));
  sim.latency(12 - kSent);
  sim.exec.submitOrder(ofOther(market(3, Side::BUY, 1.0)));
  sim.latency(0);
  sim.rise();
  EXPECT_EQ(lastOf(sim, 4), "FILLED 4 1@61 taker");
}

TEST(DelayedRequestStandingBook, ACancelOfACallbackLaterThanABarComesAfterItsOpen)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("FILLED 1 1@101 taker", [&sim]
               { sim.at(12).flatBar(110.0); });
        sim.on("FILLED 2 1@101 taker", [&sim]
               { sim.at(13).exec.cancelOrder(9); });
        sim.stand();
        sim.at(2).inBarCallback([&sim]
                                { sim.exec.submitOrder(market(9, Side::BUY, 1.0)); });
        sim.send(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.latency(0);
        sim.rise(feed);
        const Trail trail = sim.trailOf(9);
        EXPECT_EQ(std::ranges::count(trail, "FILLED 9 1@110 taker"), 1);
        EXPECT_EQ(std::ranges::count(trail, "CANCELED 9"), 0);
      });
}

TEST(DelayedRequestStandingBook, ABracketCanceledLaterThanTheRecordHasTheFillOfTheRecord)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("FILLED 1 1@101 taker", [&sim]
               {
                 sim.latency(0);
                 sim.at(10).exec.cancelBracket(1); });
        sim.stand();
        sim.latency(0);
        sim.exec.submitBracket(bracket(1, 100.0, 110.0, 90.0));
        sim.latency(kLatency);
        sim.take();
        sim.send(market(1, Side::BUY, 1.0));
        sim.fall(feed);
        EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@100 maker");
        EXPECT_EQ(lastOf(sim, 4), "CANCELED 4");
        EXPECT_EQ(lastOf(sim, 5), "CANCELED 5");
      });
}

TEST(DelayedRequestStandingBook, AnIdTheRecordLetsGoIsFreeForAPairOfACallbackLaterThanIt)
{
  const std::function<void(DelayedSimulator&)> pairs[] = {
      [](DelayedSimulator& sim)
      {
        sim.exec.submitOCO({.order1 = limit(9, Side::BUY, 1.0, 95.0),
                            .order2 = limit(10, Side::SELL, 1.0, 105.0)});
      },
      [](DelayedSimulator& sim)
      { sim.exec.submitBracket(bracket(3, 95.0, 110.0, 90.0)); },  // the ids 9, 10 and 11
  };
  for (const auto& submitPair : pairs)
  {
    SCOPED_TRACE(&submitPair - pairs);
    onEveryBookFeed(
        [&submitPair](DelayedSimulator& sim, Feed feed)
        {
          sim.on("FILLED 1 1@101 taker", [&]
                 {
                   sim.latency(0);
                   submitPair(sim.at(10)); });
          sim.stand();
          sim.rest(limit(9, Side::BUY, 1.0, 100.0));
          sim.send(market(1, Side::BUY, 1.0));
          sim.fall(feed);
          EXPECT_EQ(sim.trailOf(9),
                    (Trail{"FILLED 9 1@100 maker", "SUBMITTED 9", "ACCEPTED 9"}));
        });
  }
}

// === A callback that resets ===

TEST(DelayedRequestStandingBook, ARequestThatFindsTheRunResetDoesNotReachTheNewOne)
{
  const std::function<void(DelayedSimulator&)> requests[] = {
      [](DelayedSimulator& sim)
      { sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 95.0)); },
      [](DelayedSimulator& sim)
      {
        sim.exec.submitOCO({.order1 = limit(9, Side::BUY, 1.0, 95.0),
                            .order2 = limit(10, Side::SELL, 1.0, 105.0)});
      },
      [](DelayedSimulator& sim)
      { sim.exec.submitBracket(bracket(3, 95.0, 110.0, 90.0)); },
  };
  for (const auto& request : requests)
  {
    SCOPED_TRACE(&request - requests);
    onEveryBookFeed(
        [&request](DelayedSimulator& sim, Feed feed)
        {
          sim.on("FILLED 1 1@101 taker", [&]
                 { request(sim.at(10)); });
          sim.on("FILLED 2 1@101 taker", [&sim]
                 { sim.exec.reset(); });
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));
          sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          sim.rise(feed);
          sim.at(20).quote(feed, 99.0, 101.0);
          EXPECT_EQ(sim.trailOf(9), Trail{});
          EXPECT_FALSE(sim.listed(9));
        });
  }
}

namespace
{
// Starts the next run on the same executor: the clock is at 1 again, the
// market stands at 99/101 and order 21 rests.
void startOver(DelayedSimulator& sim, const Order& resting = limit(21, Side::BUY, 1.0, 90.0))
{
  sim.exec.reset();
  sim.clock.reset();
  sim.stand();
  sim.rest(resting);
}
}  // namespace

TEST(DelayedRequestStandingBook, TheRecordOfARunThatWasResetEndsNothingInTheNextOne)
{
  for (const Feed feed : kFeeds)
  {
    SCOPED_TRACE(nameOf(feed));
    {
      DelayedSimulator sim;
      sim.on("CANCELED 1", [&sim]
             { startOver(sim, goodTill(limit(21, Side::BUY, 1.0, 90.0), 4)); });
      sim.stand();
      sim.rest(limit(1, Side::BUY, 1.0, 95.0));
      sim.at(kSent).exec.cancelOrder(1);
      sim.latency(8 - kSent);
      sim.exec.cancelOrder(1);
      sim.at(kRecord).feed(feed, 102.0);
      EXPECT_EQ(sim.take(), Trail{});
      EXPECT_DOUBLE_EQ(sim.left(21), 1.0);
    }
    {
      // The slice the next run waits for is due at 4.
      DelayedSimulator sim;
      sim.exec.setIcebergRefreshLatency(3);
      sim.on("CANCELED 1", [&sim]
             {
               startOver(sim, iceberg(21, Side::SELL, 10.0, 2.0, 102.0));
               sim.book(102.0, 103.0); });
      sim.stand();
      sim.rest(limit(1, Side::BUY, 1.0, 95.0));
      sim.at(kSent).exec.cancelOrder(1);
      sim.at(kRecord).feed(feed, 102.0);
      sim.at(2).book(102.0, 103.0);
      EXPECT_DOUBLE_EQ(sim.filled(21), 2.0);
      sim.at(4).book(102.0, 103.0);
      EXPECT_DOUBLE_EQ(sim.filled(21), 4.0);
    }
  }
}

TEST(DelayedRequestStandingBook, TheRecordOfARunThatWasResetIsNoTimeOfTheNextOne)
{
  // The clock of the next run is at 1 when the record of 100 goes on. What it
  // comes from: the first step of the record, or its fill of order 1.
  const auto nextRun = [](DelayedSimulator& sim)
  {
    startOver(sim, goodTill(limit(21, Side::BUY, 1.0, 50.0), 50));
    sim.latency(49);
    sim.exec.submitOrder(market(22, Side::BUY, 1.0));
  };
  for (const Feed feed : kFeeds)
  {
    SCOPED_TRACE(nameOf(feed));
    DelayedSimulator sim;
    sim.on("FILLED 1 1@95 maker", [&]
           { nextRun(sim); });
    sim.stand();
    sim.rest(limit(1, Side::BUY, 1.0, 95.0));
    sim.at(100).feed(feed, 94.0);
    EXPECT_EQ(sim.trailOf(21), Trail{});
    EXPECT_EQ(sim.trailOf(22), Trail{"SUBMITTED 22"});
  }
  const std::function<void(DelayedSimulator&)> bars[] = {
      [](DelayedSimulator& sim)
      {
        sim.exec.onBar(SYM, Price::fromDouble(100.0), Price::fromDouble(94.0),
                       Price::fromDouble(98.0));
      },
      [](DelayedSimulator& sim)
      {
        sim.exec.onBar(SYM, Price::fromDouble(97.0), Price::fromDouble(100.0),
                       Price::fromDouble(94.0), Price::fromDouble(98.0));
      },
  };
  for (const auto& bar : bars)
  {
    SCOPED_TRACE(&bar - bars);
    DelayedSimulator sim;
    sim.on("FILLED 1 1@94 taker", [&]
           { nextRun(sim); });
    sim.on("FILLED 1 1@95 maker", [&]
           { nextRun(sim); });
    sim.stand();
    sim.rest(limit(1, Side::BUY, 1.0, 95.0));
    bar(sim.at(100));
    EXPECT_EQ(sim.trailOf(21), Trail{});
    EXPECT_EQ(sim.trailOf(22), Trail{"SUBMITTED 22"});
  }
  for (const OrderEventStatus position :
       {OrderEventStatus::MARKET_POSITION_CHANGED, OrderEventStatus::QUEUE_POSITION_UPDATED})
  {
    onEveryBookFeed(
        [&](DelayedSimulator& sim, Feed feed)
        {
          SCOPED_TRACE(static_cast<int>(position));
          Trail nextTrail;
          bool done = false;
          sim.stand();
          sim.exec.setQueueModel(QueueModel::TOB, 1);
          sim.rest(limit(1, Side::BUY, 1.0, 99.0));
          sim.exec.setOrderEventCallback(
              [&](const OrderEvent& ev)
              {
                if (done && ev.order.id > 20 && ev.status != OrderEventStatus::MARKET_POSITION_CHANGED &&
                    ev.status != OrderEventStatus::QUEUE_POSITION_UPDATED)
                {
                  nextTrail.push_back(describe(ev));
                }
                if (ev.status == position && !std::exchange(done, true))
                {
                  nextRun(sim);
                  nextTrail.clear();
                }
              });
          sim.at(100);
          const std::pmr::vector<BookLevel> bids{
              {Price::fromDouble(99.0), Quantity::fromDouble(2.0)}};
          const std::pmr::vector<BookLevel> asks{
              {Price::fromDouble(101.0), Quantity::fromDouble(2.0)}};
          feed == Feed::Book ? sim.exec.onBookUpdate(SYM, bids, asks)
                             : sim.exec.onTopOfBook(SYM, bids, asks);
          ASSERT_TRUE(done);
          EXPECT_EQ(nextTrail, Trail{});
          EXPECT_DOUBLE_EQ(sim.left(21), 1.0);
        });
  }
}

TEST(DelayedRequestStandingBook, AHeldRequestThatStartsTheNextRunLeavesItsTimeToIt)
{
  // The venue takes no orders from 3 to 7, so the record of 100 lets order 1 go.
  const auto letGo = [](Feed feed, const std::function<void(DelayedSimulator&)>& nextRun,
                        const Order* restingBefore = nullptr)
  {
    auto sim = std::make_unique<DelayedSimulator>();
    sim->latency(0);
    sim->exec.setIcebergRefreshLatency(5);
    sim->outage(OutageType::SubmitOnlyDown, 3, 7);
    sim->stand();
    if (restingBefore != nullptr)
    {
      sim->exec.submitOrder(*restingBefore);
    }
    sim->at(2).book(99.0, 101.0);
    sim->at(5).exec.submitOrder(market(1, Side::BUY, 1.0));
    bool done = false;
    sim->strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1 && !std::exchange(done, true))
      {
        nextRun(*sim);
      }
    };
    sim->at(100).feed(feed, 99.0);
    sim->strategy = {};
    EXPECT_TRUE(done);
    return sim;
  };
  for (const Feed feed : kFeeds)
  {
    SCOPED_TRACE(nameOf(feed));
    const auto tillFifty = letGo(feed, [](DelayedSimulator& sim)
                                 { startOver(sim, goodTill(limit(21, Side::BUY, 1.0, 50.0), 50)); });
    EXPECT_EQ(tillFifty->trailOf(21), Trail{});
    EXPECT_DOUBLE_EQ(tillFifty->left(21), 1.0);

    // Two lots of the iceberg trade at 1, the next two are there from 6 on.
    const Order before = iceberg(8, Side::BUY, 10.0, 2.0, 95.0);
    const auto slices = letGo(
        feed,
        [](DelayedSimulator& sim)
        {
          startOver(sim, iceberg(21, Side::BUY, 10.0, 2.0, 95.0));
          sim.trade(95.0, 2.0, Side::SELL);
          sim.book(99.0, 101.0);
          sim.trade(94.0, 2.0, Side::SELL); },
        &before);
    const double atOne = slices->filled(21);
    slices->at(2).trade(94.0, 2.0, Side::SELL);
    EXPECT_DOUBLE_EQ(slices->filled(21), atOne);
    slices->at(6).trade(94.0, 2.0, Side::SELL);
    EXPECT_GT(slices->filled(21), atOne);
  }
}

TEST(DelayedRequestStandingBook, ARequestThatStartsTheNextRunByWhatItFindsDoesNothingInIt)
{
  // Order 9 of the first run and order 9 of the next one: a request that was
  // made for the first must leave the second alone.
  const std::function<void(DelayedSimulator&)> requests[] = {
      [](DelayedSimulator& sim)
      { sim.exec.cancelOrder(9); },
      [](DelayedSimulator& sim)
      { sim.exec.replaceOrder(9, limit(9, Side::BUY, 1.0, 94.0)); },
      [](DelayedSimulator& sim)
      { sim.exec.cancelAllOrders(SYM); },
      [](DelayedSimulator& sim)
      { sim.exec.cancelBracket(3); },
      [](DelayedSimulator& sim)
      { sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 94.0)); },
      [](DelayedSimulator& sim)
      { sim.exec.submitOrder(limit(30, Side::BUY, 1.0, 94.0)); },
  };
  const auto nextRun = [](DelayedSimulator& sim, bool withBracket)
  {
    sim.exec.reset();
    sim.clock.reset();
    sim.latency(0);
    sim.stand();
    if (withBracket)
    {
      sim.exec.submitBracket(bracket(3, 95.0, 130.0, 80.0));
    }
    else
    {
      sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 95.0));
    }
    sim.events.clear();
  };
  for (const auto& request : requests)
  {
    const auto which = &request - requests;
    SCOPED_TRACE(which);
    const auto firstRun = [&](DelayedSimulator& sim)
    {
      sim.stand();
      sim.latency(0);
      if (which == 3)
      {
        sim.exec.submitBracket(bracket(3, 95.0, 130.0, 80.0));
      }
      else
      {
        sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 95.0));
      }
      sim.latency(kLatency);
      sim.events.clear();
    };
    onEveryBookFeed(
        [&](DelayedSimulator& sim, Feed feed)
        {
          // The record that waits fills order 8.
          sim.on("FILLED 1 1@101 taker", [&]
                 { request(sim.at(12)); });
          sim.on("FILLED 8 1@101.5 maker", [&]
                 { nextRun(sim, which == 3); });
          firstRun(sim);
          sim.rest(limit(8, Side::SELL, 1.0, 101.5));
          sim.send(market(1, Side::BUY, 1.0));
          sim.rise(feed);
          EXPECT_EQ(sim.take(), Trail{});
          EXPECT_DOUBLE_EQ(sim.left(9), 1.0);
          EXPECT_FALSE(sim.listed(30));
        });
    {
      // The request finds the outage that cancels order 8. Apart from the
      // bracket there is no order 9 yet.
      DelayedSimulator sim;
      sim.outage(OutageType::Total, 6, 7, OnOutage::CANCEL_ALL);
      sim.stand();
      if (which == 3)
      {
        sim.latency(0);
        sim.exec.submitBracket(bracket(3, 95.0, 130.0, 80.0));
      }
      sim.rest(limit(8, Side::SELL, 1.0, 110.0));
      sim.on("CANCELED 8", [&]
             { nextRun(sim, which == 3); });
      request(sim.at(12));
      EXPECT_EQ(sim.take(), Trail{});
      EXPECT_DOUBLE_EQ(sim.left(9), 1.0);
      EXPECT_FALSE(sim.listed(30));
    }
  }
}

TEST(DelayedRequestStandingBook, AnOutageOfARunThatWasResetCancelsNothingInTheNextOne)
{
  // What the reset comes from: a request due before the outage, the outage
  // itself with another behind it, an outage that lasted when it was attached.
  const std::function<void(DelayedSimulator&)> before[] = {
      [](DelayedSimulator& sim)
      {
        sim.outage(OutageType::Total, 6, 7, OnOutage::CANCEL_ALL);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 95.0));
        sim.at(kSent).exec.cancelOrder(1);
      },
      [](DelayedSimulator& sim)
      {
        sim.outage(OutageType::Total, 4, 5, OnOutage::CANCEL_ALL);
        sim.outage(OutageType::Total, 6, 7, OnOutage::CANCEL_ALL);
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 95.0));
      },
      [](DelayedSimulator& sim)
      {
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 95.0));
        sim.at(5).outage(OutageType::Total, 4, 30, OnOutage::CANCEL_ALL);
      },
  };
  for (const auto& run : before)
  {
    for (const Feed feed : kFeeds)
    {
      SCOPED_TRACE(std::string(nameOf(feed)) + " " + std::to_string(&run - before));
      DelayedSimulator sim;
      sim.on("CANCELED 1", [&sim]
             { startOver(sim); });
      run(sim);
      sim.at(kRecord).feed(feed, 102.0);
      EXPECT_EQ(sim.take(), Trail{});
      EXPECT_DOUBLE_EQ(sim.left(21), 1.0);
      EXPECT_EQ(sim.touch(), "99/101");
    }
  }
}

TEST(DelayedRequestStandingBook, AnOutageOfARunThatWasResetTakesNoBookOfTheNextOneAway)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.on("CANCELED 1", [&sim]
               { startOver(sim); });
        sim.stand();
        sim.rest(limit(1, Side::BUY, 1.0, 95.0));
        sim.at(35).outage(OutageType::Total, 30, 60, OnOutage::CANCEL_ALL);
        sim.at(40).quote(feed, 102.0, 103.0);
        sim.take();
        sim.send(market(2, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@101 taker");
      });
}

TEST(DelayedRequestStandingBook, ARecordForgottenByAResetIsNotTheNextEventOfTheNewRun)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.strategy = [&sim, feed](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::FILLED && ev.order.id == 1)
          {
            sim.exec.reset();
            sim.quote(feed, 49.0, 51.0);
            sim.sendForTheNextEvent(market(2, Side::BUY, 1.0));
          }
        };
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.rise(feed);
        EXPECT_EQ(sim.trailOf(2), Trail{"SUBMITTED 2"});
        sim.at(12).quote(feed, 59.0, 61.0);
        EXPECT_EQ(lastOf(sim, 2), "FILLED 2 1@61 taker");
      });
}

TEST(DelayedRequestStandingBook, ARecordForgottenByAResetCarriesNothingOutInTheNewRun)
{
  // The callback that resets is the one of the record, or the one of a book
  // that waits behind it.
  for (const OrderId resets : {1, 2})
  {
    SCOPED_TRACE(resets);
    onEveryBookFeed(
        [resets](DelayedSimulator& sim, Feed feed)
        {
          sim.strategy = [&sim, resets, feed](const OrderEvent& ev)
          {
            if (ev.status != OrderEventStatus::FILLED || ev.order.id > 2)
            {
              return;
            }
            if (ev.order.id == resets)
            {
              sim.exec.reset();
              sim.clock.reset(UnixNanos::fromRaw(1));
              sim.quote(feed, 49.0, 51.0);
              sim.latency(4);
              sim.exec.submitOrder(market(21, Side::BUY, 1.0));
              sim.at(8);
              return;
            }
            sim.quote(feed, 104.0, 105.0);
          };
          sim.stand();
          sim.send(market(1, Side::BUY, 1.0));
          sim.exec.submitOrder(market(2, Side::BUY, 1.0));
          sim.rise(feed);
          EXPECT_EQ(sim.trailOf(21), Trail{"SUBMITTED 21"});
          EXPECT_EQ(sim.touch(), "49/51");
          sim.at(12).quote(feed, 59.0, 61.0);
          EXPECT_EQ(lastOf(sim, 21), "FILLED 21 1@51 taker");
        });
  }
}

TEST(DelayedRequestStandingBook, ACancelOfABracketOfARunThatWasResetLeavesTheNextOneAlone)
{
  DelayedSimulator sim;
  sim.latency(0);
  sim.on("CANCELED 3", [&sim]
         {
           sim.exec.reset();
           sim.clock.reset();
           sim.stand();
           sim.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0)); });
  sim.stand();
  sim.exec.submitBracket(bracket(1, 100.0, 110.0, 90.0));
  sim.exec.cancelBracket(1);
  EXPECT_EQ(lastOf(sim, 3), "FILLED 3 1@101 taker");
  EXPECT_DOUBLE_EQ(sim.left(4), 1.0);
  EXPECT_DOUBLE_EQ(sim.left(5), 1.0);
}

// === Without latency ===

namespace
{
const char* nameOfPosition(MarketPosition position)
{
  switch (position)
  {
    case MarketPosition::Best:
      return "best";
    case MarketPosition::BehindBest:
      return "behind best";
    case MarketPosition::MidSpread:
      return "mid spread";
    case MarketPosition::LevelEmpty:
      return "level empty";
    case MarketPosition::Crossed:
      return "crossed";
    case MarketPosition::Unknown:
      return "unknown";
  }
  return "?";
}
}  // namespace

TEST(DelayedRequestStandingBook, WithoutLatencyEveryEventComesWhereItsRequestOrRecordDoes)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        Trail log;
        sim.exec.setOrderEventCallback(
            [&](const OrderEvent& ev)
            {
              std::ostringstream line;
              line << ev.exchangeTsNs.raw() << ' ';
              if (ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED)
              {
                line << "AHEAD " << ev.order.id << ' ' << ev.queueAhead.toDouble();
              }
              else if (ev.status == OrderEventStatus::MARKET_POSITION_CHANGED)
              {
                line << "POSITION " << ev.order.id << ' ' << nameOfPosition(ev.marketPosition);
              }
              else
              {
                line << describe(ev);
              }
              log.push_back(line.str());
            });
        sim.latency(0);
        sim.exec.setQueueModel(QueueModel::FULL, 8);
        sim.exec.setQueuePositionMinChangeFraction(0.0);
        sim.stand();
        sim.at(kSent);
        sim.exec.submitOrder(market(1, Side::BUY, 1.0));
        sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 100.0));
        sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 99.0));
        sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 96.0));
        sim.exec.replaceOrder(4, limit(5, Side::BUY, 1.0, 97.0));
        sim.exec.submitOrder(trailing(6, Side::SELL, 1.0, 5.0));
        sim.exec.submitOrder(limit(7, Side::BUY, 1.0, 95.0));
        sim.exec.cancelOrder(7);
        sim.fall(feed);
        sim.at(10).trade(94.0, 1.0, Side::SELL);
        EXPECT_EQ(log, (Trail{"3 SUBMITTED 1", "3 ACCEPTED 1", "3 FILLED 1 1@101 taker",
                              "3 SUBMITTED 2", "3 ACCEPTED 2", "3 SUBMITTED 3", "3 ACCEPTED 3",
                              "3 SUBMITTED 4", "3 ACCEPTED 4", "3 REPLACED 4->5", "3 SUBMITTED 6",
                              "3 ACCEPTED 6", "3 PENDING_TRIGGER 6", "3 SUBMITTED 7",
                              "3 ACCEPTED 7", "3 CANCELED 7", "9 AHEAD 3 0", "9 POSITION 2 crossed",
                              "9 POSITION 3 mid spread", "9 POSITION 5 behind best", "9 FILLED 2 1@100 maker",
                              "10 FILLED 3 1@99 maker", "10 FILLED 5 1@97 maker",
                              "10 TRIGGERED 6", "10 FILLED 6 1@94 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnInstantOrderThatWaitsForTheNextEventMeetsTheNewBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.latency(0);
        sim.stand();
        sim.at(kSent);
        {
          const SimulatedExecutor::NextEventScope window(sim.exec);
          sim.exec.submitOrder(market(1, Side::BUY, 1.0));
        }
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

// It was at the venue from 3 on, in time for its deadline.
TEST(DelayedRequestStandingBook, AnInstantOrderWhoseDeadlineIsBeforeTheNextEventMeetsTheNewBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.at(kSent).sendForTheNextEvent(goodTill(limit(1, Side::BUY, 1.0, 110.0), 8));
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 1", "9 FILLED 1 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, AnOrderThatWaitsForTheNextEventDoesNotHoldADelayedOneBack)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.send(market(1, Side::BUY, 1.0));
        sim.sendForTheNextEvent(market(2, Side::BUY, 1.0));
        sim.take();
        sim.rise(feed);
        EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker", "ACCEPTED 2",
                                     "FILLED 2 1@103 taker"}));
      });
}

TEST(DelayedRequestStandingBook, ADelayedRequestAboutAnOrderThatWaitsForTheNextEventComesAfterIt)
{
  for (const int64_t ackNs : {0, 2})
  {
    SCOPED_TRACE(ackNs);
    onEveryBookFeed(
        [ackNs](DelayedSimulator& sim, Feed feed)
        {
          sim.latency(ackNs);
          sim.stand();
          sim.at(kSent).sendForTheNextEvent(limit(1, Side::BUY, 1.0, 100.0));
          sim.exec.cancelOrder(1);
          sim.fall(feed);
          EXPECT_EQ(sim.takeTimed(), (Trail{"3 SUBMITTED 1", "3 PENDING_CANCEL 1", "9 ACCEPTED 1",
                                            "9 FILLED 1 1@99.5 taker",
                                            "9 REJECTED 1 late_cancel_after_fill"}));
        });
    onEveryBookFeed(
        [ackNs](DelayedSimulator& sim, Feed feed)
        {
          sim.latency(ackNs);
          sim.stand();
          sim.at(kSent).sendForTheNextEvent(limit(1, Side::BUY, 1.0, 97.0));
          sim.exec.cancelOrder(1);
          sim.fall(feed);
          EXPECT_EQ(sim.takeTimed(), (Trail{"3 SUBMITTED 1", "3 PENDING_CANCEL 1", "9 ACCEPTED 1",
                                            "9 CANCELED 1"}));
        });
    onEveryBookFeed(
        [ackNs](DelayedSimulator& sim, Feed feed)
        {
          sim.latency(ackNs);
          sim.stand();
          sim.at(kSent).sendForTheNextEvent(limit(1, Side::BUY, 1.0, 98.0));
          sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 104.0));
          sim.rise(feed);
          EXPECT_EQ(sim.takeTimed(),
                    (Trail{"3 SUBMITTED 1", "3 REPLACE_SUBMITTED 1->2", "9 ACCEPTED 1",
                           "9 REPLACE_ACCEPTED 1->2", "9 REPLACED 1->2", "9 FILLED 2 1@103 taker"}));
        });
  }
}

TEST(DelayedRequestStandingBook, ACancelOfAnOrderThatWaitsForTheNextEventIsNotCarriedByAnotherOrder)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.at(kSent).sendForTheNextEvent(limit(1, Side::BUY, 1.0, 97.0));
        sim.latency(kLatency);
        sim.exec.cancelOrder(1);
        sim.exec.submitOrder(market(2, Side::BUY, 1.0));
        sim.take();
        sim.fall(feed);
        EXPECT_EQ(sim.takeTimed(), (Trail{"9 ACCEPTED 2", "9 FILLED 2 1@101 taker",
                                          "9 ACCEPTED 1", "9 CANCELED 1"}));
      });
}

TEST(DelayedRequestStandingBook, ADelayedRequestAboutAnOrderThatCameWithAnEventMeetsTheStandingBook)
{
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.stand();
        sim.at(kSent).sendForTheNextEvent(limit(1, Side::BUY, 1.0, 98.0));
        sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 104.0));  // due at 5
        sim.at(4).bookOfOther(199.0, 201.0);
        sim.rise(feed);
        EXPECT_EQ(sim.takeTimed(),
                  (Trail{"3 SUBMITTED 1", "3 REPLACE_SUBMITTED 1->2", "4 ACCEPTED 1",
                         "9 REPLACE_ACCEPTED 1->2", "9 REPLACED 1->2", "9 FILLED 2 1@101 taker"}));
      });
  onEveryBookFeed(
      [](DelayedSimulator& sim, Feed feed)
      {
        sim.noteBids();
        sim.stand();
        sim.at(kSent).sendForTheNextEvent(limit(1, Side::BUY, 1.0, 98.0));
        sim.exec.cancelOrder(1);  // due at 5
        sim.at(4).bookOfOther(199.0, 201.0);
        sim.rise(feed);
        EXPECT_EQ(sim.bidsAt(OrderEventStatus::CANCELED), std::vector<double>{99.0});
      });
}

// The event at 4 carries out the cancel of order 9 and then order 1. In
// between a callback asks about order 1, which waits for the event after.
TEST(DelayedRequestStandingBook, AnInstantRequestAboutAnOrderThatWaitsForTheNextEventMeetsTheNewBook)
{
  const auto play = [](DelayedSimulator& sim, Feed feed, const std::function<void()>& ask)
  {
    sim.stand();
    sim.rest(limit(9, Side::BUY, 1.0, 95.0));
    sim.exec.cancelOrder(9);  // due at 3
    sim.latency(0);
    sim.at(kSent).sendForTheNextEvent(limit(1, Side::BUY, 1.0, 98.0));
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::CANCELED && ev.order.id == 9)
      {
        ask();
      }
    };
    sim.at(4).bookOfOther(199.0, 201.0);
    sim.take();
    sim.noteBids();
    sim.rise(feed);
  };
  onEveryBookFeed(
      [&play](DelayedSimulator& sim, Feed feed)
      {
        play(sim, feed, [&sim]
             { sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 104.0)); });
        EXPECT_EQ(sim.take(),
                  (Trail{"REPLACE_ACCEPTED 1->2", "REPLACED 1->2", "FILLED 2 1@103 taker"}));
      });
  onEveryBookFeed(
      [&play](DelayedSimulator& sim, Feed feed)
      {
        play(sim, feed, [&sim]
             { sim.exec.cancelOrder(1); });
        EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
        EXPECT_EQ(sim.bidsAt(OrderEventStatus::CANCELED), std::vector<double>{102.0});
      });
}

// === Through BacktestRunner ===

namespace
{
constexpr int64_t kMs = 1'000'000;
constexpr int64_t kSec = 1'000 * kMs;
constexpr int64_t kT0 = 1'767'225'600LL * kSec;  // a minute boundary

using RawLevels = std::vector<replay::BookLevel>;
using Tape = std::vector<replay::ReplayEvent>;

RawLevels rawLevels(const Simulator::Levels& levels)
{
  RawLevels raw;
  for (const auto& [price, qty] : levels)
  {
    raw.push_back({Price::fromDouble(price).raw(), Quantity::fromDouble(qty).raw()});
  }
  return raw;
}

replay::ReplayEvent bookAt(int64_t ms, replay::EventType type, const Simulator::Levels& bids,
                           const Simulator::Levels& asks)
{
  replay::ReplayEvent ev{};
  ev.type = type;
  ev.timestamp_ns = kT0 + ms * kMs;
  ev.book_header.exchange_ts_ns = ev.timestamp_ns;
  ev.book_header.recv_ts_ns = ev.timestamp_ns;
  ev.book_header.symbol_id = SYM;
  ev.book_header.bid_count = static_cast<uint16_t>(bids.size());
  ev.book_header.ask_count = static_cast<uint16_t>(asks.size());
  ev.book_header.type = type == replay::EventType::BookSnapshot ? 0
                        : type == replay::EventType::BookDelta  ? 1
                                                                : 2;
  ev.bids = rawLevels(bids);
  ev.asks = rawLevels(asks);
  return ev;
}

replay::ReplayEvent tradeAt(int64_t ms, double price)
{
  replay::ReplayEvent ev{};
  ev.type = replay::EventType::Trade;
  ev.timestamp_ns = kT0 + ms * kMs;
  ev.trade.exchange_ts_ns = ev.timestamp_ns;
  ev.trade.recv_ts_ns = ev.timestamp_ns;
  ev.trade.symbol_id = SYM;
  ev.trade.price_raw = Price::fromDouble(price).raw();
  ev.trade.qty_raw = Quantity::fromDouble(1.0).raw();
  return ev;
}

class TapeReader : public replay::IMultiSegmentReader
{
 public:
  explicit TapeReader(const Tape& tape) : _tape(tape) {}

  uint64_t forEach(EventCallback callback) override
  {
    return forEachFrom(INT64_MIN, std::move(callback));
  }
  uint64_t forEachFrom(int64_t fromNs, EventCallback callback) override
  {
    uint64_t count = 0;
    for (const auto& ev : _tape)
    {
      if (ev.timestamp_ns < fromNs)
      {
        continue;
      }
      if (!callback(ev))
      {
        break;
      }
      ++count;
    }
    return count;
  }
  const std::vector<replay::SegmentInfo>& segments() const override { return _segments; }
  uint64_t totalEvents() const override { return _tape.size(); }

 private:
  const Tape& _tape;
  std::vector<replay::SegmentInfo> _segments;
};

// The tape in a folder of its own, removed at the end.
class TapeFolder
{
 public:
  explicit TapeFolder(const Tape& tape)
      : path(std::filesystem::temp_directory_path() /
             ("lrvx_standing_book_" + std::to_string(std::random_device{}())))
  {
    std::filesystem::create_directories(path);
    replay::WriterConfig cfg;
    cfg.output_dir = path;
    replay::BinaryLogWriter writer(cfg);
    for (const auto& ev : tape)
    {
      ev.type == replay::EventType::Trade ? writer.writeTrade(ev.trade)
                                          : writer.writeBook(ev.book_header, ev.bids, ev.asks);
    }
    writer.close();
  }
  ~TapeFolder() { std::filesystem::remove_all(path); }
  TapeFolder(const TapeFolder&) = delete;
  TapeFolder& operator=(const TapeFolder&) = delete;

  const std::filesystem::path path;
};

const SymbolRegistry& registry()
{
  static SymbolRegistry reg;
  static const SymbolId id = []
  {
    SymbolInfo info;
    info.exchange = "test";
    info.symbol = "AAA";
    info.tickSize = Price::fromDouble(0.01);
    return reg.registerSymbol(info);
  }();
  EXPECT_EQ(id, SYM);
  return reg;
}

// Buys once, on the first book or the first bar it is shown.
class BuysOnce : public Strategy
{
 public:
  BuysOnce() : Strategy(1, std::vector<SymbolId>{SYM}, registry()) {}

 protected:
  void onSymbolBook(SymbolContext&, const BookUpdateEvent&) override { buy(); }
  void onSymbolBar(SymbolContext&, const BarEvent&) override { buy(); }

 private:
  void buy()
  {
    if (!std::exchange(_bought, true))
    {
      emitMarketBuy(SYM, Quantity::fromDouble(1.0));
    }
  }

  bool _bought{false};
};

// Buys two whenever the touch moves.
class BuysOnATouch : public Strategy
{
 public:
  BuysOnATouch() : Strategy(1, std::vector<SymbolId>{SYM}, registry()) {}

 protected:
  void onSymbolTouch(SymbolContext&, const BookUpdateEvent&) override
  {
    emitMarketBuy(SYM, Quantity::fromDouble(2.0));
  }
};

using Replay = std::function<void(BacktestRunner&)>;

// The fills of a run with a submit latency, as "price@ms".
template <typename Buyer = BuysOnce>
Trail fillsOf(int64_t latencyMs, const Replay& replay)
{
  BacktestConfig config;
  config.submitAckLatencyNs = latencyMs * kMs;
  BacktestRunner runner(config);
  Buyer strategy;
  runner.setStrategy(&strategy);
  replay(runner);
  Trail lines;
  for (const Fill& fill : runner.executor().fills())
  {
    std::ostringstream line;
    line << fill.price.toDouble() << '@' << (fill.timestampNs.raw() - kT0) / kMs;
    lines.push_back(line.str());
  }
  return lines;
}
}  // namespace

TEST(DelayedRequestStandingBook, AStrategyOnATapeOfBooksPaysTheBookThatStoodWhenItsOrderArrived)
{
  using enum replay::EventType;
  struct Next
  {
    const char* name;
    replay::ReplayEvent record;
  };
  const Next kinds[] = {
      {"snapshot", bookAt(9, BookSnapshot, {{102.0, 5.0}}, {{103.0, 5.0}})},
      {"delta", bookAt(9, BookDelta, {{102.0, 5.0}}, {{101.0, 0.0}, {103.0, 5.0}})},
      {"top of book", bookAt(9, BookTop, {{102.0, 5.0}}, {{103.0, 5.0}})},
  };
  for (const Next& next : kinds)
  {
    SCOPED_TRACE(next.name);
    const Tape tape{bookAt(1, BookSnapshot, {{99.0, 5.0}}, {{101.0, 5.0}}), next.record,
                    bookAt(20, BookSnapshot, {{109.0, 5.0}}, {{110.0, 5.0}})};
    const Replay replay = [&tape](BacktestRunner& runner)
    {
      TapeReader reader(tape);
      runner.run(reader);
    };
    EXPECT_EQ(fillsOf(0, replay), Trail{"101@1"});
    EXPECT_EQ(fillsOf(5, replay), Trail{"101@9"});
    EXPECT_EQ(fillsOf(8, replay), Trail{"103@9"});
    EXPECT_EQ(fillsOf(12, replay), Trail{"103@20"});
  }
}

TEST(DelayedRequestStandingBook, ATopOfBookRecordOfATapeLeavesTheLevelsBehindIt)
{
  using enum replay::EventType;
  const Tape tape{bookAt(1, BookSnapshot, {{99.0, 5.0}}, {{101.0, 5.0}, {102.0, 5.0}}),
                  bookAt(9, BookTop, {{99.0, 5.0}}, {{101.0, 1.0}}),
                  bookAt(20, BookSnapshot, {{109.0, 5.0}}, {{110.0, 5.0}})};
  // The second order gets one at 101 and one at 102.
  EXPECT_EQ(fillsOf<BuysOnATouch>(5,
                                  [&tape](BacktestRunner& runner)
                                  {
                                    TapeReader reader(tape);
                                    runner.run(reader);
                                  }),
            (Trail{"101@9", "101.5@20"}));
}

// Buys twice on the first book, and feeds a book of its own from the first fill.
class FeedsOnAFill : public Strategy
{
 public:
  FeedsOnAFill(SimulatedExecutor& exec, SymbolId fed)
      : Strategy(1, std::vector<SymbolId>{SYM}, registry()), _exec(exec), _fed(fed)
  {
  }

 protected:
  void onSymbolBook(SymbolContext&, const BookUpdateEvent&) override
  {
    if (!std::exchange(_bought, true))
    {
      emitMarketBuy(SYM, Quantity::fromDouble(1.0));
      emitMarketBuy(SYM, Quantity::fromDouble(1.0));
    }
  }
  void onOrderEvent(const OrderEvent& ev) override
  {
    if (ev.status == OrderEventStatus::FILLED && !std::exchange(_hasFed, true))
    {
      const std::pmr::vector<BookLevel> bids(8, level(204.0));
      const std::pmr::vector<BookLevel> asks(8, level(205.0));
      _exec.onBookUpdate(_fed, bids, asks);
    }
  }

 private:
  static BookLevel level(double price)
  {
    return {Price::fromDouble(price), Quantity::fromDouble(5.0)};
  }

  SimulatedExecutor& _exec;
  SymbolId _fed;
  bool _bought{false};
  bool _hasFed{false};
};

TEST(DelayedRequestStandingBook, ABookOfTheTapeIsWholeAlthoughACallbackFeedsWhileItWaits)
{
  using enum replay::EventType;
  const replay::ReplayEvent records[] = {
      bookAt(9, BookSnapshot, {{102.0, 5.0}, {98.0, 5.0}}, {{103.0, 5.0}, {107.0, 5.0}}),
      bookAt(9, BookDelta, {{102.0, 5.0}}, {{101.0, 0.0}, {103.0, 5.0}}),
      bookAt(9, BookTop, {{102.0, 5.0}}, {{103.0, 5.0}}),
  };
  for (const replay::ReplayEvent& record : records)
  {
    for (const auto& [fed, touch] : {std::pair{SYM, "204/205"}, std::pair{OTHER, "102/103"}})
    {
      SCOPED_TRACE(static_cast<int>(record.type));
      SCOPED_TRACE(touch);
      const Tape tape{bookAt(1, BookSnapshot, {{99.0, 5.0}}, {{101.0, 5.0}}), record};
      BacktestConfig config;
      config.submitAckLatencyNs = 5 * kMs;
      BacktestRunner runner(config);
      SimulatedExecutor& exec = runner.executor();
      FeedsOnAFill strategy(exec, fed);
      runner.setStrategy(&strategy);
      TapeReader reader(tape);
      runner.run(reader);
      ASSERT_EQ(exec.fills().size(), 2u);
      EXPECT_EQ(exec.fills()[1].price, Price::fromDouble(101.0));
      std::ostringstream seen;
      seen << exec.bestBidPrice(SYM).toDouble() << '/' << exec.bestAskPrice(SYM).toDouble();
      EXPECT_EQ(seen.str(), touch);
    }
  }
}

TEST(DelayedRequestStandingBook, ADeltaStandsUntilTheNextRecord)
{
  using enum replay::EventType;
  const Tape tape{bookAt(1, BookSnapshot, {{99.0, 5.0}}, {{101.0, 5.0}, {102.0, 5.0}}),
                  bookAt(4, BookDelta, {}, {{101.0, 0.0}}),
                  bookAt(9, BookDelta, {}, {{102.0, 0.0}, {104.0, 5.0}})};
  EXPECT_EQ(fillsOf(5,
                    [&tape](BacktestRunner& runner)
                    {
                      TapeReader reader(tape);
                      runner.run(reader);
                    }),
            Trail{"102@9"});
}

TEST(DelayedRequestStandingBook, AnOrderSentFromABarOnATapeWithBooksPaysTheStandingBook)
{
  using enum replay::EventType;
  const TapeFolder tape({tradeAt(100, 100.0), bookAt(500, BookSnapshot, {{99.0, 5.0}}, {{101.0, 5.0}}),
                         tradeAt(1000, 100.0),
                         bookAt(1009, BookSnapshot, {{102.0, 5.0}}, {{103.0, 5.0}}),
                         tradeAt(1500, 102.5)});
  EXPECT_EQ(fillsOf(5,
                    [&tape](BacktestRunner& runner)
                    { runner.runTapeBarsOnTicks(tape.path, std::chrono::seconds(1)); }),
            Trail{"101@1009"});
}

TEST(DelayedRequestStandingBook, OnATapeOfTradesADelayedOrderTakesTheFirstPrintOrBarFromItsDueTimeOn)
{
  const TapeFolder tape({tradeAt(100, 100.0), tradeAt(1000, 101.0), tradeAt(1004, 102.0),
                         tradeAt(1007, 103.0), tradeAt(1500, 104.0), tradeAt(2000, 105.0),
                         tradeAt(3000, 106.0)});
  EXPECT_EQ(fillsOf(5,
                    [&tape](BacktestRunner& runner)
                    { runner.runTapeBarsOnTicks(tape.path, std::chrono::seconds(1)); }),
            Trail{"103@1007"});
  EXPECT_EQ(fillsOf(5,
                    [&tape](BacktestRunner& runner)
                    { runner.runTapeBars(tape.path, std::chrono::seconds(1)); }),
            Trail{"105@3000"});
}

TEST(DelayedRequestStandingBook, ARestLeftByTheStandingBookTakesOnlyWhatTheNewOneAdds)
{
  for (const auto& [shown, filled] : {std::pair{2.0, 0.0}, std::pair{3.0, 1.0}, std::pair{9.0, 3.0}})
  {
    SCOPED_TRACE(shown);
    DelayedSimulator sim;
    sim.at(1).book(99.0, 100.0, 5.0, 2.0);
    sim.send(limit(1, Side::BUY, 5.0, 100.0));
    sim.at(kRecord).book(99.0, 100.0, 5.0, shown);
    double total = 0.0;
    for (const Fill& fill : sim.exec.fills())
    {
      EXPECT_EQ(fill.price, Price::fromDouble(100.0));
      total += fill.quantity.toDouble();
    }
    EXPECT_DOUBLE_EQ(total, 2.0 + filled);
  }
}

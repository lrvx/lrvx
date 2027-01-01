/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Pegged orders. A pegged order moves only when its target price does: until
 * then it keeps its place in the queue, and it is never its own reference.
 * While a last-look hold is open on it, it does not move at all; the command
 * that answers the last hold brings it to where its target is by then.
 */
#include "support/venue_desk.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t MARKET_MAKER = 1;  // the orders the pegs follow
constexpr uint64_t OWNER = 2;         // owns the pegged order
constexpr uint64_t OTHER = 3;         // trades
constexpr uint64_t RIVAL = 4;         // waits at the same prices
constexpr uint64_t BYSTANDER = 5;     // is never a party to anything

constexpr OrderId ANCHOR = 1;    // the best order on the peg's own side
constexpr OrderId OPPOSITE = 2;  // the best order on the other side
constexpr OrderId PEG = 10;
constexpr OrderId SIBLING = 20;
constexpr OrderId QUOTE_A = 30;
constexpr OrderId QUOTE_B = 31;

constexpr double kTick = 0.01;

int64_t ticksOf(Price p) { return p.raw() / px(kTick).raw(); }
Price priceOf(int64_t ticks) { return Price::fromRaw(ticks * px(kTick).raw()); }

// Where a pegged order has to stand, from the best prices of the others. The
// prices are in ticks; `last` is the last trade, or the middle of the band.
int64_t targetTicks(Side side, PegRef ref, int64_t offset, std::optional<int64_t> bid,
                    std::optional<int64_t> ask, int64_t last)
{
  int64_t reference = last;
  if (ref == PegRef::Mid && bid && ask)
  {
    reference = (*bid + *ask) / 2;
  }
  else if (ref == PegRef::Ask)
  {
    reference = ask ? *ask : bid.value_or(last);
  }
  else
  {
    reference = bid ? *bid : ask.value_or(last);
  }
  const int64_t target = reference + offset;
  if (side == Side::BUY)
  {
    return ask ? std::min(target, *ask - 1) : target;
  }
  return bid ? std::max(target, *bid + 1) : target;
}

constexpr int64_t kMiddleOfTheBand = 10000;

template <class Book>
std::optional<int64_t> bestTicksWithout(const Desk<Book>& desk, Side side, OrderId id)
{
  std::optional<int64_t> best;
  desk.engine.book().forEachOrder(
      [&](const RestingOrder& o)
      {
        if (o.side != side || o.id == id)
        {
          return;
        }
        const int64_t t = ticksOf(o.price);
        if (!best || (side == Side::BUY ? t > *best : t < *best))
        {
          best = t;
        }
      });
  return best;
}

template <class Book>
std::vector<OrderId> queueAt(const Desk<Book>& desk, Side side, Price price)
{
  std::vector<OrderId> ids = desk.queue(side);
  std::erase_if(ids, [&](OrderId id)
                { return desk.find(id)->price != price; });
  return ids;
}

std::vector<OrderId> makersOf(const Events& events)
{
  std::vector<OrderId> ids;
  for (const Trade& t : all<Trade>(events))
  {
    ids.push_back(t.makerId);
  }
  return ids;
}

const char* nameOf(Side side) { return side == Side::BUY ? "buy" : "sell"; }

template <class Book>
class VenuePegs : public ::testing::Test
{
};

using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenuePegs, Books);

// Commands that leave the book as it is.
std::vector<InboundCommand> idleCommands()
{
  return {
      clockTick(),
      cancelOf(999, BYSTANDER),
      iocOrder(52, BYSTANDER, Side::BUY, 91, 1),
      limitOrder(53, BYSTANDER, Side::BUY, 100.001, 1),
      massCancelOf(BYSTANDER),
      clockTick(),
  };
}

// Commands that change neither the best prices nor anything near them.
std::vector<InboundCommand> farAwayCommands()
{
  std::vector<InboundCommand> commands = {
      limitOrder(50, BYSTANDER, Side::BUY, 92, 1),
      limitOrder(51, BYSTANDER, Side::SELL, 108, 1),
      amendOf(50, BYSTANDER, 92.5, 2),
      amendOf(51, BYSTANDER, 108, 0.5),
      cancelOf(50, RIVAL),
      peggedOrder(54, BYSTANDER, Side::BUY, PegRef::Bid, -5, 1),
      cancelOf(51, BYSTANDER),
  };
  const std::vector<InboundCommand> idle = idleCommands();
  commands.insert(commands.end(), idle.begin(), idle.end());
  return commands;
}

template <class Book>
void expectNothingHappensTo(Desk<Book>& desk, OrderId id, const std::vector<InboundCommand>& commands)
{
  for (const InboundCommand& command : commands)
  {
    const RestingOrder before = *desk.find(id);
    const Events said = about(desk.send(command), id);
    ASSERT_TRUE(said.empty()) << describe(command) << "\n"
                              << describe(said);
    ASSERT_TRUE(desk.rests(id)) << describe(command);
    ASSERT_EQ(desk.find(id)->price, before.price) << describe(command);
    ASSERT_EQ(desk.find(id)->leaves, before.leaves) << describe(command);
  }
}

// ---- the place in the queue ------------------------------------------------------

struct Place
{
  const char* name;
  Side side;
  PegRef ref;
  double offset;
  double bid;
  double ask;
  double price;  // where the order has to stand
};

// Orders of others at the target price leave the target where it is.
constexpr Place kPlaces[] = {
    {"buy at the bid", Side::BUY, PegRef::Bid, 0, 100, 101, 100},
    {"buy below the bid", Side::BUY, PegRef::Bid, -0.05, 100, 101, 99.95},
    {"buy at the ask, one tick short", Side::BUY, PegRef::Ask, 0, 99.9, 100, 99.99},
    {"buy below the ask", Side::BUY, PegRef::Ask, -0.05, 99.9, 100, 99.95},
    {"buy at the middle", Side::BUY, PegRef::Mid, 0, 99.99, 100.01, 100},
    {"buy below the middle", Side::BUY, PegRef::Mid, -0.2, 99.9, 100.1, 99.8},
    {"sell at the ask", Side::SELL, PegRef::Ask, 0, 99, 100, 100},
    {"sell above the ask", Side::SELL, PegRef::Ask, 0.05, 99, 100, 100.05},
    {"sell at the bid, one tick short", Side::SELL, PegRef::Bid, 0, 100, 100.1, 100.01},
    {"sell above the bid", Side::SELL, PegRef::Bid, 0.05, 100, 100.1, 100.05},
    {"sell at the middle", Side::SELL, PegRef::Mid, 0, 99.99, 100.01, 100},
    {"sell above the middle", Side::SELL, PegRef::Mid, 0.2, 99.9, 100.1, 100.2},
};

TYPED_TEST(VenuePegs, AnOrderKeepsItsPlaceWhileItsTargetStands)
{
  enum class Kind
  {
    Plain,
    Iceberg,
    LastLook,
  };
  for (const Place& place : kPlaces)
  {
    for (const Kind kind : {Kind::Plain, Kind::Iceberg, Kind::LastLook})
    {
      SCOPED_TRACE(place.name);
      SCOPED_TRACE(kind == Kind::Plain ? "plain" : kind == Kind::Iceberg ? "iceberg"
                                                                         : "last look");
      constexpr OrderId FIRST = 11;
      constexpr OrderId LATER = 12;
      Desk<TypeParam> desk;
      desk.send(limitOrder(ANCHOR, MARKET_MAKER, Side::BUY, place.bid, 2));
      desk.send(limitOrder(OPPOSITE, MARKET_MAKER, Side::SELL, place.ask, 2));
      desk.send(limitOrder(FIRST, RIVAL, place.side, place.price, 1));
      NewOrder peg = peggedOrder(PEG, OWNER, place.side, place.ref, place.offset, 5);
      peg.visibleQuantity = kind == Kind::Iceberg ? qty(3) : Quantity{};
      peg.lastLook = kind == Kind::LastLook;
      desk.send(peg);
      ASSERT_TRUE(desk.rests(PEG));
      ASSERT_EQ(desk.find(PEG)->price, px(place.price));
      desk.send(limitOrder(LATER, RIVAL, place.side, place.price, 1));
      const std::vector<OrderId> queue = queueAt(desk, place.side, px(place.price));
      ASSERT_EQ(std::vector<OrderId>(queue.end() - 3, queue.end()),
                (std::vector<OrderId>{FIRST, PEG, LATER}));

      expectNothingHappensTo(desk, PEG, farAwayCommands());
      ASSERT_FALSE(this->HasFatalFailure());
      EXPECT_EQ(queueAt(desk, place.side, px(place.price)), queue);

      // Everything ahead of the order trades, then the order, and only then the
      // one that came later.
      double ahead = 0;
      for (const OrderId id : desk.queue(place.side))
      {
        if (id == PEG)
        {
          break;
        }
        ahead += desk.find(id)->leaves.toDouble();
      }
      const Events e = desk.send(iocOrder(60, OTHER, opposite(place.side), place.price, ahead + 1));
      if (kind == Kind::LastLook)
      {
        ASSERT_EQ(all<FillHeld>(e).size(), 1u) << describe(e);
        EXPECT_EQ(all<FillHeld>(e)[0].makerId, PEG);
      }
      else
      {
        const std::vector<OrderId> makers = makersOf(e);
        ASSERT_FALSE(makers.empty());
        EXPECT_EQ(makers.back(), PEG) << describe(e);
      }
      EXPECT_TRUE(desk.rests(LATER));
      EXPECT_EQ(desk.find(LATER)->leaves, qty(1));
    }
  }
}

TYPED_TEST(VenuePegs, AnOrderFilledInPartKeepsItsPlace)
{
  constexpr OrderId LATER = 12;
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const bool iceberg : {false, true})
    {
      SCOPED_TRACE(std::string(nameOf(side)) + (iceberg ? ", iceberg" : ""));
      Desk<TypeParam> desk;
      const bool buy = side == Side::BUY;
      desk.send(limitOrder(OPPOSITE, MARKET_MAKER, opposite(side), buy ? 101 : 99, 2));
      NewOrder peg = peggedOrder(PEG, OWNER, side, buy ? PegRef::Ask : PegRef::Bid, buy ? -1 : 1, 5);
      peg.visibleQuantity = iceberg ? qty(3) : Quantity{};
      desk.send(peg);
      desk.send(limitOrder(LATER, RIVAL, side, 100, 1));
      for (int i = 0; i < 2; ++i)
      {
        const Events e = desk.send(iocOrder(60 + i, OTHER, opposite(side), 100, 1));
        EXPECT_EQ(makersOf(e), (std::vector<OrderId>{PEG})) << describe(e);
        EXPECT_TRUE(of<OrderModified>(e, PEG).empty()) << describe(e);
        expectNothingHappensTo(desk, PEG, farAwayCommands());
        ASSERT_FALSE(this->HasFatalFailure());
      }
      EXPECT_EQ(desk.queue(side), (std::vector<OrderId>{PEG, LATER}));
    }
  }
}

// ---- the target ------------------------------------------------------------------

TYPED_TEST(VenuePegs, AnOrderAloneAtTheBestPriceDoesNotFollowItself)
{
  const Place places[] = {
      {"buy over the bid", Side::BUY, PegRef::Bid, 0.1, 99, 101, 99.1},
      {"buy at the middle", Side::BUY, PegRef::Mid, 0, 99, 101, 100},
      {"buy over the middle", Side::BUY, PegRef::Mid, 0.1, 99, 101, 100.1},
      {"buy under the ask", Side::BUY, PegRef::Ask, -0.3, 99, 101, 100.7},
      {"sell under the ask", Side::SELL, PegRef::Ask, -0.1, 99, 101, 100.9},
      {"sell at the middle", Side::SELL, PegRef::Mid, 0, 99, 101, 100},
      {"sell under the middle", Side::SELL, PegRef::Mid, -0.1, 99, 101, 99.9},
      {"sell over the bid", Side::SELL, PegRef::Bid, 0.3, 99, 101, 99.3},
  };
  for (const Place& place : places)
  {
    SCOPED_TRACE(place.name);
    Desk<TypeParam> desk;
    desk.send(limitOrder(ANCHOR, MARKET_MAKER, Side::BUY, place.bid, 2));
    desk.send(limitOrder(OPPOSITE, MARKET_MAKER, Side::SELL, place.ask, 2));
    desk.send(peggedOrder(PEG, OWNER, place.side, place.ref, place.offset, 1));
    ASSERT_EQ(desk.queue(place.side).front(), PEG);
    ASSERT_EQ(desk.find(PEG)->price, px(place.price));
    for (int round = 0; round < 5; ++round)
    {
      expectNothingHappensTo(desk, PEG, farAwayCommands());
      ASSERT_FALSE(this->HasFatalFailure());
    }
  }
}

// The anchor of the other side is all there is to follow.
TYPED_TEST(VenuePegs, AnOrderAloneOnItsSideFollowsTheOtherSide)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(nameOf(side));
    const double sign = side == Side::BUY ? 1 : -1;
    const PegRef own = side == Side::BUY ? PegRef::Bid : PegRef::Ask;
    Desk<TypeParam> desk;
    desk.send(limitOrder(OPPOSITE, MARKET_MAKER, opposite(side), 100 + sign * 1, 2));
    desk.send(peggedOrder(PEG, OWNER, side, own, 0, 1));
    ASSERT_EQ(desk.find(PEG)->price, px(100 + sign * 0.99));
    expectNothingHappensTo(desk, PEG, idleCommands());
    ASSERT_FALSE(this->HasFatalFailure());
    desk.send(amendOf(OPPOSITE, MARKET_MAKER, 100 + sign * 2, 2));
    EXPECT_EQ(desk.find(PEG)->price, px(100 + sign * 1.99));
    desk.send(limitOrder(ANCHOR, MARKET_MAKER, side, 100 - sign * 1, 2));
    EXPECT_EQ(desk.find(PEG)->price, px(100 - sign * 1)) << "its own side again";
  }
}

TYPED_TEST(VenuePegs, AnotherOrderAtTheSamePriceIsTheReference)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(nameOf(side));
    const double sign = side == Side::BUY ? 1 : -1;
    const PegRef own = side == Side::BUY ? PegRef::Bid : PegRef::Ask;
    Desk<TypeParam> desk;
    desk.send(limitOrder(ANCHOR, MARKET_MAKER, side, 100, 2));
    desk.send(limitOrder(OPPOSITE, MARKET_MAKER, opposite(side), 100 + sign * 1, 2));
    desk.send(peggedOrder(PEG, OWNER, side, own, sign * 0.1, 1));
    ASSERT_EQ(desk.find(PEG)->price, px(100 + sign * 0.1));

    const Events joined = desk.send(limitOrder(12, RIVAL, side, 100 + sign * 0.1, 1));
    ASSERT_EQ(of<OrderModified>(joined, PEG).size(), 1u) << describe(joined);
    EXPECT_EQ(of<OrderModified>(joined, PEG)[0].price, px(100 + sign * 0.2));
    EXPECT_EQ(desk.find(PEG)->price, px(100 + sign * 0.2));
    expectNothingHappensTo(desk, PEG, farAwayCommands());
    ASSERT_FALSE(this->HasFatalFailure());

    desk.send(cancelOf(12, RIVAL));
    EXPECT_EQ(desk.find(PEG)->price, px(100 + sign * 0.1));
  }
}

TYPED_TEST(VenuePegs, ANewTargetMovesTheOrderOnceToTheTailOfTheNewLevel)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const bool towards : {true, false})
    {
      for (const bool iceberg : {false, true})
      {
        SCOPED_TRACE(std::string(nameOf(side)) + (towards ? ", to the other side" : ", away") +
                     (iceberg ? ", iceberg" : ""));
        const double sign = side == Side::BUY ? 1 : -1;
        const PegRef own = side == Side::BUY ? PegRef::Bid : PegRef::Ask;
        const double moved = 100 + sign * (towards ? 0.5 : -0.5);
        Desk<TypeParam> desk;
        desk.send(limitOrder(ANCHOR, MARKET_MAKER, side, 100, 2));
        desk.send(limitOrder(OPPOSITE, MARKET_MAKER, opposite(side), 100 + sign * 1, 2));
        if (!towards)
        {
          desk.send(limitOrder(12, RIVAL, side, moved, 1));
        }
        NewOrder peg = peggedOrder(PEG, OWNER, side, own, 0, 3);
        peg.clientOrderId = 77;
        peg.visibleQuantity = iceberg ? qty(1) : Quantity{};
        desk.send(peg);
        ASSERT_EQ(desk.find(PEG)->price, px(100));

        const Events e = desk.send(amendOf(ANCHOR, MARKET_MAKER, moved, 2));
        ASSERT_EQ(about(e, PEG).size(), 1u) << describe(e);
        ASSERT_EQ(of<OrderModified>(e, PEG).size(), 1u) << describe(e);
        const OrderModified report = of<OrderModified>(e, PEG)[0];
        EXPECT_EQ(report.price, px(moved));
        EXPECT_EQ(report.leavesQty, qty(3));
        EXPECT_EQ(report.displayLeaves, qty(iceberg ? 1 : 3));
        EXPECT_FALSE(report.priorityKept);
        EXPECT_EQ(report.account, OWNER);
        EXPECT_EQ(report.clientOrderId, 77u);
        EXPECT_EQ(queueAt(desk, side, px(moved)),
                  towards ? (std::vector<OrderId>{ANCHOR, PEG})
                          : (std::vector<OrderId>{12, ANCHOR, PEG}));
        // The whole of what is left, displayed or not, is paid for at the new
        // price.
        EXPECT_EQ(desk.find(PEG)->leaves + desk.find(PEG)->hidden, qty(3));
        EXPECT_EQ(desk.ledger.reserved(OWNER, kQuote), side == Side::BUY ? money(moved * 3) : 0);
        EXPECT_EQ(desk.ledger.reserved(OWNER, kBase), side == Side::BUY ? 0 : money(3));
        expectNothingHappensTo(desk, PEG, farAwayCommands());
      }
    }
  }
}

// Against a plain list of orders: limits, immediate orders, cancels and pegs of
// every kind. A peg moves in the list only when its target is a new price.
class PlainMarket
{
 public:
  struct Row
  {
    OrderId id;
    int64_t ticks;
    int64_t lots;
    friend bool operator==(const Row&, const Row&) = default;
    friend void PrintTo(const Row& r, std::ostream* out)
    {
      *out << r.id << ": " << r.lots << " at " << r.ticks;
    }
  };

  const std::vector<Row>& rows(Side side) const { return side == Side::BUY ? bids_ : asks_; }

  // Trades as (maker, price, lots).
  std::vector<Row> add(OrderId id, Side side, int64_t ticks, int64_t lots, bool rests)
  {
    std::vector<Row> trades;
    std::vector<Row>& others = mutableRows(opposite(side));
    while (lots > 0 && !others.empty() &&
           (side == Side::BUY ? others[0].ticks <= ticks : others[0].ticks >= ticks))
    {
      const int64_t traded = std::min(lots, others[0].lots);
      trades.push_back({others[0].id, others[0].ticks, traded});
      last_ = others[0].ticks;
      lots -= traded;
      others[0].lots -= traded;
      if (others[0].lots == 0)
      {
        pegs_.erase(others[0].id);
        others.erase(others.begin());
      }
    }
    if (rests && lots > 0)
    {
      put(side, {id, ticks, lots});
    }
    return trades;
  }

  void addPeg(OrderId id, Side side, PegRef ref, int64_t offset, int64_t lots)
  {
    pegs_[id] = {side, ref, offset};
    put(side, {id, targetOf(id), lots});
  }

  void cancel(OrderId id)
  {
    pegs_.erase(id);
    for (std::vector<Row>* side : {&bids_, &asks_})
    {
      std::erase_if(*side, [id](const Row& r)
                    { return r.id == id; });
    }
  }

  // Moves every peg whose target is a new price, by order id, and gives the
  // orders that moved.
  std::vector<Row> follow()
  {
    std::vector<Row> moves;
    for (const auto& [id, terms] : pegs_)
    {
      std::vector<Row>& own = mutableRows(terms.side);
      const auto at = std::find_if(own.begin(), own.end(), [id = id](const Row& r)
                                   { return r.id == id; });
      const int64_t target = targetOf(id);
      if (at->ticks == target)
      {
        shared_ += std::any_of(own.begin(), own.end(), [&](const Row& r)
                               { return r.id != id && r.ticks == target; })
                       ? 1
                       : 0;
        continue;
      }
      const Row moved{id, target, at->lots};
      own.erase(at);
      put(terms.side, moved);
      moves.push_back(moved);
    }
    return moves;
  }

  bool pegged(OrderId id) const { return pegs_.contains(id); }

  // How many times a peg stayed at a price it shares with others.
  int sharedStays() const { return shared_; }

 private:
  struct Terms
  {
    Side side;
    PegRef ref;
    int64_t offset;
  };

  std::vector<Row>& mutableRows(Side side) { return side == Side::BUY ? bids_ : asks_; }

  void put(Side side, const Row& row)
  {
    std::vector<Row>& own = mutableRows(side);
    const auto behind = std::find_if(own.begin(), own.end(), [&](const Row& r)
                                     { return side == Side::BUY ? r.ticks < row.ticks
                                                                : r.ticks > row.ticks; });
    own.insert(behind, row);
  }

  static std::optional<int64_t> bestWithout(const std::vector<Row>& rows, OrderId id)
  {
    for (const Row& r : rows)
    {
      if (r.id != id)
      {
        return r.ticks;
      }
    }
    return std::nullopt;
  }

  int64_t targetOf(OrderId id) const
  {
    const Terms& t = pegs_.at(id);
    return targetTicks(t.side, t.ref, t.offset, bestWithout(bids_, id), bestWithout(asks_, id),
                       last_);
  }

  std::vector<Row> bids_;
  std::vector<Row> asks_;
  std::map<OrderId, Terms> pegs_;
  int64_t last_{kMiddleOfTheBand};
  int shared_{0};
};

template <class Book>
std::vector<PlainMarket::Row> rowsOf(const Desk<Book>& desk, Side side)
{
  std::vector<PlainMarket::Row> rows;
  for (const OrderId id : desk.queue(side))
  {
    const RestingOrder* o = desk.find(id);
    rows.push_back({id, ticksOf(o->price), o->leaves.raw() / qty(1).raw()});
  }
  return rows;
}

TYPED_TEST(VenuePegs, RandomCommandsKeepTheQueueOfAPlainList)
{
  using Row = PlainMarket::Row;
  int moved = 0;
  int shared = 0;
  int pegsFilled = 0;
  for (uint64_t seed = 1; seed <= 1000; ++seed)
  {
    std::mt19937_64 rng(seed);
    const auto pick = [&rng](int n)
    { return static_cast<int>(rng() % static_cast<uint64_t>(n)); };
    Desk<TypeParam> desk;
    PlainMarket plain;
    OrderId next = 100;
    for (int i = 0; i < 120; ++i)
    {
      SCOPED_TRACE("seed " + std::to_string(seed) + ", command " + std::to_string(i));
      const int what = pick(100);
      const Side side = pick(2) == 0 ? Side::BUY : Side::SELL;
      const int64_t ticks = kMiddleOfTheBand + pick(15) - 7;
      const int lots = 1 + pick(4);
      const uint64_t account = 1 + static_cast<uint64_t>(pick(kTraders));
      InboundCommand command = clockTick();
      std::vector<Row> trades;
      if (what < 45)
      {
        const bool rests = what < 35;
        NewOrder o = limitOrder(next, account, side, 0, lots);
        o.price = priceOf(ticks);
        o.tif = rests ? TimeInForce::GTC : TimeInForce::IOC;
        command = o;
        trades = plain.add(next++, side, ticks, lots, rests);
      }
      else if (what < 62)
      {
        const PegRef ref = static_cast<PegRef>(1 + pick(3));
        const int offset = pick(7) - 3;
        command = peggedOrder(next, account, side, ref, offset * kTick, lots);
        plain.addPeg(next++, side, ref, offset, lots);
      }
      else if (what < 90 && !(plain.rows(side).empty()))
      {
        const auto& rows = plain.rows(side);
        const OrderId id = rows[static_cast<size_t>(pick(static_cast<int>(rows.size())))].id;
        command = cancelOf(id, desk.find(id)->accountId);
        plain.cancel(id);
      }
      for (const Row& r : trades)
      {
        pegsFilled += plain.pegged(r.id) ? 1 : 0;
      }
      const std::vector<Row> moves = plain.follow();
      moved += static_cast<int>(moves.size());

      const Events e = desk.send(command);
      std::vector<Row> actualTrades;
      for (const Trade& t : all<Trade>(e))
      {
        actualTrades.push_back({t.makerId, ticksOf(t.price), t.quantity.raw() / qty(1).raw()});
      }
      std::vector<Row> actualMoves;
      for (const OrderModified& m : all<OrderModified>(e))
      {
        actualMoves.push_back({m.id, ticksOf(m.price), m.leavesQty.raw() / qty(1).raw()});
      }
      ASSERT_EQ(actualTrades, trades) << describe(command);
      ASSERT_EQ(actualMoves, moves) << describe(command);
      ASSERT_EQ(rowsOf(desk, Side::BUY), plain.rows(Side::BUY)) << describe(command);
      ASSERT_EQ(rowsOf(desk, Side::SELL), plain.rows(Side::SELL)) << describe(command);
      Amount bids = 0;
      Amount asks = 0;
      for (const Row& r : plain.rows(Side::BUY))
      {
        bids += money(static_cast<double>(r.ticks * r.lots) / 100);
      }
      for (const Row& r : plain.rows(Side::SELL))
      {
        asks += money(static_cast<double>(r.lots));
      }
      ASSERT_EQ(desk.reservedInAll(kQuote), bids) << describe(command);
      ASSERT_EQ(desk.reservedInAll(kBase), asks) << describe(command);
    }
    shared += plain.sharedStays();
  }
  EXPECT_GT(moved, 1000);
  EXPECT_GT(shared, 1000);
  EXPECT_GT(pegsFilled, 200);
}

// ---- open holds --------------------------------------------------------------------

// How the holds came to have the pegged order.
enum class Way
{
  MakerPart,       // an aggressor took a part of it
  MakerPartTwice,  // two aggressors took a part each
  MakerWhole,      // an aggressor took all of it
  MakerWholeTwice,
  TakerPart,  // an amend made it cross a smaller maker
  TakerWhole,
  TakerWholeTwice,
};

struct Scene
{
  const char* name;
  Way way;
  bool whole;
  size_t holds;
};

constexpr Scene kScenes[] = {
    {"a part held as a maker", Way::MakerPart, false, 1},
    {"two parts held as a maker", Way::MakerPartTwice, false, 2},
    {"held whole as a maker", Way::MakerWhole, true, 1},
    {"held whole as a maker by two", Way::MakerWholeTwice, true, 2},
    {"a part held as an aggressor", Way::TakerPart, false, 1},
    {"held whole as an aggressor", Way::TakerWhole, true, 1},
    {"held whole as an aggressor against two", Way::TakerWholeTwice, true, 2},
};

// The book of these tests, seen from the side of the pegged order: an anchor at
// 0, the order 0.1 nearer to the other side, whose best order is at 1.
struct Ground
{
  Side side;

  double at(double d) const { return side == Side::BUY ? 100 + d : 100 - d; }
  PegRef own() const { return side == Side::BUY ? PegRef::Bid : PegRef::Ask; }
  double offset() const { return side == Side::BUY ? 0.1 : -0.1; }

  NewOrder peg() const
  {
    NewOrder o = peggedOrder(PEG, OWNER, side, own(), offset(), 3);
    o.lastLook = true;
    return o;
  }

  // The same terms without a peg.
  NewOrder plain() const { return lastLookOrder(PEG, OWNER, side, at(0.1), 3); }

  template <class Book>
  Amount reservedFor(const Desk<Book>& desk, uint64_t account) const
  {
    return desk.ledger.reserved(account, side == Side::BUY ? kQuote : kBase);
  }

  Amount worth(double price, Quantity quantity) const
  {
    return money(quantity.toDouble() * (side == Side::BUY ? price : 1));
  }
};

template <class Market>
void openHolds(Market& v, const Ground& g, const Scene& scene, const NewOrder& subject)
{
  v.send(limitOrder(ANCHOR, MARKET_MAKER, g.side, g.at(0), 5));
  v.send(limitOrder(OPPOSITE, MARKET_MAKER, opposite(g.side), g.at(1), 5));
  v.send(subject);
  switch (scene.way)
  {
    case Way::MakerPart:
      v.send(iocOrder(40, OTHER, opposite(g.side), g.at(0.1), 1));
      break;
    case Way::MakerPartTwice:
      v.send(iocOrder(40, OTHER, opposite(g.side), g.at(0.1), 1));
      v.send(iocOrder(41, OTHER, opposite(g.side), g.at(0.1), 1));
      break;
    case Way::MakerWhole:
      v.send(iocOrder(40, OTHER, opposite(g.side), g.at(0.1), 3));
      break;
    case Way::MakerWholeTwice:
      v.send(iocOrder(40, OTHER, opposite(g.side), g.at(0.1), 1));
      v.send(iocOrder(41, OTHER, opposite(g.side), g.at(0.1), 2));
      break;
    case Way::TakerPart:
      v.send(lastLookOrder(QUOTE_A, MARKET_MAKER, opposite(g.side), g.at(0.5), 1));
      v.send(amendOf(PEG, OWNER, g.at(0.5), 3));
      break;
    case Way::TakerWhole:
      v.send(lastLookOrder(QUOTE_A, MARKET_MAKER, opposite(g.side), g.at(0.5), 3));
      v.send(amendOf(PEG, OWNER, g.at(0.5), 3));
      break;
    case Way::TakerWholeTwice:
      v.send(lastLookOrder(QUOTE_A, MARKET_MAKER, opposite(g.side), g.at(0.5), 1));
      v.send(lastLookOrder(QUOTE_B, MARKET_MAKER, opposite(g.side), g.at(0.5), 2));
      v.send(amendOf(PEG, OWNER, g.at(0.5), 3));
      break;
  }
}

// Whether the holds are the ones the scene is about.
template <class Book>
::testing::AssertionResult asTheSceneSays(const Desk<Book>& desk, const Scene& scene)
{
  if (desk.holdsOf(PEG).size() != scene.holds)
  {
    return ::testing::AssertionFailure() << desk.holdsOf(PEG).size() << " open holds, not "
                                         << scene.holds;
  }
  if (desk.heldWhole(PEG) != scene.whole)
  {
    return ::testing::AssertionFailure() << (scene.whole ? "a part of it is on the book"
                                                         : "nothing of it is on the book");
  }
  return ::testing::AssertionSuccess();
}

template <class Body>
void eachScene(Body&& body)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const Scene& scene : kScenes)
    {
      SCOPED_TRACE(std::string(nameOf(side)) + ", " + scene.name);
      body(Ground{side}, scene);
      if (::testing::Test::HasFatalFailure())
      {
        return;
      }
    }
  }
}

// Other people's commands, the reference moving among them. None of them comes
// near the prices where the subject may rest.
std::vector<InboundCommand> commandsOfOthers(const Ground& g)
{
  std::vector<InboundCommand> commands = farAwayCommands();
  const std::vector<InboundCommand> more = {
      amendOf(ANCHOR, MARKET_MAKER, g.at(-0.4), 5),
      clockTick(),
      limitOrder(55, RIVAL, g.side, g.at(0.05), 1),
      amendOf(OPPOSITE, MARKET_MAKER, g.at(0.9), 5),
      iocOrder(56, RIVAL, g.side, g.at(0.9), 1),
      cancelOf(55, RIVAL),
      amendOf(ANCHOR, MARKET_MAKER, g.at(0.3), 5),
  };
  commands.insert(commands.end(), more.begin(), more.end());
  return commands;
}

// Where the order belongs after commandsOfOthers.
constexpr double kNewTarget = 0.4;

TYPED_TEST(VenuePegs, AnOpenHoldLeavesTheOrderAlone)
{
  eachScene(
      [](const Ground& g, const Scene& scene)
      {
        Desk<TypeParam> desk;
        openHolds(desk, g, scene, g.peg());
        ASSERT_TRUE(asTheSceneSays(desk, scene));
        const std::vector<engine::Held> holds = desk.holdsOf(PEG);
        const std::optional<RestingOrder> rest =
            scene.whole ? std::nullopt : std::optional(*desk.find(PEG));
        const Amount reserved = g.reservedFor(desk, OWNER);
        ASSERT_GT(reserved, 0);

        for (const InboundCommand& command : commandsOfOthers(g))
        {
          const Events said = about(desk.send(command), PEG);
          ASSERT_TRUE(said.empty()) << describe(command) << "\n"
                                    << describe(said);
          ASSERT_EQ(desk.holdsOf(PEG).size(), holds.size()) << describe(command);
          ASSERT_EQ(desk.rests(PEG), rest.has_value()) << describe(command);
          if (rest)
          {
            ASSERT_EQ(desk.find(PEG)->price, rest->price) << describe(command);
            ASSERT_EQ(desk.find(PEG)->leaves, rest->leaves) << describe(command);
          }
          ASSERT_EQ(g.reservedFor(desk, OWNER), reserved) << describe(command);
        }

        // The maker of each hold still has its choice: the first is accepted,
        // the second refused.
        for (size_t i = 0; i < holds.size(); ++i)
        {
          const engine::Held& h = holds[i];
          const Events e = desk.send(answerOf(h.id, i == 0, h.makerAccount));
          if (i == 0)
          {
            ASSERT_EQ(all<Trade>(e).size(), 1u) << describe(e);
            const Trade t = all<Trade>(e)[0];
            EXPECT_EQ(t.makerId, h.maker);
            EXPECT_EQ(t.takerId, h.taker);
            EXPECT_EQ(t.price, h.price);
            EXPECT_EQ(t.quantity, h.qty);
          }
          else
          {
            ASSERT_EQ(all<FillRejected>(e).size(), 1u) << describe(e);
            EXPECT_EQ(all<FillRejected>(e)[0].heldId, h.id);
            EXPECT_TRUE(all<Trade>(e).empty()) << describe(e);
          }
        }
        const Quantity left = qty(3) - holds.front().qty;
        ASSERT_EQ(desk.rests(PEG), !left.isZero());
        if (!left.isZero())
        {
          EXPECT_EQ(desk.find(PEG)->price, px(g.at(kNewTarget)));
          EXPECT_EQ(desk.find(PEG)->leaves, left);
        }
        EXPECT_EQ(g.reservedFor(desk, OWNER), g.worth(g.at(kNewTarget), left));
      });
}

enum class End
{
  Accept,
  Refuse,
  SilenceRefuses,
  SilenceAccepts,
  OtherOrderCanceled,  // the order on the other end of the hold goes
};
constexpr End kEnds[] = {End::Accept, End::Refuse, End::SilenceRefuses, End::SilenceAccepts,
                         End::OtherOrderCanceled};

const char* nameOf(End end)
{
  switch (end)
  {
    case End::Accept:
      return "accepted";
    case End::Refuse:
      return "refused";
    case End::SilenceRefuses:
      return "no answer, refused";
    case End::SilenceAccepts:
      return "no answer, accepted";
    case End::OtherOrderCanceled:
      return "the other order is canceled";
  }
  return "";
}

TYPED_TEST(VenuePegs, TheLastAnswerBringsTheOrderToItsTarget)
{
  for (const End end : kEnds)
  {
    SCOPED_TRACE(nameOf(end));
    const bool accepted = end == End::Accept || end == End::SilenceAccepts;
    eachScene(
        [&](const Ground& g, const Scene& scene)
        {
          SymbolConfig config = deskConfig();
          config.lastLookAcceptOnTimeout = end == End::SilenceAccepts;
          Desk<TypeParam> desk(config);
          const Amount quote = desk.totalOf(kQuote);
          const Amount base = desk.totalOf(kBase);
          openHolds(desk, g, scene, g.peg());
          for (const InboundCommand& command : commandsOfOthers(g))
          {
            desk.send(command);
          }
          ASSERT_TRUE(asTheSceneSays(desk, scene));

          const std::vector<engine::Held> holds = desk.holdsOf(PEG);
          Events e;
          if (end == End::SilenceAccepts || end == End::SilenceRefuses)
          {
            e = desk.sendAt(desk.now + kHoldWindow, clockTick());
          }
          else
          {
            const std::optional<Price> before =
                scene.whole ? std::nullopt : std::optional(desk.find(PEG)->price);
            for (const engine::Held& h : holds)
            {
              const bool isLast = h.id == holds.back().id;
              e = desk.send(end != End::OtherOrderCanceled
                                ? answerOf(h.id, accepted, h.makerAccount)
                            : h.maker == PEG ? cancelOf(h.taker, h.takerAccount)
                                             : cancelOf(h.maker, h.makerAccount));
              if (!isLast && desk.rests(PEG) && before)
              {
                EXPECT_EQ(desk.find(PEG)->price, *before) << "another hold is still open";
              }
            }
          }
          EXPECT_TRUE(desk.holdsOf(PEG).empty());
          EXPECT_EQ(all<Trade>(e).empty(), !accepted) << describe(e);
          EXPECT_EQ(all<FillRejected>(e).empty(), accepted) << describe(e);
          EXPECT_EQ(desk.totalOf(kQuote), quote);
          EXPECT_EQ(desk.totalOf(kBase), base);

          Quantity held{};
          for (const engine::Held& h : holds)
          {
            held += h.qty;
          }
          const Quantity left = accepted ? qty(3) - held : qty(3);
          ASSERT_EQ(desk.rests(PEG), !left.isZero()) << describe(e);
          if (left.isZero())
          {
            EXPECT_EQ(g.reservedFor(desk, OWNER), 0);
            return;
          }
          EXPECT_EQ(desk.find(PEG)->price, px(g.at(kNewTarget))) << describe(e);
          EXPECT_EQ(desk.find(PEG)->leaves, left);
          EXPECT_EQ(queueAt(desk, g.side, px(g.at(kNewTarget))).back(), PEG);
          EXPECT_EQ(g.reservedFor(desk, OWNER), g.worth(g.at(kNewTarget), left));

          // And it goes on following.
          desk.send(amendOf(ANCHOR, MARKET_MAKER, g.at(-0.2), 5));
          EXPECT_EQ(desk.find(PEG)->price, px(g.at(-0.1)));
          EXPECT_EQ(g.reservedFor(desk, OWNER), g.worth(g.at(-0.1), left));

          desk.send(adminOf(AdminAction::HaltAndCancelAll));
          EXPECT_EQ(desk.reservedInAll(kQuote), 0);
          EXPECT_EQ(desk.reservedInAll(kBase), 0);
          EXPECT_EQ(desk.totalOf(kQuote), quote);
          EXPECT_EQ(desk.totalOf(kBase), base);
        });
  }
}

// What market-maker protection pulls is gone before the pegs are priced: the
// order does not rest at a price that nobody quotes any more.
TYPED_TEST(VenuePegs, AnOrderLeavesThePriceThatProtectionPulled)
{
  Desk<TypeParam> desk;
  desk.engine.setMmp(MARKET_MAKER, qty(1), DurationNs{1'000'000'000'000});
  desk.send(limitOrder(20, 4, Side::BUY, 97, 1));
  desk.send(limitOrder(21, MARKET_MAKER, Side::BUY, 99, 5));
  desk.send(limitOrder(22, MARKET_MAKER, Side::SELL, 105, 2));
  desk.send(peggedOrder(PEG, OWNER, Side::BUY, PegRef::Bid, 0, 1));
  ASSERT_EQ(desk.find(PEG)->price, px(99));

  const Events e = desk.send(iocOrder(40, 3, Side::BUY, 105, 1));
  ASSERT_EQ(all<MmpTriggered>(e).size(), 1u) << describe(e);
  EXPECT_EQ(desk.find(PEG)->price, px(97)) << describe(e);
  EXPECT_EQ(queueAt(desk, Side::BUY, px(97)), (std::vector<OrderId>{20, PEG}));
  EXPECT_TRUE(desk.send(clockTick()).empty()) << "nothing was left for the next command";
}

// Protection refuses the holds of the account it pulls, the last hold of the
// order among them.
TYPED_TEST(VenuePegs, ProtectionThatEndsTheLastHoldBringsTheOrderToItsTarget)
{
  Desk<TypeParam> desk;
  desk.engine.setMmp(MARKET_MAKER, qty(2), DurationNs{1'000'000'000'000});
  desk.send(limitOrder(20, 4, Side::BUY, 97, 1));
  NewOrder peg = peggedOrder(PEG, OWNER, Side::BUY, PegRef::Bid, 0, 3);
  peg.lastLook = true;
  desk.send(peg);
  desk.send(limitOrder(22, MARKET_MAKER, Side::SELL, 105, 2));
  desk.send(iocOrder(41, MARKET_MAKER, Side::SELL, 97, 2));
  desk.send(limitOrder(23, 4, Side::BUY, 98, 1));
  ASSERT_EQ(desk.holdsOf(PEG).size(), 1u);
  ASSERT_EQ(desk.find(PEG)->price, px(97));

  const Events e = desk.send(iocOrder(40, 3, Side::BUY, 105, 1));
  ASSERT_EQ(all<MmpTriggered>(e).size(), 1u) << describe(e);
  EXPECT_TRUE(desk.holdsOf(PEG).empty());
  EXPECT_EQ(desk.find(PEG)->price, px(98)) << describe(e);
  EXPECT_EQ(desk.find(PEG)->leaves, qty(3));
}

// The group is decided by the fill, not by what protection pulls after it: the
// sibling is canceled as the leg that lost.
TYPED_TEST(VenuePegs, AnAcceptedFillDecidesTheGroupBeforeProtectionPulls)
{
  Desk<TypeParam> desk;
  desk.engine.setMmp(OWNER, qty(1), DurationNs{1'000'000'000'000});
  desk.send(limitOrder(ANCHOR, MARKET_MAKER, Side::BUY, 100, 5));
  NewOrder sibling = limitOrder(SIBLING, OWNER, Side::SELL, 105, 1);
  sibling.ocoGroup = 7;
  desk.send(sibling);
  NewOrder peg = peggedOrder(PEG, OWNER, Side::BUY, PegRef::Bid, 0.1, 3);
  peg.lastLook = true;
  peg.ocoGroup = 7;
  desk.send(peg);
  desk.send(iocOrder(40, OTHER, Side::SELL, 100.1, 1));
  ASSERT_EQ(desk.holdsOf(PEG).size(), 1u);

  const Events e = desk.send(answerOf(desk.holdsOf(PEG)[0].id, true, OWNER));
  ASSERT_EQ(all<Trade>(e).size(), 1u) << describe(e);
  ASSERT_EQ(all<MmpTriggered>(e).size(), 1u) << describe(e);
  EXPECT_TRUE(canceledFor(e, SIBLING, CancelReason::OcoTriggered)) << describe(e);
  EXPECT_TRUE(canceledFor(e, PEG, CancelReason::UserRequested)) << describe(e);
}

// The reference may also be where it was: then the order is back at its price.
TYPED_TEST(VenuePegs, AnOrderComesBackToTheSamePriceWhenTheReferenceStands)
{
  eachScene(
      [](const Ground& g, const Scene& scene)
      {
        Desk<TypeParam> desk;
        openHolds(desk, g, scene, g.peg());
        ASSERT_TRUE(asTheSceneSays(desk, scene));
        for (const engine::Held& h : desk.holdsOf(PEG))
        {
          desk.send(answerOf(h.id, false, h.makerAccount));
        }
        ASSERT_TRUE(desk.rests(PEG));
        EXPECT_EQ(desk.find(PEG)->price, px(g.at(0.1)));
        EXPECT_EQ(desk.find(PEG)->leaves, qty(3));
        EXPECT_EQ(g.reservedFor(desk, OWNER), g.worth(g.at(0.1), qty(3)));
        expectNothingHappensTo(desk, PEG, farAwayCommands());
      });
}

TYPED_TEST(VenuePegs, NothingIsLeftOfThePegAfterTheWholeOrderIsAccepted)
{
  eachScene(
      [](const Ground& g, const Scene& scene)
      {
        if (!scene.whole)
        {
          return;
        }
        Desk<TypeParam> desk;
        openHolds(desk, g, scene, g.peg());
        ASSERT_TRUE(asTheSceneSays(desk, scene));
        for (const engine::Held& h : desk.holdsOf(PEG))
        {
          EXPECT_EQ(all<Trade>(desk.send(answerOf(h.id, true, h.makerAccount))).size(), 1u);
        }
        ASSERT_FALSE(desk.rests(PEG));
        const Snapshot s = snapshotOf(desk.engine);
        EXPECT_TRUE(std::none_of(s.records.begin(), s.records.end(), [](const auto& r)
                                 { return std::holds_alternative<RestorePeg>(r.second); }));
        const auto refused = of<CancelRejected>(desk.send(cancelOf(PEG, OWNER)), PEG);
        ASSERT_EQ(refused.size(), 1u);
        EXPECT_EQ(refused[0].reason, RejectReason::UnknownOrder);
        // An ordinary order with the same id has nothing to follow.
        desk.send(limitOrder(PEG, OWNER, g.side, g.at(-0.5), 1));
        ASSERT_TRUE(desk.rests(PEG));
        const Events e = desk.send(amendOf(ANCHOR, MARKET_MAKER, g.at(0.3), 5));
        EXPECT_TRUE(about(e, PEG).empty()) << describe(e);
        EXPECT_EQ(desk.find(PEG)->price, px(g.at(-0.5)));
      });
}

TYPED_TEST(VenuePegs, APeggedAndAPlainOrderGetTheSameAnswer)
{
  for (const bool othersAct : {false, true})
  {
    SCOPED_TRACE(othersAct ? "others act before the answer" : "answered at once");
    eachScene(
        [othersAct](const Ground& g, const Scene& scene)
        {
          Desk<TypeParam> pegged;
          Desk<TypeParam> plain;
          openHolds(pegged, g, scene, g.peg());
          openHolds(plain, g, scene, g.plain());
          for (Desk<TypeParam>* desk : {&pegged, &plain})
          {
            ASSERT_TRUE(asTheSceneSays(*desk, scene));
            if (othersAct)
            {
              desk->send(limitOrder(50, BYSTANDER, Side::BUY, 92, 1));
              desk->send(clockTick());
            }
          }
          for (const engine::Held& h : plain.holdsOf(PEG))
          {
            const InboundCommand accept = answerOf(h.id, true, h.makerAccount);
            const auto expected = all<Trade>(plain.send(accept));
            const auto actual = all<Trade>(pegged.send(accept));
            ASSERT_EQ(expected.size(), 1u);
            ASSERT_EQ(actual.size(), 1u);
            EXPECT_EQ(digestOf(actual[0]), digestOf(expected[0]));
            EXPECT_EQ(actual[0].quantity, h.qty);
          }
          EXPECT_EQ(pegged.ledger.total(OWNER, kBase), plain.ledger.total(OWNER, kBase));
          EXPECT_EQ(pegged.ledger.total(OWNER, kQuote), plain.ledger.total(OWNER, kQuote));
        });
  }
}

TYPED_TEST(VenuePegs, AMoveTheOwnerCannotPayForCancelsTheOrder)
{
  constexpr uint64_t POOR = 7;
  enum class Hold
  {
    None,
    Refused,
    RefusedWhole,
    AcceptedInPart,
  };
  for (const Hold hold : {Hold::None, Hold::Refused, Hold::RefusedWhole, Hold::AcceptedInPart})
  {
    SCOPED_TRACE("hold " + std::to_string(static_cast<int>(hold)));
    Desk<TypeParam> desk;
    desk.ledger.deposit(POOR, kQuote, money(200.2));  // 2 at 100.1 and nothing more
    desk.send(limitOrder(ANCHOR, MARKET_MAKER, Side::BUY, 100, 5));
    desk.send(limitOrder(OPPOSITE, MARKET_MAKER, Side::SELL, 101, 5));
    NewOrder peg = peggedOrder(PEG, POOR, Side::BUY, PegRef::Bid, 0.1, 2);
    peg.lastLook = hold != Hold::None;
    desk.send(peg);
    ASSERT_EQ(desk.ledger.reserved(POOR, kQuote), money(200.2));
    const Amount quote = desk.totalOf(kQuote);
    if (hold != Hold::None)
    {
      desk.send(iocOrder(40, OTHER, Side::SELL, 100.1, hold == Hold::RefusedWhole ? 2 : 1));
      ASSERT_EQ(desk.holdsOf(PEG).size(), 1u);
    }
    Events e = desk.send(amendOf(ANCHOR, MARKET_MAKER, 100.2, 5));
    if (hold != Hold::None)
    {
      EXPECT_TRUE(about(e, PEG).empty()) << describe(e);
      ASSERT_EQ(desk.holdsOf(PEG).size(), 1u);
      e = desk.send(answerOf(desk.holdsOf(PEG)[0].id, hold == Hold::AcceptedInPart, POOR));
    }
    EXPECT_EQ(all<Trade>(e).size(), hold == Hold::AcceptedInPart ? 1u : 0u);
    ASSERT_TRUE(canceledFor(e, PEG, CancelReason::UserRequested)) << describe(e);
    EXPECT_EQ(of<OrderCanceled>(e, PEG)[0].leavesQty, qty(hold == Hold::AcceptedInPart ? 1 : 2));
    EXPECT_EQ(of<OrderCanceled>(e, PEG)[0].account, POOR);
    EXPECT_FALSE(desk.rests(PEG));
    EXPECT_EQ(desk.ledger.reserved(POOR, kQuote), 0);
    EXPECT_EQ(desk.totalOf(kQuote), quote);
    EXPECT_TRUE(about(desk.send(amendOf(ANCHOR, MARKET_MAKER, 100, 5)), PEG).empty());
  }
}

TYPED_TEST(VenuePegs, AnOrderCanceledForLackOfMoneyLeavesNothingBehind)
{
  constexpr uint64_t POOR = 7;
  constexpr int64_t DUE = 500;
  Desk<TypeParam> desk;
  desk.ledger.deposit(POOR, kQuote, money(200.2));  // 2 at 100.1 and nothing more
  desk.ledger.deposit(POOR, kBase, money(1));
  SetAccountRiskLimits limits;
  limits.symbol = kSymbol;
  limits.account = POOR;
  limits.fields = AccountRiskMaxOpenOrders;
  limits.maxOpenOrders = 2;
  desk.send(limits);
  desk.send(limitOrder(ANCHOR, MARKET_MAKER, Side::BUY, 100, 5));
  NewOrder sibling = limitOrder(SIBLING, POOR, Side::SELL, 101, 1);
  sibling.ocoGroup = 7;
  desk.send(sibling);
  NewOrder peg = peggedOrder(PEG, POOR, Side::BUY, PegRef::Bid, 0.1, 2);
  peg.ocoGroup = 7;
  peg.tif = TimeInForce::GTD;
  peg.expiryNs = SeqNanos::fromRaw(DUE);
  peg.visibleQuantity = qty(0.5);
  desk.send(peg);
  const Events gone = desk.send(amendOf(ANCHOR, MARKET_MAKER, 100.2, 5));
  ASSERT_TRUE(canceledFor(gone, PEG, CancelReason::UserRequested)) << describe(gone);
  EXPECT_EQ(of<OrderCanceled>(gone, PEG)[0].leavesQty, qty(2)) << "the hidden part is canceled too";

  // The place among the open orders is free, and so is the id. The order that
  // takes them has neither the group nor the deadline of the one before.
  desk.send(limitOrder(PEG, POOR, Side::BUY, 95, 1));
  ASSERT_TRUE(desk.rests(PEG));
  ASSERT_EQ(all<Trade>(desk.send(iocOrder(40, OTHER, Side::BUY, 101, 1))).size(), 1u);
  EXPECT_TRUE(desk.rests(PEG)) << "the group is not its own";
  desk.sendAt(DUE, clockTick());
  EXPECT_TRUE(desk.rests(PEG)) << "the deadline is not its own";
}

// Whatever becomes of one pegged order, the next one still gets its turn.
TYPED_TEST(VenuePegs, AnOrderThatDoesNotMoveDoesNotKeepTheOthers)
{
  constexpr uint64_t POOR = 7;
  constexpr OrderId NEXT = PEG + 1;
  enum class First
  {
    Held,
    AtItsTarget,
    CannotBePaidFor,
  };
  for (const First first : {First::Held, First::AtItsTarget, First::CannotBePaidFor})
  {
    SCOPED_TRACE("case " + std::to_string(static_cast<int>(first)));
    Desk<TypeParam> desk;
    desk.ledger.deposit(POOR, kQuote, money(200));  // 2 at 100 and nothing more
    desk.send(limitOrder(ANCHOR, MARKET_MAKER, Side::BUY, 99, 5));
    desk.send(limitOrder(OPPOSITE, MARKET_MAKER, Side::SELL, 101, 5));
    NewOrder peg = first == First::AtItsTarget
                       ? peggedOrder(PEG, OWNER, Side::BUY, PegRef::Bid, -1, 2)
                       : peggedOrder(PEG, first == First::Held ? OWNER : POOR, Side::BUY,
                                     PegRef::Ask, -1, 2);
    peg.lastLook = first == First::Held;
    desk.send(peg);
    if (first == First::Held)
    {
      desk.send(iocOrder(40, OTHER, Side::SELL, 100, 1));
      ASSERT_EQ(desk.holdsOf(PEG).size(), 1u);
    }
    desk.send(peggedOrder(NEXT, RIVAL, Side::BUY, PegRef::Ask, -3, 1));
    ASSERT_EQ(desk.find(NEXT)->price, px(98));

    const Events e = desk.send(amendOf(OPPOSITE, MARKET_MAKER, 102, 5));
    if (first == First::CannotBePaidFor)
    {
      EXPECT_TRUE(canceledFor(e, PEG, CancelReason::UserRequested)) << describe(e);
    }
    else
    {
      EXPECT_TRUE(about(e, PEG).empty()) << describe(e);
    }
    ASSERT_EQ(of<OrderModified>(e, NEXT).size(), 1u) << describe(e);
    EXPECT_EQ(desk.find(NEXT)->price, px(99));
  }
}

// The band may be wider than the ladder, so a reference can lead an order to a
// price that has no level.
TEST(VenuePegsLadder, AnOrderLedOffTheLadderIsCanceledAndLeavesNothingBehind)
{
  constexpr int64_t DUE = 500;
  constexpr OrderId NEXT = PEG + 1;
  Desk<LadderBook> desk;
  desk.send(SetBands{kSymbol, {}, px(80), px(120)});
  desk.send(limitOrder(ANCHOR, MARKET_MAKER, Side::BUY, 99, 5));
  desk.send(limitOrder(OPPOSITE, MARKET_MAKER, Side::SELL, 104, 5));
  NewOrder sibling = limitOrder(SIBLING, OWNER, Side::BUY, 98, 1);
  sibling.ocoGroup = 7;
  desk.send(sibling);
  const Amount reserved = desk.ledger.reserved(OWNER, kBase);
  NewOrder peg = peggedOrder(PEG, OWNER, Side::SELL, PegRef::Ask, 5, 3);
  peg.visibleQuantity = qty(1);
  peg.ocoGroup = 7;
  peg.tif = TimeInForce::GTD;
  peg.expiryNs = SeqNanos::fromRaw(DUE);
  desk.send(peg);
  desk.send(peggedOrder(NEXT, RIVAL, Side::SELL, PegRef::Ask, 3, 1));
  ASSERT_EQ(desk.find(PEG)->price, px(109));
  ASSERT_EQ(desk.find(NEXT)->price, px(107));
  const size_t orders = desk.engine.restingOrderCount();

  const Events e = desk.send(amendOf(OPPOSITE, MARKET_MAKER, 106, 5));
  ASSERT_TRUE(canceledFor(e, PEG, CancelReason::BookRefused)) << describe(e);
  EXPECT_EQ(of<OrderCanceled>(e, PEG)[0].leavesQty, qty(3));
  EXPECT_EQ(of<OrderCanceled>(e, PEG)[0].account, OWNER);
  EXPECT_TRUE(of<OrderModified>(e, PEG).empty());
  EXPECT_EQ(desk.ledger.reserved(OWNER, kBase), reserved);
  EXPECT_EQ(desk.engine.restingOrderCount(), orders - 1);

  // The next one still gets its turn, and it is not the last time it does.
  EXPECT_EQ(desk.find(NEXT)->price, px(109));
  EXPECT_TRUE(about(desk.send(amendOf(OPPOSITE, MARKET_MAKER, 104, 5)), PEG).empty());
  EXPECT_EQ(desk.find(NEXT)->price, px(107));

  // Another order under the same number has neither the group nor the deadline.
  desk.send(limitOrder(PEG, OWNER, Side::SELL, 108, 1));
  ASSERT_TRUE(desk.rests(PEG));
  ASSERT_EQ(all<Trade>(desk.send(iocOrder(40, OTHER, Side::SELL, 98, 6))).size(), 2u);
  ASSERT_FALSE(desk.rests(SIBLING));
  EXPECT_TRUE(desk.rests(PEG)) << "the group is not its own";
  desk.sendAt(DUE, clockTick());
  EXPECT_TRUE(desk.rests(PEG)) << "the deadline is not its own";
}

// ---- what still ends a hold -------------------------------------------------------

TYPED_TEST(VenuePegs, WhatEndsOrReshapesTheOrderRefusesItsHoldsFirst)
{
  constexpr int64_t DUE = 500;
  struct Cause
  {
    const char* name;
    std::optional<CancelReason> reason;  // none for an amend
    InboundCommand (*command)(const Ground&);
    int64_t at{0};
  };
  const Cause causes[] = {
      {"cancel", CancelReason::UserRequested, [](const Ground&)
       { return cancelOf(PEG, OWNER); }},
      {"amend", std::nullopt, [](const Ground& g)
       { return amendOf(PEG, OWNER, g.at(-0.7), 2); }},
      {"deadline", CancelReason::Expired, [](const Ground&)
       { return clockTick(); },
       DUE},
      {"a sibling is filled", CancelReason::OcoTriggered, [](const Ground& g)
       { return InboundCommand{iocOrder(45, OTHER, g.side, g.at(0.8), 1)}; }},
      {"mass cancel", CancelReason::UserRequested, [](const Ground&)
       { return massCancelOf(OWNER); }},
      {"halt and cancel all", CancelReason::VenueHalt, [](const Ground&)
       { return adminOf(AdminAction::HaltAndCancelAll); }},
  };
  for (const Cause& cause : causes)
  {
    SCOPED_TRACE(cause.name);
    eachScene(
        [&](const Ground& g, const Scene& scene)
        {
          Desk<TypeParam> desk;
          const Amount quote = desk.totalOf(kQuote);
          const Amount base = desk.totalOf(kBase);
          NewOrder sibling = limitOrder(SIBLING, OWNER, opposite(g.side), g.at(0.8), 1);
          sibling.ocoGroup = 7;
          desk.send(sibling);
          NewOrder peg = g.peg();
          peg.ocoGroup = 7;
          peg.tif = TimeInForce::GTD;
          peg.expiryNs = SeqNanos::fromRaw(DUE);
          openHolds(desk, g, scene, peg);
          desk.send(clockTick());
          ASSERT_TRUE(asTheSceneSays(desk, scene));

          const Events e = desk.sendAt(cause.at != 0 ? cause.at : desk.now + 1, cause.command(g));
          EXPECT_EQ(all<FillRejected>(e).size(), scene.holds) << describe(e);
          EXPECT_TRUE(desk.holdsOf(PEG).empty());
          size_t refused = 0;
          size_t outcome = std::numeric_limits<size_t>::max();
          for (size_t i = 0; i < e.size(); ++i)
          {
            const auto* gone = std::get_if<OrderCanceled>(&e[i]);
            const auto* changed = std::get_if<OrderModified>(&e[i]);
            if (std::holds_alternative<FillRejected>(e[i]))
            {
              refused = i;
            }
            else if (cause.reason ? gone != nullptr && gone->id == PEG && gone->reason == *cause.reason
                                  : changed != nullptr && changed->id == PEG &&
                                        changed->price == px(g.at(-0.7)))
            {
              outcome = i;
            }
          }
          ASSERT_LT(outcome, e.size()) << describe(e);
          EXPECT_LT(refused, outcome) << describe(e);
          if (cause.reason)
          {
            EXPECT_FALSE(desk.rests(PEG));
            EXPECT_EQ(g.reservedFor(desk, OWNER), 0);
          }
          else
          {
            ASSERT_TRUE(desk.rests(PEG));
            EXPECT_EQ(desk.find(PEG)->price, px(g.at(0.1))) << "it is still pegged";
            EXPECT_EQ(desk.find(PEG)->leaves, qty(2));
            EXPECT_EQ(g.reservedFor(desk, OWNER), g.worth(g.at(0.1), qty(2)));
          }
          for (const uint64_t account : {MARKET_MAKER, OWNER, OTHER})
          {
            desk.send(massCancelOf(account));
          }
          EXPECT_EQ(desk.reservedInAll(kQuote), 0);
          EXPECT_EQ(desk.reservedInAll(kBase), 0);
          EXPECT_EQ(desk.totalOf(kQuote), quote);
          EXPECT_EQ(desk.totalOf(kBase), base);
        });
  }
}

// ---- snapshots ----------------------------------------------------------------------

TYPED_TEST(VenuePegs, ASnapshotTakenDuringTheHoldGivesTheSameVenue)
{
  for (const End end : {End::Accept, End::Refuse, End::SilenceRefuses})
  {
    SCOPED_TRACE(nameOf(end));
    eachScene(
        [end](const Ground& g, const Scene& scene)
        {
          Twins<TypeParam> v;
          openHolds(v, g, scene, g.peg());
          v.send(amendOf(ANCHOR, MARKET_MAKER, g.at(-0.3), 5));
          ASSERT_TRUE(asTheSceneSays(v.live, scene));
          const std::string bytes = snapshotOf(v.live.engine).bytes;
          ASSERT_TRUE(v.split());
          ASSERT_TRUE(asTheSceneSays(*v.loaded, scene));
          EXPECT_TRUE(snapshotOf(v.loaded->engine).bytes == bytes) << "the venue that was loaded";
          const auto clone = v.live.engine.cloneForSnapshot(emptyBook<TypeParam>());
          EXPECT_TRUE(snapshotOf(*clone.engine).bytes == bytes) << "a clone of the venue";

          for (const InboundCommand& command : commandsOfOthers(g))
          {
            v.send(command);
          }
          if (end == End::SilenceRefuses)
          {
            v.sendAt(v.live.now + kHoldWindow, clockTick());
          }
          else
          {
            for (const engine::Held& h : v.live.holdsOf(PEG))
            {
              v.send(answerOf(h.id, end == End::Accept, h.makerAccount));
            }
          }
          const bool gone = end == End::Accept && scene.whole;
          for (const double d : {kNewTarget, 0.1})
          {
            for (const Desk<TypeParam>* desk : {&v.live, v.loaded.get()})
            {
              ASSERT_EQ(desk->rests(PEG), !gone);
              if (!gone)
              {
                EXPECT_EQ(desk->find(PEG)->price, px(g.at(d)));
              }
            }
            v.send(amendOf(ANCHOR, MARKET_MAKER, g.at(0), 5));
          }
          v.send(massCancelOf(OWNER));
          v.send(massCancelOf(MARKET_MAKER));
          EXPECT_EQ(v.loaded->reservedInAll(kQuote), 0);
          EXPECT_EQ(v.loaded->reservedInAll(kBase), 0);
        });
  }
}

// The same records with the state hash of the venue they give, so that nothing
// but a rule of the loader stands in their way.
template <class Book>
Records signedAgain(Records records)
{
  const Loaded<Book> l = load<Book>(records);
  if (l.refused == records.size() - 1)
  {
    std::get<SnapshotEnd>(records.back().second).stateHash = l.desk->engine.stateHash();
  }
  return records;
}

TYPED_TEST(VenuePegs, ASnapshotWithAPegOfAnUnknownOrderIsRefused)
{
  constexpr OrderId PARKED = 61;
  eachScene(
      [](const Ground& g, const Scene& scene)
      {
        Desk<TypeParam> desk;
        NewOrder parked = limitOrder(PARKED, RIVAL, Side::BUY, 109, 1);
        parked.type = OrderType::STOP_LIMIT;
        parked.triggerPrice = px(109);
        desk.send(parked);
        openHolds(desk, g, scene, g.peg());
        ASSERT_TRUE(asTheSceneSays(desk, scene));
        const Records records = snapshotOf(desk.engine).records;
        ASSERT_FALSE(load<TypeParam>(records).refused) << "the snapshot as it was written";
        const auto peg = std::find_if(records.begin(), records.end(), [](const auto& r)
                                      { return std::holds_alternative<RestorePeg>(r.second); });
        ASSERT_NE(peg, records.end());
        EXPECT_EQ(std::get<RestorePeg>(peg->second).id, PEG);
        const auto at = peg - records.begin();
        Records otherOffset = records;
        std::get<RestorePeg>(otherOffset[static_cast<size_t>(at)].second).offsetRaw += px(kTick).raw();
        ASSERT_TRUE(load<TypeParam>(otherOffset).refused);
        ASSERT_FALSE(load<TypeParam>(signedAgain<TypeParam>(otherOffset)).refused)
            << "a new state hash is enough for a peg that is only different";
        for (const OrderId stranger : {OrderId{999}, PARKED})
        {
          Records changed = records;
          std::get<RestorePeg>(changed[static_cast<size_t>(at)].second).id = stranger;
          EXPECT_TRUE(load<TypeParam>(changed).refused) << "in its place, order " << stranger;
          EXPECT_TRUE(load<TypeParam>(signedAgain<TypeParam>(changed)).refused)
              << "in its place, order " << stranger << ", signed again";

          Records longer = records;
          std::pair<int64_t, InboundCommand> extra = *peg;
          std::get<RestorePeg>(extra.second).id = stranger;
          longer.insert(longer.begin() + at + 1, extra);
          EXPECT_TRUE(load<TypeParam>(longer).refused) << "one more, order " << stranger;
          EXPECT_TRUE(load<TypeParam>(signedAgain<TypeParam>(longer)).refused)
              << "one more, order " << stranger << ", signed again";
        }
      });
}

// ---- random commands ------------------------------------------------------------------

// The best prices, the queue and the answers do not depend on how the book is
// kept.
TEST(VenuePegsBooks, BothBooksGiveTheSameEvents)
{
  int moves = 0;
  int holdsOnPegs = 0;
  for (uint64_t seed = 1; seed <= 500; ++seed)
  {
    RandomRun run(seed);
    run.pegPercent = 45;
    Desk<MatchingBook> listed(RandomRun::config(seed));
    Desk<LadderBook> ladder(RandomRun::config(seed));
    for (int i = 0; i < 160; ++i)
    {
      const InboundCommand command = run.next(listed);
      const int64_t ts = listed.now + run.step();
      const Events expected = listed.sendAt(ts, command);
      const Events actual = ladder.sendAt(ts, command);
      SCOPED_TRACE("seed " + std::to_string(seed) + ", command " + std::to_string(i) + ": " +
                   describe(command));
      ASSERT_EQ(differenceOf(expected, actual), "");
      ASSERT_EQ(listed.engine.stateHash(), ladder.engine.stateHash());
      ASSERT_EQ(listed.balances(), ladder.balances());
      for (const OrderModified& m : all<OrderModified>(expected))
      {
        moves += run.orders.at(m.id).peg != PegRef::None ? 1 : 0;
      }
      for (const FillHeld& h : all<FillHeld>(expected))
      {
        holdsOnPegs += run.orders.at(h.makerId).peg != PegRef::None ? 1 : 0;
      }
    }
  }
  EXPECT_GT(moves, 2000);
  EXPECT_GT(holdsOnPegs, 500);
}

// One pegged last-look order at a time among random orders of others. After
// every command it stands at its target, or it has an open hold and stands where
// it stood.
TYPED_TEST(VenuePegs, RandomCommandsMoveTheOrderOnlyWithoutHolds)
{
  std::map<std::string, int> seen;
  for (uint64_t seed = 1; seed <= 800; ++seed)
  {
    std::mt19937_64 rng(seed);
    const auto pick = [&rng](int n)
    { return static_cast<int>(rng() % static_cast<uint64_t>(n)); };
    SymbolConfig config = deskConfig();
    config.lastLookWindowNs = DurationNs{60};
    config.lastLookAcceptOnTimeout = seed % 3 == 0;
    Desk<TypeParam> desk(config);
    const Amount quote = desk.totalOf(kQuote);
    const Amount base = desk.totalOf(kBase);
    int64_t last = kMiddleOfTheBand;
    OrderId next = 1000;
    NewOrder subject;  // the pegged order that is alive, or was last

    const auto freeOrder = [&]() -> std::optional<RestingOrder>
    {
      std::vector<RestingOrder> free;
      desk.engine.book().forEachOrder(
          [&](const RestingOrder& o)
          {
            if (o.id != subject.id && desk.holdsOf(o.id).empty())
            {
              free.push_back(o);
            }
          });
      return free.empty() ? std::nullopt
                          : std::optional(free[static_cast<size_t>(pick(static_cast<int>(free.size())))]);
    };

    for (int i = 0; i < 150; ++i)
    {
      const std::vector<engine::Held> before = desk.holdsOf(subject.id);
      const std::optional<RestingOrder> rested =
          desk.rests(subject.id) ? std::optional(*desk.find(subject.id)) : std::nullopt;
      const bool alive = rested || !before.empty();
      const Amount reserved = desk.ledger.reserved(OWNER, kQuote) + desk.ledger.reserved(OWNER, kBase);

      InboundCommand command = clockTick();
      bool touched = false;
      const int what = pick(100);
      if (!alive && what < 50)
      {
        const Side side = pick(2) == 0 ? Side::BUY : Side::SELL;
        const auto ref = static_cast<PegRef>(1 + pick(3));
        const auto offset = (pick(7) - 3) * kTick;
        const int size = 1 + pick(4);
        subject = peggedOrder(next++, OWNER, side, ref, offset, size);
        subject.lastLook = true;
        command = subject;
        touched = true;
      }
      else if (!before.empty() && what < 12)
      {
        const engine::Held& h = before[static_cast<size_t>(pick(static_cast<int>(before.size())))];
        command = answerOf(h.id, pick(2) == 0, h.makerAccount);
        touched = true;
      }
      else if (alive && what < 18)
      {
        const auto other = bestTicksWithout(desk, opposite(subject.side), subject.id);
        ModifyOrder amend{subject.id, kSymbol, {}, priceOf(other.value_or(last)), qty(1 + pick(4)), OWNER};
        command = amend;
        touched = true;
      }
      else if (alive && what < 19)
      {
        command = cancelOf(subject.id, OWNER);
        touched = true;
      }
      else if (what < 35)
      {
        if (const auto o = freeOrder())
        {
          if (pick(2) == 0)
          {
            command = cancelOf(o->id, o->accountId);
          }
          else
          {
            const auto price = 100 + (pick(13) - 6) * kTick;
            const int size = 1 + pick(4);
            command = amendOf(o->id, o->accountId, price, size);
          }
        }
      }
      else if (what < 90)
      {
        const auto account = 3 + static_cast<uint64_t>(pick(4));
        const Side side = pick(2) == 0 ? Side::BUY : Side::SELL;
        const auto price = 100 + (pick(13) - 6) * kTick;
        const int size = 1 + pick(4);
        NewOrder o = limitOrder(next++, account, side, price, size);
        o.lastLook = pick(100) < 40;
        o.tif = pick(100) < 25 ? TimeInForce::IOC : TimeInForce::GTC;
        command = o;
      }
      const int64_t ts = desk.now + (pick(100) < 3 ? 70 : 1);
      for (const engine::Held& h : before)
      {
        touched = touched || h.deadline.raw() <= ts;
      }

      SCOPED_TRACE("seed " + std::to_string(seed) + ", command " + std::to_string(i) + ": " +
                   describe(command));
      const Events e = desk.sendAt(ts, command);
      if (const auto trades = all<Trade>(e); !trades.empty())
      {
        last = ticksOf(trades.back().price);
      }
      const std::string said = describe(about(e, subject.id));
      const RestingOrder* now = desk.find(subject.id);
      const size_t holds = desk.holdsOf(subject.id).size();
      const bool traded = std::any_of(e.begin(), e.end(), [&](const OutboundEvent& x)
                                      { return std::holds_alternative<Trade>(x) &&
                                               names(x, subject.id); });
      const int64_t target =
          targetTicks(subject.side, subject.peg, subject.pegOffsetRaw / px(kTick).raw(),
                      bestTicksWithout(desk, Side::BUY, subject.id),
                      bestTicksWithout(desk, Side::SELL, subject.id), last);

      if (!touched)
      {
        ASSERT_TRUE(std::none_of(e.begin(), e.end(), [&](const OutboundEvent& x)
                                 { return std::holds_alternative<FillRejected>(x) &&
                                          names(x, subject.id); }))
            << said;
        ASSERT_TRUE(of<OrderCanceled>(e, subject.id).empty()) << said;
        ASSERT_GE(holds, before.size()) << said;
        const size_t moves = of<OrderModified>(e, subject.id).size();
        if (!before.empty())
        {
          ASSERT_EQ(moves, 0u) << said;
          if (!traded)
          {
            ASSERT_EQ(desk.ledger.reserved(OWNER, kQuote) + desk.ledger.reserved(OWNER, kBase),
                      reserved);
          }
        }
        else if (rested && now != nullptr && holds == 0)
        {
          ASSERT_EQ(moves, now->price != rested->price ? 1u : 0u) << said;
          ++seen[moves == 0 ? "stayed" : "moved"];
        }
      }
      if (holds > 0)
      {
        if (!before.empty() && rested && now != nullptr &&
            !std::holds_alternative<ModifyOrder>(command))
        {
          ASSERT_EQ(now->price, rested->price) << said;
          ++seen[ticksOf(now->price) == target ? "held, the reference is where it was"
                                               : "held, the reference moved"];
        }
        ++seen[now == nullptr ? "held whole" : "held in part"];
        seen["held by several"] += holds > 1 ? 1 : 0;
        seen["held as an aggressor"] += desk.holdsOf(subject.id)[0].taker == subject.id ? 1 : 0;
      }
      else if (now != nullptr)
      {
        ASSERT_EQ(ticksOf(now->price), target) << said;
        const double left = now->leaves.toDouble();
        const bool buy = subject.side == Side::BUY;
        ASSERT_EQ(desk.ledger.reserved(OWNER, kQuote), buy ? money(left * now->price.toDouble()) : 0);
        ASSERT_EQ(desk.ledger.reserved(OWNER, kBase), buy ? 0 : money(left));
        seen["back from a hold at a new price"] +=
            !before.empty() && rested && rested->price != now->price ? 1 : 0;
        seen["back on the book"] += !before.empty() && !rested ? 1 : 0;
      }
      else
      {
        ASSERT_EQ(desk.ledger.reserved(OWNER, kQuote), 0) << said;
        ASSERT_EQ(desk.ledger.reserved(OWNER, kBase), 0) << said;
      }
      ASSERT_EQ(desk.totalOf(kQuote), quote);
      ASSERT_EQ(desk.totalOf(kBase), base);
    }
  }
  for (const char* what :
       {"stayed", "moved", "held, the reference moved", "held, the reference is where it was",
        "held whole", "held in part", "held by several", "held as an aggressor",
        "back from a hold at a new price", "back on the book"})
  {
    EXPECT_GE(seen[what], 30) << what;
  }
}

}  // namespace

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * An order knows the connection that placed it (NewOrder::session) for as long
 * as it lives, whatever happens to it, and a MassCancel can name the connection
 * instead of the account.
 */
#include "lrvx-venue/symbol_router.h"
#include "support/counterexample.h"
#include "support/engine_desk.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t OWNER = 7;
constexpr uint64_t OTHER = 8;
constexpr uint64_t TAKER = 9;

constexpr uint32_t NOBODY = 0;
constexpr uint32_t MINE = 41;
constexpr uint32_t ANOTHER = 42;

constexpr OrderId ID = 1;
constexpr int64_t SECOND = 1'000'000'000;

constexpr Side BUY = Side::BUY;
constexpr Side SELL = Side::SELL;

MassCancel endOf(uint32_t session, uint64_t account = 0, SymbolId symbol = kDeskSymbol)
{
  return MassCancel{account, symbol, session};
}

ReleaseSession lettingGo(uint32_t session, SymbolId symbol = kDeskSymbol)
{
  return ReleaseSession{symbol, session};
}

NewOrder expiring(NewOrder o, int64_t at)
{
  o.tif = TimeInForce::GTD;
  o.expiryNs = SeqNanos::fromRaw(at);
  return o;
}

NewOrder with(NewOrder o, TimeInForce tif)
{
  o.tif = tif;
  return o;
}

NewOrder with(NewOrder o, STPMode mode)
{
  o.stp = mode;
  return o;
}

NewOrder iceberg(NewOrder o, double visible)
{
  o.visibleQuantity = qty(visible);
  return o;
}

NewOrder pegged(NewOrder o, PegRef to)
{
  o.peg = to;
  return o;
}

NewOrder reducing(NewOrder o)
{
  o.reduceOnly = true;
  return o;
}

NewOrder postOnly(NewOrder o)
{
  o.postOnly = true;
  return o;
}

NewOrder inGroup(NewOrder o, uint64_t group)
{
  o.ocoGroup = group;
  return o;
}

NewOrder market(NewOrder o)
{
  o.type = OrderType::MARKET;
  return o;
}

template <class Book>
class VenueOrderSessions : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueOrderSessions, DeskBooks);

// ---- what an order can go through -------------------------------------------

enum class Now
{
  Rests,
  Waits,       // as a stop
  HeldInPart,  // the rest of it is in the book
  HeldWhole,
};

template <class Book>
Now whereIs(const Desk<Book>& d, OrderId id)
{
  const auto in = [id](const std::vector<OrderId>& ids)
  { return std::binary_search(ids.begin(), ids.end(), id); };
  if (in(d.waiting()))
  {
    return Now::Waits;
  }
  if (in(d.resting()))
  {
    return d.holds() == 0 ? Now::Rests : Now::HeldInPart;
  }
  EXPECT_TRUE(d.isAlive(id)) << "the order is gone";
  return Now::HeldWhole;
}

// Leads the order ID of OWNER, placed by connection `s`, somewhere. No other
// order of the story comes from a connection.
template <class Book>
struct Story
{
  const char* how;
  Now ends;
  SymbolConfig config;
  std::function<void(Desk<Book>&, uint32_t)> run;
};

template <class Book>
std::vector<Story<Book>> stories()
{
  using Venue = Desk<Book>;
  const SymbolConfig spot = deskConfig();
  const SymbolConfig perp = perpDeskConfig();
  SymbolConfig brief = spot;
  brief.lastLookWindowNs = DurationNs{SECOND};
  SymbolConfig nervous = spot;
  nervous.luldBps = 500;
  nervous.luldHaltNs = DurationNs{SECOND};

  std::vector<Story<Book>> all{
      // As it was placed.
      {"a limit order", Now::Rests, spot, [](Venue& d, uint32_t s)
       { d.send(limitOrder(ID, SELL, 100, 10, OWNER, s)); }},
      {"good till a date", Now::Rests, spot, [](Venue& d, uint32_t s)
       { d.send(expiring(limitOrder(ID, SELL, 100, 10, OWNER, s), SECOND)); }},
      {"post-only by its time in force", Now::Rests, spot, [](Venue& d, uint32_t s)
       { d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), TimeInForce::POST_ONLY)); }},
      {"post-only by its flag", Now::Rests, spot, [](Venue& d, uint32_t s)
       { d.send(postOnly(limitOrder(ID, SELL, 100, 10, OWNER, s))); }},
      {"an iceberg", Now::Rests, spot, [](Venue& d, uint32_t s)
       { d.send(iceberg(limitOrder(ID, SELL, 100, 10, OWNER, s), 3)); }},
      {"of the type ICEBERG", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         NewOrder o = iceberg(limitOrder(ID, SELL, 100, 10, OWNER, s), 3);
         o.type = OrderType::ICEBERG;
         d.send(o);
       }},
      {"with last look", Now::Rests, spot, [](Venue& d, uint32_t s)
       { d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s)); }},
      {"one of a group", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(inGroup(limitOrder(ID, SELL, 100, 10, OWNER, s), 5));
         d.send(inGroup(limitOrder(2, SELL, 101, 10, OWNER, NOBODY), 5));
       }},
      {"a side of a quote", Now::Rests, spot, [](Venue& d, uint32_t s)
       { d.send(quoteOf(2, ID, 0, 0, 100, 10, OWNER, s)); }},
      {"with a client name", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         NewOrder o = limitOrder(ID, SELL, 100, 10, OWNER, s);
         o.clientOrderId = 500;
         d.send(o);
       }},
      {"what is left after it traded on its way in", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       }},
      {"to close a position", Now::Rests, perp, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 10, OWNER, NOBODY));
         d.send(limitOrder(3, SELL, 100, 10, TAKER, NOBODY));
         d.send(reducing(limitOrder(ID, SELL, 101, 10, OWNER, s)));
       }},
      {"in an auction", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(limitOrder(2, BUY, 101, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       }},
      {"a market order in an auction", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(market(limitOrder(ID, SELL, 0, 10, OWNER, s)));
       }},
      {"immediate or cancel, in an auction", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), TimeInForce::IOC));
       }},
      {"fill or kill, in an auction", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), TimeInForce::FOK));
       }},

      // Amended.
      {"cut in place", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 100, 6, OWNER));
       }},
      {"moved to another price", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 101, 10, OWNER));
       }},
      {"made larger", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 100, 12, OWNER));
       }},
      {"moved twice", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 101, 10, OWNER));
         d.send(amendOf(ID, 102, 10, OWNER));
       }},
      {"moved by the venue's operator", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 101, 10, 0));
       }},
      {"given another name in place", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 100, 6, OWNER, 1001));
       }},
      {"given another name and price", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 101, 10, OWNER, 1001));
       }},
      {"what is left after it traded on being moved", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 99, 4, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 99, 10, OWNER));
       }},
      {"moved during an auction", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.admin(AdminAction::BeginPreOpen);
         d.send(amendOf(ID, 101, 10, OWNER));
       }},
      {"cut during a halt", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.admin(AdminAction::Halt);
         d.send(amendOf(ID, 100, 6, OWNER));
       }},
      {"not moved, the price was refused", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 100.005, 10, OWNER));
       }},

      // Traded and moved by the market.
      {"filled in part", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 4, TAKER, NOBODY));
       }},
      {"an iceberg that showed its next slice", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(iceberg(limitOrder(ID, SELL, 100, 10, OWNER, s), 3));
         d.send(limitOrder(2, BUY, 100, 3, TAKER, NOBODY));
       }},
      {"filled in part by an auction", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 4, TAKER, NOBODY));
         d.admin(AdminAction::OpenContinuous);
       }},
      {"trimmed by self-trade prevention", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(with(limitOrder(2, BUY, 100, 4, OWNER, NOBODY), STPMode::Decrement));
       }},
      {"trimmed by self-trade prevention in an auction", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), STPMode::Decrement));
         d.send(with(limitOrder(2, BUY, 100, 4, OWNER, NOBODY), STPMode::Decrement));
         d.admin(AdminAction::OpenContinuous);
       }},
      {"through a halt", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.admin(AdminAction::Halt);
         d.admin(AdminAction::Resume);
       }},
      {"through a closed session", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.admin(AdminAction::CloseSession);
         d.admin(AdminAction::OpenSession);
       }},
      {"through a volatility pause", Now::Rests, nervous, [](Venue& d, uint32_t s)
       {
         d.trade(100);
         d.send(limitOrder(ID, SELL, 101, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 120, 1, OTHER, NOBODY));
         EXPECT_EQ(d.engine.tradingStatus(), TradingStatus::LuldPause);
         d.wait(2 * SECOND);
         EXPECT_EQ(d.engine.tradingStatus(), TradingStatus::Trading);
       }},

      // Last look, the order as the maker.
      {"a maker held in part", Now::HeldInPart, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 4, TAKER, NOBODY));
       }},
      {"a maker held whole", Now::HeldWhole, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 10, TAKER, NOBODY));
       }},
      {"a maker held whole by two takers", Now::HeldWhole, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 4, TAKER, NOBODY));
         d.send(limitOrder(3, BUY, 100, 6, TAKER, NOBODY));
       }},
      {"a maker that let a part go", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 4, TAKER, NOBODY));
         d.decide(true);
       }},
      {"a maker that refused a part", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(with(limitOrder(2, BUY, 100, 4, TAKER, NOBODY), TimeInForce::IOC));
         d.decide(false);
       }},
      {"a maker that refused all", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(with(limitOrder(2, BUY, 100, 10, TAKER, NOBODY), TimeInForce::IOC));
         d.decide(false);
       }},
      {"a maker that refused one of two halves", Now::HeldInPart, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(with(limitOrder(2, BUY, 100, 4, TAKER, NOBODY), TimeInForce::IOC));
         d.send(limitOrder(3, BUY, 100, 6, TAKER, NOBODY));
         d.decide(false);
       }},
      {"a maker that did not answer", Now::Rests, brief, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(with(limitOrder(2, BUY, 100, 10, TAKER, NOBODY), TimeInForce::IOC));
         d.wait(SECOND);
       }},
      {"a side of a quote held whole and given back", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         Quote q = quoteOf(2, ID, 0, 0, 100, 10, OWNER, s);
         q.lastLook = true;
         d.send(q);
         d.send(with(limitOrder(3, BUY, 100, 10, TAKER, NOBODY), TimeInForce::IOC));
         d.decide(false);
       }},
      {"a maker moved while it was held whole", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(with(limitOrder(2, BUY, 100, 10, TAKER, NOBODY), TimeInForce::IOC));
         d.send(amendOf(ID, 101, 10, OWNER));
       }},

      // Last look, the order as the taker.
      {"a taker held in part", Now::HeldInPart, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       }},
      {"a taker held whole", Now::HeldWhole, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       }},
      {"a taker held whole by two makers", Now::HeldWhole, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(lastLookOrder(3, BUY, 100, 6, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       }},
      {"a taker put back whole", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.decide(false);
       }},
      {"a taker good till a date put back whole", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 10, OTHER, NOBODY));
         d.send(expiring(limitOrder(ID, SELL, 100, 10, OWNER, s), SECOND));
         d.decide(false);
       }},
      {"a taker one of whose two makers refused", Now::HeldInPart, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(lastLookOrder(3, BUY, 100, 6, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.decide(false);
       }},
      {"a taker one of whose two makers agreed", Now::HeldWhole, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(lastLookOrder(3, BUY, 100, 6, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.decide(true);
       }},
      {"held whole on being moved", Now::HeldWhole, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 99, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 99, 10, OWNER));
       }},
      {"put back after it was held on being moved", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 99, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 99, 10, OWNER));
         d.decide(false);
       }},
      // The part that was on the book is gone. What was held comes back alone.
      {"a slice that comes back after the rest was filled", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(3, BUY, 100, 6, TAKER, NOBODY));
         EXPECT_EQ(whereIs(d, ID), Now::HeldWhole);
         d.decide(false);
       }},

      // Conditional orders.
      {"a trailing stop", Now::Waits, spot, [](Venue& d, uint32_t s)
       {
         d.trade(100);
         d.send(trailingStop(ID, SELL, 5, 10, OWNER, s));
         d.trade(102);
       }},
      {"a stop good till a date", Now::Waits, spot, [](Venue& d, uint32_t s)
       {
         d.send(expiring(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 96, 10, OWNER, s), SECOND));
       }},
      {"a stop through a halt", Now::Waits, spot, [](Venue& d, uint32_t s)
       {
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 96, 10, OWNER, s));
         d.admin(AdminAction::Halt);
         d.admin(AdminAction::Resume);
       }},
      {"a stop limit that fired", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 96, 10, OWNER, s));
         d.trade(95);
       }},
      {"a take-profit limit that fired", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(stopOrder(ID, OrderType::TAKE_PROFIT_LIMIT, SELL, 105, 106, 10, OWNER, s));
         d.trade(105);
       }},
      {"a stop that fired on its way in", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.trade(95);
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 96, 10, OWNER, s));
       }},
      {"a stop that fired and traded in part", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 94, 4, OTHER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s));
         d.trade(95);
       }},
      {"a stop that fired and was held whole", Now::HeldWhole, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 94, 10, OTHER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s));
         d.trade(95);
       }},
      {"a stop that fired, was held whole and put back", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 94, 10, OTHER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s));
         d.trade(95);
         d.decide(false);
       }},
      {"a stop that fired and was moved", Now::Rests, spot, [](Venue& d, uint32_t s)
       {
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 96, 10, OWNER, s));
         d.trade(95);
         d.send(amendOf(ID, 97, 10, OWNER));
       }},
  };

  for (const auto& [how, type] :
       {std::pair{"a stop", OrderType::STOP_MARKET}, std::pair{"a stop limit", OrderType::STOP_LIMIT},
        std::pair{"a take-profit", OrderType::TAKE_PROFIT_MARKET},
        std::pair{"a take-profit limit", OrderType::TAKE_PROFIT_LIMIT}})
  {
    const bool limit = isLimitStop(type);
    all.push_back({how, Now::Waits, spot, [type = type, limit](Venue& d, uint32_t s)
                   { d.send(stopOrder(ID, type, SELL, 95, limit ? 94 : 0, 10, OWNER, s)); }});
  }
  for (const auto& [how, mode] :
       {std::pair{"self-trade prevention: the newest goes", STPMode::CancelNewest},
        std::pair{"self-trade prevention: the oldest goes", STPMode::CancelOldest},
        std::pair{"self-trade prevention: both go", STPMode::CancelBoth},
        std::pair{"self-trade prevention: both shrink", STPMode::Decrement}})
  {
    all.push_back({how, Now::Rests, spot, [mode = mode](Venue& d, uint32_t s)
                   { d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), mode)); }});
  }
  for (const auto& [how, to] : {std::pair{"pegged to the bid", PegRef::Bid},
                                std::pair{"pegged to the ask", PegRef::Ask},
                                std::pair{"pegged to the middle", PegRef::Mid}})
  {
    all.push_back({how, Now::Rests, spot, [to = to](Venue& d, uint32_t s)
                   {
                     d.send(limitOrder(2, BUY, 95, 10, OTHER, NOBODY));
                     d.send(limitOrder(3, SELL, 105, 10, OTHER, NOBODY));
                     d.send(pegged(limitOrder(ID, SELL, 0, 10, OWNER, s), to));
                   }});
    all.push_back({"pegged, and the market moved", Now::Rests, spot, [to = to](Venue& d, uint32_t s)
                   {
                     d.send(limitOrder(2, BUY, 95, 10, OTHER, NOBODY));
                     d.send(limitOrder(3, SELL, 105, 10, OTHER, NOBODY));
                     d.send(limitOrder(4, BUY, 90, 10, OTHER, NOBODY));
                     d.send(limitOrder(5, SELL, 107, 10, OTHER, NOBODY));
                     d.send(pegged(limitOrder(ID, SELL, 0, 10, OWNER, s), to));
                     const Price before = d.engine.book().find(ID)->price;
                     d.send(cancelOf(2, OTHER));
                     d.send(cancelOf(3, OTHER));
                     EXPECT_NE(d.engine.book().find(ID)->price, before);
                   }});
  }
  return all;
}

// Runs every story up to its end and hands over the desk.
template <class Book>
void forEveryStory(uint32_t session, const std::function<void(Desk<Book>&)>& then)
{
  for (const auto& [how, ends, config, run] : stories<Book>())
  {
    SCOPED_TRACE(how);
    Desk<Book> d(config);
    run(d, session);
    ASSERT_EQ(whereIs(d, ID), ends);
    then(d);
  }
}

// The order ID is MINE's and nobody else's, and it is the only one.
template <class Book>
void expectMine(Desk<Book>& d)
{
  ASSERT_EQ(d.engine.sessionOf(ID), MINE);
  EXPECT_TRUE(d.engine.hasSessionOrders());

  d.send(endOf(ANOTHER));
  EXPECT_TRUE(d.isAlive(ID)) << "another connection's end took it";
  EXPECT_EQ(d.engine.sessionOf(ID), MINE);

  const std::vector<OrderId> before = d.alive();
  d.send(endOf(MINE));
  EXPECT_FALSE(d.isAlive(ID)) << "its own connection's end left it";
  EXPECT_EQ(d.engine.sessionOf(ID), NOBODY);
  EXPECT_FALSE(d.engine.hasSessionOrders());
  for (const OrderId id : before)
  {
    EXPECT_TRUE(id == ID || d.isAlive(id)) << id << " went too";
  }
}

TYPED_TEST(VenueOrderSessions, AnOrderStaysWithItsConnectionWhateverItGoesThrough)
{
  forEveryStory<TypeParam>(MINE, expectMine<TypeParam>);
}

TYPED_TEST(VenueOrderSessions, ASnapshotKeepsTheConnectionOfEveryOrder)
{
  forEveryStory<TypeParam>(MINE, [](Desk<TypeParam>& d)
                           {
    const auto again = d.restored();
    EXPECT_EQ(again->engine.stateHash(), d.engine.stateHash());
    expectMine(*again); });
}

TYPED_TEST(VenueOrderSessions, AReplayedJournalKeepsTheConnectionOfEveryOrder)
{
  forEveryStory<TypeParam>(MINE, [](Desk<TypeParam>& d)
                           {
    const auto again = d.replayed();
    EXPECT_EQ(again->engine.stateHash(), d.engine.stateHash());
    expectMine(*again); });
}

TYPED_TEST(VenueOrderSessions, AnOrderOfNoConnectionStaysOne)
{
  forEveryStory<TypeParam>(NOBODY, [](Desk<TypeParam>& d)
                           {
    EXPECT_EQ(d.engine.sessionOf(ID), NOBODY);
    EXPECT_FALSE(d.engine.hasSessionOrders());
    const uint64_t state = d.engine.stateHash();
    EXPECT_EQ(d.send(endOf(MINE)), Lines{});
    EXPECT_EQ(d.send(endOf(kEverySession)), Lines{});
    EXPECT_EQ(d.engine.stateHash(), state); });
}

// The same story told by a connection and by nobody must differ in the state,
// or a snapshot that lost the connection would pass for a good one.
TYPED_TEST(VenueOrderSessions, TheConnectionOfAnOrderIsPartOfTheStateHash)
{
  for (const auto& [how, ends, config, run] : stories<TypeParam>())
  {
    SCOPED_TRACE(how);
    std::set<uint64_t> states;
    for (const uint32_t session : {NOBODY, MINE, ANOTHER})
    {
      Desk<TypeParam> d(config);
      run(d, session);
      states.insert(d.engine.stateHash());
    }
    EXPECT_EQ(states.size(), 3u);
  }
}

// ---- quotes -----------------------------------------------------------------

using Sessions = std::vector<uint32_t>;

template <class Book>
Sessions sessionsOf(const Desk<Book>& d, const std::vector<OrderId>& ids)
{
  Sessions out;
  for (const OrderId id : ids)
  {
    EXPECT_TRUE(d.isAlive(id)) << id;
    out.push_back(d.engine.sessionOf(id));
  }
  return out;
}

TYPED_TEST(VenueOrderSessions, BothSidesOfAQuoteBelongToItsConnection)
{
  Desk<TypeParam> d;
  d.send(quoteOf(11, 12, 99, 5, 101, 6, OWNER, MINE));
  EXPECT_EQ(sessionsOf(d, {11, 12}), (Sessions{MINE, MINE}));
  EXPECT_EQ(d.send(endOf(MINE)), (Lines{canceled(11, OWNER, 5), canceled(12, OWNER, 6)}));
}

TYPED_TEST(VenueOrderSessions, AQuoteThatReplacesAnotherTakesItToItsOwnConnection)
{
  Desk<TypeParam> d;
  d.send(quoteOf(11, 12, 99, 5, 101, 5, OWNER, MINE));
  d.send(quoteOf(11, 12, 98, 5, 102, 5, OWNER, ANOTHER));
  EXPECT_EQ(sessionsOf(d, {11, 12}), (Sessions{ANOTHER, ANOTHER}));
  EXPECT_EQ(d.send(endOf(MINE)), Lines{});
  EXPECT_EQ(d.send(endOf(ANOTHER)), (Lines{canceled(11, OWNER, 5), canceled(12, OWNER, 5)}));
}

TYPED_TEST(VenueOrderSessions, AQuoteOfNoConnectionTakesTheOneItReplacesOutOfItsConnection)
{
  Desk<TypeParam> d;
  d.send(quoteOf(11, 12, 99, 5, 101, 5, OWNER, MINE));
  EXPECT_TRUE(d.engine.hasSessionOrders());
  d.send(quoteOf(11, 12, 98, 5, 102, 5, OWNER, NOBODY));
  EXPECT_EQ(sessionsOf(d, {11, 12}), (Sessions{NOBODY, NOBODY}));
  EXPECT_FALSE(d.engine.hasSessionOrders());
  EXPECT_EQ(d.send(endOf(MINE)), Lines{});
  EXPECT_EQ(d.alive(), (std::vector<OrderId>{11, 12}));
}

TYPED_TEST(VenueOrderSessions, ASideAQuoteNoLongerHasIsForgotten)
{
  Desk<TypeParam> d;
  d.send(quoteOf(11, 12, 99, 5, 101, 5, OWNER, MINE));
  d.send(quoteOf(11, 12, 98, 5, 0, 0, OWNER, ANOTHER));
  EXPECT_EQ(sessionsOf(d, {11}), Sessions{ANOTHER});
  EXPECT_EQ(d.engine.sessionOf(12), NOBODY);
  d.send(limitOrder(12, SELL, 101, 5, OWNER, NOBODY));
  EXPECT_EQ(d.send(endOf(MINE)), Lines{});
  EXPECT_EQ(d.send(endOf(ANOTHER)), Lines{canceled(11, OWNER, 5)});
  EXPECT_EQ(d.alive(), std::vector<OrderId>{12});
}

TYPED_TEST(VenueOrderSessions, AQuoteRefusedWholeLeavesTheStandingOneToItsConnection)
{
  Desk<TypeParam> d;
  d.send(quoteOf(11, 12, 99, 5, 101, 5, OWNER, MINE));
  d.admin(AdminAction::Halt);
  EXPECT_EQ(d.send(quoteOf(11, 12, 98, 5, 102, 5, OWNER, ANOTHER)),
            Lines{refused(11, OWNER, RejectReason::Halted)});
  d.admin(AdminAction::Resume);
  EXPECT_EQ(d.send(quoteOf(11, 12, 98, 5, 102, 5, OTHER, ANOTHER)),
            Lines{refused(11, OTHER, RejectReason::NotOrderOwner)});
  EXPECT_EQ(sessionsOf(d, {11, 12}), (Sessions{MINE, MINE}));
  EXPECT_EQ(d.send(endOf(ANOTHER)), Lines{});
  EXPECT_EQ(d.send(endOf(MINE)), (Lines{canceled(11, OWNER, 5), canceled(12, OWNER, 5)}));
}

TYPED_TEST(VenueOrderSessions, ASideOfAQuoteThatWasRefusedBelongsToNobody)
{
  Desk<TypeParam> d;
  d.send(limitOrder(2, SELL, 99, 1, OTHER, NOBODY));
  Quote q = quoteOf(11, 12, 99, 5, 101, 5, OWNER, MINE);
  q.postOnly = true;
  EXPECT_EQ(d.send(q), (Lines{refused(11, OWNER, RejectReason::PostOnlyWouldCross),
                              accepted(12, OWNER, 5, 101)}));
  EXPECT_EQ(d.engine.sessionOf(11), NOBODY);
  EXPECT_EQ(d.engine.sessionOf(12), MINE);
}

std::vector<Rung> eightRungs()
{
  std::vector<Rung> rungs;
  for (int i = 0; i < static_cast<int>(kQuoteLadderLevels); ++i)
  {
    rungs.push_back({99.0 - i, 1, 101.0 + i, 1});
  }
  return rungs;
}

TYPED_TEST(VenueOrderSessions, EveryLevelOfALadderBelongsToItsConnection)
{
  Desk<TypeParam> d;
  d.send(ladderOf(11, 31, eightRungs(), OWNER, MINE));
  const std::vector<OrderId> all{11, 12, 13, 14, 15, 16, 17, 18, 31, 32, 33, 34, 35, 36, 37, 38};
  ASSERT_EQ(d.alive(), all);
  EXPECT_EQ(sessionsOf(d, all), Sessions(16, MINE));
  Lines expected;
  for (const OrderId id : all)
  {
    expected.push_back(canceled(id, OWNER, 1));
  }
  EXPECT_EQ(d.send(endOf(MINE)), expected);
  EXPECT_FALSE(d.engine.hasSessionOrders());
}

TYPED_TEST(VenueOrderSessions, AShorterLadderTakesItsLevelsAndForgetsTheRest)
{
  for (const uint32_t next : {ANOTHER, NOBODY})
  {
    SCOPED_TRACE(next);
    Desk<TypeParam> d;
    d.send(ladderOf(11, 31, eightRungs(), OWNER, MINE));
    EXPECT_TRUE(d.engine.hasSessionOrders());
    d.send(ladderOf(11, 31, {{99, 2, 101, 2}, {98, 2, 102, 2}}, OWNER, next));
    ASSERT_EQ(d.alive(), (std::vector<OrderId>{11, 12, 31, 32}));
    EXPECT_EQ(sessionsOf(d, {11, 12, 31, 32}), Sessions(4, next));
    EXPECT_EQ(d.engine.hasSessionOrders(), next != NOBODY);
    d.send(limitOrder(13, BUY, 97, 1, OWNER, NOBODY));
    EXPECT_EQ(d.engine.sessionOf(13), NOBODY);
    EXPECT_EQ(d.send(endOf(MINE)), Lines{});
  }
}

// An id already in use refuses the order that names it again. The one that has
// it is not touched by that, and keeps its connection.
TYPED_TEST(VenueOrderSessions, AnOrderRefusedForItsIdDoesNotTakeOverTheOneThatHasIt)
{
  for (const auto& [how, ends, config, run] : stories<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d(config);
    run(d, MINE);
    if (d.engine.tradingStatus() == TradingStatus::Halted)
    {
      d.admin(AdminAction::Resume);
    }
    ASSERT_EQ(d.send(limitOrder(ID, SELL, 139, 1, OWNER, ANOTHER)),
              Lines{refused(ID, OWNER, RejectReason::DuplicateOrderId)});
    ASSERT_EQ(d.send(stopOrder(ID, OrderType::STOP_MARKET, SELL, 61, 0, 1, OWNER, ANOTHER)),
              Lines{refused(ID, OWNER, RejectReason::DuplicateOrderId)});
    expectMine(d);
  }
}

// ---- how an order ends ------------------------------------------------------

// `begin` places the order ID of OWNER for connection `s`, and `end` ends it.
// An ending without `end` is about an order that never got to live.
template <class Book>
struct Ending
{
  const char* how;
  SymbolConfig config;
  std::function<void(Desk<Book>&, uint32_t)> begin;
  std::function<void(Desk<Book>&)> end;
};

SetAccountRiskLimits openOrdersOf(uint64_t account, int32_t cap)
{
  SetAccountRiskLimits l;
  l.symbol = kDeskSymbol;
  l.account = account;
  l.fields = AccountRiskLimitField::AccountRiskMaxOpenOrders;
  l.maxOpenOrders = cap;
  return l;
}

template <class Book>
std::vector<Ending<Book>> endings()
{
  using Venue = Desk<Book>;
  const SymbolConfig spot = deskConfig();
  const SymbolConfig perp = perpDeskConfig();
  SymbolConfig lenient = spot;
  lenient.lastLookAcceptOnTimeout = true;
  lenient.lastLookWindowNs = DurationNs{SECOND};
  SymbolConfig capped = perp;
  capped.maxPositionQty = qty(20);
  SymbolConfig nervous = spot;
  nervous.luldBps = 500;
  nervous.luldHaltNs = DurationNs{SECOND};
  SymbolConfig unique = spot;
  unique.clOrdIdWindowNs = 1000 * SECOND;

  const auto rests = [](Venue& d, uint32_t s)
  { d.send(limitOrder(ID, SELL, 100, 10, OWNER, s)); };
  const auto waits = [](Venue& d, uint32_t s)
  { d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s)); };
  const auto heldAsMaker = [](Venue& d, uint32_t s)
  {
    d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
    d.send(limitOrder(2, BUY, 100, 10, TAKER, NOBODY));
  };
  const auto heldAsTaker = [](Venue& d, uint32_t s)
  {
    d.send(lastLookOrder(2, BUY, 100, 10, OTHER, NOBODY));
    d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
  };
  // Moved, it is held in part, and the rest is cancelled for meeting its own
  // account.
  const auto heldAfterACancel = [](Venue& d, uint32_t s)
  {
    d.send(lastLookOrder(2, BUY, 99, 4, OTHER, NOBODY));
    d.send(limitOrder(3, BUY, 99, 5, OWNER, NOBODY));
    d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), STPMode::CancelNewest));
    EXPECT_EQ(d.send(amendOf(ID, 99, 10, OWNER)),
              (Lines{held(2, ID, 4),
                     canceled(ID, OWNER, 6, 0, CancelReason::SelfTradePrevention)}));
  };
  // Closes a position that is no longer there.
  const auto closesNothing = [](Venue& d, uint32_t s)
  {
    d.send(limitOrder(2, BUY, 100, 10, OWNER, NOBODY));
    d.send(limitOrder(3, SELL, 100, 10, TAKER, NOBODY));
    d.send(reducing(limitOrder(ID, SELL, 101, 10, OWNER, s)));
    d.send(limitOrder(4, BUY, 100, 10, TAKER, NOBODY));
    d.send(limitOrder(5, SELL, 100, 10, OWNER, NOBODY));
  };
  // A maker with last look bids for all that the order sells, and the order may
  // not rest.
  const auto heldAndMayNotRest = [](TimeInForce tif, bool accept)
  {
    return [tif, accept](Venue& d, uint32_t s)
    {
      d.send(lastLookOrder(2, BUY, 100, 10, OTHER, NOBODY));
      d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), tif));
      EXPECT_EQ(d.holds(), 1u);
      d.decide(accept);
    };
  };
  const auto marketHeld = [](bool accept)
  {
    return [accept](Venue& d, uint32_t s)
    {
      d.send(lastLookOrder(2, BUY, 100, 10, OTHER, NOBODY));
      d.send(market(limitOrder(ID, SELL, 0, 10, OWNER, s)));
      EXPECT_EQ(d.holds(), 1u);
      d.decide(accept);
    };
  };

  const auto buyer = [](double price, double quantity)
  {
    return [price, quantity](Venue& d)
    { d.send(limitOrder(50, BUY, price, quantity, TAKER, NOBODY)); };
  };
  const auto meetsItself = [](STPMode mode)
  {
    return [mode](Venue& d)
    { d.send(with(limitOrder(50, BUY, 100, 10, OWNER, NOBODY), mode)); };
  };
  const auto decides = [](bool accept)
  {
    return [accept](Venue& d)
    { d.decide(accept); };
  };
  const auto does = [](AdminAction action)
  {
    return [action](Venue& d)
    { d.admin(action); };
  };
  const auto amends = [](double price, double quantity)
  {
    return [price, quantity](Venue& d)
    { d.send(amendOf(ID, price, quantity, OWNER)); };
  };
  const auto cancels = [](Venue& d)
  { d.send(cancelOf(ID, OWNER)); };
  const auto cancelsAll = [](Venue& d)
  { d.send(MassCancel{OWNER, kDeskSymbol}); };
  const auto fires = [](Venue& d)
  { d.trade(95); };
  const auto aSecondPasses = [](Venue& d)
  { d.wait(SECOND); };
  // Of an order that never lived.
  const std::function<void(Venue&)> none;

  return {
      // Taken down.
      {"cancelled", spot, rests, cancels},
      {"a stop cancelled", spot, waits, cancels},
      {"a held maker cancelled", spot, heldAsMaker, cancels},
      {"a held taker cancelled", spot, heldAsTaker, cancels},
      {"with everything of its account", spot, rests, cancelsAll},
      {"a stop with everything of its account", spot, waits, cancelsAll},
      {"expired", spot, [](Venue& d, uint32_t s)
       { d.send(expiring(limitOrder(ID, SELL, 100, 10, OWNER, s), SECOND)); },
       aSecondPasses},
      {"a stop expired", spot, [](Venue& d, uint32_t s)
       { d.send(expiring(stopOrder(ID, OrderType::STOP_MARKET, SELL, 95, 0, 10, OWNER, s), SECOND)); },
       aSecondPasses},
      {"another of its group traded", spot, [](Venue& d, uint32_t s)
       {
         d.send(inGroup(limitOrder(ID, SELL, 105, 10, OWNER, s), 5));
         d.send(inGroup(limitOrder(2, SELL, 101, 10, OWNER, NOBODY), 5));
       },
       buyer(101, 1)},
      {"a stop, another of its group traded", spot, [](Venue& d, uint32_t s)
       {
         d.send(inGroup(stopOrder(ID, OrderType::STOP_MARKET, SELL, 95, 0, 10, OWNER, s), 5));
         d.send(inGroup(limitOrder(2, SELL, 101, 10, OWNER, NOBODY), 5));
       },
       buyer(101, 1)},
      {"the maker is protected", spot, rests, [](Venue& d)
       {
         d.engine.setMmp(OWNER, qty(4), DurationNs{SECOND});
         d.send(limitOrder(50, BUY, 100, 4, TAKER, NOBODY));
       }},
      {"halted and cancelled", spot, rests, does(AdminAction::HaltAndCancelAll)},
      {"a stop halted and cancelled", spot, waits, does(AdminAction::HaltAndCancelAll)},
      {"held whole, halted and cancelled", spot, heldAsMaker, does(AdminAction::HaltAndCancelAll)},
      {"delisted", spot, rests, does(AdminAction::Delist)},
      {"a stop delisted", spot, waits, does(AdminAction::Delist)},
      {"liquidated", perp, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 5000, OWNER, NOBODY));
         d.send(limitOrder(3, SELL, 100, 2500, OTHER, NOBODY));
         d.send(limitOrder(4, SELL, 100, 2500, TAKER, NOBODY));
         d.send(limitOrder(ID, SELL, 130, 10, OWNER, s)); }, [](Venue& d)
       { d.send(SetMark{kDeskSymbol, {}, px(75)}); }},
      {"a quote taken down", spot, [](Venue& d, uint32_t s)
       { d.send(quoteOf(2, ID, 0, 0, 100, 10, OWNER, s)); }, [](Venue& d)
       { d.send(quoteOf(2, ID, 0, 0, 0, 0, OWNER, NOBODY)); }},
      {"a peg that got too dear", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 95, 1, OTHER, NOBODY));
         d.send(pegged(limitOrder(ID, BUY, 0, 1000, OWNER, s), PegRef::Bid)); }, [](Venue& d)
       { d.send(limitOrder(3, BUY, 101, 1, OTHER, NOBODY)); }},

      // Traded.
      {"filled at once", spot, rests, buyer(100, 10)},
      {"filled in two goes", spot, rests, [](Venue& d)
       {
         d.send(limitOrder(50, BUY, 100, 4, TAKER, NOBODY));
         d.send(limitOrder(51, BUY, 100, 6, TAKER, NOBODY));
       }},
      {"an iceberg filled", spot, [](Venue& d, uint32_t s)
       { d.send(iceberg(limitOrder(ID, SELL, 100, 10, OWNER, s), 3)); }, buyer(100, 10)},
      {"filled by an auction", spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 10, TAKER, NOBODY));
       },
       does(AdminAction::OpenContinuous)},
      {"a stop fired and filled", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 94, 10, OTHER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s));
       },
       fires},
      {"a stop fired and found nobody", spot, [](Venue& d, uint32_t s)
       { d.send(stopOrder(ID, OrderType::STOP_MARKET, SELL, 95, 0, 10, OWNER, s)); }, fires},
      {"a stop fired and was refused for want of money", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, SELL, 130, 995, OWNER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s));
       },
       fires},
      {"a stop fired and had no position to close", perp, [](Venue& d, uint32_t s)
       { d.send(reducing(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s))); }, fires},
      {"a stop fired at the cap on open orders", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, SELL, 130, 1, OWNER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s));
         d.send(openOrdersOf(OWNER, 1));
       },
       fires},

      // Met its own account.
      {"the oldest goes", spot, rests, meetsItself(STPMode::CancelOldest)},
      {"both go", spot, rests, meetsItself(STPMode::CancelBoth)},
      {"both shrink to nothing", spot, rests, meetsItself(STPMode::Decrement)},
      {"both go in an auction", spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), STPMode::CancelBoth));
         d.send(with(limitOrder(2, BUY, 100, 10, OWNER, NOBODY), STPMode::CancelBoth));
       },
       does(AdminAction::OpenContinuous)},
      {"both shrink to nothing in an auction", spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), STPMode::Decrement));
         d.send(with(limitOrder(2, BUY, 100, 10, OWNER, NOBODY), STPMode::Decrement));
       },
       does(AdminAction::OpenContinuous)},

      // Amended to death.
      {"moved and filled", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 99, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       },
       amends(99, 10)},
      {"cut to what it has filled", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 4, TAKER, NOBODY));
       },
       amends(100, 4)},
      {"made larger than its account can pay for", spot, rests, amends(100, 5000)},
      {"post-only moved into the book", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 99, 10, OTHER, NOBODY));
         d.send(postOnly(limitOrder(ID, SELL, 100, 10, OWNER, s)));
       },
       amends(99, 10)},
      {"made larger than its account may hold", capped, rests, amends(100, 30)},
      {"moved when there is no position left to close", perp, closesNothing, amends(102, 10)},
      {"met when there is no position left to close", perp, closesNothing, buyer(101, 1)},

      // Decided by last look.
      {"a held maker accepted", spot, heldAsMaker, decides(true)},
      {"a held taker accepted", spot, heldAsTaker, decides(true)},
      {"a maker accepted in two goes", spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(limitOrder(2, BUY, 100, 4, TAKER, NOBODY));
         d.send(limitOrder(3, BUY, 100, 6, TAKER, NOBODY));
         d.decide(true);
       },
       decides(true)},
      {"a held maker accepted by the clock", lenient, heldAsMaker, aSecondPasses},
      {"a held taker accepted by the clock", lenient, heldAsTaker, aSecondPasses},
      {"a stop fired, was held whole and accepted", spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 94, 10, OTHER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_LIMIT, SELL, 95, 94, 10, OWNER, s));
         d.trade(95);
       },
       decides(true)},
      {"held on being moved and accepted", spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 99, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
         d.send(amendOf(ID, 99, 10, OWNER));
       },
       decides(true)},
      {"a slice accepted after the rest was cancelled", spot, heldAfterACancel, decides(true)},
      {"a slice refused after the rest was cancelled", spot, heldAfterACancel, decides(false)},

      // Never lived.
      {"of no quantity", spot, [](Venue& d, uint32_t s)
       { d.send(limitOrder(ID, SELL, 100, 0, OWNER, s)); }, none},
      {"between two ticks", spot, [](Venue& d, uint32_t s)
       { d.send(limitOrder(ID, SELL, 100.005, 10, OWNER, s)); }, none},
      {"for another instrument", spot, [](Venue& d, uint32_t s)
       {
         NewOrder o = limitOrder(ID, SELL, 100, 10, OWNER, s);
         o.symbol = kDeskSymbol + 1;
         d.send(o);
       },
       none},
      {"during a halt", spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::Halt);
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       },
       none},
      {"after the session closed", spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::CloseSession);
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       },
       none},
      {"under a name that was used", unique, [](Venue& d, uint32_t s)
       {
         NewOrder o = limitOrder(2, SELL, 101, 10, OWNER, NOBODY);
         o.clientOrderId = 500;
         d.send(o);
         o = limitOrder(ID, SELL, 100, 10, OWNER, s);
         o.clientOrderId = 500;
         d.send(o);
       },
       none},
      {"by an account that may not", spot, [](Venue& d, uint32_t s)
       {
         SetAdmissionProfile p;
         p.symbol = kDeskSymbol;
         p.account = OWNER;
         p.profile.deny = AdmissionDeny::DenyNewOrder;
         d.send(p);
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       },
       none},
      {"larger than its account can pay for", spot, [](Venue& d, uint32_t s)
       { d.send(limitOrder(ID, SELL, 100, 5000, OWNER, s)); }, none},
      {"post-only into the book", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 10, OTHER, NOBODY));
         d.send(postOnly(limitOrder(ID, SELL, 100, 10, OWNER, s)));
       },
       none},
      {"past the volatility band", nervous, [](Venue& d, uint32_t s)
       {
         d.trade(100);
         d.send(limitOrder(ID, SELL, 80, 10, OWNER, s));
         EXPECT_EQ(d.engine.tradingStatus(), TradingStatus::LuldPause);
       },
       none},
      {"beyond the cap on open orders", spot, [](Venue& d, uint32_t s)
       {
         d.send(openOrdersOf(OWNER, 1));
         d.send(limitOrder(2, SELL, 101, 10, OWNER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       },
       none},
      {"filled on its way in", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 10, OTHER, NOBODY));
         d.send(limitOrder(ID, SELL, 100, 10, OWNER, s));
       },
       none},
      {"immediate, found nobody", spot, [](Venue& d, uint32_t s)
       { d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), TimeInForce::IOC)); }, none},
      {"immediate, found too little", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), TimeInForce::IOC));
       },
       none},
      {"all or nothing, found too little", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), TimeInForce::FOK));
       },
       none},
      {"a market order that found too little", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 4, OTHER, NOBODY));
         d.send(market(limitOrder(ID, SELL, 0, 10, OWNER, s)));
       },
       none},
      {"the newest goes", spot, [](Venue& d, uint32_t s)
       {
         d.send(limitOrder(2, BUY, 100, 10, OWNER, NOBODY));
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), STPMode::CancelNewest));
       },
       none},
      {"immediate, held whole and let go", spot, heldAndMayNotRest(TimeInForce::IOC, true), none},
      {"immediate, held whole and refused", spot, heldAndMayNotRest(TimeInForce::IOC, false), none},
      {"all or nothing, against last look", spot, [](Venue& d, uint32_t s)
       {
         d.send(lastLookOrder(2, BUY, 100, 10, OTHER, NOBODY));
         d.send(with(limitOrder(ID, SELL, 100, 10, OWNER, s), TimeInForce::FOK));
       },
       none},
      {"a market order held whole and let go", spot, marketHeld(true), none},
      {"a market order held whole and refused", spot, marketHeld(false), none},
      {"a stop without a trigger", spot, [](Venue& d, uint32_t s)
       { d.send(stopOrder(ID, OrderType::STOP_MARKET, SELL, 0, 0, 10, OWNER, s)); }, none},
      {"a stop during a halt", spot, [](Venue& d, uint32_t s)
       {
         d.admin(AdminAction::Halt);
         d.send(stopOrder(ID, OrderType::STOP_MARKET, SELL, 95, 0, 10, OWNER, s));
       },
       none},
      {"a stop that fired on its way in and was filled", spot, [](Venue& d, uint32_t s)
       {
         d.trade(95);
         d.send(limitOrder(2, BUY, 94, 10, OTHER, NOBODY));
         d.send(stopOrder(ID, OrderType::STOP_MARKET, SELL, 95, 0, 10, OWNER, s));
       },
       none},
      {"a side of a quote refused for its price", spot, [](Venue& d, uint32_t s)
       { d.send(quoteOf(2, ID, 0, 0, 100.005, 10, OWNER, s)); }, none},
  };
}

// Whatever state the story left the instrument in, it trades again.
template <class Book>
void reopen(Desk<Book>& d)
{
  d.engine.setLuldBps(0);
  d.engine.setMmp(OWNER, qty(1'000'000), DurationNs{SECOND});
  d.wait(2 * SECOND);
  d.admin(AdminAction::Relist);
  d.admin(AdminAction::OpenSession);
  d.admin(AdminAction::Resume);
  if (d.engine.tradingStatus() == TradingStatus::AuctionPreOpen)
  {
    d.admin(AdminAction::OpenContinuous);
  }
  ASSERT_EQ(d.engine.tradingStatus(), TradingStatus::Trading);
}

// The id serves another account's orders, first of no connection and then of
// ANOTHER, and what MINE left behind is seen in neither.
template <class Book>
void expectTheIdIsFree(Desk<Book>& d)
{
  d.send(limitOrder(ID, SELL, 139, 1, OTHER, NOBODY));
  ASSERT_TRUE(d.isAlive(ID));
  EXPECT_EQ(d.engine.sessionOf(ID), NOBODY);
  EXPECT_FALSE(d.engine.hasSessionOrders());
  EXPECT_EQ(d.send(endOf(MINE)), Lines{});
  EXPECT_EQ(d.send(endOf(kEverySession)), Lines{});
  EXPECT_EQ(d.send(cancelOf(ID, OTHER)), Lines{canceled(ID, OTHER, 1)});

  d.send(limitOrder(ID, SELL, 139, 1, OTHER, ANOTHER));
  EXPECT_EQ(d.engine.sessionOf(ID), ANOTHER);
  EXPECT_EQ(d.send(endOf(MINE)), Lines{});
  EXPECT_EQ(d.send(endOf(ANOTHER)), Lines{canceled(ID, OTHER, 1)});
  EXPECT_FALSE(d.engine.hasSessionOrders());
}

TYPED_TEST(VenueOrderSessions, NothingIsLeftOfTheConnectionOfAnOrderHoweverItEnds)
{
  for (const auto& [how, config, begin, end] : endings<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d(config), nobodys(config);
    begin(d, MINE);
    begin(nobodys, NOBODY);
    if (end)
    {
      ASSERT_TRUE(d.isAlive(ID)) << "it never lived";
      EXPECT_EQ(d.engine.sessionOf(ID), MINE);
      EXPECT_TRUE(d.engine.hasSessionOrders());
      end(d);
      end(nobodys);
    }
    ASSERT_FALSE(d.isAlive(ID)) << "it is still there";
    EXPECT_EQ(d.engine.sessionOf(ID), NOBODY);
    EXPECT_FALSE(d.engine.hasSessionOrders());
    EXPECT_EQ(d.engine.stateHash(), nobodys.engine.stateHash());
    EXPECT_EQ(d.snapshotBytes(), nobodys.snapshotBytes());
    reopen(d);
    expectTheIdIsFree(d);
  }
}

// tick() is not a command: nothing comes after it that could tidy up.
TYPED_TEST(VenueOrderSessions, NothingIsLeftOfAnOrderThatExpiresBetweenCommands)
{
  Desk<TypeParam> d;
  d.send(expiring(limitOrder(ID, BUY, 99, 1, OWNER, MINE), SECOND));
  ASSERT_TRUE(d.isAlive(ID));
  d.engine.tick(2 * SECOND);
  EXPECT_FALSE(d.isAlive(ID));
  EXPECT_EQ(d.engine.sessionOf(ID), NOBODY);
  EXPECT_FALSE(d.engine.hasSessionOrders());
}

TYPED_TEST(VenueOrderSessions, NothingIsLeftOfAnOrderTakenAtTheEndOfItsConnection)
{
  forEveryStory<TypeParam>(MINE, [](Desk<TypeParam>& d)
                           {
    d.send(endOf(MINE));
    ASSERT_FALSE(d.isAlive(ID));
    reopen(d);
    expectTheIdIsFree(d); });
}

// A book with a fixed number of places can turn an order away.
TEST(VenueOrderSessionsInAFullBook, NothingIsLeftOfAnOrderTheBookRefused)
{
  Desk<LadderBook> d(deskConfig(), 2);
  d.send(limitOrder(2, SELL, 101, 1, OTHER, NOBODY));
  d.send(limitOrder(3, SELL, 102, 1, OTHER, NOBODY));
  d.send(limitOrder(ID, SELL, 100, 10, OWNER, MINE));
  ASSERT_FALSE(d.isAlive(ID));
  EXPECT_EQ(d.engine.sessionOf(ID), NOBODY);
  EXPECT_FALSE(d.engine.hasSessionOrders());
  d.send(cancelOf(2, OTHER));
  expectTheIdIsFree(d);
}

// A hold can be over before the order that asked for it has finished matching.
// OWNER is long 4 and sells 4 twice: under last look, only to reduce and 2 at a
// time, and then firmly. An order that comes for more has 2 of the first held,
// closes the position with the second, and what only reduces it is pulled.
template <class Book>
Lines matchPastAHold(Desk<Book>& d, NewOrder order)
{
  d.send(limitOrder(100, BUY, 100, 4, OWNER, NOBODY));
  d.send(limitOrder(101, SELL, 100, 4, OTHER, NOBODY));
  d.send(reducing(iceberg(lastLookOrder(2, SELL, 100, 4, OWNER, NOBODY), 2)));
  d.send(limitOrder(3, SELL, 100, 4, OWNER, NOBODY));
  Lines said = d.send(order);
  EXPECT_THAT(said, ::testing::IsSupersetOf({held(2, ID, 2), calledOff(2, ID, 2)}));
  EXPECT_EQ(d.holds(), 0u);
  return said;
}

template <class Book>
void expectNothingIsLeft(Desk<Book>& d)
{
  ASSERT_FALSE(d.isAlive(ID));
  EXPECT_EQ(d.engine.sessionOf(ID), NOBODY);
  EXPECT_FALSE(d.engine.hasSessionOrders());
  EXPECT_EQ(d.restored()->engine.stateHash(), d.engine.stateHash());
  expectTheIdIsFree(d);
}

TYPED_TEST(VenueOrderSessions, NothingIsLeftOfAnOrderCanceledAfterAHoldThatIsOver)
{
  Desk<TypeParam> d(perpDeskConfig());
  const NewOrder order = limitOrder(ID, BUY, 101, 10, TAKER, MINE);
  EXPECT_EQ(matchPastAHold(d, with(order, TimeInForce::IOC)).back(),
            canceled(ID, TAKER, 6, 4, CancelReason::ImmediateOrCancelResidual));
  expectNothingIsLeft(d);
}

TYPED_TEST(VenueOrderSessions, NothingIsLeftOfAnOrderFilledAfterAHoldThatIsOver)
{
  Desk<TypeParam> d(perpDeskConfig());
  d.send(limitOrder(4, SELL, 101, 20, OTHER, NOBODY));
  EXPECT_EQ(matchPastAHold(d, limitOrder(ID, BUY, 101, 10, TAKER, MINE)).back(),
            executed(ID, TAKER, 6, 0, 10));
  expectNothingIsLeft(d);
}

// ---- the end of a connection ------------------------------------------------

// Two accounts, two connections and none, on the book and as stops. The ids of
// what rests and of what waits are mixed.
template <class Book>
void placeOrdersOfAllKinds(Desk<Book>& d)
{
  const OrderType limitStop = OrderType::STOP_LIMIT;
  const OrderType stop = OrderType::STOP_MARKET;
  d.send(limitOrder(20, SELL, 101, 5, OWNER, MINE));
  d.send(stopOrder(10, limitStop, SELL, 90, 89, 4, OWNER, MINE));
  d.send(limitOrder(40, BUY, 99, 3, OTHER, MINE));
  d.send(stopOrder(30, stop, BUY, 120, 0, 2, OTHER, MINE));
  d.send(iceberg(limitOrder(5, SELL, 102, 10, OTHER, MINE), 3));

  d.send(limitOrder(15, SELL, 101, 5, OWNER, ANOTHER));
  d.send(stopOrder(45, stop, BUY, 120, 0, 2, OTHER, ANOTHER));
  d.send(limitOrder(25, SELL, 103, 5, OWNER, NOBODY));
  d.send(stopOrder(35, stop, SELL, 90, 0, 2, OWNER, NOBODY));
}

Lines theEndOfMine()
{
  return {canceled(5, OTHER, 10), canceled(10, OWNER, 4), canceled(20, OWNER, 5),
          canceled(30, OTHER, 2), canceled(40, OTHER, 3)};
}

Lines theEndOfEverybody()
{
  return {canceled(5, OTHER, 10), canceled(10, OWNER, 4), canceled(15, OWNER, 5),
          canceled(20, OWNER, 5), canceled(30, OTHER, 2), canceled(40, OTHER, 3),
          canceled(45, OTHER, 2)};
}

using Ids = std::vector<OrderId>;

TYPED_TEST(VenueOrderSessions, TheEndOfAConnectionTakesItsOrdersAndNoOthers)
{
  Desk<TypeParam> d;
  placeOrdersOfAllKinds(d);
  EXPECT_EQ(d.send(endOf(MINE)), theEndOfMine());
  EXPECT_EQ(d.resting(), (Ids{15, 25}));
  EXPECT_EQ(d.waiting(), (Ids{35, 45}));
  EXPECT_TRUE(d.engine.hasSessionOrders()) << "ANOTHER still has two";

  EXPECT_EQ(d.send(endOf(MINE)), Lines{}) << "there is nothing left to cancel";
  EXPECT_EQ(d.send(endOf(ANOTHER)), (Lines{canceled(15, OWNER, 5), canceled(45, OTHER, 2)}));
  EXPECT_EQ(d.alive(), (Ids{25, 35}));
  EXPECT_FALSE(d.engine.hasSessionOrders());
}

TYPED_TEST(VenueOrderSessions, TheAccountOfTheCommandDoesNotNarrowTheEndOfAConnection)
{
  for (const uint64_t account : {OWNER, OTHER, TAKER, uint64_t{12345}})
  {
    SCOPED_TRACE(account);
    Desk<TypeParam> d;
    placeOrdersOfAllKinds(d);
    EXPECT_EQ(d.send(endOf(MINE, account)), theEndOfMine());
    EXPECT_EQ(d.alive(), (Ids{15, 25, 35, 45}));
  }
}

TYPED_TEST(VenueOrderSessions, TheEndOfEveryConnectionLeavesOnlyOrdersOfNone)
{
  for (const uint64_t account : {uint64_t{0}, OWNER})
  {
    SCOPED_TRACE(account);
    Desk<TypeParam> d;
    placeOrdersOfAllKinds(d);
    EXPECT_EQ(d.send(endOf(kEverySession, account)), theEndOfEverybody());
    EXPECT_EQ(d.alive(), (Ids{25, 35}));
    EXPECT_FALSE(d.engine.hasSessionOrders());
  }
}

TYPED_TEST(VenueOrderSessions, AConnectionMayHaveAnyNumberButTheOneForAll)
{
  constexpr uint32_t LARGEST = kEverySession - 1;
  Desk<TypeParam> d;
  d.send(limitOrder(1, SELL, 101, 1, OWNER, LARGEST));
  d.send(limitOrder(2, SELL, 101, 2, OWNER, 1));
  d.send(limitOrder(3, SELL, 101, 3, OWNER, 1U << 31));
  EXPECT_EQ(sessionsOf(d, {1, 2, 3}), (Sessions{LARGEST, 1, 1U << 31}));
  EXPECT_EQ(d.send(endOf(LARGEST)), Lines{canceled(1, OWNER, 1)});
  EXPECT_EQ(d.send(endOf(1)), Lines{canceled(2, OWNER, 2)});
  EXPECT_EQ(d.send(endOf(1U << 31)), Lines{canceled(3, OWNER, 3)});
}

// The reports carry what the order had left, hidden part included, and all that
// it had filled.
TYPED_TEST(VenueOrderSessions, TheEndOfAConnectionReportsWhatWasLeftAndWhatWasFilled)
{
  Desk<TypeParam> d;
  d.send(limitOrder(1, SELL, 100, 10, OWNER, MINE));
  d.send(iceberg(limitOrder(2, SELL, 100, 10, OWNER, MINE), 3));
  d.send(limitOrder(50, BUY, 100, 5, TAKER, NOBODY));
  d.send(limitOrder(3, SELL, 105, 10, OWNER, MINE));
  d.send(amendOf(3, 106, 8, OWNER));
  ASSERT_EQ(d.resting(), (Ids{1, 2, 3}));
  EXPECT_EQ(d.send(endOf(MINE)),
            (Lines{canceled(1, OWNER, 5, 5), canceled(2, OWNER, 10), canceled(3, OWNER, 8)}));

  d.send(iceberg(limitOrder(4, SELL, 100, 10, OWNER, MINE), 3));
  d.send(limitOrder(51, BUY, 100, 4, TAKER, NOBODY));
  EXPECT_EQ(d.send(endOf(MINE)), Lines{canceled(4, OWNER, 6, 4)});

  d.send(limitOrder(5, SELL, 100, 10, OWNER, MINE));
  d.send(limitOrder(52, BUY, 100, 4, TAKER, NOBODY));
  d.send(amendOf(5, 101, 10, OWNER));
  EXPECT_EQ(d.send(endOf(MINE)), Lines{canceled(5, OWNER, 6, 4)});
}

TYPED_TEST(VenueOrderSessions, TheEndOfAConnectionNamesTheOrdersAsTheirOwnersDo)
{
  Desk<TypeParam> d;
  NewOrder o = limitOrder(1, SELL, 100, 10, OWNER, MINE);
  o.clientOrderId = 501;
  d.send(o);
  o = stopOrder(2, OrderType::STOP_MARKET, SELL, 90, 0, 5, OTHER, MINE);
  o.clientOrderId = 502;
  d.send(o);
  o = limitOrder(3, SELL, 100, 10, OWNER, MINE);
  o.clientOrderId = 503;
  d.send(o);
  d.send(amendOf(3, 101, 10, OWNER, 504));
  d.send(endOf(MINE));

  std::vector<uint64_t> names;
  for (const OutboundEvent& e : d.events())
  {
    if (const auto* gone = std::get_if<OrderCanceled>(&e))
    {
      names.push_back(gone->clientOrderId);
      EXPECT_EQ(gone->symbol, kDeskSymbol);
    }
  }
  EXPECT_EQ(names, (std::vector<uint64_t>{501, 502, 504}));
}

TYPED_TEST(VenueOrderSessions, TheEndOfAConnectionFreesTheMoneyBehindItsOrders)
{
  for (const SymbolConfig& config : {deskConfig(), perpDeskConfig()})
  {
    SCOPED_TRACE(config.linearPerp ? "margin" : "cash");
    Desk<TypeParam> d(config);
    d.send(limitOrder(1, BUY, 100, 10, OWNER, MINE));
    if (!config.linearPerp)  // a position has margin of its own
    {
      d.send(limitOrder(50, SELL, 100, 3, TAKER, NOBODY));
    }
    d.send(iceberg(limitOrder(2, SELL, 101, 10, OWNER, MINE), 2));
    d.send(quoteOf(3, 4, 98, 5, 102, 5, OTHER, MINE));
    d.send(lastLookOrder(5, SELL, 100.5, 10, OTHER, MINE));
    d.send(with(limitOrder(51, BUY, 100.5, 4, TAKER, NOBODY), TimeInForce::IOC));
    ASSERT_EQ(d.holds(), 1u);
    ASSERT_GT(d.reserved(), 0);
    d.send(endOf(MINE));
    EXPECT_EQ(d.alive(), Ids{});
    EXPECT_EQ(d.reserved(), 0);
  }
}

// One of a pair that cancel each other when one trades. Nothing traded here.
TYPED_TEST(VenueOrderSessions, TheEndOfAConnectionLeavesTheOtherOrderOfAPair)
{
  Desk<TypeParam> d;
  d.send(inGroup(limitOrder(1, SELL, 101, 10, OWNER, MINE), 5));
  d.send(inGroup(limitOrder(2, SELL, 102, 10, OWNER, NOBODY), 5));
  EXPECT_EQ(d.send(endOf(MINE)), Lines{canceled(1, OWNER, 10)});
  EXPECT_EQ(d.alive(), Ids{2});
}

// The end of its connection does to a lone order exactly what a mass cancel of
// its account would do: the same reports, and the same state after them.
TYPED_TEST(VenueOrderSessions, ALoneOrderEndsAsItWouldWithEverythingOfItsAccount)
{
  int compared = 0;
  for (const auto& [how, ends, config, run] : stories<TypeParam>())
  {
    SCOPED_TRACE(how);
    Desk<TypeParam> d(config), nobodys(config);
    run(d, MINE);
    run(nobodys, NOBODY);
    size_t owned = 0;
    for (const auto& o : nobodys.engine.snapshotAccount(OWNER).openOrders)
    {
      owned += o.id != ID ? 1 : 0;
    }
    if (owned != 0)
    {
      continue;
    }
    ++compared;
    ASSERT_EQ(d.send(endOf(MINE)), nobodys.send(MassCancel{OWNER, kDeskSymbol}));
    EXPECT_EQ(d.engine.stateHash(), nobodys.engine.stateHash());
    EXPECT_EQ(d.snapshotBytes(), nobodys.snapshotBytes());
  }
  EXPECT_GT(compared, 50);
}

// ---- the end of a connection whose orders last look holds -------------------

TYPED_TEST(VenueOrderSessions, AHeldMakerIsGivenBackAndThenCancelled)
{
  Desk<TypeParam> d;
  d.send(lastLookOrder(10, SELL, 100, 10, OWNER, MINE));
  d.send(limitOrder(11, BUY, 100, 10, TAKER, ANOTHER));
  EXPECT_EQ(d.send(endOf(MINE)),
            (Lines{changed(10, OWNER, 10, 100), accepted(11, TAKER, 10, 100),
                   calledOff(10, 11, 10), canceled(10, OWNER, 10)}));
  EXPECT_EQ(d.holds(), 0u);
  EXPECT_EQ(d.resting(), Ids{11});
  EXPECT_EQ(d.engine.sessionOf(11), ANOTHER);
}

TYPED_TEST(VenueOrderSessions, AHeldTakerIsPutOnTheBookAndThenCancelled)
{
  Desk<TypeParam> d;
  d.send(lastLookOrder(10, SELL, 100, 10, OWNER, ANOTHER));
  d.send(limitOrder(11, BUY, 100, 10, TAKER, MINE));
  EXPECT_EQ(d.send(endOf(MINE)),
            (Lines{changed(10, OWNER, 10, 100), accepted(11, TAKER, 10, 100),
                   calledOff(10, 11, 10), canceled(11, TAKER, 10)}));
  EXPECT_EQ(d.holds(), 0u);
  EXPECT_EQ(d.resting(), Ids{10});
  EXPECT_EQ(d.engine.sessionOf(10), ANOTHER);
}

TYPED_TEST(VenueOrderSessions, AHeldTakerThatMayNotRestIsCancelledOnce)
{
  Desk<TypeParam> d;
  d.send(lastLookOrder(10, SELL, 100, 10, OWNER, ANOTHER));
  d.send(with(limitOrder(11, BUY, 100, 10, TAKER, MINE), TimeInForce::IOC));
  ASSERT_EQ(d.holds(), 1u);
  EXPECT_EQ(d.send(endOf(MINE)),
            (Lines{changed(10, OWNER, 10, 100),
                   canceled(11, TAKER, 10, 0, CancelReason::ImmediateOrCancelResidual),
                   calledOff(10, 11, 10)}));
  EXPECT_EQ(d.holds(), 0u);
  EXPECT_EQ(d.alive(), Ids{10});
}

TYPED_TEST(VenueOrderSessions, BothLegsOfAHoldGoWhenBothAreOfTheConnection)
{
  Desk<TypeParam> d;
  d.send(lastLookOrder(11, SELL, 100, 10, OWNER, MINE));
  d.send(limitOrder(10, BUY, 100, 10, TAKER, MINE));
  EXPECT_EQ(d.send(endOf(MINE)),
            (Lines{changed(11, OWNER, 10, 100), accepted(10, TAKER, 10, 100),
                   calledOff(11, 10, 10), canceled(10, TAKER, 10), canceled(11, OWNER, 10)}));
  EXPECT_EQ(d.alive(), Ids{});
  EXPECT_EQ(d.reserved(), 0);
}

// All holds are called off before the first order is cancelled, the oldest hold
// first whatever its orders are numbered, and an order held only in part ends
// with its whole quantity.
TYPED_TEST(VenueOrderSessions, HoldsAreCalledOffBeforeAnythingIsCancelled)
{
  Desk<TypeParam> d;
  d.send(limitOrder(1, SELL, 105, 1, OWNER, MINE));
  d.send(lastLookOrder(12, BUY, 99, 3, OTHER, NOBODY));
  d.send(limitOrder(13, SELL, 99, 3, OWNER, MINE));
  d.send(lastLookOrder(10, SELL, 100, 10, OWNER, MINE));
  d.send(with(limitOrder(20, BUY, 100, 4, TAKER, NOBODY), TimeInForce::IOC));
  ASSERT_EQ(d.holds(), 2u);
  EXPECT_EQ(d.send(endOf(MINE)),
            (Lines{changed(12, OTHER, 3, 99), accepted(13, OWNER, 3, 99), calledOff(12, 13, 3),
                   changed(10, OWNER, 10, 100),
                   canceled(20, TAKER, 4, 0, CancelReason::ImmediateOrCancelResidual),
                   calledOff(10, 20, 4),
                   canceled(1, OWNER, 1), canceled(10, OWNER, 10), canceled(13, OWNER, 3)}));
  EXPECT_EQ(d.alive(), Ids{12});
}

TYPED_TEST(VenueOrderSessions, HoldsBetweenOtherOrdersStayOpen)
{
  Desk<TypeParam> d;
  d.send(limitOrder(1, SELL, 105, 1, OWNER, MINE));
  d.send(lastLookOrder(10, SELL, 100, 10, OWNER, ANOTHER));
  d.send(limitOrder(11, BUY, 100, 10, TAKER, NOBODY));
  EXPECT_EQ(d.send(endOf(MINE)), Lines{canceled(1, OWNER, 1)});
  EXPECT_EQ(d.holds(), 1u);
  EXPECT_EQ(d.decide(true),
            (Lines{executed(10, OWNER, 10, 0, 10), executed(11, TAKER, 10, 0, 10)}));
}

TYPED_TEST(VenueOrderSessions, TheEndOfEveryConnectionCallsOffTheirHolds)
{
  Desk<TypeParam> d;
  d.send(lastLookOrder(10, SELL, 100, 10, OWNER, MINE));
  d.send(limitOrder(11, BUY, 100, 10, TAKER, NOBODY));
  d.send(lastLookOrder(12, SELL, 101, 10, OWNER, NOBODY));
  d.send(limitOrder(13, BUY, 101, 10, TAKER, ANOTHER));
  d.send(lastLookOrder(14, SELL, 102, 10, OWNER, NOBODY));
  d.send(limitOrder(15, BUY, 102, 10, TAKER, NOBODY));
  ASSERT_EQ(d.holds(), 3u);
  EXPECT_EQ(d.send(endOf(kEverySession)),
            (Lines{changed(10, OWNER, 10, 100), accepted(11, TAKER, 10, 100),
                   calledOff(10, 11, 10), changed(12, OWNER, 10, 101),
                   accepted(13, TAKER, 10, 101), calledOff(12, 13, 10),
                   canceled(10, OWNER, 10), canceled(13, TAKER, 10)}));
  EXPECT_EQ(d.holds(), 1u);
  EXPECT_EQ(d.alive(), (Ids{11, 12, 14, 15}));
}

// ---- nothing stands in the way of the end of a connection -------------------

template <class Book>
struct Obstacle
{
  std::string what;
  std::function<void(Desk<Book>&)> put;
};

template <class Book>
std::vector<Obstacle<Book>> restrictions()
{
  using Venue = Desk<Book>;
  std::vector<Obstacle<Book>> all{{"nothing forbidden", [](Venue&) {}}};
  const auto deny = [](uint32_t what)
  {
    return [what](Venue& d)
    {
      for (const uint64_t account : {OWNER, OTHER})
      {
        SetAdmissionProfile p;
        p.symbol = kDeskSymbol;
        p.account = account;
        p.profile.deny = what;
        d.send(p);
      }
    };
  };
  const uint32_t everything = AdmissionDeny::DenyResting | AdmissionDeny::DenyAmend |
                              AdmissionDeny::DenyCancel | AdmissionDeny::DenyQuote |
                              AdmissionDeny::DenyNewOrder;
  all.push_back({"may not cancel", deny(AdmissionDeny::DenyCancel)});
  all.push_back({"may not place", deny(AdmissionDeny::DenyNewOrder)});
  all.push_back({"may not quote", deny(AdmissionDeny::DenyQuote)});
  all.push_back({"may do nothing", deny(everything)});
  all.push_back({"may do nothing, and the risk desk refuses everything", [=](Venue& d)
                 {
                   deny(everything)(d);
                   d.engine.setCreditCheck(
                       [](const CreditRequest&)
                       { return CreditDecision{false, RejectReason::InsufficientFunds}; });
                 }});
  all.push_back({"over its limits", [](Venue& d)
                 {
                   for (const uint64_t account : {OWNER, OTHER})
                   {
                     SetAccountRiskLimits l = openOrdersOf(account, 1);
                     l.fields = AccountRiskLimitField::AccountRiskMaxOpenOrders | AccountRiskLimitField::AccountRiskFatFinger;
                     l.maxOrderQty = qty(0.5);
                     d.send(l);
                   }
                 }});
  return all;
}

TYPED_TEST(VenueOrderSessions, NoStateAndNoRestrictionStopsTheEndOfAConnection)
{
  // The holds of the maker 3 are called off first.
  const Lines given{changed(3, OWNER, 4, 100),
                    canceled(60, TAKER, 4, 0, CancelReason::ImmediateOrCancelResidual),
                    calledOff(3, 60, 4), canceled(3, OWNER, 4)};
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    for (const auto& [restriction, restrict] : restrictions<TypeParam>())
    {
      for (const uint32_t whose : {MINE, kEverySession})
      {
        SCOPED_TRACE(state + ", " + restriction + (whose == MINE ? "" : ", all connections"));
        Desk<TypeParam> d(nervousDeskConfig());
        d.trade(100);
        placeOrdersOfAllKinds(d);
        d.send(lastLookOrder(3, SELL, 100, 4, OWNER, MINE));
        d.send(with(limitOrder(60, BUY, 100, 4, TAKER, NOBODY), TimeInForce::IOC));
        enter(d);
        restrict(d);
        ASSERT_EQ(d.holds(), 1u);
        const std::vector<OrderId> before = d.alive();

        Lines expected = given;
        for (const std::string& line : whose == MINE ? theEndOfMine() : theEndOfEverybody())
        {
          expected.push_back(line);
        }
        ASSERT_EQ(d.send(endOf(whose)), expected);
        std::set<OrderId> left(before.begin(), before.end());
        for (const OrderId id : {3, 60, 5, 10, 20, 30, 40})
        {
          left.erase(id);
        }
        if (whose == kEverySession)
        {
          left.erase(15);
          left.erase(45);
        }
        EXPECT_EQ(d.alive(), std::vector<OrderId>(left.begin(), left.end()));
      }
    }
  }
}

TYPED_TEST(VenueOrderSessions, TheEndOfAConnectionOnAnotherInstrumentTouchesNothing)
{
  Desk<TypeParam> d;
  placeOrdersOfAllKinds(d);
  const uint64_t state = d.engine.stateHash();
  for (const uint32_t whose : {MINE, kEverySession})
  {
    EXPECT_EQ(d.send(endOf(whose, 0, kDeskSymbol + 1)), Lines{});
    EXPECT_EQ(d.engine.stateHash(), state);
  }
  EXPECT_EQ(d.alive(), (Ids{5, 10, 15, 20, 25, 30, 35, 40, 45}));
}

TYPED_TEST(VenueOrderSessions, TheEndOfAConnectionWithoutAnInstrumentIsForAnyOne)
{
  for (const uint32_t whose : {MINE, kEverySession})
  {
    SCOPED_TRACE(whose);
    Desk<TypeParam> d;
    placeOrdersOfAllKinds(d);
    EXPECT_EQ(d.send(endOf(whose, 0, 0)), whose == MINE ? theEndOfMine() : theEndOfEverybody());
  }
}

// ---- a connection lets go of its orders --------------------------------------

InboundCommand ofNobody(InboundCommand c)
{
  std::visit(
      [](auto& command)
      {
        if constexpr (requires { command.session; })
        {
          command.session = NOBODY;
        }
      },
      c);
  return c;
}

// MINE lets go after any one of the commands of `run`. What it had placed by
// then is from there on as if no connection had placed it: beside this venue
// runs one where none had, and the two answer alike and are in the same state
// to the end. What is placed later is MINE's in both.
template <class Book>
void expectLettingGoToUndoTheTie(const SymbolConfig& config,
                                 const std::function<void(Desk<Book>&, uint32_t)>& run)
{
  Desk<Book> whole(config);
  const size_t first = whole.sent().size();
  run(whole, MINE);
  const auto& commands = whole.sent();
  for (size_t at = first; at <= commands.size(); ++at)
  {
    for (const bool restarts : {false, true})
    {
      SCOPED_TRACE("after " + std::to_string(at - first) + " commands" +
                   (restarts ? ", and the venue starts again" : ""));
      auto mine = std::make_unique<Desk<Book>>(config);
      Desk<Book> nobodys(config);
      for (size_t i = first; i < at; ++i)
      {
        const auto& [ns, c] = commands[i];
        EXPECT_EQ(mine->sendAt(ns, c), nobodys.sendAt(ns, ofNobody(c)));
      }
      EXPECT_EQ(mine->send(lettingGo(MINE)), Lines{});
      EXPECT_EQ(nobodys.send(lettingGo(MINE)), Lines{});
      EXPECT_FALSE(mine->engine.hasSessionOrders());
      ASSERT_EQ(mine->engine.stateHash(), nobodys.engine.stateHash());
      if (restarts)
      {
        mine = mine->restored();
      }
      for (size_t i = at; i < commands.size(); ++i)
      {
        const auto& [ns, c] = commands[i];
        EXPECT_EQ(mine->sendAt(ns, c), nobodys.sendAt(ns, c));
        ASSERT_EQ(mine->engine.stateHash(), nobodys.engine.stateHash())
            << i - first + 1 << " commands in";
      }
      EXPECT_EQ(mine->send(endOf(MINE)), nobodys.send(endOf(MINE)));
      EXPECT_FALSE(mine->engine.hasSessionOrders());
    }
  }
}

TYPED_TEST(VenueOrderSessions, OrdersLetGoOfAreOfNoConnectionWhereverTheyAre)
{
  for (const auto& [how, ends, config, run] : stories<TypeParam>())
  {
    SCOPED_TRACE(how);
    expectLettingGoToUndoTheTie<TypeParam>(config, run);
  }
}

TYPED_TEST(VenueOrderSessions, OrdersLetGoOfEndAsThoseOfNoConnectionDo)
{
  for (const auto& [how, config, begin, end] : endings<TypeParam>())
  {
    SCOPED_TRACE(how);
    expectLettingGoToUndoTheTie<TypeParam>(config, [&](Desk<TypeParam>& d, uint32_t s)
                                           {
      begin(d, s);
      if (end)
      {
        end(d);
      } });
  }
}

TYPED_TEST(VenueOrderSessions, LettingGoLeavesOtherConnectionsAlone)
{
  Desk<TypeParam> d;
  placeOrdersOfAllKinds(d);
  EXPECT_EQ(d.send(lettingGo(MINE)), Lines{});
  EXPECT_EQ(sessionsOf(d, {5, 10, 15, 20, 25, 30, 35, 40, 45}),
            (Sessions{NOBODY, NOBODY, ANOTHER, NOBODY, NOBODY, NOBODY, NOBODY, NOBODY, ANOTHER}));
  EXPECT_EQ(d.send(endOf(MINE)), Lines{});
  EXPECT_EQ(d.send(endOf(kEverySession)), (Lines{canceled(15, OWNER, 5), canceled(45, OTHER, 2)}));
  EXPECT_EQ(d.alive(), (Ids{5, 10, 20, 25, 30, 35, 40}));
}

TYPED_TEST(VenueOrderSessions, NothingIsLetGoOfOnAnotherInstrumentOrByAnotherConnection)
{
  Desk<TypeParam> d;
  placeOrdersOfAllKinds(d);
  const uint64_t state = d.engine.stateHash();
  for (const ReleaseSession& r :
       {lettingGo(MINE, kDeskSymbol + 1), lettingGo(MINE + 7), lettingGo(NOBODY)})
  {
    EXPECT_EQ(d.send(r), Lines{});
    EXPECT_EQ(d.engine.stateHash(), state);
  }
  EXPECT_EQ(d.send(endOf(MINE)), theEndOfMine());
}

TYPED_TEST(VenueOrderSessions, AnOrderPlacedAfterLettingGoGoesWithItsConnection)
{
  Desk<TypeParam> d;
  d.send(limitOrder(1, SELL, 101, 5, OWNER, MINE));
  d.send(lettingGo(MINE));
  d.send(limitOrder(2, SELL, 102, 5, OWNER, MINE));
  for (const auto& venue : {d.restored(), d.replayed()})
  {
    EXPECT_EQ(venue->engine.stateHash(), d.engine.stateHash());
    EXPECT_EQ(venue->send(endOf(MINE)), Lines{canceled(2, OWNER, 5)});
    EXPECT_EQ(venue->alive(), Ids{1});
  }
}

TEST(VenueOrderSessionsOfManyInstruments, LettingGoReachesTheInstrumentItNames)
{
  constexpr SymbolId THERE = kDeskSymbol + 1;
  SymbolRouter<MatchingBook> router(2);
  const EventSink unheard = [](const OutboundEvent&) {};
  SymbolConfig config = deskConfig();
  const auto& here = router.addSymbol(config, unheard);
  config.id = THERE;
  const auto& there = router.addSymbol(config, unheard);
  for (const SymbolId symbol : {kDeskSymbol, THERE})
  {
    NewOrder o = limitOrder(ID, SELL, 101, 5, OWNER, MINE);
    o.symbol = symbol;
    router.submit(o);
  }
  router.submit(lettingGo(MINE, THERE));
  EXPECT_EQ(here.sessionOf(ID), MINE);
  EXPECT_EQ(there.sessionOf(ID), NOBODY);
}

// ---- a mass cancel by account is what it was --------------------------------

TYPED_TEST(VenueOrderSessions, AMassCancelByAccountDoesNotAskForTheConnection)
{
  Desk<TypeParam> d;
  placeOrdersOfAllKinds(d);
  EXPECT_EQ(d.send(MassCancel{OWNER, kDeskSymbol}),
            (Lines{canceled(15, OWNER, 5), canceled(20, OWNER, 5), canceled(25, OWNER, 5),
                   canceled(10, OWNER, 4), canceled(35, OWNER, 2)}));
  EXPECT_EQ(d.alive(), (Ids{5, 30, 40, 45}));
  EXPECT_EQ(sessionsOf(d, {5, 30, 40, 45}), (Sessions{MINE, MINE, MINE, ANOTHER}));
}

TYPED_TEST(VenueOrderSessions, AMassCancelOfNeitherAccountNorConnectionTakesNothing)
{
  Desk<TypeParam> d;
  placeOrdersOfAllKinds(d);
  EXPECT_EQ(d.send(MassCancel{0, kDeskSymbol}), Lines{});
  EXPECT_EQ(d.alive(), (Ids{5, 10, 15, 20, 25, 30, 35, 40, 45}));
}

// ---- restarts ---------------------------------------------------------------

// After each part of the day the venue starts again from its snapshot, and the
// next part finds it as it was. One that never stopped runs beside it.
TYPED_TEST(VenueOrderSessions, AnyNumberOfRestartsChangesNothing)
{
  struct Part
  {
    std::vector<InboundCommand> commands;
    std::map<OrderId, uint32_t> sessions;  // of all orders that are alive after it
  };
  const std::vector<Part> day{
      {{limitOrder(1, SELL, 101, 10, OWNER, MINE), limitOrder(2, SELL, 102, 10, OWNER, ANOTHER),
        stopOrder(3, OrderType::STOP_LIMIT, SELL, 95, 96, 10, OTHER, MINE),
        quoteOf(11, 12, 90, 5, 110, 5, OTHER, ANOTHER), limitOrder(4, SELL, 103, 10, OWNER, NOBODY)},
       {{1, MINE}, {2, ANOTHER}, {3, MINE}, {11, ANOTHER}, {12, ANOTHER}, {4, NOBODY}}},
      {{amendOf(1, 104, 8, OWNER), quoteOf(11, 12, 91, 5, 109, 5, OTHER, MINE),
        limitOrder(20, BUY, 95, 1, TAKER, NOBODY), limitOrder(21, SELL, 95, 1, OTHER, NOBODY)},
       {{1, MINE}, {2, ANOTHER}, {3, MINE}, {11, MINE}, {12, MINE}, {4, NOBODY}}},
      {{limitOrder(22, BUY, 96, 4, TAKER, NOBODY), cancelOf(2, OWNER),
        limitOrder(2, SELL, 102, 10, TAKER, NOBODY)},
       {{1, MINE}, {2, NOBODY}, {3, MINE}, {11, MINE}, {12, MINE}, {4, NOBODY}}},
      {{lastLookOrder(5, SELL, 95.5, 10, OWNER, ANOTHER), limitOrder(6, BUY, 95.5, 10, TAKER, MINE)},
       {{1, MINE},
        {2, NOBODY},
        {3, MINE},
        {11, MINE},
        {12, MINE},
        {4, NOBODY},
        {5, ANOTHER},
        {6, MINE}}},
  };
  Desk<TypeParam> straight;
  auto restarted = std::make_unique<Desk<TypeParam>>();
  for (size_t part = 0; part < day.size(); ++part)
  {
    SCOPED_TRACE("part " + std::to_string(part));
    for (const InboundCommand& c : day[part].commands)
    {
      EXPECT_EQ(restarted->send(c), straight.send(c));
    }
    restarted = restarted->restored()->restored();
    ASSERT_EQ(restarted->engine.stateHash(), straight.engine.stateHash());
    Ids ids;
    for (const auto& [id, session] : day[part].sessions)
    {
      ids.push_back(id);
      EXPECT_EQ(restarted->engine.sessionOf(id), session) << id;
      EXPECT_EQ(straight.engine.sessionOf(id), session) << id;
    }
    EXPECT_EQ(restarted->alive(), ids);
  }
  const Lines end{changed(5, OWNER, 10, 95.5), accepted(6, TAKER, 10, 95.5), calledOff(5, 6, 10),
                  canceled(1, OWNER, 8), canceled(3, OTHER, 6, 4), canceled(6, TAKER, 10),
                  canceled(11, OTHER, 5), canceled(12, OTHER, 5)};
  EXPECT_EQ(straight.send(endOf(MINE)), end);
  EXPECT_EQ(restarted->send(endOf(MINE)), end);
  EXPECT_EQ(restarted->alive(), (Ids{2, 4, 5}));
  EXPECT_EQ(restarted->engine.stateHash(), straight.engine.stateHash());
}

// The end of a connection is a command like any other: it is in the journal,
// and a replay does it again in its place.
TYPED_TEST(VenueOrderSessions, AReplayRepeatsTheEndOfAConnection)
{
  Desk<TypeParam> d;
  placeOrdersOfAllKinds(d);
  d.send(endOf(MINE));
  d.send(limitOrder(20, SELL, 101, 5, OWNER, MINE));
  const auto again = d.replayed();
  EXPECT_EQ(again->engine.stateHash(), d.engine.stateHash());
  EXPECT_EQ(again->alive(), (Ids{15, 20, 25, 35, 45}));
  EXPECT_EQ(again->send(endOf(kEverySession)),
            (Lines{canceled(15, OWNER, 5), canceled(20, OWNER, 5), canceled(45, OTHER, 2)}));
}

TYPED_TEST(VenueOrderSessions, TheStateSaysWhichOrderIsOfWhichConnection)
{
  Desk<TypeParam> d, swapped;
  d.send(limitOrder(1, SELL, 101, 10, OWNER, MINE));
  d.send(limitOrder(2, SELL, 102, 10, OWNER, ANOTHER));
  swapped.send(limitOrder(1, SELL, 101, 10, OWNER, ANOTHER));
  swapped.send(limitOrder(2, SELL, 102, 10, OWNER, MINE));
  EXPECT_NE(d.engine.stateHash(), swapped.engine.stateHash());
}

TYPED_TEST(VenueOrderSessions, AnOrderThatOutlivedARestartLeavesNothingEither)
{
  for (const auto& [how, config, begin, end] : endings<TypeParam>())
  {
    if (!end)
    {
      continue;
    }
    SCOPED_TRACE(how);
    Desk<TypeParam> before(config), nobodys(config);
    begin(before, MINE);
    begin(nobodys, NOBODY);
    const auto d = before.restored();
    EXPECT_EQ(d->engine.sessionOf(ID), MINE);
    end(*d);
    end(nobodys);
    ASSERT_FALSE(d->isAlive(ID)) << "it is still there";
    EXPECT_EQ(d->engine.sessionOf(ID), NOBODY);
    EXPECT_FALSE(d->engine.hasSessionOrders());
    EXPECT_EQ(d->engine.stateHash(), nobodys.engine.stateHash());
  }
}

// Last look holds an order, the venue starts again, and only then the hold
// ends. Both orders are what they were, whichever of them it had taken whole.
TYPED_TEST(VenueOrderSessions, AHoldThatOutlivesARestartGivesBothOrdersBackToTheirConnections)
{
  enum class Ends
  {
    LetGo,
    Refused,
    ByTheClock,
  };
  SymbolConfig strict = deskConfig();
  strict.lastLookWindowNs = DurationNs{SECOND};
  SymbolConfig lenient = strict;
  lenient.lastLookAcceptOnTimeout = true;

  for (const auto& [making, taking] : {std::pair{10.0, 10.0}, {10.0, 4.0}, {4.0, 10.0}})
  {
    for (const auto& [config, how, trades] :
         {std::tuple{strict, Ends::LetGo, true}, std::tuple{strict, Ends::Refused, false},
          std::tuple{strict, Ends::ByTheClock, false}, std::tuple{lenient, Ends::ByTheClock, true}})
    {
      SCOPED_TRACE(text(making) + " for " + text(taking) + (trades ? ", traded" : ", refused") +
                   (how == Ends::ByTheClock ? " by the clock" : ""));
      Desk<TypeParam> live(config);
      live.send(lastLookOrder(10, SELL, 100, making, OWNER, MINE));
      live.send(limitOrder(11, BUY, 100, taking, TAKER, ANOTHER));
      ASSERT_EQ(live.holds(), 1u);
      const auto again = live.restored()->restored();
      ASSERT_EQ(again->holds(), 1u);
      EXPECT_EQ(sessionsOf(*again, {10, 11}), (Sessions{MINE, ANOTHER}));

      const auto finish = [&, how = how](Desk<TypeParam>& d)
      { return how == Ends::ByTheClock ? d.wait(SECOND) : d.decide(how == Ends::LetGo); };
      EXPECT_EQ(finish(*again), finish(live));
      EXPECT_EQ(again->engine.stateHash(), live.engine.stateHash());
      ASSERT_EQ(again->holds(), 0u);

      const double traded = trades ? std::min(making, taking) : 0;
      Lines maker, taker;
      if (making > traded)
      {
        EXPECT_EQ(again->engine.sessionOf(10), MINE);
        maker.push_back(canceled(10, OWNER, making - traded, traded));
      }
      if (taking > traded)
      {
        EXPECT_EQ(again->engine.sessionOf(11), ANOTHER);
        taker.push_back(canceled(11, TAKER, taking - traded, traded));
      }
      EXPECT_EQ(again->send(endOf(MINE)), maker);
      EXPECT_EQ(again->send(endOf(ANOTHER)), taker);
      EXPECT_FALSE(again->engine.hasSessionOrders());
    }
  }
}

// ---- any sequence of commands -----------------------------------------------

// Every account has its own ids: the lower ones for orders and stops, the upper
// ones for quotes and for orders that a quote may replace.
constexpr uint64_t kTraders[] = {OWNER, OTHER, TAKER};
constexpr OrderId kIdsOfAnAccount = 100;
constexpr OrderId kOrderIds = 8;
constexpr OrderId kBids = 20;
constexpr OrderId kAsks = 30;

// A TimeTick here is time passing, by as many milliseconds as its symbol says.
// With 0 the venue starts again from its snapshot. A LastLookDecision is about
// the oldest hold.
// Every draw has a statement of its own: the arguments of one call are evaluated
// in an order the compiler chooses, and a seed has to give the same commands
// everywhere.
std::vector<InboundCommand> anyCommands(uint64_t seed, size_t count)
{
  std::mt19937_64 rng(seed);
  const auto upTo = [&](uint64_t n)
  { return static_cast<uint32_t>(rng() % n); };
  const auto oneIn = [&](uint64_t n)
  { return rng() % n == 0; };
  const auto price = [&]
  { return 95.0 + upTo(11); };
  const auto session = [&]
  { return oneIn(4) ? NOBODY : MINE + upTo(3); };
  const auto side = [&]
  { return oneIn(2) ? BUY : SELL; };

  int64_t now = 1;
  bool open = true;
  std::vector<InboundCommand> all;
  while (all.size() < count)
  {
    const uint32_t trader = upTo(std::size(kTraders));
    const uint64_t account = kTraders[trader];
    const OrderId base = kIdsOfAnAccount * (trader + 1);
    const OrderId orderId = base + upTo(kOrderIds);
    const OrderId quotes = base + (oneIn(2) ? kBids : kAsks);
    const OrderId quoteId = quotes + upTo(3);
    if (!open && oneIn(6))
    {
      open = true;
      all.push_back(AdminCmd{kDeskSymbol, AdminAction::OpenSession, {}});
      all.push_back(AdminCmd{kDeskSymbol, AdminAction::Resume, {}});
      all.push_back(AdminCmd{kDeskSymbol, AdminAction::OpenContinuous, {}});
      continue;
    }
    const uint32_t what = upTo(100);
    if (what < 40)
    {
      const bool plain = oneIn(4);
      const Side to = side();
      const double at = price();
      const double size = 1 + upTo(5);
      const uint32_t from = session();
      NewOrder o = limitOrder(plain ? quoteId : orderId, to, at, size, account, from);
      o.lastLook = oneIn(3);
      o.stp = static_cast<STPMode>(upTo(5));
      if (!plain && oneIn(5))
      {
        constexpr OrderType conditional[] = {OrderType::STOP_MARKET, OrderType::STOP_LIMIT,
                                             OrderType::TAKE_PROFIT_MARKET,
                                             OrderType::TAKE_PROFIT_LIMIT};
        o.type = conditional[upTo(4)];
        o.triggerPrice = px(price());
      }
      else if (!plain && oneIn(20))
      {
        const Side stopTo = side();
        const double stopSize = 1 + upTo(3);
        o = trailingStop(orderId, stopTo, stopSize, 2, account, session());
      }
      else if (oneIn(12))
      {
        const Side pegTo = side();
        const NewOrder unpriced = limitOrder(o.id, pegTo, 0, 2, account, session());
        o = pegged(unpriced, static_cast<PegRef>(1 + upTo(3)));
      }
      else if (oneIn(12))
      {
        o = market(o);
      }
      else if (oneIn(8))
      {
        o = iceberg(o, 1);
      }
      if (oneIn(10))
      {
        o = expiring(o, now + 1'000'000 * (1 + upTo(20)));
      }
      else if (oneIn(5))
      {
        constexpr TimeInForce others[] = {TimeInForce::IOC, TimeInForce::FOK,
                                          TimeInForce::POST_ONLY};
        o.tif = others[upTo(3)];
      }
      if (oneIn(10))
      {
        o.ocoGroup = 10 * account + upTo(2) + 1;
      }
      all.push_back(o);
    }
    else if (what < 48)
    {
      const OrderId id = oneIn(3) ? quoteId : orderId;
      all.push_back(cancelOf(id, oneIn(8) ? kTraders[upTo(3)] : account));
    }
    else if (what < 60)
    {
      const OrderId id = oneIn(3) ? quoteId : orderId;
      const double at = price();
      all.push_back(amendOf(id, at, 1 + upTo(6), account));
    }
    else if (what < 70)
    {
      const OrderId bid = base + kBids + upTo(3);
      const OrderId ask = base + kAsks + upTo(3);
      const double bidAt = 95.0 + upTo(6);
      const double bidSize = upTo(4);
      const double askAt = 100.0 + upTo(6);
      const double askSize = upTo(4);
      Quote q = quoteOf(bid, ask, bidAt, bidSize, askAt, askSize, account, session());
      q.lastLook = oneIn(3);
      q.postOnly = oneIn(4);
      all.push_back(q);
    }
    else if (what < 74)
    {
      std::vector<Rung> rungs;
      for (uint32_t i = 0, n = 1 + upTo(4); i < n; ++i)
      {
        rungs.push_back({99.0 - i, 1.0 * upTo(3), 101.0 + i, 1.0 * upTo(3)});
      }
      all.push_back(ladderOf(base + kBids, base + kAsks, rungs, account, session()));
    }
    else if (what < 82)
    {
      LastLookDecision d;
      d.accept = oneIn(2);
      all.push_back(d);
    }
    else if (what < 88)
    {
      const uint32_t ms = 1 + upTo(4);
      now += ms * 1'000'000;
      all.push_back(TimeTick{ms});
    }
    else if (what < 90)
    {
      all.push_back(lettingGo(MINE + upTo(3)));
    }
    else if (what < 95)
    {
      const uint32_t ending = oneIn(8) ? kEverySession : MINE + upTo(3);
      all.push_back(endOf(ending, oneIn(2) ? 0 : account));
    }
    else if (what < 97)
    {
      all.push_back(MassCancel{account, kDeskSymbol});
    }
    else if (what < 98)
    {
      all.push_back(TimeTick{0});
    }
    else
    {
      constexpr AdminAction stops[] = {AdminAction::Halt, AdminAction::CloseSession,
                                       AdminAction::BeginPreOpen};
      open = false;
      all.push_back(AdminCmd{kDeskSymbol, stops[upTo(3)], {}});
    }
  }
  return all;
}

// Runs the commands on an engine and keeps, beside it, only who placed each
// order that is alive. What is alive, the engine is asked.
template <class Book>
std::optional<std::string> firstMistake(const std::vector<InboundCommand>& commands)
{
  SymbolConfig config = deskConfig();
  config.lastLookWindowNs = DurationNs{6'000'000};
  auto d = std::make_unique<Desk<Book>>(config, 1024);
  std::map<OrderId, uint32_t> placedBy;
  bool halted = false;

  for (size_t i = 0; i < commands.size(); ++i)
  {
    const InboundCommand& c = commands[i];
    const auto wrong = [&](const std::string& what)
    { return "after command " + std::to_string(i) + ": " + what; };

    const Ids before = d->alive();
    const auto was = [&](OrderId id)
    { return std::binary_search(before.begin(), before.end(), id); };
    // Takers that a refusal of their hold cancels.
    std::set<OrderId> onlyHeld;
    d->engine.forEachHold(
        [&](const auto& h)
        {
          if (!h.takerCanRest())
          {
            onlyHeld.insert(h.taker);
          }
        });
    for (const OrderId id : d->resting())
    {
      onlyHeld.erase(id);
    }

    const TradingStatus status = d->engine.tradingStatus();
    // A halt during an auction is not seen in the status.
    const bool takesQuotes =
        !halted && (status == TradingStatus::Trading || status == TradingStatus::AuctionPreOpen);
    if (const auto* admin = std::get_if<AdminCmd>(&c))
    {
      halted = admin->action == AdminAction::Halt ||
               (halted && admin->action != AdminAction::Resume);
    }
    const MassCancel* end = std::get_if<MassCancel>(&c);
    if (end != nullptr && end->session == NOBODY)
    {
      end = nullptr;
    }

    // Orders whose time ran out between the last command and this one: they end
    // before it is looked at, and their ids are free for it.
    const auto expired = [&]
    {
      std::set<OrderId> ids;
      for (const OutboundEvent& e : d->events())
      {
        if (const auto* r = std::get_if<OrderCanceled>(&e);
            r != nullptr && r->reason == CancelReason::Expired)
        {
          ids.insert(r->id);
        }
      }
      return ids;
    };

    std::vector<std::pair<OrderId, uint32_t>> placed;
    if (const auto* tick = std::get_if<TimeTick>(&c))
    {
      if (tick->symbol != 0)
      {
        d->wait(static_cast<int64_t>(tick->symbol) * 1'000'000);
      }
      else
      {
        const uint64_t state = d->engine.stateHash();
        d = d->restored();
        if (d->engine.stateHash() != state)
        {
          return wrong("the snapshot gives another state");
        }
      }
    }
    else if (const auto* decision = std::get_if<LastLookDecision>(&c))
    {
      d->decide(decision->accept);
    }
    else if (const auto* quote = std::get_if<Quote>(&c))
    {
      if (!takesQuotes)
      {
        continue;
      }
      d->send(*quote);
      placed = {{quote->bidId, quote->session}, {quote->askId, quote->session}};
    }
    else if (const auto* ladder = std::get_if<QuoteLadder>(&c))
    {
      if (!takesQuotes)
      {
        continue;
      }
      d->send(*ladder);
      for (OrderId rung = 0; rung < kQuoteLadderLevels; ++rung)
      {
        placed.emplace_back(ladder->bidIdBase + rung, ladder->session);
        placed.emplace_back(ladder->askIdBase + rung, ladder->session);
      }
    }
    else
    {
      d->send(c);
      if (const auto* order = std::get_if<NewOrder>(&c);
          order != nullptr && (!was(order->id) || expired().contains(order->id)))
      {
        placed = {{order->id, order->session}};
      }
    }

    for (const auto& [id, session] : placed)
    {
      placedBy[id] = session;
    }
    if (const auto* release = std::get_if<ReleaseSession>(&c))
    {
      for (auto& [id, session] : placedBy)
      {
        session = session == release->session ? NOBODY : session;
      }
    }
    std::map<OrderId, uint32_t> gone;
    for (auto at = placedBy.begin(); at != placedBy.end();)
    {
      if (d->isAlive(at->first))
      {
        ++at;
      }
      else
      {
        gone.insert(*at);
        at = placedBy.erase(at);
      }
    }

    if (end != nullptr)
    {
      Ids told;
      for (const OutboundEvent& e : d->events())
      {
        if (const auto* r = std::get_if<OrderCanceled>(&e);
            r != nullptr && r->reason == CancelReason::UserRequested)
        {
          told.push_back(r->id);
        }
      }
      Ids expected;
      const auto isOfIt = [&](uint32_t session)
      { return end->session == kEverySession ? session != NOBODY : session == end->session; };
      const std::set<OrderId> ofTheirTime = expired();
      for (const auto& [id, session] : gone)
      {
        if (ofTheirTime.contains(id))
        {
          continue;
        }
        if (isOfIt(session) && !onlyHeld.contains(id))
        {
          expected.push_back(id);
        }
        else if (!isOfIt(session) && !onlyHeld.contains(id))
        {
          return wrong("order " + std::to_string(id) + " of another connection went");
        }
      }
      for (const auto& [id, session] : placedBy)
      {
        if (isOfIt(session))
        {
          return wrong("order " + std::to_string(id) + " was left");
        }
      }
      if (told != expected)
      {
        return wrong("the reports are not one for each order, in the order of their ids");
      }
    }

    bool any = false;
    std::set<OrderId> notAsked;
    d->engine.forEachHold(
        [&](const auto& h)
        {
          if (!h.takerCanRest())
          {
            notAsked.insert(h.taker);
          }
        });
    for (uint32_t trader = 1; trader <= std::size(kTraders); ++trader)
    {
      for (OrderId id = kIdsOfAnAccount * trader; id < kIdsOfAnAccount * trader + 40; ++id)
      {
        const auto at = placedBy.find(id);
        const uint32_t session = at == placedBy.end() ? NOBODY : at->second;
        any = any || (session != NOBODY && !notAsked.contains(id));
        if (!notAsked.contains(id) && d->engine.sessionOf(id) != session)
        {
          return wrong("order " + std::to_string(id) + " is of " +
                       std::to_string(d->engine.sessionOf(id)) + " and not of " +
                       std::to_string(session));
        }
      }
    }
    if (d->engine.hasSessionOrders() != any && (any || notAsked.empty()))
    {
      return wrong(any ? "no order has a connection" : "an order still has a connection");
    }
  }
  return std::nullopt;
}

TYPED_TEST(VenueOrderSessions, WhoPlacedAnOrderIsKnownThroughAnySequenceOfCommands)
{
  for (uint64_t seed = 1; seed <= 20; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    const std::vector<InboundCommand> commands = anyCommands(seed, 1500);
    const std::optional<std::string> mistake = firstMistake<TypeParam>(commands);
    if (!mistake.has_value())
    {
      continue;
    }
    const auto shortest = fuzz::shrinkCounterexample(
        commands, [](const std::vector<InboundCommand>& some)
        { return firstMistake<TypeParam>(some).has_value(); });
    fuzz::printCounterexample(shortest);
    FAIL() << firstMistake<TypeParam>(shortest.commands).value_or(*mistake);
  }
}

}  // namespace

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

// A matching engine with a ledger behind it and a handful of funded accounts:
// commands in short form, reports as one line of text each, and what a restart
// makes of the engine.

#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/messages.h"
#include "lrvx/book/ladder_book.h"
#include "tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace lrvx::venue::test
{

inline constexpr SymbolId kDeskSymbol = 1;
inline constexpr AssetId kDeskBase = 0;
inline constexpr AssetId kDeskQuote = 1;
inline constexpr uint64_t kDeskVenueAccount = 999;
inline constexpr uint64_t kDeskAccounts[] = {7, 8, 9};

inline Price px(double v) { return Price::fromDouble(v); }
inline Quantity qty(double v) { return Quantity::fromDouble(v); }

// Prices from 60 to 140 by 0.01, and a maker with last look has all the time it
// wants.
inline SymbolConfig deskConfig()
{
  SymbolConfig c;
  c.id = kDeskSymbol;
  c.baseAsset = kDeskBase;
  c.quoteAsset = kDeskQuote;
  c.tickSize = px(0.01);
  c.minPrice = px(60);
  c.maxPrice = px(140);
  c.lastLookWindowNs = DurationNs{1'000'000'000'000};
  return c;
}

inline SymbolConfig perpDeskConfig()
{
  SymbolConfig c = deskConfig();
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  c.maintenanceMarginBps = 500;
  return c;
}

// A price 5% away from the last trade pauses the instrument for longer than a
// test waits.
inline SymbolConfig nervousDeskConfig()
{
  SymbolConfig c = deskConfig();
  c.luldBps = 500;
  c.luldHaltNs = DurationNs{1'000'000'000'000};
  return c;
}

// Commands of a connection name it in `session`, 0 is none.
inline NewOrder limitOrder(OrderId id, Side side, double price, double quantity, uint64_t account,
                           uint32_t session)
{
  NewOrder o;
  o.id = id;
  o.symbol = kDeskSymbol;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(quantity);
  o.accountId = account;
  o.session = session;
  return o;
}

inline NewOrder lastLookOrder(OrderId id, Side side, double price, double quantity,
                              uint64_t account, uint32_t session)
{
  NewOrder o = limitOrder(id, side, price, quantity, account, session);
  o.lastLook = true;
  return o;
}

// A stop or a take-profit. The price is what its limit forms rest at.
inline NewOrder stopOrder(OrderId id, OrderType type, Side side, double trigger, double price,
                          double quantity, uint64_t account, uint32_t session)
{
  NewOrder o = limitOrder(id, side, price, quantity, account, session);
  o.type = type;
  o.triggerPrice = px(trigger);
  return o;
}

inline NewOrder trailingStop(OrderId id, Side side, double offset, double quantity,
                             uint64_t account, uint32_t session)
{
  NewOrder o = limitOrder(id, side, 0, quantity, account, session);
  o.type = OrderType::TRAILING_STOP;
  o.trailingOffset = px(offset);
  return o;
}

// Quantity 0 leaves a side empty.
inline Quote quoteOf(OrderId bidId, OrderId askId, double bidPrice, double bidQty, double askPrice,
                     double askQty, uint64_t account, uint32_t session)
{
  Quote q;
  q.bidId = bidId;
  q.askId = askId;
  q.symbol = kDeskSymbol;
  q.bidPrice = px(bidPrice);
  q.bidQty = qty(bidQty);
  q.askPrice = px(askPrice);
  q.askQty = qty(askQty);
  q.accountId = account;
  q.session = session;
  return q;
}

struct Rung
{
  double bidPrice{};
  double bidQty{};
  double askPrice{};
  double askQty{};
};

// Bids are bidIdBase, bidIdBase + 1, ..., asks askIdBase, askIdBase + 1, ...
inline QuoteLadder ladderOf(OrderId bidIdBase, OrderId askIdBase, const std::vector<Rung>& rungs,
                            uint64_t account, uint32_t session)
{
  QuoteLadder l;
  l.bidIdBase = bidIdBase;
  l.askIdBase = askIdBase;
  l.symbol = kDeskSymbol;
  l.accountId = account;
  l.session = session;
  l.levels = static_cast<uint8_t>(rungs.size());
  for (size_t i = 0; i < rungs.size(); ++i)
  {
    l.level[i].bidPrice = px(rungs[i].bidPrice);
    l.level[i].bidQty = qty(rungs[i].bidQty);
    l.level[i].askPrice = px(rungs[i].askPrice);
    l.level[i].askQty = qty(rungs[i].askQty);
  }
  return l;
}

inline CancelOrder cancelOf(OrderId id, uint64_t account)
{
  CancelOrder c;
  c.id = id;
  c.symbol = kDeskSymbol;
  c.accountId = account;
  return c;
}

// The quantity is the whole order's, what it has filled included.
inline ModifyOrder amendOf(OrderId id, double price, double quantity, uint64_t account,
                           uint64_t newName = 0)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = kDeskSymbol;
  m.qtyMeans = AmendQty::WholeOrder;
  m.newPrice = px(price);
  m.newQty = qty(quantity);
  m.accountId = account;
  m.newClientOrderId = newName;
  return m;
}

// ---- reports as text --------------------------------------------------------

using Lines = std::vector<std::string>;

inline std::string text(double v)
{
  std::ostringstream s;
  s << v;
  return s.str();
}

inline std::string about(const char* what, OrderId id, uint64_t account)
{
  return std::string(what) + " " + std::to_string(id) + " of " + std::to_string(account);
}

inline std::string accepted(OrderId id, uint64_t account, double leaves, double price,
                            double filled = 0)
{
  return about("accepted", id, account) + ": " + text(leaves) + " at " + text(price) +
         ", filled " + text(filled);
}
inline std::string changed(OrderId id, uint64_t account, double leaves, double price,
                           double filled = 0)
{
  return about("changed", id, account) + ": " + text(leaves) + " at " + text(price) +
         ", filled " + text(filled);
}
inline std::string canceled(OrderId id, uint64_t account, double leaves, double filled = 0,
                            CancelReason why = CancelReason::UserRequested)
{
  return about("canceled", id, account) + ": " + text(leaves) + " left, filled " + text(filled) +
         ", " + toString(why);
}
inline std::string executed(OrderId id, uint64_t account, double last, double leaves,
                            double filled)
{
  return about("executed", id, account) + ": " + text(last) + ", " + text(leaves) +
         " left, filled " + text(filled);
}
inline std::string refused(OrderId id, uint64_t account, RejectReason why)
{
  return about("refused", id, account) + ": " + toString(why);
}
inline std::string notCanceled(OrderId id, uint64_t account, RejectReason why)
{
  return about("not canceled", id, account) + ": " + toString(why);
}
inline std::string held(OrderId maker, OrderId taker, double quantity)
{
  return "held " + text(quantity) + " of " + std::to_string(maker) + " for " +
         std::to_string(taker);
}
inline std::string calledOff(OrderId maker, OrderId taker, double quantity)
{
  return "called off " + text(quantity) + " of " + std::to_string(maker) + " for " +
         std::to_string(taker);
}

// One line for a report about an order, none for anything else (a trade is told
// by the two executions that go with it).
inline std::string lineOf(const OutboundEvent& event)
{
  if (const auto* e = std::get_if<OrderAccepted>(&event))
  {
    return accepted(e->id, e->account, e->leavesQty.toDouble(), e->price.toDouble(),
                    e->cumQty.toDouble());
  }
  if (const auto* e = std::get_if<OrderModified>(&event))
  {
    return changed(e->id, e->account, e->leavesQty.toDouble(), e->price.toDouble(),
                   e->cumQty.toDouble());
  }
  if (const auto* e = std::get_if<OrderCanceled>(&event))
  {
    return canceled(e->id, e->account, e->leavesQty.toDouble(), e->cumQty.toDouble(), e->reason);
  }
  if (const auto* e = std::get_if<OrderExecuted>(&event))
  {
    return executed(e->id, e->account, e->lastQty.toDouble(), e->leavesQty.toDouble(),
                    e->cumQty.toDouble());
  }
  if (const auto* e = std::get_if<OrderRejected>(&event))
  {
    return refused(e->id, e->account, e->reason);
  }
  if (const auto* e = std::get_if<CancelRejected>(&event))
  {
    return notCanceled(e->id, e->account, e->reason);
  }
  if (const auto* e = std::get_if<FillHeld>(&event))
  {
    return held(e->makerId, e->takerId, e->qty.toDouble());
  }
  if (const auto* e = std::get_if<FillRejected>(&event))
  {
    return calledOff(e->makerId, e->takerId, e->qty.toDouble());
  }
  return {};
}

// ---- the desk ---------------------------------------------------------------

template <class Book>
Book deskBook(int32_t maxOrders)
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    // 50.00 to 149.99.
    return LadderBook(LadderBook::Config{.basePriceRaw = px(50).raw(),
                                         .tickRaw = px(0.01).raw(),
                                         .numLevels = 10000,
                                         .maxOrders = maxOrders});
  }
  else
  {
    return Book{};
  }
}

using DeskBooks = ::testing::Types<MatchingBook, LadderBook>;

template <class Book>
class Desk
{
  SymbolConfig config_;
  int32_t maxOrders_;
  Ledger ledger_;
  std::vector<OutboundEvent> events_;  // of the last command

 public:
  using Timed = std::vector<std::pair<int64_t, InboundCommand>>;

  explicit Desk(const SymbolConfig& config = deskConfig(), int32_t maxOrders = 64)
      : Desk(config, maxOrders, Unfunded{})
  {
    for (const uint64_t account : kDeskAccounts)
    {
      send(Deposit{account, kDeskBase, {}, static_cast<int64_t>(amountOf(qty(1000))), kDeskSymbol});
      send(Deposit{account,
                   kDeskQuote,
                   {},
                   static_cast<int64_t>(amountOf(Volume::fromDouble(100000))),
                   kDeskSymbol});
    }
  }
  Desk(const Desk&) = delete;

  MatchingEngine<Book> engine;

  // What the command was answered with.
  Lines send(const InboundCommand& c)
  {
    events_.clear();
    sent_.emplace_back(now_, c);
    engine.submit(c, now_);
    return lines();
  }
  // The same at a time of its own, which goes on from there.
  Lines sendAt(int64_t ns, const InboundCommand& c)
  {
    now_ = ns;
    return send(c);
  }
  // Every command so far, the deposits of the start included.
  const Timed& sent() const { return sent_; }
  Lines admin(AdminAction a) { return send(AdminCmd{kDeskSymbol, a, {}}); }

  // Time passes and nothing else happens.
  Lines wait(int64_t ns)
  {
    now_ += ns;
    return send(TimeTick{kDeskSymbol});
  }

  // Two accounts that take no other part trade a lot of 1 with each other.
  // Nothing may rest between them and `price`.
  void trade(double price)
  {
    send(limitOrder(nextId_, Side::BUY, price, 1, kDeskAccounts[1], 0));
    send(limitOrder(nextId_ + 1, Side::SELL, price, 1, kDeskAccounts[2], 0));
    nextId_ += 2;
  }

  // The maker's answer to the oldest hold.
  Lines decide(bool accept)
  {
    LastLookDecision d;
    d.heldId = UINT64_MAX;
    engine.forEachHold(
        [&](const auto& h)
        {
          if (h.id < d.heldId)
          {
            d.heldId = h.id;
            d.accountId = h.makerAccount;
          }
        });
    d.symbol = kDeskSymbol;
    d.accept = accept;
    return send(d);
  }

  const std::vector<OutboundEvent>& events() const { return events_; }
  Lines lines() const
  {
    Lines out;
    for (const OutboundEvent& e : events_)
    {
      if (std::string s = lineOf(e); !s.empty())
      {
        out.push_back(std::move(s));
      }
    }
    return out;
  }

  // Ids of what rests, waits as a stop or is a leg of a hold, each once.
  std::vector<OrderId> alive() const
  {
    std::vector<OrderId> ids = resting();
    for (const OrderId id : waiting())
    {
      ids.push_back(id);
    }
    engine.forEachHold(
        [&](const auto& h)
        {
          ids.push_back(h.maker);
          ids.push_back(h.taker);
        });
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
  }
  bool isAlive(OrderId id) const
  {
    const std::vector<OrderId> ids = alive();
    return std::binary_search(ids.begin(), ids.end(), id);
  }
  std::vector<OrderId> resting() const
  {
    std::vector<OrderId> ids;
    engine.book().forEachOrder([&](const RestingOrder& o)
                               { ids.push_back(o.id); });
    std::sort(ids.begin(), ids.end());
    return ids;
  }
  std::vector<OrderId> waiting() const
  {
    std::vector<OrderId> ids;
    for (const uint64_t account : kDeskAccounts)
    {
      for (const auto& stop : engine.snapshotAccount(account).pendingStops)
      {
        ids.push_back(stop.id);
      }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
  }
  size_t holds() const
  {
    size_t n = 0;
    engine.forEachHold([&](const auto&)
                       { ++n; });
    return n;
  }
  // Money of the three accounts that stands behind their orders.
  Amount reserved() const
  {
    Amount sum = 0;
    for (const uint64_t account : kDeskAccounts)
    {
      sum += ledger_.reserved(account, kDeskBase) + ledger_.reserved(account, kDeskQuote);
    }
    return sum;
  }

  // ---- restarts ----

  // The bytes of a checkpoint, written by the clone as it is in production.
  std::string snapshotBytes() const
  {
    std::string bytes;
    withSnapshot(
        [&](const std::string& path)
        {
          std::FILE* f = std::fopen(path.c_str(), "rb");
          ASSERT_NE(f, nullptr);
          char buffer[4096];
          for (size_t n = 0; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;)
          {
            bytes.append(buffer, n);
          }
          std::fclose(f);
        });
    return bytes;
  }

  std::unique_ptr<Desk> restored() const
  {
    Timed records;
    withSnapshot([&](const std::string& path)
                 { records = Journal::loadTimed(path); });
    std::unique_ptr<Desk> d = blank();
    bool taken = !records.empty();
    for (const auto& [ts, c] : records)
    {
      // The last one checks the state hash.
      taken = taken && d->engine.applySnapshotRecord(c, ts);
    }
    EXPECT_TRUE(taken) << "the snapshot was refused";
    return d;
  }

  // Everything sent so far goes through the bytes of a journal.
  std::unique_ptr<Desk> replayed() const
  {
    const std::string path = tmpPath("venue_desk", ".journal");
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      for (const auto& [ts, c] : sent_)
      {
        out.append(c, ts);
      }
      out.flush();
    }
    const Timed records = Journal::loadTimed(path);
    std::remove(path.c_str());
    EXPECT_EQ(records.size(), sent_.size());
    std::unique_ptr<Desk> d = blank();
    for (const auto& [ts, c] : records)
    {
      d->engine.submit(c, ts);
      d->sent_.emplace_back(ts, c);
    }
    d->events_.clear();
    return d;
  }

 private:
  struct Unfunded
  {
  };
  Desk(const SymbolConfig& config, int32_t maxOrders, Unfunded)
      : config_(config), maxOrders_(maxOrders), engine(config, [this](const OutboundEvent& e)
                                                       { events_.push_back(e); }, deskBook<Book>(maxOrders))
  {
    engine.setLedger(&ledger_, kDeskVenueAccount);
  }

  std::unique_ptr<Desk> blank() const
  {
    std::unique_ptr<Desk> d(new Desk(config_, maxOrders_, Unfunded{}));
    d->now_ = now_;
    d->nextId_ = nextId_;
    return d;
  }

  template <class Read>
  void withSnapshot(Read&& read) const
  {
    const std::string path = tmpPath("venue_desk", ".snap");
    const auto clone = engine.cloneForSnapshot(deskBook<Book>(maxOrders_));
    EXPECT_EQ(clone.engine->stateHash(), engine.stateHash());
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      clone.engine->writeSnapshot(out);
      out.flush();
    }
    read(path);
    std::remove(path.c_str());
  }

  Timed sent_;
  int64_t now_{1};
  OrderId nextId_{900'000};
};

// The states an instrument can be in with orders in its book. The desk has the
// nervous configuration, its last trade was at 100, and something is for sale.
template <class Book>
struct DeskState
{
  std::string name;
  RejectReason refusal;  // what a new order is answered with
  std::function<void(Desk<Book>&)> enter;
};

template <class Book>
std::vector<DeskState<Book>> deskStates()
{
  using D = Desk<Book>;
  const auto is = [](D& d, TradingStatus status)
  { ASSERT_EQ(d.engine.tradingStatus(), status); };
  return {
      {"trading", RejectReason::None, [is](D& d)
       { is(d, TradingStatus::Trading); }},
      {"halted", RejectReason::Halted, [is](D& d)
       {
         d.admin(AdminAction::Halt);
         is(d, TradingStatus::Halted);
       }},
      {"closed", RejectReason::MarketClosed, [is](D& d)
       {
         d.admin(AdminAction::CloseSession);
         is(d, TradingStatus::Closed);
       }},
      {"closed and halted", RejectReason::MarketClosed, [](D& d)
       {
         d.admin(AdminAction::CloseSession);
         d.admin(AdminAction::Halt);
       }},
      {"in an auction with the book crossed", RejectReason::None, [is](D& d)
       {
         d.admin(AdminAction::BeginPreOpen);
         d.send(limitOrder(800'000, Side::BUY, 104, 5, kDeskAccounts[2], 0));
         is(d, TradingStatus::AuctionPreOpen);
       }},
      {"in a volatility pause", RejectReason::Halted, [is](D& d)
       {
         d.send(limitOrder(800'001, Side::BUY, 120, 1, kDeskAccounts[2], 0));
         is(d, TradingStatus::LuldPause);
       }},
  };
}

}  // namespace lrvx::venue::test

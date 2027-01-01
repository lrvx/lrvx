/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A small spot venue for the tests of last-look holds, pegged orders and
 * snapshots: the engine with its ledger, commands one tick of time apart, and
 * the events of each command on their own. Twins is a venue together with the
 * venue loaded from its snapshot; every command goes to both, and both must do
 * the same. RandomRun is a stream of random commands.
 */
#pragma once

#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matcher.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include "tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace lrvx::venue::test
{

inline constexpr SymbolId kSymbol = 1;
inline constexpr AssetId kQuote = 1;
inline constexpr AssetId kBase = 2;
inline constexpr uint64_t kVenueAccount = 900;
inline constexpr uint64_t kTraders = 6;  // accounts 1..kTraders have money
inline constexpr int64_t kHoldWindow = 1000;

using Events = std::vector<OutboundEvent>;
using lrvx::venue::detail::opposite;

inline Price px(double v) { return Price::fromDouble(v); }
inline Quantity qty(double v) { return Quantity::fromDouble(v); }
inline Amount money(double v) { return amountOf(Volume::fromDouble(v)); }

// ---- commands --------------------------------------------------------------

inline NewOrder limitOrder(OrderId id, uint64_t account, Side side, double price, double quantity)
{
  NewOrder o;
  o.id = id;
  o.symbol = kSymbol;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(quantity);
  o.accountId = account;
  return o;
}

inline NewOrder lastLookOrder(OrderId id, uint64_t account, Side side, double price, double quantity)
{
  NewOrder o = limitOrder(id, account, side, price, quantity);
  o.lastLook = true;
  return o;
}

inline NewOrder iocOrder(OrderId id, uint64_t account, Side side, double price, double quantity)
{
  NewOrder o = limitOrder(id, account, side, price, quantity);
  o.tif = TimeInForce::IOC;
  return o;
}

inline NewOrder peggedOrder(OrderId id, uint64_t account, Side side, PegRef ref, double offset,
                            double quantity)
{
  NewOrder o = limitOrder(id, account, side, 0, quantity);
  o.peg = ref;
  o.pegOffsetRaw = px(offset).raw();
  return o;
}

inline InboundCommand cancelOf(OrderId id, uint64_t account)
{
  return CancelOrder{id, kSymbol, {}, account};
}

inline InboundCommand amendOf(OrderId id, uint64_t account, double price, double quantity)
{
  return ModifyOrder{id, kSymbol, {}, px(price), qty(quantity), account};
}

inline InboundCommand massCancelOf(uint64_t account) { return MassCancel{account, kSymbol, {}}; }

inline InboundCommand answerOf(uint64_t heldId, bool accept, uint64_t account)
{
  return LastLookDecision{heldId, kSymbol, accept, {}, account};
}

inline InboundCommand adminOf(AdminAction action) { return AdminCmd{kSymbol, action, {}}; }

inline InboundCommand clockTick() { return TimeTick{kSymbol}; }

// ---- events ----------------------------------------------------------------

template <class E>
std::vector<E> all(const Events& events)
{
  std::vector<E> out;
  for (const OutboundEvent& e : events)
  {
    if (const E* x = std::get_if<E>(&e))
    {
      out.push_back(*x);
    }
  }
  return out;
}

template <class E>
std::vector<E> of(const Events& events, OrderId id)
{
  std::vector<E> out = all<E>(events);
  std::erase_if(out, [id](const E& e)
                { return e.id != id; });
  return out;
}

// Whether the event says anything about this order.
inline bool names(const OutboundEvent& event, OrderId id)
{
  return std::visit(
      [id](const auto& e)
      {
        if constexpr (requires { e.makerId; e.takerId; })
        {
          return e.makerId == id || e.takerId == id;
        }
        else if constexpr (requires { e.id; })
        {
          return e.id == id;
        }
        else
        {
          return false;
        }
      },
      event);
}

inline Events about(const Events& events, OrderId id)
{
  Events out;
  std::copy_if(events.begin(), events.end(), std::back_inserter(out),
               [id](const OutboundEvent& e)
               { return names(e, id); });
  return out;
}

inline bool canceledFor(const Events& events, OrderId id, CancelReason reason)
{
  const auto cancels = of<OrderCanceled>(events, id);
  return cancels.size() == 1 && cancels.front().reason == reason;
}

inline uint64_t digestOf(const OutboundEvent& e) { return hashEvent(0, e); }

inline std::string describe(const OutboundEvent& event)
{
  std::ostringstream s;
  if (const auto* e = std::get_if<OrderAccepted>(&event))
  {
    s << "accepted " << e->id << " leaves " << e->leavesQty.toDouble() << " at "
      << e->price.toDouble();
  }
  else if (const auto* e = std::get_if<OrderRejected>(&event))
  {
    s << "rejected " << e->id << ' ' << toString(e->reason) << " account " << e->account;
  }
  else if (const auto* e = std::get_if<CancelRejected>(&event))
  {
    s << "cancel rejected " << e->id << ' ' << toString(e->reason) << " account " << e->account;
  }
  else if (const auto* e = std::get_if<Trade>(&event))
  {
    s << "trade " << e->tradeId << ": maker " << e->makerId << " taker " << e->takerId << ' '
      << e->quantity.toDouble() << " at " << e->price.toDouble();
  }
  else if (const auto* e = std::get_if<OrderExecuted>(&event))
  {
    s << "executed " << e->id << ' ' << e->lastQty.toDouble() << " leaves "
      << e->leavesQty.toDouble() << " cumulative " << e->cumQty.toDouble();
  }
  else if (const auto* e = std::get_if<OrderCanceled>(&event))
  {
    s << "canceled " << e->id << ' ' << toString(e->reason) << " leaves "
      << e->leavesQty.toDouble() << " account " << e->account;
  }
  else if (const auto* e = std::get_if<OrderModified>(&event))
  {
    s << "modified " << e->id << " leaves " << e->leavesQty.toDouble() << " at "
      << e->price.toDouble();
  }
  else if (const auto* e = std::get_if<FillHeld>(&event))
  {
    s << "held " << e->heldId << ": maker " << e->makerId << " taker " << e->takerId << ' '
      << e->qty.toDouble() << " at " << e->price.toDouble();
  }
  else if (const auto* e = std::get_if<FillRejected>(&event))
  {
    s << "refused " << e->heldId << ": maker " << e->makerId << " taker " << e->takerId << ' '
      << e->qty.toDouble();
  }
  else
  {
    s << "event of type " << event.index();
  }
  return s.str();
}

inline std::string describe(const Events& events)
{
  std::string s;
  for (const OutboundEvent& e : events)
  {
    s += "    " + describe(e) + "\n";
  }
  return s.empty() ? "    nothing\n" : s;
}

inline std::string describe(const InboundCommand& command)
{
  std::ostringstream s;
  if (const auto* o = std::get_if<NewOrder>(&command))
  {
    s << "new order " << o->id << " account " << o->accountId
      << (o->side == Side::BUY ? " buy " : " sell ") << o->quantity.toDouble() << " at "
      << o->price.toDouble() << " type " << static_cast<int>(o->type) << " tif "
      << static_cast<int>(o->tif) << " stp " << static_cast<int>(o->stp) << " group "
      << o->ocoGroup << " due " << o->expiryNs.raw() << " peg " << static_cast<int>(o->peg)
      << (o->lastLook ? " last look" : "");
  }
  else if (const auto* c = std::get_if<CancelOrder>(&command))
  {
    s << "cancel " << c->id << " account " << c->accountId;
  }
  else if (const auto* m = std::get_if<ModifyOrder>(&command))
  {
    s << "amend " << m->id << " account " << m->accountId << " to " << m->newQty.toDouble()
      << " at " << m->newPrice.toDouble();
  }
  else if (const auto* m = std::get_if<MassCancel>(&command))
  {
    s << "mass cancel account " << m->accountId;
  }
  else if (const auto* d = std::get_if<LastLookDecision>(&command))
  {
    s << (d->accept ? "accept " : "refuse ") << d->heldId << " account " << d->accountId;
  }
  else if (const auto* a = std::get_if<AdminCmd>(&command))
  {
    s << "admin action " << static_cast<int>(a->action);
  }
  else
  {
    s << "command of type " << command.index();
  }
  return s.str();
}

// Empty when the two lists are the same, event by event and field by field.
inline std::string differenceOf(const Events& expected, const Events& actual)
{
  if (std::equal(expected.begin(), expected.end(), actual.begin(), actual.end(),
                 [](const OutboundEvent& a, const OutboundEvent& b)
                 { return digestOf(a) == digestOf(b); }))
  {
    return {};
  }
  return "  expected events:\n" + describe(expected) + "  actual events:\n" + describe(actual);
}

// ---- the venue ---------------------------------------------------------------

// The band is narrow so that a ladder over all of it stays small.
inline SymbolConfig deskConfig()
{
  SymbolConfig c;
  c.id = kSymbol;
  c.tickSize = px(0.01);
  c.minPrice = px(90);
  c.maxPrice = px(110);
  c.baseAsset = kBase;
  c.quoteAsset = kQuote;
  c.lastLookWindowNs = DurationNs{kHoldWindow};
  return c;
}

template <class Book>
Book emptyBook();
template <>
inline MatchingBook emptyBook<MatchingBook>()
{
  return MatchingBook{};
}
template <>
inline LadderBook emptyBook<LadderBook>()
{
  return LadderBook{LadderBook::Config{px(90).raw(), px(0.01).raw(), 2001, 512}};
}

using BalanceRow = std::tuple<uint64_t, AssetId, Amount, Amount>;

template <class Book>
class Desk
{
 public:
  explicit Desk(const SymbolConfig& config = deskConfig(), bool funded = true)
      : engine(config, [this](const OutboundEvent& e)
               { events_.push_back(e); }, emptyBook<Book>())
  {
    if (funded)
    {
      for (uint64_t account = 1; account <= kTraders; ++account)
      {
        ledger.deposit(account, kBase, money(1e6));
        ledger.deposit(account, kQuote, money(1e8));
      }
    }
    engine.setLedger(&ledger, kVenueAccount);
  }

  Desk(const Desk&) = delete;
  Desk& operator=(const Desk&) = delete;

  Events send(const InboundCommand& command) { return sendAt(now + 1, command); }

  Events sendAt(int64_t ts, const InboundCommand& command)
  {
    now = ts;
    events_.clear();
    engine.submit(command, ts);
    return std::exchange(events_, {});
  }

  const RestingOrder* find(OrderId id) const { return engine.book().find(id); }
  bool rests(OrderId id) const { return find(id) != nullptr; }

  std::vector<engine::Held> holdsOf(OrderId id) const
  {
    std::vector<engine::Held> out;
    engine.forEachHold(
        [&](const engine::Held& h)
        {
          if (h.maker == id || h.taker == id)
          {
            out.push_back(h);
          }
        });
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b)
              { return a.id < b.id; });
    return out;
  }

  Quantity heldQtyOf(OrderId id) const
  {
    Quantity sum{};
    for (const engine::Held& h : holdsOf(id))
    {
      sum += h.qty;
    }
    return sum;
  }

  bool heldWhole(OrderId id) const { return !rests(id) && !holdsOf(id).empty(); }

  // The orders resting on one side in the order they would be filled.
  std::vector<OrderId> queue(Side side) const
  {
    std::vector<OrderId> ids;
    engine.book().forEachOrder(
        [&](const RestingOrder& o)
        {
          if (o.side == side)
          {
            ids.push_back(o.id);
          }
        });
    return ids;
  }

  std::vector<BalanceRow> balances() const
  {
    std::vector<BalanceRow> rows;
    ledger.forEachBalanceSplit(
        [&](uint64_t account, AssetId asset, Amount available, Amount reserved)
        {
          if (available != 0 || reserved != 0)
          {
            rows.emplace_back(account, asset, available, reserved);
          }
        });
    std::sort(rows.begin(), rows.end());
    return rows;
  }

  Amount reservedInAll(AssetId asset) const
  {
    Amount sum = 0;
    ledger.forEachBalanceSplit(
        [&](uint64_t, AssetId a, Amount, Amount reserved)
        { sum += a == asset ? reserved : Amount{0}; });
    return sum;
  }

  Amount totalOf(AssetId asset) const
  {
    Amount sum = 0;
    ledger.forEachBalanceSplit(
        [&](uint64_t, AssetId a, Amount available, Amount reserved)
        { sum += a == asset ? available + reserved : Amount{0}; });
    return sum;
  }

  // Declared before the engine, which keeps a pointer to it.
  Ledger ledger;

 private:
  Events events_;

 public:
  MatchingEngine<Book> engine;
  int64_t now{0};
};

// ---- snapshots -----------------------------------------------------------------

using Records = std::vector<std::pair<int64_t, InboundCommand>>;

struct Snapshot
{
  std::string bytes;
  Records records;
};

template <class Book>
Snapshot snapshotOf(const MatchingEngine<Book>& engine)
{
  const std::string path = tmpPath("desk_snapshot", ".jnl");
  Snapshot s;
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    engine.writeSnapshot(out);
    out.flush();
  }
  {
    std::ifstream in(path, std::ios::binary);
    s.bytes.assign(std::istreambuf_iterator<char>(in), {});
  }
  s.records = Journal::loadTimed(path);
  std::remove(path.c_str());
  return s;
}

// A new venue with the snapshot's records applied, and the first record it
// refused, if any.
template <class Book>
struct Loaded
{
  std::unique_ptr<Desk<Book>> desk;
  std::optional<size_t> refused;
};

template <class Book>
Loaded<Book> load(const Records& records, const SymbolConfig& config = deskConfig())
{
  Loaded<Book> out{std::make_unique<Desk<Book>>(config, false), std::nullopt};
  for (size_t i = 0; i < records.size() && !out.refused; ++i)
  {
    if (!out.desk->engine.applySnapshotRecord(records[i].second, records[i].first))
    {
      out.refused = i;
    }
  }
  return out;
}

template <class Book>
class Twins
{
 public:
  explicit Twins(const SymbolConfig& config = deskConfig()) : live(config), config_(config) {}

  // Loads the second venue from a snapshot of the first.
  ::testing::AssertionResult split()
  {
    const Snapshot s = snapshotOf(live.engine);
    Loaded<Book> l = load<Book>(s.records, config_);
    if (l.refused)
    {
      return ::testing::AssertionFailure()
             << "record " << *l.refused << " of " << s.records.size()
             << " was refused, its type is " << s.records[*l.refused].second.index();
    }
    loaded = std::move(l.desk);
    loaded->now = live.now;
    if (loaded->engine.stateHash() != live.engine.stateHash())
    {
      return ::testing::AssertionFailure() << "the state hash is not the same after the load";
    }
    if (loaded->balances() != live.balances())
    {
      return ::testing::AssertionFailure() << "the balances are not the same after the load";
    }
    return ::testing::AssertionSuccess();
  }

  Events send(const InboundCommand& command) { return sendAt(live.now + 1, command); }

  Events sendAt(int64_t ts, const InboundCommand& command)
  {
    const Events expected = live.sendAt(ts, command);
    if (loaded)
    {
      const std::string about = "after the load, " + describe(command);
      const Events actual = loaded->sendAt(ts, command);
      EXPECT_EQ(differenceOf(expected, actual), "") << about;
      EXPECT_EQ(live.engine.stateHash(), loaded->engine.stateHash()) << about;
      EXPECT_EQ(live.balances(), loaded->balances()) << about;
      EXPECT_EQ(live.engine.openHolds(), loaded->engine.openHolds()) << about;
    }
    return expected;
  }

  Desk<Book> live;
  std::unique_ptr<Desk<Book>> loaded;

 private:
  SymbolConfig config_;
};

// ---- random commands -----------------------------------------------------------

inline constexpr STPMode kStpModes[] = {STPMode::CancelNewest, STPMode::CancelOldest,
                                        STPMode::CancelBoth, STPMode::Decrement};

// A stream of random commands around 100: orders of every kind the holds meet,
// amends, cancels, answers to the open holds, auctions and jumps of the clock.
struct RandomRun
{
  static constexpr int kCommands = 130;
  static constexpr int64_t kWindow = 40;

  std::mt19937_64 rng;
  std::map<OrderId, NewOrder> orders;  // as they were sent
  std::set<OrderId> amended;
  OrderId nextId{100};
  bool auction{false};
  int pegPercent{12};

  explicit RandomRun(uint64_t seed) : rng(seed) {}

  static SymbolConfig config(uint64_t seed)
  {
    SymbolConfig c = deskConfig();
    c.lastLookWindowNs = DurationNs{kWindow};
    c.lastLookAcceptOnTimeout = seed % 4 == 0;
    return c;
  }

  int pick(int n) { return static_cast<int>(rng() % static_cast<uint64_t>(n)); }
  bool chance(int percent) { return pick(100) < percent; }
  double price() { return 100 + (pick(13) - 6) * 0.01; }

  // Every draw has a statement of its own, here and in every random test: the
  // arguments of one call are evaluated in an order the compiler chooses, and a
  // seed has to give the same commands everywhere.

  // An old id is not given to a new order: what is left of an order that has
  // ended is not what these tests are about.
  NewOrder order(int64_t now)
  {
    const auto account = 1 + static_cast<uint64_t>(pick(5));
    const Side side = pick(2) == 0 ? Side::BUY : Side::SELL;
    const double at = price();
    const double size = 1 + pick(4);
    NewOrder o = limitOrder(nextId++, account, side, at, size);
    o.lastLook = chance(45);
    o.clientOrderId = chance(30) ? o.id : 0;
    const int tif = pick(100);
    if (tif < 35)
    {
      o.tif = TimeInForce::GTD;
      o.expiryNs = SeqNanos::fromRaw(now + 5 + pick(120));
    }
    else if (tif < 45)
    {
      o.tif = tif < 42 ? TimeInForce::IOC : TimeInForce::FOK;
    }
    o.ocoGroup = chance(35) ? 1 + static_cast<uint64_t>(pick(2)) : 0;
    o.stp = chance(35) ? kStpModes[pick(4)] : STPMode::None;
    if (tif < 35 || tif >= 45)
    {
      if (chance(pegPercent))
      {
        o.peg = static_cast<PegRef>(1 + pick(3));
        o.pegOffsetRaw = (pick(5) - 2) * px(0.01).raw();
      }
      else if (chance(12))
      {
        o.visibleQuantity = qty(1);
      }
    }
    return o;
  }

  OrderId recentOrder()
  {
    const OrderId back = static_cast<OrderId>(pick(25));
    return nextId - 1 > 100 + back ? nextId - 1 - back : 100;
  }

  uint64_t actorFor(OrderId id)
  {
    const uint64_t owner = orders.contains(id) ? orders.at(id).accountId : 1;
    return chance(90) ? owner : 1 + static_cast<uint64_t>(pick(5));
  }

  template <class Book>
  InboundCommand next(const Desk<Book>& desk)
  {
    const int what = pick(100);
    if (what < 22 && desk.engine.openHolds() > 0)
    {
      std::vector<std::pair<uint64_t, uint64_t>> holds;
      desk.engine.forEachHold([&](const engine::Held& h)
                              { holds.emplace_back(h.id, h.makerAccount); });
      std::sort(holds.begin(), holds.end());
      const auto [id, maker] = holds[static_cast<size_t>(pick(static_cast<int>(holds.size())))];
      const bool accept = chance(55);
      return answerOf(id, accept, chance(95) ? maker : maker + 1);
    }
    if (what < 40)
    {
      const OrderId id = recentOrder();
      const uint64_t actor = actorFor(id);
      const double at = chance(80) ? price() : 0;
      const double size = 1 + pick(4);
      return amendOf(id, actor, at, size);
    }
    if (what < 47)
    {
      const OrderId id = recentOrder();
      return cancelOf(id, actorFor(id));
    }
    if (what < 49)
    {
      return massCancelOf(1 + static_cast<uint64_t>(pick(5)));
    }
    if (what < 56)
    {
      return clockTick();
    }
    if (what < 58 || (auction && what < 66))
    {
      auction = !auction;
      return adminOf(auction ? AdminAction::BeginPreOpen : AdminAction::OpenContinuous);
    }
    const NewOrder o = order(desk.now);
    orders[o.id] = o;
    return o;
  }

  int64_t step() { return chance(4) ? 20 + pick(60) : 1 + pick(3); }
};

}  // namespace lrvx::venue::test

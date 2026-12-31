/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Random order flow, held to what every order's owner and every reader of the
// public book can add up for themselves:
//   - a report's running total is the sum of the order's trades, and what it
//     says is left is the rest of the order (support/order_totals.h);
//   - an order that is not resting, held or parked has had its last report,
//     and one that has had it is none of those;
//   - the public book, built from the reports alone, is the engine's book;
//   - outside an auction, and without last look, the book is not crossed;
//   - an order is canceled for a position limit only if its account has one, and
//     for not reducing only if it is reduce-only (not asked of a fill-or-kill
//     sweep, whose plan can shut out an order that has neither);
//   - the ladder book does all of this event for event like the reference one.
//
// The profiles are the ways a sweep can stop short or an order can leave the
// book without trading: self-trade prevention, position limits, one-cancels-
// other, last look, auctions, under both matching policies.
//
// Depth defaults to a CI-friendly size; LRVX_FUZZ_OPS sets it per profile.

#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"
#include "support/counterexample.h"
#include "support/order_totals.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using lrvx::venue::test::OrderTotals;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId QUOTE = 1;
constexpr uint64_t HOUSE = 999;
constexpr uint64_t ACCOUNTS = 6;
constexpr int64_t STEP_NS = 1000;

// Under Profile::limits every other account has a position limit.
bool capped(uint64_t account) { return account % 2 == 1; }

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

struct Profile
{
  std::string name;
  MatchPolicy policy{MatchPolicy::PriceTimeFifo};
  bool lastLook{false};
  bool limits{false};
  bool auctions{false};
  bool decrements{false};
};

SymbolConfig configOf(const Profile& p)
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(50);
  c.maxPrice = px(150);
  c.quoteAsset = QUOTE;
  if (p.lastLook)
  {
    c.lastLookWindowNs = DurationNs{40 * STEP_NS};
  }
  if (p.limits)
  {
    c.linearPerp = true;
    c.initialMarginBps = 1000;
  }
  return c;
}

template <class Book>
Book makeBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    return LadderBook{LadderBook::Config{0, px(0.01).raw(), 16000, 1 << 12}};
  }
  else
  {
    return Book{};
  }
}

// One engine, everything its events say, and the comparison of the two.
template <class Book>
struct Desk
{
  explicit Desk(const Profile& p)
      : profile(p),
        totals(p.decrements),
        md([](const MdMessage&) {}, px(0.01), SYM),
        eng(
            configOf(p), [this](const OutboundEvent& e)
            { on(e); },
            makeBook<Book>(), p.policy)
  {
    if (p.limits)
    {
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        ledger.deposit(a, QUOTE, amountOf(Volume::fromDouble(1e7)));
      }
      eng.setLedger(&ledger, HOUSE);
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        if (!capped(a))
        {
          continue;
        }
        SetAccountRiskLimits cap;
        cap.symbol = SYM;
        cap.account = a;
        cap.fields = AccountRiskMaxPosition;
        cap.maxPositionQty = qty(static_cast<double>(6 + 4 * a));
        eng.submit(InboundCommand{cap}, 0);
      }
    }
  }

  void on(const OutboundEvent& e)
  {
    hash = hashEvent(hash, e);
    totals.on(e);
    md.onEvent(e, 0);
    if (const auto* h = std::get_if<FillHeld>(&e))
    {
      holds.emplace_back(h->heldId, h->makerAccount);
    }
    if (const auto* c = std::get_if<OrderCanceled>(&e); c != nullptr && !fillOrKill)
    {
      if ((c->reason == CancelReason::PositionLimitExceeded && !capped(c->account)) ||
          (c->reason == CancelReason::ReduceOnlyNotReducing && !reduceOnly.contains(c->id)))
      {
        totals.fail(c->id, "canceled for a limit it does not have");
      }
    }
    trades += std::holds_alternative<Trade>(e) ? 1 : 0;
  }

  void submit(const InboundCommand& cmd, int64_t ts)
  {
    fillOrKill = false;
    if (const auto* o = std::get_if<NewOrder>(&cmd))
    {
      fillOrKill = o->tif == TimeInForce::FOK;
      totals.submitted(*o);
      ids.insert(o->id);
      if (o->reduceOnly)
      {
        reduceOnly.insert(o->id);
      }
    }
    if (const auto* d = std::get_if<LastLookDecision>(&cmd))
    {
      totals.answering(d->heldId);
    }
    if (const auto* a = std::get_if<AdminCmd>(&cmd))
    {
      auction = a->action == AdminAction::BeginPreOpen;
    }
    eng.submit(cmd, ts);
    totals.done();
    reconcile();
  }

  // The engine's own view of the orders and of the book against the reports'.
  void reconcile()
  {
    std::set<OrderId> live;
    size_t resting = 0;
    for (uint64_t a = 1; a <= ACCOUNTS; ++a)
    {
      const auto snap = eng.snapshotAccount(a);
      for (const auto& o : snap.openOrders)
      {
        live.insert(o.id);
        const auto& t = totals.orders().at(o.id);
        if (t.account != a || o.cumQty != t.traded || o.leaves + t.traded > t.size ||
            (!profile.decrements && t.exact && o.leaves + t.traded != t.size))
        {
          totals.fail(o.id, "the account snapshot disagrees with the reports");
        }
        if (eng.book().find(o.id) != nullptr)
        {
          ++resting;
        }
        else if (t.held.isZero() || o.leaves != t.held)
        {
          totals.fail(o.id, "an open order is neither in the book nor held whole");
        }
      }
      for (const auto& s : snap.pendingStops)
      {
        live.insert(s.id);
      }
    }
    size_t inBook = 0;
    shown.clear();
    eng.book().forEachOrder(
        [&](const RestingOrder& o)
        {
          ++inBook;
          shown[{o.side, o.price}] += o.leaves;
        });
    if (inBook != resting)
    {
      totals.fail(0, "an order rests that no account owns");
    }
    for (auto it = ids.begin(); it != ids.end();)
    {
      const auto& t = totals.orders().at(*it);
      const bool alive = live.contains(*it) || !t.held.isZero();
      if (alive == t.finished)
      {
        totals.fail(*it, alive ? "alive after its last report" : "gone without a last report");
      }
      it = alive ? std::next(it) : ids.erase(it);
    }
    for (const auto& [level, size] : shown)
    {
      const auto& [side, price] = level;
      if ((side == Side::BUY ? md.book().bidAtPrice(price) : md.book().askAtPrice(price)) != size)
      {
        totals.fail(0, "the public book shows another size at " + std::to_string(price.toDouble()));
      }
    }
    const auto bid = eng.book().bestBid();
    const auto ask = eng.book().bestAsk();
    if (md.book().bestBid() != bid || md.book().bestAsk() != ask)
    {
      totals.fail(0, "the public book has another touch");
    }
    if (!auction && !profile.lastLook && bid && ask && !(*bid < *ask))
    {
      totals.fail(0, "the book is crossed");
    }
  }

  Profile profile;
  OrderTotals totals;
  MarketDataPublisher<> md;
  Ledger ledger;
  uint64_t hash{0};
  uint64_t trades{0};
  bool auction{false};
  bool fillOrKill{false};
  std::vector<std::pair<uint64_t, uint64_t>> holds;  // id, maker account
  std::set<OrderId> ids;                             // not yet seen dead
  std::set<OrderId> reduceOnly;
  std::map<std::pair<Side, Price>, Quantity> shown;  // displayed size of every level
  MatchingEngine<Book> eng;
};

struct Pair
{
  explicit Pair(const Profile& p)
      : reference(std::make_unique<Desk<MatchingBook>>(p)),
        ladder(std::make_unique<Desk<LadderBook>>(p))
  {
  }

  // The first thing that went wrong; empty while nothing has.
  std::string submit(const InboundCommand& cmd)
  {
    now += STEP_NS;
    reference->submit(cmd, now);
    ladder->submit(cmd, now);
    if (!reference->totals.failure().empty())
    {
      return reference->totals.failure();
    }
    if (reference->hash != ladder->hash)
    {
      return "the ladder book answered differently";
    }
    return ladder->totals.failure();
  }

  std::unique_ptr<Desk<MatchingBook>> reference;
  std::unique_ptr<Desk<LadderBook>> ladder;
  int64_t now{0};
};

class Flow
{
 public:
  Flow(const Profile& p, uint64_t seed) : profile_(p), rng_(seed) {}

  InboundCommand next(const Pair& venue)
  {
    const int kind = pick(0, 99);
    const auto& holds = venue.reference->holds;
    if (profile_.lastLook && !holds.empty() && kind < 25)
    {
      // Mostly a recent hold: old ones have been answered or timed out.
      const size_t back = static_cast<size_t>(pick(1, 8));
      const auto& [id, maker] = holds[holds.size() - std::min(back, holds.size())];
      return LastLookDecision{id, SYM, pick(0, 2) != 0, {}, maker};
    }
    if (kind < 40 && lastId_ > 0)
    {
      const OrderId id = lastId_ - static_cast<OrderId>(pick(0, 39)) % lastId_;
      CancelOrder c;
      c.id = id;
      c.symbol = SYM;
      c.accountId = venue.reference->totals.orders().at(id).account;
      return c;
    }
    if (profile_.auctions && kind < 44)
    {
      return AdminCmd{SYM,
                      venue.reference->auction ? AdminAction::OpenContinuous
                                               : AdminAction::BeginPreOpen,
                      {}};
    }
    if (kind < 45)
    {
      TimeTick t;
      t.symbol = SYM;
      return t;
    }
    return order(venue.now);
  }

 private:
  int pick(int lo, int hi)
  {
    return lo + static_cast<int>(rng_() % static_cast<unsigned>(hi - lo + 1));
  }

  NewOrder order(int64_t now)
  {
    NewOrder o;
    o.id = ++lastId_;
    o.symbol = SYM;
    o.side = pick(0, 1) == 0 ? Side::BUY : Side::SELL;
    o.type = OrderType::LIMIT;
    o.price = px(100 + 0.01 * pick(-6, 6));
    o.quantity = qty(pick(1, 9));
    o.accountId = static_cast<uint64_t>(pick(1, static_cast<int>(ACCOUNTS)));
    o.clientOrderId = 1'000'000 + o.id;
    o.stp = static_cast<STPMode>(pick(0, profile_.decrements ? 4 : 3));
    switch (pick(0, 13))
    {
      case 0:
        o.tif = TimeInForce::IOC;
        break;
      case 1:
        o.tif = TimeInForce::FOK;
        break;
      case 2:
        o.type = OrderType::MARKET;
        o.tif = TimeInForce::IOC;
        break;
      case 3:
        o.tif = TimeInForce::GTD;
        o.expiryNs = SeqNanos::fromRaw(now + STEP_NS * pick(2, 60));
        break;
      case 4:
        o.postOnly = true;
        break;
      case 5:
      case 6:
        o.quantity = qty(pick(6, 20));
        o.visibleQuantity = qty(pick(1, 3));
        break;
      case 7:
      case 8:
        o.ocoGroup = static_cast<uint64_t>(pick(1, 3));  // the same numbers on every account
        break;
      case 9:
        o.type = OrderType::STOP_LIMIT;
        o.triggerPrice = px(100 + 0.01 * pick(-8, 8));
        o.ocoGroup = static_cast<uint64_t>(pick(0, 3));
        break;
      default:
        break;
    }
    const bool rests = o.type == OrderType::LIMIT && o.tif == TimeInForce::GTC;
    o.lastLook = profile_.lastLook && rests && !o.postOnly && pick(0, 1) == 0;
    o.reduceOnly = profile_.limits && pick(0, 5) == 0;
    return o;
  }

  Profile profile_;
  std::mt19937_64 rng_;
  OrderId lastId_{0};
};

std::vector<Profile> profiles()
{
  std::vector<Profile> out;
  for (const MatchPolicy policy : {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata})
  {
    const std::string base = policy == MatchPolicy::ProRata ? "ProRata" : "Fifo";
    for (const bool auctions : {false, true})
    {
      for (const bool lastLook : {false, true})
      {
        for (const bool limits : {false, true})
        {
          Profile p{base, policy, lastLook, limits, auctions, false};
          p.name += lastLook ? "LastLook" : "";
          p.name += limits ? "Limits" : "";
          p.name += auctions ? "Auctions" : "";
          out.push_back(p);
          p.name += "Decrement";
          p.decrements = true;
          out.push_back(p);
        }
      }
    }
  }
  return out;
}

class OrderTotalsFuzz : public ::testing::TestWithParam<Profile>
{
};

}  // namespace

TEST_P(OrderTotalsFuzz, EveryReportAddsUp)
{
  const Profile profile = GetParam();
  const char* env = std::getenv("LRVX_FUZZ_OPS");
  const uint64_t ops = env != nullptr ? std::strtoull(env, nullptr, 10) : 4000;

  Pair venue(profile);
  Flow flow(profile, 20261231);
  std::vector<InboundCommand> stream;
  std::string failure;
  for (uint64_t i = 0; i < ops && failure.empty(); ++i)
  {
    stream.push_back(flow.next(venue));
    failure = venue.submit(stream.back());
  }
  if (!failure.empty())
  {
    const auto report = fuzz::shrinkCounterexample(
        stream,
        [&](const std::vector<InboundCommand>& cmds)
        {
          Pair again(profile);
          for (const InboundCommand& c : cmds)
          {
            if (const auto* x = std::get_if<CancelOrder>(&c);
                x != nullptr && !again.reference->totals.orders().contains(x->id))
            {
              continue;
            }
            if (!again.submit(c).empty())
            {
              return true;
            }
          }
          return false;
        });
    fuzz::printCounterexample(report);
  }
  EXPECT_EQ(failure, "") << "at command " << stream.size();
  EXPECT_GT(venue.reference->trades, ops / 20) << "the flow hardly trades";
}

INSTANTIATE_TEST_SUITE_P(Profiles, OrderTotalsFuzz, ::testing::ValuesIn(profiles()),
                         [](const auto& p)
                         { return p.param.name; });

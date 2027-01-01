/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * ForceClosePosition with a quantity, through the engine's command.
 *
 * Every case starts from the same uneven position: 1 at 100 and 2 at 101, so
 * the entry (100.66666666) and the margin of a third (30.2 / 3) both have to
 * be rounded, and a wrong rounding is visible in the balances.
 */
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <limits>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using lrvx::venue::test::tmpPath;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr uint64_t HOLDER = 1;
constexpr uint64_t OTHER = 2;
constexpr uint64_t STRANGER = 3;
constexpr OrderId RESTING = 50;

constexpr int64_t ONE = Quantity::Scale;
constexpr int64_t ENTRY = 10'066'666'666;  // (1 x 100 + 2 x 101) / 3
constexpr int64_t kMax = (std::numeric_limits<int64_t>::max)();
constexpr int64_t kMin = (std::numeric_limits<int64_t>::min)();

using Engine = MatchingEngine<MatchingBook>;
using TimedCommands = std::vector<std::pair<int64_t, InboundCommand>>;

Price px(double v) { return Price::fromDouble(v); }
int64_t i64(Amount a) { return static_cast<int64_t>(a); }
int64_t money(double v) { return Volume::fromDouble(v).raw(); }
Side opposite(Side s) { return s == Side::BUY ? Side::SELL : Side::BUY; }
int64_t signOf(Side s) { return s == Side::BUY ? 1 : -1; }
const char* nameOf(Side s) { return s == Side::BUY ? "long" : "short"; }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(1.0);
  c.maxPrice = px(1000.0);
  c.quoteAsset = QUOTE;
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  return c;
}

InboundCommand limit(OrderId id, Side s, double p, int64_t qtyRaw, uint64_t acct)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = Quantity::fromRaw(qtyRaw);
  o.accountId = acct;
  return InboundCommand{o};
}

InboundCommand mark(double p) { return InboundCommand{SetMark{SYM, {}, px(p)}}; }

InboundCommand forceClose(uint64_t acct, int64_t qtyRaw)
{
  return InboundCommand{ForceClosePosition{acct, SYM, {}, qtyRaw}};
}

InboundCommand deposit(uint64_t acct, int64_t raw)
{
  return InboundCommand{Deposit{acct, QUOTE, {}, raw, SYM}};
}

struct Funds
{
  int64_t available{0};
  int64_t reserved{0};
  bool operator==(const Funds&) const = default;
};

std::ostream& operator<<(std::ostream& os, const Funds& f)
{
  return os << "{available " << f.available << ", reserved " << f.reserved << "}";
}

// An engine with its ledger that keeps what it was sent and what it answered.
struct Desk
{
  Ledger led;
  std::vector<OutboundEvent> ev;
  TimedCommands sent;
  int64_t ts{0};
  int64_t deposited{0};
  Engine eng;

  explicit Desk(const SymbolConfig& c = cfg())
      : eng(c, [this](const OutboundEvent& e)
            { ev.push_back(e); })
  {
    eng.setLedger(&led, VENUE_ACCT);
  }

  void send(const InboundCommand& c)
  {
    sent.emplace_back(++ts, c);
    eng.submit(c, ts);
  }

  // The time is part of the state hash, so a command that must change nothing
  // is sent at the time the engine already has.
  void sendAtTheSameTime(const InboundCommand& c)
  {
    sent.emplace_back(ts, c);
    eng.submit(c, ts);
  }

  void fund(uint64_t acct, int64_t raw)
  {
    deposited += raw;
    send(deposit(acct, raw));
  }

  // HOLDER takes 1 at 100 and 2 at 101 from OTHER.
  void open(Side side, int64_t unitRaw = ONE)
  {
    send(limit(1, opposite(side), 100, unitRaw, OTHER));
    send(limit(2, side, 100, unitRaw, HOLDER));
    send(limit(3, opposite(side), 101, 2 * unitRaw, OTHER));
    send(limit(4, side, 101, 2 * unitRaw, HOLDER));
    ASSERT_EQ(eng.positionQty(HOLDER), signOf(side) * 3 * unitRaw);
    ASSERT_EQ(eng.positionQty(OTHER), -signOf(side) * 3 * unitRaw);
  }

  // An order of HOLDER's on the side of its position, far from the market.
  void rest(Side side, int64_t unitRaw = ONE)
  {
    send(limit(RESTING, side, side == Side::BUY ? 90 : 150, unitRaw, HOLDER));
    ASSERT_EQ(openOrders(), 1u);
  }

  size_t openOrders() const { return eng.snapshotAccount(HOLDER).openOrders.size(); }

  Funds funds(uint64_t acct) const
  {
    return {i64(led.available(acct, QUOTE)), i64(led.reserved(acct, QUOTE))};
  }

  int64_t totalMoney() const
  {
    return i64(led.total(HOLDER, QUOTE) + led.total(OTHER, QUOTE) + led.total(STRANGER, QUOTE) +
               led.total(VENUE_ACCT, QUOTE));
  }

  template <class E>
  std::vector<E> events() const
  {
    std::vector<E> out;
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<E>(&e))
      {
        out.push_back(*x);
      }
    }
    return out;
  }

  uint64_t eventsHash() const
  {
    uint64_t h = 0;
    for (const auto& e : ev)
    {
      h = hashEvent(h, e);
    }
    return h;
  }
};

// Both sides funded with 1000 (per unit of size), the position open and marked.
void openAndMark(Desk& d, Side side, double markPrice, int64_t deposit = money(1000),
                 int64_t unitRaw = ONE)
{
  d.fund(HOLDER, deposit);
  d.fund(OTHER, deposit);
  d.open(side, unitRaw);
  d.send(mark(markPrice));
  d.ev.clear();
}

void expectOneLiquidation(const Desk& d, int64_t qtyRaw, double markPrice)
{
  ASSERT_EQ(d.ev.size(), 1u) << "a close publishes the Liquidation and nothing else";
  const auto liq = d.events<Liquidation>();
  ASSERT_EQ(liq.size(), 1u);
  EXPECT_EQ(liq[0].account, HOLDER);
  EXPECT_EQ(liq[0].symbol, SYM);
  EXPECT_EQ(liq[0].qty.raw(), qtyRaw);
  EXPECT_EQ(liq[0].price, px(markPrice));
  EXPECT_FALSE(liq[0].bankrupt);
  EXPECT_FALSE(liq[0].adl);
}

void expectOneRejection(const Desk& d, RejectReason reason, uint64_t acct)
{
  ASSERT_EQ(d.ev.size(), 1u) << "a refusal is one OrderRejected and nothing else";
  const auto rej = d.events<OrderRejected>();
  ASSERT_EQ(rej.size(), 1u);
  EXPECT_EQ(rej[0].id, 0u);
  EXPECT_EQ(rej[0].symbol, SYM);
  EXPECT_EQ(rej[0].reason, reason);
  EXPECT_EQ(rej[0].account, acct);
}

}  // namespace

TEST(ForceClose, APartialCloseSettlesOnlyTheClosedPart)
{
  struct Row
  {
    const char* name;
    int64_t qtyScale;
    int64_t unitRaw;  // raw size of one contract; the position is three
    int64_t qtyRaw;
    double mark;
    int64_t longPnl;   // a short gets the opposite
    int64_t released;  // of a margin of 30.2 per unit
  };
  constexpr int64_t M = 1'000'000;
  const Row rows[] = {
      {"one raw unit, price up", ONE, ONE, 1, 110, 9, 10},
      {"one raw unit, price down", ONE, ONE, 1, 95, -5, 10},
      {"a third, price up", ONE, ONE, ONE, 110, 933'333'334, 1'006'666'666},
      {"a third, price down", ONE, ONE, ONE, 95, -566'666'666, 1'006'666'666},
      {"two thirds, price up", ONE, ONE, 2 * ONE, 110, 1'866'666'668, 2'013'333'333},
      {"two thirds, price down", ONE, ONE, 2 * ONE, 95, -1'133'333'332, 2'013'333'333},
      {"all but one raw unit, price up", ONE, ONE, 3 * ONE - 1, 110, 2'799'999'992, 3'019'999'989},
      {"all but one raw unit, price down", ONE, ONE, 3 * ONE - 1, 95, -1'699'999'992,
       3'019'999'989},
      {"whole contracts only", 1, 1, 1, 110, 933'333'334, 1'006'666'666},
      {"a million times larger", ONE, M * ONE, M * ONE, 95, -566'666'666 * M,
       1'006'666'666'666'666},
  };
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const Row& r : rows)
    {
      SCOPED_TRACE(std::string(nameOf(side)) + ", " + r.name);
      SymbolConfig c = cfg();
      c.qtyScale = r.qtyScale;
      Desk d(c);
      const int64_t size = r.unitRaw * (ONE / r.qtyScale) / ONE;
      openAndMark(d, side, r.mark, money(1000) * size, r.unitRaw);
      ASSERT_NO_FATAL_FAILURE(d.rest(side, r.unitRaw));
      d.ev.clear();
      const Funds holder = d.funds(HOLDER);
      const Funds other = d.funds(OTHER);
      const Funds venue = d.funds(VENUE_ACCT);
      const int64_t margin = i64(d.eng.totalPositionMargin());
      const int64_t pnl = signOf(side) * r.longPnl;

      d.send(forceClose(HOLDER, r.qtyRaw));

      EXPECT_EQ(d.eng.positionQty(HOLDER), signOf(side) * (3 * r.unitRaw - r.qtyRaw));
      EXPECT_EQ(d.eng.positionEntry(HOLDER).raw(), ENTRY);
      EXPECT_EQ(d.funds(HOLDER),
                (Funds{holder.available + pnl + r.released, holder.reserved - r.released}));
      EXPECT_EQ(i64(d.eng.totalPositionMargin()), margin - r.released);
      EXPECT_EQ(d.funds(VENUE_ACCT), (Funds{venue.available - pnl, venue.reserved}));
      EXPECT_EQ(d.eng.positionQty(OTHER), -signOf(side) * 3 * r.unitRaw);
      EXPECT_EQ(d.funds(OTHER), other);
      EXPECT_EQ(d.totalMoney(), d.deposited);
      EXPECT_EQ(d.openOrders(), 1u);
      expectOneLiquidation(d, r.qtyRaw, r.mark);
    }
  }
}

TEST(ForceClose, TheRestIsSettledFromTheOriginalEntry)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(nameOf(side));
    Desk d;
    openAndMark(d, side, 110);
    d.send(forceClose(HOLDER, ONE));
    d.send(mark(95));
    d.ev.clear();
    d.send(forceClose(HOLDER, 0));

    EXPECT_EQ(d.eng.positionQty(HOLDER), 0);
    const int64_t pnl = signOf(side) * (933'333'334 - 2 * 566'666'666);
    EXPECT_EQ(d.funds(HOLDER), (Funds{money(1000) + pnl, 0}));
    EXPECT_EQ(d.funds(VENUE_ACCT), (Funds{-pnl, 0}));
    expectOneLiquidation(d, 2 * ONE, 95);
  }
}

// Including a mark at which the whole position is bankrupt: the parts leave the
// balance negative and the insurance fund pays once, at the last one. The parts
// are sizes at which no PnL is rounded.
TEST(ForceClose, ClosingInPartsEndsWithTheBalancesOfOneFullClose)
{
  const int64_t half = ONE / 2;
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const double markPrice : {110.0, 95.0, 60.0, 140.0})
    {
      for (const int64_t last : {int64_t{0}, 2 * ONE - half})
      {
        SCOPED_TRACE(std::string(nameOf(side)) + " at " + std::to_string(markPrice) +
                     ", last part " + std::to_string(last));
        Desk whole;
        openAndMark(whole, side, markPrice, money(35));
        whole.send(forceClose(HOLDER, 0));

        Desk parts;
        openAndMark(parts, side, markPrice, money(35));
        parts.send(forceClose(HOLDER, ONE));
        EXPECT_EQ(parts.eng.positionQty(HOLDER), signOf(side) * 2 * ONE);
        parts.send(forceClose(HOLDER, half));
        EXPECT_EQ(parts.eng.positionQty(HOLDER), signOf(side) * (2 * ONE - half));
        parts.send(forceClose(HOLDER, last));

        EXPECT_EQ(parts.eng.positionQty(HOLDER), 0);
        EXPECT_EQ(parts.events<Liquidation>().size(), 3u);
        for (const uint64_t acct : {HOLDER, OTHER, VENUE_ACCT})
        {
          EXPECT_EQ(parts.funds(acct), whole.funds(acct)) << "account " << acct;
        }
        EXPECT_EQ(parts.funds(HOLDER).reserved, 0);
        EXPECT_EQ(parts.totalMoney(), parts.deposited);
      }
    }
  }
}

// Same events, balances and state, also through a bankruptcy with
// auto-deleveraging.
TEST(ForceClose, TheExactQuantityIsTheSameCloseAsZero)
{
  SymbolConfig c = cfg();
  c.autoDeleverage = true;
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const double markPrice : {110.0, 95.0, 60.0, 140.0})
    {
      SCOPED_TRACE(std::string(nameOf(side)) + " at " + std::to_string(markPrice));
      Desk zero(c);
      Desk exact(c);
      for (Desk* d : {&zero, &exact})
      {
        openAndMark(*d, side, markPrice, money(50));
        ASSERT_NO_FATAL_FAILURE(d->rest(side));
        d->ev.clear();
        d->send(forceClose(HOLDER, d == &zero ? 0 : 3 * ONE));
        EXPECT_EQ(d->eng.positionQty(HOLDER), 0);
        EXPECT_EQ(d->totalMoney(), d->deposited);
      }
      const auto liq = exact.events<Liquidation>();
      ASSERT_FALSE(liq.empty());
      EXPECT_EQ(liq[0].qty.raw(), 3 * ONE);
      EXPECT_EQ(exact.ev.size(), zero.ev.size());
      EXPECT_EQ(exact.eventsHash(), zero.eventsHash());
      EXPECT_EQ(exact.funds(HOLDER), zero.funds(HOLDER));
      EXPECT_EQ(exact.funds(OTHER), zero.funds(OTHER));
      EXPECT_EQ(exact.funds(VENUE_ACCT), zero.funds(VENUE_ACCT));
      EXPECT_EQ(exact.eng.stateHash(), zero.eng.stateHash());
    }
  }
}

TEST(ForceClose, RestingOrdersStayUntilThePositionIsFullyClosed)
{
  for (const int64_t rest : {int64_t{0}, 2 * ONE})
  {
    SCOPED_TRACE(rest);
    Desk d;
    openAndMark(d, Side::BUY, 100);
    ASSERT_NO_FATAL_FAILURE(d.rest(Side::BUY));
    d.ev.clear();

    d.send(forceClose(HOLDER, ONE));
    ASSERT_EQ(d.openOrders(), 1u);
    EXPECT_EQ(d.eng.snapshotAccount(HOLDER).openOrders[0].id, RESTING);
    EXPECT_TRUE(d.events<OrderCanceled>().empty());

    d.send(forceClose(HOLDER, rest));
    EXPECT_EQ(d.openOrders(), 0u);
    const auto canceled = d.events<OrderCanceled>();
    ASSERT_EQ(canceled.size(), 1u);
    EXPECT_EQ(canceled[0].id, RESTING);
    EXPECT_EQ(canceled[0].reason, CancelReason::Liquidation);
    EXPECT_EQ(d.funds(HOLDER).reserved, 0);
  }
}

// The position is opened on the wrong side of a mark already set, so it is
// under water before the engine's own check has run once.
TEST(ForceClose, ALossBeyondTheFreeBalanceStaysNegativeUntilTheNextCheck)
{
  struct Row
  {
    Side side;
    double badMark;
    int64_t loss;  // of one contract at badMark
  };
  const Row rows[] = {{Side::BUY, 60, 4'066'666'666}, {Side::SELL, 140, 3'933'333'334}};
  SymbolConfig c = cfg();
  c.maintenanceMarginBps = 500;
  c.autoDeleverage = true;
  for (const Row& r : rows)
  {
    for (const bool closePart : {true, false})
    {
      SCOPED_TRACE(std::string(nameOf(r.side)) + (closePart ? ", part closed" : ", left alone"));
      Desk d(c);
      d.fund(HOLDER, money(31.2));
      d.fund(OTHER, money(1000));
      d.send(mark(r.badMark));
      ASSERT_NO_FATAL_FAILURE(d.open(r.side));
      ASSERT_EQ(d.funds(HOLDER), (Funds{money(1), money(30.2)}));
      const Funds other = d.funds(OTHER);
      d.ev.clear();

      if (closePart)
      {
        d.send(forceClose(HOLDER, ONE));
        EXPECT_EQ(d.eng.positionQty(HOLDER), signOf(r.side) * 2 * ONE);
        const Funds after = d.funds(HOLDER);
        EXPECT_EQ(after, (Funds{money(1) + 1'006'666'666 - r.loss, 3'020'000'000 - 1'006'666'666}));
        EXPECT_LT(after.available, 0);
        EXPECT_EQ(d.funds(VENUE_ACCT), (Funds{r.loss, 0})) << "the insurance fund paid";
        EXPECT_EQ(d.eng.positionQty(OTHER), -signOf(r.side) * 3 * ONE) << "auto-deleveraged";
        EXPECT_EQ(d.funds(OTHER), other);
        expectOneLiquidation(d, ONE, r.badMark);
      }
      d.ev.clear();

      // At 100 the margin of the rest is enough on its own; only the negative
      // balance pulls it under maintenance.
      d.send(mark(100));
      EXPECT_EQ(d.eng.positionQty(HOLDER), closePart ? 0 : signOf(r.side) * 3 * ONE);
      const auto liq = d.events<Liquidation>();
      ASSERT_EQ(liq.empty(), !closePart);
      if (closePart)
      {
        EXPECT_EQ(liq[0].account, HOLDER);
        EXPECT_EQ(liq[0].qty.raw(), 2 * ONE);
        EXPECT_TRUE(liq[0].bankrupt);
      }
      EXPECT_EQ(d.totalMoney(), d.deposited);
    }
  }
}

TEST(ForceClose, ARefusedQuantityChangesNothing)
{
  struct Row
  {
    uint64_t account;
    int64_t qtyRaw;
  };
  const Row rows[] = {
      {HOLDER, 3 * ONE + 1},
      {HOLDER, kMax},
      {HOLDER, -1},
      {HOLDER, -ONE},
      {HOLDER, -3 * ONE},
      {HOLDER, kMin},
      {STRANGER, 1},
      {STRANGER, ONE},
      {STRANGER, kMax},
      {STRANGER, -1},
      {STRANGER, kMin},
  };
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const Row& r : rows)
    {
      SCOPED_TRACE(std::string(nameOf(side)) + ", account " + std::to_string(r.account) + ", qty " +
                   std::to_string(r.qtyRaw));
      Desk d;
      d.fund(STRANGER, money(10));
      openAndMark(d, side, 95);
      ASSERT_NO_FATAL_FAILURE(d.rest(side));
      d.ev.clear();
      const uint64_t before = d.eng.stateHash();
      const Funds holder = d.funds(HOLDER);

      d.sendAtTheSameTime(forceClose(r.account, r.qtyRaw));

      EXPECT_EQ(d.eng.stateHash(), before);
      EXPECT_EQ(d.eng.positionQty(HOLDER), signOf(side) * 3 * ONE);
      EXPECT_EQ(d.funds(HOLDER), holder);
      EXPECT_EQ(d.openOrders(), 1u);
      expectOneRejection(d, RejectReason::InvalidQuantity, r.account);
    }
  }
}

// A correction can leave a position of size zero with its margin still posted.
// There is nothing to close a part of.
TEST(ForceClose, AQuantityAgainstAFlattenedPositionIsRefused)
{
  for (const int64_t q : {int64_t{1}, int64_t{-1}, kMax, kMin})
  {
    SCOPED_TRACE(q);
    Desk d;
    openAndMark(d, Side::BUY, 95);
    AdjustPosition a{};
    a.accountId = HOLDER;
    a.symbol = SYM;
    a.qtyDeltaRaw = -3 * ONE;
    d.send(InboundCommand{a});
    ASSERT_EQ(d.eng.positionQty(HOLDER), 0);
    d.ev.clear();
    const uint64_t before = d.eng.stateHash();

    d.sendAtTheSameTime(forceClose(HOLDER, q));

    EXPECT_EQ(d.eng.stateHash(), before);
    expectOneRejection(d, RejectReason::InvalidQuantity, HOLDER);
  }
}

// Zero closes it as it closes any other: the margin comes back.
TEST(ForceClose, ZeroAgainstAFlattenedPositionReturnsItsMargin)
{
  Desk d;
  openAndMark(d, Side::BUY, 95);
  AdjustPosition a{};
  a.accountId = HOLDER;
  a.symbol = SYM;
  a.qtyDeltaRaw = -3 * ONE;
  d.send(InboundCommand{a});
  ASSERT_EQ(d.funds(HOLDER), (Funds{money(1000 - 30.2), money(30.2)}));
  d.ev.clear();

  d.send(forceClose(HOLDER, 0));

  EXPECT_EQ(d.funds(HOLDER), (Funds{money(1000), 0}));
  expectOneLiquidation(d, 0, 95);
}

TEST(ForceClose, ZeroWithNoPositionIsSilent)
{
  Desk d;
  d.fund(STRANGER, money(10));
  openAndMark(d, Side::BUY, 95);
  const uint64_t before = d.eng.stateHash();
  d.sendAtTheSameTime(forceClose(STRANGER, 0));
  EXPECT_TRUE(d.ev.empty());
  EXPECT_EQ(d.eng.stateHash(), before);
}

TEST(ForceClose, NoLedgerAndNoMarkAreRefusedBeforeTheQuantityIsLookedAt)
{
  SymbolConfig spot = cfg();
  spot.linearPerp = false;
  for (const int64_t q : {int64_t{0}, ONE, 3 * ONE, 3 * ONE + 1, int64_t{-1}, kMax, kMin})
  {
    SCOPED_TRACE(q);
    Desk noLedger;
    noLedger.eng.setLedger(nullptr, VENUE_ACCT);
    noLedger.open(Side::BUY);
    noLedger.send(mark(95));
    noLedger.ev.clear();
    noLedger.send(forceClose(HOLDER, q));
    expectOneRejection(noLedger, RejectReason::NoLedgerBound, HOLDER);
    EXPECT_EQ(noLedger.eng.positionQty(HOLDER), 3 * ONE);

    Desk noMark;
    noMark.fund(HOLDER, money(1000));
    noMark.fund(OTHER, money(1000));
    noMark.open(Side::BUY);
    noMark.ev.clear();
    noMark.send(forceClose(HOLDER, q));
    expectOneRejection(noMark, RejectReason::UnknownOrder, HOLDER);
    EXPECT_EQ(noMark.eng.positionQty(HOLDER), 3 * ONE);

    Desk noPerp(spot);
    noPerp.send(mark(95));
    noPerp.ev.clear();
    noPerp.send(forceClose(HOLDER, q));
    expectOneRejection(noPerp, RejectReason::UnknownOrder, HOLDER);
  }
}

TEST(ForceClose, AQuantityOffTheLotSizeIsClosed)
{
  SymbolConfig c = cfg();
  c.lotSize = Quantity::fromRaw(ONE);
  c.minQty = Quantity::fromRaw(ONE);
  Desk d(c);
  openAndMark(d, Side::BUY, 110);
  d.send(forceClose(HOLDER, ONE / 2 + 1));
  EXPECT_EQ(d.eng.positionQty(HOLDER), 3 * ONE - ONE / 2 - 1);
  expectOneLiquidation(d, ONE / 2 + 1, 110);
}

// Open interest is counted on the long side, so a short's close does not move it.
TEST(ForceClose, OpenInterestFollowsTheLongSide)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(nameOf(side));
    Desk d;
    openAndMark(d, side, 100);
    ASSERT_EQ(d.eng.openInterest().raw(), 3 * ONE);
    d.send(forceClose(HOLDER, ONE));
    const int64_t expected = side == Side::BUY ? 2 * ONE : 3 * ONE;
    EXPECT_EQ(d.eng.positionQty(HOLDER), signOf(side) * 2 * ONE);
    EXPECT_EQ(d.eng.openInterest().raw(), expected);

    d.send(mark(100));
    const auto published = d.events<DerivativesUpdated>();
    ASSERT_FALSE(published.empty());
    EXPECT_EQ(published.back().openInterest.raw(), expected);
  }
}

namespace
{

// A partial close in loss, one refused, one in profit; two contracts are left.
void runPartialCloses(Desk& d)
{
  openAndMark(d, Side::BUY, 95);
  d.rest(Side::BUY);
  d.send(forceClose(HOLDER, ONE / 2));
  d.send(forceClose(HOLDER, 3 * ONE));
  d.send(mark(110));
  d.send(forceClose(HOLDER, ONE / 2));
}

void expectSameState(const Desk& got, const Desk& want)
{
  EXPECT_EQ(got.eng.stateHash(), want.eng.stateHash());
  for (const uint64_t acct : {HOLDER, OTHER})
  {
    EXPECT_EQ(got.eng.positionQty(acct), want.eng.positionQty(acct));
    EXPECT_EQ(got.eng.positionEntry(acct), want.eng.positionEntry(acct));
  }
  for (const uint64_t acct : {HOLDER, OTHER, VENUE_ACCT})
  {
    EXPECT_EQ(got.funds(acct), want.funds(acct)) << "account " << acct;
  }
}

}  // namespace

TEST(ForceClose, AReplayedJournalReachesTheSameState)
{
  const std::string path = tmpPath("venue_force_close_journal", ".bin");
  std::remove(path.c_str());
  Desk live;
  runPartialCloses(live);
  EXPECT_EQ(live.eng.positionQty(HOLDER), 2 * ONE);
  {
    Journal j(path);
    for (const auto& [ts, c] : live.sent)
    {
      j.append(c, ts);
    }
    j.flush();
  }

  const auto replayed = Journal::loadTimed(path);
  ASSERT_EQ(replayed.size(), live.sent.size());
  Desk rec;
  for (const auto& [ts, c] : replayed)
  {
    rec.eng.submit(c, ts);
  }
  expectSameState(rec, live);
  std::remove(path.c_str());
}

TEST(ForceClose, ASnapshotAfterAPartialCloseRestoresAndGoesOn)
{
  const std::string path = tmpPath("venue_force_close_snapshot", ".snap");
  std::remove(path.c_str());
  Desk live;
  runPartialCloses(live);
  EXPECT_EQ(live.eng.positionQty(HOLDER), 2 * ONE);
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    live.eng.writeSnapshot(out);
    out.flush();
  }

  Desk rec;
  for (const auto& [ts, c] : Journal::loadTimed(path))
  {
    ASSERT_TRUE(rec.eng.applySnapshotRecord(c, ts)) << "record " << c.index();
  }
  rec.ts = live.ts;
  expectSameState(rec, live);

  for (Desk* d : {&live, &rec})
  {
    d->send(forceClose(HOLDER, ONE));
    d->send(mark(95));
    d->send(forceClose(HOLDER, 0));
    EXPECT_EQ(d->eng.positionQty(HOLDER), 0);
  }
  expectSameState(rec, live);
  std::remove(path.c_str());
}

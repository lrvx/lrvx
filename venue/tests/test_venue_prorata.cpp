/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{
int g_failures = 0;
int g_checks = 0;
const char* g_label = "";
void check(bool ok, const char* e, int line)
{
  ++g_checks;
  if (!ok)
  {
    ++g_failures;
    std::printf("  FAIL [%s] line %d: %s\n", g_label, line, e);
  }
}
#define CHECK(x) check((x), #x, __LINE__)

constexpr SymbolId SYM = 1;
Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(50.0);
  c.maxPrice = px(150.0);
  return c;
}
LadderBook::Config lc() { return LadderBook::Config{0, px(0.01).raw(), 16000, 1 << 16}; }

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct = 1)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = acct;
  return o;
}

struct Cap
{
  std::vector<OutboundEvent> ev;
  EventSink sink()
  {
    return [this](const OutboundEvent& e)
    { ev.push_back(e); };
  }
  int trades() const
  {
    int n = 0;
    for (auto& e : ev)
    {
      if (std::get_if<Trade>(&e))
      {
        ++n;
      }
    }
    return n;
  }
  Quantity forMaker(OrderId m) const
  {
    Quantity t{};
    for (auto& e : ev)
    {
      if (auto* x = std::get_if<Trade>(&e); x && x->makerId == m)
      {
        t += x->quantity;
      }
    }
    return t;
  }
  Quantity total() const
  {
    Quantity t{};
    for (auto& e : ev)
    {
      if (auto* x = std::get_if<Trade>(&e))
      {
        t += x->quantity;
      }
    }
    return t;
  }
};

template <class Book>
void run(const std::function<Book()>& mk, const char* label)
{
  g_label = label;
  std::printf("== pro-rata book: %s ==\n", label);
  {  // partial: BUY 5 split across a 2/3/5 level (total 10) -> 1.0 / 1.5 / 2.5
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    eng.submit(limit(1, Side::SELL, 100, 2, 1));
    eng.submit(limit(2, Side::SELL, 100, 3, 1));
    eng.submit(limit(3, Side::SELL, 100, 5, 1));
    eng.submit(limit(9, Side::BUY, 100, 5, 2));
    CHECK(cap.trades() == 3);
    CHECK(cap.total() == qty(5));
    CHECK(cap.forMaker(1) == qty(1.0));
    CHECK(cap.forMaker(2) == qty(1.5));
    CHECK(cap.forMaker(3) == qty(2.5));
  }
  {  // full sweep: BUY 10 clears the level, everyone fully filled
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    eng.submit(limit(1, Side::SELL, 100, 2, 1));
    eng.submit(limit(2, Side::SELL, 100, 3, 1));
    eng.submit(limit(3, Side::SELL, 100, 5, 1));
    eng.submit(limit(9, Side::BUY, 100, 10, 2));
    CHECK(cap.trades() == 3);
    CHECK(cap.total() == qty(10));
    CHECK(eng.book().empty());
  }
  {  // pro-rata over displayed size with an iceberg maker present
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    NewOrder ice = limit(1, Side::SELL, 100, 10, 1);  // total 10
    ice.visibleQuantity = qty(4);                     // displayed 4, hidden 6
    eng.submit(ice);
    eng.submit(limit(2, Side::SELL, 100, 4, 1));  // plain displayed 4
    eng.submit(limit(9, Side::BUY, 100, 4, 2));   // 4 pro-rata over displayed 4/4 -> 2/2
    CHECK(cap.trades() == 2);
    CHECK(cap.forMaker(1) == qty(2));
    CHECK(cap.forMaker(2) == qty(2));
  }
  {  // full sweep drains the iceberg reserve + plain order
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    NewOrder ice = limit(1, Side::SELL, 100, 10, 1);
    ice.visibleQuantity = qty(4);
    eng.submit(ice);
    eng.submit(limit(2, Side::SELL, 100, 6, 1));
    eng.submit(limit(9, Side::BUY, 100, 16, 2));  // sweep all 10 + 6
    CHECK(cap.total() == qty(16));
    CHECK(eng.book().empty());
  }
  {  // defensive: a lastLook maker planted PAST validate() is skipped, not
     // filled as firm -- pro-rata cannot hold a slice, so filling it would
     // fake firmness the maker never granted. The counter records the event;
     // the allocation over the firm participants is unchanged.
    Cap cap;
    Matcher<Book> m(MatchPolicy::ProRata);
    Book book = mk();
    RestingOrder ll{1, 1, px(100), qty(5), Side::SELL};
    ll.lastLook = true;  // only possible here by bypassing admission
    (void)book.addResting(Side::SELL, ll);
    (void)book.addResting(Side::SELL, RestingOrder{2, 1, px(100), qty(2), Side::SELL});
    (void)book.addResting(Side::SELL, RestingOrder{3, 1, px(100), qty(3), Side::SELL});
    uint64_t seq = 0;
    const NewOrder agg = limit(9, Side::BUY, 100, 4, 2);
    const MatchOutcome out = m.cross(agg, book, [&]
                                     { return ++seq; }, cap.sink());
    CHECK(cap.forMaker(1).isZero());     // the LL maker never fills
    CHECK(cap.forMaker(2) == qty(1.6));  // 4 pro-rata over firm 2/3
    CHECK(cap.forMaker(3) == qty(2.4));
    CHECK(cap.total() == qty(4));
    CHECK(out.takerComplete);
    CHECK(m.skippedLastLookProRata() >= 1);  // defensive path counted
    CHECK(book.find(1) != nullptr);
    CHECK(book.find(1)->leaves == qty(5));  // LL maker untouched on the book
  }
  {  // defensive: a level that is ONLY lastLook liquidity stops the sweep --
     // the aggressor residual follows its TIF instead of faking a fill
    Cap cap;
    Matcher<Book> m(MatchPolicy::ProRata);
    Book book = mk();
    RestingOrder ll{1, 1, px(100), qty(5), Side::SELL};
    ll.lastLook = true;
    (void)book.addResting(Side::SELL, ll);
    uint64_t seq = 0;
    const NewOrder agg = limit(9, Side::BUY, 100, 4, 2);
    const MatchOutcome out = m.cross(agg, book, [&]
                                     { return ++seq; }, cap.sink());
    CHECK(cap.trades() == 0);
    CHECK(out.leaves == qty(4));
    CHECK(out.residualRests);  // GTC residual rests as usual
    CHECK(m.skippedLastLookProRata() >= 1);
    CHECK(book.find(1)->leaves == qty(5));
  }
  {  // defensive: with every firm order of the level at its position limit, the
     // sweep takes those out and leaves the lastLook order, limited or not
    Cap cap;
    Matcher<Book> m(MatchPolicy::ProRata);
    m.setFillLimitHook([](const RestingOrder&, const NewOrder&, Quantity want)
                       {
      FillLimit none;
      none.takerQty = want;
      return none; });
    Book book = mk();
    RestingOrder ll{1, 1, px(100), qty(5), Side::SELL};
    ll.lastLook = true;
    (void)book.addResting(Side::SELL, ll);
    (void)book.addResting(Side::SELL, RestingOrder{2, 1, px(100), qty(2), Side::SELL});
    uint64_t seq = 0;
    const MatchOutcome out = m.cross(limit(9, Side::BUY, 100, 4, 2), book, [&]
                                     { return ++seq; }, cap.sink());
    CHECK(cap.trades() == 0);
    CHECK(out.residualRests);
    CHECK(book.find(2) == nullptr);
    CHECK(book.find(1) != nullptr);
  }
  {  // Self-trade prevention binds under pro-rata exactly as it does under
     // price-time. The allocation is a different way of choosing who fills,
     // not a different set of participants: an account must never be on both
     // sides of the same print whatever the policy is.
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    eng.submit(limit(1, Side::SELL, 100, 4, 7));  // same account as the taker
    eng.submit(limit(2, Side::SELL, 100, 6, 8));  // a stranger at the same level
    NewOrder agg = limit(9, Side::BUY, 100, 10, 7);
    agg.stp = STPMode::CancelOldest;
    eng.submit(agg);
    CHECK(cap.forMaker(1).isZero());  // never trades with itself
    CHECK(cap.forMaker(2) == qty(6));
    CHECK(eng.book().find(1) == nullptr);  // CancelOldest pulled the resting leg
  }
  {  // CancelNewest under pro-rata cancels the aggressor and prints nothing,
     // even though strangers at the level would otherwise have filled.
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    eng.submit(limit(1, Side::SELL, 100, 4, 7));
    eng.submit(limit(2, Side::SELL, 100, 6, 8));
    NewOrder agg = limit(9, Side::BUY, 100, 10, 7);
    agg.stp = STPMode::CancelNewest;
    eng.submit(agg);
    CHECK(cap.trades() == 0);
    CHECK(eng.book().find(1) != nullptr);  // the resting leg survives
    CHECK(eng.book().find(9) == nullptr);  // the aggressor does not rest
  }
  {  // Decrement trims both legs by the overlap without printing, and the
     // aggressor's remainder still fills against the stranger.
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    eng.submit(limit(1, Side::SELL, 100, 4, 7));
    eng.submit(limit(2, Side::SELL, 100, 6, 8));
    NewOrder agg = limit(9, Side::BUY, 100, 10, 7);
    agg.stp = STPMode::Decrement;
    eng.submit(agg);
    CHECK(cap.forMaker(1).isZero());
    CHECK(cap.forMaker(2) == qty(6));  // 10 - 4 decremented = 6 left to trade
    CHECK(eng.book().find(1) == nullptr);
  }
  {  // The firm group is the STP scope under pro-rata too: two different
     // accounts in one group must not trade with each other.
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk(), MatchPolicy::ProRata);
    eng.setStpGroup(7, 99);
    eng.setStpGroup(11, 99);
    eng.submit(limit(1, Side::SELL, 100, 4, 11));  // same firm, different account
    eng.submit(limit(2, Side::SELL, 100, 6, 8));
    NewOrder agg = limit(9, Side::BUY, 100, 10, 7);
    agg.stp = STPMode::CancelOldest;
    eng.submit(agg);
    CHECK(cap.forMaker(1).isZero());
    CHECK(cap.forMaker(2) == qty(6));
  }
}

// A perp with money behind every account, which is what turns the fill-time
// position limits on.
template <class Book>
struct Perp
{
  static constexpr AssetId QUOTE = 1;
  Cap cap;
  Ledger ledger;
  MatchingEngine<Book> eng;

  static SymbolConfig config()
  {
    SymbolConfig c = cfg();
    c.baseAsset = 0;
    c.quoteAsset = QUOTE;
    c.linearPerp = true;
    c.initialMarginBps = 1000;
    return c;
  }

  Perp(const std::function<Book()>& mk, MatchPolicy policy)
      : eng(config(), cap.sink(), mk(), policy)
  {
    for (uint64_t acct = 1; acct <= 9; ++acct)
    {
      ledger.deposit(acct, QUOTE, amountOf(Volume::fromDouble(1e6)));
    }
    eng.setLedger(&ledger, 999);
  }

  std::vector<OrderCanceled> cancels(OrderId id) const
  {
    std::vector<OrderCanceled> out;
    for (const auto& e : cap.ev)
    {
      if (const auto* x = std::get_if<OrderCanceled>(&e); x && x->id == id)
      {
        out.push_back(*x);
      }
    }
    return out;
  }

  bool crossed() const
  {
    const auto b = eng.book().bestBid();
    const auto a = eng.book().bestAsk();
    return b && a && !(*b < *a);
  }

  // Leaves account `acct` flat with a reduce-only sell of `q` still resting at
  // `p`: an order that may not trade at all.
  void restDeadReduceOnly(OrderId id, double p, double q, uint64_t acct)
  {
    eng.submit(limit(1001, Side::SELL, 60, q, 8));
    eng.submit(limit(1002, Side::BUY, 60, q, acct));
    NewOrder ro = limit(id, Side::SELL, p, q, acct);
    ro.reduceOnly = true;
    eng.submit(ro);
    eng.submit(limit(1003, Side::BUY, 60, q, 8));
    eng.submit(limit(1004, Side::SELL, 60, q, acct));
    CHECK(eng.positionQty(acct) == 0);
    CHECK(eng.book().find(id) != nullptr);
    cap.ev.clear();
  }
};

template <class Book>
void limits(const std::function<Book()>& mk, const char* label)
{
  g_label = label;
  std::printf("== pro-rata under position limits: %s ==\n", label);
  // Limits nobody is near change nothing: whatever the makers' sizes, the level
  // fills to the end and nothing is left lying across the market.
  for (const std::vector<double>& asks :
       {std::vector<double>{0.01, 9.99}, {5, 5}, {2, 3, 5}, {1, 1, 1, 7}})
  {
    Perp<Book> v(mk, MatchPolicy::ProRata);
    for (size_t i = 0; i < asks.size(); ++i)
    {
      v.eng.submit(limit(i + 1, Side::SELL, 100, asks[i], 2 + i));
    }
    v.eng.submit(limit(50, Side::BUY, 100, 10, 1));
    CHECK(v.cap.total() == qty(10));
    CHECK(v.eng.book().empty());
  }
  {  // part of the level: the shares are the ones an unlimited symbol gives
    Perp<Book> v(mk, MatchPolicy::ProRata);
    v.eng.submit(limit(1, Side::SELL, 100, 2, 2));
    v.eng.submit(limit(2, Side::SELL, 100, 3, 3));
    v.eng.submit(limit(3, Side::SELL, 100, 5, 4));
    v.eng.submit(limit(50, Side::BUY, 100, 5, 1));
    CHECK(v.cap.forMaker(1) == qty(1.0));
    CHECK(v.cap.forMaker(2) == qty(1.5));
    CHECK(v.cap.forMaker(3) == qty(2.5));
  }
  {  // The aggressor reaches its own limit part way down. What is left of it is
     // canceled for that reason, as under price-time, and never rests across the
     // orders it may not trade with.
    for (const MatchPolicy policy : {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata})
    {
      Perp<Book> v(mk, policy);
      SetAccountRiskLimits cap;
      cap.symbol = SYM;
      cap.account = 1;
      cap.fields = AccountRiskMaxPosition;
      cap.maxPositionQty = qty(5);
      v.eng.submit(InboundCommand{cap}, 0);
      v.eng.submit(limit(1, Side::SELL, 100, 3, 2));
      v.eng.submit(limit(2, Side::SELL, 100, 3, 3));
      v.eng.submit(limit(3, Side::SELL, 101, 5, 4));
      v.eng.submit(limit(50, Side::BUY, 101, 8, 1));
      CHECK(v.cap.total() == qty(5));
      CHECK(v.eng.positionQty(1) == qty(5).raw());
      CHECK(!v.crossed());
      const auto gone = v.cancels(50);
      CHECK(gone.size() == 1);
      CHECK(gone.size() == 1 && gone[0].reason == CancelReason::PositionLimitExceeded);
      CHECK(gone.size() == 1 && gone[0].leavesQty == qty(3));
      CHECK(gone.size() == 1 && gone[0].cumQty == qty(5));
      // Nobody on the other side was at fault.
      CHECK(v.cancels(1).empty() && v.cancels(2).empty() && v.cancels(3).empty());
    }
  }
  {  // A maker its limit forbids to trade is out of the split, and the others
     // share the whole of the aggressor.
    Perp<Book> v(mk, MatchPolicy::ProRata);
    v.restDeadReduceOnly(1, 100, 4, 2);
    v.eng.submit(limit(2, Side::SELL, 100, 6, 3));
    v.cap.ev.clear();
    v.eng.submit(limit(50, Side::BUY, 100, 6, 1));
    CHECK(v.cap.forMaker(1).isZero());
    CHECK(v.cap.forMaker(2) == qty(6));
    CHECK(v.eng.book().find(1) != nullptr);  // the sweep ended before it was alone
  }
  {  // Alone on its level it would stop every sweep behind it. It is canceled
     // for the limit's own reason and the sweep goes on.
    Perp<Book> v(mk, MatchPolicy::ProRata);
    v.restDeadReduceOnly(1, 100, 4, 2);
    v.eng.submit(limit(2, Side::SELL, 100, 6, 3));
    v.eng.submit(limit(3, Side::SELL, 101, 5, 3));
    v.cap.ev.clear();
    v.eng.submit(limit(50, Side::BUY, 101, 9, 1));
    CHECK(v.cap.forMaker(1).isZero());
    CHECK(v.cap.forMaker(2) == qty(6));
    CHECK(v.cap.forMaker(3) == qty(3));
    const auto gone = v.cancels(1);
    CHECK(gone.size() == 1);
    CHECK(gone.size() == 1 && gone[0].reason == CancelReason::ReduceOnlyNotReducing);
    CHECK(gone.size() == 1 && gone[0].leavesQty == qty(4));
    CHECK(gone.size() == 1 && gone[0].account == 2);
    CHECK(v.eng.book().find(1) == nullptr);
    CHECK(!v.crossed());
  }
  {  // The same behind a fill-or-kill: the plan leaves the dead order out, the
     // sweep meets it, and the promise is kept in full.
    Perp<Book> v(mk, MatchPolicy::ProRata);
    v.restDeadReduceOnly(1, 100, 4, 2);
    v.eng.submit(limit(3, Side::SELL, 101, 5, 3));
    v.cap.ev.clear();
    NewOrder fok = limit(50, Side::BUY, 101, 5, 1);
    fok.tif = TimeInForce::FOK;
    v.eng.submit(fok);
    CHECK(v.cap.forMaker(3) == qty(5));
    CHECK(v.eng.book().find(1) == nullptr);
  }
}

}  // namespace

TEST(Prorata, PositionLimitSuite)
{
  g_checks = 0;
  g_failures = 0;
  limits<MatchingBook>([]
                       { return MatchingBook{}; }, "map-reference");
  limits<LadderBook>([]
                     { return LadderBook{lc()}; }, "ladder-o1");
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

TEST(Prorata, EngineSuite)
{
  run<MatchingBook>([]
                    { return MatchingBook{}; }, "map-reference");
  run<LadderBook>([]
                  { return LadderBook{lc()}; }, "ladder-o1");
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

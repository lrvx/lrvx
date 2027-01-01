/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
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
  c.minPrice = px(1.0);
  c.maxPrice = px(1000.0);
  return c;
}
LadderBook::Config lc() { return LadderBook::Config{0, px(0.01).raw(), 200000, 1 << 16}; }

NewOrder limit(OrderId id, Side s, double p, double q)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = id;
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
  Quantity tradedQty() const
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
  bool allTradesAt(double p) const
  {
    for (auto& e : ev)
    {
      if (auto* x = std::get_if<Trade>(&e))
      {
        if (!(x->price == px(p)))
        {
          return false;
        }
      }
    }
    return true;
  }
};

template <class Book>
void run(const std::function<Book()>& mk, const char* label)
{
  g_label = label;
  std::printf("== auction book: %s ==\n", label);
  Cap cap;
  MatchingEngine<Book> eng(cfg(), cap.sink(), mk());
  eng.beginPreOpen();
  eng.submit(InboundCommand{limit(1, Side::BUY, 101, 5)}, 0);
  eng.submit(InboundCommand{limit(2, Side::SELL, 99, 5)}, 1);
  eng.submit(InboundCommand{limit(3, Side::BUY, 100, 3)}, 2);
  eng.submit(InboundCommand{limit(4, Side::SELL, 100, 2)}, 3);
  CHECK(cap.trades() == 0);  // no matching during pre-open

  eng.openContinuous();  // uncross
  // demand/supply is maximized at 100 -> 7 units executed, all at 100
  CHECK(cap.tradedQty() == qty(7));
  CHECK(cap.allTradesAt(100.0));

  // residual: bid id3 has 1 left @100; continuous trading resumes
  CHECK(eng.book().bestBid() == px(100));
  eng.submit(InboundCommand{limit(5, Side::SELL, 100, 1)}, 4);
  CHECK(cap.tradedQty() == qty(8));  // +1

  {  // An uncross must not print an account against itself. There is no
     // aggressor in an auction, so the mode is read off each resting order and
     // applied from its owner's point of view: the counterparty is the
     // "oldest" leg, the requester's own order is the "newest".
    Cap c2;
    MatchingEngine<Book> e2(cfg(), c2.sink(), mk());
    e2.beginPreOpen();
    NewOrder b = limit(11, Side::BUY, 100, 5);
    b.accountId = 42;
    b.stp = STPMode::CancelOldest;  // kill the counterparty, keep mine
    NewOrder a = limit(12, Side::SELL, 100, 5);
    a.accountId = 42;
    e2.submit(InboundCommand{b}, 0);
    e2.submit(InboundCommand{a}, 1);
    e2.openContinuous();
    CHECK(c2.trades() == 0);               // no wash print
    CHECK(e2.book().find(12) == nullptr);  // counterparty pulled
    CHECK(e2.book().find(11) != nullptr);  // requester survives
  }
  {  // CancelNewest from the requester pulls its own order and leaves the
     // counterparty resting.
    Cap c2;
    MatchingEngine<Book> e2(cfg(), c2.sink(), mk());
    e2.beginPreOpen();
    NewOrder b = limit(11, Side::BUY, 100, 5);
    b.accountId = 42;
    b.stp = STPMode::CancelNewest;
    NewOrder a = limit(12, Side::SELL, 100, 5);
    a.accountId = 42;
    e2.submit(InboundCommand{b}, 0);
    e2.submit(InboundCommand{a}, 1);
    e2.openContinuous();
    CHECK(c2.trades() == 0);
    CHECK(e2.book().find(11) == nullptr);
    CHECK(e2.book().find(12) != nullptr);
  }
  {  // Decrement trims both legs by the overlap; the larger leg keeps its
     // remainder and a stranger can still trade with it.
    Cap c2;
    MatchingEngine<Book> e2(cfg(), c2.sink(), mk());
    e2.beginPreOpen();
    NewOrder b = limit(11, Side::BUY, 100, 5);
    b.accountId = 42;
    b.stp = STPMode::Decrement;
    NewOrder a = limit(12, Side::SELL, 100, 2);
    a.accountId = 42;
    e2.submit(InboundCommand{b}, 0);
    e2.submit(InboundCommand{a}, 1);
    e2.openContinuous();
    CHECK(c2.trades() == 0);
    CHECK(e2.book().find(12) == nullptr);         // smaller leg gone
    CHECK(e2.book().find(11)->leaves == qty(3));  // 5 - 2 left resting
  }
  {  // Two different accounts of one firm are the same trader for this
     // purpose, and an order with no mode still prints normally.
    Cap c2;
    MatchingEngine<Book> e2(cfg(), c2.sink(), mk());
    e2.setStpGroup(42, 900);
    e2.setStpGroup(43, 900);
    e2.beginPreOpen();
    NewOrder b = limit(11, Side::BUY, 100, 5);
    b.accountId = 42;
    b.stp = STPMode::CancelOldest;
    NewOrder a = limit(12, Side::SELL, 100, 5);
    a.accountId = 43;  // same firm
    NewOrder a2 = limit(13, Side::SELL, 100, 5);
    a2.accountId = 77;  // a stranger
    e2.submit(InboundCommand{b}, 0);
    e2.submit(InboundCommand{a}, 1);
    e2.submit(InboundCommand{a2}, 2);
    e2.openContinuous();
    CHECK(e2.book().find(12) == nullptr);  // same-firm leg pulled
    CHECK(c2.tradedQty() == qty(5));       // the stranger fills instead
  }
  {  // Without a mode nothing changes: an account that never asked for
     // prevention still crosses itself, exactly as continuous trading does.
    Cap c2;
    MatchingEngine<Book> e2(cfg(), c2.sink(), mk());
    e2.beginPreOpen();
    NewOrder b = limit(11, Side::BUY, 100, 5);
    b.accountId = 42;
    NewOrder a = limit(12, Side::SELL, 100, 5);
    a.accountId = 42;
    e2.submit(InboundCommand{b}, 0);
    e2.submit(InboundCommand{a}, 1);
    e2.openContinuous();
    CHECK(c2.tradedQty() == qty(5));
  }
}

template <class Book>
bool crossed(const Book& b)
{
  const auto bid = b.bestBid();
  const auto ask = b.bestAsk();
  return bid && ask && !(*bid < *ask);
}

// What prevention and the position limits take out of the book was counted when
// the price was chosen. The orders left behind are priced again, so continuous
// trading never opens on a crossed book.
template <class Book>
void leavesNothingCrossed(const std::function<Book()>& mk, const char* label)
{
  g_label = label;
  std::printf("== auction ends uncrossed: %s ==\n", label);
  for (const STPMode mode : {STPMode::CancelNewest, STPMode::CancelOldest, STPMode::CancelBoth,
                             STPMode::Decrement})
  {
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk());
    auto owned = [&](NewOrder o, uint64_t acct, STPMode m)
    {
      o.accountId = acct;
      o.stp = m;
      eng.submit(InboundCommand{o}, 0);
    };
    eng.beginPreOpen();
    owned(limit(1, Side::BUY, 102, 20), 1, mode);
    owned(limit(2, Side::BUY, 100, 5), 2, STPMode::None);
    owned(limit(3, Side::SELL, 98, 1), 1, mode);
    owned(limit(4, Side::SELL, 99, 5), 3, STPMode::None);
    owned(limit(5, Side::SELL, 101, 10), 4, STPMode::None);
    eng.openContinuous();
    CHECK(!crossed(eng.book()));
    if (mode == STPMode::CancelBoth)
    {
      // The big bid priced the first pass and is gone; the two orders that
      // still cross trade with each other.
      CHECK(cap.tradedQty() == qty(5));
      CHECK(eng.book().find(2) == nullptr);
      CHECK(eng.book().find(4) == nullptr);
      CHECK(eng.book().find(5) != nullptr);
    }
  }
  {  // A position limit does the same: account 1 may buy 2 of the 20 it asked
     // for, and its bid was most of the demand.
    SymbolConfig c = cfg();
    c.baseAsset = 0;
    c.quoteAsset = 1;
    c.linearPerp = true;
    c.initialMarginBps = 1000;
    Cap cap;
    Ledger ledger;
    MatchingEngine<Book> eng(c, cap.sink(), mk());
    for (uint64_t acct = 1; acct <= 4; ++acct)
    {
      ledger.deposit(acct, 1, amountOf(Volume::fromDouble(1e6)));
    }
    eng.setLedger(&ledger, 999);
    SetAccountRiskLimits limits;
    limits.symbol = SYM;
    limits.account = 1;
    limits.fields = AccountRiskMaxPosition;
    limits.maxPositionQty = qty(2);
    eng.submit(InboundCommand{limits}, 0);
    auto owned = [&](NewOrder o, uint64_t acct)
    {
      o.accountId = acct;
      eng.submit(InboundCommand{o}, 0);
    };
    eng.beginPreOpen();
    owned(limit(1, Side::BUY, 102, 20), 1);
    owned(limit(2, Side::BUY, 100, 5), 2);
    owned(limit(4, Side::SELL, 99, 5), 3);
    owned(limit(5, Side::SELL, 101, 10), 4);
    eng.openContinuous();
    CHECK(eng.positionQty(1) == qty(2).raw());
    CHECK(eng.book().find(1) == nullptr);
    CHECK(eng.positionQty(2) > 0);
    CHECK(!crossed(eng.book()));
  }
}

// Prevention trims an iceberg by its whole size and reports what it has left
// and the part others see.
template <class Book>
void reportsTheVisiblePart(const std::function<Book()>& mk, const char* label)
{
  g_label = label;
  std::printf("== auction trims an iceberg: %s ==\n", label);
  struct Case
  {
    double sold;
    double shown;
  };
  for (const Case c : {Case{3, 2}, Case{9, 1}})
  {
    Cap cap;
    MatchingEngine<Book> eng(cfg(), cap.sink(), mk());
    eng.beginPreOpen();
    NewOrder iceberg = limit(1, Side::BUY, 100, 10);
    iceberg.visibleQuantity = qty(2);
    iceberg.stp = STPMode::Decrement;
    eng.submit(InboundCommand{iceberg}, 0);
    NewOrder own = limit(2, Side::SELL, 100, c.sold);
    own.accountId = iceberg.accountId;
    own.stp = STPMode::Decrement;
    eng.submit(InboundCommand{own}, 0);
    cap.ev.clear();
    eng.openContinuous();

    Quantity reported{};
    Quantity remaining{};
    for (const auto& e : cap.ev)
    {
      if (const auto* x = std::get_if<OrderModified>(&e); x && x->id == 1)
      {
        reported = x->displayLeaves;
        remaining = x->leavesQty;
        CHECK(reported <= iceberg.visibleQuantity);
      }
    }
    CHECK(reported == qty(c.shown));
    CHECK(remaining == qty(10 - c.sold));
    CHECK(cap.trades() == 0);
    const RestingOrder* left = eng.book().find(1);
    CHECK(left != nullptr);
    if (left != nullptr)
    {
      CHECK(left->leaves == qty(c.shown));
      CHECK(left->leaves + left->hidden == qty(10 - c.sold));
    }
  }
}

// The uncross of a book where last-look holds are still open: they are answered
// before prevention removes or trims the order they hold.
template <class Book>
void answersHoldsFirst(const std::function<Book()>& mk, const char* label)
{
  g_label = label;
  std::printf("== auction over open holds: %s ==\n", label);
  for (const STPMode mode : {STPMode::CancelNewest, STPMode::Decrement})
  {
    SymbolConfig c = cfg();
    c.lastLookWindowNs = DurationNs{1'000'000'000};
    Cap cap;
    MatchingEngine<Book> eng(c, cap.sink(), mk());
    auto send = [&](NewOrder o, uint64_t acct)
    {
      o.accountId = acct;
      eng.submit(InboundCommand{o}, 1);
    };
    NewOrder maker = limit(1, Side::SELL, 100, 10);
    maker.lastLook = true;
    maker.stp = mode;
    send(maker, 42);
    NewOrder hit = limit(2, Side::BUY, 100, 4);
    hit.tif = TimeInForce::IOC;
    send(hit, 77);
    CHECK(eng.openHolds() == 1);

    eng.beginPreOpen();
    send(limit(3, Side::BUY, 101, 8), 42);
    cap.ev.clear();
    eng.openContinuous();

    // The hold is refused, its 4 are back, and prevention measures all 10.
    CHECK(eng.openHolds() == 0);
    CHECK(cap.trades() == 0);
    int refused = -1;
    int touched = -1;
    Quantity left{};
    for (size_t i = 0; i < cap.ev.size(); ++i)
    {
      if (std::get_if<FillRejected>(&cap.ev[i]))
      {
        refused = static_cast<int>(i);
      }
      if (const auto* x = std::get_if<OrderCanceled>(&cap.ev[i]); x && x->id == 1)
      {
        touched = static_cast<int>(i);
        left = x->leavesQty;
      }
      if (const auto* x = std::get_if<OrderModified>(&cap.ev[i]); x && x->id == 1 && x->priorityKept)
      {
        touched = static_cast<int>(i);
        left = x->leavesQty;
      }
    }
    CHECK(refused >= 0 && touched > refused);
    CHECK(left == (mode == STPMode::Decrement ? qty(2) : qty(10)));
    CHECK(!crossed(eng.book()));
  }
}

}  // namespace

TEST(Auction, LeavesNothingCrossed)
{
  g_failures = 0;
  leavesNothingCrossed<MatchingBook>([]
                                     { return MatchingBook{}; }, "map-reference");
  leavesNothingCrossed<LadderBook>([]
                                   { return LadderBook{lc()}; }, "ladder-o1");
  EXPECT_EQ(g_failures, 0);
}

TEST(Auction, ReportsTheVisiblePart)
{
  g_failures = 0;
  reportsTheVisiblePart<MatchingBook>([]
                                      { return MatchingBook{}; }, "map-reference");
  reportsTheVisiblePart<LadderBook>([]
                                    { return LadderBook{lc()}; }, "ladder-o1");
  EXPECT_EQ(g_failures, 0);
}

TEST(Auction, AnswersHoldsFirst)
{
  g_failures = 0;
  answersHoldsFirst<MatchingBook>([]
                                  { return MatchingBook{}; }, "map-reference");
  answersHoldsFirst<LadderBook>([]
                                { return LadderBook{lc()}; }, "ladder-o1");
  EXPECT_EQ(g_failures, 0);
}

TEST(Auction, EngineSuite)
{
  run<MatchingBook>([]
                    { return MatchingBook{}; }, "map-reference");
  run<LadderBook>([]
                  { return LadderBook{lc()}; }, "ladder-o1");
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

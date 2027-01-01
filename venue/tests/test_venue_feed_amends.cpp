/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The public feed about orders that change. Whatever happens to an order, the
 * feed holds the orders the book holds, each at its price and with the size it
 * shows: an iceberg that is amended, repriced or trimmed keeps its reserve to
 * itself, and an order that an amend takes off the book leaves the feed too.
 *
 * Every command of a Feed is followed by that comparison, for a reader who has
 * followed the messages, for one who asks for a snapshot now, and for the depth
 * levels. The last test does it over a random order flow.
 */
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"
#include "support/counterexample.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId BASE = 0;
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr int64_t WINDOW_NS = 1000;
constexpr double SAME_PRICE = 0;

constexpr Side BUY = Side::BUY;
constexpr Side SELL = Side::SELL;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Side other(Side s) { return s == BUY ? SELL : BUY; }

// A price `by` worse for whoever trades against `side`.
double away(Side side, double by) { return side == SELL ? 100 + by : 100 - by; }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.minPrice = px(50);
  c.maxPrice = px(149);
  c.lastLookWindowNs = DurationNs{WINDOW_NS};
  return c;
}

SymbolConfig perpCfg()
{
  SymbolConfig c = cfg();
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  return c;
}

// The account of an order is its id unless the test names one.
NewOrder limit(OrderId id, Side side, double price, double quantity, uint64_t account = 0)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(quantity);
  o.accountId = account != 0 ? account : id;
  return o;
}

NewOrder iceberg(NewOrder o, double shows)
{
  o.visibleQuantity = qty(shows);
  return o;
}

NewOrder with(NewOrder o, STPMode mode)
{
  o.stp = mode;
  return o;
}

NewOrder lastLook(NewOrder o)
{
  o.lastLook = true;
  return o;
}

NewOrder postOnly(NewOrder o)
{
  o.postOnly = true;
  return o;
}

// `quantity` is all that is to be left of the order.
ModifyOrder amend(OrderId id, double price, double quantity, uint64_t account = 0)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = SYM;
  m.newPrice = px(price);
  m.newQty = qty(quantity);
  m.accountId = account != 0 ? account : id;
  return m;
}

CancelOrder cancel(OrderId id, uint64_t account = 0)
{
  CancelOrder c;
  c.id = id;
  c.symbol = SYM;
  c.accountId = account != 0 ? account : id;
  return c;
}

InboundCommand admin(AdminAction a) { return AdminCmd{SYM, a, {}}; }

// What the feed says about an order, one line a message. Every line names the
// size the order shows after it, except that `gone` names the last one.
using Lines = std::vector<std::string>;

std::string line(const char* what, OrderId id, double price, double shows)
{
  char s[96];
  std::snprintf(s, sizeof s, "%llu %s, %g at %g", static_cast<unsigned long long>(id), what, shows, price);
  return s;
}
std::string added(OrderId id, double price, double shows) { return line("added", id, price, shows); }
std::string filled(OrderId id, double price, double shows) { return line("filled", id, price, shows); }
std::string changed(OrderId id, double price, double shows) { return line("changed", id, price, shows); }
std::string gone(OrderId id, double price, double shows) { return line("gone", id, price, shows); }

struct Shown
{
  Side side{};
  Price price{};
  Quantity size{};
  bool operator==(const Shown&) const = default;
};
using Orders = std::map<OrderId, Shown>;

template <class Book>
Book makeBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    // 50.00 to 149.99.
    return LadderBook(LadderBook::Config{
        .basePriceRaw = px(50).raw(), .tickRaw = px(0.01).raw(), .numLevels = 10000, .maxOrders = 1024});
  }
  else
  {
    return Book{};
  }
}

// An engine and its public feed.
template <class Book>
class Feed
{
 public:
  explicit Feed(const SymbolConfig& c = cfg(), MatchPolicy policy = MatchPolicy::PriceTimeFifo)
      : md_(std::make_unique<MarketDataPublisher<>>([this](const MdMessage& m)
                                                    { on(m); }, px(0.01), SYM)),
        engine_(c, [this](const OutboundEvent& e)
                { on(e); }, makeBook<Book>(), policy)
  {
  }
  Feed(const Feed&) = delete;

  // Orders have to be paid for from the first call on.
  void fund(uint64_t account, double base, double quote)
  {
    ledger_.deposit(account, BASE, amountOf(qty(base)));
    ledger_.deposit(account, QUOTE, amountOf(Volume::fromDouble(quote)));
    engine_.setLedger(&ledger_, VENUE_ACCT);
  }

  // The messages about orders that a command causes.
  Lines send(const InboundCommand& c)
  {
    submit(c, now_);
    EXPECT_EQ(problem_, "");
    return lines_;
  }
  Lines send(OrderId about, const InboundCommand& c)
  {
    Lines out = send(c);
    const std::string id = std::to_string(about) + " ";
    std::erase_if(out, [&](const std::string& l)
                  { return !l.starts_with(id); });
    return out;
  }
  template <class... C>
  void all(const C&... c)
  {
    (send(InboundCommand{c}), ...);
  }
  // The answer of the maker to the hold taken last.
  Lines answer(OrderId about, bool accept)
  {
    const auto [id, maker] = holds_.back();
    return send(about, LastLookDecision{id, SYM, accept, {}, maker});
  }
  Lines wait(OrderId about, int64_t ns)
  {
    now_ += ns;
    TimeTick t;
    t.symbol = SYM;
    return send(about, t);
  }

  // The size the feed shows for an order; negative when it has no such order.
  double shows(OrderId id) const
  {
    const auto it = followed_.find(id);
    return it == followed_.end() || it->second.size.isZero() ? -1 : it->second.size.toDouble();
  }
  // The reason of the last refusal, of an order or of an amend.
  RejectReason refusal() const { return refusal_; }
  const std::string& problem() const { return problem_; }
  const Lines& lines() const { return lines_; }
  const std::vector<std::pair<uint64_t, uint64_t>>& holds() const { return holds_; }
  const MatchingEngine<Book>& engine() const { return engine_; }

  void submit(const InboundCommand& c, int64_t now)
  {
    lines_.clear();
    refusal_ = RejectReason::None;
    if (const auto* o = std::get_if<NewOrder>(&c); o != nullptr && !isLive(o->id))
    {
      peaks_.erase(o->id);
      outgrown_.erase(o->id);
      if (o->visibleQuantity.raw() > 0 && o->visibleQuantity < o->quantity)
      {
        peaks_[o->id] = o->visibleQuantity;
      }
    }
    engine_.submit(c, now);
    // Asked now, because a refused hold is reported after what it gave back.
    for (const auto& [id, what] : overPeak_)
    {
      fail("more than the peak: " + what);
    }
    compare();
  }

 private:
  bool isLive(OrderId id) const
  {
    bool held = false;
    engine_.forEachHold([&](const auto& h)
                        { held |= h.maker == id || h.taker == id; });
    return held || engine_.book().find(id) != nullptr;
  }

  void fail(const std::string& what)
  {
    if (problem_.empty())
    {
      problem_ = what;
    }
  }

  void on(const OutboundEvent& e)
  {
    if (const auto* h = std::get_if<FillHeld>(&e))
    {
      holds_.emplace_back(h->heldId, h->makerAccount);
    }
    else if (const auto* r = std::get_if<FillRejected>(&e))
    {
      // The book puts what a refused hold gives back on top of the size it
      // shows, which can come to more than the peak. From then on the order is
      // held to the book alone.
      for (const OrderId id : {r->makerId, r->takerId})
      {
        outgrown_.insert(id);
        overPeak_.erase(id);
      }
    }
    else if (const auto* r = std::get_if<OrderRejected>(&e))
    {
      refusal_ = r->reason;
    }
    else if (const auto* r = std::get_if<CancelRejected>(&e))
    {
      refusal_ = r->reason;
    }
    md_->onEvent(e, 0);
  }

  void on(const MdMessage& m)
  {
    const auto say = [&](const char* what)
    {
      lines_.push_back(line(what, m.id, m.price.toDouble(), m.qty.toDouble()));
      if (const auto peak = peaks_.find(m.id);
          peak != peaks_.end() && peak->second < m.qty && !outgrown_.contains(m.id))
      {
        overPeak_.try_emplace(m.id, lines_.back());
      }
    };
    const auto known = followed_.find(m.id);
    switch (m.type)
    {
      case MdType::AddOrder:
        say("added");
        followed_[m.id] = Shown{m.side, m.price, m.qty};
        prices_.insert(m.price);
        break;
      case MdType::Executed:
        say("filled");
        if (known == followed_.end())
        {
          fail("about an order the feed does not have: " + lines_.back());
          break;
        }
        // Only the reserve of an iceberg can make up for what was filled.
        if (known->second.size < m.qty && !peaks_.contains(m.id))
        {
          fail("a fill adds to the order: " + lines_.back());
        }
        known->second.size = m.qty;
        break;
      case MdType::Replace:
        say("changed");
        if (known == followed_.end())
        {
          fail("about an order the feed does not have: " + lines_.back());
          break;
        }
        known->second.price = m.price;
        known->second.size = m.qty;
        prices_.insert(m.price);
        break;
      case MdType::Cancel:
        say("gone");
        followed_.erase(m.id);
        break;
      default:
        break;
    }
  }

  static std::string text(const Orders& orders)
  {
    std::string s;
    for (const auto& [id, o] : orders)
    {
      s += line(o.side == BUY ? "buys" : "sells", id, o.price.toDouble(), o.size.toDouble()) + "; ";
    }
    return s;
  }

  // An order that last look holds whole is not in the book and stays in the
  // feed with no size, because a refusal brings it back. Any other order with
  // no size has traded.
  void compare()
  {
    std::set<OrderId> held;
    engine_.forEachHold(
        [&](const auto& h)
        {
          held.insert(h.maker);
          held.insert(h.taker);
        });
    Orders book;
    std::map<std::pair<Side, Price>, Quantity> levels;
    engine_.book().forEachOrder(
        [&](const RestingOrder& o)
        {
          book[o.id] = Shown{o.side, o.price, o.leaves};
          levels[{o.side, o.price}] += o.leaves;
        });
    Orders snapshot;
    for (const MdMessage& m : md_->snapshotAtomic().orders)
    {
      if (!m.qty.isZero() || !held.contains(m.id))
      {
        snapshot[m.id] = Shown{m.side, m.price, m.qty};
      }
    }
    std::erase_if(followed_, [&](const auto& o)
                  { return o.second.size.isZero() && !held.contains(o.first); });
    Orders messages = followed_;
    std::erase_if(messages, [](const auto& o)
                  { return o.second.size.isZero(); });
    if (messages != book)
    {
      fail("the book has " + text(book) + "the messages add up to " + text(messages));
    }
    if (snapshot != book)
    {
      fail("the book has " + text(book) + "a snapshot has " + text(snapshot));
    }
    for (const Price p : prices_)
    {
      for (const Side side : {BUY, SELL})
      {
        const auto it = levels.find({side, p});
        const Quantity in = it == levels.end() ? Quantity{} : it->second;
        const Quantity out = side == BUY ? md_->book().bidAtPrice(p) : md_->book().askAtPrice(p);
        if (in != out)
        {
          fail(std::string(side == BUY ? "bid " : "ask ") + std::to_string(p.toDouble()) + ": the book shows " +
               std::to_string(in.toDouble()) + ", the feed " + std::to_string(out.toDouble()));
        }
      }
    }
    if (md_->book().bestBid() != engine_.book().bestBid() || md_->book().bestAsk() != engine_.book().bestAsk())
    {
      fail("the feed has another best price");
    }
  }

  std::unique_ptr<MarketDataPublisher<>> md_;
  Ledger ledger_;
  int64_t now_{1};
  Lines lines_;
  std::string problem_;
  RejectReason refusal_{RejectReason::None};
  Orders followed_;                                   // from the messages alone
  std::set<Price> prices_;                            // every one the feed has named
  std::map<OrderId, Quantity> peaks_;                 // of the icebergs
  std::set<OrderId> outgrown_;                        // those a refused hold came back to
  std::map<OrderId, std::string> overPeak_;           // the first message that showed more
  std::vector<std::pair<uint64_t, uint64_t>> holds_;  // id, maker account
  MatchingEngine<Book> engine_;
};

template <class Book>
class VenueFeedAmends : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueFeedAmends, Books);

// ---- an iceberg that is amended --------------------------------------------

TYPED_TEST(VenueFeedAmends, ANewPriceMovesThePeakAndNotTheReserve)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Feed<TypeParam> f;
    f.all(limit(2, side, away(side, 1), 5));
    EXPECT_EQ(f.send(iceberg(limit(1, side, 100, 10), 2)), (Lines{added(1, 100, 2)}));
    EXPECT_EQ(f.send(amend(1, away(side, 1), 10)), (Lines{changed(1, away(side, 1), 2)}));
    EXPECT_EQ(f.send(amend(1, away(side, 2), 7)), (Lines{changed(1, away(side, 2), 2)}));
    EXPECT_EQ(f.send(amend(1, away(side, 0.5), 30)), (Lines{changed(1, away(side, 0.5), 2)}));
    EXPECT_EQ(f.send(amend(1, away(side, 0.4), 1)), (Lines{changed(1, away(side, 0.4), 1)}));
  }
}

TYPED_TEST(VenueFeedAmends, ALargerSizeGoesIntoTheReserve)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Feed<TypeParam> f;
    f.all(iceberg(limit(1, side, 100, 10), 2), limit(2, side, 100, 5));
    EXPECT_EQ(f.send(amend(1, SAME_PRICE, 15)), (Lines{changed(1, 100, 2)}));
    EXPECT_EQ(f.send(amend(1, 100, 16)), (Lines{changed(1, 100, 2)}));
  }
}

TYPED_TEST(VenueFeedAmends, ASmallerSizeComesOutOfTheReserveAndThenOutOfThePeak)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Feed<TypeParam> f;
    f.all(iceberg(limit(1, side, 100, 10), 2), limit(2, side, 100, 5));
    for (const auto& [left, shows] : {std::pair{6.0, 2.0}, {3.0, 2.0}, {2.0, 2.0}, {1.0, 1.0}, {0.5, 0.5}})
    {
      EXPECT_EQ(f.send(amend(1, SAME_PRICE, left)), (Lines{changed(1, 100, shows)}));
    }
    // The peak is still 2, and the order has that much again.
    EXPECT_EQ(f.send(amend(1, SAME_PRICE, 5)), (Lines{changed(1, 100, 2)}));
  }
}

// A peak that has traded in part stands as it is until it is used up. An amend
// that puts the order back in shows a whole one.
TYPED_TEST(VenueFeedAmends, APartOfThePeakThatIsLeftIsWhatASmallerSizeShows)
{
  Feed<TypeParam> f;
  f.all(iceberg(limit(1, SELL, 100, 10), 4));
  EXPECT_EQ(f.send(1, limit(2, BUY, 100, 3)), (Lines{filled(1, 100, 1)}));
  EXPECT_EQ(f.send(amend(1, SAME_PRICE, 5)), (Lines{changed(1, 100, 1)}));
  EXPECT_EQ(f.send(amend(1, 101, 5)), (Lines{changed(1, 101, 4)}));
}

TYPED_TEST(VenueFeedAmends, AnAuctionShowsThePeakOfAnAmendedOrderToo)
{
  Feed<TypeParam> f;
  f.all(iceberg(limit(1, BUY, 100, 10), 2), admin(AdminAction::BeginPreOpen), limit(2, SELL, 99, 3));
  EXPECT_EQ(f.send(amend(1, 101, 10)), (Lines{changed(1, 101, 2)}));
  EXPECT_EQ(f.send(amend(1, SAME_PRICE, 12)), (Lines{changed(1, 101, 2)}));
  EXPECT_EQ(f.send(amend(1, SAME_PRICE, 9)), (Lines{changed(1, 101, 2)}));
  EXPECT_EQ(f.send(amend(2, 98, 7)), (Lines{changed(2, 98, 7)}));
  // 7 of the 9 trade: three peaks and a half of the last one.
  f.all(admin(AdminAction::OpenContinuous));
  EXPECT_EQ(f.shows(1), 1);
}

TYPED_TEST(VenueFeedAmends, AnOrdinaryOrderShowsAllOfItself)
{
  Feed<TypeParam> f;
  f.all(limit(1, SELL, 100, 10), limit(2, SELL, 100, 5));
  EXPECT_EQ(f.send(amend(1, SAME_PRICE, 6)), (Lines{changed(1, 100, 6)}));
  EXPECT_EQ(f.send(amend(1, SAME_PRICE, 20)), (Lines{changed(1, 100, 20)}));
  EXPECT_EQ(f.send(amend(1, 101, 8)), (Lines{changed(1, 101, 8)}));
}

// ---- an amend that trades --------------------------------------------------

// Until it rests again the order stands in the feed where it stood, and a trade
// can only take away from what was shown there.
TYPED_TEST(VenueFeedAmends, AnIcebergThatTradesOnItsWayBackInNeverShowsMoreThanThePeak)
{
  struct Case
  {
    std::vector<double> makers;
    std::vector<double> shows;  // at the old price, after each of them
    double rests;
  };
  for (const Case& c : {Case{{3}, {2}, 2}, Case{{1, 1, 1}, {2, 2, 2}, 2}, Case{{4, 4}, {2, 2}, 2},
                        Case{{5, 4}, {2, 1}, 1}, Case{{9}, {1}, 1}, Case{{9.5}, {0.5}, 0.5}})
  {
    for (const Side side : {BUY, SELL})
    {
      SCOPED_TRACE(std::to_string(c.makers.size()) + " makers, first " + std::to_string(c.makers[0]) +
                   (side == BUY ? " buy" : " sell"));
      Feed<TypeParam> f;
      const double from = away(side, 1);
      f.all(iceberg(limit(1, side, from, 10), 2));
      OrderId id = 10;
      for (const double maker : c.makers)
      {
        f.all(limit(++id, other(side), 100, maker));
      }
      Lines expected;
      for (const double shows : c.shows)
      {
        expected.push_back(filled(1, from, shows));
      }
      expected.push_back(changed(1, 100, c.rests));
      EXPECT_EQ(f.send(1, amend(1, 100, 10)), expected);
    }
  }
}

TYPED_TEST(VenueFeedAmends, AnOrderMadeLargerThatTradesShowsTheRestOnlyWhereItRests)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Feed<TypeParam> f;
    const double from = away(side, 1);
    f.all(limit(1, side, from, 5), limit(2, other(side), 100, 3), limit(3, other(side), 100, 14));
    EXPECT_EQ(f.send(1, amend(1, 100, 20)),
              (Lines{filled(1, from, 5), filled(1, from, 3), changed(1, 100, 3)}));
  }
}

TYPED_TEST(VenueFeedAmends, AnAmendedOrderThatTradesWholeLeavesTheFeed)
{
  Feed<TypeParam> f;
  f.all(iceberg(limit(1, SELL, 101, 10), 2), limit(2, BUY, 100, 4), iceberg(limit(3, BUY, 100, 9), 1));
  const Lines lines = f.send(1, amend(1, 100, 10));
  ASSERT_FALSE(lines.empty());
  EXPECT_EQ(lines.back(), filled(1, 101, 0));
  EXPECT_EQ(f.shows(1), -1);
  EXPECT_EQ(f.shows(3), 1);
}

// A maker that refills its peak is not an order on its way back in: the feed
// shows it with the peak it puts up.
TYPED_TEST(VenueFeedAmends, ARestingIcebergStillShowsEveryRefill)
{
  Feed<TypeParam> f;
  f.all(iceberg(limit(1, SELL, 100, 7), 3));
  EXPECT_EQ(f.send(1, limit(2, BUY, 100, 2)), (Lines{filled(1, 100, 1)}));
  EXPECT_EQ(f.send(1, limit(3, BUY, 100, 1)), (Lines{filled(1, 100, 3)}));
  EXPECT_EQ(f.send(1, limit(4, BUY, 100, 3)), (Lines{filled(1, 100, 1)}));
}

TYPED_TEST(VenueFeedAmends, AnUncrossShowsEveryRefillOfBothSides)
{
  Feed<TypeParam> f;
  f.all(admin(AdminAction::BeginPreOpen), iceberg(limit(1, BUY, 101, 10), 3), iceberg(limit(2, SELL, 99, 9), 2));
  f.all(amend(1, 102, 10), amend(2, 98, 9), admin(AdminAction::OpenContinuous));
  EXPECT_EQ(f.shows(1), 1);
  EXPECT_EQ(f.shows(2), -1);
}

// ---- pegs and self-trade prevention ----------------------------------------

TYPED_TEST(VenueFeedAmends, APegThatFollowsTheMarketKeepsItsReserve)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Feed<TypeParam> f;
    f.all(limit(2, side, away(side, 1), 5));
    NewOrder peg = iceberg(limit(1, side, 0, 10), 2);
    peg.peg = side == BUY ? PegRef::Bid : PegRef::Ask;
    EXPECT_EQ(f.send(1, peg), (Lines{added(1, away(side, 1), 2)}));
    EXPECT_EQ(f.send(1, limit(3, side, away(side, 0.5), 5)), (Lines{changed(1, away(side, 0.5), 2)}));
    f.all(amend(1, SAME_PRICE, 1));
    EXPECT_EQ(f.send(1, limit(4, side, 100, 5)), (Lines{changed(1, 100, 1)}));
  }
}

TYPED_TEST(VenueFeedAmends, SelfTradePreventionTakesFromTheReserveBeforeThePeak)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Feed<TypeParam> f;
    f.all(iceberg(limit(1, side, 100, 10), 2));
    EXPECT_EQ(f.send(with(limit(2, other(side), 100, 3, 1), STPMode::Decrement)), (Lines{changed(1, 100, 2)}));
    EXPECT_EQ(f.send(with(limit(3, other(side), 100, 5, 1), STPMode::Decrement)), (Lines{changed(1, 100, 2)}));
    EXPECT_EQ(f.send(with(limit(4, other(side), 100, 1, 1), STPMode::Decrement)), (Lines{changed(1, 100, 1)}));
  }
}

TYPED_TEST(VenueFeedAmends, AnAmendedIcebergTrimmedOnItsWayBackInShowsItsPeak)
{
  Feed<TypeParam> f;
  f.all(with(iceberg(limit(1, SELL, 101, 10, 7), 2), STPMode::Decrement), limit(2, BUY, 100, 3, 7));
  EXPECT_EQ(f.send(amend(1, 100, 10, 7)), (Lines{gone(2, 100, 3), changed(1, 100, 2)}));
}

TYPED_TEST(VenueFeedAmends, AnAmendedOrderCanceledForASelfTradeLeavesTheFeed)
{
  for (const STPMode mode : {STPMode::CancelNewest, STPMode::Decrement})
  {
    Feed<TypeParam> f;
    f.all(with(iceberg(limit(1, SELL, 101, 10, 7), 2), mode), limit(2, BUY, 100, 12, 7));
    EXPECT_EQ(f.send(1, amend(1, 100, 10, 7)), (Lines{gone(1, 101, 2)}));
    EXPECT_EQ(f.shows(2), mode == STPMode::Decrement ? 2 : 12);
  }
}

TYPED_TEST(VenueFeedAmends, AnUncrossTrimsAnIcebergFromTheReserve)
{
  for (const Side side : {BUY, SELL})
  {
    for (const auto& [own, shows] : {std::pair{3.0, 2.0}, {8.0, 2.0}, {9.0, 1.0}})
    {
      SCOPED_TRACE((side == BUY ? "buy, trimmed by " : "sell, trimmed by ") + std::to_string(own));
      Feed<TypeParam> f;
      f.all(admin(AdminAction::BeginPreOpen), with(iceberg(limit(1, side, 100, 10), 2), STPMode::Decrement),
            with(limit(2, other(side), 100, own, 1), STPMode::Decrement));
      const Lines lines = f.send(1, admin(AdminAction::OpenContinuous));
      ASSERT_FALSE(lines.empty());
      EXPECT_EQ(lines.front(), changed(1, 100, 2));
      EXPECT_EQ(lines.back(), changed(1, 100, shows));
      EXPECT_EQ(f.shows(2), -1);
    }
  }
}

// ---- last look --------------------------------------------------------------

TYPED_TEST(VenueFeedAmends, ARefusedHoldBringsBackThePartOfThePeakItTook)
{
  for (const bool timeout : {false, true})
  {
    SCOPED_TRACE(timeout);
    Feed<TypeParam> f;
    f.all(lastLook(iceberg(limit(1, SELL, 100, 10), 4)));
    EXPECT_EQ(f.send(1, limit(2, BUY, 100, 3)), (Lines{filled(1, 100, 1)}));
    EXPECT_EQ(timeout ? f.wait(1, WINDOW_NS + 1) : f.answer(1, false), (Lines{changed(1, 100, 4)}));
  }
}

TYPED_TEST(VenueFeedAmends, TheFeedFollowsTheBookWhenAWholePeakWasHeld)
{
  Feed<TypeParam> f;
  f.all(lastLook(iceberg(limit(1, SELL, 100, 10), 2)));
  EXPECT_EQ(f.send(1, limit(2, BUY, 100, 2)), (Lines{filled(1, 100, 2)}));
  EXPECT_EQ(f.answer(1, false).size(), 1U);
  EXPECT_LT(f.shows(1), 10);
  // All of it held, one peak after the other: out of the book, not of the feed.
  f.all(cancel(1), cancel(2), lastLook(iceberg(limit(3, SELL, 100, 4), 2)));
  EXPECT_EQ(f.send(3, limit(4, BUY, 100, 4)), (Lines{filled(3, 100, 2), filled(3, 100, 0)}));
  EXPECT_EQ(f.shows(3), -1);
  EXPECT_EQ(f.answer(3, true), (Lines{filled(3, 100, 0)}));
  EXPECT_EQ(f.wait(3, WINDOW_NS + 1), (Lines{changed(3, 100, 2)}));
}

TYPED_TEST(VenueFeedAmends, ATakerWhoseRemainderRestsAsAnIceberg)
{
  for (const bool accept : {true, false})
  {
    SCOPED_TRACE(accept);
    Feed<TypeParam> f;
    f.all(lastLook(limit(1, SELL, 100, 3)));
    EXPECT_EQ(f.send(2, iceberg(limit(2, BUY, 100, 10), 2)), (Lines{added(2, 100, 2)}));
    const Lines lines = f.answer(2, accept);
    EXPECT_EQ(lines.size(), 1U);
    if (accept)
    {
      EXPECT_EQ(lines, (Lines{filled(2, 100, 2)}));
    }
    EXPECT_LT(f.shows(2), 10);
  }
}

TYPED_TEST(VenueFeedAmends, AnAmendOfAnIcebergThatIsHeldInPart)
{
  for (const auto& [price, left] : {std::pair{101.0, 10.0}, {SAME_PRICE, 12.0}, {SAME_PRICE, 9.0}})
  {
    SCOPED_TRACE(price);
    Feed<TypeParam> f;
    NewOrder taker = limit(2, BUY, 100, 1);
    taker.tif = TimeInForce::IOC;
    f.all(lastLook(iceberg(limit(1, SELL, 100, 10), 2)), taker);
    EXPECT_EQ(f.shows(1), 1);
    EXPECT_EQ(f.send(1, amend(1, price, left)),
              (Lines{changed(1, 100, 2), changed(1, price == SAME_PRICE ? 100 : price, 2)}));
  }
}

TYPED_TEST(VenueFeedAmends, AnAmendedIcebergThatIsHeldOnItsWayBackIn)
{
  for (const bool accept : {true, false})
  {
    SCOPED_TRACE(accept);
    Feed<TypeParam> f;
    f.all(iceberg(limit(1, SELL, 101, 10), 2), lastLook(limit(2, BUY, 100, 3)));
    EXPECT_EQ(f.send(1, amend(1, 100, 10)), (Lines{changed(1, 100, 2)}));
    f.answer(1, accept);
    EXPECT_GE(f.shows(1), 2);
    EXPECT_LT(f.shows(1), 10);
  }
}

TYPED_TEST(VenueFeedAmends, AnAmendedOrderHeldWholeShowsNothingUntilTheAnswer)
{
  for (const bool accept : {true, false})
  {
    SCOPED_TRACE(accept);
    Feed<TypeParam> f;
    f.all(limit(1, SELL, 101, 10), lastLook(limit(2, BUY, 100, 12)));
    EXPECT_EQ(f.send(1, amend(1, 100, 10)), (Lines{changed(1, 100, 0)}));
    f.answer(1, accept);
    EXPECT_EQ(f.shows(1), accept ? -1 : 10);
  }
}

// ---- an amend that is refused ----------------------------------------------

TYPED_TEST(VenueFeedAmends, AnAmendThatCannotBePaidForTakesTheOrderOut)
{
  struct Case
  {
    const char* name;
    Side side;
    double price;
    double size;
  };
  for (const Case& c : {Case{"buy at a higher price", BUY, 101, 10}, Case{"buy more", BUY, SAME_PRICE, 11},
                        Case{"sell more", SELL, SAME_PRICE, 11}, Case{"sell more elsewhere", SELL, 102, 12}})
  {
    for (const double peak : {0.0, 2.0})
    {
      for (const bool auction : {false, true})
      {
        SCOPED_TRACE(std::string(c.name) + (peak > 0 ? ", iceberg" : "") + (auction ? ", in an auction" : ""));
        Feed<TypeParam> f;
        f.fund(1, 10, 1000);
        f.fund(2, 100, 10000);
        if (auction)
        {
          f.all(admin(AdminAction::BeginPreOpen));
        }
        const NewOrder order = iceberg(limit(1, c.side, 100, 10), peak);
        f.all(order, limit(2, c.side, 100, 5));
        const double shown = peak > 0 ? peak : 10;
        EXPECT_EQ(f.send(amend(1, c.price, c.size)), (Lines{gone(1, 100, shown)}));
        EXPECT_EQ(f.refusal(), RejectReason::InsufficientFunds);
        EXPECT_EQ(f.shows(2), 5);
        // Neither the money nor the number of the order is taken any more.
        EXPECT_EQ(f.send(order), (Lines{added(1, 100, shown)}));
      }
    }
  }
}

TYPED_TEST(VenueFeedAmends, AnAmendPastThePositionLimitTakesTheOrderOut)
{
  SymbolConfig c = perpCfg();
  c.maxPositionQty = qty(10);
  for (const Side side : {BUY, SELL})
  {
    for (const double peak : {0.0, 2.0})
    {
      SCOPED_TRACE((side == BUY ? "buy, peak " : "sell, peak ") + std::to_string(peak));
      Feed<TypeParam> f(c);
      f.all(iceberg(limit(1, side, 100, 8), peak), limit(2, side, 100, 5));
      EXPECT_EQ(f.send(amend(1, away(side, 1), 11)), (Lines{gone(1, 100, peak > 0 ? peak : 8)}));
      EXPECT_EQ(f.refusal(), RejectReason::PositionLimitExceeded);
      EXPECT_EQ(f.shows(2), 5);
    }
  }
}

TYPED_TEST(VenueFeedAmends, AReduceOnlyOrderWithNothingLeftToReduceIsTakenOutByItsAmend)
{
  Feed<TypeParam> f(perpCfg());
  f.all(limit(10, SELL, 100, 5), limit(11, BUY, 100, 5, 1));
  NewOrder reduce = limit(1, SELL, 101, 5);
  reduce.reduceOnly = true;
  f.all(reduce, limit(12, BUY, 100, 5), limit(13, SELL, 100, 5, 1));
  ASSERT_EQ(f.shows(1), 5);
  EXPECT_EQ(f.send(amend(1, 102, 5)), (Lines{gone(1, 101, 5)}));
  EXPECT_EQ(f.refusal(), RejectReason::InvalidQuantity);
}

TYPED_TEST(VenueFeedAmends, APostOnlyOrderAmendedIntoTheMarketIsTakenOut)
{
  for (const Side side : {BUY, SELL})
  {
    for (const double peak : {0.0, 2.0})
    {
      SCOPED_TRACE((side == BUY ? "buy, peak " : "sell, peak ") + std::to_string(peak));
      Feed<TypeParam> f;
      const double from = away(side, 1);
      f.all(postOnly(iceberg(limit(1, side, from, 8), peak)), limit(2, side, from, 5), limit(3, other(side), 100, 4));
      EXPECT_EQ(f.send(amend(1, 100, 8)), (Lines{gone(1, from, peak > 0 ? peak : 8)}));
      EXPECT_EQ(f.refusal(), RejectReason::PostOnlyWouldCross);
      EXPECT_EQ(f.shows(2), 5);
      EXPECT_EQ(f.shows(3), 4);
    }
  }
}

// ---- a refusal that changes nothing ----------------------------------------

TYPED_TEST(VenueFeedAmends, AnAmendRefusedBeforeTheOrderIsTouchedSaysNothing)
{
  SymbolConfig c = cfg();
  c.lotSize = qty(0.5);
  c.maxOrderQty = qty(50);
  for (const auto& [m, why] :
       {std::pair{amend(1, 100.005, 10), RejectReason::TickSizeViolation},
        {amend(1, 149.5, 10), RejectReason::InvalidPrice},
        {amend(1, SAME_PRICE, 0), RejectReason::InvalidQuantity},
        {amend(1, 101, 9.75), RejectReason::LotSizeViolation},
        {amend(1, 101, 51), RejectReason::OrderTooLarge},
        {amend(1, 101, 10, 2), RejectReason::NotOrderOwner},
        {amend(9, 101, 10), RejectReason::UnknownOrder}})
  {
    SCOPED_TRACE(toString(why));
    Feed<TypeParam> f(c);
    f.all(iceberg(limit(1, SELL, 100, 10), 2));
    EXPECT_EQ(f.send(m), Lines{});
    EXPECT_EQ(f.refusal(), why);
    EXPECT_EQ(f.shows(1), 2);
  }
  Feed<TypeParam> f;
  f.all(iceberg(limit(1, SELL, 100, 10), 2), admin(AdminAction::Halt));
  EXPECT_EQ(f.send(amend(1, 101, 10)), Lines{});
  EXPECT_EQ(f.refusal(), RejectReason::Halted);
  EXPECT_EQ(f.send(cancel(9)), Lines{});
  EXPECT_EQ(f.shows(1), 2);
}

TYPED_TEST(VenueFeedAmends, ARejectedOrderWithTheNumberOfALiveOneLeavesThatOneInTheFeed)
{
  for (const double peak : {0.0, 2.0})
  {
    SCOPED_TRACE(peak);
    const double shown = peak > 0 ? peak : 10;
    Feed<TypeParam> f;
    f.all(iceberg(limit(1, SELL, 100, 10), peak), limit(2, BUY, 99, 5));
    for (const uint64_t account : {1, 5})
    {
      for (const NewOrder& o : {limit(1, SELL, 100, 10, account), limit(1, BUY, 99, 3, account),
                                limit(1, BUY, 100, 3, account), postOnly(limit(1, SELL, 101, 3, account)),
                                iceberg(limit(1, SELL, 101, 30, account), 5)})
      {
        EXPECT_EQ(f.send(o), Lines{});
        EXPECT_EQ(f.refusal(), RejectReason::DuplicateOrderId);
        EXPECT_EQ(f.shows(1), shown);
      }
      for (const NewOrder& o : {limit(1, SELL, 149.5, 10, account), limit(1, BUY, 99.005, 3, account),
                                limit(1, BUY, 100, 0, account)})
      {
        EXPECT_EQ(f.send(o), Lines{});
        EXPECT_NE(f.refusal(), RejectReason::None);
        EXPECT_EQ(f.shows(1), shown);
      }
    }
    EXPECT_EQ(f.send(1, limit(3, BUY, 100, 1)), (Lines{filled(1, 100, shown - 1)}));
  }
}

// Last look holds all of it, so the order is in the feed with no size.
TYPED_TEST(VenueFeedAmends, ARejectedOrderWithTheNumberOfAHeldOneLeavesThatOneInTheFeed)
{
  Feed<TypeParam> f;
  f.all(lastLook(limit(1, SELL, 100, 5)), limit(2, BUY, 100, 5));
  EXPECT_EQ(f.shows(1), -1);
  EXPECT_EQ(f.send(limit(1, SELL, 100, 5, 6)), Lines{});
  EXPECT_EQ(f.refusal(), RejectReason::DuplicateOrderId);
  EXPECT_EQ(f.answer(1, false), (Lines{changed(1, 100, 5)}));
}

// Some refusals name a number that is not the order's: the bid of a quote that
// was refused as a whole, or the hold nobody knows.
TYPED_TEST(VenueFeedAmends, ARefusedQuoteOrLastLookAnswerLeavesTheOrderOfThatNumberInTheFeed)
{
  Feed<TypeParam> f;
  Quote q;
  q.bidId = 1;
  q.askId = 2;
  q.symbol = SYM;
  q.accountId = 7;
  q.bidPrice = px(99);
  q.bidQty = qty(5);
  q.askPrice = px(101);
  q.askQty = qty(5);
  EXPECT_EQ(f.send(q), (Lines{added(1, 99, 5), added(2, 101, 5)}));
  Quote bad = q;
  bad.askPrice = px(149.5);
  EXPECT_EQ(f.send(bad), Lines{});
  EXPECT_EQ(f.refusal(), RejectReason::InvalidPrice);
  bad = q;
  bad.accountId = 8;
  EXPECT_EQ(f.send(bad), Lines{});
  EXPECT_EQ(f.refusal(), RejectReason::NotOrderOwner);
  EXPECT_EQ(f.send(LastLookDecision{1, SYM, false, {}, 7}), Lines{});
  EXPECT_EQ(f.refusal(), RejectReason::UnknownOrder);
  EXPECT_EQ(f.shows(1), 5);
  EXPECT_EQ(f.shows(2), 5);
}

TYPED_TEST(VenueFeedAmends, AnOrderRejectedOnEntryNeverReachesTheFeed)
{
  Feed<TypeParam> f;
  f.fund(1, 1, 100);
  f.fund(2, 100, 10000);
  f.all(limit(2, SELL, 100, 5));
  NewOrder whole = limit(4, BUY, 100, 9, 2);
  whole.tif = TimeInForce::FOK;
  for (const auto& [o, why] : {std::pair{limit(1, BUY, 99, 10), RejectReason::InsufficientFunds},
                               {postOnly(limit(3, BUY, 100, 1, 2)), RejectReason::PostOnlyWouldCross},
                               {whole, RejectReason::FillOrKillUnfulfillable}})
  {
    EXPECT_EQ(f.send(o), Lines{});
    EXPECT_EQ(f.refusal(), why);
    EXPECT_EQ(f.shows(2), 5);
  }
}

// ---- a random order flow ---------------------------------------------------

struct Profile
{
  const char* name;
  MatchPolicy policy;
  bool perp;
};

constexpr uint64_t ACCOUNTS = 5;
constexpr int64_t STEP_NS = 100;

template <class Book>
std::unique_ptr<Feed<Book>> venueOf(const Profile& p)
{
  SymbolConfig c = p.perp ? perpCfg() : cfg();
  if (p.perp)
  {
    c.maxPositionQty = qty(60);
  }
  auto f = std::make_unique<Feed<Book>>(c, p.policy);
  for (uint64_t a = 1; a <= ACCOUNTS; ++a)
  {
    f->fund(a, 200, 20000);
  }
  return f;
}

class Flow
{
 public:
  Flow(const Profile& p, uint64_t seed) : profile_(p), rng_(seed) {}

  template <class Book>
  InboundCommand next(const Feed<Book>& f)
  {
    std::vector<RestingOrder> resting;
    f.engine().book().forEachOrder([&](const RestingOrder& o)
                                   { resting.push_back(o); });
    // One command in a hundred starts an auction, which lasts ten.
    if (pick(0, 99) < (auction_ ? 10 : 1))
    {
      auction_ = !auction_;
      return admin(auction_ ? AdminAction::BeginPreOpen : AdminAction::OpenContinuous);
    }
    const int kind = pick(0, 99);
    if (kind < 12 && !f.holds().empty())
    {
      // Mostly a recent hold: old ones have been answered or timed out.
      const size_t back = static_cast<size_t>(pick(1, 4));
      const auto& [id, maker] = f.holds()[f.holds().size() - std::min(back, f.holds().size())];
      return LastLookDecision{id, SYM, pick(0, 1) == 0, {}, maker};
    }
    if (kind < 14)
    {
      TimeTick t;
      t.symbol = SYM;
      return t;
    }
    if (kind < 55 && !resting.empty())
    {
      const RestingOrder& o = resting[static_cast<size_t>(pick(0, static_cast<int>(resting.size()) - 1))];
      if (kind < 19)
      {
        return limit(o.id, o.side, 100, 3, static_cast<uint64_t>(pick(1, static_cast<int>(ACCOUNTS))));
      }
      if (kind < 27)
      {
        return cancel(o.id, o.accountId);
      }
      return amendOf(o);
    }
    return order();
  }

 private:
  int pick(int lo, int hi)
  {
    return lo + static_cast<int>(rng_() % static_cast<unsigned>(hi - lo + 1));
  }

  double near() { return 100 + 0.01 * pick(-6, 6); }

  ModifyOrder amendOf(const RestingOrder& o)
  {
    const int left = static_cast<int>((o.leaves + o.hidden).toDouble());
    ModifyOrder m = amend(o.id, SAME_PRICE, left, o.accountId);
    switch (pick(0, 9))
    {
      case 0:
        m.newPrice = o.price;
        break;
      case 1:
        m.newPrice = px(pick(0, 1) == 0 ? 100.005 : 149.5);
        break;
      case 2:
      case 3:
      case 4:
        break;
      default:  // rather into the other side than away from it
        m.newPrice = px(100 + (o.side == BUY ? 0.01 : -0.01) * pick(-4, 7));
        break;
    }
    switch (pick(0, 9))
    {
      case 0:
        m.newQty = qty(pick(0, 1) == 0 ? 300 : 70);  // more than most can pay for
        break;
      case 1:
        break;
      case 2:
      case 3:
      case 4:
      case 5:
        m.newQty = qty(left + pick(1, 9));
        break;
      default:
        m.newQty = qty(pick(1, std::max(left, 1)));
        break;
    }
    return m;
  }

  NewOrder order()
  {
    NewOrder o = limit(++lastId_, pick(0, 1) == 0 ? BUY : SELL, near(), pick(1, 9),
                       static_cast<uint64_t>(pick(1, static_cast<int>(ACCOUNTS))));
    o.stp = static_cast<STPMode>(pick(0, 4));
    if (pick(0, 9) < 4)
    {
      o.quantity = qty(pick(4, 20));
      o.visibleQuantity = qty(pick(1, 4));
    }
    switch (pick(0, 13))
    {
      case 0:
        o.tif = TimeInForce::IOC;
        break;
      case 1:
        o.type = OrderType::MARKET;
        o.tif = TimeInForce::IOC;
        break;
      case 2:
      case 3:
        o.postOnly = true;
        break;
      case 4:
        o.peg = o.side == BUY ? PegRef::Bid : PegRef::Ask;
        o.pegOffsetRaw = (o.side == BUY ? -1 : 1) * pick(0, 2) * px(0.01).raw();
        break;
      case 5:
        o.reduceOnly = profile_.perp;
        break;
      case 6:
      case 7:
      case 8:
      case 9:
        o.lastLook = profile_.policy == MatchPolicy::PriceTimeFifo;
        break;
      default:
        break;
    }
    return o;
  }

  Profile profile_;
  std::mt19937_64 rng_;
  OrderId lastId_{0};
  bool auction_{false};
};

// Depth defaults to a CI-friendly size; LRVX_FUZZ_OPS sets it per profile.
TYPED_TEST(VenueFeedAmends, TheFeedIsTheBookAfterEveryCommandOfARandomFlow)
{
  const char* env = std::getenv("LRVX_FUZZ_OPS");
  const uint64_t ops = env != nullptr ? std::strtoull(env, nullptr, 10) : 10000;
  for (const Profile& p : {Profile{"spot", MatchPolicy::PriceTimeFifo, false},
                           Profile{"perp", MatchPolicy::PriceTimeFifo, true},
                           Profile{"spot, pro rata", MatchPolicy::ProRata, false},
                           Profile{"perp, pro rata", MatchPolicy::ProRata, true}})
  {
    SCOPED_TRACE(p.name);
    const auto venue = venueOf<TypeParam>(p);
    Flow flow(p, 20261231);
    std::vector<InboundCommand> stream;
    uint64_t amended = 0;
    uint64_t traded = 0;
    uint64_t takenOut = 0;
    while (stream.size() < ops && venue->problem().empty())
    {
      stream.push_back(flow.next(*venue));
      venue->submit(stream.back(), static_cast<int64_t>(stream.size()) * STEP_NS);
      if (const auto* m = std::get_if<ModifyOrder>(&stream.back()); m != nullptr && !venue->lines().empty())
      {
        const auto says = [&](const char* what)
        {
          const std::string start = std::to_string(m->id) + " " + what;
          return std::any_of(venue->lines().begin(), venue->lines().end(), [&](const std::string& l)
                             { return l.starts_with(start); });
        };
        amended += says("changed") ? 1 : 0;
        traded += says("filled") && says("changed") ? 1 : 0;
        takenOut += says("gone") && venue->refusal() != RejectReason::None ? 1 : 0;
      }
    }
    if (!venue->problem().empty())
    {
      const auto fails = [&](const std::vector<InboundCommand>& cmds)
      {
        const auto again = venueOf<TypeParam>(p);
        int64_t now = 0;
        for (const InboundCommand& c : cmds)
        {
          again->submit(c, now += STEP_NS);
        }
        return !again->problem().empty();
      };
      fuzz::printCounterexample(fuzz::shrinkCounterexample(stream, fails));
    }
    ASSERT_EQ(venue->problem(), "") << "at command " << stream.size();
    // Or the flow says little about amends.
    EXPECT_GT(amended, ops / 10);
    EXPECT_GT(traded, ops / 250);
    EXPECT_GT(takenOut, ops / 100);
  }
}

}  // namespace

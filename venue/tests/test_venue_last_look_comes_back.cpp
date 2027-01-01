/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a refused hold gives back is the order its owner sent. It still asks before
 * it trades, still never takes if it was sent post-only, and an iceberg still shows
 * its peak and no more, however much of it was held and in however many holds.
 */
#include "lrvx-venue/journal.h"
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr uint64_t OWNER = 1;
constexpr uint64_t OTHER = 2;
constexpr OrderId ORDER = 10;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

NewOrder limit(OrderId id, Side side, double price, double quantity, uint64_t account)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(quantity);
  o.accountId = account;
  return o;
}

NewOrder firm(NewOrder o)
{
  o.lastLook = true;
  return o;
}

NewOrder ioc(NewOrder o)
{
  o.tif = TimeInForce::IOC;
  return o;
}

template <class Book>
struct Venue
{
  std::vector<OutboundEvent> ev;
  std::unique_ptr<MarketDataPublisher<>> feed = std::make_unique<MarketDataPublisher<>>(
      [](const MdMessage&) {}, px(0.01), SYM, 1);
  MatchingEngine<Book> eng;

  Venue()
      : eng(config(), [this](const OutboundEvent& e)
            { ev.push_back(e); feed->onEvent(e, 0); }, makeBook())
  {
  }

  static SymbolConfig config()
  {
    SymbolConfig c;
    c.id = SYM;
    c.tickSize = px(0.01);
    c.lastLookWindowNs = DurationNs{1'000'000'000};
    return c;
  }

  static Book makeBook()
  {
    if constexpr (std::is_same_v<Book, LadderBook>)
    {
      return Book{LadderBook::Config{0, px(0.01).raw(), 16000, 64}};
    }
    else
    {
      return Book{};
    }
  }

  std::vector<uint64_t> holds() const
  {
    std::vector<uint64_t> out;
    for (const OutboundEvent& e : ev)
    {
      if (const FillHeld* x = std::get_if<FillHeld>(&e))
      {
        out.push_back(x->heldId);
      }
    }
    return out;
  }

  void refuse(uint64_t heldId, uint64_t maker)
  {
    eng.submit(InboundCommand{LastLookDecision{heldId, SYM, false, {}, maker}}, 1);
  }

  template <class T>
  int count() const
  {
    int n = 0;
    for (const OutboundEvent& e : ev)
    {
      n += std::get_if<T>(&e) != nullptr ? 1 : 0;
    }
    return n;
  }

  // The order on the book. The feed shows what it displays, and nothing else is
  // at its price.
  std::optional<RestingOrder> order() const
  {
    const RestingOrder* r = eng.book().find(ORDER);
    if (r == nullptr)
    {
      return std::nullopt;
    }
    EXPECT_EQ(r->side == Side::BUY ? feed->book().bidAtPrice(r->price)
                                   : feed->book().askAtPrice(r->price),
              r->leaves);
    return *r;
  }
};

// Every way an order can have been sent that a book remembers.
struct Sent
{
  bool lastLook;
  bool postOnly;
  double peak;
};

std::vector<Sent> sentAs(bool aggressor)
{
  std::vector<Sent> out;
  for (const bool lastLook : {false, true})
  {
    for (const bool postOnly : {false, true})
    {
      for (const double peak : {0.0, 3.0, 20.0, -2.0})
      {
        // A post-only order never opens a hold as the aggressor, and only a
        // last-look order is held as a maker.
        if (aggressor ? !postOnly : lastLook)
        {
          out.push_back({lastLook, postOnly, peak});
        }
      }
    }
  }
  return out;
}

NewOrder as(NewOrder o, const Sent& s)
{
  o.lastLook = s.lastLook;
  o.postOnly = s.postOnly;
  o.visibleQuantity = qty(s.peak);
  return o;
}

std::string name(const Sent& s)
{
  return std::string(s.lastLook ? "last look " : "") + (s.postOnly ? "post-only " : "") + "peak " +
         std::to_string(static_cast<int>(s.peak));
}

// The same order on a venue where nobody touched it.
template <class Book>
RestingOrder untouched(const NewOrder& o)
{
  Venue<Book> v;
  v.eng.submit(o);
  return v.order().value();
}

void expectSame(const std::optional<RestingOrder>& back, const RestingOrder& sent)
{
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->price, sent.price);
  EXPECT_EQ(back->side, sent.side);
  EXPECT_EQ(back->leaves, sent.leaves);
  EXPECT_EQ(back->hidden, sent.hidden);
  EXPECT_EQ(back->peak, sent.peak);
  EXPECT_EQ(back->lastLook, sent.lastLook);
  EXPECT_EQ(back->postOnly, sent.postOnly);
  EXPECT_EQ(back->reduceOnly, sent.reduceOnly);
  EXPECT_EQ(back->clientOrderId, sent.clientOrderId);
  EXPECT_EQ(back->cumQty, sent.cumQty);
}

// The venue restarted from its own snapshot.
template <class Book>
std::unique_ptr<Venue<Book>> restarted(const Venue<Book>& live)
{
  const std::string path = lrvx::venue::test::tmpPath("last_look_comes_back") + ".snap";
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    live.eng.writeSnapshot(out);
    out.flush();
  }
  auto v = std::make_unique<Venue<Book>>();
  for (auto& [ts, cmd] : Journal::loadTimed(path))
  {
    v->eng.applySnapshotRecord(cmd, ts);
  }
  EXPECT_EQ(v->eng.stateHash(), live.eng.stateHash());
  return v;
}

}  // namespace

template <class Book>
class LastLookComesBack : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(LastLookComesBack, Books);

// The order sells 10 and is held as a maker, by takers of the given sizes.
TYPED_TEST(LastLookComesBack, AMakerIsWhatItWas)
{
  for (const Sent& s : sentAs(false))
  {
    for (const std::vector<double>& takers :
         {std::vector<double>{10}, std::vector<double>{4, 6}, std::vector<double>{2}, std::vector<double>{3, 3}})
    {
      SCOPED_TRACE(name(s) + ", " + std::to_string(takers.size()) + " takers, the first of " +
                   std::to_string(static_cast<int>(takers[0])));
      Venue<TypeParam> v;
      const NewOrder sent = as(limit(ORDER, Side::SELL, 100, 10, OWNER), s);
      v.eng.submit(sent);
      OrderId id = 1;
      for (const double q : takers)
      {
        v.eng.submit(ioc(limit(id++, Side::BUY, 100, q, OTHER)));
      }
      const std::vector<uint64_t> holds = v.holds();
      ASSERT_FALSE(holds.empty());
      for (const uint64_t held : holds)
      {
        v.refuse(held, OWNER);
        ASSERT_TRUE(v.order().has_value());
        if (s.peak == 3)
        {
          EXPECT_LE(v.order()->leaves, qty(3));
        }
      }
      expectSame(v.order(), untouched<TypeParam>(sent));
      EXPECT_EQ(v.template count<Trade>(), 0);
    }
  }
}

// The order buys 10 and is held as the aggressor, by makers of the given sizes.
TYPED_TEST(LastLookComesBack, ATakerIsWhatItWas)
{
  for (const Sent& s : sentAs(true))
  {
    for (const std::vector<double>& makers :
         {std::vector<double>{10}, std::vector<double>{4, 6}, std::vector<double>{4}, std::vector<double>{2, 6}})
    {
      SCOPED_TRACE(name(s) + ", " + std::to_string(makers.size()) + " makers, the first of " +
                   std::to_string(static_cast<int>(makers[0])));
      Venue<TypeParam> v;
      OrderId id = 1;
      for (const double q : makers)
      {
        v.eng.submit(firm(limit(id++, Side::SELL, 100, q, OTHER)));
      }
      const NewOrder sent = as(limit(ORDER, Side::BUY, 100, 10, OWNER), s);
      v.eng.submit(sent);
      const std::vector<uint64_t> holds = v.holds();
      ASSERT_EQ(holds.size(), makers.size());
      for (const uint64_t held : holds)
      {
        v.refuse(held, OTHER);
        ASSERT_TRUE(v.order().has_value());
        if (s.peak == 3)
        {
          EXPECT_LE(v.order()->leaves, qty(3));
        }
      }
      expectSame(v.order(), untouched<TypeParam>(sent));
      EXPECT_EQ(v.template count<Trade>(), 0);
    }
  }
}

// Held on both sides at once: 6 as the aggressor, then the 4 that rested.
TYPED_TEST(LastLookComesBack, AnOrderHeldOnBothSidesIsWhatItWas)
{
  for (const bool madeFirst : {false, true})
  {
    for (const double peak : {0.0, 3.0, 5.0})
    {
      SCOPED_TRACE(std::string(madeFirst ? "made" : "took") + " first, peak " + std::to_string(peak));
      Venue<TypeParam> v;
      v.eng.submit(firm(limit(1, Side::SELL, 100, 6, OTHER)));
      const NewOrder sent = as(limit(ORDER, Side::BUY, 100, 10, OWNER), {true, false, peak});
      v.eng.submit(sent);
      v.eng.submit(ioc(limit(2, Side::SELL, 100, 4, OTHER)));
      std::vector<uint64_t> holds = v.holds();
      ASSERT_GE(holds.size(), 2U);
      ASSERT_FALSE(v.order().has_value());
      if (!madeFirst)
      {
        v.refuse(holds[0], OTHER);
      }
      for (size_t i = 1; i < holds.size(); ++i)
      {
        v.refuse(holds[i], OWNER);
      }
      if (madeFirst)
      {
        v.refuse(holds[0], OTHER);
      }
      expectSame(v.order(), untouched<TypeParam>(sent));
    }
  }
}

// Held for 3 as its amend brings it back in.
TYPED_TEST(LastLookComesBack, AnAmendedOrderIsWhatItsAmendMadeIt)
{
  for (const Sent& s : sentAs(true))
  {
    SCOPED_TRACE(name(s));
    Venue<TypeParam> v;
    NewOrder sent = as(limit(ORDER, Side::SELL, 101, 10, OWNER), s);
    v.eng.submit(sent);
    v.eng.submit(firm(limit(1, Side::BUY, 100, 3, OTHER)));
    ModifyOrder m;
    m.id = ORDER;
    m.symbol = SYM;
    m.newPrice = px(100);
    m.newQty = qty(10);
    m.accountId = OWNER;
    v.eng.submit(InboundCommand{m}, 1);
    v.refuse(v.holds().at(0), OTHER);
    sent.price = px(100);
    expectSame(v.order(), untouched<TypeParam>(sent));
  }
}

// An iceberg amended down to no more than its peak is held as its amend brings it
// back in. It is still an iceberg when a later amend makes it larger.
TYPED_TEST(LastLookComesBack, AnIcebergAmendedBelowItsPeakKeepsIt)
{
  for (const double size : {2.0, 3.0})
  {
    for (const double maker : {1.0, size})
    {
      SCOPED_TRACE("amended to " + std::to_string(size) + ", held for " + std::to_string(maker));
      Venue<TypeParam> v;
      const NewOrder sent = as(limit(ORDER, Side::SELL, 101, 10, OWNER), {false, false, 3});
      v.eng.submit(sent);
      v.eng.submit(firm(limit(1, Side::BUY, 100, maker, OTHER)));
      ModifyOrder m;
      m.id = ORDER;
      m.symbol = SYM;
      m.newPrice = px(100);
      m.newQty = qty(size);
      m.accountId = OWNER;
      v.eng.submit(InboundCommand{m}, 1);
      v.refuse(v.holds().at(0), OTHER);
      ASSERT_TRUE(v.order().has_value());
      EXPECT_EQ(v.order()->leaves, qty(size));
      m.newPrice = px(101);
      m.newQty = qty(10);
      v.eng.submit(InboundCommand{m}, 1);
      expectSame(v.order(), untouched<TypeParam>(sent));
    }
  }
}

// The venue restarts while the holds are open.
TYPED_TEST(LastLookComesBack, ARestartDoesNotChangeWhatComesBack)
{
  for (const Sent& s : sentAs(false))
  {
    SCOPED_TRACE("maker, " + name(s));
    Venue<TypeParam> v;
    const NewOrder sent = as(limit(ORDER, Side::SELL, 100, 10, OWNER), s);
    v.eng.submit(sent);
    v.eng.submit(ioc(limit(1, Side::BUY, 100, 10, OTHER)));
    const auto after = restarted(v);
    for (const uint64_t held : v.holds())
    {
      after->refuse(held, OWNER);
    }
    const RestingOrder* back = after->eng.book().find(ORDER);
    ASSERT_NE(back, nullptr);
    expectSame(*back, untouched<TypeParam>(sent));
  }
  for (const Sent& s : sentAs(true))
  {
    SCOPED_TRACE("taker, " + name(s));
    Venue<TypeParam> v;
    v.eng.submit(firm(limit(1, Side::SELL, 100, 10, OTHER)));
    const NewOrder sent = as(limit(ORDER, Side::BUY, 100, 10, OWNER), s);
    v.eng.submit(sent);
    const auto after = restarted(v);
    after->refuse(v.holds().at(0), OTHER);
    const RestingOrder* back = after->eng.book().find(ORDER);
    ASSERT_NE(back, nullptr);
    expectSame(*back, untouched<TypeParam>(sent));
  }
}

// Held whole, the order is nowhere but in its holds. Venues where it was sent
// another way are not in the same state.
TYPED_TEST(LastLookComesBack, TheStateSaysHowAHeldOrderWasSent)
{
  for (const bool aggressor : {false, true})
  {
    std::map<uint64_t, std::string> states;
    for (Sent s : sentAs(aggressor))
    {
      if (s.peak != 0)
      {
        continue;
      }
      for (const double peak : {0.0, 3.0, 4.0})
      {
        s.peak = peak;
        Venue<TypeParam> v;
        const NewOrder sent = as(limit(ORDER, Side::SELL, 100, 10, OWNER), s);
        if (!aggressor)
        {
          v.eng.submit(sent);
        }
        for (OrderId id = ORDER + 1; id <= ORDER + 10; ++id)
        {
          const NewOrder one = limit(id, Side::BUY, 100, 1, OTHER);
          v.eng.submit(aggressor ? firm(one) : one);
        }
        if (aggressor)
        {
          v.eng.submit(sent);
        }
        ASSERT_EQ(v.holds().size(), 10U);
        const auto [same, isNew] = states.emplace(v.eng.stateHash(), name(s));
        EXPECT_TRUE(isNew) << name(s) << " is the same as " << same->second;
      }
    }
    EXPECT_EQ(states.size(), 6U);
  }
}

TYPED_TEST(LastLookComesBack, AReturnedTakerIsAskedBeforeItTrades)
{
  Venue<TypeParam> v;
  v.eng.submit(firm(limit(1, Side::SELL, 100, 10, OTHER)));
  v.eng.submit(firm(limit(ORDER, Side::BUY, 100, 10, OWNER)));
  v.refuse(v.holds().at(0), OTHER);
  v.ev.clear();
  v.eng.submit(ioc(limit(2, Side::SELL, 100, 4, OTHER)));
  EXPECT_EQ(v.holds().size(), 1U);
  EXPECT_EQ(v.template count<Trade>(), 0);
}

TYPED_TEST(LastLookComesBack, AReturnedPostOnlyMakerIsNotAmendedIntoATrade)
{
  Venue<TypeParam> v;
  NewOrder sent = firm(limit(ORDER, Side::SELL, 100, 10, OWNER));
  sent.postOnly = true;
  v.eng.submit(sent);
  v.eng.submit(ioc(limit(1, Side::BUY, 100, 10, OTHER)));
  v.refuse(v.holds().at(0), OWNER);
  v.eng.submit(limit(2, Side::BUY, 99, 1, OTHER));
  ModifyOrder m;
  m.id = ORDER;
  m.symbol = SYM;
  m.newPrice = px(99);
  m.newQty = qty(10);
  m.accountId = OWNER;
  v.eng.submit(InboundCommand{m}, 2);
  EXPECT_EQ(v.template count<Trade>(), 0);
}

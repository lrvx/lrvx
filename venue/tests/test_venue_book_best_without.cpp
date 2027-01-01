/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * bestWithout(side, id): the best price of a side as if one order were not
 * there. A pegged order is priced from it, so it has to be right for an order
 * anywhere in its level and for a level anywhere in the ladder.
 */
#include "lrvx-venue/matcher.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

// The ladder is 130 levels high: its occupancy bits take three words, and the
// last level is inside the third.
constexpr int kLevels = 130;
constexpr int kBottom = 0;
constexpr int kTop = kLevels - 1;
constexpr OrderId kUnknown = 999'999;

using lrvx::venue::detail::opposite;

constexpr Side kSides[] = {Side::BUY, Side::SELL};

const char* nameOf(Side s) { return s == Side::BUY ? "buy" : "sell"; }

// Levels are counted from the bottom of the ladder, 100.00 and up by 0.01.
Price at(int level) { return Price::fromRaw(Price::fromDouble(100).raw() + level * Price::fromDouble(0.01).raw()); }

// `depth` levels behind the touch, which is put in the middle of the ladder.
Price behind(Side side, int depth) { return at(side == Side::BUY ? 65 - depth : 65 + depth); }

template <class Book>
Book makeBook();
template <>
MatchingBook makeBook<MatchingBook>()
{
  return MatchingBook{};
}
template <>
LadderBook makeBook<LadderBook>()
{
  return LadderBook{LadderBook::Config{at(0).raw(), Price::fromDouble(0.01).raw(), kLevels, 256}};
}

template <class Book>
void rest(Book& book, OrderId id, Side side, Price price, double quantity = 1)
{
  RestingOrder o{id, 1, price, Quantity::fromDouble(quantity), side};
  ASSERT_EQ(book.addResting(side, o), BookAddResult::Accepted) << "order " << id;
}

using MaybePrice = std::optional<Price>;

std::string show(const MaybePrice& p) { return p ? std::to_string(p->raw()) : "none"; }

template <class Book>
class BookBestWithout : public ::testing::Test
{
};

using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(BookBestWithout, Books);

TYPED_TEST(BookBestWithout, AnEmptySideHasNoBestPrice)
{
  auto book = makeBook<TypeParam>();
  for (const Side side : kSides)
  {
    EXPECT_EQ(book.bestWithout(side, kUnknown), std::nullopt);
  }
  rest(book, 1, Side::BUY, at(10));
  EXPECT_EQ(book.bestWithout(Side::SELL, 1), std::nullopt);
  EXPECT_EQ(book.bestWithout(Side::SELL, kUnknown), std::nullopt);
}

TYPED_TEST(BookBestWithout, TheOnlyOrderOfASideLeavesNothing)
{
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    auto book = makeBook<TypeParam>();
    rest(book, 1, side, behind(side, 0));
    rest(book, 2, opposite(side), behind(opposite(side), 1));
    EXPECT_EQ(book.bestWithout(side, 1), std::nullopt);
    EXPECT_EQ(book.bestWithout(opposite(side), 2), std::nullopt);
  }
}

TYPED_TEST(BookBestWithout, AnOrderThatDoesNotDecideTheBestPriceChangesNothing)
{
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    auto book = makeBook<TypeParam>();
    rest(book, 1, side, behind(side, 0));
    rest(book, 2, side, behind(side, 3));
    rest(book, 3, side, behind(side, 3));
    rest(book, 4, opposite(side), behind(opposite(side), 2));
    const MaybePrice best = behind(side, 0);
    EXPECT_EQ(book.bestWithout(side, kUnknown), best) << "an unknown order";
    EXPECT_EQ(book.bestWithout(side, 4), best) << "an order of the other side";
    EXPECT_EQ(book.bestWithout(side, 2), best) << "an order behind the best price";
    EXPECT_EQ(book.bestWithout(side, 3), best) << "an order behind the best price";
  }
}

TYPED_TEST(BookBestWithout, ALevelWithCompanyStaysTheBestForEveryOneOfItsOrders)
{
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    auto book = makeBook<TypeParam>();
    rest(book, 1, side, behind(side, 0));
    rest(book, 2, side, behind(side, 0));
    rest(book, 3, side, behind(side, 0));
    rest(book, 4, side, behind(side, 1));
    for (OrderId id = 1; id <= 3; ++id)
    {
      EXPECT_EQ(book.bestWithout(side, id), behind(side, 0)) << "order " << id << " of the level";
    }
    // Whichever two of the three leave, the third one is alone.
    for (OrderId last = 1; last <= 3; ++last)
    {
      auto lone = makeBook<TypeParam>();
      for (OrderId id = 1; id <= 3; ++id)
      {
        rest(lone, id, side, behind(side, 0));
      }
      rest(lone, 4, side, behind(side, 1));
      for (OrderId id = 1; id <= 3; ++id)
      {
        if (id != last)
        {
          ASSERT_TRUE(lone.cancel(id).has_value());
        }
      }
      EXPECT_EQ(lone.bestWithout(side, last), behind(side, 1)) << "order " << last << " alone";
    }
  }
}

TYPED_TEST(BookBestWithout, AnOrderAloneAtTheBestPriceGivesTheNextOccupiedLevel)
{
  for (const Side side : kSides)
  {
    // The next level is a neighbour, in the next word of the bits, or two
    // words away.
    for (const int gap : {1, 2, 40, 64})
    {
      SCOPED_TRACE(std::string(nameOf(side)) + ", next level " + std::to_string(gap) + " away");
      auto book = makeBook<TypeParam>();
      rest(book, 1, side, behind(side, 0));
      rest(book, 2, side, behind(side, gap));
      EXPECT_EQ(book.bestWithout(side, 1), behind(side, gap));
      EXPECT_EQ(book.bestWithout(side, 2), behind(side, 0));
    }
  }
}

TYPED_TEST(BookBestWithout, WorksOnTheEdgeLevelsOfTheLadder)
{
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    const int bestEdge = side == Side::BUY ? kTop : kBottom;
    const int worstEdge = side == Side::BUY ? kBottom : kTop;

    auto both = makeBook<TypeParam>();
    rest(both, 1, side, at(bestEdge));
    rest(both, 2, side, at(worstEdge));
    EXPECT_EQ(both.bestWithout(side, 1), at(worstEdge));
    EXPECT_EQ(both.bestWithout(side, 2), at(bestEdge));

    for (const int edge : {bestEdge, worstEdge})
    {
      auto lone = makeBook<TypeParam>();
      rest(lone, 1, side, at(edge));
      EXPECT_EQ(lone.bestWithout(side, 1), std::nullopt) << "alone on level " << edge;
      EXPECT_EQ(lone.bestWithout(side, kUnknown), at(edge));
    }
  }
}

TYPED_TEST(BookBestWithout, SkipsLevelsThatCancelsAndFillsHaveEmptied)
{
  for (const Side side : kSides)
  {
    SCOPED_TRACE(nameOf(side));
    auto book = makeBook<TypeParam>();
    for (OrderId id = 1; id <= 5; ++id)
    {
      rest(book, id, side, behind(side, static_cast<int>(id)));
    }
    ASSERT_TRUE(book.cancel(2).has_value());
    EXPECT_EQ(book.bestWithout(side, 1), behind(side, 3)) << "after a cancel";
    book.consumeById(3, Quantity::fromDouble(1));
    ASSERT_FALSE(book.contains(3));
    EXPECT_EQ(book.bestWithout(side, 1), behind(side, 4)) << "after a fill";
    book.consumeById(1, Quantity::fromDouble(1));
    ASSERT_FALSE(book.contains(1));
    EXPECT_EQ(book.bestWithout(side, 4), behind(side, 5)) << "after a fill of the best order";
    EXPECT_EQ(book.bestWithout(side, 1), behind(side, 4)) << "the order that was filled";
    ASSERT_TRUE(book.cancel(5).has_value());
    EXPECT_EQ(book.bestWithout(side, 4), std::nullopt);
  }
}

TYPED_TEST(BookBestWithout, DoesNotChangeTheBook)
{
  auto book = makeBook<TypeParam>();
  for (const Side side : kSides)
  {
    const OrderId first = side == Side::BUY ? 1 : 11;
    rest(book, first, side, behind(side, 1), 1);
    rest(book, first + 1, side, behind(side, 2), 2);
    rest(book, first + 2, side, behind(side, 2), 3);
  }
  const auto contents = [&]
  {
    std::vector<std::pair<OrderId, int64_t>> out;
    book.forEachOrder([&](const RestingOrder& o)
                      { out.emplace_back(o.id, o.leaves.raw()); });
    return out;
  };
  const auto before = contents();
  const MaybePrice bid = book.bestBid();
  const MaybePrice ask = book.bestAsk();
  for (const Side side : kSides)
  {
    for (const OrderId id : {1, 2, 3, 11, 12, 13, 999})
    {
      (void)book.bestWithout(side, id);
    }
  }
  EXPECT_EQ(contents(), before);
  EXPECT_EQ(book.bestBid(), bid);
  EXPECT_EQ(book.bestAsk(), ask);
}

// The reference: a flat list of what rests, asked in the plainest way.
struct Model
{
  struct Order
  {
    OrderId id;
    Side side;
    int level;
    int quantity;
  };
  std::vector<Order> orders;

  MaybePrice bestWithout(Side side, OrderId id) const
  {
    std::optional<int> best;
    for (const Order& o : orders)
    {
      if (o.side == side && o.id != id &&
          (!best || (side == Side::BUY ? o.level > *best : o.level < *best)))
      {
        best = o.level;
      }
    }
    return best ? MaybePrice{at(*best)} : std::nullopt;
  }
};

TYPED_TEST(BookBestWithout, AgreesWithAPlainListOnRandomBooks)
{
  constexpr int kSeeds = 60;
  constexpr int kSteps = 400;
  int alone = 0;
  int accompanied = 0;
  int nothingLeft = 0;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed)
  {
    std::mt19937_64 rng(seed);
    const auto pick = [&](int n)
    { return static_cast<int>(rng() % static_cast<uint64_t>(n)); };
    // Some books use a few levels only, some the whole ladder, edges included.
    const int spread = seed % 3 == 0 ? 4 : seed % 3 == 1 ? 20
                                                         : kLevels;
    const int lowest = spread == kLevels ? 0 : pick(kLevels - spread);
    auto book = makeBook<TypeParam>();
    Model model;
    OrderId nextId = 1;
    for (int step = 0; step < kSteps; ++step)
    {
      const int action = pick(10);
      if (model.orders.empty() || (action < 4 && model.orders.size() < 40))
      {
        const Model::Order o{nextId++, kSides[pick(2)], lowest + pick(spread), 1 + pick(3)};
        rest(book, o.id, o.side, at(o.level), o.quantity);
        model.orders.push_back(o);
      }
      else
      {
        const size_t i = static_cast<size_t>(pick(static_cast<int>(model.orders.size())));
        const OrderId id = model.orders[i].id;
        if (action < 7)
        {
          ASSERT_TRUE(book.cancel(id).has_value());
          model.orders.erase(model.orders.begin() + static_cast<long>(i));
        }
        else
        {
          book.consumeById(id, Quantity::fromDouble(1));
          if (--model.orders[i].quantity == 0)
          {
            model.orders.erase(model.orders.begin() + static_cast<long>(i));
          }
        }
      }
      for (OrderId id = nextId > 60 ? nextId - 60 : 0; id <= nextId; ++id)
      {
        for (const Side side : kSides)
        {
          const MaybePrice expected = model.bestWithout(side, id);
          const MaybePrice actual = book.bestWithout(side, id);
          ASSERT_EQ(actual, expected)
              << "seed " << seed << ", step " << step << ", " << nameOf(side) << " without order "
              << id << ": expected " << show(expected) << ", got " << show(actual);
        }
      }
      for (const Model::Order& o : model.orders)
      {
        const MaybePrice best = model.bestWithout(o.side, kUnknown);
        const MaybePrice without = model.bestWithout(o.side, o.id);
        if (best == at(o.level))
        {
          nothingLeft += !without ? 1 : 0;
          alone += without && without != best ? 1 : 0;
          accompanied += without == best ? 1 : 0;
        }
      }
    }
  }
  EXPECT_GT(alone, 1000);
  EXPECT_GT(accompanied, 1000);
  EXPECT_GT(nothingLeft, 10);
}

}  // namespace

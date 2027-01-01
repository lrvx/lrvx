/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// PaperSide answers as the book would: two equal books, one of them swept and
// the other read through a paper side that is swept the same way.
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/paper_side.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <random>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

RestingOrder resting(OrderId id, Side s, double p, double shown, double hidden)
{
  RestingOrder o;
  o.id = id;
  o.accountId = 7;
  o.price = px(p);
  o.leaves = qty(shown);
  o.hidden = qty(hidden);
  o.peak = hidden > 0 ? qty(shown) : Quantity{};
  o.side = s;
  return o;
}

template <class Book>
Book makeBook();
template <>
MatchingBook makeBook<MatchingBook>()
{
  return MatchingBook{};
}
// The lowest and the highest price of the ladder are the first and the last of
// its levels.
template <>
LadderBook makeBook<LadderBook>()
{
  return LadderBook{LadderBook::Config{px(100).raw(), px(1).raw(), 8, 1 << 6}};
}

using Row = std::array<int64_t, 5>;
Row row(const RestingOrder& o)
{
  return {static_cast<int64_t>(o.id), o.price.raw(), o.leaves.raw(), o.hidden.raw(),
          o.peak.raw()};
}
std::vector<Row> rows(const std::vector<RestingOrder>& orders)
{
  std::vector<Row> out;
  for (const RestingOrder& o : orders)
  {
    out.push_back(row(o));
  }
  return out;
}
template <class Book>
std::vector<Row> side(const Book& book, Side s)
{
  std::vector<Row> out;
  book.forEachOrder(
      [&](const RestingOrder& o)
      {
        if (o.side == s)
        {
          out.push_back(row(o));
        }
      });
  return out;
}

}  // namespace

template <class Book>
class PaperSideOf : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(PaperSideOf, Books);

TYPED_TEST(PaperSideOf, ASweepLeavesItAsItLeavesTheBook)
{
  std::mt19937 rng(20270103);
  const auto pick = [&rng](int lo, int hi)
  { return lo + static_cast<int>(rng() % static_cast<unsigned>(hi - lo + 1)); };

  PaperSide<TypeParam> paper;  // one object for every sweep, as the matcher has
  std::vector<RestingOrder> level;
  std::vector<RestingOrder> onPaper;
  int emptied = 0;
  for (int round = 0; round < 3000; ++round)
  {
    SCOPED_TRACE(round);
    TypeParam swept = makeBook<TypeParam>();
    TypeParam read = makeBook<TypeParam>();
    const Side s = pick(0, 1) == 0 ? Side::BUY : Side::SELL;
    const Side other = s == Side::BUY ? Side::SELL : Side::BUY;
    for (int i = pick(0, 12); i > 0; --i)
    {
      const Side of = pick(0, 5) == 0 ? other : s;
      const int price = 100 + pick(0, 7);
      const int shown = pick(1, 4);
      const int some = pick(0, 1);
      const int hidden = some * pick(1, 9);
      const RestingOrder o = resting(static_cast<OrderId>(i), of, price, shown, hidden);
      ASSERT_EQ(swept.addResting(o.side, o), BookAddResult::Accepted);
      ASSERT_EQ(read.addResting(o.side, o), BookAddResult::Accepted);
    }
    const auto before = side(read, s);

    // Every order of the side, one after the other.
    std::vector<Row> walked;
    for (const RestingOrder* o = std::as_const(read).peekBest(s); o != nullptr;
         o = read.orderAfter(o->id))
    {
      walked.push_back(row(*o));
    }
    ASSERT_EQ(walked, before);

    paper.open(read, s);
    for (int step = pick(1, 40); step > 0; --step)
    {
      const RestingOrder* best = swept.peekBest(s);
      const RestingOrder* paperBest = paper.peekBest(s);
      ASSERT_EQ(best == nullptr, paperBest == nullptr);
      if (best == nullptr)
      {
        ++emptied;
        break;
      }
      ASSERT_EQ(row(*paperBest), row(*best));
      const auto part = [&](const RestingOrder& o)
      { return pick(0, 1) == 0 ? o.leaves : Quantity::fromRaw((o.leaves.raw() + 1) / 2); };
      switch (pick(0, 3))
      {
        case 0:
        {
          const OrderId id = best->id;
          swept.cancel(id);
          paper.cancel(id);
          break;
        }
        case 1:
        {
          swept.bestLevel(s, level);
          paper.bestLevel(s, onPaper);
          ASSERT_EQ(rows(onPaper), rows(level));
          for (const RestingOrder& o : level)
          {
            const int what = pick(0, 4);
            if (what == 0)
            {
              swept.cancel(o.id);
              paper.cancel(o.id);
            }
            else if (what > 1)
            {
              const Quantity by = part(o);
              swept.consumeById(o.id, by);
              paper.consumeById(o.id, by);
            }
          }
          break;
        }
        default:
        {
          const Quantity by = part(*best);
          swept.fillBest(s, by);
          paper.fillBest(s, by);
        }
      }
    }
    ASSERT_EQ(side(read, s), before);
  }
  EXPECT_GT(emptied, 100);
}

TYPED_TEST(PaperSideOf, AnOrderThatDoesNotRestHasNoneBehindIt)
{
  TypeParam book = makeBook<TypeParam>();
  EXPECT_EQ(book.orderAfter(1), nullptr);
  ASSERT_EQ(book.addResting(Side::SELL, resting(1, Side::SELL, 101, 1, 0)), BookAddResult::Accepted);
  ASSERT_EQ(book.addResting(Side::BUY, resting(2, Side::BUY, 100, 1, 0)), BookAddResult::Accepted);
  EXPECT_EQ(book.orderAfter(1), nullptr);
  EXPECT_EQ(book.orderAfter(2), nullptr);
  EXPECT_EQ(book.orderAfter(3), nullptr);
}

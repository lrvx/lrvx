/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The average entry price and the part of the cost that it leaves out. The
// expected numbers come from the whole cost, sum(price * quantity) in raws:
// the price is that divided by the quantity and rounded down, the rest is the
// remainder. This file is built a second time without a 128-bit integer, see
// tests/CMakeLists.txt.

#include "lrvx/position/average_cost.h"

#include "support/cost_model.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using lrvx::detail::AverageCost;

namespace
{

// A coin, or one unit of money or of price.
constexpr int64_t kOne = 100'000'000;
// What a price or a quantity of 9e10 is in raws.
constexpr int64_t kLargest = 9'000'000'000'000'000'000;

// The cost of a position next to the quantity, which the owner of an
// AverageCost has to keep.
struct Held
{
  AverageCost cost;
  int64_t quantity{0};

  void add(int64_t added, int64_t price)
  {
    cost.add(Quantity::fromRaw(quantity), Quantity::fromRaw(added), Price::fromRaw(price));
    quantity += added;
  }

  int64_t wouldBring(int64_t closed, int64_t exit, bool isLong = true) const
  {
    return cost
        .pnl(Quantity::fromRaw(quantity), Quantity::fromRaw(closed), Price::fromRaw(exit), isLong)
        .raw();
  }

  int64_t close(int64_t closed, int64_t exit, bool isLong = true)
  {
    const int64_t brought = wouldBring(closed, exit, isLong);
    cost.reduce(Quantity::fromRaw(quantity), Quantity::fromRaw(closed));
    quantity -= closed;
    return brought;
  }
};

// {quantity, price} of each fill.
using Fills = std::vector<std::pair<int64_t, int64_t>>;

Held heldAfter(const Fills& fills)
{
  Held held;
  for (const auto& [quantity, price] : fills)
  {
    held.add(quantity, price);
  }
  return held;
}

void expectCost(const Held& held, int64_t price, int64_t rest)
{
  EXPECT_EQ(held.cost.price.raw(), price);
  EXPECT_EQ(held.cost.rest, rest);
}

}  // namespace

TEST(AverageCostTest, TheFirstFillIsTheAverage)
{
  expectCost(heldAfter({{3 * kOne, 1234}}), 1234, 0);
}

// Every one of the thousand buys moves the average by less than a raw.
TEST(AverageCostTest, SmallBuysMoveTheAverageOfACheapCoin)
{
  constexpr int64_t million = 1'000'000 * kOne;
  Held held = heldAfter({{million, 1234}});
  for (int i = 0; i < 1000; ++i)
  {
    held.add(million, 1300);
  }

  // 1 * 1234 + 1000 * 1300 = 1001 * 1299 + 935
  expectCost(held, 1299, 935 * million);
  // 1001 * 2000 - 1301234 = 700766 raws for each million of coins
  EXPECT_EQ(held.wouldBring(held.quantity, 2000), 700'766'000'000);
  EXPECT_EQ(held.wouldBring(held.quantity, 2000, false), -700'766'000'000);
}

TEST(AverageCostTest, AWholeAverageLeavesNothingOut)
{
  Held held = heldAfter({{kOne, 100}, {kOne, 102}});
  expectCost(held, 101, 0);

  // (110 - 101) * 0.5 = 4.5 and (90 - 101) * 0.5 = -5.5, rounded toward zero.
  EXPECT_EQ(held.wouldBring(kOne / 2, 110), 4);
  EXPECT_EQ(held.wouldBring(kOne / 2, 110, false), -4);
  EXPECT_EQ(held.wouldBring(kOne / 2, 90), -5);
  EXPECT_EQ(held.wouldBring(kOne / 2, 90, false), 5);

  held.close(kOne / 2, 110);
  expectCost(held, 101, 0);
}

TEST(AverageCostTest, TheAverageIsRoundedDownWhenThePriceFalls)
{
  // 3 * 10 + 1 * 9 = 39 = 4 * 9 + 3
  Held held = heldAfter({{3, 10}, {1, 9}});
  expectCost(held, 9, 3);
  // 39 + 4 * 5 = 59 = 8 * 7 + 3
  held.add(4, 5);
  expectCost(held, 7, 3);
  // 59 + 1 * 4 = 63 = 9 * 7
  held.add(1, 4);
  expectCost(held, 7, 0);
}

TEST(AverageCostTest, FillsOfOneUnitAddUpToAWholeRaw)
{
  Held held = heldAfter({{1, 10}, {1, 11}});
  expectCost(held, 10, 1);
  held.add(1, 12);
  expectCost(held, 11, 0);
  held.add(1, 10);
  expectCost(held, 10, 3);
  held.add(1, 10);
  expectCost(held, 10, 3);
}

TEST(AverageCostTest, TheOrderOfTheFillsDoesNotMatter)
{
  Fills fills{{7, 1300}, {1, 1234}, {3, 1299}, {11, 5}, {2, 99'999}, {7, 1301}};
  std::sort(fills.begin(), fills.end());
  // 9100 + 1234 + 3897 + 55 + 199998 + 9107 = 223391 = 31 * 7206 + 5
  do
  {
    expectCost(heldAfter(fills), 7206, 5);
    ASSERT_FALSE(HasFailure());
  } while (std::next_permutation(fills.begin(), fills.end()));
}

TEST(AverageCostTest, AFillAtTheShownPriceKeepsTheRest)
{
  Held held = heldAfter({{2, 10}, {1, 12}});
  expectCost(held, 10, 2);
  held.add(5, 10);
  expectCost(held, 10, 2);
}

TEST(AverageCostTest, AFillOfNothingChangesNothing)
{
  Held held = heldAfter({{2, 10}, {1, 12}});
  held.add(0, 9);
  expectCost(held, 10, 2);
  held.add(0, 5000);
  expectCost(held, 10, 2);
}

TEST(AverageCostTest, AFillIntoAFlatPositionForgetsTheOldCost)
{
  AverageCost cost{Price::fromRaw(5), 3};
  cost.add(Quantity{}, Quantity::fromRaw(10), Price::fromRaw(7));
  EXPECT_EQ(cost.price.raw(), 7);
  EXPECT_EQ(cost.rest, 0);

  cost = {Price::fromRaw(7), 3};
  cost.add(Quantity{}, Quantity::fromRaw(10), Price::fromRaw(7));
  EXPECT_EQ(cost.price.raw(), 7);
  EXPECT_EQ(cost.rest, 0);
}

// 1 coin at 100 and half a coin at 101 have cost 150.5, half a raw more than
// 1.5 coins at the shown 100.
TEST(AverageCostTest, TheProfitIsCountedFromTheWholeCostAndRoundedTowardZero)
{
  const Held held = heldAfter({{kOne, 100}, {kOne / 2, 101}});
  expectCost(held, 100, kOne / 2);

  const std::vector<std::pair<int64_t, int64_t>> broughtAt{
      {103, 4},  // 154.5 - 150.5
      {102, 2},  // 153 - 150.5 = 2.5
      {101, 1},  // 151.5 - 150.5
      {100, 0},  // 150 - 150.5 = -0.5
      {99, -2},  // 148.5 - 150.5
      {98, -3},  // 147 - 150.5 = -3.5
      {97, -5},  // 145.5 - 150.5
  };
  for (const auto& [exit, brought] : broughtAt)
  {
    SCOPED_TRACE("exit " + std::to_string(exit));
    EXPECT_EQ(held.wouldBring(held.quantity, exit), brought);
    EXPECT_EQ(held.wouldBring(held.quantity, exit, false), -brought);
  }
}

// Three units have cost 3 * price + 1, and the one closed first takes the 1. The
// numbers on the right are exit - (price + 1).
TEST(AverageCostTest, ARestOfOneDecidesAWholeRaw)
{
  constexpr int64_t price = 2 * kOne;
  Held held = heldAfter({{2, price}, {1, price + 1}});
  expectCost(held, price, 1);

  const std::vector<std::pair<int64_t, int64_t>> broughtAt{
      {price + kOne + 1, 1},   // kOne
      {price + kOne, 0},       // kOne - 1
      {price - kOne + 2, 0},   // -kOne + 1
      {price - kOne + 1, -1},  // -kOne
  };
  for (const auto& [exit, brought] : broughtAt)
  {
    SCOPED_TRACE("exit " + std::to_string(exit));
    EXPECT_EQ(held.wouldBring(1, exit), brought);
    EXPECT_EQ(held.wouldBring(1, exit, false), -brought);
  }

  held.close(1, price + kOne);
  expectCost(held, price, 0);
  EXPECT_EQ(held.wouldBring(1, price + kOne), 1);
}

// What stays keeps its part of the rest rounded down, what leaves takes the
// other part.
TEST(AverageCostTest, APartialCloseSharesTheRestOut)
{
  // 7 units have cost 76 = 7 * 10 + 6, and 3 of them keep trunc(6 * 3 / 7) = 2.
  Held held = heldAfter({{1, 10}, {6, 11}});
  expectCost(held, 10, 6);
  held.close(4, 10);
  expectCost(held, 10, 2);

  // 3 coins have cost 301 raws of money. The one that stays keeps 100.33333333
  // of them, so two have cost 200.66666667.
  Held coins = heldAfter({{2 * kOne, 100}, {kOne, 101}});
  expectCost(coins, 100, kOne);
  EXPECT_EQ(coins.wouldBring(2 * kOne, 101), 1);
  EXPECT_EQ(coins.wouldBring(2 * kOne, 100), 0);
  EXPECT_EQ(coins.wouldBring(2 * kOne, 99), -2);
  coins.close(2 * kOne, 101);
  expectCost(coins, 100, kOne / 3);
}

TEST(AverageCostTest, ClosingTheLastUnitLeavesNothing)
{
  Held held = heldAfter({{1, 10}, {6, 11}});
  for (const int64_t rest : {5, 4, 3, 2, 1, 0, 0})
  {
    held.close(1, 10);
    expectCost(held, 10, rest);
  }
  EXPECT_EQ(held.quantity, 0);

  Held atOnce = heldAfter({{1, 10}, {6, 11}});
  atOnce.close(7, 10);
  expectCost(atOnce, 10, 0);
}

TEST(AverageCostTest, PartsBringInSumWhatOneCloseBrings)
{
  constexpr int64_t thousand = 1000 * kOne;
  for (const int64_t exit : {1100, 1250, 1400})
  {
    for (const int64_t parts : {2, 7, 1000})
    {
      SCOPED_TRACE("exit " + std::to_string(exit) + ", parts " + std::to_string(parts));
      Held held = heldAfter({{thousand, 1234}, {2 * thousand, 1300}, {thousand / 7, 1271}});
      const int64_t atOnce = held.wouldBring(held.quantity, exit);
      const int64_t part = held.quantity / parts;
      int64_t sum = 0;
      for (int64_t i = 1; i < parts; ++i)
      {
        sum += held.close(part, exit);
      }
      sum += held.close(held.quantity, exit);
      EXPECT_LE(std::abs(sum - atOnce), parts);
      EXPECT_EQ(held.cost.rest, 0);
    }
  }
}

// 1 at P, 4.5e18 - 1 at P + 1 and 4.5e18 at P + 2: over P * 9e18 that is
// 13.5e18 - 1, which is one raw of price and 4.5e18 - 1 more.
TEST(AverageCostTest, NothingIsLostInTheLargestPosition)
{
  constexpr int64_t half = kLargest / 2;
  constexpr int64_t price = kLargest - 2;
  const Held held = heldAfter({{1, price}, {half - 1, price + 1}, {half, price + 2}});
  ASSERT_EQ(held.quantity, kLargest);
  expectCost(held, price + 1, half - 1);

  // One raw up is 9e18 - 4.5e18 + 1, one down -9e18 - 4.5e18 + 1, in raws of
  // money 1e8 times less.
  EXPECT_EQ(held.wouldBring(kLargest, price + 2), 45'000'000'000);
  EXPECT_EQ(held.wouldBring(kLargest, price), -134'999'999'999);
  EXPECT_EQ(held.wouldBring(kLargest, price + 2, false), -45'000'000'000);
  EXPECT_EQ(held.wouldBring(kLargest, price, false), 134'999'999'999);

  // Two thirds stay, with trunc((4.5e18 - 1) * 2 / 3) = 3e18 - 1 of the rest.
  Held rest = held;
  rest.close(kLargest / 3, price);
  expectCost(rest, price + 1, kLargest / 3 - 1);
}

TEST(AverageCostTest, TheLargestAndTheSmallestPriceAverageExactly)
{
  // 9e18 + 1 over two units.
  const Held held = heldAfter({{1, 1}, {1, kLargest}});
  expectCost(held, kLargest / 2, 1);
  const Held falling = heldAfter({{1, kLargest}, {1, 1}});
  expectCost(falling, kLargest / 2, 1);

  // A large position hardly moves, and one unit more shows in the rest alone.
  const Held large = heldAfter({{kLargest - 1, 1}, {1, kLargest}});
  // 9e18 - 1 + 9e18 = 1 * 9e18 + 9e18 - 1
  expectCost(large, 1, kLargest - 1);
}

#if LRVX_HAS_NATIVE_INT128

namespace
{

using test_cost::FillSizes;
using test_cost::HeldCost;
using test_cost::somePrice;
using test_cost::someUpTo;
using test_cost::Wide;

// The prices of a spread are on both sides of zero, and the average is rounded
// down there as well.
std::vector<FillSizes> allSizes()
{
  std::vector<FillSizes> sizes(std::begin(test_cost::kFillSizes), std::end(test_cost::kFillSizes));
  sizes.push_back({"around zero", 40, 0, 300});
  return sizes;
}

int64_t lowestPrice(const FillSizes& sizes) { return sizes.price == 0 ? -kLargest : 1; }

}  // namespace

TEST(AverageCostModelTest, EveryNumberIsTheOneOfTheWholeCost)
{
  for (const FillSizes& sizes : allSizes())
  {
    for (uint64_t seed = 1; seed <= 200; ++seed)
    {
      SCOPED_TRACE(std::string(sizes.name) + ", seed " + std::to_string(seed));
      std::mt19937_64 rng(seed);
      Held held;
      HeldCost model;
      int closes = 0;
      int withRest = 0;
      for (int step = 0; step < 400; ++step)
      {
        const int64_t near = model.held == 0 ? sizes.price : model.average();
        const int64_t price = somePrice(rng, sizes, near, lowestPrice(sizes));
        const int64_t quantity = someUpTo(rng, sizes.quantity);
        if (model.held == 0 ||
            (rng() % 5 < 3 && model.held <= kLargest - quantity))
        {
          held.add(quantity, price);
          model.add(quantity, price);
        }
        else
        {
          const int64_t closed = rng() % 12 == 0 ? model.held : std::min(quantity, model.held);
          const Wide brought = model.wonBy(closed, price);
          // The profit has to fit into a money raw.
          if (test_cost::fitsInt64(brought * 2))
          {
            ++closes;
            withRest += model.rest() != 0 ? 1 : 0;
            ASSERT_EQ(held.wouldBring(closed, price, false), -static_cast<int64_t>(brought))
                << "step " << step;
            ASSERT_EQ(held.close(closed, price), static_cast<int64_t>(brought)) << "step " << step;
            model.close(closed);
          }
        }
        ASSERT_EQ(held.quantity, model.held) << "step " << step;
        if (model.held == 0)
        {
          ASSERT_EQ(held.cost.rest, 0) << "step " << step;
        }
        else
        {
          ASSERT_EQ(held.cost.price.raw(), model.average()) << "step " << step;
          ASSERT_EQ(held.cost.rest, model.rest()) << "step " << step;
        }
      }
      EXPECT_GT(closes, 80);
      EXPECT_GT(withRest, 40);
    }
  }
}

// The same fills shuffled, and the position closed at once or in parts.
TEST(AverageCostModelTest, NeitherTheOrderNorTheNumberOfFillsMatters)
{
  for (const FillSizes& sizes : allSizes())
  {
    std::mt19937_64 rng(2027);
    for (int round = 0; round < 2000; ++round)
    {
      SCOPED_TRACE(std::string(sizes.name) + ", round " + std::to_string(round));
      Fills fills;
      HeldCost model;
      for (uint64_t left = 2 + rng() % 30; left != 0; --left)
      {
        fills.emplace_back(someUpTo(rng, sizes.quantity / 10), somePrice(rng, sizes, sizes.price, lowestPrice(sizes)));
        model.add(fills.back().first, fills.back().second);
      }
      std::shuffle(fills.begin(), fills.end(), rng);
      Held held = heldAfter(fills);
      expectCost(held, model.average(), model.rest());

      const int64_t exit = somePrice(rng, sizes, model.average(), lowestPrice(sizes));
      const Wide atOnce = model.wonBy(model.held, exit);
      if (!test_cost::fitsInt64(atOnce * 2))
      {
        continue;
      }
      Wide sum = 0;
      int parts = 0;
      while (held.quantity != 0)
      {
        ++parts;
        sum += held.close(parts == 20 ? held.quantity : someUpTo(rng, held.quantity), exit);
      }
      const auto apart = static_cast<int64_t>(sum - atOnce);
      EXPECT_LE(std::abs(apart), parts);
      ASSERT_FALSE(HasFailure());
    }
  }
}

#endif  // LRVX_HAS_NATIVE_INT128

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
#include "lrvx/position/position_tracker.h"

#include "support/cost_model.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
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

namespace
{

// Of 1 to `most` bits, as likely few as many.
int64_t someBits(std::mt19937_64& rng, int most)
{
  const int bits = 1 + static_cast<int>(rng() % static_cast<uint64_t>(most));
  return static_cast<int64_t>(rng() >> (64 - bits));
}

int64_t eitherSign(std::mt19937_64& rng, int64_t value) { return rng() % 2 == 0 ? value : -value; }

// {quantity, price} of each lot. A short has negative quantities.
std::deque<Lot> lotsOf(const Fills& fills)
{
  std::deque<Lot> lots;
  for (const auto& [quantity, price] : fills)
  {
    lots.push_back({Quantity::fromRaw(quantity), Price::fromRaw(price)});
  }
  return lots;
}

// The same for a long and for a short.
void expectAverage(Fills fills, int64_t average)
{
  EXPECT_EQ(detail::averageOf(lotsOf(fills)).raw(), average);
  for (auto& fill : fills)
  {
    fill.first = -fill.first;
  }
  EXPECT_EQ(detail::averageOf(lotsOf(fills)).raw(), average) << "a short";
}

}  // namespace

// Every other round is small enough to work the profit out in 64 bits.
TEST(AverageCostTest, CloseIsTheProfitAndTheReductionInOne)
{
  std::mt19937_64 rng(1);
  int whole = 0;
  int parts = 0;
  int nothing = 0;
  int takenBack = 0;  // the rest makes a gain one raw smaller
  int lossesCut = 0;
  for (int round = 0; round < 100'000; ++round)
  {
    SCOPED_TRACE(round);
    const bool small = round % 2 == 0;
    const int64_t held = 1 + someBits(rng, small ? 30 : 62);
    const int64_t rest =
        rng() % 4 == 0 ? 0 : static_cast<int64_t>(rng() % static_cast<uint64_t>(held));
    const uint64_t how = rng() % 6;
    const int64_t closed =
        how == 0   ? 0
        : how == 1 ? held
                   : static_cast<int64_t>(rng() % static_cast<uint64_t>(held + 1));
    // The profit stays below 2^60.
    const int room = 86 - static_cast<int>(std::bit_width(static_cast<uint64_t>(closed)));
    const int64_t diff = eitherSign(rng, someBits(rng, small ? 30 : std::min(room, 61)));
    const int64_t price = eitherSign(rng, someBits(rng, 61));
    const bool isLong = rng() % 2 == 0;

    const AverageCost before{Price::fromRaw(price), rest};
    const Quantity heldQty = Quantity::fromRaw(held);
    const Quantity closedQty = Quantity::fromRaw(closed);
    const Price exit = Price::fromRaw(price + diff);

    AverageCost after = before;
    const int64_t brought = after.close(heldQty, closedQty, exit, isLong).raw();
    AverageCost reduced = before;
    reduced.reduce(heldQty, closedQty);
    ASSERT_EQ(before.pnl(heldQty, closedQty, exit, isLong).raw(), brought);
    ASSERT_EQ(before.rest, rest);
    ASSERT_EQ(after.price.raw(), price);
    ASSERT_EQ(after.rest, reduced.rest);

    whole += closed == held ? 1 : 0;
    nothing += closed == 0 ? 1 : 0;
    parts += closed != 0 && closed != held && rest != 0 ? 1 : 0;
    if (closed == 0)
    {
      ASSERT_EQ(brought, 0);
      ASSERT_EQ(after.rest, rest);
    }
    if (closed == held)
    {
      ASSERT_EQ(after.rest, 0);
    }
    if (small)
    {
      const int64_t stays = rest * (held - closed) / held;
      const int64_t won = (diff * closed - (rest - stays)) / Volume::Scale;
      ASSERT_EQ(after.rest, stays);
      ASSERT_EQ(brought, isLong ? won : -won);
      takenBack += won > 0 && won == diff * closed / Volume::Scale - 1 ? 1 : 0;
      lossesCut += won < 0 && (diff * closed - (rest - stays)) % Volume::Scale != 0 ? 1 : 0;
    }
  }
  EXPECT_GT(whole, 10'000);
  EXPECT_GT(nothing, 10'000);
  EXPECT_GT(parts, 10'000);
  EXPECT_GT(takenBack, 500);
  EXPECT_GT(lossesCut, 1'000);
}

TEST(AverageOfLotsTest, OneLotIsItsPrice)
{
  for (const int64_t price : {int64_t{1234}, int64_t{-1234}, int64_t{0}, kLargest, -kLargest})
  {
    SCOPED_TRACE(price);
    expectAverage({{1, price}}, price);
    expectAverage({{kLargest, price}}, price);
    EXPECT_EQ(detail::averageOf(lotsOf({{0, price}})).raw(), 0);
  }
}

TEST(AverageOfLotsTest, LotsOfNothingHaveNoAverage)
{
  EXPECT_EQ(detail::averageOf({}).raw(), 0);
  expectAverage({{0, 10}, {0, 12}}, 0);
  expectAverage({{0, kLargest}, {0, -kLargest}}, 0);
}

TEST(AverageOfLotsTest, ALotOfNothingDoesNotCount)
{
  expectAverage({{0, 1'000'000}, {3, 10}, {1, 9}}, 9);
  expectAverage({{3, 10}, {0, -1'000'000}, {1, 9}}, 9);
  // Every price is counted from that of the first lot, which is far away here.
  expectAverage({{0, kLargest}, {3, -10}, {1, -9}}, -10);
}

TEST(AverageOfLotsTest, TheAverageIsRoundedDown)
{
  // 39 / 4 and 41 / 4
  expectAverage({{3, 10}, {1, 9}}, 9);
  expectAverage({{1, 9}, {3, 10}}, 9);
  expectAverage({{3, 10}, {1, 11}}, 10);
  expectAverage({{3, -10}, {1, -9}}, -10);
  expectAverage({{1, -9}, {3, -10}}, -10);
  expectAverage({{3, -10}, {1, -11}}, -11);
  // -1 / 2 and 1 / 2
  expectAverage({{1, -3}, {1, 2}}, -1);
  expectAverage({{1, 3}, {1, -2}}, 0);
  // 30 / 3
  expectAverage({{1, 9}, {1, 10}, {1, 11}}, 10);
}

// Too far apart for the sum in 64 bits.
TEST(AverageOfLotsTest, PricesFarApartAreRoundedDownToo)
{
  constexpr int64_t half = kLargest / 2;
  expectAverage({{1, 1}, {1, kLargest}}, half);
  expectAverage({{1, kLargest}, {1, 1}}, half);
  expectAverage({{1, -1}, {1, -kLargest}}, -half - 1);
  expectAverage({{1, -kLargest}, {1, -1}}, -half - 1);
  expectAverage({{1, -kLargest}, {1, kLargest}}, 0);
  expectAverage({{1, -kLargest}, {1, kLargest - 1}}, -1);
  expectAverage({{1, kLargest}, {1, 1 - kLargest}}, 0);
}

// The largest quantity and the largest value that fit, both past the sum in 64
// bits.
TEST(AverageOfLotsTest, TheLargestLotsThatFit)
{
  constexpr int64_t half = kLargest / 2;
  expectAverage({{half, kOne}, {half, kOne - 2}}, kOne - 1);
  expectAverage({{half + 1, kOne}, {half, kOne - 2}}, kOne - 1);
  expectAverage({{half, kOne}, {half + 1, kOne - 2}}, kOne - 2);
  expectAverage({{half, -kOne}, {half, 2 - kOne}}, 1 - kOne);
  expectAverage({{half + 1, -kOne}, {half, 2 - kOne}}, -kOne);
  expectAverage({{half, -kOne}, {half + 1, 2 - kOne}}, 1 - kOne);

  // All but one unit of a whole quantity at the largest price. The unit at 1 puts
  // the average 10^-8 above a whole number, the one at -1 as far below it.
  constexpr int64_t most = Quantity::Scale - 1;
  constexpr int64_t whole = kLargest - kLargest / Quantity::Scale;
  expectAverage({{most, kLargest}, {1, 1}}, whole);
  expectAverage({{1, 1}, {most, kLargest}}, whole);
  expectAverage({{most, -kLargest}, {1, -1}}, -whole - 1);
  expectAverage({{1, -1}, {most, -kLargest}}, -whole - 1);
}

// Near 2^62 two prices a few hundred raws apart are one double, and so are two
// quantities a unit apart near 2^53. The lots are halves of 2^51, 2^52 - 2 and,
// at a price whose value still fits, of 2^52 and 2^53.
TEST(AverageOfLotsTest, ADifferenceThatADoubleDoesNotShow)
{
  constexpr int64_t top = int64_t{1} << 62;
  ASSERT_EQ(static_cast<double>(top), static_cast<double>(top + 511));
  for (const int64_t half : {int64_t{1} << 50, (int64_t{1} << 51) - 1})
  {
    SCOPED_TRACE(half);
    expectAverage({{half, top}, {half, top + 511}}, top + 255);
    expectAverage({{half, top + 511}, {half, top}}, top + 255);
    expectAverage({{half - 1, top}, {half, top + 1}}, top);
    expectAverage({{half, -top}, {half, -top - 511}}, -top - 256);
    expectAverage({{half, -top - 511}, {half, -top}}, -top - 256);
  }
  constexpr int64_t low = int64_t{1} << 35;
  for (const int64_t half : {int64_t{1} << 51, int64_t{1} << 52, (int64_t{1} << 52) + 1})
  {
    SCOPED_TRACE(half);
    expectAverage({{half, low}, {half, low + 511}}, low + 255);
    expectAverage({{half, low + 1}, {half, low}}, low);
    expectAverage({{half, -low}, {half, -low - 511}}, -low - 256);
    // One unit more or less turns a whole average into the one below it.
    expectAverage({{half, low}, {half, low + 2}}, low + 1);
    expectAverage({{half + 1, low}, {half, low + 2}}, low);
    expectAverage({{half, low}, {half + 1, low + 2}}, low + 1);
  }
}

// snapshot() adds the lots up in the other way, whatever their size. Half of
// the rounds are near the size where averageOf() turns to that way as well.
TEST(AverageOfLotsTest, EveryAverageIsTheWholeCostRoundedDown)
{
  constexpr double turn = 4611686018427387904.0;  // 2^62
  std::mt19937_64 rng(2);
  int below = 0;
  int above = 0;
  int nearTheTurn = 0;
  for (int round = 0; round < 60'000; ++round)
  {
    SCOPED_TRACE(round);
    const auto count = static_cast<int64_t>(2 + rng() % 5);
    const int64_t most = someBits(rng, 58) + 1;
    double spread = std::ldexp(1.0, static_cast<int>(rng() % 62));
    if (round % 2 == 0)
    {
      const double share = 0.5 + static_cast<double>(rng() % 1000) / 500.0;
      spread = share * turn / (static_cast<double>(most) * static_cast<double>(count) / 4.0);
    }
    const auto step = static_cast<int64_t>(std::clamp(spread, 1.0, turn / 2.0));
    const int64_t base = eitherSign(rng, someBits(rng, 61));
    const int64_t sign = rng() % 2 == 0 ? 1 : -1;
    Fills fills;
    double value = 0.0;
    double size = 0.0;
    for (int64_t i = 0; i < count; ++i)
    {
      const int64_t quantity = 1 + static_cast<int64_t>(rng() % static_cast<uint64_t>(most));
      const int64_t price =
          base + eitherSign(rng, static_cast<int64_t>(rng() % static_cast<uint64_t>(step)));
      fills.emplace_back(sign * quantity, price);
      value += static_cast<double>(quantity) * std::abs(static_cast<double>(price));
      size += static_cast<double>(quantity) *
              (1024.0 + std::abs(static_cast<double>(price - fills.front().second)));
    }
    // The value of the lots has to fit into a money raw.
    if (value / Volume::Scale > 9e18)
    {
      continue;
    }
    (size < turn ? below : above) += 1;
    nearTheTurn += size > turn / 2 && size < turn * 2 ? 1 : 0;

    PositionState state;
    state.lots = lotsOf(fills);
    const int64_t average = detail::averageOf(state.lots).raw();
    ASSERT_EQ(average, state.snapshot().avgEntryPrice.value().raw());
#if LRVX_HAS_NATIVE_INT128
    test_cost::HeldCost model;
    for (const auto& [quantity, price] : fills)
    {
      model.add(sign * quantity, price);
    }
    ASSERT_EQ(average, model.average());
#endif
  }
  EXPECT_GT(below, 5'000);
  EXPECT_GT(above, 5'000);
  EXPECT_GT(nearTheTurn, 5'000);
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

// A position of any cost, closed by any part at any price.
TEST(AverageCostModelTest, CloseTakesItsShareOfTheWholeCost)
{
  std::mt19937_64 rng(3);
  int withRest = 0;
  for (int round = 0; round < 50'000; ++round)
  {
    SCOPED_TRACE(round);
    const int64_t held = someUpTo(rng, kLargest);
    const int64_t closed =
        rng() % 8 == 0 ? held : static_cast<int64_t>(rng() % static_cast<uint64_t>(held + 1));
    const int64_t rest = static_cast<int64_t>(rng() % static_cast<uint64_t>(held));
    const int64_t price = eitherSign(rng, someBits(rng, 61));
    const int64_t exit = rng() % 2 == 0 ? price + eitherSign(rng, someBits(rng, 40))
                                        : eitherSign(rng, someBits(rng, 61));
    HeldCost model{.cost = static_cast<Wide>(price) * held + rest, .held = held};
    const Wide won = model.wonBy(closed, exit);
    if (!test_cost::fitsInt64(won * 2))
    {
      continue;
    }
    withRest += rest != 0 ? 1 : 0;
    const bool isLong = rng() % 2 == 0;
    AverageCost cost{Price::fromRaw(price), rest};
    ASSERT_EQ(cost.close(Quantity::fromRaw(held), Quantity::fromRaw(closed), Price::fromRaw(exit),
                         isLong)
                  .raw(),
              static_cast<int64_t>(isLong ? won : -won));
    model.close(closed);
    ASSERT_EQ(cost.rest, closed == held ? 0 : model.rest());
    ASSERT_EQ(cost.price.raw(), price);
  }
  EXPECT_GT(withRest, 20'000);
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

// tests/support/cost_model.h
//
// What a position has cost, for the tests of everything that reports an
// average entry price or a realized profit: one whole number of 128 bits, a
// price raw times a quantity raw, that no fill rounds.
//
// Empty on a toolchain without such a number.

#pragma once

#include "lrvx/common.h"
#include "lrvx/util/base/scale_check.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <deque>
#include <random>

#if LRVX_HAS_NATIVE_INT128

namespace lrvx::test_cost
{

using Wide = __int128;

inline bool fitsInt64(Wide value)
{
  return value == static_cast<Wide>(static_cast<int64_t>(value));
}

// One side of a book. Quantities are magnitudes, everything is in raws.
struct HeldCost
{
  Wide cost{0};
  int64_t held{0};

  void add(int64_t qty, int64_t price)
  {
    cost += static_cast<Wide>(price) * qty;
    held += qty;
  }

  // Rounded down, for a negative price as well.
  int64_t average() const
  {
    const Wide down = cost / held - (cost % held < 0 ? 1 : 0);
    return static_cast<int64_t>(down);
  }

  // The part of the cost that the average leaves out.
  int64_t rest() const { return static_cast<int64_t>(cost - static_cast<Wide>(average()) * held); }

  // What a long gets for closing that much at `exit`, rounded toward zero.
  Wide wonBy(int64_t qty, int64_t exit) const
  {
    return (static_cast<Wide>(exit) * qty - shareOf(qty)) / Volume::Scale;
  }

  void close(int64_t qty)
  {
    cost -= shareOf(qty);
    held -= qty;
  }

 private:
  Wide shareOf(int64_t qty) const
  {
    const Wide kept = static_cast<Wide>(rest()) * (held - qty) / held;
    return static_cast<Wide>(average()) * qty + rest() - kept;
  }
};

// A position that is long or short. A fill on the other side closes, and what
// is left of it after that opens.
struct PositionCost
{
  bool isLong{true};
  HeldCost lot;

  // The money raws that the fill realizes.
  int64_t fill(Side side, int64_t price, int64_t qty)
  {
    const bool buys = side == Side::BUY;
    int64_t won = 0;
    if (lot.held != 0 && buys != isLong)
    {
      const int64_t closed = qty < lot.held ? qty : lot.held;
      won = profitOf(closed, price);
      lot.close(closed);
      qty -= closed;
    }
    if (qty != 0)
    {
      if (lot.held == 0)
      {
        lot = HeldCost{};
        isLong = buys;
      }
      lot.add(qty, price);
    }
    return won;
  }

  int64_t profitOf(int64_t qty, int64_t exit) const
  {
    const auto won = static_cast<int64_t>(lot.wonBy(qty, exit));
    return isLong ? won : -won;
  }

  int64_t position() const { return isLong ? lot.held : -lot.held; }
  int64_t average() const { return lot.held == 0 ? 0 : lot.average(); }
};

// The same position kept as the lots it was bought in, for the methods that
// close the oldest or the newest of them first.
struct PositionLots
{
  bool newestFirst{false};
  bool isLong{true};
  std::deque<HeldCost> lots;

  int64_t fill(Side side, int64_t price, int64_t qty)
  {
    const bool buys = side == Side::BUY;
    int64_t won = 0;
    while (qty != 0 && !lots.empty() && buys != isLong)
    {
      HeldCost& lot = newestFirst ? lots.back() : lots.front();
      const int64_t closed = qty < lot.held ? qty : lot.held;
      won += static_cast<int64_t>(lot.wonBy(closed, price));
      lot.close(closed);
      qty -= closed;
      if (lot.held == 0)
      {
        if (newestFirst)
        {
          lots.pop_back();
        }
        else
        {
          lots.pop_front();
        }
      }
    }
    won = isLong ? won : -won;
    if (qty != 0)
    {
      isLong = buys;
      lots.emplace_back().add(qty, price);
    }
    return won;
  }

  HeldCost whole() const
  {
    HeldCost sum;
    for (const HeldCost& lot : lots)
    {
      sum.cost += lot.cost;
      sum.held += lot.held;
    }
    return sum;
  }

  int64_t position() const { return isLong ? whole().held : -whole().held; }
  int64_t average() const { return lots.empty() ? 0 : whole().average(); }
};

// How large the numbers of a run are, in raws. Small ones make every rounding
// show, large ones are what the intermediate products are sized for.
struct FillSizes
{
  const char* name;
  int64_t quantity;
  int64_t price;
  int64_t priceStep;  // how far a fill is from the average, at most
};

// What a price or a quantity of 9e10 is in raws.
inline constexpr int64_t kLargest = 9'000'000'000'000'000'000;

inline constexpr FillSizes kFillSizes[] = {
    {"units", 12, 40, 10},
    {"cheap coin", 300'000'000'000'000, 1300, 200},
    {"parts of a coin", 300'000'000, 200, 200},
    {"bitcoin", 500'000'000, 9'000'000'000'000, 500'000'000'000},
    {"large quantity", kLargest / 4, 50'000, 3'000},
    {"large price", 20, kLargest, kLargest},
};

// From 1 to `most`, as likely small as large.
inline int64_t someUpTo(std::mt19937_64& rng, int64_t most)
{
  const int bits = 1 + static_cast<int>(rng() % std::bit_width(static_cast<uint64_t>(most)));
  const int64_t limit = std::min(most, static_cast<int64_t>((uint64_t{1} << bits) - 1));
  return 1 + static_cast<int64_t>(rng() % static_cast<uint64_t>(limit));
}

inline int64_t somePrice(std::mt19937_64& rng, const FillSizes& sizes, int64_t near,
                         int64_t lowest = 1)
{
  const int64_t step = someUpTo(rng, sizes.priceStep);
  const Wide price = static_cast<Wide>(near) + (rng() % 2 == 0 ? step : -step);
  return static_cast<int64_t>(std::clamp<Wide>(price, lowest, kLargest));
}

struct CostFill
{
  Side side{};
  int64_t price{0};
  int64_t quantity{0};
};

// A fill that adds to the position, closes a part of it, all of it, or more
// than it, which turns the position around.
inline CostFill someFill(std::mt19937_64& rng, const FillSizes& sizes, const PositionCost& position)
{
  const int64_t held = position.lot.held;
  CostFill fill;
  fill.side = rng() % 2 == 0 ? Side::BUY : Side::SELL;
  fill.price = somePrice(rng, sizes, held == 0 ? sizes.price : position.average());
  fill.quantity = someUpTo(rng, sizes.quantity);
  if (held == 0)
  {
    return fill;
  }
  const Side adding = position.isLong ? Side::BUY : Side::SELL;
  const Side closing = position.isLong ? Side::SELL : Side::BUY;
  const uint64_t what = rng() % 20;
  if (what < 11 && held <= kLargest - fill.quantity)
  {
    fill.side = adding;
    return fill;
  }
  fill.side = closing;
  if (what == 19)
  {
    fill.quantity = held;
  }
  else if (what == 18 && held <= kLargest - fill.quantity)
  {
    fill.quantity += held;
  }
  else
  {
    fill.quantity = std::min(fill.quantity, held);
  }
  return fill;
}

}  // namespace lrvx::test_cost

#endif  // LRVX_HAS_NATIVE_INT128

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"
#include "lrvx/util/base/scale_check.h"

#include <cstdint>

namespace lrvx::detail
{

// The average entry price of a position, and next to it what the rounding of
// that price leaves out:
//
//   cost = price * held + rest,  0 <= rest < held,  in raw units
//
// A Price has eight decimals. An average rounded at every fill loses up to one
// of the last of them each time, and for a coin at 0.00001234 that is a tenth
// of a percent: small buys at a higher price never move such an average. With
// the rest kept, the price is the exact average rounded down once, however
// many fills it is made of.
//
// Quantities are magnitudes, for a short as well. The holder keeps the quantity
// and passes the one from before the fill.
struct AverageCost
{
  Price price{};
  int64_t rest{0};

  void add(Quantity held, Quantity added, Price at) noexcept
  {
    if (held.isZero())
    {
      price = at;
      rest = 0;
      return;
    }
    const int64_t diff = checkedSubI64(at.raw(), price.raw());
    if (diff == 0)
    {
      return;
    }
    const int64_t total = checkedAddI64(held.raw(), added.raw());
    int64_t step = mulDivI64(added.raw(), diff, total);
    int64_t left = remainderOf(added.raw(), diff, step, total);
    if (left < 0)
    {
      left += total;
      --step;
    }
    // Both are below `total`, so the sum fits an unsigned number.
    uint64_t sum = static_cast<uint64_t>(left) + static_cast<uint64_t>(rest);
    if (sum >= static_cast<uint64_t>(total))
    {
      sum -= static_cast<uint64_t>(total);
      ++step;
    }
    price = Price::fromRaw(checkedAddI64(price.raw(), step));
    rest = static_cast<int64_t>(sum);
  }

  // `closed` leaves with its share of the rest, the price stays.
  void reduce(Quantity held, Quantity closed) noexcept { rest = restAfter(held, closed); }

  // What closing that much at `exit` brings. To be asked before reduce().
  Volume pnl(Quantity held, Quantity closed, Price exit, bool isLong) const noexcept
  {
    const int64_t diff = checkedSubI64(exit.raw(), price.raw());
    int64_t won = mulDivI64(diff, closed.raw(), Volume::Scale);
    if (rest != 0)
    {
      const int64_t left = checkedSubI64(remainderOf(diff, closed.raw(), won, Volume::Scale),
                                         rest - restAfter(held, closed));
      won = checkedAddI64(won, left / Volume::Scale);
      // Rounded toward zero, as the product of a price and a quantity is.
      const int64_t tail = left % Volume::Scale;
      won -= (won > 0 && tail < 0) ? 1 : 0;
    }
    return Volume::fromRaw(isLong ? won : -won);
  }

 private:
  int64_t restAfter(Quantity held, Quantity closed) const noexcept
  {
    return rest == 0 ? 0 : mulDivI64(rest, held.raw() - closed.raw(), held.raw());
  }

  // a * b - quotient * divisor. The products are exact modulo 2^64, and the
  // difference is below the divisor.
  static int64_t remainderOf(int64_t a, int64_t b, int64_t quotient, int64_t divisor) noexcept
  {
    return static_cast<int64_t>(static_cast<uint64_t>(a) * static_cast<uint64_t>(b) -
                                static_cast<uint64_t>(quotient) * static_cast<uint64_t>(divisor));
  }
};

}  // namespace lrvx::detail

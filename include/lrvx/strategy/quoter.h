/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include "lrvx/common.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>
#include <vector>

namespace lrvx
{

struct QuoteLevel
{
  Side side;
  Price price;
  Quantity qty;
};

// Two-sided market-making quoter. Produces a ladder of bid and ask quotes
// around a fair price, with a target half-spread, a per-level step, and
// inventory skew. Skew shifts the reservation price against the current
// inventory: a long position pulls the quotes down so sells fill first, a
// short position pulls them up. The quoter only computes the desired ladder;
// the strategy reconciles it with live orders (emit / cancel / modify), using
// shouldRequote to avoid churning on moves smaller than a tolerance.
class Quoter
{
 public:
  // halfSpreadBps: half the target spread in basis points (10 means the level
  //   0 quotes sit 0.10% either side of the reservation price).
  // levels: number of price levels per side.
  // levelSize: quantity per level.
  // levelStepBps: extra offset in bps added for each level beyond the first.
  // inventorySkewBpsPerUnit: how many bps the reservation price moves per unit
  //   of inventory (signed; 0 disables skew).
  Quoter(int32_t halfSpreadBps, int levels, Quantity levelSize, int32_t levelStepBps,
         double inventorySkewBpsPerUnit = 0.0)
      : _halfSpreadBps(halfSpreadBps),
        _levels(levels),
        _levelSize(levelSize),
        _levelStepBps(levelStepBps),
        _skewBpsPerUnit(inventorySkewBpsPerUnit)
  {
  }

  // Fair price shifted against inventory. Long inventory lowers it; short
  // inventory raises it. With zero skew or zero inventory it equals fair.
  Price reservationPrice(Price fair, Quantity inventory) const
  {
    // Skew the fair price against inventory, but cap the shift so a large
    // position cannot drive the reservation price (and the ladder) negative.
    // The cap holds the reservation within [1 - kMaxSkewFraction,
    // 1 + kMaxSkewFraction] x fair regardless of inventory magnitude.
    const double rawFrac = _skewBpsPerUnit * inventory.toDouble() / 10000.0;
    const double frac = std::clamp(rawFrac, -kMaxSkewFraction, kMaxSkewFraction);
    return Price::fromDouble(fair.toDouble() * (1.0 - frac));
  }

  // The desired two-sided ladder: levels bids and levels asks, stepped out
  // from the reservation price. A quote that comes out at zero or below is
  // left out, which is what an offset of 100% or more does to a bid.
  std::vector<QuoteLevel> quotes(Price fair, Quantity inventory) const
  {
    std::vector<QuoteLevel> out;
    if (_levels <= 0)
    {
      return out;
    }
    out.reserve(static_cast<size_t>(_levels) * 2);
    const double res = reservationPrice(fair, inventory).toDouble();
    for (int i = 0; i < _levels; ++i)
    {
      const double offBps = static_cast<double>(_halfSpreadBps + i * _levelStepBps);
      const double frac = offBps / 10000.0;
      for (const auto& [side, price] :
           {std::pair{Side::BUY, res * (1.0 - frac)}, std::pair{Side::SELL, res * (1.0 + frac)}})
      {
        const Price quote = Price::fromDouble(price);
        if (quote > Price{})
        {
          out.push_back({side, quote, _levelSize});
        }
      }
    }
    return out;
  }

  // True when a resting quote should be cancel-replaced: the new price has
  // moved more than tolTicks from the old one, in ticks of tickSize, the
  // symbol's price increment (SymbolInfo::tickSize). Lets a strategy hold
  // quotes through small moves instead of churning the book.
  static bool shouldRequote(Price oldPrice, Price newPrice, Price tickSize, int64_t tolTicks)
  {
    return std::llabs(newPrice.raw() - oldPrice.raw()) > tolTicks * tickSize.raw();
  }

 private:
  // Cap on how far inventory skew may move the reservation price, as a
  // fraction of fair. Keeps the ladder positive for any inventory.
  static constexpr double kMaxSkewFraction = 0.9;

  int32_t _halfSpreadBps;
  int _levels;
  Quantity _levelSize;
  int32_t _levelStepBps;
  double _skewBpsPerUnit;
};

}  // namespace lrvx

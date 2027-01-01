/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/ledger.h"
#include "lrvx-venue/symbol_config.h"
#include "lrvx/common.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace lrvx::venue
{

// Raw units in one unit of an instrument's price and of its quantity.
struct SymbolScale
{
  int64_t price{Price::Scale};
  int64_t qty{Quantity::Scale};

  bool operator==(const SymbolScale&) const = default;
};

// What a decimal means for each instrument. The engine counts in raws at
// SymbolConfig::priceScale and qtyScale and the text protocols carry decimals,
// so everything that turns one into the other takes this table: the FIX and
// JSON codecs, FIX market data, the control panel. So does the collateral
// schedule, which puts a price on a balance. None of them has a form without
// it. A venue that set a scale on an instrument and forgot it here would sell
// 10'000 coins for every one that was ordered.
//
//   SymbolScales scales;
//   for (const SymbolConfig& c : instruments) { scales.add(c); }
//
// SymbolScales{} is the table of a venue where every instrument is at 1e8.
// Filled at startup, read-only afterwards.
class SymbolScales
{
 public:
  // Throws std::invalid_argument, and adds nothing, when the scales cannot be
  // used: a scale that is not a power of ten has no exact decimal, and the
  // ledger keeps one balance per asset, so that two instruments cannot count
  // the same coin in different units.
  SymbolScales& add(const SymbolConfig& c)
  {
    const SymbolScale s{c.priceScale, c.qtyScale};
    if (!powerOfTen(s.price) || !powerOfTen(s.qty) || !scalesValid(s.price, s.qty))
    {
      refuse(c.id, "priceScale and qtyScale must be powers of ten");
    }
    if (const auto it = symbols_.find(c.id); it != symbols_.end() && it->second != s)
    {
      refuse(c.id, "already added with another scale");
    }
    if (!c.linearPerp)
    {
      if (c.baseAsset == c.quoteAsset && s.qty != kMoneyScale)
      {
        refuse(c.id, "its base asset is also its quote asset, which is counted at 1e8");
      }
      if (!agrees(c.baseAsset, s.qty))
      {
        refuse(c.id, "another instrument counts its base asset at another scale");
      }
    }
    if (!agrees(c.quoteAsset, kMoneyScale))
    {
      refuse(c.id, "another instrument counts its quote asset at a scale other than 1e8");
    }
    symbols_.insert_or_assign(c.id, s);
    assets_.insert_or_assign(c.quoteAsset, kMoneyScale);
    if (!c.linearPerp)
    {
      assets_.insert_or_assign(c.baseAsset, s.qty);
    }
    standard_ = standard_ && s == SymbolScale{};
    return *this;
  }

  // 1e8 for an instrument nobody added.
  SymbolScale of(SymbolId symbol) const noexcept
  {
    const auto it = symbols_.find(symbol);
    return it == symbols_.end() ? SymbolScale{} : it->second;
  }

  // The scale of a ledger balance: a coin is counted in the quantity units of
  // the instrument it is the base of, money at kMoneyScale.
  int64_t ofAsset(AssetId asset) const noexcept
  {
    const auto it = assets_.find(asset);
    return it == assets_.end() ? kMoneyScale : it->second;
  }

  // No instrument has a scale of its own.
  bool standard() const noexcept { return standard_; }

 private:
  static bool powerOfTen(int64_t v) noexcept
  {
    while (v > 1 && v % 10 == 0)
    {
      v /= 10;
    }
    return v == 1;
  }

  bool agrees(AssetId asset, int64_t scale) const noexcept
  {
    const auto it = assets_.find(asset);
    return it == assets_.end() || it->second == scale;
  }

  [[noreturn]] static void refuse(SymbolId symbol, const char* why)
  {
    throw std::invalid_argument("SymbolScales: instrument " + std::to_string(symbol) + ": " + why);
  }

  std::unordered_map<SymbolId, SymbolScale> symbols_;
  std::unordered_map<AssetId, int64_t> assets_;
  bool standard_{true};
};

}  // namespace lrvx::venue

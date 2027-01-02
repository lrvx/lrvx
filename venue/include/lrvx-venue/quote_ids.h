/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/messages.h"

#include <cstdint>
#include <limits>

namespace lrvx::venue
{

// The order ids a FIX ladder rests under. MassQuote names no order id and
// QuoteCancel names nothing at all, so both are derived from (account, symbol):
// one block of 2*kQuoteLadderLevels ids per pair, the bid block and then the
// ask block. The codec derives them, and the engine keeps every other account
// out of them (onNew, onQuote, onQuoteLadder): an order that took one first
// would take that level away from the maker.
//
// The fold is positional, so each field has a width: Symbol keeps the 32 bits
// SymbolId has, Account gets 24 -- 16,777,216 accounts on one venue. A pair
// outside that is refused, never folded modulo anything: wrapping is how two
// makers end up sharing one ladder.
inline constexpr uint64_t kQuoteAccountLimit = 1ULL << 24;

namespace quoteid
{
inline constexpr uint64_t kBlock = 2ULL * kQuoteLadderLevels;
// Keeps the blocks above the ids a client would assign by hand.
inline constexpr uint64_t kMarker = 0x51'00000000ULL;  // 'Q'
inline constexpr uint64_t kSymbolBits = 32;
static_assert((((kQuoteAccountLimit - 1) << kSymbolBits) | 0xFFFFFFFFULL) <=
                  (std::numeric_limits<uint64_t>::max() - kMarker) / kBlock,
              "the widest pair in range must still fit above the marker without wrapping");
}  // namespace quoteid

constexpr bool quoteIdBlockInRange(uint64_t accountId) noexcept
{
  return accountId < kQuoteAccountLimit;
}

// Defined for an account quoteIdBlockInRange accepts. Account in the high bits,
// symbol in the low 32, one block width per pair: injective over the whole
// range, and the blocks tile it.
constexpr OrderId quoteLadderIdBase(uint64_t accountId, SymbolId symbol) noexcept
{
  return static_cast<OrderId>(
      quoteid::kMarker +
      (((accountId << quoteid::kSymbolBits) | static_cast<uint64_t>(symbol)) * quoteid::kBlock));
}

// Whether `id` lies in the block of an account other than `accountId` on
// `symbol`. An id below the marker wraps, and comes out above the last block:
// the quotient is then at least 2^60 - kMarker / kBlock - 1.
constexpr bool quoteIdOfAnother(OrderId id, uint64_t accountId, SymbolId symbol) noexcept
{
  const uint64_t pair = (static_cast<uint64_t>(id) - quoteid::kMarker) / quoteid::kBlock;
  const uint64_t owner = pair >> quoteid::kSymbolBits;
  return static_cast<SymbolId>(pair) == symbol && owner != accountId && quoteIdBlockInRange(owner);
}
static_assert(!quoteIdOfAnother(0, 0, static_cast<SymbolId>((0 - quoteid::kMarker) / quoteid::kBlock)) &&
                  !quoteIdOfAnother(quoteid::kMarker - 1, 0, std::numeric_limits<SymbolId>::max()),
              "an id below the marker is in no block");

}  // namespace lrvx::venue

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/messages.h"

#include <cstdint>
#include <vector>

namespace lrvx::venue::test
{

// The Quotes a ladder stands for, built the way a submitter would have built
// them before the command existed: one per slot of the id block, the live
// ones carrying the rung and the rest carrying nothing on either side.
inline std::vector<Quote> asQuotes(const QuoteLadder& l, uint8_t slots = kQuoteLadderLevels)
{
  std::vector<Quote> v;
  for (uint8_t i = 0; i < slots; ++i)
  {
    Quote q;
    q.bidId = l.bidIdBase + i;
    q.askId = l.askIdBase + i;
    q.symbol = l.symbol;
    if (i < quoteLadderLiveLevels(l))
    {
      q.bidPrice = l.level[i].bidPrice;
      q.bidQty = l.level[i].bidQty;
      q.askPrice = l.level[i].askPrice;
      q.askQty = l.level[i].askQty;
    }
    q.accountId = l.accountId;
    q.session = l.session;
    q.stp = l.stp;
    q.lastLook = l.lastLook;
    q.postOnly = l.postOnly;
    q.reduceOnly = l.reduceOnly;
    q.tif = l.tif;
    q.visibleQuantity = l.visibleQuantity;
    q.expiryNs = l.expiryNs;
    q.clientOrderId = l.clientOrderId;
    v.push_back(q);
  }
  return v;
}

}  // namespace lrvx::venue::test

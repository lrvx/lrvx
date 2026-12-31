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

namespace lrvx::venue
{

inline uint64_t mix(uint64_t h, uint64_t v) noexcept
{
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

// Fold an outbound event into the determinism digest. Every field that can
// differ between two legal runs and that affects settlement, risk, or a
// client-visible report is mixed in -- so a real divergence (e.g. flipped taker
// side, a fill at a different price, ADL vs a plain force-close) changes the
// hash and is caught by the reproducibility/differential tests. The ONLY things
// intentionally excluded are values not carried by the event itself (wall-clock,
// pointers); if a field is on the struct, it is hashed.
inline uint64_t hashEvent(uint64_t h, const OutboundEvent& e) noexcept
{
  if (const auto* x = std::get_if<OrderAccepted>(&e))
  {
    h = mix(h, 1);
    h = mix(h, x->id);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->side));
    h = mix(h, static_cast<uint64_t>(x->price.raw()));
    h = mix(h, static_cast<uint64_t>(x->leavesQty.raw()));
    h = mix(h, x->restingOnBook ? 1U : 0U);
    h = mix(h, static_cast<uint64_t>(x->displayQty.raw()));
    h = mix(h, x->account);
    if (x->clientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);  // only when given: an order without one hashes as before
    }
    if (!x->cumQty.isZero())
    {
      // Only when the accept follows a fill (a triggered stop or a
      // crossing new order that partially filled itself before resting) --
      // the common accept-with-nothing-filled-yet case hashes as before.
      h = mix(h, static_cast<uint64_t>(x->cumQty.raw()));
    }
  }
  else if (const auto* x = std::get_if<OrderRejected>(&e))
  {
    h = mix(h, 2);
    h = mix(h, x->id);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->reason));
    h = mix(h, x->account);
    if (x->clientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);  // only when given: an order without one hashes as before
    }
    if (!x->cumQty.isZero())
    {
      // Only when the rejected order actually printed a fill first
      // (a post-cross reject) -- the overwhelming common case, a pre-trade
      // reject, hashes exactly as it did before cumQty existed.
      h = mix(h, static_cast<uint64_t>(x->cumQty.raw()));
    }
    if (x->wasReplace)
    {
      h = mix(h, 0xC19U);  // only when an amend took the order off the book
    }
  }
  else if (const auto* x = std::get_if<CancelRejected>(&e))
  {
    h = mix(h, 0xC17U);
    h = mix(h, static_cast<uint64_t>(x->id));
    h = mix(h, static_cast<uint64_t>(x->symbol));
    h = mix(h, static_cast<uint64_t>(x->reason));
    h = mix(h, x->account);
    h = mix(h, x->wasReplace ? 1U : 0U);
    // Only when the request named the order by a clientOrderId or brought one.
    if (x->clientOrderId != 0 || x->origClientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);
      h = mix(h, x->origClientOrderId);
    }
  }
  else if (const auto* x = std::get_if<Trade>(&e))
  {
    h = mix(h, 3);
    h = mix(h, x->tradeId);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->price.raw()));
    h = mix(h, static_cast<uint64_t>(x->quantity.raw()));
    h = mix(h, x->makerId);
    h = mix(h, x->takerId);
    h = mix(h, static_cast<uint64_t>(x->takerSide));
    h = mix(h, x->makerAccount);
    h = mix(h, x->takerAccount);
  }
  else if (const auto* x = std::get_if<OrderExecuted>(&e))
  {
    h = mix(h, 4);
    h = mix(h, x->id);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->lastQty.raw()));
    h = mix(h, static_cast<uint64_t>(x->leavesQty.raw()));
    h = mix(h, x->aggressor ? 1U : 0U);
    h = mix(h, x->complete ? 1U : 0U);
    h = mix(h, static_cast<uint64_t>(x->lastPx.raw()));
    h = mix(h, static_cast<uint64_t>(x->displayLeaves.raw()));
    h = mix(h, x->account);
    if (x->clientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);  // only when given: an order without one hashes as before
    }
    if (!x->cumQty.isZero())
    {
      // An execution report always follows a real fill, so cumQty is
      // near-never actually 0 here -- guarded anyway, same convention as
      // every other appended field on this digest.
      h = mix(h, static_cast<uint64_t>(x->cumQty.raw()));
    }
  }
  else if (const auto* x = std::get_if<OrderCanceled>(&e))
  {
    h = mix(h, 5);
    h = mix(h, x->id);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->reason));
    h = mix(h, x->account);
    if (x->clientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);  // only when given: an order without one hashes as before
    }
    if (!x->leavesQty.isZero())
    {
      // Guarded the same way every other appended field on this
      // digest is, but not actually a no-op case here -- a cancel always
      // kills a positive residual (an order already at 0 has nothing left
      // to cancel; it would have gone out as a completing OrderExecuted
      // instead), so this fires on effectively every real OrderCanceled.
      // Every golden scenario that exercises a cancel gets a new digest;
      // see the PR's golden-table diff for which ones that is.
      h = mix(h, static_cast<uint64_t>(x->leavesQty.raw()));
    }
    if (!x->cumQty.isZero())
    {
      // Unlike leavesQty, this one IS usually a no-op: most canceled orders
      // never filled at all while resting, so most scenarios keep their
      // digest unchanged.
      h = mix(h, static_cast<uint64_t>(x->cumQty.raw()));
    }
    if (x->requestClientOrderId != 0)
    {
      h = mix(h, 0xC22U);  // only for a cancel its owner asked for under a name
      h = mix(h, x->requestClientOrderId);
    }
  }
  else if (const auto* x = std::get_if<OrderModified>(&e))
  {
    h = mix(h, 6);
    h = mix(h, x->id);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->price.raw()));
    h = mix(h, static_cast<uint64_t>(x->leavesQty.raw()));
    h = mix(h, x->priorityKept ? 1U : 0U);
    h = mix(h, x->account);
    if (x->clientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);  // only when given: an order without one hashes as before
    }
    if (!x->cumQty.isZero())
    {
      // 0 whenever the order has never filled -- most reprices/resizes.
      h = mix(h, static_cast<uint64_t>(x->cumQty.raw()));
    }
    if (x->displayLeaves != x->leavesQty)
    {
      h = mix(h, 0xC20U);  // only for an order that hides a part
      h = mix(h, static_cast<uint64_t>(x->displayLeaves.raw()));
    }
    if (x->origClientOrderId != 0)
    {
      h = mix(h, 0xC21U);  // only when the amend changed the name
      h = mix(h, x->origClientOrderId);
    }
  }
  else if (const auto* x = std::get_if<OrderTriggered>(&e))
  {
    h = mix(h, 7);
    h = mix(h, x->id);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->refPrice.raw()));
    h = mix(h, x->account);
  }
  else if (const auto* x = std::get_if<FillHeld>(&e))
  {
    h = mix(h, 8);
    h = mix(h, x->heldId);
    h = mix(h, x->symbol);
    h = mix(h, x->makerId);
    h = mix(h, x->takerId);
    h = mix(h, static_cast<uint64_t>(x->price.raw()));
    h = mix(h, static_cast<uint64_t>(x->qty.raw()));
    h = mix(h, static_cast<uint64_t>(x->makerDisplayAfter.raw()));
    h = mix(h, x->makerAccount);
    h = mix(h, x->takerAccount);
    h = mix(h, static_cast<uint64_t>(x->takerSide));
    if (x->clientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);  // only when given: an order without one hashes as before
    }
    if (!x->cumQty.isZero())
    {
      // 0 unless the taker already had a confirmed fill earlier in the
      // same sweep before this hold opened.
      h = mix(h, static_cast<uint64_t>(x->cumQty.raw()));
    }
  }
  else if (const auto* x = std::get_if<FillRejected>(&e))
  {
    h = mix(h, 9);
    h = mix(h, x->heldId);
    h = mix(h, x->symbol);
    h = mix(h, x->takerId);
    h = mix(h, x->makerId);
    h = mix(h, static_cast<uint64_t>(x->price.raw()));
    h = mix(h, static_cast<uint64_t>(x->qty.raw()));
    h = mix(h, x->takerAccount);
    h = mix(h, x->makerAccount);
    if (x->clientOrderId != 0)
    {
      h = mix(h, x->clientOrderId);  // only when given: an order without one hashes as before
    }
    if (!x->cumQty.isZero())
    {
      // Same value FillHeld reported when this hold opened.
      h = mix(h, static_cast<uint64_t>(x->cumQty.raw()));
    }
  }
  else if (const auto* x = std::get_if<MmpTriggered>(&e))
  {
    h = mix(h, 10);
    h = mix(h, x->accountId);
    h = mix(h, x->symbol);
  }
  else if (const auto* x = std::get_if<FeeCharged>(&e))
  {
    h = mix(h, 11);
    h = mix(h, x->id);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->fee.raw()));
    h = mix(h, x->maker ? 1U : 0U);
    h = mix(h, x->account);
  }
  else if (const auto* x = std::get_if<Liquidation>(&e))
  {
    h = mix(h, 12);
    h = mix(h, x->account);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->qty.raw()));
    h = mix(h, static_cast<uint64_t>(x->price.raw()));
    h = mix(h, x->bankrupt ? 1U : 0U);
    h = mix(h, x->adl ? 1U : 0U);
  }
  else if (const auto* x = std::get_if<BalanceUpdate>(&e))
  {
    h = mix(h, 13);
    h = mix(h, x->account);
    h = mix(h, x->asset);
    h = mix(h, static_cast<uint64_t>(x->availableRaw));
    h = mix(h, static_cast<uint64_t>(x->reservedRaw));
    h = mix(h, static_cast<uint64_t>(x->reason));
  }
  else if (const auto* x = std::get_if<TradingStatusChanged>(&e))
  {
    h = mix(h, 14);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->status));
    h = mix(h, static_cast<uint64_t>(x->reason));
    h = mix(h, static_cast<uint64_t>(x->untilNs));  // sequencer-ts deadline: reproducible
  }
  else if (const auto* x = std::get_if<DerivativesUpdated>(&e))
  {
    h = mix(h, 15);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->mark.raw()));
    h = mix(h, static_cast<uint64_t>(x->fundingRateRaw));
    h = mix(h, static_cast<uint64_t>(x->nextFundingNs.raw()));
    h = mix(h, static_cast<uint64_t>(x->openInterest.raw()));
  }
  else if (const auto* x = std::get_if<PositionAdjusted>(&e))
  {
    h = mix(h, 16);
    h = mix(h, x->account);
    h = mix(h, x->symbol);
    h = mix(h, static_cast<uint64_t>(x->qtyDeltaRaw));
    h = mix(h, static_cast<uint64_t>(x->qtyAfterRaw));
    h = mix(h, static_cast<uint64_t>(x->entryAfterRaw));
    h = mix(h, static_cast<uint64_t>(x->reason));
    // The note is part of the correction, not decoration: a replay that
    // reproduced a different reason text would be a different history.
    for (size_t i = 0; i < kAdjustNoteLen; ++i)
    {
      h = mix(h, static_cast<uint64_t>(static_cast<unsigned char>(x->note[i])));
    }
  }
  // A new OutboundEvent alternative that is not hashed here is invisible to
  // every replay-equivalence test in the suite: they would keep agreeing while
  // the streams differed.
  static_assert(std::variant_size_v<OutboundEvent> == 17,
                "new OutboundEvent alternative: hash it above, or a replay that produced a "
                "different stream would still compare equal");
  return h;
}

}  // namespace lrvx::venue

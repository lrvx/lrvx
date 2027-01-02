/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

// MatchingEngine<Book>: two-sided market-maker quotes and market-maker protection.
//
// Included only from lrvx-venue/matching_engine.h, which declares every member
// defined here. Including it directly gives a fragment with no class to attach
// to, so the include is refused rather than left to fail on the first method.
#ifndef LRVX_VENUE_MATCHING_ENGINE_INL
#error "lrvx-venue/engine/quote_mmp.inl is a fragment of lrvx-venue/matching_engine.h; include that instead"
#endif

namespace lrvx::venue
{

// Market-maker protection: if `qtyLimit` is filled for `account` within
// `windowNs`, all its resting orders are pulled.
template <class Book>
void MatchingEngine<Book>::setMmp(uint64_t account, Quantity qtyLimit, DurationNs windowNs)
{
  mmp_.configure(account, qtyLimit, windowNs);
}

template <class Book>
void MatchingEngine<Book>::onQuote(const Quote& q)
{
  if (q.symbol != cfg_.id)
  {
    sink_(OrderRejected{q.bidId, q.symbol, RejectReason::UnknownSymbol, q.accountId,
                        q.clientOrderId});
    return;
  }
  if (quoteIdTaken(q.bidId, q.accountId) || quoteIdTaken(q.askId, q.accountId))
  {
    sink_(OrderRejected{q.bidId, q.symbol, RejectReason::DuplicateOrderId, q.accountId,
                        q.clientOrderId});
    return;
  }
  applyQuote(q, /*clOrdIdChecked=*/false);
}

// A market maker's whole set of levels on one symbol, replaced in one command.
//
// Every rung goes through applyQuote, which is the Quote path itself and not a
// copy of it: a ladder of K rungs does what K Quotes with the same parameters
// do, in the same order, down to the ids the legs are given and the events
// that leave. The loop runs the full block rather than only the live rungs,
// because the rungs past the live ones are quotes with no quantity on either
// side -- which is how a ladder that got shorter takes down the levels it
// stopped naming. On a level nothing rests at, such a rung cancels nothing
// and publishes nothing.
//
// The clientOrderId is deduplicated ONCE, for the ladder as a whole, for the
// reason a Quote registers it once for its two legs: a ladder is one
// submission naming 2K children, not K submissions, and checking it per rung
// would make the ladder refuse its own second level.
template <class Book>
void MatchingEngine<Book>::onQuoteLadder(const QuoteLadder& l)
{
  if (l.symbol != cfg_.id)
  {
    sink_(OrderRejected{l.bidIdBase, l.symbol, RejectReason::UnknownSymbol, l.accountId,
                        l.clientOrderId});
    return;
  }
  // A side is half a block wide, so its two ends say whether any rung is in the
  // block of another account.
  constexpr OrderId kLastRung = kQuoteLadderLevels - 1;
  if (quoteIdTaken(l.bidIdBase, l.accountId) ||
      quoteIdTaken(l.bidIdBase + kLastRung, l.accountId) ||
      quoteIdTaken(l.askIdBase, l.accountId) ||
      quoteIdTaken(l.askIdBase + kLastRung, l.accountId))
  {
    sink_(OrderRejected{l.bidIdBase, l.symbol, RejectReason::DuplicateOrderId, l.accountId,
                        l.clientOrderId});
    return;
  }
  if (clOrdIdDuplicate(l.accountId, l.clientOrderId))
  {
    sink_(OrderRejected{l.bidIdBase, l.symbol, RejectReason::DuplicateClientOrderId, l.accountId,
                        l.clientOrderId});
    return;
  }
  for (uint8_t i = 0; i < kQuoteLadderLevels; ++i)
  {
    applyQuote(engine::QuoteLadderLegs::at(l, i), /*clOrdIdChecked=*/true);
  }
}

// What is wrong with a quote whatever the book and the account look like: a leg
// the submitter may not send, a price or a size the instrument does not take,
// an id that is not free. onNew refuses such a leg too, but by then the quote it
// replaces is gone.
//
// The size of a reduce-only leg is the position's when the position cuts it, so
// the one the quote gave is not read then. Everything else about the leg is.
//
// Not here is what depends on the moment: a post-only leg that would cross, a
// leg the position or the collateral does not cover, the open-order cap, an
// external risk owner's answer. Those refuse one leg, and the other is quoted:
// a maker at its position limit goes on moving the side that reduces it, and a
// post-only quote that met the market does not leave its old prices standing.
template <class Book>
RejectReason MatchingEngine<Book>::quoteRefusal(const std::array<NewOrder, 2>& legs, uint8_t n)
{
  if (n == 2 && legs[0].id == legs[1].id)
  {
    return RejectReason::DuplicateOrderId;
  }
  int64_t luldLo = 0;
  int64_t luldHi = 0;
  const bool banded = !session_.auction() && luldBand(luldLo, luldHi);
  for (uint8_t i = 0; i < n; ++i)
  {
    const NewOrder& leg = legs[i];
    if (const RejectReason r = admissionGate(leg); r != RejectReason::None)
    {
      credit_.countAdmissionReject();
      return r;
    }
    Quantity size = leg.quantity;
    if (cfg_.linearPerp && leg.reduceOnly)
    {
      NewOrder sized = leg;
      (void)perpRiskGate(sized);
      size = sized.quantity;
    }
    const bool cut = size != leg.quantity;
    if (cut && leg.lastLook && matcher_.policy() == MatchPolicy::ProRata)
    {
      return RejectReason::LastLookUnsupported;
    }
    if (const RejectReason r = cut ? peakRefusal(leg.visibleQuantity, size) : RejectReason::None;
        r != RejectReason::None)
    {
      return r;
    }
    if (const RejectReason r = cut ? priceRefusal(leg.price) : validateTerms(leg);
        r != RejectReason::None)
    {
      return r;
    }
    // Under an id that is not free is the order this leg replaces. A stop is
    // not one: a quote does not replace it.
    if (stops_.contains(leg.id))
    {
      return RejectReason::DuplicateOrderId;
    }
    if (banded && (leg.side == Side::BUY ? luldHi < leg.price.raw() : leg.price.raw() < luldLo))
    {
      return RejectReason::LuldBreach;
    }
  }
  return RejectReason::None;
}

// The quote path both commands run. `clOrdIdChecked` is true for a ladder's
// rungs only: the ladder registered the name once, above, before any rung was
// built.
template <class Book>
void MatchingEngine<Book>::applyQuote(const Quote& q, bool clOrdIdChecked)
{
  if (admissionDenies(q.accountId, AdmissionDeny::DenyQuote))
  {
    credit_.countAdmissionReject();
    sink_(OrderRejected{q.bidId, q.symbol, RejectReason::QuoteNotPermitted, q.accountId});
    return;
  }
  // A quote replaces the orders its two ids name, so each id is a cancel
  // command in disguise and answers to the same ownership rule. Refuse the
  // whole quote rather than half of it: a maker that gets one side replaced
  // and the other refused is quoting a book it did not ask for.
  if (ownershipRefused(q.bidId, q.accountId) || ownershipRefused(q.askId, q.accountId))
  {
    sink_(OrderRejected{q.bidId, q.symbol, RejectReason::NotOrderOwner, q.accountId});
    return;
  }
  // clientOrderId dedup for the quote AS A WHOLE, registered once, before
  // either leg is built: a quote is one submission naming two children, not
  // two submissions, so it consumes one dedup slot. Checking it per-leg
  // through onNew would make the quote refuse its own second leg -- the
  // first leg's insert would already be sitting in `cur` by the time the
  // second one asked. A genuine resend (this account replaying the same
  // clOrdId) is still refused, same as any other duplicate, and the prior
  // quote is left resting untouched.
  if (!clOrdIdChecked && clOrdIdDuplicate(q.accountId, q.clientOrderId))
  {
    sink_(OrderRejected{q.bidId, q.symbol, RejectReason::DuplicateClientOrderId, q.accountId,
                        q.clientOrderId});
    return;
  }
  // The instrument's own state, asked BEFORE anything is pulled. A quote is a
  // replace: it cancels what the two ids name and submits two new legs, and
  // onNew refuses those legs on exactly this gate. Reading it only there left
  // the maker with an empty book on a halted or closed instrument -- its
  // quotes pulled, both replacements refused, and no way to put them back
  // until the instrument trades again. Refused whole, like every other
  // whole-quote refusal above.
  //
  // Delisting is not one of these in practice: that transition cancels the
  // whole book by design (SessionEffect::CancelBookAfter), so there is nothing
  // left for the quote to protect. It is refused here anyway, for the same
  // reason the other two are -- the legs would be refused below.
  //
  // A quote that places nothing is a cancel, and a cancel is taken in every
  // state: a maker must be able to leave a book it cannot trade in.
  const bool places = q.bidQty.raw() > 0 || q.askQty.raw() > 0;
  if (const RejectReason r = places ? instrumentStateRefusal() : RejectReason::None;
      r != RejectReason::None)
  {
    sink_(OrderRejected{q.bidId, q.symbol, r, q.accountId, q.clientOrderId});
    return;
  }
  // What the quote asks for, read off it once: the bid leg, then the ask
  // leg, each carrying every field the quote carried (engine::QuoteLegs).
  std::array<NewOrder, 2> legs;
  const uint8_t n = engine::QuoteLegs::build(q, cfg_.id, legs);
  const uint32_t asked = termsVersion_;
  if (const RejectReason r = quoteRefusal(legs, n); r != RejectReason::None)
  {
    sink_(OrderRejected{q.bidId, q.symbol, r, q.accountId, q.clientOrderId});
    if (r == RejectReason::LuldBreach)
    {
      tripLuldHalt();  // as a single order out of the band does
    }
    return;
  }
  rejectHoldsFor(q.bidId);  // a replaced quote may carry open holds
  rejectHoldsFor(q.askId);
  if (auto ro = book_.cancel(q.bidId))
  {
    releaseReservation(q.bidId);
    forgetOrder(q.bidId);
    sink_(OrderCanceled{q.bidId, cfg_.id, CancelReason::UserRequested, ro->accountId,
                        ro->clientOrderId, ro->leaves + ro->hidden, ro->cumQty});
  }
  if (auto ro = book_.cancel(q.askId))
  {
    releaseReservation(q.askId);
    forgetOrder(q.askId);
    sink_(OrderCanceled{q.askId, cfg_.id, CancelReason::UserRequested, ro->accountId,
                        ro->clientOrderId, ro->leaves + ro->hidden, ro->cumQty});
  }
  // The dedup slot was consumed above, for the quote as a whole, so neither
  // leg asks for one of its own. The terms were checked above too, but the size
  // of a reduce-only leg is the position's, and the other leg can move that; and
  // a listener may answer a report with a command that changes the limits.
  for (uint8_t i = 0; i < n; ++i)
  {
    onNew(legs[i], /*clOrdIdChecked=*/true,
          /*termsChecked=*/termsVersion_ == asked && !(cfg_.linearPerp && legs[i].reduceOnly));
  }
}

template <class Book>
void MatchingEngine<Book>::onTradeObserved(const Trade& t)
{
  // Hot path: skip the per-trade hash lookups entirely unless MMP or OCO is
  // actually in use (the common case is neither).
  if (mmp_.armed())
  {
    mmpAdd(t.makerAccount, t.quantity);
    mmpAdd(t.takerAccount, t.quantity);
  }
  // OCO: a fill on either side wins its group; sibling cancellation is deferred
  // to after matching (processOco) so we never mutate the book mid-match.
  if (!oco_.empty())
  {
    oco_.noteFill(t.makerId, t.takerId);
  }
}

template <class Book>
void MatchingEngine<Book>::mmpAdd(uint64_t account, Quantity qty)
{
  mmp_.add(account, qty, now_);
}

template <class Book>
void MatchingEngine<Book>::mmpEnforce()
{
  for (uint64_t acc : mmp_.breached())
  {
    cancelAllForAccount(acc);
    mmp_.rearm(acc);
    sink_(MmpTriggered{acc, cfg_.id});
  }
  mmp_.clearBreached();
}

}  // namespace lrvx::venue

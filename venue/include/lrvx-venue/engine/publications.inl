/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

// MatchingEngine<Book>: instrument-wide publications and per-account resting-order tracking.
//
// The state and the formatting live in engine::Publications
// (lrvx-venue/engine/publications.h); what stays here is the engine's side of
// it -- the calls that need the book, the matcher, the ledger or the session
// state, forwarding to the component for the sink and the index.
//
// The trading-status publication is NOT here: it moved next to the state it
// reports, in engine/session.inl.
//
// Included only from lrvx-venue/matching_engine.h, which declares every member
// defined here. Including it directly gives a fragment with no class to attach
// to, so the include is refused rather than left to fail on the first method.
#ifndef LRVX_VENUE_MATCHING_ENGINE_INL
#error "lrvx-venue/engine/publications.inl is a fragment of lrvx-venue/matching_engine.h; include that instead"
#endif

namespace lrvx::venue
{

// Firm-group STP: register an account under a firm/group id so self-trade
// prevention fires across all of a firm's accounts, not just the same account
// (group 0 removes the membership). Runtime mutations MUST arrive as the
// sequenced SetStpGroup command (journaled, snapshot-carried, hashed) --
// this direct setter is for pre-start() wiring and the recovery path.
template <class Book>
void MatchingEngine<Book>::setStpGroup(uint64_t account, uint64_t group)
{
  matcher_.setStpGroup(account, group);
}

// Emit the derivatives layer the engine knows: the mark it was just given,
// the last funding rate it applied, the next funding boundary of the
// configured schedule and the live open interest.
template <class Book>
void MatchingEngine<Book>::publishDerivatives(Price mark)
{
  pub_.publishDerivatives(mark, clearing_.fundingRateRaw(), nextFundingNs(), openInterest());
}

// Owner of a live tracked order (0 if unknown) -- read BEFORE forgetOrder so
// async cancel events can be routed to the owner's session.
template <class Book>
uint64_t MatchingEngine<Book>::ownerOf(OrderId id) const noexcept
{
  return pub_.ownerOf(id);
}

// Self-trade-prevention mode recorded for an order, or None if it asked for
// none. Reading it back is how a re-entering order keeps the control it was
// admitted with.
template <class Book>
STPMode MatchingEngine<Book>::stpOf(OrderId id) const
{
  return stp_.modeOf(id);
}

// Self-trade-prevention scope: the firm group if the account is in one, else
// the account itself. Read off the matcher's table so the two can never
// disagree about who counts as the same trader.
template <class Book>
uint64_t MatchingEngine<Book>::stpScope(uint64_t account) const
{
  return StpState::scopeOf(matcher_.stpGroups(), account);
}

// Cancel one leg of a self-matching auction pair, with the same discipline
// every other engine-side cancel follows: free the reservation, drop the
// tracking, tell the owner.
template <class Book>
void MatchingEngine<Book>::cancelForStp(OrderId id, uint64_t account)
{
  const auto ro = book_.cancel(id);
  releaseReservation(id);
  forgetOrder(id);
  pub_.publishCanceled(id, CancelReason::SelfTradePrevention, account, ro ? ro->clientOrderId : 0,
                       ro ? ro->leaves + ro->hidden : Quantity{}, ro ? ro->cumQty : Quantity{});
}

// Trim one leg by the overlapping quantity without printing. A leg trimmed
// to nothing is canceled outright, which is also what keeps the uncross loop
// making progress.
template <class Book>
void MatchingEngine<Book>::decrementForStp(OrderId id, Quantity by)
{
  const RestingOrder* r = book_.find(id);
  if (r == nullptr)
  {
    return;
  }
  const RestingOrder before = *r;
  // Displayed peak plus hidden reserve: the auction decrement measures what
  // the order holds, exactly as the continuous one does.
  const int64_t fromRaw = before.leaves.raw() + before.hidden.raw();
  const int64_t toRaw = fromRaw - by.raw();
  if (toRaw <= 0)
  {
    cancelForStp(id, before.accountId);
    return;
  }
  const Quantity trimmedTo = Quantity::fromRaw(toRaw);
  book_.reduceTotal(id, trimmedTo);
  releaseReservationPro(id, fromRaw, toRaw);
  sink_(OrderModified{id, cfg_.id, before.price, trimmedTo, true, before.accountId,
                      before.clientOrderId, before.cumQty,
                      trimmedTo < before.leaves ? trimmedTo : before.leaves});
}

template <class Book>
uint32_t MatchingEngine<Book>::sessionOf(OrderId id) const
{
  return sessions_.of(id);
}

template <class Book>
bool MatchingEngine<Book>::hasSessionOrders() const noexcept
{
  return !sessions_.empty();
}

// Every path that puts an order on the book comes through here, and the STP
// mode and the session are required arguments on purpose: a new rest path
// cannot compile without saying what self-trade prevention the order carries
// and which connection it goes with.
template <class Book>
void MatchingEngine<Book>::trackResting(OrderId id, uint64_t account, STPMode stp,
                                        uint32_t session)
{
  pub_.trackResting(id, account);
  stp_.track(id, stp);
  sessions_.tie(id, session);
}

template <class Book>
void MatchingEngine<Book>::forgetOrder(OrderId id)
{
  // The component drops the tracking and says whether the id was tracked at
  // all; the STP mode and the rest of the per-order state are the engine's.
  if (pub_.forget(id))
  {
    // An order can end while last look holds a part of it. An accept of that
    // part is still a trade of the order and decides its OCO group, so
    // cleanupOrderIfDone() drops the records with the last hold.
    if (!hasHoldsFor(id))
    {
      dropRecords(id);
    }
  }
  else
  {
    // Not tracked, but a held part of the order can have kept its name and its
    // session: from when it was tracked, or because it was held whole on entry.
    forgetNameAndSession(id);
  }
}

// While a part of the order is held its owner can still call that part off, by
// the name the order goes by, and the end of its connection still has to.
// cleanupOrderIfDone() comes back for both.
template <class Book>
void MatchingEngine<Book>::forgetNameAndSession(OrderId id)
{
  if ((names_.renamed(id) || sessions_.of(id) != 0) && !hasHoldsFor(id))
  {
    names_.forget(id);
    sessions_.forget(id);
  }
}

// What the engine keeps about an order outside the book and the index above.
// An order id is free again once its order is gone, so a deadline, an OCO
// membership or a name left behind would act on whatever order takes the id
// next.
template <class Book>
void MatchingEngine<Book>::dropRecords(OrderId id)
{
  expiry_.erase(id);
  oco_.unlink(id);
  pegs_.erase(id);
  stp_.forget(id);
  auctionMarket_.erase(id);
  forgetNameAndSession(id);
}

// Free the reservation covering the quantity an order just lost. Any path
// that shrinks a resting order owes this: buying power held against size
// that no longer rests is the account's money, frozen for nothing.
template <class Book>
void MatchingEngine<Book>::releaseReservationPro(OrderId id, int64_t fromQtyRaw, int64_t toQtyRaw)
{
  credit_.releaseReservationPro(id, fromQtyRaw, toQtyRaw, ledger_);
}

template <class Book>
void MatchingEngine<Book>::cancelAllForAccount(uint64_t account, CancelReason reason)
{
  // Resolve every hold touching this account FIRST (mass-cancel / MMP /
  // liquidation must not leave held fills behind): the account's own held
  // slices are restored and then canceled below; counterparty slices return
  // to the book. Resolving before the id snapshot also catches an order of
  // this account that a restore would re-create.
  rejectHoldsForAccount(account);
  // Who gets canceled, and in what order, is the component's call; the book is
  // the engine's. The list is a copy by construction -- the index it came from
  // is erased inside the loop.
  for (OrderId id : pub_.cancelOrderFor(account))
  {
    if (auto ro = book_.cancel(id))
    {
      releaseReservation(id);
      forgetOrder(id);
      pub_.publishCanceled(id, reason, account, ro->clientOrderId, ro->leaves + ro->hidden,
                           ro->cumQty);
    }
  }
  // The stops go too. One left behind fires later and trades for an account
  // that was told it has nothing working -- after a liquidation it opens a
  // position again.
  for (OrderId id : stops_.idsOf(account))
  {
    cancelPendingStop(id, reason);
  }
}

// Take a conditional order out before it triggers, whatever the reason, and
// tell its owner. False if no such order is waiting.
//
// A waiting stop holds no reservation and has filled nothing, so its whole
// quantity is what the cancel leaves. The owner comes from the stop book: only
// orders that rest are in the publications index.
template <class Book>
bool MatchingEngine<Book>::cancelPendingStop(OrderId id, CancelReason reason,
                                             uint64_t requestClientOrderId)
{
  // Read before cancel() erases the entry.
  const uint64_t acct = stops_.accountOf(id);
  const uint64_t clOrd = stops_.clientOrderIdOf(id);
  const Quantity qty = stops_.quantityOf(id);
  if (!stops_.cancel(id))
  {
    return false;
  }
  dropRecords(id);
  pub_.publishCanceled(id, reason, acct, clOrd, qty, Quantity{}, requestClientOrderId);
  return true;
}

template <class Book>
void MatchingEngine<Book>::onMassCancel(const MassCancel& mc)
{
  if (mc.symbol != 0 && mc.symbol != cfg_.id)
  {
    return;
  }
  if (mc.session != 0)
  {
    cancelSession(mc.session);
    return;
  }
  cancelAllForAccount(mc.accountId);
}

// The venue calls this for a connection that is gone. Nobody is left to ask
// again, so neither the state of the instrument nor what the accounts are
// allowed to send is looked at.
template <class Book>
void MatchingEngine<Book>::cancelSession(uint32_t session)
{
  // The holds first, all of them, as cancelAllForAccount does: a refused hold
  // puts back what the pass below has to cancel.
  lastLook_.rejectForOrders(lastLookHost_, [&](OrderId id)
                            { return sessions_.belongs(id, session); });
  for (OrderId id : sessions_.ordersOf(session))
  {
    if (auto ro = book_.cancel(id))
    {
      releaseReservation(id);
      forgetOrder(id);
      pub_.publishCanceled(id, CancelReason::UserRequested, ro->accountId, ro->clientOrderId,
                           ro->leaves + ro->hidden, ro->cumQty);
    }
    else
    {
      cancelPendingStop(id, CancelReason::UserRequested);
    }
  }
}

}  // namespace lrvx::venue

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

// MatchingEngine<Book>: GTD expiry, pegged orders and OCO.
//
// Included only from lrvx-venue/matching_engine.h, which declares every member
// defined here. Including it directly gives a fragment with no class to attach
// to, so the include is refused rather than left to fail on the first method.
#ifndef LRVX_VENUE_MATCHING_ENGINE_INL
#error "lrvx-venue/engine/expiry_pegs.inl is a fragment of lrvx-venue/matching_engine.h; include that instead"
#endif

namespace lrvx::venue
{

// GTD: cancel resting orders whose expiry time has passed (deterministic by
// sequencer-ts). Runs on every submit before the command is processed.
template <class Book>
void MatchingEngine<Book>::expireOrders()
{
  if (expiry_.empty())
  {
    return;
  }
  std::vector<OrderId> due;
  expiry_.collectDue(now_, due);  // which orders are due, and in what order
  for (OrderId id : due)
  {
    expiry_.erase(id);
    rejectHoldsFor(id);  // expiry removes the order: resolve holds first
    const uint64_t stopClOrd = stops_.clientOrderIdOf(id);
    // Captured before stops_.cancel() below erases the entry: see
    // onCancel's identical reasoning.
    const Quantity stopQty = stops_.quantityOf(id);
    if (auto ro = book_.cancel(id))  // still resting -> expire it
    {
      const uint64_t acct = ownerOf(id);
      releaseReservation(id);
      forgetOrder(id);
      sink_(OrderCanceled{id, cfg_.id, CancelReason::Expired, acct, ro->clientOrderId,
                          ro->leaves + ro->hidden, ro->cumQty});
    }
    else if (stops_.cancel(id))  // never triggered -> expire the conditional
    {
      const uint64_t acct = ownerOf(id);
      oco_.unlink(id);
      forgetOrder(id);
      sink_(OrderCanceled{id, cfg_.id, CancelReason::Expired, acct, stopClOrd, stopQty, Quantity{}});
    }
  }
}

// Peg price for `side` tracking `ref` (+ signed offset), tick-aligned, clamped
// to not cross the opposite touch and to stay inside the price band. The order
// itself (`self`) is left out of the market it is priced from: a peg that is the
// touch would otherwise reference itself and step one tick toward the opposite
// side on every command.
template <class Book>
int64_t MatchingEngine<Book>::pegTargetRaw(Side side, PegRef ref, int64_t offsetRaw,
                                           OrderId self) const
{
  const auto bb = book_.bestWithout(Side::BUY, self);
  const auto ba = book_.bestWithout(Side::SELL, self);
  PegBook::Market m;
  m.hasBid = bb.has_value();
  m.bidRaw = bb ? bb->raw() : 0;
  m.hasAsk = ba.has_value();
  m.askRaw = ba ? ba->raw() : 0;
  m.lastRaw = hasLast_ ? lastPrice_.raw() : ((cfg_.minPrice.raw() + cfg_.maxPrice.raw()) / 2);
  m.tickRaw = cfg_.tickSize.raw();
  m.minPriceRaw = cfg_.minPrice.raw();
  m.maxPriceRaw = cfg_.maxPrice.raw();
  return PegBook::targetRaw(side, ref, offsetRaw, m);
}

// Re-price pegged orders to track the book at each submit boundary. An order
// whose target has not changed is not touched and keeps its place in the queue.
// Repricing re-queues the order (time priority resets) and, for real-money
// settlement, re-reserves buying power at the new price (cancels the peg if
// unaffordable).
template <class Book>
void MatchingEngine<Book>::repeg()
{
  if (pegs_.empty())
  {
    return;
  }
  std::vector<OrderId> ids;
  pegs_.sortedIds(ids);  // which pegs are repriced, and in what order
  for (OrderId id : ids)
  {
    const PegBook::Peg* spec = pegs_.find(id);
    if (spec == nullptr)
    {
      continue;
    }
    // An open hold settles from the reservation at the price it was taken at, and
    // a reprice replaces that reservation. The order waits: the command that
    // answers its last hold brings it to its target.
    if (hasHoldsFor(id))
    {
      continue;
    }
    const RestingOrder* const resting = book_.find(id);
    if (resting == nullptr)
    {
      pegs_.erase(id);
      continue;  // already filled / gone
    }
    const int64_t target = pegTargetRaw(spec->side, spec->ref, spec->offsetRaw, id);
    if (resting->price.raw() == target)
    {
      continue;
    }
    const auto ro = book_.cancel(id);
    // The reprice is re-funded whether or not a ledger is bound: with no
    // ledger reserveFunds still consults the setCreditCheck hook, and
    // skipping the whole block here was the one path where a repriced peg
    // escaped a check that submit and stop-trigger both apply.
    {
      releaseReservation(id);  // no-op without a ledger
      NewOrder synth;
      synth.id = id;
      synth.symbol = cfg_.id;
      synth.side = ro->side;
      synth.type = OrderType::LIMIT;
      synth.price = Price::fromRaw(target);
      synth.quantity = Quantity::fromRaw(ro->leaves.raw() + ro->hidden.raw());
      synth.accountId = ro->accountId;
      if (!reserveFunds(synth))  // cannot fund the reprice -> drop the peg
      {
        forgetOrder(id);
        pegs_.erase(id);
        sink_(OrderCanceled{id, cfg_.id, CancelReason::UserRequested, ro->accountId,
                            ro->clientOrderId, ro->leaves + ro->hidden, ro->cumQty});
        continue;
      }
    }
    RestingOrder nr = *ro;
    nr.price = Price::fromRaw(target);
    // The peg target is computed from the touch and is not bounded by the
    // ladder, so a reference that ran past the band gives a price with no
    // level. The order is already off the book at this point: cancel it
    // rather than leave the owner an OrderModified for nothing.
    if (restOnBook(nr.side, nr) != RejectReason::None)
    {
      releaseReservation(id);
      forgetOrder(id);
      pegs_.erase(id);
      sink_(OrderCanceled{id, cfg_.id, CancelReason::BookRefused, nr.accountId, nr.clientOrderId,
                          nr.leaves + nr.hidden, nr.cumQty});
      continue;
    }
    // nr is a copy of the canceled resting order (*ro), so nr.cumQty is
    // already its real running total -- a reprice never trades.
    sink_(OrderModified{id, cfg_.id, Price::fromRaw(target), nr.leaves, false, nr.accountId,
                        nr.clientOrderId, nr.cumQty});
  }
}

// OCO: after matching, cancel the losing siblings of every group that had a
// fill this submit. Which orders lost, and in what order they are named, is
// engine::OcoBook's verdict; the winner is left alone by never appearing in
// the list. Cancelling is the engine's half -- the book, the reservations and
// the reports are all here.
template <class Book>
void MatchingEngine<Book>::processOco()
{
  if (oco_.nothingPending())
  {
    return;
  }
  std::vector<OrderId> losers;
  oco_.drainLosers(losers);
  for (OrderId id : losers)
  {
    cancelOcoSibling(id);
  }
}

template <class Book>
void MatchingEngine<Book>::cancelOcoSibling(OrderId id)
{
  rejectHoldsFor(id);  // the sibling leaves for good: resolve its holds first
  const uint64_t restingAcct = ownerOf(id);
  const uint64_t stopAcct = stops_.accountOf(id);
  const uint64_t stopClOrd = stops_.clientOrderIdOf(id);
  // Captured before stops_.cancel() below erases the entry.
  const Quantity stopQty = stops_.quantityOf(id);
  if (auto ro = book_.cancel(id))
  {
    releaseReservation(id);
    forgetOrder(id);
    sink_(OrderCanceled{id, cfg_.id, CancelReason::OcoTriggered, restingAcct, ro->clientOrderId,
                        ro->leaves + ro->hidden, ro->cumQty});
  }
  else if (stops_.cancel(id))
  {
    sink_(OrderCanceled{id, cfg_.id, CancelReason::OcoTriggered, stopAcct, stopClOrd, stopQty,
                        Quantity{}});
  }
}

}  // namespace lrvx::venue

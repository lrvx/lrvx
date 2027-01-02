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

    if (auto ro = book_.cancel(id))  // still resting -> expire it
    {
      const uint64_t acct = ownerOf(id);
      releaseReservation(id);
      forgetOrder(id);
      sink_(OrderCanceled{id, cfg_.id, CancelReason::Expired, acct, ro->clientOrderId,
                          ro->leaves + ro->hidden, ro->cumQty});
    }
    else
    {
      cancelPendingStop(id, CancelReason::Expired);  // never triggered -> expire the conditional
    }
  }
}

// The best price anybody quotes on `side`, for whatever is priced off the book.
// The market orders an auction has collected rest at the edge of the band, and
// that is not a quote. Nor is the order `self` that is being priced, if any.
template <class Book>
std::optional<Price> MatchingEngine<Book>::bestQuoted(Side side, std::optional<OrderId> self) const
{
  if (auctionMarket_.empty())
  {
    return self                ? book_.bestWithout(side, *self)
           : side == Side::BUY ? book_.bestBid()
                               : book_.bestAsk();
  }
  return bestQuotedInAuction(side, self);
}

template <class Book>
std::optional<Price> MatchingEngine<Book>::bestQuotedInAuction(Side side,
                                                               std::optional<OrderId> self) const
{
  std::vector<std::pair<Price, Quantity>> quoted;
  quotedLevels(side, quoted, self);
  return quoted.empty() ? std::nullopt : std::optional<Price>{quoted.front().first};
}

// Peg price for `side` tracking `ref` (+ signed offset), tick-aligned, clamped
// to not cross the opposite touch and to stay inside the price band. Nothing when
// no price does both: the opposite touch rests at the edge of the band or beyond
// it. An auction accumulates a crossed book, so there the edge will do. The order
// itself (`self`, when it is in the book) is left out of the market it is priced
// from: a peg that is the touch would otherwise reference itself and step one tick
// toward the opposite side on every command.
template <class Book>
std::optional<int64_t> MatchingEngine<Book>::pegTargetRaw(Side side, PegRef ref,
                                                          int64_t offsetRaw,
                                                          std::optional<OrderId> self) const
{
  // On the other side there is no `self` to leave out.
  const auto own = bestQuoted(side, self);
  const auto opposite = bestQuoted(side == Side::BUY ? Side::SELL : Side::BUY);
  const auto& bb = side == Side::BUY ? own : opposite;
  const auto& ba = side == Side::BUY ? opposite : own;
  PegBook::Market m;
  m.hasBid = bb.has_value();
  m.bidRaw = bb ? bb->raw() : 0;
  m.hasAsk = ba.has_value();
  m.askRaw = ba ? ba->raw() : 0;
  m.lastRaw = hasLast_ ? lastPrice_.raw() : ((cfg_.minPrice.raw() + cfg_.maxPrice.raw()) / 2);
  m.tickRaw = cfg_.tickSize.raw();
  m.minPriceRaw = cfg_.minPrice.raw();
  m.maxPriceRaw = cfg_.maxPrice.raw();
  const int64_t target = PegBook::targetRaw(side, ref, offsetRaw, m);
  const bool crosses = side == Side::BUY ? m.hasAsk && target >= m.askRaw
                                         : m.hasBid && target <= m.bidRaw;
  if (crosses && !session_.auction())
  {
    return std::nullopt;
  }
  return target;
}

// Re-price pegged orders to track the book at each submit boundary. An order
// whose target has not changed is not touched and keeps its place in the queue.
// Repricing re-queues the order (time priority resets) and, for real-money
// settlement, re-reserves buying power at the new price (cancels the peg if
// unaffordable). A peg with no price to stand at is canceled too.
template <class Book>
void MatchingEngine<Book>::repeg()
{
  if (pegs_.empty())
  {
    return;
  }
  // Taken out of the engine for the pass, for the sink may send a command.
  std::vector<OrderId> ids = std::move(pegIds_);
  pegs_.sortedIds(ids);  // which pegs are repriced, and in what order
  dropPegsWithoutPrice(ids);
  std::vector<OrderId> waiting;
  repricePegs(ids, waiting, bandOfOnePrice());
  if (!waiting.empty())
  {
    // What leaves a peg without a price can be another peg, which gives way once
    // it is priced with this one at the edge of the band. So all are asked again.
    repricePegs(ids, waiting, true);
    const auto gone = [this](OrderId id)
    { return pegs_.find(id) == nullptr; };
    if (std::any_of(waiting.begin(), waiting.end(), gone))
    {
      // The others were priced with it still on the book.
      waiting.clear();
      repricePegs(ids, waiting, true);
    }
  }
  pegIds_ = std::move(ids);
}

// In such a band no order can give way to one on the other side.
template <class Book>
bool MatchingEngine<Book>::bandOfOnePrice() const
{
  return cfg_.maxPrice.raw() > 0 && cfg_.minPrice >= cfg_.maxPrice;
}

// Cancel the pegs that have no price whatever the other pegs do: an order that
// stays where it is rests on the other side at the edge of the band or beyond
// it. They go before any peg is priced, so that none moves because of an order
// that leaves.
template <class Book>
void MatchingEngine<Book>::dropPegsWithoutPrice(const std::vector<OrderId>& ids)
{
  if (session_.auction())
  {
    return;
  }
  for (Side side : {Side::BUY, Side::SELL})
  {
    const Side other = side == Side::BUY ? Side::SELL : Side::BUY;
    const Price edge = side == Side::BUY ? cfg_.minPrice : cfg_.maxPrice;
    const auto inTheWay = [&](Price p)
    { return side == Side::BUY ? p <= edge : p >= edge; };
    const auto best = bestQuoted(other);
    if (edge.raw() <= 0 || !best || !inTheWay(*best))
    {
      continue;
    }
    std::vector<OrderId> pegs;
    for (OrderId id : ids)
    {
      const PegBook::Peg* spec = pegs_.find(id);
      if (spec != nullptr && spec->side == side && !hasHoldsFor(id))
      {
        pegs.push_back(id);
      }
    }
    if (pegs.empty())
    {
      continue;  // the book is walked only for somebody
    }
    bool stays = bandOfOnePrice();
    if (!stays)
    {
      book_.forEachOrder(
          [&](const RestingOrder& o)
          {
            stays = stays || (o.side == other && inTheWay(o.price) &&
                              (pegs_.find(o.id) == nullptr || hasHoldsFor(o.id)));
          });
    }
    if (!stays)
    {
      continue;
    }
    for (OrderId id : pegs)
    {
      if (const auto o = book_.cancel(id))
      {
        dropPeg(*o, CancelReason::BookRefused);
      }
    }
  }
}

// One pass over the pegs in the order of `ids`. Without a price a peg waits at
// the edge of the band, where the others see it, and its id goes to `waiting`.
// Nobody is told: the `last` pass gives it a price or cancels it.
template <class Book>
void MatchingEngine<Book>::repricePegs(const std::vector<OrderId>& ids,
                                       std::vector<OrderId>& waiting, bool last)
{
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
    const std::optional<int64_t> target = pegTargetRaw(spec->side, spec->ref, spec->offsetRaw, id);
    const bool waited = last && std::binary_search(waiting.begin(), waiting.end(), id);
    if (target == resting->price.raw() && !waited)
    {
      continue;
    }
    std::optional<RestingOrder> off = book_.cancel(id);
    RestingOrder& o = *off;
    if (target)
    {
      repricePeg(o, Price::fromRaw(*target));
      continue;
    }
    if (!last)
    {
      o.price = o.side == Side::BUY ? cfg_.minPrice : cfg_.maxPrice;
      if (restOnBook(o.side, o) == RejectReason::None)
      {
        waiting.push_back(id);
        continue;
      }
    }
    // Left at its old price it would no longer track anything.
    dropPeg(o, CancelReason::BookRefused);
  }
}

// Put a peg that is off the book back at `price`.
template <class Book>
void MatchingEngine<Book>::repricePeg(RestingOrder& o, Price price)
{
  // The reprice is re-funded whether or not a ledger is bound: with no
  // ledger reserveFunds still consults the setCreditCheck hook, and
  // skipping the whole block here was the one path where a repriced peg
  // escaped a check that submit and stop-trigger both apply.
  releaseReservation(o.id);  // no-op without a ledger
  NewOrder synth;
  synth.id = o.id;
  synth.symbol = cfg_.id;
  synth.side = o.side;
  synth.type = OrderType::LIMIT;
  synth.price = price;
  synth.quantity = Quantity::fromRaw(o.leaves.raw() + o.hidden.raw());
  synth.accountId = o.accountId;
  if (!reserveFunds(synth))  // cannot fund the reprice -> drop the peg
  {
    dropPeg(o, CancelReason::UserRequested);
    return;
  }
  o.price = price;
  // The peg target is computed from the touch and is not bounded by the
  // ladder, so a reference that ran past the band gives a price with no
  // level. The order is already off the book at this point: cancel it
  // rather than leave the owner an OrderModified for nothing.
  if (restOnBook(o.side, o) != RejectReason::None)
  {
    dropPeg(o, CancelReason::BookRefused);
    return;
  }
  // o is a copy of the order that was on the book, so o.cumQty is already its
  // real running total -- a reprice never trades.
  sink_(OrderModified{o.id, cfg_.id, price, o.leaves + o.hidden, false, o.accountId,
                      o.clientOrderId, o.cumQty, o.leaves});
}

// The end of a peg that is off the book already.
template <class Book>
void MatchingEngine<Book>::dropPeg(const RestingOrder& o, CancelReason reason)
{
  releaseReservation(o.id);
  forgetOrder(o.id);
  pegs_.erase(o.id);
  sink_(OrderCanceled{o.id, cfg_.id, reason, o.accountId, o.clientOrderId, o.leaves + o.hidden,
                      o.cumQty});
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
  if (auto ro = book_.cancel(id))
  {
    releaseReservation(id);
    forgetOrder(id);
    sink_(OrderCanceled{id, cfg_.id, CancelReason::OcoTriggered, restingAcct, ro->clientOrderId,
                        ro->leaves + ro->hidden, ro->cumQty});
  }
  else
  {
    cancelPendingStop(id, CancelReason::OcoTriggered);
  }
}

}  // namespace lrvx::venue

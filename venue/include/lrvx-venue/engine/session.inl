/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

// MatchingEngine<Book>: trading status, halt, delisting, pre-open and auctions.
//
// The STATE and the transitions between states live in engine::Session
// (engine/session.h), which is not a template -- none of it touches the book.
// What is left here is the part that does: publishing a transition to the
// feed, pulling the resting book when a transition demands it, and the
// uncross itself.
//
// Included only from lrvx-venue/matching_engine.h, which declares every member
// defined here. Including it directly gives a fragment with no class to attach
// to, so the include is refused rather than left to fail on the first method.
#ifndef LRVX_VENUE_MATCHING_ENGINE_INL
#error "lrvx-venue/engine/session.inl is a fragment of lrvx-venue/matching_engine.h; include that instead"
#endif

namespace lrvx::venue
{

// Current trading state, derived from the engine's own session / halt /
// pause / auction flags -- the same value the transition events publish. The
// ranking (delisted over closed over auction over halt) is engine::Session's,
// stated once there; cfg_.halted is passed in because the flag is config the
// engine owns.
template <class Book>
TradingStatus MatchingEngine<Book>::tradingStatus() const noexcept
{
  return session_.status(cfg_.halted);
}

// Session state (see AdminAction::CloseSession / OpenSession).
template <class Book>
bool MatchingEngine<Book>::sessionClosed() const noexcept
{
  return session_.closed();
}

// Withdrawn from trading (see AdminAction::Delist / Relist).
template <class Book>
bool MatchingEngine<Book>::delisted() const noexcept
{
  return session_.delisted();
}

// Emit the state the engine is now in, if it differs from the last one
// published. Every halt / pause / auction transition routes through here, so
// the feed carries transitions and only transitions: no duplicate on a
// re-halt of an already halted symbol, and nothing to infer downstream.
template <class Book>
void MatchingEngine<Book>::publishStatus(TradingStatusReason reason)
{
  const TradingStatus s = tradingStatus();
  // The deadline belongs to the timed pause and to nothing else. A state that
  // is not the pause publishes 0 even when a pause deadline is still stored
  // underneath it (a closed session or an auction phase over a paused
  // instrument) -- a subscriber must never be handed an expiry for a state
  // that does not expire.
  emitStatus(s, reason, session_.publishedUntil(s));
}

template <class Book>
void MatchingEngine<Book>::emitStatus(TradingStatus status, TradingStatusReason reason, int64_t untilNs)
{
  if (!session_.publishes(status, untilNs))
  {
    return;
  }
  sink_(TradingStatusChanged{cfg_.id, status, reason, untilNs});
}

// One row of engine/session.h's transition table. The session moves its own
// flags and says what caused the move; the two things it cannot do for itself
// happen here -- the new state reaches the feed, and the book effect the row
// asks for runs after it, so a subscriber reads the cancels as a consequence
// of the transition rather than as an unexplained mass cancel.
//
// A refused row (Delist on a delisted instrument, the pause deadline not yet
// reached) publishes nothing and touches nothing: it is not a transition.
template <class Book>
void MatchingEngine<Book>::applySession(engine::SessionEvent e, SeqNanos deadline)
{
  const engine::SessionOutcome out = session_.apply(e, cfg_.halted, now_, deadline);
  if (!out.fired)
  {
    return;
  }
  publishStatus(out.reason);
  if (out.effect == engine::SessionEffect::CancelBookAfter)
  {
    cancelEntireBook(CancelReason::VenueHalt);
  }
}

// Control-plane hook (and the AdminCmd Halt/Resume path). The Resume row
// clears any timed pause deadline with the halt, so the state the feed
// publishes is the state the engine is actually in.
template <class Book>
void MatchingEngine<Book>::setHalted(bool halted)
{
  applySession(halted ? engine::SessionEvent::Halt : engine::SessionEvent::Resume);
}

// Operator emergency stop: halt the symbol (reject new orders) AND pull the
// entire resting book -- every live limit order and pending conditional --
// releasing reservations. Used on a fat-finger event or system anomaly. The
// row clears the deadline: an operator halt has no deadline, unlike the LULD
// pause.
template <class Book>
void MatchingEngine<Book>::haltAndCancelAll()
{
  applySession(engine::SessionEvent::HaltAndCancelAll);
}

// Pull every resting and pending order. Shared by the emergency halt and by
// delisting, because "nothing survives" has exactly one correct
// implementation and a second copy is how the two drift apart.
template <class Book>
void MatchingEngine<Book>::cancelEntireBook(CancelReason reason)
{
  // Resolve every open hold first: restored quantity lands back on the book
  // and is then swept by the loop below, so nothing survives.
  rejectAllHolds();
  for (OrderId id : pub_.cancelOrderAll())
  {
    if (auto ro = book_.cancel(id))
    {
      const uint64_t acct = ownerOf(id);
      releaseReservation(id);
      forgetOrder(id);
      pub_.publishCanceled(id, reason, acct, ro->clientOrderId, ro->leaves + ro->hidden,
                           ro->cumQty);
    }
  }
  for (OrderId id : stops_.ids())
  {
    cancelPendingStop(id, reason);
  }
}

// Close the trading session: new orders are rejected with MarketClosed, and
// the resting book STANDS (a close is not a cancel-all -- an operator who
// wants the book pulled has HaltAndCancelAll). The halt / auction state
// underneath is deliberately untouched, so a close during a halt reopens
// still halted: the session boundary must not silently clear an exception
// state an operator raised for a reason.
//
// The engine owns the STATE, never the calendar: nothing here fires on a
// clock. The schedule that decides when to send CloseSession / OpenSession is
// the operator's / control plane's (docs/venue/runtime.md).
template <class Book>
void MatchingEngine<Book>::closeSession()
{
  applySession(engine::SessionEvent::CloseSession);
}

template <class Book>
void MatchingEngine<Book>::openSession()
{
  applySession(engine::SessionEvent::OpenSession);
}

// Withdraw the instrument from trading. Unlike a halt or a closed session,
// this carries no promise of a return, so leaving orders resting would leave
// them waiting for an open that is not coming -- the book is pulled on the
// way out, through the same path an emergency halt uses.
template <class Book>
void MatchingEngine<Book>::delist()
{
  // Guarded by the table's NotAlreadyDelisted: delisting a delisted
  // instrument is not a transition, so it publishes nothing and pulls
  // nothing (the book is already empty, and a second sweep would still emit).
  applySession(engine::SessionEvent::Delist);
}

template <class Book>
void MatchingEngine<Book>::relist()
{
  applySession(engine::SessionEvent::Relist);
}

// Pre-open: orders accumulate without matching (a crossed book is allowed).
template <class Book>
void MatchingEngine<Book>::beginPreOpen()
{
  applySession(engine::SessionEvent::BeginPreOpen);
}

// Dispatch a sequenced operator action (see AdminCmd). Routing admin actions
// through the command stream (not direct method calls) is what makes them
// survive journal replay / HA -- the auction uncross fills and the emergency
// cancel-all are reproduced at the same point relative to the orders.
template <class Book>
void MatchingEngine<Book>::onAdmin(AdminAction a)
{
  switch (a)
  {
    case AdminAction::BeginPreOpen:
      beginPreOpen();
      break;
    case AdminAction::OpenContinuous:
      openContinuous();
      break;
    case AdminAction::ResumeAuction:
      resumeWithAuction();
      break;
    case AdminAction::HaltAndCancelAll:
      haltAndCancelAll();
      break;
    case AdminAction::Halt:
      setHalted(true);
      break;
    case AdminAction::Resume:
      setHalted(false);
      break;
    case AdminAction::CloseSession:
      closeSession();
      break;
    case AdminAction::OpenSession:
      openSession();
      break;
    case AdminAction::Delist:
      delist();
      break;
    case AdminAction::Relist:
      relist();
      break;
  }
}

// Resume a halted symbol through a re-opening auction: clear the halt (stop
// rejecting) and enter pre-open accumulation. Orders build a (possibly crossed)
// book without matching until the operator calls openContinuous(), which
// uncrosses at the single volume-maximizing price and switches to continuous.
// This is how venues reopen after a halt -- never straight into continuous.
template <class Book>
void MatchingEngine<Book>::resumeWithAuction()
{
  applySession(engine::SessionEvent::ResumeAuction);
}

// Run the (opening / closing) uncross auction: match everything at the single
// volume-maximizing price, then resume continuous trading.
template <class Book>
void MatchingEngine<Book>::openContinuous()
{
  // The uncross is a state of its own for exactly as long as it runs: a
  // subscriber must be able to attribute the burst of fills to it rather than
  // to continuous trading that has not resumed yet. It runs BEFORE the flags
  // move, which is what the row's UncrossBefore effect records.
  emitStatus(TradingStatus::AuctionUncross, TradingStatusReason::Auction, 0);
  runAuction();
  applySession(engine::SessionEvent::OpenContinuous);
}

// Explicit uncross without changing session mode (closing auction, etc.).
//
// One pass clears the book at the price it computed from the depth it saw.
// Self-trade prevention and the fill-time risk limits then take some of that
// depth away without printing it, so the orders left behind can still cross,
// at a price the pass was not run at. Another pass prices what is left. Every
// pass over a crossed book prints, pulls or trims at least one order, which is
// what ends the loop.
template <class Book>
void MatchingEngine<Book>::runAuction()
{
  while (uncrossPass())
  {
  }
  cancelAuctionMarket();
}

// A market order is worth what the uncross finds for it and no more. Left on
// the book, the rest of it would trade in continuous trading at the edge of the
// band, a price its owner never named.
template <class Book>
void MatchingEngine<Book>::cancelAuctionMarket()
{
  const std::vector<OrderId> left(auctionMarket_.begin(), auctionMarket_.end());
  auctionMarket_.clear();
  for (const OrderId id : left)
  {
    cancelInAuction(id, CancelReason::MarketResidual);
  }
}

// Where a market order waits for the uncross: at the edge of the band, ahead of
// everything that names a price. Its funds are reserved at that edge, which is
// why it is also the worst price the order can get. With no band a sale waits
// at zero, and a purchase at the price it was funded at. One that names none, or
// one below zero, waits at zero too, and uncrossPass() puts it ahead of the rest.
template <class Book>
Price MatchingEngine<Book>::marketRestPrice(Side side, Price named) const
{
  const Price highest = cfg_.maxPrice.isZero() ? std::max(named, Price{}) : cfg_.maxPrice;
  return book_.farthest(side, side == Side::BUY ? highest : cfg_.minPrice);
}

// The levels of `side`, best first, without the market orders of the auction:
// the prices somebody asked for. A peg with nothing to follow and no band to stop
// it can stand at zero or below, and nobody can ask for that. `except` leaves one
// more order out.
template <class Book>
void MatchingEngine<Book>::quotedLevels(Side side, std::vector<std::pair<Price, Quantity>>& out,
                                        std::optional<OrderId> except) const
{
  book_.levels(side, out);
  const auto leaveOut = [&](OrderId id)
  {
    const RestingOrder* o = book_.find(id);
    if (o == nullptr || o->side != side)
    {
      return;
    }
    const auto level = std::find_if(out.begin(), out.end(), [&](const auto& l)
                                    { return l.first == o->price; });
    level->second -= o->leaves + o->hidden;
  };
  for (const OrderId id : auctionMarket_)
  {
    leaveOut(id);
  }
  if (except)
  {
    leaveOut(*except);
  }
  std::erase_if(out, [](const auto& l)
                { return l.second.isZero() || l.first.raw() <= 0; });
}

// How much of `want` the seller can carry at the auction price. A sale reserved
// its margin at a price of its own, and the auction can clear above it: for the
// part that opens a position the difference comes out of the account's free money.
// When that runs out the order trades what its own reservation covers, the part
// that backs the rest of it included. The rest of a limit order then has no
// backing to stay in the book with, and is noted in `unfunded`.
template <class Book>
Quantity MatchingEngine<Book>::fundAuctionSale(const RestingOrder& ask, uint64_t buyer, Price at,
                                               Quantity want, std::vector<OrderId>& unfunded)
{
  // The purchase settles first, also when both are of one account.
  const int64_t position = clearing_.positionQty(ask.accountId);
  const auto opens = [&](int64_t qtyRaw)
  {
    const int64_t closable = position + (buyer == ask.accountId ? qtyRaw : 0);
    return qtyRaw - std::clamp<int64_t>(closable, 0, qtyRaw);
  };
  Reservation* r = credit_.find(ask.id);
  if (r == nullptr || opens(want.raw()) == 0)
  {
    return want;
  }
  const int64_t own = r->limitPriceRaw;
  const auto margin = [&](int64_t qtyRaw)
  {
    const int64_t open = opens(qtyRaw);
    return imForRaw(open, std::max(own, at.raw())) + imForRaw(qtyRaw - open, own);
  };
  const Amount backing = r->reservedRaw - imForRaw(lastLook_.heldQtyFor(ask.id).raw(), own);
  const auto cover = [&](Amount needed)
  {
    const Amount missing = std::max<Amount>(needed - backing, 0);
    if (missing > 0 && !ledger_->reserve(ask.accountId, cfg_.quoteAsset, missing))
    {
      return false;
    }
    r->reservedRaw += missing;
    return true;
  };
  const Quantity rest = ask.leaves + ask.hidden - want;
  if (cover(margin(want.raw()) + imForRaw(rest.raw(), own)))
  {
    return want;
  }
  const Amount money =
      backing + std::max<Amount>(ledger_->available(ask.accountId, cfg_.quoteAsset), 0);
  const int64_t lot = std::max<int64_t>(cfg_.lotSize.raw(), 1);
  int64_t lots = 0;
  for (int64_t above = want.raw() / lot + 1; above - lots > 1;)
  {
    const int64_t mid = lots + (above - lots) / 2;
    (margin(mid * lot) <= money ? lots : above) = mid;
  }
  if (lots > 0)
  {
    cover(margin(lots * lot));
    if (!auctionMarket_.contains(ask.id))
    {
      unfunded.push_back(ask.id);
    }
  }
  return Quantity::fromRaw(lots * lot);
}

// Take an order the auction has no more trades for out of the book, if it is still
// there, and tell its owner why.
template <class Book>
void MatchingEngine<Book>::cancelInAuction(OrderId id, CancelReason reason)
{
  const auto ro = book_.cancel(id);
  if (!ro)
  {
    return;
  }
  releaseReservation(id);
  forgetOrder(id);
  sink_(OrderCanceled{id, cfg_.id, reason, ro->accountId, ro->clientOrderId, ro->leaves + ro->hidden,
                      ro->cumQty});
}

// False once nothing crosses: there was no price to clear at.
template <class Book>
bool MatchingEngine<Book>::uncrossPass()
{
  const auto topBid = book_.bestBid();
  const auto topAsk = book_.bestAsk();
  if (!topBid || !topAsk || (*topBid < *topAsk && auctionMarket_.empty()))
  {
    return false;
  }
  std::vector<std::pair<Price, Quantity>> bids;
  std::vector<std::pair<Price, Quantity>> asks;
  book_.levels(Side::BUY, bids);
  book_.levels(Side::SELL, asks);
  // Purchases that would pay any price: market orders with no band to hold
  // them. They rest at zero, below every other bid, and are matched first.
  std::vector<OrderId> anyPrice;
  Quantity anyPriceQty{};
  if (!auctionMarket_.empty() && std::any_of(bids.begin(), bids.end(), [](const auto& l)
                                             { return l.first.isZero(); }))
  {
    book_.forEachOrder([&](const RestingOrder& o)
                       {
      if (o.side == Side::BUY && o.price.isZero() && auctionMarket_.contains(o.id))
      {
        anyPrice.push_back(o.id);
        anyPriceQty += o.leaves + o.hidden;
      } });
  }
  // Candidate prices = every distinct price an order names: a market order adds
  // its volume, not a price. Pick the one maximizing executable volume;
  // tie-break on smallest demand/supply imbalance.
  std::vector<std::pair<Price, Quantity>> quotedBids;
  std::vector<std::pair<Price, Quantity>> quotedAsks;
  quotedLevels(Side::BUY, quotedBids);
  quotedLevels(Side::SELL, quotedAsks);
  std::vector<Price> cands;
  for (const auto& b : quotedBids)
  {
    cands.push_back(b.first);
  }
  for (const auto& a : quotedAsks)
  {
    cands.push_back(a.first);
  }
  std::sort(cands.begin(), cands.end(), [](Price x, Price y)
            { return x.raw() < y.raw(); });
  cands.erase(std::unique(cands.begin(), cands.end(),
                          [](Price x, Price y)
                          { return x.raw() == y.raw(); }),
              cands.end());
  // Market orders alone name no price, and between the best quotes the volume
  // does not choose one. The last trade does when it is there: tried after the
  // quotes, so a tie stays with them.
  if (!auctionMarket_.empty() && hasLast_ && priceRefusal(lastPrice_) == RejectReason::None &&
      (quotedBids.empty() || quotedBids.front().first < lastPrice_) &&
      (quotedAsks.empty() || lastPrice_ < quotedAsks.front().first))
  {
    cands.push_back(lastPrice_);
  }

  bool have = false;
  Price bestP{};
  Quantity bestExec{};
  __int128 bestImb = 0;
  for (Price p : cands)
  {
    Quantity dem = anyPriceQty;
    for (const auto& b : bids)
    {
      if (!(b.first < p))
      {
        dem += b.second;  // bid price >= p
      }
    }
    Quantity sup{};
    for (const auto& a : asks)
    {
      if (!(p < a.first))
      {
        sup += a.second;  // ask price <= p
      }
    }
    const Quantity exec = (dem < sup) ? dem : sup;
    if (exec.raw() == 0)
    {
      continue;
    }
    __int128 imb = static_cast<__int128>(dem.raw()) - static_cast<__int128>(sup.raw());
    if (imb < 0)
    {
      imb = -imb;
    }
    if (!have || bestExec < exec || (exec.raw() == bestExec.raw() && imb < bestImb))
    {
      have = true;
      bestExec = exec;
      bestP = p;
      bestImb = imb;
    }
  }
  if (!have)
  {
    return false;
  }

  // Uncross at bestP: repeatedly match best bid vs best ask, all at bestP.
  const Price P = bestP;
  size_t next = 0;  // into anyPrice
  std::vector<OrderId> unfunded;
  while (true)
  {
    while (next < anyPrice.size() && !book_.contains(anyPrice[next]))
    {
      ++next;
    }
    const bool paysAny = next < anyPrice.size();
    const RestingOrder* bid = paysAny ? book_.find(anyPrice[next]) : book_.peekBest(Side::BUY);
    const RestingOrder* ask = book_.peekBest(Side::SELL);
    if (bid == nullptr || ask == nullptr || (bid->price < P && !paysAny) || P < ask->price)
    {
      break;
    }
    Quantity fill = (bid->leaves < ask->leaves) ? bid->leaves : ask->leaves;
    const Quantity bShown = bid->leaves;
    const OrderId bidId = bid->id;
    const OrderId askId = ask->id;
    const uint64_t bAcct = bid->accountId;
    const uint64_t aAcct = ask->accountId;
    // Read off the records now: the consume and cancel below can take either
    // leg out of the book before the reports are emitted.
    const uint64_t bClOrd = bid->clientOrderId;
    const uint64_t aClOrd = ask->clientOrderId;
    const Quantity bCum = bid->cumQty;
    const Quantity aCum = ask->cumQty;
    // Self-trade prevention. An auction has no aggressor -- both legs are
    // resting -- so the verdict is reached from the two recorded modes rather
    // than from an aggressor's (StpState::auctionVerdict); what is left here
    // is carrying it out against the book.
    if (stpScope(bAcct) == stpScope(aAcct))
    {
      StpState::AuctionVerdict v = StpState::auctionVerdict(stpOf(bidId), stpOf(askId));
      if (v.engaged)
      {
        // A verdict that engages has to name what to do about the pair, and
        // this loop's only way forward is that action: it re-peeks the same
        // best bid and best ask every pass, so a verdict that decrements
        // nothing and cancels neither leg leaves the book exactly as it
        // found it and comes round to the identical pair forever -- the
        // consumer thread inside it, the shard silent. Not hypothetical: a
        // self-trade mode outside STPMode's values engages (it is not None)
        // and matches none of the actions below.
        //
        // Answered as the most protective verdict rather than by breaking
        // out: the pair must not print, both legs are crossing, and a
        // verdict that cannot say which side to keep is not evidence for
        // keeping either. Both go, with the reason every other STP cancel
        // carries, so the owner sees it on its own stream.
        if (!v.decrement && !v.cancelBid && !v.cancelAsk)
        {
          v.cancelBid = true;
          v.cancelAsk = true;
        }
        // Open last-look holds go first, as on every path that removes or
        // reshapes an order. A hold returns its quantity to the book, so the
        // pair is read again.
        const bool bidHeld = (v.decrement || v.cancelBid) && resolveHoldsFor(bidId);
        const bool askHeld = (v.decrement || v.cancelAsk) && resolveHoldsFor(askId);
        if (bidHeld || askHeld)
        {
          continue;
        }
        if (v.decrement)
        {
          // Trim both legs by the overlap; no print, and whatever is left of
          // the larger leg stays in the auction.
          decrementForStp(bidId, fill);
          decrementForStp(askId, fill);
          continue;
        }
        if (v.cancelBid)
        {
          cancelForStp(bidId, bAcct);
        }
        if (v.cancelAsk)
        {
          cancelForStp(askId, aAcct);
        }
        continue;  // this pair never prints
      }
    }

    // The uncross prints its own fills instead of going through the matcher,
    // so it applies the fill-time perp limits itself: an auction is a fill
    // moment like any other, and a reduce-only order must not flip a position
    // (with no margin) just because it was filled here.
    bool spent = false;  // the seller's money ends with this fill, and none comes back
    if (cfg_.linearPerp && ledger_ != nullptr)
    {
      const FillLimit lim = pairFillLimit(aAcct, Side::SELL, ask->reduceOnly, bAcct, Side::BUY,
                                          bid->reduceOnly, fill);
      const bool allowed = !lim.qty.isZero();
      fill = allowed ? fundAuctionSale(*ask, bAcct, P, lim.qty, unfunded) : Quantity{};
      if (fill.isZero())
      {
        // Nothing this pair may trade: pull the blocked leg so the uncross
        // moves on to the next order at this price (and terminates).
        const OrderId blocked = allowed || lim.makerBlocked ? askId : bidId;
        if (resolveHoldsFor(blocked))
        {
          continue;  // its holds returned quantity to the book: read the pair again
        }
        cancelInAuction(blocked, allowed ? CancelReason::InsufficientFunds : lim.reason);
        continue;
      }
      // Closing a long gives its margin back, and that can sell more of the order.
      spent = fill < lim.qty && clearing_.positionQty(aAcct) <= 0;
    }
    emit_(Trade{++tradeSeq_, cfg_.id, P, fill, askId, bidId, Side::BUY, aAcct, bAcct});
    book_.consumeById(bidId, fill);
    book_.consumeById(askId, fill);
    // An iceberg that has sold its peak goes behind the others, as it does on a
    // level of the book.
    if (fill == bShown && next < anyPrice.size() && anyPrice[next] == bidId && book_.contains(bidId))
    {
      anyPrice.push_back(bidId);
      ++next;
    }
    const RestingOrder* b2 = book_.find(bidId);
    const RestingOrder* a2 = book_.find(askId);
    const Quantity bl = b2 ? Quantity::fromRaw(b2->leaves.raw() + b2->hidden.raw()) : Quantity{};
    const Quantity al = a2 ? Quantity::fromRaw(a2->leaves.raw() + a2->hidden.raw()) : Quantity{};
    // Post-consume displayed peak (b2/a2 already refilled) for the public feed.
    const Quantity bDisp = b2 ? b2->leaves : Quantity{};
    const Quantity aDisp = a2 ? a2->leaves : Quantity{};
    // Running cumQty after this print. b2/a2, when found, already
    // reflect it (consumeById incremented it); when the leg left the book
    // entirely, fall back to the pre-consume snapshot (bCum/aCum) plus fill.
    const Quantity bCumAfter = b2 ? b2->cumQty : (bCum + fill);
    const Quantity aCumAfter = a2 ? a2->cumQty : (aCum + fill);
    emit_(OrderExecuted{bidId, cfg_.id, fill, bl, false, bl.isZero(), P, bDisp, bAcct, bClOrd,
                        bCumAfter});
    emit_(OrderExecuted{askId, cfg_.id, fill, al, false, al.isZero(), P, aDisp, aAcct, aClOrd,
                        aCumAfter});
    // Asked again, the order would go on in quantities too small for the margin of
    // one to round to anything. Only what its holds give back can sell more of it.
    if (spent && !resolveHoldsFor(askId))
    {
      cancelInAuction(askId, CancelReason::InsufficientFunds);
    }
  }
  for (const OrderId id : unfunded)
  {
    resolveHoldsFor(id);
    cancelInAuction(id, CancelReason::InsufficientFunds);
  }
  return true;
}

}  // namespace lrvx::venue

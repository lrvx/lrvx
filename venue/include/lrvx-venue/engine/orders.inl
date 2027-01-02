/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

// MatchingEngine<Book>: the resting-order lifecycle -- stops, triggers, modify, cancel.
//
// Included only from lrvx-venue/matching_engine.h, which declares every member
// defined here. Including it directly gives a fragment with no class to attach
// to, so the include is refused rather than left to fail on the first method.
#ifndef LRVX_VENUE_MATCHING_ENGINE_INL
#error "lrvx-venue/engine/orders.inl is a fragment of lrvx-venue/matching_engine.h; include that instead"
#endif

namespace lrvx::venue
{

// Conditional order (stop / take-profit / trailing): park in the stop book
// until the last-trade price crosses the trigger.
// Park a conditional (stop / take-profit / trailing) order. Returns true if it
// was accepted into the stop book, false if rejected -- the caller uses this to
// decide whether to keep or unlink an OCO group membership.
template <class Book>
bool MatchingEngine<Book>::onStop(const NewOrder& o)
{
  if (o.symbol != cfg_.id)
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::UnknownSymbol, o.accountId, o.clientOrderId});
    return false;
  }
  if (session_.delisted())
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::InstrumentDelisted, o.accountId, o.clientOrderId});
    return false;
  }
  if (session_.closed())
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::MarketClosed, o.accountId, o.clientOrderId});
    return false;
  }
  if (cfg_.halted)
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::Halted, o.accountId, o.clientOrderId});
    return false;
  }
  if (o.quantity.raw() <= 0)
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::InvalidQuantity, o.accountId, o.clientOrderId});
    return false;
  }
  const bool trailing = (o.type == OrderType::TRAILING_STOP);
  if (!trailing && o.triggerPrice.raw() <= 0)
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::InvalidPrice, o.accountId, o.clientOrderId});
    return false;
  }
  if (trailing && o.trailingOffset.raw() <= 0)
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::InvalidPrice, o.accountId, o.clientOrderId});
    return false;
  }
  if (isLimitStop(o.type) && o.price.raw() <= 0)
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::InvalidPrice, o.accountId, o.clientOrderId});
    return false;
  }
  if (idInUse(o.id))
  {
    sink_(OrderRejected{o.id, o.symbol, RejectReason::DuplicateOrderId, o.accountId, o.clientOrderId});
    return false;
  }

  Price initTrig{};
  if (trailing)
  {
    if (hasLast_)
    {
      initTrig = (o.side == Side::SELL)
                     ? Price::fromRaw(lastPrice_.raw() - o.trailingOffset.raw())
                     : Price::fromRaw(lastPrice_.raw() + o.trailingOffset.raw());
    }
  }
  else
  {
    initTrig = o.triggerPrice;
  }
  stops_.add(o, initTrig, trailing);
  sessions_.tie(o.id, o.session);
  // GTD binds a conditional order as much as a resting one: a stop whose
  // deadline passes before it ever triggers has to expire, not wait forever
  // for a price that may never come.
  if (o.tif == TimeInForce::GTD && static_cast<bool>(o.expiryNs))
  {
    expiry_.set(o.id, o.expiryNs);
  }
  // A pending stop has not triggered, so it has filled nothing -- cumQty
  // is always 0.
  sink_(OrderAccepted{o.id, o.symbol, o.side, o.triggerPrice, o.quantity, false, Quantity{},
                      o.accountId, o.clientOrderId, Quantity{}});  // pending, not on book
  processTriggers();                                               // may already be in-the-money
  return true;
}

// Fire every stop the current last price crosses, cascading: each fired stop
// trades, which can move the last price and trigger further stops.
template <class Book>
std::optional<Price> MatchingEngine<Book>::triggerReference() const
{
  if (cfg_.triggerRef == TriggerRef::Mark)
  {
    return hasMark_ ? std::optional<Price>{markPrice_} : std::nullopt;
  }
  return hasLast_ ? std::optional<Price>{lastPrice_} : std::nullopt;
}

template <class Book>
void MatchingEngine<Book>::processTriggers()
{
  // A stop re-enters matching here rather than through onNew, so the
  // instrument-state check that guards new orders has to be repeated -- it
  // is not inherited. Without this a mark update fires stops straight
  // through a halt, a LULD pause, a closed session or a pre-open auction:
  // the trigger reference keeps moving even when trading does not.
  if (tradingStatus() != TradingStatus::Trading)
  {
    return;
  }
  auto ref = triggerReference();
  if (!ref)
  {
    return;
  }
  if (stops_.empty())
  {
    processOco();
    return;
  }
  stops_.updateTrailing(*ref);
  // The groups decided so far lose their other legs first: a stop whose sibling
  // has filled is canceled, however far the price has gone through it.
  const auto nextStop = [&]
  {
    processOco();
    auto stop = stops_.popTriggered(*ref);
    if (stop)
    {
      stop->session = sessionOf(stop->id);  // the connection may have let go of it
    }
    return stop;
  };
  while (auto agg = nextStop())
  {
    // On to the next stop: the trades may have moved the last-price reference.
    const auto next = [&]
    {
      if (!pub_.tracked(agg->id))
      {
        // It came to nothing or traded in full. What is held out of it by last
        // look carries its own deadline and is still a member of its group and
        // goes with its connection.
        expiry_.erase(agg->id);
        if (!hasHoldsFor(agg->id))
        {
          oco_.unlink(agg->id);
          sessions_.forget(agg->id);
        }
      }
      ref = triggerReference();
      if (ref)
      {
        stops_.updateTrailing(*ref);
      }
      return ref.has_value();
    };
    sink_(OrderTriggered{agg->id, cfg_.id, *ref, agg->accountId});
    settlePeak(*agg);
    // Perp risk gates: a triggered stop re-enters matching HERE, not through
    // onNew, so it must run the same reduce-only cap + position-limit checks --
    // else a reduce-only stop opens an uncollateralized (im=0) position and a
    // plain stop bypasses maxPositionQty. Reject (and free nothing -- not yet
    // reserved) if the reduce-only cap leaves nothing or the cap is breached.
    if (const RejectReason r = perpRiskGate(*agg); r != RejectReason::None)
    {
      sink_(OrderRejected{agg->id, cfg_.id, r, agg->accountId, agg->clientOrderId});
      if (!next())
      {
        break;
      }
      continue;
    }
    // Reserve buying power now that the stop is a live aggressor -- else an
    // underfunded triggered stop would settle via unchecked debit and create
    // value (buyer receives base it can't pay for).
    if (!reserveFunds(*agg))
    {
      sink_(OrderRejected{agg->id, cfg_.id, RejectReason::InsufficientFunds, agg->accountId, agg->clientOrderId});
      if (!next())
      {
        break;
      }
      continue;
    }
    const MatchOutcome out =
        matcher_.cross(*agg, book_, [this]()
                       { return ++tradeSeq_; }, emit_);
    stampFreshHolds();
    if (out.reject != RejectReason::None)
    {
      releaseReservation(agg->id);
      sink_(OrderRejected{agg->id, cfg_.id, out.reject, agg->accountId, agg->clientOrderId});
    }
    else if (out.residualRests)
    {
      RestingOrder rro = asResting(*agg, agg->price, out.leaves, out.filled);
      // The open-order cap is about what rests, so it holds back the residual
      // and not the stop: that has traded what it could already.
      if (const RejectReason why = atOpenOrderCap(agg->accountId) ? RejectReason::TooManyOpenOrders
                                                                  : restOnBook(agg->side, rro);
          why != RejectReason::None)
      {
        // Same rule as the submit path: a residual the book refused is a
        // reject when the triggered order printed nothing, and a cancel once
        // it has, because a reject cannot follow its own executions. Nor can
        // it come before one a maker is still deciding on.
        if (out.filled.isZero() && !hasHoldsFor(agg->id))
        {
          releaseReservation(agg->id);
          sink_(OrderRejected{agg->id, cfg_.id, why, agg->accountId, agg->clientOrderId});
        }
        else
        {
          releaseReservationExceptHeld(agg->id);
          lastLook_.endTaker(agg->id);
          sink_(OrderCanceled{agg->id, cfg_.id, CancelReason::BookRefused, agg->accountId,
                              agg->clientOrderId, out.leaves, out.filled});
        }
      }
      else
      {
        trackResting(agg->id, agg->accountId, agg->stp, agg->session);
        releaseAboveRestingPrice(agg->id);
        sink_(OrderAccepted{agg->id, cfg_.id, agg->side, agg->price,
                            out.leaves + lastLook_.heldQtyFor(agg->id), true, rro.leaves,
                            agg->accountId, agg->clientOrderId, out.filled});
      }
    }
    else if (out.residualCanceled)
    {
      releaseReservationExceptHeld(agg->id);  // held slices stay reserved
      lastLook_.endTaker(agg->id);
      sink_(OrderCanceled{agg->id, cfg_.id, out.residualCancelReason, agg->accountId,
                          agg->clientOrderId, out.leaves, out.filled});
    }
    if (!next())
    {
      break;
    }
  }
}

template <class Book>
typename MatchingEngine<Book>::OpenOrder MatchingEngine<Book>::asOpen(const RestingOrder& ro)
{
  return OpenOrder{ro.accountId, ro.side, ro.price, ro.leaves + ro.hidden,
                   ro.cumQty, ro.reduceOnly, ro.clientOrderId, ro.peak};
}

// The book's own record leaves out what open last-look holds took from it, and
// counts a held slice of a resting maker as executed until the maker answers.
// Nothing if the order neither rests nor would rest again if its hold is refused:
// a taker by its own terms, a maker unless it ended while it was held.
template <class Book>
std::optional<typename MatchingEngine<Book>::OpenOrder> MatchingEngine<Book>::openOrder(OrderId id) const
{
  const RestingOrder* ro = book_.find(id);
  std::optional<OpenOrder> open;
  if (ro != nullptr)
  {
    open = asOpen(*ro);
  }
  lastLook_.forEach(
      [&](const auto& h)
      {
        const bool maker = h.maker == id;
        if (!maker && h.taker != id)
        {
          return;
        }
        if (ro == nullptr && !(maker ? pub_.tracked(id) : h.takerCanRest()))
        {
          return;
        }
        if (ro == nullptr)
        {
          // Held out of the book whole: the holds are all there is to read.
          const Quantity filled = maker ? h.makerCumQtyAtHold : h.takerCumQtyAtHold;
          const Side other = h.takerSide == Side::BUY ? Side::SELL : Side::BUY;
          if (!open)
          {
            open = OpenOrder{maker ? h.makerAccount : h.takerAccount,
                             maker ? other : h.takerSide,
                             maker ? h.price : h.takerPrice,
                             Quantity{},
                             filled,
                             maker ? h.makerReduceOnly : h.takerReduceOnly,
                             maker ? h.makerClientOrderId : h.takerClientOrderId,
                             maker ? h.makerPeak : h.takerPeak};
          }
          else if (filled < open->filled)
          {
            open->filled = filled;
          }
        }
        else if (maker)
        {
          open->filled -= h.qty;
        }
        open->remaining += h.qty;
      });
  return open;
}

// The order a request means. A name an amend gave comes before the venue's own
// number: the account chose it for this order, while an equal number is some
// other order's, usually another account's. What no order of the account is
// called is the number itself, so an order also answers to the ClOrdID it was
// entered under after it has been given another.
//
// A request that carries no account acts on the orders of every account, so
// after the orders of account 0 itself it means whichever order anyone calls
// this. nullopt when that is more than one: taking either could cancel an order
// the client did not mean, and naming the account in the request settles it.
template <class Book>
std::optional<OrderId> MatchingEngine<Book>::orderNamed(OrderId id, OrderRef idIs,
                                                        uint64_t account) const
{
  if (idIs != OrderRef::ClientName)
  {
    return id;
  }
  if (const OrderId* named = names_.find(account, id))
  {
    return *named;
  }
  if (account != 0 || names_.empty())
  {
    return id;
  }
  const std::optional<uint64_t> numbered = liveOwner(id);
  if (numbered == uint64_t{0})
  {
    return id;
  }
  std::optional<OrderId> found;
  if (numbered)
  {
    found = id;
  }
  bool several = false;
  names_.forEachCalled(id, [&](OrderId named)
                       {
                         several = several || (found && *found != named);
                         found = named; });
  if (several)
  {
    return std::nullopt;
  }
  return found.value_or(id);
}

template <class Book>
void MatchingEngine<Book>::onModify(ModifyOrder m)
{
  const uint64_t calledAs = m.idIs == OrderRef::ClientName ? m.id : 0;
  bool ambiguous = false;
  if (m.idIs == OrderRef::ClientName)
  {
    const std::optional<OrderId> meant = orderNamed(m.id, m.idIs, m.accountId);
    ambiguous = !meant;
    m.id = meant.value_or(m.id);
  }
  const auto refuseAs = [&](RejectReason r, uint64_t account)
  {
    sink_(CancelRejected{m.id, m.symbol, r, account, true, m.newClientOrderId, calledAs});
  };
  if (m.symbol != cfg_.id)
  {
    refuseAs(RejectReason::UnknownSymbol, m.accountId);
    return;
  }
  if (admissionDenies(m.accountId, AdmissionDeny::DenyAmend))
  {
    credit_.countAdmissionReject();
    refuseAs(RejectReason::AmendNotPermitted, m.accountId);
    return;
  }
  if (ambiguous)
  {
    refuseAs(RejectReason::DuplicateClientOrderId, m.accountId);
    return;
  }
  // Ownership BEFORE any side effect: rejecting the order's holds is itself a
  // change to the owner's position, so a stranger must not get that far.
  const bool held = hasHoldsFor(m.id);
  const RestingOrder* cur = held ? nullptr : book_.find(m.id);
  if (cur != nullptr ? m.accountId != 0 && cur->accountId != m.accountId
                     : ownershipRefused(m.id, m.accountId))
  {
    refuseAs(RejectReason::NotOrderOwner, m.accountId);
    return;
  }
  // The amend is DECIDED before anything is touched. Rejecting the order's
  // holds (below) reshapes both the order and its reservation, so an amend
  // that is then refused would have destroyed a hold the order still needs --
  // the order survives the refusal and its holds do not. So an order with holds
  // is read through openOrder(), which counts the held slices where they are.
  const std::optional<OpenOrder> was = held             ? openOrder(m.id)
                                       : cur != nullptr ? std::optional<OpenOrder>{asOpen(*cur)}
                                                        : std::nullopt;
  if (!was)
  {
    refuseAs(RejectReason::UnknownOrder, m.accountId);
    return;
  }
  const uint64_t acct = was->accountId;
  const auto refuse = [&](RejectReason r)
  { refuseAs(r, acct); };
  if (m.newQty.raw() <= 0)
  {
    refuse(RejectReason::InvalidQuantity);
    return;
  }

  const Price newPrice = m.newPrice.raw() != 0 ? m.newPrice : was->price;
  // An amend that names no other price leaves a market order in an auction the
  // market order it was; one that does makes it a limit order.
  const bool market = newPrice == was->price && auctionMarket_.contains(m.id);
  const Quantity newLeaves =
      m.qtyMeans == AmendQty::WholeOrder ? m.newQty - was->filled : m.newQty;
  // Taking size away at the same price puts nothing new to work: it is a
  // cancel of the difference, and like a cancel it is not held up by a halt or
  // by a limit that was tightened after the order was accepted. Nor is asking
  // for no more than has been executed, whatever price it names. Any other
  // amend asks for what a new order asks for, and gets the same answer.
  const bool shrinks =
      newLeaves.raw() <= 0 || (newPrice == was->price && newLeaves <= was->remaining);
  if (const RejectReason r = shrinks ? RejectReason::None : instrumentStateRefusal();
      r != RejectReason::None)
  {
    refuse(r);
    return;
  }
  // From here on in the order validate() asks, so that an amend which breaks
  // two rules is told about the same one as a new order.
  // The minimum is about the whole order, so what is left of a partly filled
  // one may be repriced however little it is.
  if (was->filled + newLeaves < cfg_.minQty && newLeaves.raw() > 0 && newLeaves < was->remaining)
  {
    refuse(RejectReason::InvalidQuantity);
    return;
  }
  if (!cfg_.lotSize.isZero() && (m.newQty.raw() % cfg_.lotSize.raw()) != 0)
  {
    refuse(RejectReason::LotSizeViolation);
    return;
  }

  NewOrder re;
  re.id = m.id;
  re.symbol = cfg_.id;
  re.side = was->side;
  re.type = market ? OrderType::MARKET : OrderType::LIMIT;
  re.price = newPrice;
  re.quantity = newLeaves;
  re.tif = TimeInForce::GTC;
  re.accountId = acct;
  re.reduceOnly = was->reduceOnly;  // preserve reduce-only across the modify

  // Measured after the reduce-only cap, as it is for a new order.
  if (!shrinks)
  {
    (void)perpRiskGate(re);
  }
  const RejectReason bad =
      shrinks ? RejectReason::None : peakRefusal(was->peak, re.quantity);
  if (const RejectReason r =
          shrinks || bad != RejectReason::None ? bad : sizeLimitRefusal(re);
      r != RejectReason::None)
  {
    refuse(r);
    return;
  }
  re.quantity = newLeaves;
  // The price even when the amend names none: the instrument can have been
  // retuned since the order was admitted, and size is not added at a price a
  // new order could not have.
  if (const RejectReason r = shrinks || market ? RejectReason::None : priceRefusal(newPrice);
      r != RejectReason::None)
  {
    refuse(r);
    return;
  }
  // A market order waits at the edge of the band, which can have moved to where
  // the book has no levels since it was taken.
  if (market && !shrinks && !book_.canRest(marketRestPrice(re.side, newPrice)))
  {
    refuse(RejectReason::InvalidPrice);
    return;
  }

  // Before the band below, which halts the instrument: an amend sent twice is
  // refused for its name and must not do that.
  // A request that calls itself what it calls the order brings no name.
  const bool renames = m.newClientOrderId != 0 && m.newClientOrderId != calledAs &&
                       m.newClientOrderId != was->clientOrderId;
  if (renames && nameTaken(acct, m.newClientOrderId, m.accountId))
  {
    refuse(RejectReason::DuplicateClientOrderId);
    return;
  }

  const bool trading = tradingStatus() == TradingStatus::Trading;
  int64_t luldLo = 0, luldHi = 0;
  const bool luldOn = trading && luldBand(luldLo, luldHi);
  if (luldOn && !shrinks && beyondLuld(re.side, newPrice, luldLo, luldHi))
  {
    refuse(RejectReason::LuldBreach);
    tripLuldHalt();
    return;
  }

  // Accepted. Resolve (reject) any last-look holds referencing this order
  // before reshaping it: both modify paths re-shape the order and its
  // reservation, and a hold left behind would later settle against a
  // reservation that no longer covers it. This restores the held slice to the
  // book, so the resting record is read only now.
  if (held)
  {
    rejectHoldsFor(m.id);
    cur = book_.find(m.id);
    if (cur == nullptr)  // the book had no room for the slice the hold gave back
    {
      refuseAs(RejectReason::UnknownOrder, m.accountId);
      return;
    }
  }

  // The order's running cumQty from before this modify. A reduce-in-
  // place never trades (unaffected); a re-enter starts a fresh cross() whose
  // own MatchOutcome::filled knows nothing about fills from the order's
  // earlier life, so this is added back onto every report the re-enter path
  // emits below.
  const Quantity curCumQty = cur->cumQty;
  // An amend that brings no name keeps the one the submitter gave the order:
  // the order is the same order, and the submitter is still reconciling against
  // the name it chose. One that brings a name takes it here, before anything is
  // reported or matched: from now on the order goes by it, and if it does not
  // live through the amend, forgetOrder() has it to forget.
  re.clientOrderId = cur->clientOrderId;
  uint64_t nameBefore = 0;
  if (renames)
  {
    nameBefore = cur->clientOrderId;
    re.clientOrderId = m.newClientOrderId;
    (void)clOrdIds_.duplicate(acct, m.newClientOrderId, now_.raw(), cfg_.clOrdIdWindowNs);
    names_.rename(m.id, acct, m.newClientOrderId);
  }
  // A modify re-enters matching as a fresh aggressor, so it must carry every
  // control the original order was admitted with. Rebuilding the order from
  // its price and size alone would silently drop them. post-only is the one
  // that costs money when it goes missing: the amended order re-enters as a
  // plain aggressor and lifts the book the original was guaranteed never to
  // touch. The iceberg peak is the one that costs secrecy: without it the
  // whole remaining size re-rests as displayed.
  re.stp = stpOf(m.id);
  re.session = sessionOf(m.id);
  re.postOnly = cur->postOnly;
  re.lastLook = cur->lastLook;
  re.visibleQuantity = cur->peak;

  // The whole order is asked to be no more than what it has already executed:
  // there is nothing left of it to work.
  if (newLeaves.raw() <= 0)
  {
    const Quantity left = cur->leaves + cur->hidden;
    book_.cancel(m.id);
    releaseReservation(m.id);
    forgetOrder(m.id);
    // To the client this is a cancel it asked for, so it is reported as one: the
    // order did not live to be called anything new.
    sink_(OrderCanceled{m.id, m.symbol, CancelReason::UserRequested, acct,
                        renames ? nameBefore : re.clientOrderId, left, curCumQty,
                        acct == m.accountId && m.newClientOrderId != calledAs ? m.newClientOrderId : 0});
    return;
  }

  // Only shrinking: reduce in place, keeping time priority. It is not a new
  // order, so nothing that is asked of one can take it off the book. An iceberg
  // gives up its reserve before what it shows. The reservation for the freed
  // quantity is released (proportional -- works for spot quote/base and perp IM
  // alike) so the trader regains that buying power.
  if (shrinks)
  {
    const int64_t before = cur->leaves.raw() + cur->hidden.raw();
    book_.reduceTotal(m.id, newLeaves);
    releaseReservationPro(m.id, before, newLeaves.raw());
    if (renames)
    {
      book_.rename(m.id, re.clientOrderId);
    }
    sink_(OrderModified{m.id, m.symbol, newPrice, newLeaves, true, acct, re.clientOrderId, curCumQty,
                        book_.find(m.id)->leaves, nameBefore});
    return;
  }

  // Price change or size increase: re-enter at the tail (lost priority). The
  // old reservation is released and buying power is RE-CHECKED at the new
  // price/qty -- a reprice-up must not leave the order under-collateralized.
  book_.cancel(m.id);
  releaseReservation(m.id);
  if (!market)
  {
    auctionMarket_.erase(m.id);
  }

  // Perp risk gate: a modified perp order re-enters matching HERE, not through
  // onNew, so it must run the same reduce-only cap + position-cap checks (spot:
  // perpRiskGate is a no-op). reduceOnly is carried from the resting record onto
  // `re` above, so perpRiskGate re-caps it to the current position -- a modify
  // can neither grow past maxPositionQty nor flip a reduce-only order.
  if (const RejectReason r = perpRiskGate(re); r != RejectReason::None)
  {
    forgetOrder(m.id);  // order was already canceled above -> stays gone
    sink_(OrderRejected{m.id, m.symbol, r, acct, re.clientOrderId, curCumQty, true});
    return;
  }
  if (!reserveFunds(re))  // cannot fund the modified order -> reject; order is gone
  {
    forgetOrder(m.id);
    sink_(OrderRejected{m.id, m.symbol, RejectReason::InsufficientFunds, acct, re.clientOrderId,
                        curCumQty, true});
    return;
  }
  if (tradingStatus() != TradingStatus::Trading)
  {
    // An auction accumulates without matching: the order goes back at its new
    // terms.
    if (market)
    {
      re.price = marketRestPrice(re.side, newPrice);
    }
    MatchOutcome rests;
    rests.leaves = re.quantity;
    rests.residualRests = true;
    finishAmend(re, curCumQty, nameBefore, rests);
    return;
  }
  const MatchOutcome out =
      matcher_.cross(re, book_, [this]()
                     { return ++tradeSeq_; }, emit_, curCumQty);
  stampFreshHolds();
  finishAmend(re, curCumQty, nameBefore, out);
  if (out.reject != RejectReason::None)
  {
    return;
  }
  processTriggers();  // a reprice-into-cross may have moved the last price
  // The same post-trade check a new order gets: the amended order stays inside
  // its own limit, the stops its trades set off do not have to.
  if (luldOn && hasLast_ && (luldHi < lastPrice_.raw() || lastPrice_.raw() < luldLo))
  {
    tripLuldHalt();
  }
}

// Where an amended order went. It left the book before it was matched again,
// so every way the match can end has to say so. Reporting only the resting
// case acks a working order that is not on the book, leaves its reservation
// frozen and keeps its slot in the per-account open-order cap -- a phantom the
// owner cannot cancel, because cancel answers UnknownOrder.
template <class Book>
void MatchingEngine<Book>::finishAmend(const NewOrder& re, Quantity filledBefore, uint64_t nameBefore,
                                       const MatchOutcome& out)
{
  if (out.reject != RejectReason::None)
  {
    releaseReservation(re.id);
    forgetOrder(re.id);
    sink_(OrderRejected{re.id, re.symbol, out.reject, re.accountId, re.clientOrderId, filledBefore,
                        true});
    return;
  }
  // out.filled is only what this re-cross filled; filledBefore is what the
  // order filled in its life BEFORE the modify -- both count toward the
  // order's real running total.
  const Quantity filled = filledBefore + out.filled;
  if (out.residualCanceled)
  {
    // Self-trade prevention or a fill-time risk block killed the re-entering
    // order. Held slices stay reserved: their accept still has to settle.
    releaseReservationExceptHeld(re.id);
    forgetOrder(re.id);
    lastLook_.endTaker(re.id);
    sink_(OrderCanceled{re.id, re.symbol, out.residualCancelReason, re.accountId, re.clientOrderId,
                        out.leaves, filled});
    return;
  }
  Quantity shown{};  // nothing, unless a part of it stands in the book
  if (out.residualRests)
  {
    RestingOrder ro = asResting(re, re.price, out.leaves, filled);
    shown = ro.leaves;
    if (restOnBook(re.side, ro) != RejectReason::None)
    {
      // The amend already lifted the order off the book, so there is no
      // original left to keep: the order is gone and its owner is told so,
      // rather than being sent an OrderModified about an order on no book.
      releaseReservationExceptHeld(re.id);
      forgetOrder(re.id);
      lastLook_.endTaker(re.id);
      sink_(OrderCanceled{re.id, re.symbol, CancelReason::BookRefused, re.accountId,
                          re.clientOrderId, out.leaves, filled});
      return;
    }
    trackResting(re.id, re.accountId, re.stp, re.session);
    releaseAboveRestingPrice(re.id);
  }
  // What the re-cross left in a last-look hold has not traded and is still the
  // owner's, like on every other report (engine::LastLook::onFill).
  sink_(OrderModified{re.id, re.symbol, re.price, out.leaves + lastLook_.heldQtyFor(re.id), false,
                      re.accountId, re.clientOrderId, filled, shown, nameBefore});
}

template <class Book>
void MatchingEngine<Book>::onCancel(CancelOrder c)
{
  const uint64_t calledAs = c.idIs == OrderRef::ClientName ? c.id : 0;
  const std::optional<OrderId> meant = orderNamed(c.id, c.idIs, c.accountId);
  c.id = meant.value_or(c.id);
  // A request that calls itself what it calls the order brings no name.
  const uint64_t request = c.clientOrderId != calledAs ? c.clientOrderId : 0;
  const auto refuse = [&](RejectReason r)
  { sink_(CancelRejected{c.id, c.symbol, r, c.accountId, false, request, calledAs}); };
  if (c.symbol != cfg_.id)
  {
    refuse(RejectReason::UnknownSymbol);
    return;
  }
  if (admissionDenies(c.accountId, AdmissionDeny::DenyCancel))
  {
    credit_.countAdmissionReject();
    refuse(RejectReason::CancelNotPermitted);
    return;
  }
  if (!meant)
  {
    refuse(RejectReason::DuplicateClientOrderId);
    return;
  }
  if (ownershipRefused(c.id, c.accountId))
  {
    refuse(RejectReason::NotOrderOwner);
    return;
  }
  // Cancel-while-held: deterministically resolve (reject) the order's holds
  // BEFORE removing it. The reject restores held quantity to the book (so the
  // cancel below removes ALL of it and releases the full reservation), and a
  // later accept of the same heldId is impossible (UnknownOrder) -- without
  // this, releaseReservation would strip the held slice and the accept would
  // settle through the unchecked-debit path, breaking conservation.
  rejectHoldsFor(c.id);
  // The report goes to the owner of the order. The name of a request somebody
  // else sent would mean nothing there, or another of the owner's orders.
  const auto requestTo = [&](uint64_t owner)
  { return owner == c.accountId ? request : 0; };
  const uint64_t restingAcct = ownerOf(c.id);
  if (auto ro = book_.cancel(c.id))
  {
    releaseReservation(c.id);
    forgetOrder(c.id);
    sink_(OrderCanceled{c.id, c.symbol, CancelReason::UserRequested, restingAcct,
                        ro->clientOrderId, ro->leaves + ro->hidden, ro->cumQty,
                        requestTo(restingAcct)});
  }
  else if (!cancelPendingStop(c.id, CancelReason::UserRequested,
                              requestTo(stops_.accountOf(c.id))))
  {
    refuse(RejectReason::UnknownOrder);
  }
}

// Whether `actor` is barred from acting on the order `id` names.
//
// An order id is one global namespace and the client picks the numbers in it,
// so an id proves nothing about who sent the command that carries it. What
// does carry the authorization claim is accountId: GatewaySession overwrites
// it with the session's authenticated account on every account-bearing
// command, precisely so a client cannot write someone else's number there.
// Checking the claim against the order it names is the other half of that,
// and without it the id alone is the capability -- modify, cancel and quote
// all address orders by id.
//
// accountId 0 is the "unbound / trusted-transport" sentinel the session
// itself documents: an in-process embedder, a replay driver and the
// single-tenant configuration all act as 0 and keep full control.
//
// An id nobody owns is not refused here. It is unknown, and the caller's own
// unknown-order path says so -- answering "not yours" to an id that does not
// exist would turn every rejection into an existence oracle.
template <class Book>
bool MatchingEngine<Book>::ownershipRefused(OrderId id, uint64_t actor) const
{
  if (actor == 0)
  {
    return false;
  }
  const std::optional<uint64_t> owner = liveOwner(id);
  return owner && *owner != actor;
}

// Account of the order the venue numbers `id`, wherever it waits: on the book,
// as a stop, or held whole by last look. nullopt when there is no such order.
template <class Book>
std::optional<uint64_t> MatchingEngine<Book>::liveOwner(OrderId id) const
{
  if (const uint64_t* owner = pub_.trackedOwner(id))
  {
    return *owner;
  }
  if (stops_.contains(id))
  {
    return stops_.accountOf(id);
  }
  return heldAccount(id);
}

}  // namespace lrvx::venue

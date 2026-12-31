/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/event_sink.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/paper_side.h"
#include "lrvx/book/resting_order.h"
#include "lrvx/util/base/scale_check.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace lrvx::venue
{

struct MatchOutcome
{
  Quantity filled{};
  Quantity leaves{};
  bool takerComplete{false};
  RejectReason reject{RejectReason::None};  // nothing filled when set
  bool residualRests{false};                // GTC limit remainder should rest
  bool residualCanceled{false};             // IOC / MARKET / STP remainder killed
  CancelReason residualCancelReason{CancelReason::UserRequested};
};

// How much of a prospective bite may actually trade, decided by the engine at
// FILL time rather than at admission (see Matcher::setFillLimitHook). `qty` is
// the allowed quantity (the tighter of the two legs), never more than the
// requested one; when it is zero exactly one of the blocked flags says which
// leg refused, and `reason` is the cancel reason that leg earns. The per-leg
// limits are kept separately because pro-rata allocates a whole level at once:
// it bounds each participant by `makerQty` and the level's total by `takerQty`.
struct FillLimit
{
  Quantity qty{};
  Quantity makerQty{};
  Quantity takerQty{};
  bool makerBlocked{false};
  bool takerBlocked{false};
  // The limit behind `qty`, and the one behind `takerQty` on its own: when the
  // maker is the tighter leg the two differ.
  CancelReason reason{CancelReason::ReduceOnlyNotReducing};
  CancelReason takerReason{CancelReason::ReduceOnlyNotReducing};
};

// Signed position changes (raw contracts) of the trades an all-or-none order has
// made on paper, keyed by account. A crossing range holds a handful of distinct
// accounts, so a linear scan beats a hash map here and allocates nothing after
// the first few entries.
class PositionDeltas
{
 public:
  int64_t of(uint64_t account) const noexcept
  {
    for (const auto& [a, d] : v_)
    {
      if (a == account)
      {
        return d;
      }
    }
    return 0;
  }
  void add(uint64_t account, int64_t delta)
  {
    for (auto& [a, d] : v_)
    {
      if (a == account)
      {
        d += delta;
        return;
      }
    }
    v_.emplace_back(account, delta);
  }
  void clear() noexcept { v_.clear(); }

 private:
  std::vector<std::pair<uint64_t, int64_t>> v_;
};

namespace detail
{
inline Quantity qmin(Quantity a, Quantity b) noexcept { return (a < b) ? a : b; }
inline Side opposite(Side s) noexcept { return s == Side::BUY ? Side::SELL : Side::BUY; }

// Self-trade-prevention scope is resolved per Matcher via account->firm-group
// membership (Matcher::stpScope); account-level STP is the default when no group
// is registered.

inline bool crosses(Side takerSide, Price takerPrice, OrderType type, Price restingPrice) noexcept
{
  if (type == OrderType::MARKET)
  {
    return true;
  }
  return takerSide == Side::BUY ? takerPrice >= restingPrice : takerPrice <= restingPrice;
}
}  // namespace detail

template <class Book>
class Matcher
{
 public:
  explicit Matcher(MatchPolicy policy = MatchPolicy::PriceTimeFifo) noexcept : policy_(policy) {}

  MatchPolicy policy() const noexcept { return policy_; }

  // takerCumSoFar: the taker's own CONFIRMED fill total within this
  // cross, as of the moment this hold opens -- prior real (non-held) fills
  // earlier in the same sweep, never including this held qty itself (not
  // yet confirmed). Lets the hold's FillHeld/FillRejected report FIX 14
  // (CumQty) honestly.
  using LastLookHook = std::function<void(const RestingOrder& maker, Quantity fill,
                                          const NewOrder& taker, Quantity takerCumSoFar)>;
  void setLastLookHook(LastLookHook hook) { onLastLook_ = std::move(hook); }

  // Called before the matcher itself removes a resting order (self-trade
  // prevention, or a fill-time risk block). The engine resolves that order's
  // open last-look holds and returns true if it resolved any, i.e. it may have
  // put restored quantity back on the book and the level must be re-peeked.
  // Every other path that removes an order resolves its holds first; the
  // matcher-owned removals reach that discipline through this hook.
  //
  // `taker` is the aggressor of the sweep under way. A hold this very sweep
  // took gives its quantity back to `leaves` and not to the book: the
  // aggressor is still matching, and it rests or ends once, when the sweep does.
  using RestingHoldHook =
      std::function<bool(OrderId resting, OrderId taker, Quantity& leaves)>;
  void setRestingHoldHook(RestingHoldHook hook) { onRestingHolds_ = std::move(hook); }

  // How much of a resting order its open last-look holds have. Asks only.
  using RestingHeldHook = std::function<Quantity(OrderId resting)>;
  void setRestingHeldHook(RestingHeldHook hook) { onRestingHeld_ = std::move(hook); }

  // Called when a resting order is trimmed in place (STP decrement) with the
  // quantity before and after. The matcher does not own reservations; the
  // engine frees the part that no longer rests.
  using RestingReducedHook = std::function<void(OrderId resting, int64_t fromQtyRaw, int64_t toQtyRaw)>;
  void setRestingReducedHook(RestingReducedHook hook) { onRestingReduced_ = std::move(hook); }

  // Called for every prospective bite so the engine can re-check the risk
  // limits that depend on state a resting order was NOT sized against (perp
  // reduce-only and the position cap: the position moves while the order
  // rests). Reads engine state only, so it reproduces on replay.
  using FillLimitHook = std::function<FillLimit(const RestingOrder& maker, const NewOrder& taker,
                                                Quantity want)>;
  void setFillLimitHook(FillLimitHook hook) { onFillLimit_ = std::move(hook); }

  // The same question as the fill-limit hook, asked about a state that has not
  // happened yet: `deltas` carries the signed position change each account
  // would already have taken on earlier in the same sweep. An all-or-none order
  // is swept on paper first, and there no print has moved a position.
  using FillLimitDryHook = std::function<FillLimit(const RestingOrder& maker,
                                                   const NewOrder& taker, Quantity want,
                                                   const PositionDeltas& deltas)>;
  void setFillLimitDryHook(FillLimitDryHook hook) { onFillLimitDry_ = std::move(hook); }

  // Firm-group STP: map an account to a firm/group id so self-trade prevention
  // fires across all accounts of the same firm, not just the same account.
  // group 0 removes the membership (back to account-level STP), keeping the
  // table canonical for the checkpoint state hash.
  void setStpGroup(uint64_t account, uint64_t group)
  {
    if (group == 0)
    {
      stpGroup_.erase(account);
    }
    else
    {
      stpGroup_[account] = group;
    }
  }

  // Live STP-group table (checkpoint serialization / state hash / clone).
  const std::unordered_map<uint64_t, uint64_t>& stpGroups() const noexcept { return stpGroup_; }

  // Defensive-path counter: pro-rata allocation met a resting lastLook maker
  // (possible only when admission was bypassed) and skipped it instead of
  // filling it as firm. See crossProRata.
  uint64_t skippedLastLookProRata() const noexcept { return skippedLastLookProRata_; }

  // Pro-rata allocation excluded a maker whose fill-time risk limit left it
  // nothing to trade (perp reduce-only against a position that moved, or the
  // position cap). See crossProRata.
  uint64_t skippedRiskProRata() const noexcept { return skippedRiskProRata_; }

  // All-or-none accounting, in the order the questions are asked:
  // how many orders were checked, how many of those met a maker a risk limit would
  // not let trade in full, and how many ended in a refusal. The middle one is
  // the population that a "refuse on any risk-limited maker in range" rule
  // would refuse, so it says what that rule would cost on live flow.
  uint64_t fillOrKillPrechecks() const noexcept { return fokPrechecks_; }
  uint64_t fillOrKillRiskConstrained() const noexcept { return fokRiskConstrained_; }
  uint64_t fillOrKillRejected() const noexcept { return fokRejected_; }

  // priorCumQty (default 0): the taker's own life-to-date cumulative
  // fill BEFORE this call -- nonzero only when the caller re-enters matching
  // for an order that already traded in an earlier life (onModify's
  // re-enter-at-the-tail path). Every taker-leg OrderExecuted/OrderAccepted/
  // OrderCanceled this call emits reports priorCumQty + what fills here, so
  // an amended order's CumQty does not reset to 0 across the amend.
  MatchOutcome cross(const NewOrder& order, Book& book,
                     const std::function<uint64_t()>& nextTradeId, const EventSink& sink,
                     Quantity priorCumQty = {}) const
  {
    MatchOutcome refused;
    // POST_ONLY: must never take. Reject outright if the opposite top crosses.
    if (order.postOnly)
    {
      if (const RestingOrder* top = book.peekBest(detail::opposite(order.side));
          top && detail::crosses(order.side, order.price, order.type, top->price))
      {
        refused.reject = RejectReason::PostOnlyWouldCross;
        return refused;
      }
    }
    if (order.tif == TimeInForce::FOK && !canFillWhole(order, book))
    {
      refused.reject = RejectReason::FillOrKillUnfulfillable;
      return refused;
    }
    return sweep(order, book, nextTradeId, sink, priorCumQty);
  }

  // The highest price an order sent into this book now can trade at: that of the
  // last level a purchase gets to, or of the first one a sale meets. Zero when
  // nothing here can trade with it.
  Price highestPrice(const NewOrder& order, const Book& book) const
  {
    static thread_local PositionDeltas deltas;
    static thread_local std::vector<const RestingOrder*> icebergs;  // of the level
    deltas.clear();
    icebergs.clear();
    Price highest{};
    int64_t left = order.quantity.raw();
    // Takes what m shows, or, once the level had its turn, what it hides. False
    // when the sweep gets no further.
    const auto trade = [&](const RestingOrder& m, bool hidden)
    {
      const Quantity want = hidden ? m.hidden : m.leaves;
      int64_t takes = want.raw();
      if (!onFillLimitDry_)
      {
        takes += m.hidden.raw();
      }
      else
      {
        const FillLimit lim = onFillLimitDry_(m, order, want, deltas);
        if (lim.qty.raw() <= 0)
        {
          return !lim.takerBlocked;
        }
        if (!hidden && !m.hidden.isZero())
        {
          icebergs.push_back(&m);
        }
        if (m.lastLook && onLastLook_)
        {
          // A hold takes all of it and moves no position. What a peak gave up
          // comes back if a limit pulls the order before the next one.
          takes = m.hidden.isZero() ? takes : 0;
        }
        else
        {
          takes = lim.qty.raw();
          deltas.add(m.accountId, m.side == Side::BUY ? takes : -takes);
          deltas.add(order.accountId, order.side == Side::BUY ? takes : -takes);
        }
      }
      highest = std::max(highest, m.price);
      left -= takes;
      return left > 0 && order.side == Side::BUY;
    };
    // Peaks take turns with the rest of the level, so a reduce-only iceberg gets
    // only the position the other orders of its account leave it.
    const auto tradeHidden = [&]
    {
      for (const bool reduceOnly : {false, true})
      {
        for (const RestingOrder* m : icebergs)
        {
          if (m->reduceOnly == reduceOnly && !trade(*m, true))
          {
            return false;
          }
        }
      }
      icebergs.clear();
      return true;
    };
    std::optional<Price> last;  // the level an order of its own ends the sweep at
    book.walkAgainst(order.side, [&](const RestingOrder& m)
                     {
      if ((last && m.price != *last) ||
          !detail::crosses(order.side, order.price, order.type, m.price))
      {
        return false;
      }
      if (!icebergs.empty() && icebergs.front()->price != m.price && !tradeHidden())
      {
        return false;
      }
      if (order.stp != STPMode::None && stpScope(m.accountId) == stpScope(order.accountId))
      {
        if (order.stp == STPMode::CancelOldest)
        {
          return true;
        }
        // With a hold open the order first goes to the tail of its level, the
        // held part with it, and the rest of the level trades before it.
        const Quantity held = onRestingHeld_ ? onRestingHeld_(m.id) : Quantity{};
        const bool ends = order.stp != STPMode::Decrement;
        if (!ends)
        {
          left -= (m.leaves + m.hidden + held).raw();
        }
        if (!held.isZero() && (ends || left <= 0))
        {
          last = m.price;
        }
        return last.has_value() || (!ends && left > 0);
      }
      return trade(m, false); });
    return highest;
  }

 private:
  // One sweep of the opposite side, whichever policy allocates it. `book` is the
  // book, or the paper side an all-or-none order is tried on.
  template <class SweptBook, class NextTradeId, class Sink>
  MatchOutcome sweep(const NewOrder& order, SweptBook& book, const NextTradeId& nextTradeId,
                     const Sink& sink, Quantity priorCumQty) const
  {
    return policy_ == MatchPolicy::ProRata
               ? crossProRata(order, book, nextTradeId, sink, priorCumQty)
               : crossPriceTime(order, book, nextTradeId, sink, priorCumQty);
  }

  template <class SweptBook, class NextTradeId, class Sink>
  MatchOutcome crossPriceTime(const NewOrder& order, SweptBook& book,
                              const NextTradeId& nextTradeId, const Sink& sink,
                              Quantity priorCumQty) const
  {
    using namespace detail;
    MatchOutcome out;
    const Side restingSide = opposite(order.side);
    const bool isMarket = order.type == OrderType::MARKET;
    const bool limited = hasFillLimit(book, order);
    Quantity leaves = order.quantity;
    bool takerCanceledBySTP = false;
    bool takerRiskBlocked = false;
    CancelReason takerRiskReason = CancelReason::ReduceOnlyNotReducing;
    std::optional<OrderId> lastHeld;  // the maker the previous pass took a hold from

    while (!leaves.isZero())
    {
      const RestingOrder* m = book.peekBest(restingSide);
      if (m == nullptr || !crosses(order.side, order.price, order.type, m->price))
      {
        break;
      }

      switch (applySelfTradePrevention(order, *m, book, leaves, sink))
      {
        case StpOutcome::NotApplicable:
          break;
        case StpOutcome::RePeek:
          continue;  // the book changed under us: re-read the best maker
        case StpOutcome::CancelTaker:
          takerCanceledBySTP = true;
          break;
      }
      if (takerCanceledBySTP)
      {
        break;
      }

      // Only the displayed peak is executable per bite; the book refills the
      // hidden reserve (and re-queues at the tail) inside fillBest.
      const Quantity want = qmin(leaves, m->leaves);
      if (want.isZero())
      {
        // A maker with nothing left, still at the top of the book, is a book
        // that failed to take a filled order down. Filling zero from it,
        // forever, is the hang found under a broken LadderBook:
        // every pass printed a zero-size trade and the taker's remainder
        // never moved. Stop the sweep; the remainder rests or is refused by
        // its own type, and the golden driver's event budget names the run.
        break;
      }
      Quantity allowed = want;
      if (limited)
      {
        // Fill-time risk re-check (perp reduce-only / position cap). A resting
        // order was sized against the position it saw at admission; by the time
        // it fills that position can be smaller, gone, or on the other side.
        // The disallowed part of the bite simply does not trade.
        const FillLimit lim = fillLimit(book, *m, order, want);
        allowed = lim.qty;
        if (allowed.isZero())
        {
          if (lim.makerBlocked)
          {
            // The maker can no longer trade at all: pull it, holds first (same
            // discipline as the STP removal above). The report carries the
            // maker's own clientOrderId for the same reason the STP cancels do:
            // it is the owner's only word about an order it never cancelled.
            const OrderId blockedId = m->id;
            const uint64_t blockedAcct = m->accountId;
            const uint64_t blockedClOrd = m->clientOrderId;
            if (resolveHolds(book, blockedId, order.id, leaves))
            {
              continue;  // hook may have reshaped the book -- re-peek
            }
            sink(OrderCanceled{blockedId, order.symbol, lim.reason, blockedAcct, blockedClOrd,
                               m->leaves + m->hidden, m->cumQty});
            book.cancel(blockedId);
            continue;
          }
          takerRiskBlocked = true;  // the aggressor is the blocked leg: stop the sweep
          takerRiskReason = lim.reason;
          break;
        }
      }

      // Last look: the maker holds this fill pending its decision. Reserve the
      // hit size out of the book and hand it to the engine; no trade yet.
      //
      // A hold moves no position, so the limit that cut the bite short would cut
      // the next one to the same size, down to one unit at a time. The first hold
      // on a maker is what the limit allows now; if the same maker is up again,
      // the second is all of the rest, and the accept measures it once more.
      if (m->lastLook && onLastLook_)
      {
        const Quantity heldQty = (lastHeld == m->id) ? want : allowed;
        lastHeld = m->id;
        onLastLook_(*m, heldQty, order, priorCumQty + out.filled);
        book.fillBest(restingSide, heldQty);
        leaves -= heldQty;
        continue;
      }

      const Quantity fill = allowed;
      const OrderId makerId = m->id;
      const uint64_t makerAccount = m->accountId;
      const uint64_t makerClOrd = m->clientOrderId;
      const Price makerPrice = m->price;
      // Total (displayed + hidden) remaining after this fill -- so an iceberg
      // reports leaves/complete against its whole size, not just the peak.
      const Quantity makerTotalAfter = (m->leaves + m->hidden) - fill;
      // Displayed peak remaining (for the public feed): a partial peak fill leaves
      // (peak - fill) shown; a full-peak lift refills to min(peak, hidden). Must
      // be read before fillBest, which refills/re-queues and may invalidate `m`.
      const Quantity makerDisplayAfter =
          (fill < m->leaves) ? (m->leaves - fill) : qmin(m->peak, m->hidden);
      // Maker's running cumQty after this fill. Read before fillBest,
      // same invalidation reason as makerDisplayAfter above.
      const Quantity makerCumAfter = m->cumQty + fill;

      sink(Trade{nextTradeId(), order.symbol, makerPrice, fill, makerId, order.id, order.side,
                 makerAccount, order.accountId});

      book.fillBest(restingSide, fill);  // may invalidate `m`
      leaves -= fill;
      out.filled += fill;

      sink(OrderExecuted{makerId, order.symbol, fill, makerTotalAfter, false,
                         makerTotalAfter.isZero(), makerPrice, makerDisplayAfter, makerAccount,
                         makerClOrd, makerCumAfter});
      sink(OrderExecuted{order.id, order.symbol, fill, leaves, true, leaves.isZero(), makerPrice,
                         leaves, order.accountId, order.clientOrderId, priorCumQty + out.filled});
    }

    out.leaves = leaves;

    if (takerCanceledBySTP)
    {
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::SelfTradePrevention;
    }
    else if (takerRiskBlocked)
    {
      // The aggressor's own limit stopped the sweep: what it was allowed to
      // trade traded, and the rest is killed with the reason it earned rather
      // than resting as an order that may never fill within its limit.
      out.residualCanceled = true;
      out.residualCancelReason = takerRiskReason;
    }
    else if (leaves.isZero())
    {
      out.takerComplete = true;
    }
    else if (isMarket)
    {
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::MarketResidual;
    }
    else if (order.tif == TimeInForce::IOC)
    {
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::ImmediateOrCancelResidual;
    }
    else if (order.tif == TimeInForce::FOK)
    {
      // All-or-none: a FOK that did not fully fill must be killed, never rest.
      // canFillWhole should already have refused it; this is the safety net so a
      // FOK residual can never become a resting GTC.
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::FillOrKillResidual;
    }
    else
    {
      out.residualRests = true;  // GTC / GTD / POST_ONLY that did not cross
    }

    return out;
  }

  // Whether an all-or-none order trades in full. The order is swept on paper, by
  // the code that will sweep the book, so what counts as depth is not described
  // a second time: an order of the owner's own, one that a fill-time limit cuts
  // short, the reserve of an iceberg behind the queue of its level.
  //
  // The limits are asked here and nowhere else. The sweep of the book spends the
  // answers in the order they were given: a different one arriving after the
  // first print could not be acted on, a venue does not un-print a trade.
  bool canFillWhole(const NewOrder& order, const Book& book) const
  {
    ++fokPrechecks_;
    rehearsal_.reset();
    const bool fills = rehearse(order, book);
    fokRiskConstrained_ += rehearsal_.constrained ? 1 : 0;
    fokRejected_ += fills ? 0 : 1;
    return fills;
  }

  bool rehearse(const NewOrder& order, const Book& book) const
  {
    const bool isMarket = order.type == OrderType::MARKET;
    if (onLastLook_ || policy_ == MatchPolicy::ProRata)
    {
      // Last-look depth is not firm. One such order inside the crossing range is
      // enough to refuse: a print followed by a hold is exactly the outcome
      // all-or-none exists to rule out. So no sweep of this order meets one.
      bool firm = true;
      book.availableWithinExcl(order.side, order.price, isMarket, [&](const RestingOrder& m)
                               {
                                 firm = firm && (!m.lastLook || preventsSelfTrade(order, m));
                                 return true; });
      if (!firm)
      {
        return false;
      }
    }
    if (!onFillLimitDry_ && order.stp == STPMode::None)
    {
      return !(book.availableWithin(order.side, order.price, isMarket) < order.quantity);
    }
    const uint64_t skipped = skippedRiskProRata_;
    rehearsal_.side.open(book, detail::opposite(order.side));
    const MatchOutcome out = sweep(
        order, rehearsal_.side, []
        { return uint64_t{0}; },
        [&](const auto& e)
        {
          if constexpr (std::is_same_v<std::decay_t<decltype(e)>, Trade>)
          {
            const int64_t takes = order.side == Side::BUY ? e.quantity.raw() : -e.quantity.raw();
            rehearsal_.deltas.add(e.takerAccount, takes);
            rehearsal_.deltas.add(e.makerAccount, -takes);
          }
        },
        Quantity{});
    skippedRiskProRata_ = skipped;
    return out.takerComplete;
  }

  // What a sweep asks and does outside the side it sweeps, on the book and on
  // paper.
  bool hasFillLimit(const Book&, const NewOrder& order) const
  {
    return order.tif == TimeInForce::FOK ? !rehearsal_.limits.empty()
                                         : static_cast<bool>(onFillLimit_);
  }
  bool hasFillLimit(const PaperSide<Book>&, const NewOrder&) const
  {
    return static_cast<bool>(onFillLimitDry_);
  }

  FillLimit fillLimit(const Book&, const RestingOrder& maker, const NewOrder& order,
                      Quantity want) const
  {
    if (order.tif != TimeInForce::FOK)
    {
      return onFillLimit_(maker, order, want);
    }
    const auto& limits = rehearsal_.limits;
    size_t& next = rehearsal_.next;
    if (next < limits.size() && limits[next].maker == maker.id)
    {
      return limits[next++].limit;
    }
    // An order at its limit that took its holds back went to the tail of its
    // level, and is met there again. It is still at its limit.
    const auto asked = std::find_if(limits.begin(), limits.begin() + next,
                                    [&](const auto& a)
                                    { return a.maker == maker.id && a.limit.makerBlocked; });
    return asked != limits.begin() + next ? asked->limit : FillLimit{};
  }
  FillLimit fillLimit(const PaperSide<Book>&, const RestingOrder& maker, const NewOrder& order,
                      Quantity want) const
  {
    const FillLimit lim = onFillLimitDry_(maker, order, want, rehearsal_.deltas);
    rehearsal_.constrained =
        rehearsal_.constrained || lim.qty < detail::qmin(want, maker.leaves);
    rehearsal_.limits.push_back({maker.id, lim});
    return lim;
  }

  // The hook may give quantity back to the book: true means re-peek.
  bool resolveHolds(const Book&, OrderId resting, OrderId taker, Quantity& leaves) const
  {
    return onRestingHolds_ && onRestingHolds_(resting, taker, leaves);
  }
  bool resolveHolds(const PaperSide<Book>&, OrderId, OrderId, Quantity&) const { return false; }

  // Self-trade-prevention scope of an account: its firm group if registered,
  // else the account itself (identity -- account-level STP). Fast path when no
  // groups are configured.
  uint64_t stpScope(uint64_t account) const
  {
    if (stpGroup_.empty())
    {
      return account;
    }
    auto it = stpGroup_.find(account);
    return it == stpGroup_.end() ? account : it->second;
  }

  bool preventsSelfTrade(const NewOrder& order, const RestingOrder& m) const
  {
    return order.stp != STPMode::None && stpScope(m.accountId) == stpScope(order.accountId);
  }

  enum class StpOutcome
  {
    NotApplicable,  ///< No self-trade interaction with this maker.
    RePeek,         ///< The book changed; the caller must re-read it.
    CancelTaker,    ///< The aggressor itself must be canceled.
  };

  // Self-trade prevention for one prospective aggressor/maker pair.
  //
  // Both matching policies route through this: an account must never be on
  // both sides of a print, and which policy chooses the counterparty has no
  // bearing on that. Keeping one implementation is the point -- a second copy
  // is how the two drift apart.
  //
  // STP is about to remove (or shrink) the maker, so its open last-look holds
  // are resolved FIRST, exactly as every engine-side cancel path does.
  // Skipping that frees collateral an open hold still needs, and the later
  // accept then settles with no reservation behind it (value created). The
  // hook can restore quantity to the book, hence RePeek; it resolves at most
  // once per maker, so this cannot spin. The aggressor can never be a leg of
  // those holds: STP is tested before the last-look branch on every iteration,
  // so a same-scope maker is removed before it can hold a slice of this order.
  //
  // Every cancel below carries the resting order's own clientOrderId, like
  // every engine-side cancel does. An STP pull is usually the only report the
  // maker ever gets for that order, and the owner reconciles against the name
  // it chose, not the id the venue assigned.
  StpOutcome applySelfTradePrevention(const NewOrder& order, const RestingOrder& m, Book& book,
                                      Quantity& leaves, const EventSink& sink) const
  {
    using namespace detail;
    if (!preventsSelfTrade(order, m))
    {
      return StpOutcome::NotApplicable;
    }
    if (resolveHolds(book, m.id, order.id, leaves))
    {
      return StpOutcome::RePeek;
    }
    switch (order.stp)
    {
      case STPMode::CancelOldest:
        sink(OrderCanceled{m.id, order.symbol, CancelReason::SelfTradePrevention, m.accountId,
                           m.clientOrderId, m.leaves + m.hidden, m.cumQty});
        book.cancel(m.id);
        return StpOutcome::RePeek;
      case STPMode::CancelNewest:
        return StpOutcome::CancelTaker;
      case STPMode::CancelBoth:
        sink(OrderCanceled{m.id, order.symbol, CancelReason::SelfTradePrevention, m.accountId,
                           m.clientOrderId, m.leaves + m.hidden, m.cumQty});
        book.cancel(m.id);
        return StpOutcome::CancelTaker;
      case STPMode::Decrement:
      {
        // Cancel the smaller leg fully; reduce the larger by the smaller qty.
        // No trade occurs. "Smaller" is measured on what the resting order
        // actually holds -- displayed peak plus hidden reserve -- not on what
        // it shows. Comparing against the peak makes an iceberg look like the
        // smaller leg whenever the aggressor is bigger than one peak, and the
        // rule then cancels an order many times the aggressor's size.
        const Quantity restTotal = m.leaves + m.hidden;
        const Quantity dec = qmin(leaves, restTotal);
        if (!(dec < restTotal))  // resting <= incoming: resting fully removed
        {
          sink(OrderCanceled{m.id, order.symbol, CancelReason::SelfTradePrevention, m.accountId,
                             m.clientOrderId, m.leaves + m.hidden, m.cumQty});
          book.cancel(m.id);
        }
        else  // incoming smaller: reduce resting, incoming fully decremented
        {
          // The trim is the only thing that happens to this order, so it is
          // reported: the owner and the public book both carry its size. What
          // is copied out here `m` may no longer say after the reduce.
          const Quantity trimmedTo = restTotal - dec;
          const OrderModified trimmed{m.id, order.symbol, m.price, trimmedTo, true,
                                      m.accountId, m.clientOrderId, m.cumQty,
                                      qmin(m.leaves, trimmedTo)};
          book.reduceTotal(trimmed.id, trimmedTo);
          if (onRestingReduced_)
          {
            onRestingReduced_(trimmed.id, restTotal.raw(), trimmedTo.raw());
          }
          sink(trimmed);
        }
        leaves = Quantity::fromRaw(leaves.raw() - dec.raw());
        return leaves.isZero() ? StpOutcome::CancelTaker : StpOutcome::RePeek;
      }
      case STPMode::None:
        break;
    }
    return StpOutcome::NotApplicable;
  }

  // On paper: every mode but CancelOldest cancels the aggressor or trims it by
  // what the resting order holds, and it can no longer trade in full.
  template <class Sink>
  StpOutcome applySelfTradePrevention(const NewOrder& order, const RestingOrder& m,
                                      PaperSide<Book>& paper, Quantity&, const Sink&) const
  {
    if (!preventsSelfTrade(order, m))
    {
      return StpOutcome::NotApplicable;
    }
    if (order.stp != STPMode::CancelOldest)
    {
      return StpOutcome::CancelTaker;
    }
    paper.cancel(m.id);
    return StpOutcome::RePeek;
  }

  // Pro-rata matching: at each crossing level distribute the aggressor across all
  // resting orders proportionally to size (deterministic floor + FIFO remainder),
  // for instruments with thick display levels. Icebergs ARE refilled here (via
  // consumeById). Self-trade prevention binds here exactly as it does under
  // price-time, through the shared applySelfTradePrevention, and is applied to
  // the whole level before the split so the allocation only ever runs over
  // participants that may actually trade with this aggressor. Scope limitation:
  // last-look is NOT honoured. The engine refuses lastLook orders on pro-rata instruments
  // at admission (RejectReason::LastLookUnsupported), so a lastLook maker can
  // only appear here if the caller bypassed validate(). DEFENSIVE PATH: such
  // a maker is NOT filled as firm (pro-rata cannot hold a slice, so filling
  // would fake firmness the maker never granted) -- it is skipped, the
  // skippedLastLookProRata counter is bumped, and the allocation runs over
  // the remaining (firm) participants of the level unchanged. A level whose
  // firm size is zero stops the sweep.
  template <class SweptBook, class NextTradeId, class Sink>
  MatchOutcome crossProRata(const NewOrder& order, SweptBook& book, const NextTradeId& nextTradeId,
                            const Sink& sink, Quantity priorCumQty) const
  {
    using namespace detail;
    MatchOutcome out;
    const Side restingSide = opposite(order.side);
    const bool isMarket = order.type == OrderType::MARKET;
    const bool limited = hasFillLimit(book, order);

    Quantity leaves = order.quantity;
    // Reused scratch, persistent across aggressors: the level snapshot and the
    // per-order allocation vector. Pro-rata instruments have thick levels, so
    // these are the hot allocations -- keep them off the matching thread's heap.
    // thread_local: one matcher runs on one sequenced-shard thread, and this
    // keeps the FIFO path's zero-alloc guarantee for pro-rata too.
    static thread_local std::vector<RestingOrder> level;
    static thread_local std::vector<int64_t> alloc;
    // Per-participant allocable size: the resting quantity, cut to what the
    // fill-time risk limit allows that maker right now (0 = excluded).
    static thread_local std::vector<int64_t> allocable;
    // What the makers of one account take on together, against the limit that
    // each of them was measured by.
    static thread_local std::vector<int64_t> makerRoom;
    static thread_local std::unordered_map<uint64_t, int64_t> accountTakes;
    bool takerCanceledBySTP = false;
    bool takerRiskBlocked = false;
    CancelReason takerRiskReason = CancelReason::ReduceOnlyNotReducing;
    while (!leaves.isZero())
    {
      const RestingOrder* top = book.peekBest(restingSide);
      if (top == nullptr || !crosses(order.side, order.price, order.type, top->price))
      {
        break;
      }
      const Price levelPrice = top->price;
      book.bestLevel(restingSide, level);
      if (level.empty())
      {
        break;
      }

      // Self-trade prevention runs BEFORE the allocation, not inside it. The
      // pro-rata split has to be computed over the participants that may
      // actually trade with this aggressor, so every same-scope maker is
      // resolved (canceled, trimmed) and the level re-read first. Any book
      // mutation invalidates the snapshot, hence the restart.
      if (order.stp != STPMode::None)
      {
        bool bookChanged = false;
        for (const RestingOrder& participant : level)
        {
          const StpOutcome so = applySelfTradePrevention(order, participant, book, leaves, sink);
          if (so == StpOutcome::CancelTaker)
          {
            takerCanceledBySTP = true;
            break;
          }
          if (so == StpOutcome::RePeek)
          {
            bookChanged = true;
            break;
          }
        }
        if (takerCanceledBySTP)
        {
          break;
        }
        if (bookChanged)
        {
          continue;  // re-read the level: the snapshot is stale
        }
      }

      // Defensive: a resting lastLook maker here means validate() was bypassed
      // (admission rejects the combination). It is non-firm liquidity and is
      // excluded from the allocation entirely -- see the method comment.
      //
      // Fill-time risk (perp reduce-only / position cap) cuts each participant
      // to what it may still trade; a participant left with nothing is excluded
      // and counted, and pulled below once it is all the level has left. The
      // aggressor's own limit bounds what it takes from the level's other
      // accounts together, since each of those fills moves its position the same
      // way; a print against an order of its own moves none. Every limit is asked
      // about the whole level, or the whole order when that is more: no account
      // has more to trade here, so an answer below the question is a limit, and
      // not the size of one order, which its account's next one would be cut to.
      const auto own = [&](size_t i)
      { return level[i].accountId == order.accountId; };
      int64_t takerRoom = leaves.raw();
      Quantity asked = leaves;
      if (limited)
      {
        int64_t displayed = 0;
        for (const RestingOrder& m : level)
        {
          displayed += m.leaves.raw();
        }
        asked = Quantity::fromRaw(std::max(displayed, leaves.raw()));
      }
      bool makerLimited = false;
      allocable.assign(level.size(), 0);
      makerRoom.assign(level.size(), 0);
      for (size_t i = 0; i < level.size(); ++i)
      {
        if (level[i].lastLook)
        {
          ++skippedLastLookProRata_;
          continue;
        }
        int64_t sz = level[i].leaves.raw();
        if (limited)
        {
          const FillLimit lim = fillLimit(book, level[i], order, asked);
          makerLimited = makerLimited || lim.makerQty < asked;
          makerRoom[i] = lim.makerQty.raw();
          sz = std::min(sz, lim.makerQty.raw());
          if (lim.takerQty.raw() < takerRoom)
          {
            takerRoom = lim.takerQty.raw();
            takerRiskReason = lim.takerReason;
          }
          if (sz <= 0)
          {
            ++skippedRiskProRata_;
            continue;
          }
        }
        allocable[i] = sz;
      }
      if (makerLimited)
      {
        // Every order was measured against the position as it stands. Orders of
        // one account move the same position, so each gets what the ones queued
        // before it leave.
        accountTakes.clear();
        for (size_t i = 0; i < level.size(); ++i)
        {
          if (allocable[i] > 0 && !own(i))
          {
            int64_t& takes = accountTakes[level[i].accountId];
            allocable[i] = std::min(allocable[i], std::max<int64_t>(0, makerRoom[i] - takes));
            takes += allocable[i];
          }
        }
      }
      int64_t totOwn = 0;
      int64_t totOthers = 0;
      for (size_t i = 0; i < level.size(); ++i)
      {
        (own(i) ? totOwn : totOthers) += allocable[i];
      }
      const int64_t tot = totOwn + totOthers;
      if (tot == 0)
      {
        if (pullBlockedMakers(order, level, book, sink))
        {
          continue;
        }
        break;  // nothing firm here
      }
      if (takerRoom <= 0)
      {
        takerRiskBlocked = true;  // the aggressor is the blocked leg: stop the sweep
        break;
      }
      const int64_t want = std::min<int64_t>(leaves.raw(), tot);

      alloc.assign(level.size(), 0);  // reuses capacity across levels/aggressors
      int64_t othersRoom = takerRoom;
      // `give` in proportion to size over the participants that take part, whose
      // sizes add up to `of`; what the rounding leaves goes in queue order.
      const auto share = [&](int64_t give, int64_t of, auto&& takesPart)
      {
        int64_t left = give;
        const auto add = [&](size_t i, int64_t raw)
        {
          alloc[i] += raw;
          left -= raw;
          othersRoom -= own(i) ? 0 : raw;
        };
        for (size_t i = 0; i < level.size(); ++i)
        {
          if (allocable[i] > 0 && takesPart(i))
          {
            add(i, mulDivI64(give, allocable[i], of));
          }
        }
        for (size_t i = 0; i < level.size() && left > 0; ++i)
        {
          if (allocable[i] > 0 && takesPart(i))
          {
            const int64_t room = allocable[i] - alloc[i];
            add(i, std::min({room, left, own(i) ? room : othersRoom}));
          }
        }
      };
      if (static_cast<__int128>(want) * totOthers > static_cast<__int128>(takerRoom) * tot)
      {
        // The aggressor's limit runs out inside this level. The others get all
        // that is left of it, its own orders the same fraction of their size, and
        // the next pass finds the aggressor blocked.
        share(takerRoom, totOthers, [&](size_t i)
              { return !own(i); });
        if (totOwn > 0)
        {
          share(mulDivI64(takerRoom, totOwn, totOthers), totOwn,
                own);
        }
      }
      else
      {
        share(want, tot, [](size_t)
              { return true; });
      }

      for (size_t i = 0; i < level.size(); ++i)
      {
        if (alloc[i] <= 0)
        {
          continue;
        }
        const Quantity fill = Quantity::fromRaw(alloc[i]);
        const OrderId makerId = level[i].id;
        // total (displayed + hidden) remaining, so an iceberg reports against
        // its whole size; consumeById refills the peak and re-queues.
        const Quantity makerTotalAfter =
            Quantity::fromRaw(level[i].leaves.raw() + level[i].hidden.raw() - alloc[i]);
        const Quantity makerDisplayAfter =
            (fill < level[i].leaves) ? (level[i].leaves - fill) : qmin(level[i].peak, level[i].hidden);
        // Maker's running cumQty after this fill, read before consumeById
        // for the same invalidation reason as makerDisplayAfter above.
        const Quantity makerCumAfter = level[i].cumQty + fill;
        sink(Trade{nextTradeId(), order.symbol, levelPrice, fill, makerId, order.id, order.side,
                   level[i].accountId, order.accountId});
        book.consumeById(makerId, fill);
        leaves = Quantity::fromRaw(leaves.raw() - alloc[i]);
        out.filled += fill;
        sink(OrderExecuted{makerId, order.symbol, fill, makerTotalAfter, false,
                           makerTotalAfter.isZero(), levelPrice, makerDisplayAfter,
                           level[i].accountId, level[i].clientOrderId, makerCumAfter});
        sink(OrderExecuted{order.id, order.symbol, fill, leaves, true, leaves.isZero(), levelPrice,
                           leaves, order.accountId, order.clientOrderId, priorCumQty + out.filled});
      }
    }

    out.leaves = leaves;
    if (takerCanceledBySTP)
    {
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::SelfTradePrevention;
    }
    else if (takerRiskBlocked)
    {
      // Killed with the reason it earned, as under price-time: resting here
      // would lay the residual across the very orders it was not allowed to
      // trade with.
      out.residualCanceled = true;
      out.residualCancelReason = takerRiskReason;
    }
    else if (leaves.isZero())
    {
      out.takerComplete = true;
    }
    else if (isMarket)
    {
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::MarketResidual;
    }
    else if (order.tif == TimeInForce::IOC)
    {
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::ImmediateOrCancelResidual;
    }
    else if (order.tif == TimeInForce::FOK)
    {
      // The same safety net price-time carries.
      out.residualCanceled = true;
      out.residualCancelReason = CancelReason::FillOrKillResidual;
    }
    else
    {
      out.residualRests = true;
    }
    return out;
  }

  // Pull every order of a level that a fill-time risk limit leaves nothing to
  // trade, with the reason it earned -- what price-time does with such a maker
  // when it reaches one. Pro-rata waits until the level holds nothing else, so
  // the split is never computed over a level that is changing under it. False:
  // no order here was blocked.
  template <class SweptBook, class Sink>
  bool pullBlockedMakers(const NewOrder& order, const std::vector<RestingOrder>& level,
                         SweptBook& book, const Sink& sink) const
  {
    if (!hasFillLimit(book, order))
    {
      return false;
    }
    bool pulled = false;
    for (const RestingOrder& m : level)
    {
      if (m.lastLook)
      {
        continue;
      }
      const FillLimit lim = fillLimit(book, m, order, m.leaves);
      if (!lim.makerQty.isZero())
      {
        continue;
      }
      sink(OrderCanceled{m.id, order.symbol, lim.reason, m.accountId, m.clientOrderId,
                         m.leaves + m.hidden, m.cumQty});
      book.cancel(m.id);
      pulled = true;
    }
    return pulled;
  }

  MatchPolicy policy_;
  LastLookHook onLastLook_;
  RestingHoldHook onRestingHolds_;
  RestingHeldHook onRestingHeld_;
  RestingReducedHook onRestingReduced_;
  FillLimitHook onFillLimit_;
  FillLimitDryHook onFillLimitDry_;
  std::unordered_map<uint64_t, uint64_t> stpGroup_;  // account -> firm group (empty = account-level STP)
  // mutable: cross() is const; these are diagnostic counters, not matching state.
  mutable uint64_t skippedLastLookProRata_{0};
  mutable uint64_t skippedRiskProRata_{0};
  mutable uint64_t fokPrechecks_{0};
  mutable uint64_t fokRiskConstrained_{0};
  mutable uint64_t fokRejected_{0};

  // The sweep of an all-or-none order on paper, and what the fill-time limits
  // said to it. It lives for the length of one cross().
  struct Rehearsal
  {
    struct Answer
    {
      OrderId maker{};
      FillLimit limit;
    };

    PaperSide<Book> side;
    PositionDeltas deltas;
    std::vector<Answer> limits;
    size_t next{0};  // the answer the sweep of the book comes to next
    bool constrained{false};

    void reset()
    {
      deltas.clear();
      limits.clear();
      next = 0;
      constrained = false;
    }
  };
  mutable Rehearsal rehearsal_;
};

}  // namespace lrvx::venue

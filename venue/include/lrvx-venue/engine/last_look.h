/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/engine/snapshot_lock.h"
#include "lrvx-venue/engine/state_hash_tags.h"
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/messages.h"

#include "lrvx/book/resting_order.h"
#include "lrvx/util/memory/id_map.h"

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace lrvx::venue::engine
{

// One open last-look hold: a fill that has been taken out of the book but not
// yet printed, waiting for the maker to confirm or refuse it.
struct Held
{
  uint64_t id{};
  OrderId taker{};
  uint64_t takerAccount{};
  Side takerSide{};
  OrderId maker{};
  uint64_t makerAccount{};
  Price price{};
  Quantity qty{};
  SeqNanos deadline{};
  // The reference when the hold was taken. Last look is about the move
  // DURING the window, so the move has to be measured from here -- measuring
  // from the quoted price instead reports the distance between a quote and
  // the last print, which is a stale quote, not a move.
  int64_t refAtHoldRaw{0};
  // Captured at hold time so a reject can route the taker residual by its
  // TIF and rebuild either leg if it was fully held out of the book. The
  // remainder of the order may be canceled while the hold is open; this is IOC
  // from then on (endTaker()).
  TimeInForce takerTif{TimeInForce::GTC};
  OrderType takerType{OrderType::LIMIT};
  Price takerPrice{};
  SeqNanos takerExpiryNs{};
  bool makerReduceOnly{false};
  // Captured so a checkpoint can re-reserve the taker leg's held backing
  // exactly (a perp reduce-only taker reserves nothing).
  bool takerReduceOnly{false};
  // What else each leg was sent with. A maker is a last-look order by
  // definition, and no taker is post-only: an order that would cross is refused
  // before it reaches a maker.
  bool makerPostOnly{false};
  bool takerLastLook{false};
  Quantity makerPeak{};
  Quantity takerPeak{};
  // Captured for the same reason as the rest of this block: a reject rebuilds
  // either leg, and the report that follows has to name the order the way its
  // submitter does.
  uint64_t makerClientOrderId{0};
  uint64_t takerClientOrderId{0};
  // Each leg's CONFIRMED cumulative fill: what the order has traded, never
  // what sits in a hold. Kept current for as long as the hold is open -- a
  // fill printed outside it (onFill()) and an accepted sibling hold (resolve())
  // both move it -- so every report about the order states one running total.
  //
  // The book states something else for a maker. Its fill bookkeeping
  // (fillBest/consumeById) counts a held quantity in RestingOrder::cumQty
  // when the hold opens, before the decision is known, so for any order
  //   RestingOrder::cumQty == confirmed + heldAsMaker(order).
  Quantity makerCumQtyAtHold{};
  Quantity takerCumQtyAtHold{};

  // Whether what a refused hold gives back goes on the book.
  bool takerCanRest() const
  {
    return takerType == OrderType::LIMIT &&
           (takerTif == TimeInForce::GTC || takerTif == TimeInForce::GTD);
  }
};

// What the venue knows of one leg of a hold beyond the hold itself, for the
// checkpoint. The deadline and the OCO group are given only for an order that is
// off the book; while it rests, its own RestoreOrder carries them.
struct HeldLeg
{
  bool tracked{false};
  bool renamed{false};  // an amend gave the order the clientOrderId of the hold
  uint32_t session{0};  // the connection the order goes with, 0 = none
  SeqNanos dueNs{};
  uint64_t ocoGroup{0};

  bool operator==(const HeldLeg&) const = default;
};

// The venue knobs a hold reads. Fetched from the host on use rather than
// copied when the hold opens: they are live config, and a hold outlives the
// command that opened it.
struct LastLookConfig
{
  SymbolId symbol{};
  DurationNs window{};          // 0 = last look disabled venue-wide
  int64_t toleranceRaw{0};      // 0 = the venue imposes none of its own
  bool acceptOnTimeout{false};  // what an unanswered hold becomes
};

// The seam between the holds and the venue around them: three book operations
// (lift an order off its level, put one back at the TAIL, read a maker as it
// rests), the event sink in its two flavours, and the handful of facts and
// registrations a resolution triggers.
//
// It is a CONCEPT and not an abstract class on purpose. The seam was written
// both ways and measured over 100k hold/resolve cycles: the abstract-class
// version costs about a dozen indirect calls per cycle, which came to +3.3%
// to +4.7% on the accept path -- past the 3% this decomposition allows
// itself. Duck-typed, every call inlines and the difference disappears. The
// price is that the host arrives as an argument rather than a member, which
// is why LastLook stays a plain class holding plain state.
template <class H>
concept LastLookHost =
    requires(H& h, const H& ch, OrderId id, Side side, const RestingOrder& order,
             const OutboundEvent& ev, const Held& held, Quantity q, STPMode stp, uint32_t session) {
      // The maker as it rests now; null when the hold took its whole
      // displayed size and the order left the book.
      { ch.findResting(id) } -> std::same_as<const RestingOrder*>;
      // Lift an order off its level whole (nullopt: it is not there).
      { h.takeResting(id) } -> std::same_as<std::optional<RestingOrder>>;
      // Put one back, at the TAIL of its level -- as if freshly entered. The
      // refused quantity loses its queue position; see docs/venue/matching.md.
      // False: the book would not take it (no room, or a price with no level),
      // and the caller owes its owner a cancel rather than a silent loss.
      { h.reinsertTail(side, order) } -> std::same_as<bool>;
      // Count a confirmed fill on an order that may still rest; nothing to do
      // when it does not. The aggressor's remainder needs it: its held
      // quantity never went through the book.
      h.addFilled(id, q);
      // Reports about holds and about the legs a reject restores.
      h.publish(ev);
      // The sink the engine wraps to track its own last price -- a printed
      // trade and the executions that belong to it go through this one.
      h.publishTracked(ev);
      { ch.lastLookConfig() } -> std::same_as<LastLookConfig>;
      // Where the market is, for judging a held fill: the mid when both sides
      // are quoted, the last print when they are not, 0 when neither exists.
      { ch.referenceRaw() } -> std::same_as<int64_t>;
      // Would settling this hold in full still pass the perp risk limits?
      { ch.holdStillAllowed(held) } -> std::same_as<bool>;
      { h.nextTradeSeq() } -> std::same_as<uint64_t>;
      // Give back the buying power reserved for a held quantity that will not
      // trade.
      h.releaseHeldLeg(id, q);
      // After the last hold on a leg resolves: free what is left of its
      // reservation and drop its tracking, if it no longer rests anywhere.
      h.cleanupOrderIfDone(id);
      // Remember an aggressor's STP mode: its residual may rest once the hold
      // resolves, and a resting order's mode is what an auction reads.
      h.rememberStp(id, stp);
      // And the connection it goes with: the end of that connection calls off
      // what is held of the order too.
      h.rememberSession(id, session);
      // A refused taker residual rests again under its own id: re-register
      // its per-account tracking and, for a GTD order, its deadline.
      h.adoptRestingTaker(held);
      // Whether the order is in the engine's index of live orders. A maker is,
      // for as long as any of it is held.
      { ch.isLive(id) } -> std::same_as<bool>;
      // The order is over, with holds on it still open: free the buying power
      // behind everything but those holds, and drop its tracking.
      h.endOrder(id);
    };

// Holds, their decisions and their outcomes -- the whole last-look section of
// the matching engine, and nothing else.
//
// It is NOT a template, and neither is the state it holds. A hold reaches the
// resting book three times and every one of those is on the decision path,
// which runs at maker latency rather than at matching latency -- so the venue
// around it arrives through LastLookHost, satisfied by the engine's template
// layer (see engine/last_look.inl) and, in the unit test, by fifty lines of
// std::vector.
class LastLook
{
 public:
  using Config = LastLookConfig;

  LastLook() = default;

  LastLook(const LastLook&) = delete;
  LastLook& operator=(const LastLook&) = delete;

  // ---- what the outside may ask ----------------------------------------

  // Approximate cross-thread gauge for the idle sweeper.
  uint64_t openCount() const noexcept { return open_.load(std::memory_order_relaxed); }

  // Unlike openCount(), which reads an atomic mirror, this is backed directly
  // by the (unsynchronized) hold table: call only from the engine's thread.
  bool has(uint64_t heldId) const { return held_.contains(heldId); }

  // Enumerate every open hold as fn(const Held&), in unspecified order.
  template <class Fn>
  void forEach(Fn&& fn) const
  {
    // order: not observable -- forEach reports an identity SET (a caller
    // restoring its own holds checks membership, not sequence)
    for (const auto& [hid, h] : held_)
    {
      (void)hid;
      fn(h);
    }
  }

  // No order has a part of it held.
  bool empty() const noexcept { return legs_.empty(); }

  // Any open hold naming this order as maker or taker? An id under a live
  // hold is still live even when the order is fully out of the book.
  bool referencesOrder(OrderId id) const { return legs_.contains(id); }

  // How much of this order's quantity is sitting in open holds -- the slice
  // whose reservation must survive a cancel of the rest.
  Quantity heldQtyFor(OrderId id) const
  {
    const Leg* const leg = legs_.find(id);
    return leg == nullptr ? Quantity{} : leg->asMaker + leg->asTaker;
  }

  // The part of heldQtyFor that was taken off this order while it rested --
  // what the book has already counted as filled (see Held).
  Quantity heldAsMaker(OrderId id) const
  {
    const Leg* const leg = legs_.find(id);
    return leg == nullptr ? Quantity{} : leg->asMaker;
  }

  // Per-maker last-look conduct.
  //
  // The reject RATE on its own says nothing: a maker with a wide tolerance and
  // a maker cherry-picking its fills can post the same number. What separates
  // them is which way the price had moved when they refused. A maker applying a
  // symmetric rule refuses roughly as often when the move favoured it as when
  // it did not; one taking the free option refuses almost only when it was
  // losing. That single split is what makes the behaviour visible without
  // anyone having to see the maker's code.
  //
  // Handed out BY VALUE, under engine::SnapshotLock: the caller is the
  // /metrics thread (docs/venue/perimeter.md), and a reference into the map
  // the consumer writes on every hold is not a sample -- it keeps moving
  // while the page is built, so two series on one page come from two
  // different moments and a reader can land between the `held` write and the
  // accepted/rejected write that follows it, on a row that does not balance.
  std::unordered_map<uint64_t, LastLookStats> stats() const
  {
    std::lock_guard<SnapshotLock> lk(statsLock_);
    return stats_;
  }

  // Last-look accepts turned into rejects because the fill would have breached
  // a perp risk limit by the time the maker answered (see resolve()).
  uint64_t riskRejected() const noexcept { return riskRejected_; }

  // Holds refused by the venue's own tolerance rather than by the maker.
  uint64_t toleranceRejected() const noexcept { return toleranceRejected_; }

  // A fill that printed outside any hold: the rest of the same sweep, a
  // resting remainder, an auction. The matcher and the auction describe the
  // order as the book has it, and a held quantity is not in the book: it is
  // still outstanding, and it has not traded. So an order with open holds is
  // reported here with that quantity in LeavesQty and out of CumQty, and is
  // never complete -- a refused hold brings it back. The displayed size is the
  // book's own and stays as it is.
  OrderExecuted onFill(const OrderExecuted& x)
  {
    OrderExecuted r = x;
    if (const Leg* const leg = legs_.find(x.id); leg != nullptr)
    {
      r.leavesQty = x.leavesQty + leg->asMaker + leg->asTaker;
      r.complete = false;
      r.cumQty = x.cumQty - leg->asMaker;
      setConfirmed(x.id, r.cumQty);
    }
    return r;
  }

  // ---- the hold lifecycle ----------------------------------------------

  // An aggressor in the middle of its matching pass, and what it has left to
  // trade. A hold of its own refused before the pass is over returns here: the
  // order is not on the book yet, and where its remainder goes is decided once,
  // when the pass ends.
  struct Sweep
  {
    OrderId taker{};
    Quantity& leaves;
  };

  template <LastLookHost Host>
  void create(Host& host, const RestingOrder& maker, Quantity fill, const NewOrder& taker,
              SeqNanos now, Quantity takerCumSoFar = {})
  {
    const Config cfg = host.lastLookConfig();
    const uint64_t id = ++seq_;
    Held& h = place(id);
    h = Held{id,
             taker.id,
             taker.accountId,
             taker.side,
             maker.id,
             maker.accountId,
             maker.price,
             fill,
             now + cfg.window,
             // Stamped once the matching pass finishes, not here. See
             // stampFresh().
             0};
    // The taker is an aggressor now, but its residual may rest once the hold
    // resolves -- and a resting order's STP mode is what an auction reads.
    // Capture it here, where the mode is still in hand.
    if (taker.stp != STPMode::None)
    {
      host.rememberStp(taker.id, taker.stp);
    }
    if (taker.session != 0)
    {
      host.rememberSession(taker.id, taker.session);
    }
    h.takerTif = taker.tif;
    h.takerType = taker.type;
    h.takerPrice = taker.price;
    h.takerExpiryNs = taker.expiryNs;
    h.makerReduceOnly = maker.reduceOnly;
    h.makerClientOrderId = maker.clientOrderId;
    h.takerClientOrderId = taker.clientOrderId;
    h.takerReduceOnly = taker.reduceOnly;
    h.makerPostOnly = maker.postOnly;
    h.takerLastLook = taker.lastLook;
    h.makerPeak = maker.peak;
    h.takerPeak = taker.visibleQuantity;
    // The book has not counted this fill yet (that happens in the caller,
    // after this call returns), but it has counted the holds already open on
    // the maker. takerCumSoFar is the caller's own running total for the
    // sweep, real fills only.
    h.makerCumQtyAtHold = maker.cumQty - heldAsMaker(maker.id);
    h.takerCumQtyAtHold = takerCumSoFar;
    addLegs(h);
    fresh_.push_back(id);
    open_.store(held_.size(), std::memory_order_relaxed);
    // Called BEFORE the matcher reserves the qty out of the book, so the
    // maker's post-hold displayed size is computed here the same way a normal
    // fill would (partial peak -> remainder shown; full peak -> iceberg refill).
    const Quantity displayAfter =
        (fill < maker.leaves) ? (maker.leaves - fill)
                              : ((maker.peak < maker.hidden) ? maker.peak : maker.hidden);
    host.publish(FillHeld{id, cfg.symbol, maker.id, taker.id, maker.price, fill, displayAfter,
                          maker.accountId, taker.accountId, h.takerSide, taker.clientOrderId,
                          h.takerCumQtyAtHold});
    // NOTE: the maker stays tracked (orderAccount_/byAccount_) even when the
    // hold empties its displayed size and fillBest removes it from the book --
    // the id is still live (a reject restores it) and mass-cancel paths must
    // still find it.
  }

  // The reference a hold is judged from has to describe the book as it stands
  // FOR THE DURATION of the hold, which is not the book that existed the
  // instant before it opened.
  //
  // Opening a hold reserves the maker's quantity out of the book, so the side
  // the aggressor hit loses its touch and the mid steps away from the
  // aggressor. Stamping before that and comparing after makes the hold's own
  // mechanism look like a market move -- always in the same direction, since a
  // buyer always removes an ask. In an example run with buy-only probe flow
  // this put 1,204 holds in the adverse bucket against 556 favourable, on a
  // market whose moves were symmetric by construction, and it flattened the
  // conduct statistic it was feeding.
  //
  // So the stamp waits until the matching pass is over and the book has
  // settled. Both ends of the comparison then describe the same book.
  template <LastLookHost Host>
  void stampFresh(Host& host)
  {
    if (fresh_.empty())
    {
      return;
    }
    const int64_t ref = host.referenceRaw();
    for (uint64_t id : fresh_)
    {
      auto it = held_.find(id);
      if (it != held_.end())
      {
        it->second.refAtHoldRaw = ref;
      }
    }
    fresh_.clear();
  }

  template <LastLookHost Host>
  void onDecision(Host& host, const LastLookDecision& d)
  {
    auto it = held_.find(d.heldId);
    if (it == held_.end())
    {
      host.publish(
          OrderRejected{d.heldId, host.lastLookConfig().symbol, RejectReason::UnknownOrder,
                        d.accountId});
      return;
    }
    // Ownership: only the maker whose quote is held may decide its fate.
    if (d.accountId != it->second.makerAccount)
    {
      host.publish(
          OrderRejected{d.heldId, host.lastLookConfig().symbol, RejectReason::NotOrderOwner,
                        d.accountId});
      return;
    }
    resolve(host, it, d.accept);
  }

  template <LastLookHost Host>
  void expire(Host& host, SeqNanos now)
  {
    if (held_.empty())
    {
      return;
    }
    std::vector<uint64_t> due;
    // order: the due holds are id-sorted below -- a timeout-accept assigns
    // the next trade sequence, so the resolution order feeds the event stream
    for (const auto& [id, h] : held_)
    {
      if (now >= h.deadline)
      {
        due.push_back(id);
      }
    }
    // Deterministic order: a timeout-accept assigns the next trade sequence, so
    // the resolution order feeds the event stream -- must not depend on the
    // hold table's (unordered_map) layout.
    std::sort(due.begin(), due.end());
    const bool accept = host.lastLookConfig().acceptOnTimeout;
    for (uint64_t id : due)
    {
      auto it = held_.find(id);
      if (it != held_.end())
      {
        resolve(host, it, accept);
      }
    }
  }

  // Deterministically resolve (reject) every open hold that references `id` as
  // maker or taker. MUST run before any path that permanently removes the order
  // or reshapes its reservation (cancel/modify/quote-replace/expiry/OCO):
  // a hold left behind would let a later accept settle with no backing
  // reservation (unchecked debit -> conservation breach).
  //
  // `sweep` is the matching pass this is called from, if it is called from one.
  template <LastLookHost Host>
  void rejectFor(Host& host, OrderId id, Sweep* sweep = nullptr)
  {
    if (!referencesOrder(id))
    {
      return;
    }
    std::vector<uint64_t> due;
    // order: the due holds are id-sorted below, before any is resolved
    for (const auto& [hid, h] : held_)
    {
      if (h.maker == id || h.taker == id)
      {
        due.push_back(hid);
      }
    }
    rejectAllOf(host, due, sweep);
  }

  // The remainder of this aggressor was canceled, and its owner told so. What a
  // refused hold gives back is part of the same remainder: it is canceled too,
  // whatever the order's own time in force.
  void endTaker(OrderId id)
  {
    if (!referencesOrder(id))
    {
      return;
    }
    // order: not observable -- the same value is written to every match
    for (auto& [hid, h] : held_)
    {
      (void)hid;
      if (h.taker == id)
      {
        h.takerTif = TimeInForce::IOC;
      }
    }
  }

  // Account-scope variant for mass-cancel / MMP / liquidation.
  template <LastLookHost Host>
  void rejectForAccount(Host& host, uint64_t account)
  {
    if (held_.empty())
    {
      return;
    }
    std::vector<uint64_t> due;
    // order: the due holds are id-sorted below, before any is resolved
    for (const auto& [hid, h] : held_)
    {
      if (h.makerAccount == account || h.takerAccount == account)
      {
        due.push_back(hid);
      }
    }
    rejectAllOf(host, due);
  }

  // The same for the orders `among` says yes to.
  template <LastLookHost Host, class Among>
  void rejectForOrders(Host& host, const Among& among)
  {
    std::vector<uint64_t> due;
    // order: the due holds are id-sorted below, before any is resolved
    for (const auto& [hid, h] : held_)
    {
      if (among(h.maker) || among(h.taker))
      {
        due.push_back(hid);
      }
    }
    rejectAllOf(host, due);
  }

  template <LastLookHost Host>
  void rejectAll(Host& host)
  {
    if (held_.empty())
    {
      return;
    }
    std::vector<uint64_t> due;
    due.reserve(held_.size());
    // order: the due holds are id-sorted below, before any is resolved
    for (const auto& [hid, h] : held_)
    {
      (void)h;
      due.push_back(hid);
    }
    rejectAllOf(host, due);
  }

  // ---- checkpoint -------------------------------------------------------

  uint64_t seq() const noexcept { return seq_; }
  void setSeq(uint64_t v) noexcept { seq_ = v; }

  // Hold ids in ascending order: what the state hash and the snapshot walk.
  std::vector<uint64_t> sortedIds() const
  {
    std::vector<uint64_t> ids;
    ids.reserve(held_.size());
    // order: sorted below, before the vector is handed out
    for (const auto& [hid, h] : held_)
    {
      (void)h;
      ids.push_back(hid);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
  }

  const Held& at(uint64_t heldId) const { return held_.at(heldId); }

  void insertRestored(const Held& h)
  {
    held_[h.id] = h;
    addLegs(h);
    open_.store(held_.size(), std::memory_order_relaxed);
  }

  // The hold table as the snapshot clone needs it: the holds themselves and
  // the id sequence, and nothing else. The statistics and the reject counters
  // are diagnostics of the LIVE engine -- they are neither hashed nor written,
  // so the clone starts them at zero exactly as it did before.
  void copyHoldsFrom(const LastLook& other)
  {
    held_ = other.held_;
    legs_.clear();
    // order: not observable -- sums
    for (const auto& [hid, h] : held_)
    {
      (void)hid;
      addLegs(h);
    }
    seq_ = other.seq_;
    open_.store(held_.size(), std::memory_order_relaxed);
  }

  // The holds in the state hash, in id order. `legOf(orderId)` answers with a
  // HeldLeg, what this component cannot see: whether the order is still in the
  // engine's resting-order index (a held maker stays tracked even fully off the
  // book, see createHeld and RestoreHeld::makerTracked), its deadline and its
  // OCO group. A new name and a session are not folded here: OrderNames and
  // OrderSessions hash their own tables. Duck-typed like the Host, so the hold
  // table stays free of the rest of the engine.
  template <class LegOf>
  uint64_t hashInto(uint64_t h, LegOf&& legOf) const
  {
    for (uint64_t hid : sortedIds())
    {
      const Held& x = held_.at(hid);
      h = mix(h, hash_tags::kHold);
      h = mix(h, x.id);
      h = mix(h, x.taker);
      h = mix(h, x.takerAccount);
      h = mix(h, static_cast<uint64_t>(x.takerSide));
      h = mix(h, x.maker);
      h = mix(h, x.makerAccount);
      h = mix(h, static_cast<uint64_t>(x.price.raw()));
      h = mix(h, static_cast<uint64_t>(x.qty.raw()));
      h = mix(h, static_cast<uint64_t>(x.deadline.raw()));
      h = mix(h, static_cast<uint64_t>(x.takerTif));
      h = mix(h, static_cast<uint64_t>(x.takerType));
      h = mix(h, static_cast<uint64_t>(x.takerPrice.raw()));
      h = mix(h, static_cast<uint64_t>(x.takerExpiryNs.raw()));
      h = mix(h, (x.makerReduceOnly ? 1U : 0U) | (x.makerPostOnly ? 2U : 0U));
      h = mix(h, (x.takerReduceOnly ? 1U : 0U) | (x.takerLastLook ? 2U : 0U));
      // The reference the hold was stamped against. It is written and
      // restored, and it decides both the tolerance reject and the conduct
      // split, so a value that drifted or came back wrong changes how the
      // hold resolves -- the digest has to see it. Only when set, the same
      // "zero == absent" rule the ids below follow: a hold opened with
      // neither side quoted and nothing printed carries 0 and hashes as it
      // did before.
      if (x.refAtHoldRaw != 0)
      {
        h = mix(h, static_cast<uint64_t>(x.refAtHoldRaw));
      }
      if (x.makerClientOrderId != 0)
      {
        h = mix(h, x.makerClientOrderId);  // only when set: a hold without one hashes as before
      }
      if (x.takerClientOrderId != 0)
      {
        h = mix(h, x.takerClientOrderId);
      }
      // Only when set, same guard as the client order ids above -- a hold on
      // a leg that has not filled hashes as before.
      if (!x.makerCumQtyAtHold.isZero())
      {
        h = mix(h, static_cast<uint64_t>(x.makerCumQtyAtHold.raw()));
      }
      if (!x.takerCumQtyAtHold.isZero())
      {
        h = mix(h, static_cast<uint64_t>(x.takerCumQtyAtHold.raw()));
      }
      if (!x.makerPeak.isZero() || !x.takerPeak.isZero())
      {
        h = mix(h, static_cast<uint64_t>(x.makerPeak.raw()));
        h = mix(h, static_cast<uint64_t>(x.takerPeak.raw()));
      }
      const HeldLeg maker = legOf(x.maker);
      const HeldLeg taker = legOf(x.taker);
      h = mix(h, maker.tracked ? 1U : 0U);
      // Same guard: a hold whose taker never rested and whose maker has neither
      // a deadline nor a group hashes as before.
      if (taker.tracked || static_cast<bool>(maker.dueNs) || static_cast<bool>(taker.dueNs) ||
          maker.ocoGroup != 0 || taker.ocoGroup != 0)
      {
        h = mix(h, taker.tracked ? 1U : 0U);
        h = mix(h, static_cast<uint64_t>(maker.dueNs.raw()));
        h = mix(h, static_cast<uint64_t>(taker.dueNs.raw()));
        h = mix(h, maker.ocoGroup);
        h = mix(h, taker.ocoGroup);
      }
    }
    return h;
  }

  // One RestoreHeld per open hold, id order -- the same traversal the hash
  // folds. `legOf` as above: the recorded live truth, so recovery does not
  // have to re-derive it.
  template <class LegOf>
  void writeSnapshot(Journal& out, int64_t ts, LegOf&& legOf) const
  {
    for (uint64_t hid : sortedIds())
    {
      const Held& x = held_.at(hid);
      RestoreHeld r{x.id, x.taker, x.takerAccount, x.takerSide, {}, x.maker, x.makerAccount, x.price, x.qty, x.deadline, x.takerTif, x.takerType, {}, 0, x.takerPrice, x.takerExpiryNs, x.makerReduceOnly, x.takerReduceOnly};
      r.makerClientOrderId = x.makerClientOrderId;
      r.takerClientOrderId = x.takerClientOrderId;
      r.makerCumQtyAtHold = x.makerCumQtyAtHold;
      r.takerCumQtyAtHold = x.takerCumQtyAtHold;
      const HeldLeg maker = legOf(x.maker);
      const HeldLeg taker = legOf(x.taker);
      r.makerTracked = maker.tracked;
      r.takerTracked = taker.tracked;
      r.makerRenamed = maker.renamed;
      r.takerRenamed = taker.renamed;
      r.makerSession = maker.session;
      r.takerSession = taker.session;
      r.makerDueNs = maker.dueNs;
      r.takerDueNs = taker.dueNs;
      r.makerOcoGroup = maker.ocoGroup;
      r.takerOcoGroup = taker.ocoGroup;
      r.refAtHoldRaw = x.refAtHoldRaw;
      r.makerPostOnly = x.makerPostOnly;
      r.takerLastLook = x.takerLastLook;
      r.makerPeak = x.makerPeak;
      r.takerPeak = x.takerPeak;
      out.append(InboundCommand{r}, ts);
    }
  }

 private:
  // What the open holds have of one order, summed: one order can be held
  // against several times, on either side. Derived from held_ and never
  // written out.
  struct Leg
  {
    uint32_t holds{0};
    Quantity asMaker{};
    Quantity asTaker{};
  };

  void addLegs(const Held& h)
  {
    Leg& maker = legs_[h.maker];
    ++maker.holds;
    maker.asMaker += h.qty;
    Leg& taker = legs_[h.taker];
    ++taker.holds;
    taker.asTaker += h.qty;
  }

  void removeLegs(const Held& h)
  {
    if (Leg& maker = *legs_.find(h.maker); --maker.holds == 0)
    {
      legs_.erase(h.maker);
    }
    else
    {
      maker.asMaker -= h.qty;
    }
    if (Leg& taker = *legs_.find(h.taker); --taker.holds == 0)
    {
      legs_.erase(h.taker);
    }
    else
    {
      taker.asTaker -= h.qty;
    }
  }

  // The order's confirmed total moved: every open hold on it carries the new
  // one, whichever of them resolves next.
  void setConfirmed(OrderId id, Quantity cumQty)
  {
    if (!referencesOrder(id))
    {
      return;
    }
    // order: not observable -- the same value is written to every match
    for (auto& [hid, h] : held_)
    {
      (void)hid;
      if (h.maker == id)
      {
        h.makerCumQtyAtHold = cumQty;
      }
      if (h.taker == id)
      {
        h.takerCumQtyAtHold = cumQty;
      }
    }
  }

  // An order's whole remaining size: what rests, shown and hidden, plus what
  // the other open holds still have of it.
  Quantity outstanding(const RestingOrder* resting, OrderId id) const
  {
    const Quantity held = heldQtyFor(id);
    return resting ? resting->leaves + resting->hidden + held : held;
  }

  template <LastLookHost Host>
  void resolve(Host& host, std::unordered_map<uint64_t, Held>::iterator it, bool accept,
               Sweep* sweep = nullptr)
  {
    const Config cfg = host.lastLookConfig();
    auto node = held_.extract(it);
    const Held& h = node.mapped();
    removeLegs(h);
    open_.store(held_.size(), std::memory_order_relaxed);
    // An accept settles a fill that was risk-checked when the hold was created,
    // possibly a whole window ago. Re-measure it against the position as it is
    // now: a perp fill that would open or flip a reduce-only leg (with no margin
    // behind it) or carry an account past the position cap must not print just
    // because the maker said yes late. The hold is rejected instead -- the
    // honest outcome, since the venue cannot part-accept a hold: liquidity is
    // restored to both legs exactly as a maker reject would.
    if (accept && !host.holdStillAllowed(h))
    {
      ++riskRejected_;
      accept = false;
    }
    // Symmetric price tolerance, applied by the venue on magnitude alone.
    const int64_t moveRaw = moveSinceHold(host, h);
    if (cfg.toleranceRaw > 0)
    {
      const int64_t mag = moveRaw < 0 ? -moveRaw : moveRaw;
      if (mag > cfg.toleranceRaw)
      {
        ++toleranceRejected_;
        accept = false;
      }
    }
    record(h, moveRaw, accept);
    const bool takerMatching = sweep != nullptr && sweep->taker == h.taker;
    if (accept)
    {
      // The fill is confirmed for both orders, and so for every other hold
      // still open on either. The book counted the maker's side when the hold
      // opened; the taker's remainder, if one rests, learns of it here.
      const Quantity makerCum = h.makerCumQtyAtHold + h.qty;
      const Quantity takerCum = h.takerCumQtyAtHold + h.qty;
      setConfirmed(h.maker, makerCum);
      setConfirmed(h.taker, takerCum);
      host.addFilled(h.taker, h.qty);
      host.publishTracked(Trade{host.nextTradeSeq(), cfg.symbol, h.price, h.qty, h.maker,
                                h.taker, h.takerSide, h.makerAccount, h.takerAccount});
      // Either leg is done exactly when nothing of its order is outstanding:
      // not resting, and not sitting in another open hold. One sweep can hold
      // against several last-look makers and one maker can be held several
      // times over; each hold resolves on its own schedule, and a refused one
      // puts its quantity back.
      const RestingOrder* mk = host.findResting(h.maker);
      const Quantity makerLeaves = outstanding(mk, h.maker);
      const Quantity makerDisp = mk ? mk->leaves : Quantity{};  // displayed peak, public feed
      host.publishTracked(OrderExecuted{h.maker, cfg.symbol, h.qty, makerLeaves, false,
                                        makerLeaves.isZero(), h.price, makerDisp, h.makerAccount,
                                        h.makerClientOrderId, makerCum});
      const RestingOrder* tk = host.findResting(h.taker);
      const Quantity takerLeaves = outstanding(tk, h.taker);
      const Quantity takerDisp = tk ? tk->leaves : Quantity{};  // displayed peak, public feed
      host.publishTracked(OrderExecuted{h.taker, cfg.symbol, h.qty, takerLeaves, true,
                                        takerLeaves.isZero(), h.price, takerDisp, h.takerAccount,
                                        h.takerClientOrderId, takerCum});
    }
    else
    {
      // Reject / timeout: the held qty does not trade, and liquidity must not
      // be destroyed. The maker's displayed qty returns to its price level (at
      // the TAIL, as-if re-entered -- see docs/venue/matching.md); its
      // reservation was never touched and keeps backing it. The taker residual
      // follows its TIF: GTC/GTD rests, IOC/FOK/MARKET is canceled with the
      // matching residual reason (that leg's buying power is released). The
      // cancel paths resolve holds BEFORE removing an order, so a leg that is
      // absent from the book here was fully held out of it -- never "gone".
      restoreMaker(host, h, cfg.symbol);
      if (takerMatching)
      {
        sweep->leaves += h.qty;
      }
      else
      {
        restoreTaker(host, h, cfg.symbol);
      }
      host.publish(FillRejected{h.id, cfg.symbol, h.taker, h.maker, h.price, h.qty,
                                h.takerAccount, h.makerAccount, h.takerClientOrderId,
                                h.takerCumQtyAtHold});
    }
    // Whichever way the hold resolved: if this was the last hold on a leg and
    // that leg no longer rests, free its leftover reservation and tracking
    // (deferred from the emit_ wrapper while holds were open). An aggressor
    // still matching rests nowhere yet and is not done.
    if (!takerMatching)
    {
      host.cleanupOrderIfDone(h.taker);
    }
    host.cleanupOrderIfDone(h.maker);
    spare_ = std::move(node);
  }

  // Where the hold `id` is kept: in the memory of the last one that ended.
  Held& place(uint64_t id)
  {
    if (spare_.empty())
    {
      return held_[id];
    }
    spare_.key() = id;
    return held_.insert(std::move(spare_)).position->second;
  }

  // Sort a collected set of due holds by id and reject them in that order --
  // the resolution order feeds the event stream, so it must not depend on the
  // hold table's bucket layout.
  template <LastLookHost Host>
  void rejectAllOf(Host& host, std::vector<uint64_t>& due, Sweep* sweep = nullptr)
  {
    std::sort(due.begin(), due.end());
    for (uint64_t hid : due)
    {
      if (auto it = held_.find(hid); it != held_.end())
      {
        resolve(host, it, false, sweep);
      }
    }
  }

  // How far the reference has moved since the hold was taken, signed so that a
  // positive value means it moved AGAINST the maker: it sold and the price rose,
  // or it bought and the price fell. Zero when there is no reference to compare
  // against.
  template <LastLookHost Host>
  int64_t moveSinceHold(const Host& host, const Held& h) const
  {
    const int64_t nowRaw = host.referenceRaw();
    if (nowRaw == 0 || h.refAtHoldRaw == 0)
    {
      return 0;
    }
    const int64_t delta = nowRaw - h.refAtHoldRaw;
    // takerSide is the aggressor's. A taker buying leaves the maker short, so a
    // rising price hurts the maker.
    return h.takerSide == Side::BUY ? delta : -delta;
  }

  void record(const Held& h, int64_t moveRaw, bool accepted)
  {
    // The whole row is written under the lock: `held` and the outcome that
    // balances it are one fact, and a sampler must not see half of it. Once
    // per resolved hold, not per order -- see snapshot_lock.h.
    std::lock_guard<SnapshotLock> lk(statsLock_);
    LastLookStats& st = stats_[h.makerAccount];
    ++st.held;
    if (accepted)
    {
      ++st.accepted;
    }
    else
    {
      ++st.rejected;
    }
    if (moveRaw > 0)
    {
      ++st.adverse;
      if (!accepted)
      {
        ++st.rejectedAdverse;
      }
    }
    else if (moveRaw < 0)
    {
      ++st.favourable;
      if (!accepted)
      {
        ++st.rejectedFavourable;
      }
    }
  }

  // The book would not take back what a refused hold returned, so the order is
  // over and its owner is told. Its other holds stay open, on whichever side it
  // is held: an accept still trades, and what a refusal gives back is canceled
  // here as well.
  template <LastLookHost Host>
  void cancelRefused(Host& host, OrderId id, SymbolId symbol, uint64_t account,
                     uint64_t clientOrderId, Quantity leaves, Quantity cumQty)
  {
    endTaker(id);
    host.endOrder(id);
    host.publish(OrderCanceled{id, symbol, CancelReason::BookRefused, account, clientOrderId,
                               leaves, cumQty});
  }

  // What a refused hold gives back joins what rests. An iceberg still shows no
  // more than its peak: the rest goes behind it.
  static void giveBack(RestingOrder& o, Quantity q)
  {
    o.leaves += q;
    if (!o.peak.isZero() && o.peak < o.leaves)
    {
      o.hidden += o.leaves - o.peak;
      o.leaves = o.peak;
    }
  }

  // Return a rejected hold's qty to the maker: back onto its price level at the
  // tail (as-if re-entered). If the hold consumed the whole displayed size the
  // order left the book -- rebuild it from the hold record.
  template <LastLookHost Host>
  void restoreMaker(Host& host, const Held& h, SymbolId symbol)
  {
    if (auto ro = host.takeResting(h.maker); ro.has_value())
    {
      giveBack(*ro, h.qty);
      // The book counted this quantity as filled when the hold opened, and it
      // never traded (see Held). Other holds on the order are still in there,
      // so the book gives back this one's share and the owner is told the
      // confirmed total.
      ro->cumQty -= h.qty;
      if (!host.reinsertTail(ro->side, *ro))
      {
        cancelRefused(host, h.maker, symbol, h.makerAccount, ro->clientOrderId,
                      ro->leaves + ro->hidden, h.makerCumQtyAtHold);
        return;
      }
      host.publish(OrderModified{h.maker, symbol, ro->price, outstanding(&*ro, h.maker), false,
                                 h.makerAccount, ro->clientOrderId, h.makerCumQtyAtHold, ro->leaves});
    }
    else if (!host.isLive(h.maker))
    {
      // The book refused an earlier hold's quantity and the order ended there.
      cancelRefused(host, h.maker, symbol, h.makerAccount, h.makerClientOrderId, h.qty,
                    h.makerCumQtyAtHold);
    }
    else
    {
      const Side makerSide = (h.takerSide == Side::BUY) ? Side::SELL : Side::BUY;
      RestingOrder rebuilt{h.maker, h.makerAccount, h.price, {}, makerSide};
      rebuilt.clientOrderId = h.makerClientOrderId;
      rebuilt.lastLook = true;
      rebuilt.reduceOnly = h.makerReduceOnly;
      rebuilt.postOnly = h.makerPostOnly;
      rebuilt.peak = h.makerPeak;
      giveBack(rebuilt, h.qty);
      // As the book counts it: the holds still open on this order included.
      rebuilt.cumQty = h.makerCumQtyAtHold + heldAsMaker(h.maker);
      if (!host.reinsertTail(makerSide, rebuilt))
      {
        // This hold took the maker's whole displayed size, so the order left
        // the book and its node with it: the pool can have filled up while the
        // hold was open. Nothing to modify, so the owner is told the order is
        // gone.
        cancelRefused(host, h.maker, symbol, h.makerAccount, h.makerClientOrderId, h.qty,
                      h.makerCumQtyAtHold);
        return;
      }
      // Still tracked in orderAccount_/byAccount_: a fully-held maker is never
      // forgotten while its hold is open (see create()).
      host.publish(OrderModified{h.maker, symbol, h.price, outstanding(&rebuilt, h.maker), false,
                                 h.makerAccount, h.makerClientOrderId, h.makerCumQtyAtHold,
                                 rebuilt.leaves});
    }
  }

  // Return a rejected hold's qty to the taker per its TIF.
  template <LastLookHost Host>
  void restoreTaker(Host& host, const Held& h, SymbolId symbol)
  {
    const bool rests = h.takerCanRest();
    if (rests)
    {
      // Reservation keeps backing the restored resting quantity.
      if (auto ro = host.takeResting(h.taker); ro.has_value())
      {
        giveBack(*ro, h.qty);
        // Nothing to undo in its cumQty, unlike the maker side above: the
        // held quantity was never counted there.
        if (!host.reinsertTail(ro->side, *ro))
        {
          cancelRefused(host, h.taker, symbol, h.takerAccount, ro->clientOrderId,
                        ro->leaves + ro->hidden, h.takerCumQtyAtHold);
          return;
        }
        host.publish(OrderModified{h.taker, symbol, ro->price, outstanding(&*ro, h.taker), false,
                                   h.takerAccount, ro->clientOrderId, h.takerCumQtyAtHold, ro->leaves});
      }
      else
      {
        RestingOrder rebuilt{h.taker, h.takerAccount, h.takerPrice, {}, h.takerSide};
        rebuilt.clientOrderId = h.takerClientOrderId;
        // Its own flags, for the same reason the maker rebuild carries them: a
        // reduce-only leg reserves no margin, so re-resting it as a plain
        // order leaves an order on the book that can OPEN a position with
        // nothing behind it, and a last-look one would trade without being
        // asked.
        rebuilt.reduceOnly = h.takerReduceOnly;
        rebuilt.lastLook = h.takerLastLook;
        rebuilt.peak = h.takerPeak;
        giveBack(rebuilt, h.qty);
        // As the book counts it. A remainder that rested can have been held
        // against in its turn, as a maker.
        rebuilt.cumQty = h.takerCumQtyAtHold + heldAsMaker(h.taker);
        if (!host.reinsertTail(h.takerSide, rebuilt))
        {
          // Nothing of this taker rests, so there is no accept to send: it
          // ends the way its TIF would have ended it, with its held buying
          // power released.
          cancelRefused(host, h.taker, symbol, h.takerAccount, h.takerClientOrderId, h.qty,
                        h.takerCumQtyAtHold);
          return;
        }
        host.adoptRestingTaker(h);
        host.publish(OrderAccepted{h.taker, symbol, h.takerSide, h.takerPrice,
                                   outstanding(&rebuilt, h.taker), true, rebuilt.leaves,
                                   h.takerAccount, h.takerClientOrderId, h.takerCumQtyAtHold});
      }
      return;
    }
    // IOC / FOK / MARKET: the residual never rests -- release the taker's held
    // buying power and cancel it with the reason its TIF would have produced.
    host.releaseHeldLeg(h.taker, h.qty);
    const CancelReason reason = (h.takerType == OrderType::MARKET) ? CancelReason::MarketResidual
                                : (h.takerTif == TimeInForce::FOK)
                                    ? CancelReason::FillOrKillResidual
                                    : CancelReason::ImmediateOrCancelResidual;
    // h.qty is exactly the residual being killed (LeavesQty).
    host.publish(OrderCanceled{h.taker, symbol, reason, h.takerAccount, h.takerClientOrderId,
                               h.qty, h.takerCumQtyAtHold});
  }

  std::unordered_map<uint64_t, Held> held_;
  std::unordered_map<uint64_t, Held>::node_type spare_;

  IdMap<Leg> legs_;

  uint64_t seq_{0};

  std::vector<uint64_t> fresh_;  // stamped at the end of the matching pass

  // Diagnostic only, like the pro-rata skip counters: conduct measurement, not
  // matching state, so it stays out of the state hash and the snapshot.
  std::unordered_map<uint64_t, LastLookStats> stats_;
  // Mutable because taking a snapshot is a const operation on the engine.
  mutable SnapshotLock statsLock_;

  uint64_t riskRejected_{0};

  uint64_t toleranceRejected_{0};

  // Mirror of held_.size() readable from other threads (the shard's idle
  // sweeper); the component itself never reads it for logic.
  std::atomic<uint64_t> open_{0};
};

}  // namespace lrvx::venue::engine

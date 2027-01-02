/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <lrvx/common.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lrvx
{

// An order as HyperliquidOrderLedger knows it. `key` is what the ledger's calls
// take. It is the order's engine id, except for an order that replaced another
// one under the engine id the two share: the venue has two orders then, and what
// it reports of one must not count for the other.
struct HyperliquidLedgerOrder : Order
{
  HyperliquidLedgerOrder() = default;
  explicit HyperliquidLedgerOrder(const Order& order) : Order(order), key(order.id) {}
  HyperliquidLedgerOrder(const Order& order, OrderId orderKey) : Order(order), key(orderKey) {}

  OrderId key{};
};

// State the order executor and the user stream share about orders this process
// sent to Hyperliquid.
//
// The venue reports one execution twice: the order request's answer carries the
// filled total (totalSz at avgPx), and the user stream carries each fill (sz at
// px, with a trade id), replaying recent fills on every (re)subscribe. The
// ledger turns each report into what it adds beyond what was already
// published, so a fill is never published twice. The stream can also report an
// order before the executor learns its oid, so orders are registered by cloid.
//
// Callers must ensure:
//  - the stream reports every fill of an order, in the order they happened
//    (the user stream backfills the gap after a reconnect itself);
//  - client order ids are never reused for the life of the process;
//  - a fill that resolves to no order is reported by the caller as a position
//    change, not an order fill.
//
// Thread-safe: the executor calls from its transport thread, the stream from
// the socket's delivery thread.
class HyperliquidOrderLedger
{
 public:
  using Clock = std::chrono::steady_clock;

  static constexpr std::chrono::milliseconds kDefaultTurnWait{100};

  // Finished orders are kept for at least `retention`, since late or replayed
  // fills can still arrive. `maxFinished` is the hard memory bound: past it the
  // oldest finished orders are evicted even inside the retention window. Live
  // orders are never evicted. `turnWait` bounds the wait in turn().
  explicit HyperliquidOrderLedger(std::chrono::seconds retention = std::chrono::hours{24},
                                  size_t maxFinished = 250'000,
                                  std::chrono::milliseconds turnWait = kDefaultTurnWait);

  // Registers an order about to be sent under this cloid and returns its key.
  // Returns nullopt, changing nothing, when the cloid or order id is already
  // registered or the id is reserved by a pending replacement. The id of an
  // order that ended REJECTED is free: it names the new order from here on, and
  // reused() tells a late report about the earlier one from a report about it.
  std::optional<OrderId> registerOrder(std::string_view cloid, const Order& order);

  // The order the engine id names now: of those a modify left under one id, the
  // last one the venue is known to have placed.
  std::optional<HyperliquidLedgerOrder> findById(OrderId id) const;
  // The engine id of the order under the key; the key itself when the ledger
  // does not know it.
  OrderId idOf(OrderId key) const;
  // Empty for an unknown order.
  std::string cloidOf(OrderId key) const;

  // True when the key names another order by now than the one sent under this
  // cloid: that one ended REJECTED and its id was registered again.
  bool reused(OrderId key, std::string_view cloid) const;

  // Binds a venue oid to the order sent under cloid. True when the oid is that
  // order's afterwards, so rebinding its own oid returns true. Returns false,
  // changing nothing, when the cloid is unknown or the oid is bound to another
  // order.
  //
  // An order modified before its own oid was heard still waits for it. The oid
  // then goes to the earliest such order under the cloid, except that the venue
  // hands out growing oids: one above a later order's own is not an earlier
  // order's. Returns false when it went to an order the cloid no longer names.
  //
  // A modify gives the order a new oid under the same cloid, and the stream can
  // report it before the modify's answer arrives. So while a replacement is
  // pending, a new oid for an order that already has one commits the
  // replacement and binds to it. After abortReplace, an order that had an oid
  // refuses every further oid, since it can only belong to the abandoned
  // modify. An order with no oid yet binds the first oid it sees to itself.
  bool bindOid(std::string_view cloid, uint64_t oid);

  // How many orders a new oid under the cloid can be of: those still waiting
  // for their first, and the replacement of a modify in flight.
  size_t possibleOwners(std::string_view cloid, uint64_t oid) const;

  // Binds an oid the venue's answer to this very order names. Unlike a bind by
  // cloid it never settles a replace, and it holds for an order whose cloid a
  // modify has handed on already. Returns false, changing nothing, when the
  // order is unknown or the oid is bound to another one.
  bool bindOwnOid(OrderId key, uint64_t oid);

  // The oid most recently bound to the order; nullopt when none is or the
  // order is unknown.
  std::optional<uint64_t> oidOf(OrderId key) const;

  // A modify is about to be sent for the cloid's order. The replacement takes
  // an engine id of its own or keeps the one of `old`. Returns its key. Until
  // the modify is settled (commitReplace, abortReplace, or a bind of the new
  // oid) the cloid and the engine id still name the old order, and the key is
  // reserved: knows() is true for it and registerOrder refuses it. Returns
  // nullopt, changing nothing, when the cloid does not name `old` (another
  // replacement may have taken it over since the caller looked), `old` has
  // completed, a replacement is already pending, or another order than `old`
  // has replacement.id registered or reserved.
  std::optional<OrderId> beginReplace(std::string_view cloid, OrderId old,
                                      const Order& replacement);

  // The modify succeeded: the pending replacement takes over the cloid as in
  // replaceOrder. Returns false when that replacement is not the pending one: a
  // bind already committed it, and the next modify may be pending by now.
  bool commitReplace(std::string_view cloid, OrderId replacement,
                     Clock::time_point now = Clock::now());

  // The modify was refused or its answer never came. The replacement is
  // dropped, its id is free again, and the old order refuses new oids from now
  // on. Returns false when that replacement is not the pending one, as in
  // commitReplace.
  bool abortReplace(std::string_view cloid, OrderId replacement);

  // beginReplace and commitReplace in one step, for a caller that has already
  // put the replacement in the tracker.
  //
  // The old order completes at `now` (or keeps its earlier completion time)
  // and keeps its oids, so late fills under them still resolve to it. The cloid
  // resolves to the replacement, whose published total starts at zero. Returns
  // false, changing nothing, when the cloid is unknown, a replacement is
  // pending, or another order than the cloid's has replacement.id registered or
  // reserved.
  bool replaceOrder(std::string_view cloid, const Order& replacement,
                    Clock::time_point now = Clock::now());

  // True for an order held live or remembered, or a key reserved by a pending
  // replacement.
  bool knows(OrderId key) const;

  // True when a replace begun and neither committed nor aborted names the key,
  // as the old order or as the replacement.
  bool replacePending(OrderId key) const;

  // The venue confirmed a cancel by cloid, asked for `key`. Returns the order it
  // ended: the one the cloid names now, or `key` for a cloid that is not
  // registered. nullopt while a replacement is pending: either of the two may
  // have been live, and canceled() names the one that was once the replace is
  // settled.
  std::optional<OrderId> cancelConfirmed(OrderId key, std::string_view cloid);

  // True when a cancel by cloid is known to have ended the order.
  bool canceled(OrderId key) const;

  // True when a modify replaced the order. The venue reports it canceled, but
  // only REPLACED and late fills are published for it.
  bool replaced(OrderId key) const;

  // True when another order has the order's id by now: a modify that keeps the
  // id gives it to the replacement.
  bool isIdPassedOn(const HyperliquidLedgerOrder& order) const;

  // REPLACED event for the old order of a committed modify. The commit claims
  // REPLACED as the old order's terminal status (unless another terminal was
  // claimed first) and holds the event as due; if SUBMITTED was not claimed
  // yet it is claimed too, and `submitted` tells the publisher to send it
  // first. Whichever thread can commit the replace calls takeReplace under the
  // old order's turn right after, so exactly one REPLACED goes out, before any
  // event of the replacement. The due event survives eviction of the old
  // order's entry.
  struct Replace
  {
    // filledQuantity is what was published for it at the commit.
    HyperliquidLedgerOrder order;
    HyperliquidLedgerOrder newOrder;
    bool submitted{false};
  };
  std::optional<Replace> takeReplace(OrderId oldKey);

  // The modify's answer was lost and the venue did not tell what became of it.
  // It stays pending: a bind of the new oid still commits it, and the order's
  // own end says that it failed. Whoever completes the order calls
  // takeFailedReplace after that, and so does the caller here, for an order
  // that has ended already. It returns the modify once, aborted, for a
  // REPLACE_REJECTED with kFailedReplace as the reason.
  void leaveReplaceOpen(OrderId key, OrderId replacement);
  std::optional<Replace> takeFailedReplace(OrderId key);
  static constexpr const char* kFailedReplace =
      "the venue did not carry the modify out: the order has ended";

  // The tracker has one record for an engine id. It is about the order the id
  // names once trackReplacement has put that order there; what the calls below
  // are told of an earlier order under the id leaves it alone.

  // Records a committed replace in the tracker: the old order as REPLACED, or
  // its record handed to the replacement that keeps its id; the replacement
  // under its cloid, with its oid if one is bound and what was published for it
  // so far, canceled if its cancel was confirmed already. Does nothing for a
  // replacement the tracker holds. oldId is the old order's engine id, and
  // `replacement` the key of the new one.
  // Whoever publishes the REPLACED calls it first, so a listener can cancel the
  // replacement at once.
  void trackReplacement(OrderTracker& tracker, OrderId oldId, OrderId replacement);

  // Brings the tracker's filled quantity of the order up to what was published
  // for it. Counts a fill that comes after the order's end as well, and none
  // twice. Does nothing for an order the tracker does not hold yet:
  // trackReplacement brings its fills along.
  void trackFills(OrderTracker& tracker, OrderId key) const;

  // Gives the tracker the order's oid, and with it the fills of an ended order,
  // which the tracker takes only under an exchange id.
  void trackOid(OrderTracker& tracker, OrderId key, uint64_t oid) const;

  void trackCanceled(OrderTracker& tracker, OrderId key);
  void trackRejected(OrderTracker& tracker, OrderId key, std::string_view reason) const;

  // The order as registered; its filledQuantity is not kept up to date
  // (published() is).
  std::optional<HyperliquidLedgerOrder> findByCloid(std::string_view cloid) const;
  std::optional<HyperliquidLedgerOrder> findByOid(uint64_t oid) const;
  // By the oid when it is bound. Otherwise by the cloid: the order it names
  // when oid is 0 (none given), else the order bindOid would give the oid to as
  // its first one. An unknown nonzero oid never resolves to an order that has
  // its own oid: it belongs to an evicted order, such as a replaced one, whose
  // late fill must not count against the replacement that inherited the cloid.
  std::optional<HyperliquidLedgerOrder> find(std::string_view cloid, uint64_t oid) const;

  // What a report adds: one fill event to publish, and the order's filled
  // total after it.
  struct Increment
  {
    Quantity qty{};
    Price price{};
    Quantity cumulative{};
    // cumulative reached the order's quantity.
    bool complete{false};
  };

  // The request's answer: totalSz filled in total at average avgPx. Returns
  // the unpublished part of totalSz, priced so that everything published
  // averages avgPx to within the last fixed-point digit (avgPx itself when
  // nothing was published before, or when that price would not be positive).
  // nullopt when it adds nothing, the order is unknown, or totalSz or avgPx is
  // not positive.
  std::optional<Increment> onInlineTotal(OrderId key, Quantity totalSz, Price avgPx);

  // The stream: one fill of sz at px with trade id tid. Returns the part of
  // the stream's running total beyond what was published, at px. nullopt for a
  // repeated tid, a fill the answer already counted, an unknown order, or a
  // non-positive sz or px.
  std::optional<Increment> onStreamFill(OrderId key, uint64_t tid, Quantity sz, Price px);

  // Both threads publish status events, so each claims a status before
  // publishing it, under the order's turn so the bus sees claim order. Per
  // order:
  //  - at most one terminal status (FILLED, CANCELED, REJECTED, EXPIRED,
  //    REPLACED), followed only by fills;
  //  - SUBMITTED at most once and never after another claimed status, except
  //    REPLACE_REJECTED and REJECTED_RATE_LIMIT, which report a refused request
  //    and can come first. A publisher whose event can be the order's first
  //    claims SUBMITTED ahead of it. A modify's replacement starts with
  //    SUBMITTED already claimed and unpublished, since the replace is
  //    reported as REPLACED on the old order;
  //  - PENDING_TRIGGER at most once, never after ACCEPTED or TRIGGERED, and
  //    ACCEPTED never after PENDING_TRIGGER;
  //  - ACCEPTED and TRIGGERED at most once each;
  //  - fills are not status events and go out even after a terminal status.
  // A complete increment's publisher claims FILLED with it. False for an
  // unknown order.
  bool claimStatus(OrderId key, OrderEventStatus status);

  // An order's turn to claim and publish, so the other thread cannot publish
  // between a claim and its event. Everything one report publishes goes out
  // under one turn. Released when the Turn is destroyed; reentrant for the
  // holding thread.
  //
  // turn() waits at most turnWait, because the holder may be blocked on a bus
  // whose consumer is the waiting thread. When the wait runs out the Turn is
  // not held(); the caller still claims and publishes, possibly out of claim
  // order.
  class Turn
  {
   public:
    Turn() = default;
    Turn(Turn&& other) noexcept;
    Turn& operator=(Turn&& other) noexcept;
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;
    ~Turn();

    bool held() const { return _ledger != nullptr; }

   private:
    friend class HyperliquidOrderLedger;
    Turn(HyperliquidOrderLedger* ledger, OrderId key) : _ledger(ledger), _key(key) {}
    void release();

    HyperliquidOrderLedger* _ledger{nullptr};
    OrderId _key{};
  };
  [[nodiscard]] Turn turn(OrderId key);

  std::optional<OrderEventStatus> terminalStatus(OrderId key) const;

  // Zero when the order is unknown.
  Quantity published(OrderId key) const;

  // The order reached a terminal state at `now`; it stays resolvable for the
  // retention period. Only the first call starts the retention clock. Runs
  // eviction against `now`.
  void complete(OrderId key, Clock::time_point now = Clock::now());

  // Live plus remembered finished orders.
  size_t size() const;

 private:
  struct Entry
  {
    HyperliquidLedgerOrder order;
    std::string cloid;
    std::vector<uint64_t> oids;
    int64_t publishedQty{0};
    Volume publishedNotional{};
    // Total the stream reported, over distinct trade ids.
    int64_t streamQty{0};
    std::unordered_set<uint64_t> tids;
    bool completed{false};
    Clock::time_point completedAt{};
    // The order a modify replaced with this one.
    std::optional<OrderId> predecessor;
    // The last oid known of the orders before this one, which may be forgotten
    // by now: the venue's oids only grow, so this order's own is above it.
    uint64_t oidBefore{0};
    std::optional<HyperliquidLedgerOrder> pendingReplacement;
    bool replaced{false};
    bool replaceAborted{false};
    bool replaceLeftOpen{false};
    // While a replacement is pending, this may be its cancel instead.
    bool canceled{false};
    // One bit per claimed OrderEventStatus.
    uint64_t claimed{0};
    std::optional<OrderEventStatus> terminal;
    // For an order that took over the engine id of another one: the tracker's
    // record under that id is about this order.
    bool tracked{false};
  };

  bool claimLocked(Entry& entry, OrderEventStatus status);
  Entry* entryLocked(OrderId key);
  const Entry* entryLocked(OrderId key) const;
  // The key of the order the engine id names now.
  OrderId keyOfLocked(OrderId id) const;
  OrderId newKeyLocked();
  // The engine id to tell the tracker of the order under; nullopt when the
  // tracker's record under it is about another order.
  std::optional<OrderId> trackedIdLocked(OrderId key) const;
  void trackFillsLocked(OrderTracker& tracker, OrderId key) const;
  // The key a replacement of `old` takes; nullopt when its id is taken.
  std::optional<OrderId> keyOfReplacementLocked(const Entry& old, const Order& replacement);
  // The orders under one cloid that still wait for their first oid and can own
  // an unbound one.
  struct Waiting
  {
    std::optional<OrderId> earliest;
    size_t count{0};
  };
  Waiting withoutOidLocked(OrderId named, uint64_t oid) const;
  void abortLocked(Entry& entry);
  void completeLocked(OrderId key, Clock::time_point now);
  void evictLocked(Clock::time_point now);
  void forgetLocked(std::unordered_map<OrderId, Entry>::iterator entry);
  // Hands the cloid over to `replacement` and completes the order it named.
  void replaceLocked(std::unordered_map<std::string, OrderId>::iterator byCloid,
                     const HyperliquidLedgerOrder& replacement, Clock::time_point now);
  Increment publishLocked(Entry& entry, Quantity qty, Price price, Quantity cumulative);
  void releaseTurn(OrderId key);

  struct TurnHolder
  {
    std::thread::id thread;
    int holds{0};
  };

  std::chrono::seconds _retention;
  size_t _maxFinished;
  std::chrono::milliseconds _turnWait;
  mutable std::mutex _mutex;
  std::condition_variable _turnReleased;
  // Everything below is by key.
  std::unordered_map<OrderId, TurnHolder> _turns;
  std::unordered_map<OrderId, Entry> _entries;
  std::unordered_map<std::string, OrderId> _byCloid;
  std::unordered_map<uint64_t, OrderId> _byOid;
  std::deque<OrderId> _completed;
  std::unordered_set<OrderId> _reserved;
  std::unordered_map<OrderId, Replace> _replaceDue;
  // Engine id to the key of the order it names, where the two differ.
  std::unordered_map<OrderId, OrderId> _keys;
  uint64_t _lastKey{0};
};

}  // namespace lrvx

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

  // Registers an order about to be sent under this cloid. Returns false,
  // changing nothing, when the cloid or order id is already registered or the
  // id is reserved by a pending replacement.
  //
  // inTracker false means the OrderTracker does not hold the order yet (the
  // executor inserts it once the venue names the oid, and the stream can
  // report a fill before that). Its increments then say tracked = false, and
  // track() hands their total over.
  bool registerOrder(std::string_view cloid, const Order& order, bool inTracker = true);

  // The order is now in the tracker. Returns the quantity published while it
  // was untracked, for the caller to add to the tracker; zero when it was
  // already tracked or is unknown. Decided under the lock, so every published
  // quantity reaches the tracker exactly once.
  Quantity track(OrderId id);

  // Binds a venue oid to the order sent under cloid. Returns false, changing
  // nothing, when the cloid is unknown or the oid is bound to another order.
  // Rebinding the order's own oid returns true.
  //
  // A modify gives the order a new oid under the same cloid, and the stream can
  // report it before the modify's answer arrives. So while a replacement is
  // pending, a new oid for an order that already has one commits the
  // replacement and binds to it. After abortReplace, an order that had an oid
  // refuses every further oid, since it can only belong to the abandoned
  // modify. An order with no oid yet binds the first oid it sees to itself.
  bool bindOid(std::string_view cloid, uint64_t oid);

  // The oid most recently bound to the order; nullopt when none is or the
  // order is unknown.
  std::optional<uint64_t> oidOf(OrderId id) const;

  // A modify is about to be sent for the cloid's order. Until it is settled
  // (commitReplace, abortReplace, or a bind of the new oid) the cloid still
  // names the old order and replacement.id is reserved: knows() is true for it
  // and registerOrder refuses it. The replacement starts untracked (see
  // registerOrder). Returns false, changing nothing, when the cloid is unknown,
  // its order has completed, a replacement is already pending, or
  // replacement.id is registered or reserved.
  bool beginReplace(std::string_view cloid, const Order& replacement);

  // The modify succeeded: the pending replacement takes over the cloid as in
  // replaceOrder. Returns false when nothing was pending (a bind already
  // committed it, or none was begun).
  bool commitReplace(std::string_view cloid, Clock::time_point now = Clock::now());

  // The modify was refused or its answer never came. The replacement is
  // dropped, its id is free again, and the old order refuses new oids from now
  // on. Returns false when nothing was pending, including when a bind already
  // committed the replacement.
  bool abortReplace(std::string_view cloid);

  // beginReplace and commitReplace in one step, for a caller that has already
  // put the replacement in the tracker.
  //
  // The old order completes at `now` (or keeps its earlier completion time)
  // and keeps its oids, so late fills under them still resolve to it. The cloid
  // resolves to the replacement, whose published total starts at zero. Returns
  // false, changing nothing, when the cloid is unknown, a replacement is
  // pending, or replacement.id is registered or reserved.
  bool replaceOrder(std::string_view cloid, const Order& replacement,
                    Clock::time_point now = Clock::now());

  // True for an order held live or remembered, or an id reserved by a pending
  // replacement.
  bool knows(OrderId id) const;

  // True when a modify replaced the order. The venue reports it canceled, but
  // only REPLACED and late fills are published for it.
  bool replaced(OrderId id) const;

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
    Order order;
    Order newOrder;
    bool submitted{false};
  };
  std::optional<Replace> takeReplace(OrderId oldId);

  // The order as registered; its filledQuantity is not kept up to date
  // (published() is).
  std::optional<Order> findByCloid(std::string_view cloid) const;
  std::optional<Order> findByOid(uint64_t oid) const;
  // By the oid when it is bound. Otherwise by the cloid, but only when that
  // order has no oid yet, already has this oid, or oid is 0 (none given). An
  // unknown nonzero oid never resolves to an order that has its own oid: it
  // belongs to an evicted order, such as a replaced one, whose late fill must
  // not count against the replacement that inherited the cloid.
  std::optional<Order> find(std::string_view cloid, uint64_t oid) const;

  // What a report adds: one fill event to publish, and the order's filled
  // total after it.
  struct Increment
  {
    Quantity qty{};
    Price price{};
    Quantity cumulative{};
    // cumulative reached the order's quantity.
    bool complete{false};
    // False: the tracker does not hold the order yet, track() hands qty over.
    bool tracked{true};
  };

  // The request's answer: totalSz filled in total at average avgPx. Returns
  // the unpublished part of totalSz, priced so that everything published
  // averages avgPx to within the last fixed-point digit (avgPx itself when
  // nothing was published before, or when that price would not be positive).
  // nullopt when it adds nothing, the order is unknown, or totalSz or avgPx is
  // not positive.
  std::optional<Increment> onInlineTotal(OrderId id, Quantity totalSz, Price avgPx);

  // The stream: one fill of sz at px with trade id tid. Returns the part of
  // the stream's running total beyond what was published, at px. nullopt for a
  // repeated tid, a fill the answer already counted, an unknown order, or a
  // non-positive sz or px.
  std::optional<Increment> onStreamFill(OrderId id, uint64_t tid, Quantity sz, Price px);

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
  bool claimStatus(OrderId id, OrderEventStatus status);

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
    Turn(HyperliquidOrderLedger* ledger, OrderId id) : _ledger(ledger), _id(id) {}
    void release();

    HyperliquidOrderLedger* _ledger{nullptr};
    OrderId _id{};
  };
  [[nodiscard]] Turn turn(OrderId id);

  std::optional<OrderEventStatus> terminalStatus(OrderId id) const;

  // Zero when the order is unknown.
  Quantity published(OrderId id) const;

  // The order reached a terminal state at `now`; it stays resolvable for the
  // retention period. Only the first call starts the retention clock. Runs
  // eviction against `now`.
  void complete(OrderId id, Clock::time_point now = Clock::now());

  // Live plus remembered finished orders.
  size_t size() const;

 private:
  struct Entry
  {
    Order order;
    std::string cloid;
    std::vector<uint64_t> oids;
    int64_t publishedQty{0};
    Volume publishedNotional{};
    // Total the stream reported, over distinct trade ids.
    int64_t streamQty{0};
    std::unordered_set<uint64_t> tids;
    bool completed{false};
    Clock::time_point completedAt{};
    bool tracked{true};
    // Published while not tracked, for track() to hand over.
    int64_t untrackedQty{0};
    std::optional<Order> pendingReplacement;
    bool replaced{false};
    bool replaceAborted{false};
    // One bit per claimed OrderEventStatus.
    uint64_t claimed{0};
    std::optional<OrderEventStatus> terminal;
  };

  bool claimLocked(Entry& entry, OrderEventStatus status);
  Entry* entryLocked(OrderId id);
  const Entry* entryLocked(OrderId id) const;
  void completeLocked(OrderId id, Clock::time_point now);
  void evictLocked(Clock::time_point now);
  // Hands the cloid over to `replacement` and completes the order it named.
  void replaceLocked(std::unordered_map<std::string, OrderId>::iterator byCloid,
                     const Order& replacement, bool tracked, Clock::time_point now);
  Increment publishLocked(Entry& entry, Quantity qty, Price price, Quantity cumulative);
  void releaseTurn(OrderId id);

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
  std::unordered_map<OrderId, TurnHolder> _turns;
  std::unordered_map<OrderId, Entry> _entries;
  std::unordered_map<std::string, OrderId> _byCloid;
  std::unordered_map<uint64_t, OrderId> _byOid;
  std::deque<OrderId> _completed;
  std::unordered_set<OrderId> _reserved;
  std::unordered_map<OrderId, Replace> _replaceDue;
};

}  // namespace lrvx

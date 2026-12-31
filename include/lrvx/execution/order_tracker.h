#pragma once

#include "lrvx/common.h"
#include "lrvx/engine/engine_config.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/execution/order.h"

#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace lrvx
{

struct OrderState
{
  Order localOrder;
  std::string exchangeOrderId;
  std::string clientOrderId;
  OrderEventStatus status{OrderEventStatus::NEW};
  Quantity filled{};

  TimePoint createdAt{};
  TimePoint lastUpdate{};

  /// REPLACED belongs here: onReplaced() writes it on the superseded order,
  /// which works no longer. Leaving it out kept every amended order "active" for
  /// the life of the process, so activeOrderCount() counted dead orders and
  /// pruneTerminal() could not reclaim them.
  bool isTerminal() const noexcept
  {
    return status == OrderEventStatus::FILLED || status == OrderEventStatus::CANCELED ||
           status == OrderEventStatus::REJECTED || status == OrderEventStatus::EXPIRED ||
           status == OrderEventStatus::REPLACED;
  }
};

/// Bounded order-state map.
///
/// Capacity policy. The tracker holds at most capacity() entries. Nothing on
/// the live path called pruneTerminal(), so the tracker prunes itself: when an
/// insert (onSubmitted or onReplaced) finds the map full, terminal entries are
/// dropped to make room. History is what gets sacrificed - a live order is
/// never evicted.
///
/// If the map is full of live orders the insert is refused: onSubmitted() and
/// onReplaced() return false and log an error. Dropping a live order silently
/// would leave a working order on the venue that the process no longer knows
/// about, which is strictly worse than refusing the submit at a point where
/// the caller can still react.
class OrderTracker
{
 public:
  OrderTracker() : OrderTracker(static_cast<size_t>(config::ORDER_TRACKER_CAPACITY)) {}

  explicit OrderTracker(size_t capacity);

  size_t capacity() const noexcept { return _capacity; }

  /// Enters the order. False when the tracker is full of live orders or the id
  /// is taken. The id of a rejected order is free again: it never worked at the
  /// venue, so its entry is overwritten.
  bool onSubmitted(const Order& order, std::string_view exchangeOrderId, std::string_view clientOrderId = "");
  bool onFilled(OrderId id, Quantity fill);
  bool onPendingCancel(OrderId id);
  bool onCanceled(OrderId id);
  bool onExpired(OrderId id);

  /// `enteredBy` is for an answer that can come late. The id of a rejected order
  /// may be in use again by then, so an entry created after `enteredBy` is
  /// another order: nothing changes and the result is false.
  bool onRejected(OrderId id, std::string_view reason, TimePoint enteredBy = TimePoint::max());

  /// The venue put `newOrder` in the place of `oldId`: the old entry becomes
  /// REPLACED, the new one starts with nothing filled. A replacement under the
  /// id of the old order takes over its entry and keeps createdAt. False when
  /// the tracker is full of live orders or the new id is taken; the id of a
  /// rejected order is free, as in onSubmitted().
  bool onReplaced(OrderId oldId, const Order& newOrder, std::string_view newExchangeId, std::string_view newClientOrderId = "");

  /// The same for a venue that changes the order itself: what was filled before
  /// counts towards the new size, an empty `exchangeId` means that the order
  /// keeps the one it has, and an order that was over by then stays so under the
  /// new id. FILLED by the count of onFilled() alone is not over: the new size
  /// can leave something to fill. An amend does not make an order FILLED either:
  /// when the new size is what the order has filled, the venue says that it is
  /// over. When the new id is taken the order goes on under the old one.
  ///
  /// Two amends of one order can be on their way at once. When the answer to the
  /// first has given it another id, the second is about the entry that has the
  /// order now: with `newOrder.id == oldId` that entry gets the new values and
  /// keeps its id. False when `oldId` was replaced and no entry has the order.
  bool onAmended(OrderId oldId, const Order& newOrder, std::string_view exchangeId, std::string_view clientOrderId = "");

  /// For a venue that places a new order: a request to put `newId` in the place
  /// of an order is on its way. The venue can report the new order before it
  /// answers, and what onVenueEvent() hears of it is kept for the entry that
  /// onReplaced() makes. Call it before the request is sent; each call ends with
  /// one onReplaced() or, when nothing was replaced, one onReplaceRejected().
  void onPendingReplace(OrderId newId);
  void onReplaceRejected(OrderId newId);

  /// What the private stream of the venue says of an order, in one step. The
  /// order is the one with `exchangeOrderId`, or else the one with `clientId`
  /// that has no exchange order id yet and gets this one; `clientId` is the id
  /// this process gave the order, absent when it was placed elsewhere. Nothing
  /// changes for any other order, for one that was rejected, or after the end that
  /// the venue gave the order.
  ///
  /// A cancel or a replace closes the order here when the venue takes the
  /// request, and what it had filled by then can come later. Such fills count,
  /// and do not open the order again. The end that the venue gives it takes the
  /// place of CANCELED and EXPIRED; REPLACED stays.
  ///
  /// `ev.order.filledQuantity` is all that the order has filled, `ev.fillQty`
  /// what is new, used when the total is zero. The order is over when the venue
  /// says so, whatever its size is here: the size can be changing at the venue
  /// with the answer still on its way.
  void onVenueEvent(const OrderEvent& ev, std::string_view exchangeOrderId,
                    std::optional<OrderId> clientId);

  /// Sets and indexes the exchange order id of an order entered without one
  /// (a lost answer, or an amend whose answer carries no new id), in any
  /// status. Returns true when set or already equal; false, changing nothing,
  /// when the order is unknown, the id is empty, or it already has another.
  /// `enteredBy` as in onRejected().
  bool onExchangeOrderId(OrderId id, std::string_view exchangeOrderId,
                         TimePoint enteredBy = TimePoint::max());

  std::optional<OrderState> get(OrderId id) const;

  /// The local id that onSubmitted / onReplaced recorded the given exchange
  /// order id for. Venue WS reports are keyed by the venue's own id
  /// (Hyperliquid `oid`, Binance `orderId`), so fill reconciliation needs
  /// this direction; without it every adapter grows a parallel map. A
  /// terminal entry still resolves until it is pruned — late fills on a
  /// replaced order arrive keyed by the superseded id — and when a venue
  /// reuses an id, the newest holder wins.
  std::optional<OrderId> findLocalIdByExchangeOrderId(std::string_view exchangeOrderId) const;

  bool exists(OrderId id) const;

  /// Whether a new order cannot have this id: an order here has it, and that
  /// order was not rejected.
  bool isIdTaken(OrderId id) const;

  bool isActive(OrderId id) const;

  std::optional<OrderEventStatus> getStatus(OrderId id) const;

  size_t activeOrderCount() const;

  size_t totalOrderCount() const;

  /// Drop every terminal entry. The tracker calls this itself when an insert
  /// hits the capacity bound; an owner that wants the memory back sooner (end
  /// of session, say) can still call it directly.
  void pruneTerminal();

 private:
  /// Caller holds _mutex. Returns true if there is room for one more entry.
  bool makeRoomLocked();
  void pruneTerminalLocked();

  /// Caller holds _mutex. Keep _byExchangeOrderId in step with _orders:
  /// index on insert, un-index exactly when the entry is dropped.
  void indexExchangeIdLocked(const std::string& exchangeOrderId, OrderId id);
  void unindexExchangeIdLocked(const OrderState& state, OrderId id);

  struct Entry : OrderState
  {
    // FILLED can also be the count of onFilled(), and then an amend to a larger
    // size opens the order again.
    bool isEndedByVenue{false};
  };

  // Requests on their way that put a new order under one id, and what the venue
  // has said of the orders it could be, by exchange order id.
  struct PendingReplace
  {
    size_t requests{0};
    std::unordered_map<std::string, Entry> reports;
  };

  bool replace(OrderId oldId, Order newOrder, std::string_view exchangeOrderId,
               std::string_view clientOrderId, bool inPlace);

  /// Caller holds _mutex. The id of the entry that an amend sent for `id` is
  /// about: the one that has the order by now, or else `id`; nullopt when `id`
  /// was replaced and no entry has the order.
  std::optional<OrderId> findAmendedLocked(OrderId id, std::string_view exchangeOrderId) const;

  /// Caller holds _mutex. The order an event of the venue is about: an entry, or
  /// a report on an order that is replacing one.
  Entry* findVenueOrderLocked(const OrderEvent& ev, std::string_view exchangeOrderId,
                              std::optional<OrderId> clientId);

  /// Caller holds _mutex. One request to replace is over; returns what the venue
  /// has said of `exchangeOrderId` in the meantime.
  std::optional<Entry> endPendingReplaceLocked(OrderId newId, std::string_view exchangeOrderId);

  /// Heterogeneous lookup so a string_view query does not allocate a
  /// temporary std::string on the fill path.
  struct TransparentStringHash
  {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept
    {
      return std::hash<std::string_view>{}(s);
    }
  };

  mutable std::mutex _mutex;
  size_t _capacity;
  std::unordered_map<OrderId, Entry> _orders;
  std::unordered_map<OrderId, PendingReplace> _pendingReplaces;

  // exchangeOrderId -> local id. Bounded by the same capacity as _orders (at
  // most one entry per tracked order) and pruned with it, so the memory
  // bound the capacity promises still holds.
  std::unordered_map<std::string, OrderId, TransparentStringHash, std::equal_to<>>
      _byExchangeOrderId;
};

}  // namespace lrvx

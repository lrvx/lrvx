#pragma once

#include "lrvx/common.h"
#include "lrvx/engine/engine_config.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/execution/order.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace lrvx
{

/// REPLACED belongs here: onReplaced() writes it on the superseded order,
/// which works no longer. Leaving it out kept every amended order "active" for
/// the life of the process, so activeOrderCount() counted dead orders and
/// pruneTerminal() could not reclaim them.
inline constexpr bool isTerminalStatus(OrderEventStatus status) noexcept
{
  return status == OrderEventStatus::FILLED || status == OrderEventStatus::CANCELED ||
         status == OrderEventStatus::REJECTED || status == OrderEventStatus::EXPIRED ||
         status == OrderEventStatus::REPLACED ||
         status == OrderEventStatus::REJECTED_RATE_LIMIT || status == OrderEventStatus::REVERTED;
}

struct OrderState
{
  Order localOrder;
  std::string exchangeOrderId;
  std::string clientOrderId;
  OrderEventStatus status{OrderEventStatus::NEW};
  Quantity filled{};

  TimePoint createdAt{};
  TimePoint lastUpdate{};

  /// Another number for each order of the venue: a replace that keeps the id
  /// puts a new one under it.
  uint64_t generation{0};

  bool isTerminal() const noexcept { return isTerminalStatus(status); }
};

/// What to publish of an event that OrderTracker::onVenueEvent() was given.
struct VenueReport
{
  enum class Action : uint8_t
  {
    Publish,
    /// The order is over for its listeners, another one works in its place:
    /// only a fill is news, and it ends nothing.
    PublishFillOnly,
    /// The end of an order that is being replaced. Whether it was replaced or
    /// cancelled is known with the answer, see ReplaceAnswer::heldEnd.
    Hold,
  };

  Action action{Action::Publish};
  /// The id that the order has here now; nullopt when it is not one of these.
  std::optional<OrderId> id;
  /// The order had the id before, and another has it now.
  bool isOfEarlierOrder{false};
  /// The event is the first sign that the venue has carried out a replace:
  /// REPLACED with these two goes out before the event.
  std::optional<std::pair<Order, Order>> replaced;
};

/// How a request to replace an order ended, see OrderTracker::onPendingReplace().
struct ReplaceAnswer
{
  /// The order as it was, and the one that was to take its place.
  Order order;
  Order newOrder;
  /// False when a report of the venue has already told that it was replaced:
  /// there is nothing to publish.
  bool isNews{true};
  /// The end of the order, kept back while it was not known what it meant.
  std::optional<OrderEvent> heldEnd;
  /// The order with this id has to be cancelled: a cancel was asked for while
  /// the request was on its way, and reached no working order.
  std::optional<OrderId> toCancel;
  /// A cancel of the new order was asked for, and there is no such order.
  bool isCancelRefused{false};
};

/// How the venue changed an order, see OrderTracker::onAmended().
struct Amendment
{
  /// The order as it was, and as it is now, each with its id at that time.
  Order order;
  Order newOrder;
  /// The order had come to its end first: nothing changed here, and it keeps
  /// the id that `order` has.
  bool isOver{false};
};

/// What to do with a request to cancel, see OrderTracker::onCancelRequested().
struct CancelRequest
{
  enum class Action : uint8_t
  {
    Send,
    /// The order is still to be put in the place of another one, or is over
    /// unless a replace has carried it on. The cancel comes back as
    /// ReplaceAnswer::toCancel or isCancelRefused.
    Wait,
    /// There is no such order, or another one has taken its place.
    Refuse,
  };

  Action action{Action::Refuse};
  /// The order to cancel; nothing but the id of one that is not here.
  OrderState order;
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
  /// counts towards the new size, and an empty `exchangeId` means that the order
  /// keeps the one it has. An order that was over by then stays as it is, under
  /// the old id. FILLED by the count of onFilled() alone is not over: the new
  /// size can leave something to fill. An amend does not make an order FILLED
  /// either: when the new size is what the order has filled, the venue says that
  /// it is over. When the new id is taken the order changes under the old one. A
  /// trigger price of zero leaves the one that the order has.
  ///
  /// Two amends of one order can be on their way at once. When the answer to the
  /// first has given it another id, the second is about the entry that has the
  /// order now: with `newOrder.id == oldId` that entry gets the new values and
  /// keeps its id. nullopt when `oldId` was replaced and no entry has the order,
  /// and where onReplaced() is false.
  std::optional<Amendment> onAmended(OrderId oldId, const Order& newOrder,
                                     std::string_view exchangeId,
                                     std::string_view clientOrderId = "");

  /// An amend that wants `trigger` for the order is about to be sent: whether to
  /// name it. Not when the venue has that trigger: it is the one here, and no
  /// amend has asked for another, whose answer could be on its way or lost. Once
  /// onVenueEvent() has told that the order is past its trigger, neither the one
  /// here nor the one asked for last is named.
  bool onTriggerAsked(OrderId id, Price trigger);

  /// For a venue that places a new order and cancels the old one: a request to do
  /// so is on its way, and `clientOrderId` is the id it gives the new order, one
  /// that no other request has. Call it before the request is sent. False when
  /// `oldId` is not here or the new id is taken.
  ///
  /// The venue can report either order before it answers. The first report of the
  /// new one makes the replacement here; the end of the old one is held.
  bool onPendingReplace(OrderId oldId, const Order& newOrder, std::string_view clientOrderId);

  /// The answer to that request; nullopt when there is no such request.
  std::optional<ReplaceAnswer> onReplaceAccepted(std::string_view clientOrderId,
                                                 std::string_view exchangeOrderId);
  std::optional<ReplaceAnswer> onReplaceRefused(std::string_view clientOrderId);

  /// Whether neither an answer nor a report has told what became of the request.
  bool isReplacePending(std::string_view clientOrderId) const;

  /// The order with this id is to be cancelled. The request is about the order as
  /// it is returned: a report of the venue can put another one under the id
  /// before the request is sent.
  CancelRequest onCancelRequested(OrderId id);

  /// The answer to a cancel of the order that had `generation`. An order that has
  /// taken its place since is not closed.
  bool onCanceled(OrderId id, uint64_t generation);

  /// The venue refused that cancel. False when the refusal is not to be
  /// published: a replace got ahead of the cancel or may have, and then
  /// ReplaceAnswer::toCancel names what is left to cancel.
  bool onCancelRefused(OrderId id, uint64_t generation);

  /// What the private stream of the venue says of an order, in one step. The
  /// order is the one with `exchangeOrderId`, or else the one with `clientId`
  /// that has no exchange order id yet and gets this one; `clientId` is the id
  /// this process gave the order, absent when it was placed elsewhere.
  /// `clientOrderId` is the text it was sent with: it tells the order from an
  /// earlier one that had the same id.
  /// Nothing changes for any other order, for one that was rejected, or after the
  /// end that the venue gave the order.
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
  VenueReport onVenueEvent(const OrderEvent& ev, std::string_view exchangeOrderId,
                           std::optional<OrderId> clientId, std::string_view clientOrderId = "");

  /// Whether onVenueEvent() has ever been called.
  bool hearsTheVenue() const;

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
    // Requests on their way that put another order in the place of this one.
    size_t replacesPending{0};
    std::optional<OrderEvent> heldEnd;
    // A cancel has been sent and not confirmed.
    bool isCancelRequested{false};
    bool isCancelRefused{false};
    // The trigger that was asked for last, from the first amend that wanted
    // another one than the order has here. Zero before that.
    Price askedTrigger{};
    // What the venue has said of the trigger.
    bool isWaitingForTrigger{false};
    bool hasTriggered{false};
    // The id and the generation of the entry that an amend moved the order to.
    std::optional<std::pair<OrderId, uint64_t>> amendedTo;
  };

  using Entries = std::unordered_map<OrderId, Entry>;

  struct PendingReplace
  {
    Order order;
    uint64_t generation{0};
    Order newOrder;
    // Set when a report of the venue has made the replacement, with the
    // generation of its entry.
    bool isDone{false};
    uint64_t newGeneration{0};
    std::optional<OrderId> toCancel;
    // cancelOrder() of the new order.
    bool isCancelRequested{false};
  };

  using PendingReplaces = std::unordered_map<std::string, PendingReplace, TransparentStringHash,
                                             std::equal_to<>>;

  enum class Replaced : uint8_t
  {
    Done,
    Full,
    Taken,
  };

  /// Caller holds _mutex, and calls logReplace() once it does not.
  Replaced replaceLocked(OrderId oldId, const Order& newOrder, std::string_view exchangeOrderId,
                         std::string_view clientOrderId, bool inPlace);
  void logReplace(Replaced result, OrderId oldId, OrderId newId) const;

  /// Caller holds _mutex. The id of the entry that an amend sent for `id` is
  /// about: the one that has the order by now, or else `id`; nullopt when `id`
  /// was replaced and no entry has the order.
  std::optional<OrderId> findAmendedLocked(OrderId id, std::string_view exchangeOrderId);

  /// These hold _mutex at the caller too.
  /// The entry that has the order entered under `id`, after the amends that gave
  /// it other ids.
  Entries::iterator findCurrentLocked(OrderId id);
  /// The entry that has `id` while it is still the order with `generation`.
  Entry* findLocked(OrderId id, uint64_t generation);
  /// Whether a request on its way gives this id to a new order.
  bool isAwaitedLocked(OrderId id) const;
  /// The venue has carried the request out.
  Replaced finishReplaceLocked(PendingReplace& pending, std::string_view clientOrderId,
                               std::string_view exchangeOrderId);
  /// What the venue says of this order is not about the one that has the id now.
  void rememberFormerLocked(const std::string& exchangeOrderId, OrderId id);
  /// Takes what the event says of the order; true when it was rejected.
  bool noteVenueEventLocked(Entry& state, const OrderEvent& ev, VenueReport& report);

  mutable std::mutex _mutex;
  size_t _capacity;
  Entries _orders;
  PendingReplaces _pendingReplaces;
  uint64_t _lastGeneration{0};
  bool _hearsTheVenue{false};

  // exchangeOrderId -> local id. Bounded by the same capacity as _orders (at
  // most one entry per tracked order) and pruned with it, so the memory
  // bound the capacity promises still holds.
  std::unordered_map<std::string, OrderId, TransparentStringHash, std::equal_to<>>
      _byExchangeOrderId;

  // Exchange ids of orders whose local id has gone to another order; the newest
  // `_capacity` of them.
  std::unordered_map<std::string, OrderId, TransparentStringHash, std::equal_to<>> _formerIds;
  std::deque<std::string> _formerIdsByAge;
};

}  // namespace lrvx

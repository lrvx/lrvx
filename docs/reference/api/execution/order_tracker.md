# OrderTracker

`OrderTracker` is a thread-safe container for tracking order state throughout the order lifecycle. It provides mutex-protected access to order status, fills, and exchange metadata, bounded by a configurable capacity.

```cpp
struct OrderState {
  Order localOrder;
  std::string exchangeOrderId;
  std::string clientOrderId;
  OrderEventStatus status{OrderEventStatus::NEW};
  Quantity filled{};
  TimePoint createdAt{};
  TimePoint lastUpdate{};

  bool isTerminal() const noexcept;
};

class OrderTracker {
public:
  OrderTracker();                          // capacity = config::ORDER_TRACKER_CAPACITY
  explicit OrderTracker(size_t capacity);

  size_t capacity() const noexcept;

  bool onSubmitted(const Order& order, std::string_view exchangeOrderId,
                   std::string_view clientOrderId = "");
  bool onFilled(OrderId id, Quantity fill);
  bool onPendingCancel(OrderId id);
  bool onCanceled(OrderId id);
  bool onExpired(OrderId id);
  bool onRejected(OrderId id, std::string_view reason,
                  TimePoint enteredBy = TimePoint::max());
  bool onReplaced(OrderId oldId, const Order& newOrder,
                  std::string_view newExchangeId, std::string_view newClientOrderId = "");
  bool onAmended(OrderId oldId, const Order& newOrder,
                 std::string_view exchangeId, std::string_view clientOrderId = "");
  void onPendingReplace(OrderId newId);
  void onReplaceRejected(OrderId newId);
  void onVenueEvent(const OrderEvent& ev, std::string_view exchangeOrderId,
                    std::optional<OrderId> clientId);
  bool onExchangeOrderId(OrderId id, std::string_view exchangeOrderId,
                         TimePoint enteredBy = TimePoint::max());

  std::optional<OrderState> get(OrderId id) const;
  std::optional<OrderId> findLocalIdByExchangeOrderId(std::string_view exchangeOrderId) const;
  bool exists(OrderId id) const;
  bool isIdTaken(OrderId id) const;
  bool isActive(OrderId id) const;
  std::optional<OrderEventStatus> getStatus(OrderId id) const;

  size_t activeOrderCount() const;
  size_t totalOrderCount() const;
  void pruneTerminal();
};
```

## Purpose

* Track order lifecycle from submission to completion.
* Provide thread-safe access to order state from multiple components.
* Map between local `OrderId`, exchange order IDs, and client order IDs.
* Handle edge cases gracefully (double cancel, duplicate IDs, etc.).

## Methods

| Method | Returns | Description |
|--------|---------|-------------|
| `onSubmitted(order, exchangeId, clientId)` | `bool` | Record new order. Returns `false` if OrderId already exists, or if the tracker is full of live orders. The id of a rejected order is free again: its entry is overwritten. |
| `onFilled(id, fill)` | `bool` | Update filled quantity. Returns `false` if order not found or terminal. |
| `onPendingCancel(id)` | `bool` | Mark as pending cancel. Returns `false` if order not found or terminal. |
| `onCanceled(id)` | `bool` | Mark as canceled. Returns `false` if already terminal (safe double-cancel). |
| `onExpired(id)` | `bool` | Mark as expired. Returns `false` if order not found or terminal. |
| `onRejected(id, reason, enteredBy)` | `bool` | Mark as rejected. Returns `false` if already terminal, or if the entry was created after `enteredBy` (see [Late answers](#late-answers)). |
| `onReplaced(oldId, newOrder, ...)` | `bool` | The venue put a new order in the place of the old one. Marks old as REPLACED (terminal), inserts new with nothing filled. Returns `false` if the tracker is full of live orders or the new id is taken. See [Replacing an order](#replacing-an-order). |
| `onAmended(oldId, newOrder, ...)` | `bool` | The same for a venue that changes the order itself. What was filled before counts towards the new size, and an empty `exchangeId` keeps the venue's id. An order that was over before the answer to the amend came stays so under the new id. An order that is `FILLED` only by the count of `onFilled()` is not over: an amend opens it again. If the new id is taken, the order goes on under the old one. |
| `onPendingReplace(newId)` | `void` | A request to put a new order in the place of another is about to be sent. See [Events before the answer](#events-before-the-answer). |
| `onReplaceRejected(newId)` | `void` | That request replaced nothing. |
| `onVenueEvent(ev, exchangeId, clientId)` | `void` | What the private stream of the venue says of an order. See [Events of the private stream](#events-of-the-private-stream). |
| `onExchangeOrderId(id, exchangeId, enteredBy)` | `bool` | Set the exchange order id of an order entered without one. Returns `false` if the order is not found or has another id, or if the entry was created after `enteredBy`. |
| `get(id)` | `optional<OrderState>` | Retrieve order state copy (nullopt if not found). |
| `findLocalIdByExchangeOrderId(id)` | `optional<OrderId>` | The local id of the order with this exchange order id. |
| `exists(id)` | `bool` | Check if order exists. |
| `isIdTaken(id)` | `bool` | Whether a new order cannot have this id: the tracker has an order under it that was not rejected. |
| `isActive(id)` | `bool` | Check if order exists and is not terminal. |
| `getStatus(id)` | `optional<Status>` | Get just the status without copying full state. |
| `activeOrderCount()` | `size_t` | Count of non-terminal orders. |
| `totalOrderCount()` | `size_t` | Total orders in tracker. |
| `pruneTerminal()` | `void` | Remove all terminal orders to free memory. Also called by the tracker itself when an insert hits the capacity bound. |
| `capacity()` | `size_t` | Maximum number of entries held. |

## OrderState Fields

| Field | Type | Description |
|-------|------|-------------|
| `localOrder` | `Order` | The original order structure. |
| `exchangeOrderId` | `std::string` | Exchange-assigned order ID. |
| `clientOrderId` | `std::string` | Client-assigned order ID (optional). |
| `status` | `OrderEventStatus` | Current order status. |
| `filled` | `Quantity` | Total quantity filled. |
| `createdAt` | `TimePoint` | When order was submitted. |
| `lastUpdate` | `TimePoint` | Last state update timestamp. |

## Terminal States

An order is considered terminal when status is one of:

- `FILLED` — fully executed
- `CANCELED` — canceled by user or system
- `REJECTED` — rejected by exchange
- `EXPIRED` — time-in-force expired
- `REPLACED` — superseded by an amendment; `onReplaced()` writes it on the old order

Terminal orders cannot be modified. Methods return `false` when attempting to modify terminal orders. Only `onVenueEvent()` still changes an order that was closed by the answer to a cancel or a replace: see [Events after the answer](#events-after-the-answer).

## Replacing an order

The two methods differ in what the venue does. Order 1 has size 1 and 0.3 of it is filled. It is changed to size 2:

| | Bitget: `onReplaced` | Bybit: `onAmended` |
|---|---|---|
| At the venue | order 1 is canceled, a new order is placed | the same order gets the new size |
| Filled | 0 | 0.3 |
| Exchange order id | new | the same |

The new order can keep the local id, as `Strategy::emitModify` does: `onReplaced(1, order1, ...)`. There is one entry then. It stays live under the same id and keeps `createdAt`.

Two amends of one order can be on their way at once, and both name it by the id it had. Order 1 is amended to order 2 of size 4, and before the answer also to size 5 under its own id. `onAmended(1, order2, ...)` leaves order 2 open and order 1 `REPLACED`. `onAmended(1, order1, ...)` is then about order 2: it gets size 5 and stays the only open entry. The entry is found by the exchange order id. If no entry has it, the call returns `false` and changes nothing.

`onAmended()` never makes an order `FILLED`, even when the filled quantity reaches the new size: a later amend can have made the order bigger already. The venue says when the order is filled, and `onVenueEvent()` records it.

## Events of the private stream

`onVenueEvent()` takes one event and does everything in one step: finds the order, gives it the exchange order id if it has none, updates the fills and the status.

- The order is the one with this exchange order id. If there is none, it is the one with this client id that has no exchange order id yet. The event of any other order changes nothing.
- `ev.order.filledQuantity` is all that the order has filled. An event that comes twice is counted once. If the venue gives no total (zero), `ev.fillQty` is added.
- The order is over when the venue says so. Order 1 of size 1 is being amended to size 2, and the venue reports a fill of 1 before it answers the amend. The order stays open: the venue has said `PARTIALLY_FILLED`, not `FILLED`.

### Events before the answer

A venue that places a new order can report it before it answers the request:

1. order 1 is to be replaced by order 2, the request is sent;
2. the private stream reports that order 2 has filled 1 of 3;
3. the answer to the request arrives.

At step 2 the tracker has no order 2. Call `onPendingReplace(2)` before the request is sent, and the tracker keeps the report until the answer. `onReplaced(1, order2, ...)` then enters order 2 with 1 filled. If the venue refuses the request, call `onReplaceRejected(2)`: the report is dropped, and order 1 is as it was.

Each `onPendingReplace()` ends with one `onReplaced()` or one `onReplaceRejected()`. A venue that changes the order itself (`onAmended`) does not need them.

### Events after the answer

The answer to a cancel says that the venue took the request. What the order filled before that can come later:

1. order 1 of size 3 is canceled, the venue takes the request, and `onCanceled(1)` closes the order with 0 filled;
2. the private stream reports a fill of 1: the order stays `CANCELED`, now with 1 filled;
3. the private stream reports the end of the order. If it says `FILLED` with 3 filled, the order was filled before the cancel reached it, and the tracker says so too.

An order that was replaced takes such fills in the same way and stays `REPLACED`. After the end that the venue gave the order, and after `REJECTED`, nothing changes any more.

## Late answers

The id of a rejected order can be used again. An answer about the first order can come after that:

1. order 5 is sent, no answer yet;
2. the private stream reports that the venue refused it;
3. a new order 5 is sent;
4. the answer to the first one arrives.

Pass the time at which the first order was entered as `enteredBy`. The entry of the second one was created later, so the call changes nothing and returns `false`.

## Thread Safety

* All methods are protected by `std::mutex`.
* Safe for concurrent access from multiple threads.
* `get()` returns a copy to avoid holding locks during processing.

## Memory Management

* Bounded: the tracker holds at most `capacity()` entries, defaulting to
  `config::ORDER_TRACKER_CAPACITY` (4096, overridable through
  `LRVX_DEFAULT_ORDER_TRACKER_CAPACITY`). The map is sized once at
  construction, so the bound is a memory bound too.
* When an insert finds the map full, terminal entries are dropped to make
  room. History is what gets sacrificed — a live order is never evicted.
* If the map is full of *live* orders, the insert is refused:
  `onSubmitted()` / `onReplaced()` return `false` and log an error. Silently
  dropping a live order would leave a working order on the venue that the
  process no longer knows about, which is strictly worse than refusing the
  submit where the caller can still react.
* `pruneTerminal()` remains callable directly to reclaim the memory sooner,
  for example at the end of a trading session.

## Example Usage

```cpp
OrderTracker tracker;

// Submit order
Order order{.id = 1, .symbol = 100, .side = Side::BUY, ...};
if (!tracker.onSubmitted(order, "EX123", "CLIENT456")) {
  // Duplicate order ID - handle error
}

// Check state
if (auto state = tracker.get(order.id)) {
  std::cout << "Exchange ID: " << state->exchangeOrderId << "\n";
  std::cout << "Status: " << static_cast<int>(state->status) << "\n";
}

// Safe double-cancel
tracker.onCanceled(order.id);  // returns true
tracker.onCanceled(order.id);  // returns false, no error

// Cleanup
tracker.pruneTerminal();
```

## See Also

* [Order](order.md) — Order structure definition
* [OrderEvent](events/order_event.md) — Order event for bus delivery
* [IExecutor](abstract_executor.md) — Executor interface

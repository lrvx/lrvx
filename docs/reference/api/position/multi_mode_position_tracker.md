# MultiModePositionTracker

Position tracking with configurable aggregation: net, per-side (hedging), or grouped (per-order).

## Header

```cpp
#include "lrvx/position/multi_mode_position_tracker.h"
```

## Aggregation Modes

| Mode | Behavior |
|------|----------|
| `NET` | Single position per symbol. BUY adds, SELL deducts. Automatic flip through zero. |
| `PER_SIDE` | Separate long and short positions. Intent via `reduceOnly`/`closePosition` flags or explicit API. |
| `GROUPED` | Each order creates an individual position. Positions opened with the same `orderTag` form one group. |

## Explicit Intent API

```cpp
MultiModePositionTracker tracker{1, PositionAggregationMode::PER_SIDE};

tracker.openLong(symbol, price, qty);
tracker.closeLong(symbol, price, qty);
tracker.openShort(symbol, price, qty);
tracker.closeShort(symbol, price, qty);

// With tag for grouped mode:
tracker.openLong(symbol, price, qty, /*tag=*/42);
tracker.closeLong(symbol, price, qty, /*tag=*/42);
```

Works in all modes. In NET mode, `openLong`/`openShort` both aggregate into the net position.

In GROUPED mode the tag scopes the close. A close carrying a tag unwinds the positions in that tag's group, oldest first. A close with no tag, which is the default and what `Strategy::emitClosePosition` sends, unwinds every open position on the symbol, oldest first. An untagged close used to be a silent no-op: the position stayed open, its realized PnL was lost, and subscribers were still told the position had changed.

An order that fills in parts builds one position. If that position has been closed before the next part arrives, the part opens a new position at its own price, in the group of the order's tag and the group last chosen with `assignToGroup()`.

## Set a position

```cpp
tracker.setPosition(symbol, Quantity::fromDouble(-2.0), price);
```

Puts a position in place of all that is held in the symbol: a signed quantity and its average entry price. For the position of an account whose fills were not all reported here. Works in all modes. It is no trade, so the realized PnL stays as it is.

## Snapshot

Atomic read of all position fields in a single lock acquisition:

```cpp
auto snap = tracker.snapshot(symbol);
snap.longQty;       // long side quantity
snap.shortQty;      // short side quantity
snap.longAvgEntry;  // long side average entry price
snap.shortAvgEntry; // short side average entry price
snap.realizedPnl;   // accumulated realized PnL
snap.netQty();      // longQty - shortQty
snap.unrealizedPnl(currentPrice);  // mark-to-market
```

## Net entry price

```cpp
std::optional<Price> getAverageEntryPrice(SymbolId symbol) const override;
lrvx::PositionSnapshot positionSnapshot(SymbolId symbol) const override;
```

The `IPositionManager` overrides the strategy context reads. Empty when the
symbol is flat. In PER_SIDE mode a book that is long and short at once has no
single entry price, so the two sides are blended by quantity the same way the
net position is.

`positionSnapshot()` returns the net position and that blended entry price of
one moment; it is what `Strategy::refreshPosition()` calls on every tick. The
first call after a fill takes the mutex and works them out, and the calls up to
the next fill read the finished pair without the mutex. In GROUPED mode, and for
symbol ids from 256 on, every call takes the mutex. Note the two snapshots are
different things:
`snapshot()` above is this tracker's own per-side breakdown, while
`lrvx::PositionSnapshot` is the interface's `{position, avgEntryPrice}` pair.

## Position Change Callback

```cpp
tracker.onPositionChange([](SymbolId sym, const auto& snap) {
    log("Position changed: {} net={}", sym, snap.netQty().toDouble());
});
```

Fires after a fill that moves the position, and after a `setPosition()` unless
the symbol was flat and stays flat. A fill that moves nothing, such as
a reduce-only order against no position, does not call it; subscribers used to be
told the position had changed and handed back the snapshot they already had.

## Exchange Integration

Receives fills via `IOrderExecutionListener`:

```cpp
// Subscribe to OrderExecutionBus
bus.subscribe(&tracker);

// For multiple trackers, use MultiExecutionListener
MultiExecutionListener multi{0};
multi.addListener(&netTracker);
multi.addListener(&perSideTracker);
bus.subscribe(&multi);
```

`onOrderFilled` is called once with the full order quantity for complete fills. `onOrderPartiallyFilled` is called for each partial fill. Do not call both for the same fill.

A fee that a spot venue takes in the coin itself comes with the event (`OrderEvent::baseFee`) and not with the order, so these two do not count it. Pass the whole event, `event.dispatchTo(tracker)`, or subscribe the tracker to the bus: the fee then comes off the position. Its entry price and the realized PnL do not count it. This works in the `NET` mode; `PER_SIDE` and `GROUPED` leave the fee out.

```cpp
tracker.setSizeSteps([](SymbolId) { return Quantity::fromDouble(0.01); });
```

Of 1 bought 0.999 is held, and with a step of 0.01 only 0.99 can be sold. With `setSizeSteps()` the 0.009 left after the sale count as 0. Without it they stay a position. If that sale was a part of an order, the next part sells them at their entry price, so an order filled in parts realizes what it would in one fill. There are two exceptions, where the two can differ by up to the fee times the move of the price:

- an order that closes the position or turns it over, and has a fee in the coin itself;
- with `AVERAGE`, an order that adds to a position and has a fee in the coin.

A `Runner` and a `LiveEngine` set the steps for the trackers of their strategies.

## Reconciliation

```cpp
PositionReconciler reconciler;
auto mismatches = tracker.reconcile(reconciler, exchangePositions);
```

Holds the lock for the entire operation (atomic across all symbols).

## Reset

```cpp
tracker.reset();  // Clear all positions and PnL
```

## Thread Safety

- All public methods are mutex-protected, except that `getPosition()`,
  `getAverageEntryPrice()` and `positionSnapshot()` read the pair worked out
  since the last fill, if there is one, without the mutex. They are safe to call
  from any thread, also while fills are being processed
- `onPositionChange()` takes no lock: set the callback before the first fill
- `lockedGroups()` returns a proxy that holds the lock:

```cpp
auto positions = tracker.lockedGroups()->getOpenPositions(symbol);
```

- `groups()` provides raw access without locking (caller must ensure safety)

## Cost Basis

Inherits FIFO/LIFO/AVERAGE from `PositionTracker`. All PnL computed in fixed-point arithmetic (no float conversion).

## See Also

- [PositionTracker](position_tracker.md) - Original net-only tracker
- [AggregatedPositionTracker](../cex/aggregated_position_tracker.md) - Lock-free multi-exchange aggregation

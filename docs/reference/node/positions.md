# Position tracking

---

## PositionTracker

Position tracking with first-in first-out, last-in first-out or average cost.

| Constant | Value | Description |
|----------|-------|-------------|
| `lrvx.POSITION_FIFO` | `0` | First-in first-out (default) |
| `lrvx.POSITION_LIFO` | `1` | Last-in first-out |
| `lrvx.POSITION_AVG_COST` | `2` | Average cost basis |

The value of `POSITION_AVG_COST` was `1` before, which selected last-in first-out: the realized PnL and entry price of partly closed positions change for code that uses it.

```javascript
const tracker = new lrvx.PositionTracker(lrvx.POSITION_FIFO);
const tracker = new lrvx.PositionTracker(lrvx.POSITION_LIFO);
const tracker = new lrvx.PositionTracker(lrvx.POSITION_AVG_COST);
```

Any other number throws a `RangeError`.

| Method | Returns | Description |
|--------|---------|-------------|
| `onFill(symbol, side, price, qty)` | `void` | Record a fill |
| `position(symbol)` | `number` | Current net position |
| `avgEntryPrice(symbol)` | `number` | Average entry price |
| `realizedPnl(symbol)` | `number` | Realized PnL for symbol |
| `totalRealizedPnl()` | `number` | Total realized PnL |

---

## PositionGroupTracker

Tracks individual named positions (open/partial-close/close).

```javascript
const tracker = new lrvx.PositionGroupTracker();
const posId = tracker.openPosition(orderId, symbol, 'buy', price, qty);
tracker.closePosition(posId, exitPrice);
```

| Method | Returns | Description |
|--------|---------|-------------|
| `openPosition(orderId, symbol, side, price, qty)` | `number` (position ID) | Open a position |
| `closePosition(positionId, exitPrice)` | `void` | Close a position fully |
| `partialClose(positionId, qty, exitPrice)` | `void` | Partial close |
| `netPosition(symbol)` | `number` | Net position for symbol |
| `realizedPnl(symbol)` | `number` | Realized PnL for symbol |
| `totalRealizedPnl()` | `number` | Total realized PnL |
| `openCount(symbol)` | `number` | Number of open positions |
| `prune()` | `void` | Free closed position memory |

---

## OrderTracker

Tracks submitted/filled/canceled orders.

```javascript
const tracker = new lrvx.OrderTracker();
tracker.onSubmitted(orderId, symbol, 'buy', price, qty);
tracker.onFilled(orderId, fillQty);
```

| Method / Property | Returns | Description |
|-------------------|---------|-------------|
| `onSubmitted(orderId, symbol, side, price, qty)` | `boolean` | Register a submitted order |
| `onFilled(orderId, fillQty)` | `boolean` | Record a fill |
| `onCanceled(orderId)` | `boolean` | Record a cancellation |
| `isActive(orderId)` | `boolean` | True if order is still active |
| `activeCount` | `number` | Number of active orders (property) |
| `totalCount` | `number` | Total orders seen (property) |
| `prune()` | `void` | Free completed order memory |

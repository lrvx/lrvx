# Strategy classes

lrvx has the same event-driven Strategy model in C++ and Python. Override callbacks (`on_trade`, `on_book_update`, `on_bar`), emit orders through the strategy's helper methods, and the C++ engine handles bus dispatch, fills, and bookkeeping.

## Architecture

```
C++ Strategy (lrvx::Strategy)
        |
  BridgeStrategy
        |
Python Strategy (lrvx.Strategy, pybind11)
```

A Python strategy runs behind the C++ `BridgeStrategy`, a subclass of `lrvx::Strategy`, so both languages get the same callbacks in the same order.

## A simple strategy

10/30 SMA crossover, long-only.

=== "Python"

    ```python
    import lrvx

    class SmaCrossover(lrvx.Strategy):
        def __init__(self, symbols, fast=10, slow=30):
            super().__init__(symbols)
            self.prices = []
            self.fast, self.slow = fast, slow

        def on_trade(self, ctx, trade):
            self.prices.append(trade.price)
            if len(self.prices) < self.slow:
                return
            f = sum(self.prices[-self.fast:]) / self.fast
            s = sum(self.prices[-self.slow:]) / self.slow
            if f > s and ctx.is_flat():
                self.market_buy(1.0)
            elif f < s and ctx.is_long():
                self.close_position()
    ```

=== "C++"

    ```cpp
    class SmaCrossover : public lrvx::Strategy {
      // ... see docs/how-to/backtest.md for the full C++ class
    };
    ```

## Overridable callbacks

| Python | C++ | When it fires |
|---|---|---|
| `on_trade(ctx, trade)` | `onSymbolTrade` | Tick-level trade event |
| `on_book_update(ctx)` | `onSymbolBook` | L2 book changed (bid/ask, mid) |
| `on_touch(ctx)` | `onSymbolTouch` | The touch changed: price or size on either side, or a side appeared or emptied |
| `on_bar(ctx, bar)` | `onSymbolBar` | Closed OHLC bar |
| `on_start()` / `on_stop()` | `start()` / `stop()` | Lifecycle hooks |
| `on_fill(ctx, event)` | `onSymbolFill` | Every fill on the strategy's own orders (`PARTIALLY_FILLED` / `FILLED`) |
| `on_order_update(ctx, event)` | `onSymbolOrderUpdate` | Every order-lifecycle status change — `NEW` / `ACCEPTED` / `CANCELED` / `REJECTED` / `REPLACED` / `TRIGGERED` / `TRAILING_UPDATED` and the rest. A fill is not one of them: it reaches `on_fill` only |
| `on_market_position_change(ctx, event)` | `onSymbolMarketPositionChange` | Resting limit order's categorical market position moved (`best` / `behind_best` / `mid_spread` / `level_empty` / `crossed`). Backtest only |
| `on_queue_position_change(ctx, event)` | `onSymbolQueuePositionChange` | Resting limit order's queue position moved with no other lifecycle transition; `event.queue_ahead` / `queue_total` carry the snapshot. Backtest only |

`on_touch` fires on a top-of-book frame that changed the touch, and on a
depth frame that moved it. On such a depth frame the strategy gets two
callbacks in a row, `on_book_update` and then `on_touch`, for the same frame:
count it in one of them, not both. A top that repeats the touch fires
nothing. [The touch and the book](../explanation/the-touch.md) has the full model.

## Order emission helpers

Python and C++ have the same set.

| Action | Python | C++ |
|---|---|---|
| Market buy | `market_buy(qty)` | `emitMarketBuy(sym, qty)` |
| Market sell | `market_sell(qty)` | `emitMarketSell(sym, qty)` |
| Limit buy | `limit_buy(price, qty, tif="gtc")` | `emitLimitBuy(sym, p, qty[, tif])` |
| Limit sell | `limit_sell(price, qty, tif="gtc")` | `emitLimitSell(sym, p, qty[, tif])` |
| Cancel | `cancel_order(id)` | `emitCancel(id)` |
| Cancel all | `cancel_all_orders()` | `emitCancelAll(sym)` |
| Modify / replace | `modify_order(id, new_price, new_qty)` | `emitModify(id, newPrice, newQty)` |
| Stop market | `stop_market(side, trigger, qty)` | `emitStopMarket(sym, side, trigger, qty)` |
| Stop limit | `stop_limit(side, trigger, limit_price, qty)` | `emitStopLimit(sym, side, trigger, limit, qty)` |
| Take profit market | `take_profit_market(side, trigger, qty)` | `emitTakeProfitMarket(sym, side, trigger, qty)` |
| Take profit limit | `take_profit_limit(side, trigger, limit_price, qty)` | `emitTakeProfitLimit(sym, side, trigger, limit, qty)` |
| Trailing stop | `trailing_stop(side, offset, qty)` | `emitTrailingStop(sym, side, offset, qty)` |
| Trailing stop (bps) | `trailing_stop_percent(side, callback_bps, qty)` | `emitTrailingStopPercent(sym, side, callbackBps, qty)` |
| Close position | `close_position()` | `emitClosePosition(sym)` |

In Python `symbol` defaults to the first registered symbol when omitted.

Two exits that look alike are not. `market_sell(qty)` is a plain sell of `qty`: it reduces a long by that much and goes short past it. `close_position()` sells exactly the open position as a reduce-only order, and submits nothing when flat.

In Python `tif` accepts `gtc` (default), `ioc`, `fok`, or `post_only`;
anything else raises `ValueError`.

## Context (`ctx`) properties

| Python | C++ | Description |
|---|---|---|
| `position` | `position` | Current position quantity (signed) |
| `symbol_id` | `symbolId` | Numeric symbol id |
| `last_trade_price` | `lastTradePrice` | Most recent trade price |
| `best_bid`, `best_ask` | `touchBid`, `touchAsk` | Top-of-book |
| `mid_price` | `touchMid()` | `(best_bid + best_ask) / 2` |
| `last_update_ns` | `lastUpdateNs` | Exchange timestamp of the last dispatched event: trade, depth frame or bar |
| `last_touch_ns` | `lastTouchNs` | Exchange timestamp of the frame that last wrote the touch. A `TOP_OF_BOOK` frame moves it and leaves `last_update_ns` alone, so it can be the fresher of the two |
| `unrealized_pnl` | `unrealizedPnl()` | Unrealized PnL on the current position at the mid of the touch, or at the last trade while a side of the book has no quote. `0` when flat. With no entry price, or no market price yet, it is `NaN` in Python and an empty optional in C++ |
| `is_long()` / `is_short()` / `is_flat()` | `isLong()` / `isShort()` / `isFlat()` | Position state |
| `book_spread()` | `bookSpread()` | Best ask minus best bid |

The best bid and ask follow the touch, which a venue's one-level top-of-book
frames move between depth updates; [Read the touch from a strategy](read-the-touch.md)
says how to tell such a move from a depth update.

Give every C++ strategy in a process its own `SubscriberId`. Nothing checks it,
and the id does double duty: the buses route on it, and it is also the
namespace for that strategy's order ids, which number from 1 within each
strategy. Duplicate ids mean duplicate order ids, which the executor and the
order tracker cannot tell apart. Python assigns them for you.

A strategy costs memory for the symbols it uses: about 8 KB each for the
context, most of it a 512-level book, on top of about 17 KB for the strategy
itself. A sweep can hold thousands of them.

`unrealized_pnl` is measured against the average entry price the attached
position manager reports. A manager that keeps no cost basis reports none, and
the field comes through as `NaN` instead of a number. It is also `NaN` until the
symbol has had a price: a quote on both sides, a trade or a bar. Test for it before
comparing against a threshold. The two shipped managers, `PositionTracker` and
`MultiModePositionTracker`, report an entry price whenever a position is open.

## Reference

- [Python Strategy](../reference/python/strategy.md)
- [C++ Strategy](../reference/api/strategy/strategy.md)

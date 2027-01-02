# Strategy API

Event-driven strategy classes for Python. Mirrors C++ `lrvx::Strategy`.

## Class: `lrvx.Symbol`

Returned by `SymbolRegistry.add_symbol` and `SymbolRegistry.find_symbols`. Works transparently as an `int` wherever a symbol ID is expected.

| Property | Type | Description |
|----------|------|-------------|
| `id` | `int` | Numeric symbol ID |
| `name` | `str` | Symbol name, e.g. `"BTCUSDT"` |
| `exchange` | `str` | Exchange name, e.g. `"binance"` |
| `tick_size` | `float` | Minimum price increment |
| `lot_size` | `float \| None` | Quantity increment, when declared |
| `instrument_type` | `str` | `spot`, `future`, `inverse`, or `option` |
| `underlying` | `str \| None` | Caller-supplied name of the underlying instrument |
| `strike` | `float \| None` | Option strike price |
| `expiry_ns` | `int \| None` | Expiry in Unix nanoseconds |
| `option_type` | `str \| None` | `call` or `put` for an option |

```python
int(btc)   # 1
print(btc) # Symbol(binance:BTCUSDT, id=1)
```

## Class: `lrvx.SymbolRegistry`

```python
registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
```

| Method | Returns | Description |
|--------|---------|-------------|
| `add_symbol(exchange, symbol, tick_size=None, lot_size=None, *, instrument_type="spot", underlying=None, strike=None, expiry_ns=None, option_type=None)` | `Symbol` | Register a symbol and return its `Symbol` object |
| `find_symbols(*, exchange=None, underlying=None, instrument_type=None, option_type=None, strike_min=None, strike_max=None, expiry_from_ns=None, expiry_to_ns=None)` | `list[Symbol]` | Find registered symbols matching all supplied filters |
| `symbol_count()` | `int` | Number of registered symbols |
| `tick_size(symbol)` | `float` | The price tick the entry holds now |
| `tick_size_declared(symbol)` | `bool` | Whether order prices on the symbol are checked against it |
| `lot_size(symbol)` | `float \| None` | The quantity step the entry holds now, `None` when it declares none |

`tick_size` is the venue's price increment, and a backtest rejects orders priced off it. Left out, the symbol's book uses 0.01 and order prices are not checked; `Symbol.tick_size` then reads 0.01. A `tick_size` that is not a finite number above zero, or that rounds to zero as a `Price` (below 0.000000005), raises `ValueError`, and the symbol is not registered.

The three getters take a `Symbol` or its id and read the current registry entry. They reflect a tick or lot a connector applies later. `tick_size(symbol)` is 0.01 with `tick_size_declared(symbol)` `False` for a symbol registered without a tick. An unregistered id raises `ValueError`.

A `Symbol` equals another `Symbol` with the same id and an integer with the value of its id, so `trade.symbol == btc` works, and a dictionary with ids as keys can be read with a `Symbol` and the other way round. It does not equal a name: two exchanges can have the same one. Compared with a numpy array of ids it gives an array of booleans.

`lot_size` is the venue's quantity step, and a backtest rejects an order whose quantity is not a whole number of it (`reject_reason` `"quantity_off_lot"`). Left out, quantities are not checked and `Symbol.lot_size` is `None`. The same values are refused for a `lot_size`.

Options require `strike`, `expiry_ns`, and `option_type`. Supplying `strike`
or `option_type` for another instrument raises `ValueError`. A future, such
as a perpetual, can leave out `expiry_ns`. Unknown instrument and option
types raise `ValueError` with the allowed names.
Strikes and search strike bounds outside the fixed-point `Price` range raise
`ValueError`.

```python
registry.add_symbol(
    "deribit", "BTC-27MAR26-100000-C", tick_size=5.0,
    instrument_type="option", underlying="BTC", strike=100_000.0,
    expiry_ns=1_774_598_400_000_000_000, option_type="call",
)
calls = registry.find_symbols(
    underlying="BTC", option_type="call", strike_min=90_000.0,
    strike_max=110_000.0, expiry_to_ns=1_775_000_000_000_000_000,
)
```

Search uses exact string matches and inclusive bounds. An entry must have a
value to match a filter on that field. With no filters, the search returns
every symbol. Results sort by expiry, strike, option type (calls before
puts), then id. Missing values sort first.

## Class: `lrvx.Strategy`

### Constructor

```python
Strategy(symbols: list[Symbol | int])
```

`symbols` — list of `Symbol` objects or raw integer IDs to subscribe to.

### Overridable Callbacks

A handler is a method of your subclass or a Python function assigned to an
object of it (`strategy.on_trade = f`, called without `self`). A runner looks
for each handler at the first event of that kind after the strategy is
attached, so `on_start` may still assign it. When there is none, the runner delivers no
events of that kind until the strategy is attached again: by `set_strategy`,
`add_strategy` or `replace_strategy`, or to another runner. A handler assigned
between two runs of one `BacktestRunner` needs `set_strategy` before the second
run.

#### `on_trade(ctx: SymbolContext, trade: TradeData)`

Called on each trade event for subscribed symbols.

```python
def on_trade(self, ctx, trade):
    if ctx.is_flat():
        self.market_buy(0.01)
```

#### `on_book_update(ctx: SymbolContext)`

Called on each order book update.

#### `on_touch(ctx: SymbolContext)`

Called when the touch changes: price or size on either side, or a side
appearing or emptying. Fires on a top-of-book frame, and right after
`on_book_update` on a depth frame that moved the touch. `ctx.best_bid` /
`ctx.best_ask` are the new touch. A top that repeats the touch fires nothing.

#### `on_bar(ctx: SymbolContext, bar: BarData)`

Called on each closed OHLC bar. `bar` exposes `open`, `high`, `low`, `close`,
`volume`, `buy_volume` (notional: price times quantity, in the quote currency),
`start_time_ns`, `end_time_ns`, `bar_type`, `bar_type_param`, `close_reason`.
Use `BacktestRunner.run_bars(...)` to replay historical bars or
`Runner.on_bar(...)` to push live bars.

`bar_type_param` is the interval in nanoseconds for time bars and the count for
tick bars. For volume, Renko and range bars it is the threshold as a raw
fixed-point value in units of 1e-8: a range of 0.5 is `50_000_000` and a volume
threshold of 300 is `30_000_000_000`, so code that compared it with `300`
needs `300 * 100_000_000`.

```python
def on_bar(self, ctx, bar):
    # detect breakout on bar close
    prev_high = getattr(self, "prev_high", bar.high)
    if bar.close > prev_high and ctx.is_flat():
        self.market_buy(0.01)
    self.prev_high = max(prev_high, bar.high)
```

#### `on_fill(ctx: SymbolContext, event: OrderEventData)`

Called on every fill this strategy's own orders produce (status
`PARTIALLY_FILLED` or `FILLED`).

`ctx.position` in `on_fill` and `on_order_update` already counts the fill
being delivered: the runner's position tracker takes a fill before the
strategy hears of it, so `ctx.position` and `position()` agree there, in a
backtest and in paper mode. After a buy of 1 from flat, `ctx.position` in
that fill's `on_fill` is 1.

#### `on_order_update(ctx: SymbolContext, event: OrderEventData)`

Called on every order-lifecycle status change: `NEW`, `ACCEPTED`, `CANCELED`,
`REJECTED`, `REPLACED`, `TRIGGERED`, `TRAILING_UPDATED` and the rest. A fill
does not fire here: a `PARTIALLY_FILLED` or `FILLED` event reaches `on_fill`
and only `on_fill`, in a backtest and in paper mode alike. A strategy that
tracks an order to its end needs both callbacks.

#### `on_queue_position_change(ctx: SymbolContext, event: OrderEventData)`

Called when a resting limit order's queue position moved with no other
lifecycle transition. `event.queue_ahead` and `event.queue_total` carry the
snapshot. Backtest only.

#### `on_market_position_change(ctx: SymbolContext, event: OrderEventData)`

Called when a resting limit order's categorical market position transitioned.
Backtest only.

#### `on_start()` / `on_stop()`

Lifecycle callbacks. `on_stop` is the last callback of a run. In a threaded `Runner` market data
published while `start()` runs may arrive before `on_start`.

An executor attached to the runner starts before the strategies and stops after them, so an order
placed in `on_start` and a cancel sent from `on_stop` find it running.

### Order Emission — Shorthand

These methods use the first registered symbol when `symbol` is omitted. `symbol` is a name (`"BTCUSDT"`), an exchange and a name (`"bybit:BTCUSDT"`), a `Symbol` or its id. A name that two of the strategy's symbols share raises [`E_SYM_002`](../../errors/E_SYM_002.md), an unknown one [`E_SYM_001`](../../errors/E_SYM_001.md).

| Method | Description |
|--------|-------------|
| `market_buy(qty, symbol=None)` | Market buy |
| `market_sell(qty, symbol=None)` | Market sell |
| `limit_buy(price, qty, symbol=None, tif='gtc')` | Limit buy |
| `limit_sell(price, qty, symbol=None, tif='gtc')` | Limit sell |
| `stop_market(side, trigger, qty, symbol=None)` | Stop market |
| `stop_limit(side, trigger, limit_price, qty, symbol=None)` | Stop limit |
| `take_profit_market(side, trigger, qty, symbol=None)` | Take profit market |
| `take_profit_limit(side, trigger, limit_price, qty, symbol=None)` | Take profit limit |
| `trailing_stop(side, offset, qty, symbol=None)` | Trailing stop, fixed offset |
| `trailing_stop_percent(side, callback_bps, qty, symbol=None)` | Trailing stop, bps callback |
| `close_position(symbol=None)` | Close position (reduce-only) |
| `cancel_order(order_id)` | Cancel an order |
| `cancel_all_orders(symbol=None)` | Cancel every order for a symbol |
| `modify_order(order_id, new_price, new_qty)` | Modify a resting order, or a stop / take-profit / trailing order still waiting on its trigger. It keeps its id, symbol, side and type; `new_qty` is the quantity left to work. `new_price` is the trigger of a stop-market, take-profit-market or trailing-stop order and the limit price of every other type. A refused modify (off-tick price, an order already filled or cancelled) arrives in `on_order_update` as `REPLACE_REJECTED` with `reject_reason` set |

`tif` accepts `"gtc"`, `"ioc"`, `"fok"` and `"post_only"`. Any other value raises `ValueError` naming it, and nothing is emitted; it used to place a GTC order, `"gtd"` included (these methods take no expiry time, so a good-till-date order cannot be expressed through them). The `side` of the stop, take-profit and trailing methods is `"buy"` or `"sell"`; anything else raises `ValueError` where it used to mean sell. Both are checked before anything else: a strategy that is not attached to a runner returns 0 from an emit, and it used to return that 0 for an unknown `side` or `tif` too, without looking at it.

In a backtest, `price`, `trigger`, `limit_price`, `offset` and `modify_order`'s `new_price` must be whole numbers of the symbol's tick when the symbol was registered with one. An order off the tick is rejected: `on_order_update` receives `status == "REJECTED"` and `reject_reason` `"price_off_tick"`, `"trigger_off_tick"` or `"trailing_offset_off_tick"` (a modify gets `"REPLACE_REJECTED"`). Round a computed price before sending it, for example `round(price / tick) * tick`. See [SimulatedExecutor](../api/backtest/simulated_executor.md#order-prices-and-the-tick).

Quantities are checked the same way when the symbol was registered with a quantity step, `registry.add_symbol(exchange, name, tick_size=..., lot_size=...)`: an order whose `qty`, or a `modify_order` whose `new_qty`, is not a whole number of `lot_size` gets `"REJECTED"` (`"REPLACE_REJECTED"` for the modify) with `reject_reason` `"quantity_off_lot"`. Without `lot_size` quantities are not checked. The returned symbol carries it as `symbol.lot_size` (`None` when not given). See [SimulatedExecutor](../api/backtest/simulated_executor.md#order-quantities-and-the-lot).

### Order Emission — Explicit (emit_* variants)

| Method | Returns | Description |
|--------|---------|-------------|
| `emit_market_buy(symbol, quantity)` | `int` | Market buy, returns order ID |
| `emit_market_sell(symbol, quantity)` | `int` | Market sell |
| `emit_limit_buy(symbol, price, quantity)` | `int` | Limit buy |
| `emit_limit_sell(symbol, price, quantity)` | `int` | Limit sell |
| `emit_limit_buy_tif(symbol, price, quantity, tif='gtc')` | `int` | Limit buy with an explicit time in force |
| `emit_limit_sell_tif(symbol, price, quantity, tif='gtc')` | `int` | Limit sell with an explicit time in force |
| `emit_cancel(order_id)` | `None` | Cancel order |
| `emit_cancel_all(symbol)` | `None` | Cancel all orders for symbol |
| `emit_modify(order_id, new_price, new_quantity)` | `None` | Change a live order; `new_quantity` is what is left to fill |
| `emit_stop_market(symbol, side, trigger, quantity)` | `int` | Stop market order |
| `emit_stop_limit(symbol, side, trigger, limit_price, quantity)` | `int` | Stop limit order |
| `emit_take_profit_market(symbol, side, trigger, quantity)` | `int` | Take profit market |
| `emit_take_profit_limit(symbol, side, trigger, limit_price, quantity)` | `int` | Take profit limit |
| `emit_trailing_stop(symbol, side, offset, quantity)` | `int` | Trailing stop, fixed offset |
| `emit_trailing_stop_percent(symbol, side, callback_bps, quantity)` | `int` | Trailing stop, bps callback |
| `emit_provide_liquidity(pool, price_lower, price_upper, liquidity)` | `int` | Provide AMM liquidity in a price range |
| `emit_withdraw_liquidity(pool, liquidity)` | `int` | Withdraw AMM liquidity |
| `emit_close_position(symbol)` | `int` | Close position (reduce-only) |

`emit_market_buy` and the rest take a numeric symbol ID; `side` is `"buy"` or `"sell"`.

### Context Queries

`symbol` defaults to the first registered symbol when omitted, and is given as for the shorthand emits: a name, `"exchange:name"`, a `Symbol` or an id.

| Method / Property | Returns | Description |
|-------------------|---------|-------------|
| `position(symbol=None)` | `float` | Current position quantity |
| `pos(symbol=None)` | `float` | Alias of `position` |
| `ctx(symbol=None)` | `SymbolContext` | Per-symbol context snapshot |
| `last_price(symbol=None)` | `float` | Last trade price |
| `best_bid(symbol=None)` | `float \| None` | Best bid; `None` when the bid side has no level. A book may be quoted at exactly zero, so `0.0` is a price, never "no quote" |
| `best_ask(symbol=None)` | `float \| None` | Best ask; `None` when the ask side has no level |
| `mid_price(symbol=None)` | `float \| None` | Mid price; `None` unless both sides have a level |
| `get_order_status(order_id)` | `int` | [Status code](#order-status-codes) of an order this strategy sent, -1 if not found |
| `order_status(order_id)` | `int` | Alias of `get_order_status` |
| `symbols` | `list[int]` | Subscribed symbol IDs (property) |
| `symbol_names` | `list[str]` | Subscribed symbol names (property) |
| `primary_symbol_name` | `str` | Name of the first subscribed symbol (property) |

A strategy can be read after its runner is gone, or after the runner took
another strategy: the position, the contexts, the closed bars and the status of
its orders stay as the run left them. An order it sends then goes nowhere, and
the emit returns 0.

#### Order status codes

`get_order_status` answers from the order events the strategy has received: those of the simulator
in a backtest, those given to `on_order_event` on a `Runner`. A callback already sees the status its
own event has set. -1 means that no event of the order has arrived yet, or that 1024 other orders
have ended after it; an order that is still working is never forgotten.

| Code | Status | Code | Status |
|------|--------|------|--------|
| 0 | `NEW` | 8 | `REJECTED` |
| 1 | `SUBMITTED` | 9 | `REPLACED` |
| 2 | `ACCEPTED` | 10 | `PENDING_TRIGGER` |
| 3 | `PARTIALLY_FILLED` | 11 | `TRIGGERED` |
| 4 | `FILLED` | 18 | `REJECTED_RATE_LIMIT` |
| 5 | `PENDING_CANCEL` | 19 | `PENDING_ONCHAIN` |
| 6 | `CANCELED` | 20 | `REVERTED` |
| 7 | `EXPIRED` | 21 | `REPLACED_GAS` |

Codes 12 to 17 are news about an order (its trailing stop, its place in the queue, a replace on its
way) and leave the status as it was. So does `modify_order`: the order keeps its id, and a partly
filled one stays 3. `REPLACED` is seen only for an order whose replacement got an id of its own. A
fill reported after its order has ended leaves the status, and `SUBMITTED` or `ACCEPTED` reported
after a fill leaves 3.

A venue that refuses to cancel an order reports it as `REJECTED` with a reason that starts with
`cancel rejected: `. The order is still working, so its status stays what it was before the cancel.

An order refused with the reason `duplicate_order_id` came under the id of one that is still working,
and that one keeps its status.

18 does not say which request went over the limit. For an order already known it was a cancel or a
modify, and the status stays. When it is the first news of an order, 18 is shown until the venue
reports that order again: the refused request was then a cancel, and the order is working. A cancel
on its way (5) or refused is not such a report and leaves 18 in place. An order that was modified
before it was sent has no news of the venue yet, so 18 is shown for it in the same way.

An order modified to an id it had before works under that id again. An order sent under the id of one
that has ended is not told from it: the status stays that of the first. Events with the id 0, which
is what the fills of somebody else's orders carry, are not recorded.

A cancel sent before the order got a new id goes on to the new one: that order shows 5, and if the
venue refuses the cancel, the status it would have had without it. A cancel of an order that a
replace on its way is still to bring does not make the order known: `order_status()` stays -1 until
the order has that id, and is 5 from then on.

### Closed-bar history

| Method | Returns | Description |
|--------|---------|-------------|
| `last_closed_bar(symbol_id, bar_type=0, param=0)` | `dict \| None` | Last closed bar for `(symbol, bar_type, param)`, or `None` if that timeframe has emitted nothing yet |
| `last_n_closed_bars(symbol_id, bar_type, param, n)` | `list` | Up to `n` most recent closed bars for that timeframe, oldest first |
| `bar_ring_capacity()` | `int` | Current per-timeframe ring size |
| `set_bar_ring_capacity(n)` | `None` | Resize the per-timeframe ring |

`bar_type`: 0=Time, 1=Tick, 2=Volume, 3=Renko, 4=Range, 5=HeikinAshi,
6=BpsRange. `param` is the time-bar interval in nanoseconds, the tick count,
or for volume, Renko and range bars the threshold as a raw fixed-point value
(`threshold * 10**8`), the same as the bar's `bar_type_param`. A volume
threshold is notional: price times quantity, in the quote currency.

## Class: `lrvx.SymbolContext`

| Property | Type | Description |
|----------|------|-------------|
| `symbol_id` | `int` | Symbol identifier |
| `symbol` | `str` | Symbol name |
| `position` | `float` | Current position |
| `last_trade_price` | `float` | Last trade price |
| `best_bid` | `float \| None` | Best bid price; `None` when the bid side has no level (`0.0` is a price) |
| `best_ask` | `float \| None` | Best ask price; `None` when the ask side has no level |
| `mid_price` | `float \| None` | Mid price; `None` unless both sides have a level |
| `unrealized_pnl` | `float` | Unrealized P&L at the mid price, or at the last trade while a side has no quote. `0.0` when flat, `NaN` with no price to measure with (see below) |
| `last_update_ns` | `int` | Exchange timestamp (ns) of the last dispatched event: trade, depth frame or bar |
| `last_touch_ns` | `int` | Exchange timestamp (ns) of the frame that last wrote the touch. A `TOP_OF_BOOK` frame moves it without firing `on_book_update`, so it can be fresher than `last_update_ns` |
| `entry_price` | `float \| None` | Quantity-weighted average entry of the open position: an add moves it, a partial close leaves it, a fill that flips the position sets it to that fill's price. `None` when flat. Fees do not move it |
| `bars_in_position` | `int` | Bar callbacks received while holding the current position, the bar on which it is first seen counting as 1. `0` when flat, `1` again on the first bar after a flip, `0` throughout a replay without bars |
| `book_spread()` | `float \| None` | Bid-ask spread; `None` unless both sides have a level |
| `is_long()` | `bool` | True if long |
| `is_short()` | `bool` | True if short |
| `is_flat()` | `bool` | True if no position |

`unrealized_pnl` needs an average entry price, which comes from the position
manager attached to the strategy. A manager that keeps no cost basis reports
none, and the field is `NaN` rather than a number. Check it with
`math.isnan()` before comparing against a threshold; the two shipped managers,
`PositionTracker` and `MultiModePositionTracker`, always report one while a
position is open. It is also `NaN` until the symbol has had a price: a quote on
both sides, a trade or a bar.

`entry_price` and `bars_in_position` are what a bar strategy needs to exit at
a percentage from its entry or after N bars, with no bookkeeping of its own.
Buying 1 at 120 and 1 at 140 gives an `entry_price` of 130; selling 1 leaves
130; selling 3 more flips the position to short 2 at the fill price. On the
fill bar `bars_in_position` is 1.

## Strategy helpers

Exit rules (module `lrvx.exits`, pure Python with the arithmetic of
`lrvx/strategy/exits.h`): `AtrStop`, `ChandelierExit`, `BreakEvenTrail`,
`PercentStop(pct)`, `TakeProfit(pct)`, `TimeStop(max_bars)`. Each has
`arm(...)`, `update(...) -> bool`, `armed`, `disarm()`; the level is `stop` (the
take-profit's is `target`). The side is `"long"` or `"short"`. A hit does not
disarm. `PercentStop` and `TakeProfit` take `arm(side, entry_price)` and
`update(high, low)` and report whether that bar reached the level;
`TimeStop` takes `arm()` and `update()` and is true from the `max_bars`-th
update on. A `pct` that is not above 0, or fewer than one bar, raises
`ValueError`. The levels are on the [exit rules page](../api/strategy/exits.md).

`lrvx.History(capacity)` keeps the last `capacity` values of a series, newest
first: `h[0]` (or `h.get(0)`) is the value pushed last. It has `push(value)`,
`len(h)`, `capacity` and `full`; an index outside `0 .. len(h) - 1` raises
`IndexError`, a capacity below 1 `ValueError`.

`lrvx.crossed_above(a_prev, a, b_prev, b)` is true when `a` was at or below `b`
and is now strictly above it; `lrvx.crossed_below` is the mirror. Pass a fixed
level as both `b_prev` and `b`. `None` or NaN anywhere is no cross.

```python
import lrvx
from lrvx.exits import PercentStop, TimeStop


class Breakout(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.highs = lrvx.Highest(20)
        self.closes = lrvx.History(2)
        self.stop = PercentStop(2.0)
        self.timeout = TimeStop(30)

    def on_bar(self, ctx, bar):
        level = self.highs.value
        self.highs.update(bar.high)
        self.closes.push(bar.close)
        if ctx.is_flat():
            if level is not None and len(self.closes) == 2 and lrvx.crossed_above(
                    self.closes[1], self.closes[0], level, level):
                self.market_buy(1.0)
            return
        if ctx.bars_in_position == 1:
            self.stop.arm("long", ctx.entry_price)
            self.timeout.arm()
        if self.stop.update(bar.high, bar.low) | self.timeout.update():
            self.close_position()
            self.stop.disarm()
            self.timeout.disarm()
```

## Class: `lrvx.TradeData`

| Property | Type | Description |
|----------|------|-------------|
| `symbol` | `int` | Symbol ID |
| `symbol_name` | `str` | Not filled: always an empty string. Tell symbols apart by `symbol` |
| `price` | `float` | Trade price |
| `quantity` | `float` | Trade quantity |
| `is_buy` | `bool` | Buy-side aggressor |
| `side` | `str` | `"buy"` or `"sell"` |
| `timestamp_ns` | `int` | Local timestamp (nanoseconds) |
| `exchange_ts_ns` | `int` | Exchange timestamp (nanoseconds) |

## Class: `lrvx.Runner`

Feeds market data into strategies and routes emitted signals to a callback.

```python
runner = lrvx.Runner(registry, on_signal)                  # synchronous
runner = lrvx.Runner(registry, on_signal, threaded=True)   # Disruptor background thread

runner.add_strategy(strategy)
runner.start()
runner.on_trade(symbol, price, qty, is_buy, ts_ns)
runner.on_book_snapshot(symbol, bid_prices, bid_qtys, ask_prices, ask_qtys, ts_ns)
runner.on_bar(symbol, open, high, low, close, volume, ...)
runner.stop()
```

| Method | Description |
|--------|-------------|
| `add_strategy(strategy)` | Register a strategy instance. The runner gives each strategy its own subscriber id, 1, 2, ... in the order added, and order ids are `(id << 32) + n`, so two strategies on one runner never issue the same order id. Raises `LrvxError` when the engine refuses the strategy, and between `start()` and `stop()`: add strategies before the runner starts |
| `replace_strategy(index, strategy)` | Swap the strategy at `index` while the runner goes on: `on_stop` of the old one, then `on_start` of the new one. Subscriptions, orders and positions stay, so both need the same symbols (`LrvxError` `E_VAL_002` otherwise). Market data that comes in between is kept and handed to the new strategy after its `on_start`. Before `start()` and after `stop()` only the object changes and no callback is called: the next `start()` calls `on_start`. See [Hot-reload a strategy](../../how-to/strategy-hot-reload.md) |
| `start()` | Start the runner. Does nothing while it runs. Raises `LrvxError` (`E_VAL_002`) from the moment `stop()` is called until it has returned, also in `on_stop` |
| `stop()` | Stop the runner: wait for the callbacks in progress, then call `on_stop`, each strategy's last callback unless another thread goes on reporting order events. A callback must not wait for `on_stop`. A threaded runner may drop the market data still queued: stop the feed and call `drain()` first to have it delivered. Does nothing when the runner does not run. Returns at once while `start()` or another `stop()` is in progress; that `start()` stops the runner before it returns |
| `on_trade(symbol, price, qty, is_buy, ts_ns=0)` | Inject a trade event |
| `on_book_snapshot(symbol, bid_prices, bid_qtys, ask_prices, ask_qtys, ts_ns=0)` | Inject an order book snapshot |
| `on_book_top(symbol, bid, ask, ts_ns=0)` | Inject a touch-only frame: moves the strategy's touch without a book callback. `bid` / `ask` are `(price, qty)` tuples; `None` means that side of the book is empty |
| `on_bar(symbol, open, high, low, close, volume=0, buy_volume=0, start_time_ns=0, end_time_ns=0, bar_type=0, bar_type_param=0, close_reason=0)` | Inject a closed OHLC bar (`volume` and `buy_volume` are notional: price times quantity, in the quote currency) |

`symbol` is a `Symbol`, its id, a name (`"BTCUSDT"`) or an exchange and a name (`"bybit:BTCUSDT"`). A name is looked up in the registry on every call, so a feed that brings many events is faster with the `Symbol` or the id. A name two symbols of the registry share raises [`E_SYM_002`](../../errors/E_SYM_002.md), an unknown one [`E_SYM_001`](../../errors/E_SYM_001.md).

### Hook setters

| Method | Description |
|--------|-------------|
| `set_pnl_tracker(tracker)` | Attach a `PnLTracker` |
| `set_storage_sink(sink)` | Attach a `StorageSink` |
| `set_risk_manager(rm)` | Attach a `RiskManager` |
| `set_kill_switch(ks)` | Attach a `KillSwitch` |
| `set_order_validator(ov)` | Attach an `OrderValidator` |
| `set_market_data_recorder(recorder)` | Attach a `MarketDataRecorderHook` or `BinaryLogRecorderHook` |
| `set_executor(executor)` | Replace the executor. `TypeError` when it does not define `submit(order)`. A call it does not define is refused, see `[unsupported_by_executor]` [below](#reading-why-a-signal-went-nowhere) |
| `order_closed(order_id)` | Tell the runner an order is finished (filled, cancelled by the venue, rejected, expired) |
| `on_order_event(order_id, symbol, side, status, ...)` | Report a venue's order update or fill to the strategy that issued the order |
| `seed_position(strategy, symbol, position, avg_entry_price=0.0)` | Set what a strategy holds before any fill is reported |
| `correct_position(strategy, symbol, position, avg_entry_price=0.0)` | Replace what a strategy holds with the position of the account |
| `drain()` | Wait until the strategies have been handed everything published so far, the market data kept during a `replace_strategy` included |
| `replay_tape(path, simulator, *, tape_symbol_id=None, symbol=None, lock=None, after_event=None, on_start=None)` | Replay a `.lrvx` tape into the runner's strategies with a `SimulatedExecutor` standing in for the venue, through the loop `BacktestRunner.run_tape` uses: every trade and book event, in time order, reaches the simulator before the strategies. `on_start()` is called once the simulator has been reset and before its first event; `after_event()` after each event. On a threaded runner the replay waits after each event until the strategies have been handed it, so it fills where a synchronous replay does. The strategies' orders reach the simulator through the runner's executor (`set_executor`), an `lrvx.Executor` of yours that passes them on. Returns a dict of counts |
| `on_order_event(order_id, symbol, side, status, order_type='limit', fill_qty=0.0, fill_price=0.0, ts_ns=0, reject_reason='', is_maker=False, base_fee=0.0)` | Report one order event a venue sent. `PARTIALLY_FILLED` / `FILLED` reach the strategy's `on_fill(ctx, event)` and only `on_fill`; every other status reaches `on_order_update(ctx, event)` |

An executor or a recorder attached while the runner is started gets its `on_start` at once, and the one it replaces its `on_stop`. Attaching the one that is there already changes nothing.

While an executor or a pre-trade gate is attached the runner keeps every order that can rest and passed the gates, by id: a strategy's `modify_order` is judged against that order, and reaches `Executor.replace` as it with its price and quantity changed. Call `order_closed(order_id)` from wherever the host learns an order has reached a terminal state (filled, cancelled by the venue, rejected, expired); the entry is dropped, and an id the runner does not hold is ignored. A fill reported with `on_order_event` is counted on the entry and does not drop it, not even the last one, so a host that never calls `order_closed` lets the record grow. That goes for a host that has gates and routes its orders from `on_signal`, without an executor, as well. A `cancel_order` from the strategy drops the entry by itself, and market, IOC and FOK orders are never kept. Attaching, detaching or swapping an executor empties the record; so do, without an executor, attaching the first gate and detaching the last one.

The two legs of an OCO leave the record together: a cancel of either leg, or `order_closed` with either leg's id, drops both, because the venue cancels the other leg when one fills or is cancelled. Without an executor only the first leg is on record, under the id the emit returned: the host gives the second one its id.

The `Order` an `Executor` is handed carries a trailing stop's fixed distance in `trailing_offset` and the callback rate of a `trailing_stop_percent` in `trailing_bps` (basis points); exactly one of the two is above 0 for a trailing stop. `trailing_bps` used to be missing, so a percent trailing stop reached an executor with nothing to trail by.

`CcxtBroker` calls `order_closed` for every terminal status (`closed`, `canceled`, `expired`, `rejected`) its orders stream reports, and for an order the exchange already reports finished in the answer to its placement. It drops the order from its own maps at the same moment, so they hold open orders only; they used to hold every order ever placed. A `cancel_order` or `modify_order` the strategy still sends for such an order is not sent to the exchange and is reported through `on_error` as `ValueError("CANCEL: no ccxt order id tracked ...")` / `"MODIFY: ..."`.

A `cancel_order` sent before the exchange has answered the order's placement is not lost: `CcxtBroker` remembers it and sends it as soon as the answer brings the exchange's order id. `cancel_all` does the same for every order of the symbol still waiting for that answer. If the order comes back already filled (in the answer, or on the orders stream before the answer), or the exchange refuses the placement, the remembered cancel is dropped. If the answer names no order, or the placement fails any other way (a timeout, a dropped connection), the order may be on the book with nothing to cancel it by: the cancel is reported through `on_error` as `ValueError("CANCEL: no ccxt order id tracked ...")`, as is a cancel for an order id the broker has never seen.

`on_order_event` is how a live order's updates reach a strategy through the callbacks a backtest
uses. The runner keeps a position tracker for each strategy and shows it the event first, so
`ctx.position` and `self.position()` inside `on_fill` count the fill; before this a live runner's
strategies always read a position of 0. Positions are per strategy, as in a backtest: a strategy
reads the net of the fills reported for its own orders, not the account's and not another
strategy's on the same runner. `side` is `'buy'` or `'sell'`, `status` and `order_type` are
the names `OrderEventData` carries, and `fill_qty` / `fill_price` are this fill's own, not the
order's running totals. The strategy that issued the order receives the event (an order id is the
strategy's id shifted left 32 bits, plus a counter), and the second leg of an OCO goes to the
strategy of its first leg. An id no attached strategy issued goes to every strategy subscribed to the symbol
and counts in no position.

A spot exchange may take its fee out of the coins bought: of 1 BTC bought the account gets 0.999.
Pass that fee of the fill as `base_fee=0.001`, and the position changes by 0.999 while `on_fill` still
says that 1 BTC was traded. A rebate in the coin is negative. The entry price and the realized PnL do
not count the fee. Leave it out when the fee is paid in another currency; with a status that is not a
fill it is a `ValueError`. `CcxtBroker` passes it by itself.

What is left after a sale and is less than the symbol's `lot_size` counts as 0: it cannot be sold. A
fee that becomes known after its fill is reported alone, as `PARTIALLY_FILLED` with `fill_qty=0`; it
changes the position and does not call `on_fill`.

`seed_position(strategy, symbol, position, avg_entry_price=0.0)` sets what a strategy holds before
any fill is reported: after a restart the account may not be flat, and no `on_order_event` will tell
of that position. `position` is signed, negative for a short. The strategy reads it from
`self.position()` and `ctx.position`, and its entry price from `self.entry_price()`, and the fills
reported afterwards add to it. A position is seeded once: `ValueError` for a strategy that already
holds one in the symbol and for one that is not attached to this runner. `CcxtBroker` seeds the
position it finds at start.

`correct_position(strategy, symbol, position, avg_entry_price=0.0)` is for later: fills of a running
strategy were not reported, because the connection was down for example, and the account has another
position than `self.position()` says. It replaces the position, leaves the realized PnL as it is and
runs no callback. Without an `avg_entry_price` a position of the same side keeps the entry it had.

Which thread runs the callbacks depends on the runner:

| | `Runner(..., threaded=False)` | `Runner(..., threaded=True)` |
|---|---|---|
| Thread | the calling thread, inside `on_order_event` | the strategy's order-event consumer thread; `on_order_event` queues the event and returns |
| Order among order events | as reported | as reported |
| Order against market data | as called | after every trade, book and bar published before the report has been handed to that strategy; market data published after the report may arrive on either side of it |
| Not started, or stopped | the calling thread | the calling thread; an order event queued before `stop()` is delivered before `stop()` returns |

`runner.drain()` returns once every strategy has been handed everything published so far and
whatever those callbacks published in turn; it is the barrier for a feeder that needs a threaded
strategy to have finished with one event before it sends the next, and what to call before
`stop()` when the last events matter. Stop the feed first: while it publishes faster than the
callbacks run, there is always something left to wait for. Never call it from a strategy callback.

More than one thread may feed a runner. The events of one symbol are handled one at a time, in
the order they get to the runner; the order between two feeding threads is theirs to keep.

An unknown side, status or order type raises `ValueError`. `CcxtBroker` calls it for
every order the exchange reports: see [Order updates and fills](../../how-to/ccxt-adapter.md#order-updates-and-fills).

A `modify_order` that names an id the runner does not hold (never seen, not an order that rests, cancelled, or reported closed) gives the gates nothing to judge, so they are not asked:

- with an executor attached, `on_signal` sees the request, the executor is sent nothing, and `lrvx.last_error()` reads `modify: order <id> is not on record with this executor ... [unknown_order]`;
- without an executor and with a gate attached, nobody sees it, and `lrvx.last_error()` reads `modify: order <id> is not on record with this runner ... [unknown_order]`;
- with neither, the runner keeps no record and `on_signal` sees every modify.

#### What a gate sees of a modify

`modify_order` can make a resting order larger or move it through the market, so it is put to the gates like a new order. It passes unasked only when it surely adds no risk: the price the order works at stays, and the new quantity is not above what is left of the order. What is left is the quantity of the order minus its fills. An order of 10 with 4 filled has 6 left: a modify to 8 at the same price is asked about, one to 6 is not. After a modify that went through, its quantity is what is left.

The gate sees the order as it would become, in the form of a new order: `order_id`, `symbol`, `side` and `order_type` of the order (a limit is `"limit"`, not `"modify"`), the new quantity in `quantity`, and the new price where the order works, which is `trigger_price` for a stop-market, take-profit-market or trailing order and `price` for every other. `new_price` and `new_quantity` are 0. Nothing in the signal says that it is a modify; the `order_id` does, because the gate has been shown it before. A gate that adds up what it let through keeps it by `order_id` and replaces the entry instead of adding to it:

```python
class MaxWorking(lrvx.RiskManager):
    def __init__(self, limit):
        super().__init__()
        self.limit = limit
        self.working = {}

    def allow(self, signal):
        others = sum(qty for oid, qty in self.working.items() if oid != signal.order_id)
        if others + signal.quantity > self.limit:
            return False
        self.working[signal.order_id] = signal.quantity
        return True
```

A refused modify changes nothing: the order works on with its price and quantity, and the next modify is judged against it as it still is.

Where the runner takes what is left from:

- a live runner counts the fills reported with `on_order_event`, before any strategy hears of them. With none reported it takes the whole quantity, and a modify up to that passes unasked although less is left;
- `BacktestRunner` takes the simulator's own count. An executor attached with `set_executor` reports no fill to the runner, so there it is the whole quantity the order was last given.

The price of a trailing stop is its trigger. A live runner compares with the trigger last sent, which is 0 until a modify names one; the simulator with the trigger the order has trailed to, and a new price of 0 leaves that one where it is.

#### Reading why a signal went nowhere

Every emit method (`market_buy`, `limit_sell`, `stop_market`, `cancel_order`, `modify_order`, `close_position`, the `emit_*` forms, ...) clears `lrvx.last_error()` on entry. Read it right after the emit, inside the callback that emitted (it is per thread): `''` means nothing refused the signal, otherwise it says what did.

| `lrvx.last_error()` ends in | What happened |
|-----------------------------|---------------|
| `[kill_switch]` | `KillSwitch.check` returned `False` |
| `[order_validator]` | `OrderValidator.validate` returned `False` |
| `[risk_manager]` | `RiskManager.allow` returned `False` |
| `[unknown_order]` | a `modify_order` named an order the runner has no record of |
| `[unsupported_by_executor]` | the executor does not define the method the signal needs: `cancel` for a cancel, `replace` for a modify, `submit_oco` for an OCO. Nothing was sent and the order stays as it was. A cancel-all without `cancel_all` is sent as a `cancel` for every order at work on the symbol. The log carries the reason as a warning too |

A dropped signal reads `emit: <type> signal for order <id> on symbol <n> was dropped by the <gate>; <outcome> [<token>]`, without the order for a cancel-all and without the symbol for a cancel or modify the executor cannot do. The gates are asked in the order kill switch, order validator, risk manager, then the executor, and the first that says no is the one named. The emit still returns the order id it assigned.

What is put to the gates depends on what runs the strategy:

| | `Runner` and `LiveEngine` | `BacktestRunner` (and `PaperBroker`, which runs one) |
|---|---|---|
| Signals asked | signals that create an order (market, limit, stop and take-profit, trailing stop, an OCO as one signal), a modify that can add risk, and the liquidity pair | signals that create an order: market, limit, stop and take-profit (market and limit), trailing stop, both legs of an OCO (a limit order each); and a modify that can add risk |
| Pass unasked | cancel and cancel-all, so a triggered kill switch cannot hold back a cancel; any reduce-only order (a `close_position`) and a modify of one, so a tightened limit cannot hold a strategy in a position; a modify that surely adds no risk | the same |
| A drop skips | `on_signal`, the executor and the PnL / storage observers | the simulator or the attached executor |
| `<outcome>` | `it reached neither on_signal nor the executor` | `it reached no executor` |
| Kill switch | asked again for every signal it is asked about | stays triggered for the rest of the run once it said no |

`on_signal` is an observer: a runner created with `on_signal=None` gates and forwards its signals the same way. An exception it raises is written to the log as an error and the order goes on to the executor.

```python
def on_trade(self, ctx, trade):
    order_id = self.limit_buy(trade.price - 1.0, 0.1)
    why = lrvx.last_error()
    if why:
        print("order", order_id, "went nowhere:", why)
```

The strategy also hears of a refused order in `on_order_update`, after the callback that sent it has returned:

| Refused | `event.status` | `event.reject_reason` |
|---------|----------------|-----------------------|
| A new order, an OCO as its first leg | `REJECTED` | `kill_switch`, `order_validator`, `risk_manager` or `unsupported_by_executor` |
| `modify_order` of an order on record; the order works on as it was | `REPLACE_REJECTED` | the same |

```python
def on_order_update(self, ctx, event):
    if event.status == "REJECTED" and event.reject_reason == "risk_manager":
        self.waiting_for_room = True
```

No event follows a refused cancel, a refused liquidity signal or a `modify_order` of an unknown order that the runner refused: read `lrvx.last_error()` for those.

An order sent again from the event of its refusal is put to the gates at once, and if it is refused too, the strategy hears so with the next market or order event. The same holds on a `Runner` without `threaded=True` for an order sent from outside a callback. So a strategy that retries every refused order does not loop.

A `MarketDataRecorderHook` subclass overrides any of `on_trade(trade)`,
`on_book_update(symbol, is_snapshot, bids, asks, ts_ns)`,
`on_book_top(symbol, bid, ask, ts_ns)`, `on_start()` and `on_stop()`.
`on_book_update` receives snapshots and deltas, with `bids` / `asks` lists of
`(price, qty)`. A top-of-book frame goes to `on_book_top` instead: `bid` /
`ask` are one `(price, qty)` each, or `None` for an empty side. Defining
`on_book_top` does not change `on_book_update`, which keeps receiving every
snapshot and delta. A hook that does not define it is not called for tops.

### Trace recording

| Method | Description |
|--------|-------------|
| `attach_trace_recorder(recorder)` | Auto-capture every signal into a `.lrvxrun` recorder, on a synchronous and on a threaded runner. A record that cannot be written is reported in the log, once for a recorder, and does not hold the order back |
| `set_trace_feed_ts_ns(feed_ts_ns)` | Stamp every recorded signal with this `feed_ts_ns` until the next call |
| `trace_order_event(order_id, parent_signal_id, symbol_id, event_kind, side, order_type, price, qty, flags=0)` | Mirror an order event into the attached recorder |
| `trace_fill(order_id, fill_id, price, qty, fee, symbol_id, side, liquidity=0)` | Mirror a fill into the attached recorder |

### Signal object

Passed to the `on_signal` callback.

| Property | Type | Description |
|----------|------|-------------|
| `order_id` | `int` | Internal order ID |
| `symbol` | `int` | Symbol ID |
| `side` | `str` | `"buy"` or `"sell"` |
| `order_type` | `str` | `"market"`, `"limit"`, etc. |
| `price` | `float` | Limit price (0 for market) |
| `quantity` | `float` | Order quantity |
| `trigger_price` | `float` | Trigger price for conditional orders |
| `trailing_offset` | `float` | Fixed-price trailing offset |
| `trailing_bps` | `int` | Bps trailing callback |
| `new_price` | `float` | Replacement price on a modify |
| `new_quantity` | `float` | Replacement quantity on a modify |
| `time_in_force` | `str` | `"gtc"`, `"ioc"`, `"fok"` or `"post_only"`: the `tif` the order was sent with |
| `reduce_only` | `bool` | `True` for `close_position()`: the order must not open a position the other way |
| `post_only` | `bool` | `True` when the order must not take liquidity, also when `time_in_force` is `"post_only"` |

## Class: `lrvx.BacktestRunner`

Runs a strategy against historical data: CSV, bar arrays, or `.lrvx` tapes.

`fee_rate` defaults to `0.0004` here, a taker rate. `lrvx.BacktestResult` and the C++
`BacktestConfig` default to `0.0001`, so pass the rate explicitly when a runner result is
compared with a result scored by hand.

```python
bt = lrvx.BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000)
bt.set_strategy(strategy)

stats = bt.run_csv("btcusdt.csv")          # the symbol comes from the file name
stats = bt.run_csv("data.csv", "BTCUSDT")  # explicit symbol name
stats = bt.run_tape_bars("data/tape", interval_seconds=300, symbol="BTCUSDT")
```

### Constructor

`BacktestRunner(registry, fee_rate=0.0004, initial_capital=None, *, ...)`

`initial_capital` is 100000 when it is left out. A run that keeps the account of a `VenueStack` starts
with the account's equity instead, and raises `ValueError` when another `initial_capital` was passed.

The keyword-only arguments configure the built-in simulated executor. Each is the `BacktestConfig`
field of the same name (snake_cased) and means what it means there. All defaults reproduce the
instant, slippage-free runner.

| Keyword | Default | Meaning |
|---------|---------|---------|
| `slippage_model` | `"none"` | `"none"`, `"fixed_ticks"`, `"fixed_bps"` or `"volume_impact"`; every model moves a taker fill against the taker |
| `slippage_ticks`, `slippage_tick_size` | `0`, `0.0` | `fixed_ticks`: both required and positive; the fill moves `ticks x tick_size` |
| `slippage_bps` | `0.0` | `fixed_bps`: required and positive |
| `slippage_impact_coeff` | `0.0` | `volume_impact`: required and positive; moves `coeff x order / quantity shown on that side of the book`. Needs book depth, so `run_bars`, `run_tape_bars`, `run_csv` and `run_ohlcv` refuse it |
| `submit_ack_latency_ns`, `submit_ack_jitter_ns` | `0`, `0` | Venue ack delay before a submitted order can match, drawn uniformly from `[latency - jitter, latency + jitter]` floored at 0 |
| `cancel_ack_latency_ns`, `cancel_ack_jitter_ns` | `0`, `0` | Same for cancels; the order can still fill in the window |
| `replace_ack_latency_ns`, `replace_ack_jitter_ns` | `0`, `0` | Same for replaces |
| `cancel_ack_seed` | `42` | Seeds the ack-latency draws |
| `latency` | `None` | A `lrvx.LatencyModel` (`ConstantLatency`, `GaussianLatency`, `ExponentialLatency`, `EmpiricalLatency` or a subclass); its `order_delay()` is added to the delay of every submit, cancel and replace. With `strategy_time="receive"` also a dict with a model for each exchange, and `RecordedLatency` |
| `strategy_time` | `"exchange"` | `"exchange"`: the strategy sees a record and hears of a fill at the moment of the exchange. `"receive"`: it is behind the exchange by the `feed_delay()` and `fill_delay()` of the models, and its requests arrive `order_delay()` after they were sent. Needs `latency`; for `run_tape` and `run_tapes` only. See [The strategy behind the exchange](../../how-to/backtest-with-latency.md#the-strategy-behind-the-exchange) |

A setting the chosen slippage model does not read, an unknown model, or a negative latency raises
`LrvxError` (`E_VAL_002`). A runner built with any of these settings refuses `set_executor` and
`set_venue_stack`, whose executors would not use them. With `strategy_time="receive"` a venue stack
is taken together with `latency`, which is then the way between the strategy and the stack. On bar replay any positive submit deferral
moves a fill to a later bar's open: see
[Latency on bar replay](../../how-to/backtest-with-latency.md#latency-on-bar-replay).

`run_ohlcv` and `run_bars` take a registered symbol's name. With `symbol` omitted or `''` they
replay for the first symbol registered. `run_csv` without a symbol takes the name from the file
name.

| Method | Description |
|--------|-------------|
| `set_strategy(strategy)` | Set the strategy to backtest |
| `run_csv(path, symbol='')` | Run backtest against a CSV file, returns stats dict |
| `run_ohlcv(ts, close, symbol='')` | Replay close-only bars as synthetic trades (`Strategy.on_trade` fires) |
| `run_bars(start_time_ns, end_time_ns, open, high, low, close, volume, symbol='', bar_type=0, bar_type_param=0)` | Replay full OHLCV bars (`Strategy.on_bar` fires; `volume` is notional: price times quantity, in the quote currency) |
| `run_tape(path)` | Run against a `.lrvx` tape directory — the canonical recorded artifact `lrvx tape record` writes. Same stats shape as `run_csv`, plus `skipped_option_quotes` and `skipped_pool_states`: option-quote and pool-state records on the tape reach no strategy callback and do not move the simulated executor, so they are skipped and counted here. With `strategy_time="receive"` also [`delays`](../../how-to/backtest-with-latency.md#what-the-run-measured) |
| `run_tape_bars(path, *, interval_seconds, symbol='')` | Replay a `.lrvx` tape as time bars of `interval_seconds` (`Strategy.on_bar` fires, `on_trade` does not). The trades are aggregated while the tape streams, never materialised in Python. Same bars, fills, `trades()` and `equity_curve()` as `read_trades` -> `aggregate_time_bars` -> `run_bars` for the same interval. `symbol` is required when the tape holds more than one. See [Bars from a tape in one call](../../how-to/backtest.md#bars-from-a-tape-in-one-call) |
| `run_tape_bars_on_ticks(path, *, interval_seconds, symbol='')` | Decide on bars, fill on ticks: `on_bar` receives the bars `run_tape_bars` builds for the same interval, while the simulated executor is fed every trade and book record as `run_tape` feeds it (`on_trade` and `on_book_update` do not fire). Bar n reaches `on_bar` when the first trade stamped at or after its end arrives, before that trade reaches the executor; an order sent from `on_bar` can first match against that trade, and with a submit latency L it is due at the bar's end + L: it meets the book that stands then, or on a tape without books the first trade from then on (see [When an order arrives](../../explanation/replay.md#when-an-order-arrives)). Working stops and limits fill on the prints inside the next bars, a stop never better than its trigger. `symbol` as for `run_tape_bars`. Stats shape as `run_tape`, including `skipped_option_quotes` and `skipped_pool_states`. See [Decide on bars, fill on ticks](../../how-to/backtest.md#decide-on-bars-fill-on-ticks) |
| `run_tapes(paths)` | Run against N `.lrvx` tapes merged on read. Symbols are rekeyed by `(metadata.exchange, name)`, so two captures of the same venue/symbol collapse and two venues stay distinct. `run_tapes([t])` equals `run_tape(t)`, skipped-record counts included |
| `equity_curve()` | Equity curve from the most recent run, as a dict of numpy arrays (`timestamp_ns`, `equity`, `drawdown_pct`). One point per closed trade; a position still open at the end adds none (see [A position open at the end](#a-position-open-at-the-end)) |
| `trades()` | Closed trades from the most recent run, as a dict of numpy arrays (`symbol`, `side`, `entry_price`, `exit_price`, `quantity`, `pnl`, `fee`, `entry_time_ns`, `exit_time_ns`). A position still open at the end is not a trade and is not listed. On bar replay (`run_bars`, `run_tape_bars`) `entry_time_ns` / `exit_time_ns` are the end of the bar in which the fill happened, wherever in the bar it matched: a fill inside a daily bar carries the next day's 00:00. On tick replay, and with `run_tape_bars_on_ticks`, they are the timestamp of the filling event |
| `open_positions()` | Positions the most recent run left open, as a dict of numpy arrays (`symbol`, `side`, `quantity`, `entry_price`, `mark_price`, `unrealized_pnl`), marked at the last price the run saw per symbol (see [A position open at the end](#a-position-open-at-the-end)) |
| `funding_payments()` | Funding payments of the most recent run, as a dict of numpy arrays (`timestamp_ns`, `symbol`, `rate`, `mark_price`, `position_signed`, `amount`; a negative amount is paid). Empty unless the run keeps the account of a `VenueStack` |

An empty `symbol` resolves to `"default"`.

### Hook setters

| Method | Description |
|--------|-------------|
| `set_executor(executor)` | Replace the built-in simulated executor |
| `set_venue_stack(stack, track_account=True)` | Run on a `VenueStack`: its fills and fees, and its account with funding and liquidation. `track_account=False` takes the fills and fees alone. See [Liquidation in a replay](../../how-to/realistic-backtest.md#liquidation-in-a-replay) |
| `add_execution_listener(listener)` | Attach an `ExecutionListener` |
| `set_pnl_tracker(tracker)` | Attach a PnL tracker; fires `on_signal(signal)` for every fill the simulator dispatches |
| `set_risk_manager(rm)` | Attach a pre-trade risk manager |
| `set_kill_switch(ks)` | Attach a kill switch |
| `set_order_validator(ov)` | Attach an order validator |

Each setter takes `None` to detach. Which signals the three gates are asked about, which pass unasked
(cancels, reduce-only orders and a modify that surely adds no risk) and what a dropped signal leaves in
`lrvx.last_error()` are in [Reading why a signal went nowhere](#reading-why-a-signal-went-nowhere), next
to the live runner's; what a gate is shown of a modify is in
[What a gate sees of a modify](#what-a-gate-sees-of-a-modify).

### Stats dict keys

| Key | Description |
|-----|-------------|
| `return_pct` | Net return percentage, `net_pnl / initial_capital * 100` |
| `total_pnl` | Realized P&L of the closed trades, before fees |
| `total_fees` | Fees of every fill, including the entry fill of a position still open at the end |
| `total_funding` | Funding received minus funding paid. 0 unless the run keeps the account of a `VenueStack` |
| `covered_loss` | Loss beyond the balance of that account, paid by the insurance fund or auto-deleveraging. Otherwise 0 |
| `liquidations` | Closing orders of the liquidation engine for that account. Otherwise 0 |
| `net_pnl` | `total_pnl - total_fees + total_funding + covered_loss`. Carries the entry fee of a position still open at the end, but not its unrealized P&L |
| `final_capital` | `initial_capital + net_pnl` |
| `unrealized_pnl` | P&L of the positions still open at the end, marked at the last price the run saw for each symbol; 0 when the run ends flat. See [A position open at the end](#a-position-open-at-the-end) |
| `final_equity` | `initial_capital + net_pnl + unrealized_pnl`: what the account is worth with the open position valued |
| `total_trades` | Round-trip trade count |
| `win_rate` | Winning trade fraction |
| `sharpe_ratio` | Sharpe ratio over the returns between closed trades, scaled by sqrt(252); one period is one closed trade, not one day, so it is not annualized by time |
| `max_drawdown_pct` | Peak-to-trough drawdown (%) |

The dict carries the other `BacktestResult.stats()` keys too (`winning_trades`,
`losing_trades`, `initial_capital`, `gross_profit`, `gross_loss`,
`max_drawdown`, `profit_factor`, `sortino_ratio`, `calmar_ratio`).

### A position open at the end

A run can end with a position still open: the data ran out before the exit.
`trades()` and `equity_curve()` hold closed trades only, and `total_pnl`,
`net_pnl`, `final_capital` and `return_pct` keep that meaning. The entry fee of
the open position is in them: `total_fees` counts every fill, so `net_pnl`,
`final_capital` and `return_pct` include it, while the closed trades do not.

```
net_pnl = sum(trades()["pnl"] - trades()["fee"]) - fee of the open entry
```

For 0.01 BTC entered at 78,000 with a 4 bp fee that is 0.312 below the closed
trades' net, and below the last `equity_curve()` point minus `initial_capital`.
It is the same when no trade has closed at all: `total_fees` is the entry fee
and `net_pnl` is minus that fee, while the trade statistics are zero.

The open position itself is valued in two more keys:

- `unrealized_pnl` is the sum over symbols of `(mark - entry) * quantity` for a
  long and `(entry - mark) * quantity` for a short, with `entry` the average
  entry price and no exit fee.
- `final_equity` is `initial_capital + net_pnl + unrealized_pnl`, also when no
  trade has closed.

The mark is the last price the run saw for the symbol. On bar replay
(`run_bars`, `run_tape_bars`) that is the close of the last bar replayed: a bar
still open when a tape ends is never replayed, so its trades do not move the
mark. On tick replay (`run_tape`, `run_tapes`, `run_ohlcv`, `run_csv`, and
`run_tape_bars_on_ticks`, which decides on bars but fills on ticks) it is the
last trade; book records do not move it. A symbol the run never priced is valued
at its last fill.

`open_positions()` lists what is open after the most recent run, as a dict of
numpy arrays aligned by row like `trades()`: `symbol`, `side` (0 long,
1 short), `quantity`, `entry_price`, `mark_price` and `unrealized_pnl`,
ascending symbol id. Its `unrealized_pnl` column sums to the stats key. Inside
the strategy, `position()` in `on_stop()` still reads the open quantity.

```python
stats = runner.run_tape_bars("tape/", interval_seconds=60, symbol="BTCUSDT")
print(stats["net_pnl"], stats["unrealized_pnl"], stats["final_equity"])
open_ = runner.open_positions()
for sym, qty, entry, mark in zip(open_["symbol"], open_["quantity"],
                                 open_["entry_price"], open_["mark_price"]):
    print(sym, qty, entry, mark)
```

## Example

```python
import lrvx

registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)

class SMAcross(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.fast = lrvx.SMA(10)
        self.slow = lrvx.SMA(30)

    def on_trade(self, ctx, trade):
        f = self.fast.update(trade.price)
        s = self.slow.update(trade.price)
        if f is None or s is None:
            return
        if f > s and ctx.is_flat():
            self.market_buy(0.01)
        elif f < s and ctx.is_long():
            self.close_position()

# Live
def on_signal(sig):
    print(sig.side, sig.order_type, sig.quantity)  # send it to the exchange

def on_exchange_fill(sig, qty, price, ts_ns):
    # Call this for every fill: without it the position stays 0, and the
    # strategy buys again and never sells.
    runner.on_order_event(sig.order_id, sig.symbol, sig.side, "FILLED",
                          sig.order_type, qty, price, ts_ns)

runner = lrvx.Runner(registry, on_signal)
runner.add_strategy(SMAcross([btc]))
runner.start()

# Backtest
bt = lrvx.BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000)
bt.set_strategy(SMAcross([btc]))
stats = bt.run_csv("btcusdt_trades.csv", "BTCUSDT")
print(stats)
```

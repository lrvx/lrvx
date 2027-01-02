# Connect lrvx to a CCXT exchange

`lrvx.ccxt.CcxtBroker` wraps a [ccxt.pro](https://github.com/ccxt/ccxt/wiki/ccxt.pro) exchange. Market data flows in (trades, L2 books, order updates) and orders flow out (`self.market_buy(...)`, `self.limit_sell(...)`, `self.stop_market(...)` from inside the strategy translate into `create_*_order` calls on the exchange).

## Install

```bash
pip install lrvx "ccxt>=4.4.100"
```

Stops on some exchanges need a newer ccxt: [the table](ccxt-stops.md#which-exchange-takes-what) says which.

## Quick start

```python
import asyncio
import lrvx
from lrvx.ccxt import CcxtBroker


class SMA(lrvx.Strategy):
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
            self.market_buy(0.001)
        elif f < s and ctx.is_long():
            self.market_sell(0.001)

    def on_fill(self, ctx, event):
        print(f"  order {event.order_id} {event.status} {event.fill_qty} @ {event.fill_price}"
              f" position={ctx.position}")

    def on_order_update(self, ctx, event):
        print(f"  order {event.order_id} {event.status}")

    def on_initial_position(self, sym, qty, avg):
        print(f"  starting position on {sym}: qty={qty} avg={avg}")


async def main():
    async with CcxtBroker(
        "binance",
        api_key="...",       # leave None for public market data only
        secret="...",
        sandbox=True,
    ) as broker:
        btc = await broker.add_symbol("BTC/USDT")
        broker.add_strategy(SMA([btc]))
        await broker.run(streams=("trades", "book"))


asyncio.run(main())
```

Other constructor keywords: `spot_position` (what a strategy starts with if the account has coins of a spot symbol, see [Coins on a spot account](#coins-on-a-spot-account)), `password` (for venues that need a passphrase), `on_error` (a `Callable[[str, BaseException], None]` invoked per stream failure with a tag like `"balance"` / `"orders"`; the default logs at WARN), and `exchange` (a ccxt.pro exchange you have configured yourself, or a stand-in for tests; left at `None`, the broker constructs one from the other arguments).

`add_symbol` calls `exchange.load_markets()` once and reads tick size from `markets[sym]["precision"]["price"]`, resolved against `exchange.precisionMode` when the exchange exposes it, since ccxt's three precision conventions (`DECIMAL_PLACES`, `SIGNIFICANT_DIGITS`, `TICK_SIZE`) are not interchangeable. `add_strategy` attaches to the broker's internal `Runner`. The runner's signal callback is wired to `_handle_signal`, which dispatches to a per-order-type method (`_place_market`, `_place_limit`, `_place_stop_market`, ...). Calling `self.market_buy(...)` inside the strategy ends up calling `exchange.create_market_buy_order(...)`.

## Lifecycle

`async with CcxtBroker(...)` constructs the exchange. `await broker.run(...)` asks for the account's positions, starts the runner (`on_start`), dispatches initial-position callbacks, spawns one asyncio task per (symbol × stream), and awaits until cancelled. On `__aexit__` the broker closes, see [below](#orders-from-on_stop).

`broker.run(...)` blocks until it is cancelled (e.g. via `Ctrl+C` or an outer task cancel) or `stop()` or `close()` is called. If one of its tasks fails, the others end with it and `run()` raises the error. To run alongside other coroutines, schedule it as a task and cancel it on shutdown.

All strategies are added before `run()`. Once it has started them, `add_strategy()` raises `RuntimeError` until the broker is closed.

### Orders from on_stop

A strategy can cancel its orders and close its position in `on_stop`:

```python
def on_stop(self):
    self.cancel_all_orders()
    self.close_position()
```

`await broker.close()`, which `__aexit__` calls, runs in this order:

1. It cancels the stream tasks.
2. It stops the runner, and the strategies get `on_stop`.
3. It waits for the exchange to answer everything the strategies have sent, and for the market orders among it to end. Their fills reach `on_fill`, after `on_stop`. The wait is at most `close_timeout` seconds, 10 by default; with nothing under way there is none.
4. It closes the connection to the exchange.

What has no answer in time is reported through `on_error`: each request by its name and order id, and each market order whose end is not known. Check the account then.

After its `on_stop` a strategy can still send what cannot add to a position: a cancel or `close_position()`. Anything else, such as a new quote in answer to a cancel, is not sent, and `on_error` says so. The strategy gets no `REJECTED` for it.

Limit orders and stops that are not cancelled stay on the exchange.

### Stop and go on

`await broker.stop()` ends `run()` and the streams, and leaves the strategies and the connection as they are. So does a `run()` that is cancelled. Another `run()` on the same broker goes on with the same strategies:

```python
async def pause(broker):
    await broker.stop()
    ...                                       # no market data, no callbacks
    await broker.run(streams=("trades",))     # the strategies go on
```

- The strategies keep their positions and their orders, and the order ids go on. `on_start` and `on_initial_position` are not called again.
- With `reconcile=True` the broker first asks the exchange about every order whose end it does not know, and the fills that were missed reach `on_fill`. Then it compares the positions. An exchange may tell of a fill in the position before the order has it, so while the two differ the broker asks again, every second for about 5 seconds. If the account still has something else than the strategy holds, because somebody has traded by hand or a position was liquidated, the account is right: the strategy reads its position from then on, and `on_error` names both. There is no `on_fill` for the difference.
- The position of the strategy stays, and `on_error` says why, where the difference does not tell enough: an order cannot be asked about and its fill may still come, several strategies trade the symbol, or the account has both a long and a short of it. With several strategies call `broker.runner.correct_position(strategy, symbol, position, avg_entry_price)` for the one the difference belongs to.
- Coins of a spot account are compared only with `spot_position="balance"`.
- With `reconcile=False` nothing is asked or compared.

Only one `run()` goes on at a time. A second one raises `RuntimeError` until the first has ended, so await the task of a cancelled `run()` before the next one.

After `close()`, which calls `on_stop`, a `run()` starts anew instead: `on_start` is called again, the positions are those of the account, and the broker no longer knows the orders from before. The same goes for a `run()` after one that failed while it was starting the strategies; those that were started get `on_stop` first.

### Orders that were open before the start

A new broker does not know the orders of an earlier run, nor those that you or another program have
placed on the account. The strategy gets no updates and no fills of them, and `cancel_all_orders()`
cancels only what this broker has placed. The first `cancel_all_orders()` for a symbol in a `run()`
also asks the exchange which other orders of the symbol are open, and logs a warning with their ids
if there are any:

```text
ccxt broker: cancel_all_orders() cancels the orders that this broker has placed. binance has others open on BTC/USDT, and they stay: 100, 101. To cancel every order of the symbol on the account, pass cancel_all="account" to CcxtBroker
```

If the strategy is alone on the account, let it start with an empty book:

```python
broker = CcxtBroker("binance", api_key=..., secret=..., cancel_all="account")

class Quoter(lrvx.Strategy):
    def on_start(self):
        self.cancel_all_orders()
```

With `cancel_all="account"` every `cancel_all_orders()` cancels all open orders of the symbol on the
account, whoever has placed them: limit orders, stops, take-profits and trailing orders, also those
that protect a position opened by hand. An order that the strategy sends after the call stays. Where
the exchange keeps stops apart, the broker asks for each of its lists, up to five on OKX. An order
that is not cancelled is named in `on_error`, and so is a list that the exchange has not shown.

## Streams

Pass any subset of `("trades", "book", "bbo", "orders")` to `run(streams=...)`:

| Stream    | ccxt method               | lrvx target                                                    |
|-----------|---------------------------|----------------------------------------------------------------|
| `trades`  | `watch_trades(sym)`       | `runner.on_trade(sym_id, price, qty, is_buy, ts_ns)`           |
| `book`    | `watch_order_book(sym)`   | `runner.on_book_snapshot(sym_id, bids/asks)`                   |
| `bbo`     | `watch_bids_asks(sym)`    | `runner.on_book_top(sym_id, bid, ask)`                         |
| `orders`  | `watch_orders(...)`       | `runner.on_order_event(...)`: the strategy's `on_fill` / `on_order_update` |

`orders` need not be named. Before the broker places or modifies an order it opens the stream that
hears of that order, unless it is running, whatever `streams` says: without it a resting order is
never reported filled and never leaves the broker's maps. Naming `orders` opens the streams of all
registered symbols at the start. A broker that only watches market data opens none, so it runs
without credentials.

Some exchanges, Hyperliquid and Bitget among them, send the last trades again each time the
connection is made. The strategy gets each trade once. A trade made while the connection was down
arrives after it is back, with the time the exchange gives it. On some exchanges, among them
`bithumb`, `bitrue`, `lbank`, `mexc` and `woo`, ccxt 4.6 has no id of the exchange for a trade.
Such trades cannot be told apart and are all passed on, repeated or not.

Trades made before `run()` was called are left out of the first answer of each symbol, by the time
the exchange gives them and the local clock. So the first trade a strategy gets is one made while it
ran. Two exceptions: a trade without a time is passed on, and so is an old one without an id if the
exchange sends it again after a reconnect.

How many streams that takes depends on the exchange:

| Exchange | Streams of orders | ccxt call |
|----------|-------------------|-----------|
| `aster`, `binance`, `binancecoinm`, `binanceus`, `binanceusdm`, `bingx`, `bitget`, `bitstamp`, `bitvavo`, `cex`, `coinbaseexchange`, `kucoin`, `kucoinfutures`, `mexc`, `phemex`, `weex`, `whitebit` | one per symbol | `watch_orders(sym)` |
| `gate`, `gateeu`, `htx` | one per market type: spot, linear swaps, inverse swaps, ... | `watch_orders(None, None, None, {"type": ..., "subType": ...})` |
| `hitbtc`, `xt` | one for spot, one for all contracts | `watch_orders(None, None, None, {"type": ...})` |
| `bitget` with a unified account (`options["uta"]`) | one for the account | `watch_orders(None, None, None, {"type": "spot"})` |
| any other | one for the account | `watch_orders()` |

Before the first stop, take-profit or trailing order the broker opens one stream more on the exchanges
that tell of such orders apart: `blofin`, `gate`, `gateeu`, `kucoin`, `kucoinfutures`, `modetrade`,
`myokx`, `okx`, `okxus`, `woo`, `woofipro`, and `bitget` on contracts without a unified account. The
call is the one of the table with `{"trigger": True}` added. The broker takes only its own orders from
that stream. On `bitget` and `blofin` it opens together with the stream of ordinary orders, because
nothing else there tells of a stop that has triggered. If a stop may be the first order that your
strategy sends, name `"orders"` in `streams`, so that both are open before it.

Each stream is retried on its own: when one fails the others keep running. `on_error` hears of any of
them as `"orders"`.

On `bitrue` and `poloniex` ccxt places orders on contracts, but its private stream has spot orders
only, so the fills of a resting contract order do not reach the strategy there.

Gate's private streams of contracts need the account's user id, ccxt's `uid`, and `CcxtBroker` has no
argument for it. Without it ccxt raises `ArgumentsRequired` at every attempt to subscribe. Pass an
exchange that has it:
`CcxtBroker("gate", exchange=ccxt.pro.gate({"apiKey": key, "secret": secret, "uid": uid}))`. The
broker's own `api_key`, `secret`, `password` and `sandbox` are not applied to such an exchange.

## Order updates and fills

Order updates reach the strategy through the callbacks a backtest and paper mode use, with the same
arguments, so one strategy class runs in all three:

| The exchange reports | Event `status` | Callback |
|----------------------|----------------|----------|
| `open`, the first time the order is seen | `ACCEPTED` | `on_order_update(ctx, event)` |
| `filled` grew and the order still works | `PARTIALLY_FILLED` | `on_fill(ctx, event)` |
| `filled` grew and the order is `closed` or has nothing remaining | `FILLED` | `on_fill(ctx, event)` |
| a stop, take-profit or trailing order has triggered | `TRIGGERED` | `on_order_update(ctx, event)` |
| `canceled`, `expired`, `rejected` | `CANCELED`, `EXPIRED`, `REJECTED` | `on_order_update(ctx, event)` |

`event` is a `lrvx.OrderEventData`. `event.order_id` is the id the emit returned, `event.side` and
`event.order_type` are the order's. A fill reaches `on_fill` and only `on_fill`, and `ctx.position`
inside it already counts the fill. ccxt reports an order's running totals; `event.fill_qty` is the
quantity of this fill alone (how much `filled` grew since the order was last reported) and
`event.fill_price` its price, worked back from the change in `average`. The answer to a placement,
the answer to a cancel and the stream may all report the same state of an order: only what is new
produces an event. An order the broker did not place carries `order_id` 0 and goes to every strategy
subscribed to its symbol; each of the broker's own goes to the strategy that emitted it. The stream
can be faster than the answer that names a new order. An update for an order the broker does not
know yet waits for the placements and modifies of its symbol that are under way, and then reaches the
strategy with the right `order_id`. It does not wait for a placement when its `clientOrderId` shows
that it is another order. While a modify is under way the end of its order waits too, since
the edit itself may have ended it. A fill that leaves the order open reaches the strategy at once.

The broker used to call `strategy.on_order_update(ccxt_sym, status, filled, avg)`. That is not the
signature `lrvx.Strategy` declares, so a strategy that did not override the method raised
`TypeError` on every update, and a fill never reached `on_fill`.

**Compatibility.** A strategy whose `on_order_update` takes four arguments, the old form, still
receives exactly that call (`ccxt_sym`, ccxt's `status`, cumulative `filled`, `average`) for every
update on the orders stream and every answer to a question about an order (see below), and
`add_strategy` warns with a `DeprecationWarning`. Its `on_order_update` is not called with
`(ctx, event)`; its `on_fill` is called like any other strategy's. Move to the two-argument form to
receive `ACCEPTED` / `TRIGGERED` / `CANCELED` / `EXPIRED` / `REJECTED` as events.

The broker keeps, for every order it placed that is still open, the exchange's
order id and what was placed, so that a later `cancel_order` or `modify_order`
can name it to the exchange. An order leaves those maps when the strategy
cancels it (a `cancel_all_orders` drops the orders whose cancel the exchange accepted and calls
`Runner.order_closed` for each; one whose cancel failed stays tracked and the failure goes to
`on_error`), when `orders` reports a terminal status for it (`closed`,
`canceled`, `expired`, `rejected`), and at once when the exchange's answer to
the placement already carries a terminal status, as a market order's usually
does. `Runner.order_closed` is called for it at the same moment. A
`cancel_order` or `modify_order` for an order that has left is not sent; it is
reported through `on_error`.

When a stream of orders has opened, for the first time or again after a failure, the broker calls
`fetch_order(id, symbol)` once for each of those orders that belongs to the stream and treats the
answer like an update of the stream, so a fill or a cancel that happened before it was open still
reaches the strategy. It also asks about replaced and cancelled orders whose end the stream has not
reported (the latest 100 of the stream), and, when a placement or a modify was still waiting for its answer, about
the order that the answer names. It does so `orders_check_delay` seconds (5 by default) after it
subscribes, to give the connection time to open and sign in, or with the first update if that comes
sooner. Raise the delay if your connection takes longer, because a fill between the check and that
moment is missed.

Until a stream has been checked, the broker also asks about an order as soon as the exchange has
answered its placement, modify or cancel, unless the answer says that the order has ended. So a
market order filled at once is reported without waiting for the check, even when the answer carries
only an id. The exchange may not show a new order that soon, so `OrderNotFound` is not reported then; the
check asks again.

The stream does not wait for these answers, and at most 5 questions are under way at a time. An order
that cannot be fetched is reported through `on_error` and does not hold up the others. On an exchange
without `fetch_order` nothing is asked, and the broker logs one warning.

When a placement is refused by the exchange (`ccxt.ExchangeError` and its
subclasses, such as `InsufficientFunds` or `InvalidOrder`) or by the broker
before sending (bad quantity, bad price, unsupported order type), `on_error` is
called, the strategy receives `REJECTED` in `on_order_update` with the error
text as `reject_reason`, and `Runner.order_closed` is called for the order.
This applies to placements only: a failed cancel or modify calls `on_error` and
is not reported as the end of the order.

An order that a pre-trade gate of the runner refuses (`RiskManager`, `KillSwitch`,
`OrderValidator`) is not sent. The strategy receives `REJECTED` in `on_order_update` with
the name of the gate in `event.reject_reason`, such as `risk_manager`, after the callback
that sent the order has returned. `on_error` is not called.

The exchange also refuses to cancel an order that is over: one that has just been
filled, for example, while the update that told of the fill was lost with the
connection. So when the exchange refuses a cancel, the broker asks `fetch_order`
once where the order is. If it has been filled or cancelled, the strategy
receives that in `on_order_update` and its position is right again; `on_error` is
called with the refusal all the same. Every refusal counts (`ccxt.ExchangeError`
and its subclasses), because exchanges name this case differently: `OrderNotFound`
on `okx`, `InvalidOrder` or a plain `ExchangeError` on `gate`. `cancel_all_orders`
sends all of its cancels before it asks. After a refused modify the broker asks
only if the error is `OrderNotFound`. It does not ask after a `ccxt.NetworkError`.

When a placement fails with an unknown outcome, the order may be live on the
exchange: the connection dropped or timed out (`ccxt.NetworkError`), or the
answer came without an order id. The broker does not send the order again. It
reports the error through `on_error` and looks for the order, on the orders stream
and in the exchange's lists of open and finished orders of the symbol. It asks for
the lists 1, 3, 7, 15 and 30 seconds after the failure; `placement_search_delays`
sets the pauses between the requests. The first request that fails is reported
through `on_error`, and the next one goes out at its time. Meanwhile the strategy
can cancel the order: `cancel_order` and `cancel_all_orders` are remembered and
sent once the order is found. `modify_order` goes to `on_error`. The search ends
in one of three ways:

- The order is found. The strategy hears `ACCEPTED` and the fills with the id
  that the emit returned, as if the exchange had answered the placement.
- The exchange has shown both its open and its finished orders, and the order is
  not there. The strategy hears `REJECTED`, with the first error in
  `reject_reason`, and `Runner.order_closed` is called.
- The exchange cannot list its finished orders, the last request for the lists
  failed or did not show all the orders since the placement, or several orders
  look like this one, among them those that the lists have shown and no longer
  do. `on_error` says that the outcome is still unknown and that the position may
  differ from the account's, and names the orders that may be it. No `REJECTED`
  is sent. If a cancel was remembered, `on_error` says that it was not sent.
  Check the account.

The search ends with the broker as well: when the broker stops before the order is
found, `on_error` says that the order may be live.

Some exchanges list a stop loss and a take-profit apart from other conditional
orders, and ccxt does not say so. Where the broker does not know the lists of the
exchange, the search for a stop or a take-profit that is not found ends the third
way.

The broker recognises its order by the `clientOrderId` that it sends with every
placement on these exchanges:

| Exchange | `clientOrderId` |
|----------|-----------------|
| `binance`, `binancecoinm`, `binanceus`, `binanceusdm`, `bitget`, `bybit`, `bybiteu`, `bybitid`, `coinbase`, `kraken`, `krakenfutures`, `kucoin`, `kucoinfutures`, `phemex`, `whitebit` | `lx` and 16 hex digits |
| `okx`, `okxus`, `myokx` | the same, except on stops, take-profits and trailing orders |
| `gate`, `gateeu` | `t-lx` and 16 hex digits, except on stops, take-profits and trailing orders |
| `htx` | `lx` and 16 hex digits, on spot only |
| `hyperliquid` | `0x` and 32 hex digits |

An update that names the order this way reaches the strategy with the right
`order_id` even after the search has ended, also after `REJECTED`. The orders
streams of Kraken and Kraken Futures leave the id out, so there only the lists
tell the broker about its order.

Elsewhere the broker takes the order that has the symbol, side and quantity of the
placement, the price of a limit order and the trigger price of a stop or a
take-profit, was created no earlier than 10 seconds before it was sent, and is not
one the broker knows. An equal order that you place by hand at that moment can be
taken for the lost one. An order that differs only in its kind, say a limit order
where a market order or a stop was lost, is not taken, but it may still be the lost
one under another name, so the search ends the third way. The search for a trailing
order that the exchange has ends so too: ccxt does not say how far an order trails.
While the search runs, updates for orders that may be the lost one wait for it. To
use an id of your own, return `clientOrderId` from
[`order_params`](#subclassing-per-exchange).

A modify that fails can still end the order where the edit is a cancel and a new
order. If the cancel worked and the new order was refused, nothing is left on the
exchange and the strategy hears `CANCELED`. If both worked and only the answer
was lost (a timeout), the strategy hears `CANCELED` as well, but the new order is
live. The broker does not know that it is yours: its events carry `order_id` 0,
and neither `cancel_order` nor `cancel_all_orders` reaches it. After a modify that
timed out, check the open orders on the exchange.

An exchange may report a fill after it has answered a cancel. The strategy then
receives it in `on_fill` as `PARTIALLY_FILLED` after `CANCELED`, and the
position includes it.

### Stops, take-profits and trailing orders

On most exchanges a stop that triggers places an ordinary order with an id of its own, and that is
the order that fills. The strategy sees one order all along, with the id that `stop_market(...)`
returned:

1. `ACCEPTED` when the exchange has taken the stop;
2. `TRIGGERED` when it has triggered. This is not the end of the order, and the position has not
   changed yet;
3. `PARTIALLY_FILLED` and `FILLED` in `on_fill` with the price of the ordinary order, or `CANCELED`,
   `EXPIRED` or `REJECTED` when that order ended without a fill, or could not be placed.

`cancel_order` and `cancel_all_orders` cancel the stop before it has triggered, and the ordinary order
after. A cancel that comes before the id of the ordinary order is known is remembered and sent once it
is. If the exchange answers that there is no such stop, the broker asks whether it has triggered, and
cancels what it has placed. An answer that does not confirm the cancel goes to `on_error`, and the
order stays tracked.

How the broker learns which ordinary order a stop has placed depends on the exchange:

| Exchange | The ordinary order is known by |
|----------|--------------------------------|
| `binance`, `binancecoinm`, `binanceusdm` on contracts, `gate`, `gateeu`, `myokx`, `okx`, `okxus`, `modetrade`, `woo`, `woofipro` | the id that the exchange names |
| `bybit`, `bybiteu`, `bybitid`, `kucoinfutures`, `kucoin` on contracts | the id of the stop, which it keeps |
| `kucoin` on spot, whose documentation does not say whether the id stays | the id of the stop, or else as in the next row |
| `bitget`, `blofin`, `deepcoin`, `htx`, `mexc`, `weex`, `xt` and others | the `clientOrderId` if it is that of the stop, or else the symbol, side, quantity and limit price |

In the last row an order counts as the one a stop has placed only if that stop has triggered and no
other pair of a stop and an order fits by then. A stop-market places a market order, so a limit order is
never taken for that one, and the order of a stop-limit has its limit price. When two equal stops
trigger together, the broker cannot tell their orders apart: `on_error` names them, their fills carry
`order_id` 0, and the position of the strategy may differ from the account's. Give the stops of one
symbol different quantities there. An equal order that you place by hand at that moment may be taken for
the one of the stop. If the exchange names the right one later, the broker goes on with that, and
`on_error` says so when it has already reported a fill or the end of the wrong one.

While a stop is open, an order the broker does not know, like the one the stop would place, waits until
the exchange has said whether the stop has triggered: the broker calls `fetch_order` for the stop at
once. If the stop is still open by the answer, and the exchange is one that does not name the order a
stop has placed (`htx`, `xt`, `kucoin` on spot), the broker asks once more `orders_check_delay` seconds
later, since the answer may be older than the update. Where `fetch_order` finds no open stop (`bitget`,
`blofin`, `deepcoin`, `derive`, `dydx`, `exmo`, `mexc`, `nado`, `pacifica`, `weex`, and any exchange
without `fetch_order`), such an order waits `orders_check_delay` seconds for word on the stream. There a
stop that triggers while the stream is down is not heard of either: it stays `ACCEPTED`, and its fill may
reach the strategy with `order_id` 0. Check the account after an outage.

If the order that a stop has placed is not found 30 seconds after `TRIGGERED`, `on_error` says so
once. The stop stays tracked.

`trades` and `book` yield a snapshot per call. `bbo` yields a touch-only
frame: it lands in the strategy's touch fields without replacing the depth
book `book` maintains, so the touch stays fresh between (often throttled)
depth updates.

Book depth is a keyword on `run()`, not on the constructor: `run(book_depth=N)`. It defaults to `None`, which means no `limit` is passed to `watch_order_book` and ccxt picks the venue's default channel. The one exception is a built-in per-exchange override — `_BOOK_DEPTH_OVERRIDE = {"bitget": 15}`, because ccxt.pro's default `books50` channel for Bitget USDT-FUTURES is rejected by the venue with error 30016.

## Order routing

When a strategy emits a signal (via `self.market_buy(...)` etc.), the broker's signal callback maps it to ccxt:

| `Signal.order_type`         | ccxt call                                                                         |
|-----------------------------|-----------------------------------------------------------------------------------|
| `MARKET`                    | `create_market_<side>_order(sym, qty)`; where the exchange needs a price or a sum of money, `create_order(sym, "market", side, qty, price)`, see [below](#market-orders-that-need-a-price) |
| `LIMIT`                     | `create_limit_<side>_order(sym, qty, price)`                                      |
| `STOP_MARKET`, `STOP_LIMIT`, `TP_MARKET`, `TP_LIMIT` | `create_order(...)` with the type and the `params` that the exchange needs, see [below](#stops-on-each-exchange) |
| `TRAILING_STOP` with `trailing_bps > 0` (`trailing_stop_percent`) | `create_order(sym, "market", side, qty, None, {"trailingPercent": bps/100})` |
| `TRAILING_STOP` with `trailing_offset > 0` (`trailing_stop`) | `create_order(sym, "market", side, qty, None, {"trailingAmount": offset})` |
| `CLOSE_POSITION`            | `create_order(sym, "market", side, qty, None, {"reduceOnly": True})`              |
| `CANCEL`                    | `cancel_order(ccxt_id, ccxt_sym)` using the id and symbol tracked from the original signal |
| `CANCEL` of a stop, take-profit or trailing order that has not triggered | the same with `{"trigger": True}` or `{"trailing": True}`, on the exchanges that keep such orders apart |
| `CANCEL_ALL`                | `cancel_order` for every tracked id on the symbol, and with `cancel_all="account"` for every other open order of it, see [below](#orders-that-were-open-before-the-start) |
| `MODIFY`                    | `edit_order(ccxt_id, ccxt_sym, type, side, new_qty, new_price)` with the symbol, side and type the order was placed with |

What the strategy asked of the order goes into the `params` of the same call:

| Asked for                                           | `params`                                                |
|-----------------------------------------------------|---------------------------------------------------------|
| `close_position()`                                  | `{"reduceOnly": True}`, left out on a spot market       |
| `limit_buy(..., tif="ioc")`, `limit_sell(..., tif="ioc")` | `{"timeInForce": "IOC"}`                          |
| `limit_buy(..., tif="fok")`, `limit_sell(..., tif="fok")` | `{"timeInForce": "FOK"}`                          |
| `limit_buy(..., tif="post_only")`, `limit_sell(..., tif="post_only")` | `{"postOnly": True}`                  |

On the exchanges listed [above](#order-updates-and-fills) every placement also carries a `clientOrderId`.

A reduce-only order can shrink a position and never opens one the other way, so `close_position()` is safe to send while a stop on the same position may be filling. Spot exchanges refuse the parameter, and there the account cannot sell more than it holds. On a margin market where borrowing can turn a sale into a short, add the parameter your exchange uses in `order_params` (see [below](#subclassing-per-exchange)). An exchange refuses a post-only order that would trade at once: the strategy hears `REJECTED`, or `CANCELED` when the exchange accepts the order first.

A `CANCEL` or `MODIFY` signal names an order id and nothing else, so the broker keeps the symbol, side and ccxt type of every order it places and sends those. The new price of a modify is the limit price; for a stop-market or take-profit-market, which has none, it is the trigger. A stop-limit or take-profit-limit keeps its trigger. One that has triggered is modified as the limit order it has placed. A stop that has not triggered can be modified on [some exchanges](ccxt-stops.md#which-exchange-takes-what), and a trailing order on none: `on_error` is called and the order stays as it was. Cancel it and place a new one there. When the exchange answers an edit with a new order id, later cancels and modifies use it. An order stays post-only and reduce-only when it is modified: on exchanges where an edit sends the whole order again, the broker repeats the flags; on those that amend the order in place it leaves them out, since the order keeps them. Where ccxt edits by a cancel and a new order, the new one goes out with everything `order_params` returns for the new price and size. The strategy keeps the same order id and hears nothing of the cancel. The edit that ccxt has for Bitget spot, Bitstamp and Foxbit replaces the order and has no field for post-only: there, cancel the order and place a new one; the broker logs a warning if you modify it. On Nado an edit of a partly filled order places nothing: the documentation of the exchange says that the new order is not placed when the old one was partly filled. `on_error` is called then, and the strategy hears `CANCELED`. A modify for an id the broker did not place, for one already cancelled, or for one whose placement has no answer yet, goes to `on_error`.

The broker sends one modify of an order at a time. If you call `modify_order` while an earlier modify or cancel of the same order has no answer yet, the new one waits for that answer. If several wait, only the last one is sent, so the order ends up at the price you asked for last. `cancel_order` never waits. It goes out at once, drops a modify that waits, and also cancels the order that a running modify puts in the place of the old one.

`new_qty` of `modify_order` is the quantity left to work. If 0.4 of 1.0 is filled, `modify_order(id, price, 1.0)` leaves 1.0 to fill, 1.4 in all. Some exchanges count the filled part in the size of an order. By their documentation these are Binance futures, BitMEX, Bitvavo, BloFin, Bybit, Coinbase Advanced, CoinEx, Delta, Deribit, Gate, Kraken spot, Lighter and OKX. There the broker sends the filled quantity plus `new_qty`. On other exchanges it sends `new_qty` as it is.

### Market orders that need a price

`market_buy(0.01)` buys 0.01 BTC, and most exchanges take that number. Some spot exchanges do not: they take the sum of money to spend. The broker sends them what 0.01 BTC costs at this moment. At 50,000 USDT that is 500 USDT. If the order is then filled at 50,050, it buys 0.00999 BTC, so the size can differ a little from the one you asked for. `on_fill` and the position have what was bought.

| Exchange | Which market orders |
|---|---|
| Bithumb, BitoPro, BitTrade, Coinbase, Coincheck, Gate, HTX, LBank, Luno, Poloniex, Toobit, Upbit, XT | buys on a spot market |
| Bitget | buys on a spot market, on a unified account too |
| Bybit | buys on a spot market, unless the account is a unified one: that one takes coins |
| Hyperliquid | all. It has no market orders, and ccxt sends a limit order 5% beyond the price, which is filled at once or cancelled |
| Mudrex | all, on contracts. It fills them at the price of the market and ignores the one in the request |

The price is the best ask for a buy and the best bid for a sale, from the book or the ticker that the broker streams, or else that of the last trade. If none of them is from the last 5 seconds, the broker calls `fetch_ticker` once. The order waits for the answer; other orders and cancels do not. If you cancel the order meanwhile, it is not sent, and the strategy hears `CANCELED`. If there is no price, nothing is sent, and the strategy hears `REJECTED` with the reason.

You can give the sum yourself: return it from [`order_params`](#subclassing-per-exchange) as `cost`, or return `createMarketBuyOrderRequiresPrice` as `False` there and pass the sum as the quantity. The broker then sends that sum and needs no price. On Bybit with a unified account only `cost` works.

The order ends as `FILLED` when the exchange closes it, or cancels it with a rest that is less than one step of the size costs. If more is left, the strategy hears `PARTIALLY_FILLED` and then `CANCELED`. Some exchanges, Upbit and Bithumb among them, tell of the last fill and of the end apart: the strategy hears `PARTIALLY_FILLED` with the coins, and then `FILLED` with `fill_qty` 0. The orders stream of HTX, LBank and XT does not say in coins how much such an order has bought, so the broker asks with `fetch_order` and the fill comes with the answer.

ccxt has no orders stream for BitoPro, BitTrade, Coincheck and Luno. The strategy does not hear of fills there while it runs, of these orders or any other.

Apex, Derive, Extended and Lighter want the worst price you accept for a market order. The broker does not choose it: the order is `REJECTED`. Use a limit order with `tif="ioc"` there.

Do the same for a market buy of a Bitrue contract and for any market buy on Interactive Brokers: it is `REJECTED` too. ccxt wants a sum of money for them. It does not say what the sum of a Bitrue contract is counted in, or which instruments Interactive Brokers sells by a sum, so the broker does not guess. Market sales work on both.

### Stops on each exchange

A stop is a different request on each exchange, and ccxt does not hide that: the trigger is `triggerPrice` on one, `stopLossPrice` or `takeProfitPrice` on another, and on a third ccxt drops it and sends an order that is filled at once. The broker knows the request for about sixty exchanges. A stop on Binance spot, for example, goes out as `create_order(sym, "market", side, qty, None, {"stopLossPrice": trigger})`. Where it knows of none that is right, it sends nothing, `on_error` gets the reason and the strategy hears `REJECTED`. [Stops and take-profits on each CCXT exchange](ccxt-stops.md) says which exchange takes what.

`order_params` still gets and returns the trigger as `stopPrice`, and the distance of a trailing stop as `callbackRate` or `trailingDelta`. The broker writes them the way of the exchange afterwards. If you return the trigger under the exchange's own name (`triggerPx`, `slTriggerPx`, ...), the order goes out with your `params` as they are. Where ccxt is known to make another order of them, the broker [refuses it](ccxt-stops.md#send-it-your-own-way).

Order types outside the table dispatch to `on_error(sym, UnsupportedOrderType(...))` and report `REJECTED` to the strategy. The exchange call is skipped.

## Units of a quantity

The broker sends the quantity of a signal as it is, and the exchange decides what one of it is. A backtest counts coins. Many exchanges count the contracts of a futures market, and a contract is often not one coin: on OKX one contract of `DOGE/USDT:USDT` is 1000 DOGE, so a strategy that buys 100 DOGE in a backtest buys 100,000 DOGE there. Fills and positions come back in the unit that was sent.

| Exchange | Futures market | 1 is |
|---|---|---|
| Bitrue, BloFin, Coinbase, Coinbase International, Gate, HashKey, HTX, KuCoin, MEXC, OKX, Phemex, Poloniex, XT | every | one contract |
| Binance COIN-M, BingX, Kraken Futures | margined in the coin | one contract |
| Bybit, Deribit | margined in the coin | 1 USD |
| Bybit, Binance USD-M, Bitget | margined in USDT or USDC | one coin |

`run()` logs one warning with the symbols of these exchanges on which 1 is not one coin, and what it is there:

```text
ccxt broker: okx does not count the quantities of these symbols in coins, and the broker sends the numbers of the strategy as they are: market_buy(1) buys 1000 DOGE on DOGE/USDT:USDT, 0.01 BTC on BTC/USDT:USDT. Fills and positions are in the same unit
```

On an exchange that is not in the table, and for options, the broker says nothing. Look the unit up in the documentation of the exchange: `contractSize` of ccxt is the size of the smallest order on some of them.

Where the exchange counts contracts and the margin is not in the coin, divide the coins by the size of a contract:

```python
contract = broker.exchange.market("DOGE/USDT:USDT")["contractSize"]  # 1000.0
self.market_buy(3000 / contract)                                     # 3000 DOGE
```

See also [the units of the archives](import-multi-exchange-archives.md#quantity-units), if the strategy is to be tested on them.

## Position reconciliation

`run(reconcile=True)` (default) calls `fetch_balance()` and `fetch_positions()` before the strategies start. For each non-zero position on a registered symbol the broker seeds the runner with it (`Runner.seed_position`), so the strategy reads the position from `self.position()` in `on_start` already, and from `ctx.position` in the callbacks, and later fills add to it. After `on_start` the broker calls `strategy.on_initial_position(ccxt_sym, qty, avg_price)`.

The seed is signed: a position ccxt reports with `side: "short"` is negative (`qty` in the callback is the size the exchange reports, as before). A runner keeps a position per strategy and an account's position names none, so the seed goes to the one attached strategy that trades the symbol. With several strategies on the symbol none is seeded and `on_error` reports it; call `broker.runner.seed_position(strategy, symbol, position, avg_entry_price)` for the one that holds the position, from `on_initial_position` or after `run()` has started the runner.

Some exchanges leave contracts out of the list of all positions: Binance, BingX, Bitget, Bybit, Gate, HTX, Phemex and XT some of those that are not perpetuals margined in USDT, and Hyperliquid the markets of builders (HIP-3). HashKey has no such list. The broker asks for each of these contracts that a strategy trades, one request per symbol.

On Bitfinex and WhiteBIT ccxt does not say how large a position is. `on_error` names the symbol then, and the strategy starts at zero: seed the position in the same way.

`fetch_positions` is a derivatives concept. Spot exchanges raise `NotSupported`; the broker swallows it and proceeds with an empty position list.

### Coins on a spot account

The coins of a spot account are in no list of positions, and the broker cannot tell those a strategy has bought from those the account holds for another reason. `spot_position` says what the strategy starts with in a spot symbol:

| `spot_position` | the strategy starts with |
|---|---|
| not given | 0. If the account has coins of the symbol, a warning names them |
| `"balance"` | all the coins of the symbol on the account, with those its open orders hold, entered at the last price |
| `"zero"` | 0, and nothing is said |

With 1 BTC on the account a strategy that buys when its position is 0 buys another one, and the log says at the start:

```
ccxt broker: binance has 1 BTC on the account, and the position of the strategy starts at zero in BTC/USDT. To start with what the account has, pass spot_position="balance" to CcxtBroker; to start at zero without this warning, spot_position="zero"
```

With `"balance"` the position is 1.0, and `close_position()` sells all of it, the coins bought by hand too. It is cut to the step of an order, and what is too little for an order counts as 0. If two symbols of the strategies trade the same coin, `BTC/USDT` and `BTC/EUR`, neither is given it, and `on_error` says so.

### A fee in the coins bought

On a spot market many exchanges take the fee of a purchase out of the coins: of 1 BTC bought the account gets 0.999, and refuses an order that sells 1. The position of the strategy is what it can sell:

- `self.position()` and `ctx.position` are 0.999 after the purchase, in `on_fill` already. `event.fill_qty` is 1.0, what was traded, and the entry price is the price of the trade. `self.market_sell(self.position(sym))` and `self.close_position()` sell all of it.
- A fee in USDT, in BNB or in any other currency changes nothing, and neither does a fee of a contract. A rebate in the coin is added.
- What is left of a position that has been sold, and is less than one step of the order size, is 0. The step of a spot symbol is its `lot_size`; of a contract that is `None`. So is the position of a strategy that has sold as much as it has bought, when the fee came out of other coins of the account.
- Buy a little more than the least the exchange takes. Of a purchase of exactly the least, 0.999 of it is left, which no order can sell: the exchange refuses `close_position()`, and the position does not become 0.
- Where the order does not tell its fee, the broker asks for the trades of the order (`fetchOrderTrades`, or `fetchMyTrades`). `on_fill` does not wait for that: it sees 1.0, and the position becomes 0.999 when the answer is there, without a callback. To sell from `on_fill` on such an exchange, sell less than the position, or wait for a later event.
- Where the trades do not tell it either, the log has a warning, and the position stays at 1.0.

A backtest charges its fee in the quote currency: the same purchase makes the position 1.0 there. A strategy that compares its position with the size it ordered, as in `self.position(sym) == 1.0`, works in a backtest and not on such an exchange; compare with a margin, or ask whether there is a position at all.

### A long and a short of one symbol

In the hedge mode of a derivatives account a symbol can have a long and a short position at the same time. A strategy has one position in a symbol, and its orders do not say which of the two they are for, so `run()` raises `RuntimeError` if the account has both in a symbol that a strategy trades. Close one of them and turn the hedge mode off. `run(reconcile=False)` starts all the same, with a position of 0.

## Backoff

Stream errors (network drops, exchange 5xx, etc.) are caught and retried with exponential backoff:

```python
broker = CcxtBroker(
    "binance",
    retry_initial_delay=1.0,    # first sleep after a failure
    retry_max_delay=60.0,       # cap
    retry_multiplier=2.0,       # delay *= multiplier on each consecutive fail
    orders_check_delay=5.0,     # from subscribing to orders to checking them
    close_timeout=10.0,         # longest wait for answers in close()
    cancel_all="own",           # or "account", see "Orders that were open before the start"
    # pauses before each request for the orders of a symbol, when a placement
    # failed and the order may be live
    placement_search_delays=(1.0, 2.0, 4.0, 8.0, 15.0),
)
```

Delay starts at `retry_initial_delay`, multiplies on each consecutive failure, caps at `retry_max_delay`, and resets to the initial value after a successful yield.

## Subclassing per exchange

`order_params(ccxt_sym, sig)` returns the `params` of every order the broker places, and of the order that takes the place of a modified one. Override it to add what your exchange needs (Bybit `triggerBy`, OKX `tdMode`, etc.):

```python
class BybitBroker(CcxtBroker):
    def order_params(self, ccxt_sym, sig):
        params = super().order_params(ccxt_sym, sig)
        if sig.order_type == "stop_market":
            params["triggerBy"] = "MarkPrice"
        return params
```

An order gets the broker's `clientOrderId` unless the returned `params` already have one, as `clientOrderId` or under the exchange's own name for it (`newClientOrderId`, `orderLinkId`, ...). Return a new one on every call: the order that takes the place of a modified one needs its own. Follow the exchange's rules for its form, or the exchange refuses the order:

```python
import uuid

class NamedOrders(CcxtBroker):
    def order_params(self, ccxt_sym, sig):
        params = super().order_params(ccxt_sym, sig)
        params["clientOrderId"] = "my" + uuid.uuid4().hex[:16]
        return params
```

To change the call itself, override the `_place_*` method of the order type, take the `params` from `self._params_of(sym, sig)`, which adds the `clientOrderId`, and hand the exchange's answer to `self._track_order(sym, sig, res)`. The broker learns the exchange's order id there; without it the strategy cannot cancel or modify the order, and the broker logs a warning.

## Recording market data

`broker.set_market_data_recorder(recorder)` attaches a `MarketDataRecorderHook` subclass that sees every trade and book update flowing through the broker. This is the hook `lrvx tape record` uses, and it is also the fix when a capture's `metadata.json` comes out with an empty `symbols` list — attach the recorder before `run()` so the symbol registrations are captured. It registers the symbols with the recorder's `add_symbol`, and what that raises is passed on: a directory that already holds another symbol under the same id is refused ([`E_INPUT_004`](../errors/E_INPUT_004.md)).

## Multi-exchange

Instantiate one broker per exchange. A strategy attached to one broker only sees that exchange's market data; symbol ids are scoped to the broker that registered them.

## Runnable example

A complete script lives at [`docs/examples/python_ccxt_live.py`](../examples/python-ccxt-live.md): SMA(10/30) on `BTC/USDT` against Binance's public WebSocket. Runs in dry-run mode by default; set `LRVX_LIVE=1` plus `BINANCE_API_KEY` / `BINANCE_SECRET` to actually place sandbox orders.

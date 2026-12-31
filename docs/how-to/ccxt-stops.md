# Stops and take-profits on each CCXT exchange

Exchanges take stops and take-profits in different ways, and ccxt does not hide the difference: a
request that is right on one exchange is refused on another, or is filled at once there.
[`CcxtBroker`](ccxt-adapter.md) knows how to write the request for each exchange below. Where no
request is right, it sends nothing: the strategy hears `REJECTED` in `on_order_update`, and
`on_error` gets the reason.

This page says which exchange takes what, why an order is refused, and what to do then.

!!! warning "The requests were checked, not the answers of the exchanges"
    Each request was built by the real ccxt classes, without a connection, and compared with the
    documentation of the exchange. No order was sent to a live exchange. The documentation of HTX
    could not be opened, nor that of the trailing stops of XT, so what is said of them here follows
    the code of ccxt. Before you rely on a stop, place a small one far from the market and look at it
    on the site of the exchange.

## What each order means

These are the same as in a backtest:

| Order | Sent as `"sell"`, triggers when the price | Sent as `"buy"`, triggers when the price |
|-------|------------------------------------|-----------------------------------|
| `stop_market`, `stop_limit` | falls to the trigger | rises to the trigger |
| `take_profit_market`, `take_profit_limit` | rises to the trigger | falls to the trigger |

`stop_market` and `take_profit_market` go to the market when they trigger. `stop_limit` and
`take_profit_limit` place a limit order.

## Which exchange takes what

- **all**: stops and take-profits, both kinds of each.
- **all but a market buy**: the same without the buys that go to the market.
- **limit**: `stop_limit` and `take_profit_limit`.
- **stops**: `stop_market` and `stop_limit`, no take-profits.
- **no**: every one of them is refused.
- **-**: ccxt has no such market there.

The notes:

- **last price**: the broker [compares the trigger with the last price](#the-price-is-past-the-trigger)
  before it sends the order.
- **5 % limit**: an order to the market goes out [with a limit price](#a-market-order-with-a-limit-price).
- **ccxt 4.5.90**: an older ccxt gets the request wrong, so the order is refused with it.

| Exchange | Spot | Contracts | Modify while it waits | Notes |
|----------|------|-----------|-----------------------|-------|
| `alpaca` | `stop_limit` | - | yes | last price |
| `apex` | - | all | no | 5 % limit; ccxt 4.5.20 |
| `aster` | all | all | yes |  |
| `backpack` | all | all | yes | last price |
| `bequant` | all | - | no |  |
| `binance` | all | all | on spot |  |
| `binancecoinm`, `binanceusdm` | - | all | no |  |
| `binanceus` | all | - | yes |  |
| `bingx` | all but a market buy | all | yes | last price on spot |
| `bit2me` | `stop_limit` | - | no | last price |
| `bitfinex` | stops | stops | yes |  |
| `bitget` | all but a market buy | all | yes | last price |
| `bitopro` | limit | - | no |  |
| `bitvavo` | all | - | yes |  |
| `blockchaincom` | stops | - | no | last price |
| `blofin` | - | all | yes | last price; to modify ccxt 4.6.0 |
| `bullish` | `stop_limit` | `stop_limit` | no | last price |
| `bybit`, `bybitid` | all | all | yes | last price on spot |
| `bybiteu` | all | - | yes | last price |
| `cex` | stops | - | no | last price |
| `coinbase` | limit | limit | no |  |
| `coinbaseexchange` | limit | - | yes |  |
| `coinbaseinternational` | `stop_limit` | all | yes | ccxt 4.5.90 |
| `cryptocom` | all | all | no |  |
| `deepcoin` | all but a market buy | all | no | last price |
| `deribit` | all | all | yes |  |
| `derive` | all | all | no | 5 % limit; ccxt 4.5.90 |
| `dydx` | - | all | no | 5 % limit |
| `extended` | - | all | no | 5 % limit |
| `foxbit` | stops | - | no | last price |
| `gate` | all but a market buy | all | on contracts | to modify ccxt 4.6.0 |
| `gateeu` | all but a market buy | - | no |  |
| `gemini` | `stop_limit` | `stop_limit` | yes | last price |
| `grvt` | - | all | yes |  |
| `hashkey` | no | stops | no | last price |
| `hitbtc` | all | all | no |  |
| `hollaex` | stops | - | yes | last price |
| `htx` | limit | all | no |  |
| `hyperliquid` | all | all | yes |  |
| `interactivebrokers` | stops | stops | yes | last price |
| `kraken` | all | - | yes |  |
| `krakenfutures` | - | all | yes |  |
| `kucoin` | all | all | no |  |
| `kucoinfutures` | - | all | no |  |
| `lighter` | all | all | yes | 5 % limit |
| `mexc` | no | all | no | ccxt 4.5.91 |
| `modetrade`, `woofipro` | - | stops | no | last price |
| `myokx` | all | - | yes |  |
| `nado` | all | all | no | 5 % limit |
| `ndax` | stops | - | no | last price |
| `okx`, `okxus` | all | all | yes |  |
| `pacifica` | stops | stops | no | last price |
| `paradex` | all | all | yes | to modify ccxt 4.6.0 |
| `phemex` | all | all | yes |  |
| `poloniex` | stops but a market buy | no | no | last price |
| `weex` | no | all | no | ccxt 4.5.90 |
| `whitebit` | stops but a market buy | `stop_market` | yes, on contracts a sell only | last price on contracts |
| `woo` | stops | stops | yes | last price |
| `xt` | no | all | no | last price |

These are not in ccxt 4.6.0 any more. With an older ccxt they take:

| Exchange | Spot | Contracts | Modify while it waits | Notes |
|----------|------|-----------|-----------------------|-------|
| `ascendex` | stops | stops | no | last price |
| `oxfun` | stops | stops | no | last price |
| `exmo` | `stop_market` | - | no | last price |
| `okcoin` | all | - | no |  |
| `bydfi` | - | all | no |  |

ccxt cannot cancel a single order on `bydfi`, only all orders of a symbol: `cancel_order` fails there.

The old names `gateio`, `huobi` and `coinbaseadvanced`, which ccxt had before 4.5.60, stand for `gate`,
`htx` and `coinbase`.

The broker needs ccxt 4.4.100 or newer, whatever the exchange. With an older one it refuses every stop
and take-profit.

## Why an order is refused

The text of the error names the exchange, the order and the reason. These are the reasons:

| Reason | Where |
|--------|-------|
| ccxt drops the trigger price, and the order would be filled at once | spot: `coincheck`, `coinone`, `independentreserve`, `luno`, `mexc`, `toobit`, `upbit`, `weex`, `xt`; contracts: `bitrue`, `bitstamp`, `mudrex`, `toobit`; `bitget` with a unified account |
| the exchange takes no conditional orders through its API | spot: `bithumb`, `bitrue`, `bitstamp`, `lbank`, `p2b`; `onetrading`, `polymarket` |
| ccxt has no request for it | `bittrade`, `hashkey` on spot, `poloniex` on contracts |
| no take-profit: ccxt sends it as a stop, and the exchange may wait for the wrong side | every exchange that takes only stops in the table |
| no order that goes to the market | every exchange that takes only the limit kinds in the table |
| the request with a limit price could not be confirmed | `exmo`, `whitebit` on contracts |
| a market buy is sized in money, and the amount is not known before the order triggers | spot: `bingx`, `bitget`, `deepcoin`, `gate`, `gateeu`, `poloniex`, `whitebit` |
| ccxt does not keep the trigger next to post-only, IOC or FOK | post-only: `binance`, `binanceus`, `htx`, `okcoin` on spot; IOC and FOK: `bitfinex`, `htx` on spot, `okcoin` |
| ccxt drops `reduceOnly`, or closes the position at once instead | contracts of `htx` and `coinbase` |
| conditional orders on options are not supported | every exchange |
| the request has not been checked | every exchange that is not on this page |

A stop has `reduceOnly` only if your `order_params` adds it. Without it a stop that triggers after the
position is gone opens one the other way, so cancel the stop when you leave the position.

## The price is past the trigger

Some exchanges are told the trigger price and nothing about the side. They look at the price of the
moment: a trigger below it waits for a fall, one above it for a rise. If the price has fallen to 94 and
your stop to sell at 95 arrives only now, such an exchange waits for a rise to 95 and leaves the
position open.

On the exchanges marked "last price" the broker looks first. It takes the last trade of its own stream
when that is not older than 5 seconds, and asks for the ticker otherwise. If the price is at the trigger
or past it, the order is refused. A strategy that has to leave the position in any case sends a market
order when it hears that:

```python
import lrvx


class Protected(lrvx.Strategy):
    stop_id = None

    def protect(self, trigger, qty):
        self.stop_id = self.stop_market("sell", trigger, qty)

    def on_order_update(self, ctx, event):
        if event.order_id == self.stop_id and event.status == "REJECTED" and ctx.is_long():
            self.market_sell(ctx.position)
```

The price can still move past the trigger between the check and the moment the order arrives.

## Which price the trigger is compared with

The broker leaves that to ccxt and the exchange: it may be the last trade or the mark price. Only on
`bitget` and `ndax` does the broker ask for the last trade. To choose, add the parameter of your exchange
in [`order_params`](ccxt-adapter.md#subclassing-per-exchange).

## A market order with a limit price

`apex`, `derive`, `dydx`, `extended`, `lighter` and `nado` want a price with an order that goes to the
market, and do not fill it at a worse one. The broker sends the trigger price 5 % worse: a stop to sell
at 100 is filled at 95 or better. If the market jumps further than that, the order is not filled, or not
completely, and the position stays open. On `hyperliquid` ccxt sets such a limit itself.

## Modify a stop that waits

`modify_order` changes a stop that has not triggered on the exchanges with "yes" in the table. The new
price is the trigger of a market kind and the limit price of a limit kind. Elsewhere the modify goes to
`on_error` and the order stays as it was: cancel it and place a new one. A trailing order cannot be
modified while it waits. A stop that has triggered is modified as the order it has placed.

On the exchanges marked "last price" the new trigger is compared with the price as well.

On `aster`, `backpack`, `coinbaseexchange`, `gemini`, `grvt` and `hollaex` ccxt cancels the old order and
places a new one. For a moment there is no stop on the exchange.

## Trailing stops

`trailing_stop_percent` follows the price at a distance in percent, `trailing_stop` at a distance in the
price. ccxt can send them here:

| Exchange | `trailing_stop_percent` | `trailing_stop` |
|----------|-------------------------|-----------------|
| contracts of `aster`, `binance`, `binancecoinm`, `binanceusdm`, `bydfi` | yes | no |
| contracts of `htx` | with `trailingTriggerPrice` from `order_params` | no |
| `kraken`, contracts of `bingx` | yes | yes |
| contracts of `hyperliquid` | ccxt 4.6.0 | ccxt 4.6.0 |
| `myokx`, `okx`, `okxus` | yes | ccxt 4.5.89 |
| contracts of `xt` | ccxt 4.5.74 | ccxt 4.5.74 |
| `bitfinex`, contracts of `deribit` | no | yes |

Everywhere else a trailing stop is refused.

## Send it your own way

If your `order_params` already names the trigger in the exchange's own words, such as `slTriggerPx`
on OKX, the order goes out with your params as before, and the broker does not add a second trigger.

If it names no trigger, the order has the one of the strategy. A price that is empty (`""` or `None`) or
zero names none. The same goes for params without `super().order_params()`, such as `{}` or
`{"timeInForce": "GTC"}`. What else the strategy asked for is not put back then: without `super()` the
order has no `reduceOnly`, `timeInForce` or `postOnly`, unless you return them.

A trailing stop works the same way: without a distance in your params it has the one of the strategy. If
you name the price of a stop in its place, such as `{"stopPrice": 95}`, your params go out as they are,
without a distance. Where ccxt would make a market order or a take-profit of them, the distance is added all
the same: on `cryptocom`, on `deribit` without a `type`, and with a `trigger` on contracts of `gate`. The
price at which the exchange starts to follow, such as `trailingTriggerPrice`, goes with a distance and does
not replace it.

Some params would make another order: ccxt drops the trigger or the limit price, sends a stop where you
asked for a take-profit, or does not read the name at all. The broker refuses such an order before it is
sent, whether the trigger has a name of the exchange or one of ccxt (`triggerPrice`, `stopLossPrice`,
`takeProfitPrice`). The error says what would have gone out and what to do instead. It does so on

- `alpaca`, `bitfinex`, `bithumb`, `bitstamp`, `bullish`, `coinbase`, `coinbaseinternational`,
  `coincheck`, `cryptocom`, `deribit`, `dydx`, `grvt`, `hyperliquid`, `interactivebrokers`,
  `krakenfutures`, `lbank`, `lighter`, `luno`, `mudrex`, `onetrading`, `p2b`, `pacifica`, `paradex` and
  `whitebit`;
- contracts of `gate`, `hashkey`, `toobit`, `weex` and `xt`;
- `poloniex` on spot.

On the others your params are not checked. A market take-profit on Deribit is one that is refused:

| `order_params` returns | On Deribit |
|------------------------|------------|
| `{"stopPrice": 105, "trigger_price": 105, "trigger": "last_price"}` | refused: ccxt would send a plain market order |
| the same with `"type": "take_market"` | sent as you wrote it |
| `{"stopPrice": 105, "trigger": "last_price"}` | sent: the broker adds the type and the trigger |

A few exchanges have an order that the broker cannot write from `stopPrice` alone, but that goes out if
you name its fields:

| Exchange | Order | `order_params` returns |
|----------|-------|------------------------|
| `bitstamp`, contracts | `stop_limit`, `take_profit_limit` | `stop_price`, `subtype` (`STOP_LOSS_LIMIT` or `TAKE_PROFIT_LIMIT`), `trigger` |
| `coincheck` | `stop_limit` | `stop_loss_rate` |
| `luno` | `stop_limit`, `take_profit_limit` | `stop_price`, `stop_direction` (`ABOVE` or `BELOW`) |
| `mudrex` | `stop_market` | `stopLossPrice`, `positionId`: the stop-loss of that position |
| `mudrex` | `take_profit_market` | `takeProfitPrice`, `positionId`: the take-profit of that position |
| `toobit`, contracts | `stop_limit` | `stopPrice`, `type` (`STOP`) |
| `toobit`, contracts | `stop_market` | `stopPrice`, `type` (`STOP`), `priceType` (`MARKET`) |

If your account holds a long and a short at once, return `{"hedged": True}` with the params of the broker:
a stop with `reduce_only` closes the position it is for, one without opens its own. A `posSide` or a
`positionSide` that you return stays as it is. The word works on contracts of `binance`, `binancecoinm`,
`binanceusdm`, `bingx`, `bitget`, `blofin`, `bybit`, `bybiteu`, `bybitid`, `deepcoin`, `kucoin`,
`kucoinfutures`, `mexc`, `myokx`, `okx`, `okxus`, `phemex`, `weex` and `xt`. On the others ccxt does not read
it: name the position in the exchange's own words there.

To place an order that the broker refuses, override the method that the error names and hand the answer of
the exchange to `_track_order`:

```python
from lrvx.ccxt import CcxtBroker


class MyBroker(CcxtBroker):
    async def _place_stop_market(self, sym, side, sig):
        params = self._params_of(sym, sig)
        params.pop("stopPrice")
        params["myExchangeTrigger"] = sig.trigger_price
        res = await self.exchange.create_order(sym, "market", side, sig.quantity, None, params)
        self._track_order(sym, sig, res)
```

An exchange that does not know a parameter may ignore it and fill the order at once. Try the request with
a small size first.

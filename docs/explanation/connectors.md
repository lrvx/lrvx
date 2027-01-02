# Connectors

lrvx ships native exchange connectors as part of the same repo. They live under [`connectors/`](https://github.com/lrvx/lrvx/tree/main/connectors) and build into a single `lrvx::connectors` static library that links against `lrvx::lrvx`.

The module is gated by `LRVX_BUILD_CONNECTORS` in CMake. It is **off** by default — backtest-only and research builds skip the dependency cost (OpenSSL, libcurl, zlib, plus ixwebsocket and simdjson via FetchContent at configure time).

## Adapters in tree

| Venue | Trades | BBO | Book | Orders |
|---|---|---|---|---|
| Bybit (V5) | ✓ | ✓ | ✓ | partial |
| Bitget (V2) | ✓ | ✓ | ✓ | partial |
| Hyperliquid | ✓ | ✓ | ✓ | ✓ |
| Polymarket | ✓ | ✓ | — | — |

"Partial" means orders are sent and cancelled, with gaps that matter for real money. Read [Known gaps in order handling](#known-gaps-in-order-handling) before you trade through Bybit, Bitget or Polymarket.

Hyperliquid goes beyond the four columns. Its connector covers the venue's whole API: a typed client for every request of the `/info` endpoint, every action of the `/exchange` endpoint under both of the venue's signing schemes, a websocket client with every feed, and a private user stream that turns the account's order updates and fills into order events. It is also the only connector that reads positions: `ClearinghouseState` on the info client, and the user stream's `onClearinghouseState` / `onSpotState` handlers. No connector turns venue positions into engine position events; the owner reconciles from them. [Trade on Hyperliquid from C++](../how-to/hyperliquid.md) shows each layer in use.

BBO means the connector reports a best bid and ask. For every venue that is the top of the book updates the connector publishes. Three of them can also subscribe the venue's own top-of-book stream next to the depth and publish it as `TOP_OF_BOOK` frames, which the depth book ignores and the strategy's touch and the cross-venue matrix follow: Hyperliquid's `bbo` next to `l2Book`, on by default (`subscribeBbo`), because the venue throttles `l2Book`; Bybit's `orderbook.1` and Bitget's `books1`, off by default (`subscribeBbo` on each config), because their depth streams are not throttled and the extra stream is an event per tick per symbol. A symbol whose configured depth already is the level-1 stream gets no second subscription. [The touch and the book](the-touch.md) has the whole model.

Each adapter sits under `connectors/src/<venue>/` with public headers under `connectors/include/lrvx-connectors/<venue>/`. The header layout uses the `lrvx-connectors/` prefix so consumers' include sites are stable across the repo move.

### Order-type and flag coverage

The "Orders" column above means "submit/cancel/replace exists," not "every `OrderType` and flag is supported." Coverage differs per venue. An order type or flag the connector does not support is rejected at submit time rather than sent as an approximation, except where [Known gaps](#known-gaps-in-order-handling) says otherwise:

- `TimeInForce` and reduce-only are serialized on Bybit, Bitget and Hyperliquid. Post-only maps to the venue's maker-only token (Bybit `PostOnly`, Bitget `post_only`, Hyperliquid `Alo`); `GTD` has no native equivalent on any of the three and is rejected rather than silently downgraded to `GTC`. Hyperliquid has no `FOK` either and rejects it the same way.
- On Bitget the position mode (`Bitget::Params::positionMode`, which has to match the account) decides how a direction is written. In one-way mode, the default, `side` is the side of the trade and `reduceOnly` goes out as `"reduceOnly":"YES"`. In hedge mode the venue's `side` names the position and `tradeSide` opens or closes it, so a `SELL` with `reduceOnly` goes out as `buy` + `close`, which closes a long. An order whose `holdSide` names the other position (a `BUY` without `reduceOnly` and `HoldSide::Short`) is refused. The private stream is read by the same rule: an event's `Order::side` is always the side of the trade, and in hedge mode its `reduceOnly` and `holdSide` flags say what the fill did to which position.
- Stop-market, stop-limit, take-profit-market and take-profit-limit route through Bitget's plan-order endpoint, Bybit's conditional-order fields on the regular order endpoint, and Hyperliquid's `trigger` order object (see [Hyperliquid executor](#hyperliquid-executor) below).
- A conditional order carries its execution price. Bitget's plan-order endpoint takes an order type of its own, so `STOP_LIMIT` and `TAKE_PROFIT_LIMIT` are sent as plan orders of type `limit` with the `price` field the strategy asked for; the market variants are sent as `market` with no price at all. A limit-typed conditional order with no limit price is rejected rather than downgraded to a stop-market, which would silently remove the bound on what it may fill at.
- Prices follow the simulator's tick rule ([order prices and the tick](#order-prices-and-the-tick) below): with the instrument's tick known, an off-tick limit price, trigger or trailing distance is refused before anything is sent, with the simulator's reason; an on-tick price is sent exactly. No executor rounds a price the strategy chose.
- `TRAILING_STOP` is native on Hyperliquid only, through the venue's `trailingStop` action (see [Hyperliquid executor](#hyperliquid-executor)). Bybit and Bitget reject it at submit time; Bybit's trailing stop lives on a different endpoint (`/v5/position/trading-stop`) than the rest of order submission, which that connector does not call. `ICEBERG` is rejected on all three CEX connectors, and Polymarket has no order-side concept of either.

A rejected order publishes `OrderEventStatus::REJECTED` on the venue's `OrderExecutionBus` with a reason string identifying the unsupported type or flag. Apart from the gaps listed below, it never reaches the exchange as a same-looking order with the unsupported part dropped.

### Changing a live order

`emit_modify(order_id, price, quantity)` of a strategy gives a live order a new price and size under the id it has. The price is the one the order works at: the trigger of a stop-market or take-profit-market order, the limit of any other. `replaceOrder(oldId, newOrder)` of an executor can give it a new id as well; the id of another order is refused. Symbol, side, type, time in force and flags stay those of the order, except that `replaceOrder` on Hyperliquid takes them from `newOrder`.

| | Bybit | Bitget | Hyperliquid |
|---|---|---|---|
| At the venue | the order itself gets the new price and size | the order is cancelled, and a new one is placed | the order is cancelled, and a new one is placed |
| A new size of 2 when 0.3 is filled | 2 more can fill; the venue is sent 2.3, its size of an order counts the fills | 2 more can fill | 2 more can fill |
| Place in the queue | the venue decides | that of a new order | that of a new order |
| A second change before the first is answered | sent | sent | `REPLACE_REJECTED`, nothing is sent |
| A stop or a take-profit | its trigger, limit and size can change | not supported, see the [known gaps](#known-gaps-in-order-handling) | `REPLACE_REJECTED`: cancel it and submit a new one |

The new size is what is left to fill, as in the simulator and in `CcxtBroker`. In the `newOrder` of `REPLACED` that is `quantity - filledQuantity`: 2.3 - 0.3 on Bybit, where the order goes on with its fills, 2 - 0 on the other two, where it is a new one. A size that is not positive is refused: cancel the order instead.

On Bybit a fill can come while the change is on its way. It counts toward the new size, as in the [simulator](../how-to/order-replace-flow.md): if the order of the example trades 0.2 more before the venue has the change, 1.8 is left of the 2. The order never fills more than was asked for.

A stop-market or take-profit-market order on Bybit is sent its trigger with every change. A stop-limit or take-profit-limit is sent one from the first `replaceOrder` that asks for another trigger until the order triggers. From then on the limit and the size can still change, and a trigger goes out only if it is neither the one that the order has nor the one asked for last: it is for the venue to refuse. Whether the order has triggered is known from the private stream. If another order takes the new id while the amend is on its way, the order changes under its old id, which `newOrder` of `REPLACED` then has.

The strategy hears the same on all three:

- `REPLACED` once, when the venue has carried the change out, or `REPLACE_REJECTED` when it has not. An order that Bitget or Hyperliquid cancelled for its replacement is not published as `CANCELED`.
- Each fill once. A fill of the first order that comes late is published under its id as `PARTIALLY_FILLED`.
- A cancel sent while a change is on its way is about the order that is left in the end.
- A cancel or a change of an order that has been replaced under another id is refused here with `unknown_order`.

When an answer of Bitget or Hyperliquid is lost, the executor asks the venue about the new order, and the outcome is published once it is known. On Bybit an order can be over by the time the amend is answered: `REPLACE_REJECTED` follows its end.

Give the Bybit or Bitget connector the tracker of the executor with `setOrderTracker()`. Without it the private stream publishes what the venue says as it is: the end of an order that Bitget replaced comes as `CANCELED`. The Bybit executor does not know of any fill then, and sends a new size as the size of the whole order: 1.7 is left to fill in the example, not 2. On Hyperliquid the user stream needs the tracker and the [ledger](#hyperliquid-fills-one-execution-two-reports) of the executor.

### Known gaps in order handling

**Bitget**

- The private stream carries regular orders only, so nothing reports what a conditional order or a position TP/SL did after the venue took it. The tracker entry of a conditional order stays live until the order is cancelled through the executor. If the venue does not cancel it, or the answer is lost, the executor looks the order up in `orders-plan-history`. An order that has triggered or has failed to trigger is over: the cancel is `REJECTED` with that as the reason, and with the id of the order the venue placed if it gives one. An order that was cancelled already counts as cancelled by this request. While the history does not show the order, it stays live and can be cancelled again.
- `cancelOrder` of a position TP/SL goes to the endpoint of regular orders, which does not know it. Cancel it at the venue.
- A change of a conditional order goes to the endpoint of regular orders too, which does not know it. Cancel the order and submit a new one.
- A cancel report that counts a fill which was not published, and gives no price for it, is published as `CANCELED` without that fill. The log has a warning with the quantity. Compare the position with the venue's after one.

**Bybit**

- Hedge mode is not supported: `positionIdx` is never sent.
- An execution that is not a trade (`BustTrade` of a liquidation, `AdlTrade`, `Settle`) is published as `SUBMITTED` and moves no position. Compare the position with the venue's after one.
- An order this engine did not place (placed by hand, by another program, or by the venue in a liquidation) is published only when its `orderLinkId` or the venue's order id is a number. On contracts the venue's id is a UUID, so such an order and its fills are skipped with a warning. Compare the position with the venue's.
- A spot stop is sent without `orderFilter`, the field that [marks a spot order as conditional](https://bybit-exchange.github.io/docs/v5/order/create-order) (`StopOrder`; the default is `Order`). What the venue does with it has not been tried.
- Inverse contracts and a book depth of 1000 are refused by the config check.
- An amend whose answer is lost (a timeout, a reset connection) is published as `REPLACE_REJECTED`, although the venue may have applied it. Check the order at the venue before amending it again.

**Bybit and Bitget**

- An order whose answer was lost and that has already filled or ended when the executor asks the venue about it stays open in the tracker. The executor takes only the venue's order id from that answer; the fills and the end come from the private stream alone. If the stream was down at the time, check the order at the venue.
- Two replaces of one order that are on their way at the same time are recorded in the order their answers come. `CurlTransport` sends one request at a time, so by default that is the order in which the venue carried them out. With `CurlDispatchConfig::senderThreads` above 1, or a transport of your own that sends in parallel, it may not be, and the tracker then keeps the wrong one: on Bybit the older size, on Bitget the venue's id of an order that is already cancelled. In that case wait for the answer to a replace before sending the next one.
- A quantity is sent with six decimals. An instrument with a finer size step gets a rounded quantity.
- The `closePosition` order flag is ignored.

**Polymarket**

- `PolymarketOrderExecutor` is a separate class, not an engine executor. It has its own `buy`, `sell`, `limitBuy`, `limitSell` and `cancel` calls, takes no `Order`, `TimeInForce` or reduce-only, and publishes nothing on an `OrderExecutionBus`.
- It signs V1 orders, and the venue [stopped accepting those](https://docs.polymarket.com/v2-migration) on 28 April 2026. Use the connector for market data only.

### Order prices and the tick

Each connector reads the instrument metadata of its configured symbols from the venue's public endpoint at `start()`, before the socket opens, and registers every symbol with the venue's tick and `tickSizeKnown = true`:

| Venue | Endpoint | Tick | Size step |
|---|---|---|---|
| Bybit | `GET /v5/market/instruments-info?category=<spot\|linear\|inverse\|option>&symbol=<s>` ([docs](https://bybit-exchange.github.io/docs/v5/market/instrument)) | `priceFilter.tickSize` | `lotSizeFilter.qtyStep` (spot: `basePrecision`) |
| Bitget | `GET /api/v2/mix/market/contracts?productType=<type>&symbol=<s>` ([docs](https://www.bitget.com/api-doc/contract/market/Get-All-Symbols-Contracts)); spot `GET /api/v2/spot/public/symbols?symbol=<s>` ([docs](https://www.bitget.com/api-doc/spot/market/Get-Symbols)) | `priceEndStep` x 10^-`pricePlace`; spot 10^-`pricePrecision` | `sizeMultiplier`; spot 10^-`quantityPrecision` |
| Hyperliquid | `POST /info {"type":"meta"}` ([docs](https://hyperliquid.gitbook.io/hyperliquid-docs/for-developers/api/tick-and-lot-size)) | 10^-(6 - `szDecimals`), the finest increment a perp accepts | 10^-`szDecimals` |
| Polymarket | `GET /tick-size?token_id=<id>` ([docs](https://docs.polymarket.com/api-reference/market-data/get-tick-size)) | `minimum_tick_size` | 0.01, a documented constant ([docs](https://docs.polymarket.com/developers/CLOB/orders/create-order)) |

The base URL is `<Config>::instrumentInfoUrl` (the venue's public REST host by default; empty skips the load) and the request goes through `<Config>::instrumentFetch` (libcurl by default), so a test answers with a recorded body. The size step goes into the registry entry as `SymbolInfo::lotSize` under the rule the tick follows: an entry that declares no lot takes the venue's (`SymbolRegistry::applyVenueLot`), one that declares a different lot keeps it, and the disagreement is logged as an error and kept in `instrumentInfoError()`, naming both lots, in the same per-symbol entry a tick disagreement uses. No Polymarket endpoint publishes a size step per market: the CLOB documentation gives two size decimals at every tick size (the Size decimals column under "Calculate the Order Amounts"), so a token whose tick was read gets a lot of 0.01 (`instrument_info::kPolymarketSizeStep`), including one whose tick first arrives in a `tick_size_change` message. The smallest order a market takes (`min_order_size` on `GET /book`) is a separate rule and is not read. The connector also exposes the venue's values through `instrumentSpec(symbol)`.

With the lot in the registry, the Bybit, Bitget and Hyperliquid executors refuse an order whose quantity is not a whole number of it locally, with `REJECTED` and `quantity_off_lot` (a modify with `REPLACE_REJECTED`), the reason a backtest and paper mode give, so the same order is refused alike in all three. Hyperliquid sends the quantity as given; Bybit and Bitget write it with six decimals, which rounds a finer one.

Hyperliquid's rule is its own documentation's: a size has at most `szDecimals` decimals, and "if `szDecimals = 3` then `1.001` is a valid size but `1.0001` is not" ([docs](https://hyperliquid.gitbook.io/hyperliquid-docs/for-developers/api/tick-and-lot-size)). The venue does not accept such a size, so the executor does not send a truncated one in its place: a size that is not a whole number of 10^-`szDecimals`, as the executor read it from `meta`, is refused with `quantity_off_lot`, and so is one off the lot the registry entry holds (the venue's step as the connector applied it, or a coarser one the caller declared).

Bybit reads the `qty` of a spot market buy as quote currency unless the request says otherwise ("Spot: Market Buy order by value by default", [docs](https://bybit-exchange.github.io/docs/v5/order/create-order)). `Order::quantity` is base asset throughout the engine and the lot it is checked against is the base step, so the Bybit executor sends `"marketUnit":"baseCoin"` on every spot market order, the conditional ones included.

With the tick in the registry, the executor applies the rule the simulator applies (`execution/order_price_rule.h`): a limit price, trigger price or trailing distance that is not a whole number of ticks is refused locally with `REJECTED` and the simulator's reason — `price_off_tick`, `trigger_off_tick`, `trailing_offset_off_tick` — and a modify with `REPLACE_REJECTED`; the same order, strategy and data are refused alike in a backtest, in paper mode and live. An on-tick price is sent as its exact decimal: Bybit and Bitget's regular endpoints with at least six fractional digits (the form they always had), Bitget's plan and position TP/SL endpoints and Hyperliquid with trailing zeros dropped. No price the strategy chose is rounded, so none is ever moved to one better for it.

Hyperliquid has no fixed tick: a price has at most five significant figures and at most 6 - `szDecimals` decimals on a perp (8 - `szDecimals` on a spot pair), and an integer is always accepted. The registry holds the finest increment, so a backtest refuses what the venue refuses on decimals; the executor checks the significant-figure half itself and refuses a limit or trigger price off that grid with the same reasons. A price the executor computes — the IOC limit of a `MARKET` order, the limit of a market trigger — only bounds the fill, and is moved onto the grid on the side worse for the order's owner (up for a buy, down for a sell), as the simulator snaps the prices it computes.

When the load fails — the venue is unreachable, answers an error, or does not list the symbol — `start()` still goes on, because market data is worth having, and the failure is logged at error level and kept in `instrumentInfoError()`. After a request that gets no answer the connector asks for no more, so an unreachable venue costs `start()` one timeout, not one per symbol; a venue that answers with a refusal has its own message reported. The symbol is registered with its tick **unknown**: the registry's 0.01 placeholder is used for its book only, and no order price on it is checked or rounded; it is sent exactly as given, the venue applies its own rule, and its refusal reaches the strategy as an event. A symbol registered before `start()` — the usual order, since strategies are built from its id — keeps its id and entry, and the venue's tick is written into that entry (`SymbolRegistry::applyVenueTick`) when the entry's tick was not declared: no `tickSizeKnown` and the 0.01 default. A strategy built before `start()` rebuilds that symbol's book on the venue's tick at its next event. A tick the caller declared is kept: the same value needs nothing, and a different one is logged at error level and reported in `instrumentInfoError()` with both values, and orders on the symbol are checked against the declared tick. The caller's declaration wins because it may be deliberate (a product whose increment the caller knows better, or a test of the refusal path), and silently replacing it would be worse than saying so. So when `start()` returns, every configured symbol carries the venue's tick, or `instrumentInfoError()` says why not. `instrumentInfoError()` is the state now, not a log: it holds at most one entry per symbol for a tick that could not be read and one for a declared tick that disagrees with the venue's, each as `<symbol>: <text>`, joined with `; `. A symbol's "could not read" entry goes when the venue supplies its tick later; a conflict entry is rewritten with the venue's current tick when that changes and goes when the venue's tick equals the declared one.

Polymarket changes a market's tick while it trades, to a finer one as the price nears 0 or 1 and back, and says so with a `tick_size_change` message on the public market channel ([docs](https://docs.polymarket.com/developers/CLOB/websocket/market-channel)): `{"event_type":"tick_size_change","market":"0x..","asset_id":"<token>","old_tick_size":"0.01","new_tick_size":"0.001","timestamp":"<ms>"}`. The connector follows it. `new_tick_size` is read from its text, so 0.001 is exact; `instrumentSpec(token)` reports it, and the registry entry takes it through the same `applyVenueTick` call `start()` makes. Orders on the token are checked against the new tick from then on, and a strategy rebuilds the token's book on it at its next event: the book restarts empty and the venue's next `book` snapshot fills it. A tick the caller declared is still the caller's, including one that equalled the venue's tick at `start()`: it is kept, and the disagreement is logged at error level and reported in `instrumentInfoError()` with both values. A token whose tick `start()` could not read takes the tick from this message, and its entry leaves `instrumentInfoError()`. A message for a token the connector was not configured with, or with no positive `new_tick_size`, changes nothing.

### Refusals reach the strategy

A request the venue refuses, or that never reaches it (a transport error, an answer that is not the venue's shape), publishes an event carrying the venue's own error text; none ends in a log line alone:

- a submit, or a Bitget position TP/SL: `REJECTED`. A submit whose answer was lost after the request left is not refused, because the venue may hold the order: see [An order whose answer was lost](#an-order-whose-answer-was-lost) for Bybit and Bitget, and the Hyperliquid executor below;
- a cancel: `REJECTED` on the order the cancel targeted, reason `cancel rejected: <text>` — the simulator's convention for a cancel it cannot carry out; the tracker keeps the order live, because it still is (a stop of Bitget can turn out to be over, see the [known gaps](#known-gaps-in-order-handling)). A cancel of an id the tracker does not have is refused without being sent, reason `cancel rejected: unknown_order`;
- a replace (Bybit amend, Bitget modify and position TP/SL modify, Hyperliquid modify): `REPLACE_REJECTED` with the order that stays live as `order` and the refused replacement as `newOrder`. The reason is `unknown_order` when the tracker does not have the old id, and on Bybit and Hyperliquid also when the order has got another id since: the venue would change it under that one. On Hyperliquid a modify whose answer was lost after the request left is not refused before the venue was asked: see the executor below.

Hyperliquid answers HTTP 200 whatever happens, and a cancel or modify can carry `"status":"ok"` with a per-order `{"error":...}`; that is a refusal too. Two paths carry no order to report against and stay log lines: a stand-alone `setLeverage` (Hyperliquid's takes a result callback) and a Hyperliquid `placePosTpsl` given neither trigger.

### An order whose answer was lost

The Bybit and Bitget executors enter an order in the `OrderTracker` right before it is sent, so it can be cancelled or replaced before the venue has answered: such a request names it by its client order id. The venue's own order id is added when the answer, or the private stream, brings it.

An answer may never come: a timeout, a reset connection, an HTTP 408 or 5xx, a body that is not the venue's shape, or a code with which the venue says it does not know the outcome (Bybit `10000`, `10016`, `170001`, `170007`, `170032`, `170146`, `170234`; Bitget `40010`, `40015`, `40725`, `45001`). The order may be working, so no `REJECTED` is published. It stays open, and the executor asks the venue about it by its client order id after 1, 2, 4, 8 and 16 seconds, then once a minute:

- the venue has it: its order id goes to the tracker. The fills and the end of the order come only from the private stream;
- the venue has no such order: `REJECTED`, reason `the venue has no such order: <what happened to the answer>`. That is said only once the venue can no longer accept the request: a question asked less than 12 seconds after the submit on Bybit, or 31 on Bitget, does not settle it;
- no answer, or one that says neither: the executor keeps asking, and logs an error after the fifth question.

The questions stop when the private stream reports the order or it is cancelled. They count against the rate limit like any other request. An error that proves the request never left the process (`request not sent: …`, for example a refused connection) is a refusal and is published at once.

`setLostOrderTiming()` on either executor changes these times.

**Give the tracker to the connector as well as to the executor.** `BybitExchangeConnector::setOrderTracker()` and `BitgetExchangeConnector::setOrderTracker()`, called before `start()`, let the private stream record fills and ends of orders, whether they come before the answer to a request or after it:

```cpp
OrderTracker tracker;
BybitOrderExecutor executor(std::move(client), &registry, &tracker);
connector->setOrderTracker(&tracker);
```

Without it nothing tells the tracker that an order has filled. It counts every order as live, and once it is full (4096 orders by default) the executor refuses new ones with `REJECTED`. An `OrderId` that is still in the tracker cannot be used again, except the id of a rejected order.

### Hyperliquid executor

`HyperliquidOrderExecutorT` sends every action to the `/exchange` endpoint as a signed L1 action.

It has two kinds of constructor. The one for new code takes a ready `hl::ExchangeClient` and `hl::InfoClient` plus `HyperliquidExecutorOptions`, so the embedding program picks the transport (HTTPS, or the websocket's post channel) and the signer (see [Hyperliquid signing](#hyperliquid-signing)). The older constructors take a REST URL and a private key, build an HTTPS transport and sign through `hl_signerd`. The REST URL is the `/exchange` endpoint or the API base without a path; either way the asset map is read from `/info` on the same base, so a testnet URL reads the testnet's numbering. Their `accountAddress` argument names the account for the venue queries described below.

- Time in force: `GTC` is `Gtc`, `IOC` is `Ioc`, and `POST_ONLY` or `flags.postOnly` is `Alo` (post-only), all on HL's `limit` order object. HL has no FOK or `GTD` tif, so those are rejected.
- HL has no market-order primitive. A `MARKET` order goes out as an IOC limit at `order.price`, and the caller sets that price with `marketPriceWithSlippage(reference, side, slippage)`. It moves the reference by the slippage toward the aggressive side and rounds to 5 significant figures, the same computation as `market_open` in the official SDK (whose default slippage is 0.05), except that a price of 100000 or more is rounded to an integer. A market order without a price is rejected, not sent at zero.
- `STOP_MARKET`, `STOP_LIMIT`, `TAKE_PROFIT_MARKET` and `TAKE_PROFIT_LIMIT` use HL's `trigger` order object: `order.triggerPrice` is the `triggerPx`, and `tpsl` is `sl` for the stops and `tp` for the take-profits. The limit variants carry `order.price` and are rejected without one. The market variants carry a limit price derived from the trigger, 10% to the aggressive side, which is HL's slippage for market TP/SL. An accepted trigger order is published as `SUBMITTED` and then `PENDING_TRIGGER`, and `cancelOrder` cancels it like any other order.
- `TRAILING_STOP` goes out as HL's `trailingStop` action: a retracement of `order.trailingOffset` in price, or of `order.trailingCallbackRate` basis points when the offset is zero (exactly one must be set), activated at `order.triggerPrice` when that is set. It is published `SUBMITTED`, then `PENDING_TRIGGER`. The action carries no cloid, so the executor binds the order to the oid in the answer. `ICEBERG` has no HL primitive and is rejected.
- `submitOrders` sends several orders, of any symbols, in one signed action and publishes each as if it had been sent alone. Trigger and trailing-stop orders cannot be batched and are rejected individually; the rest of the batch still goes out. `cancelOrders` batches cancels the same way; cancels of trigger orders (a fast cancel cannot reach them) and cancels by cloid go in actions of their own.
- `updateIsolatedMargin`, `scheduleCancel` (the venue's dead man's switch), `submitTwap` and `cancelTwap` send the matching actions and report through a callback. TWAP slices are executed by the venue and their fills reach the user stream, not the executor.
- `placePosTpsl(symbol, positionSide, slTrigger, tpTrigger, qty, slLocalId, tpLocalId)` sends a position's stop-loss and take-profit as reduce-only market trigger orders in one `order` action with grouping `positionTpsl`, so the venue ties both legs to the position. A zero trigger skips that leg and the size must be positive. If the two triggers are on the wrong sides of each other, or either leg cannot be built, the whole group is rejected. Each leg is tracked and published under its own local id.
- `setLeverage(symbol, leverage, isCross, onResult)` sends the `updateLeverage` action. The callback receives the venue's answer, a transport error, or the reason the request was refused locally. Cross leverage (`isCross = true`) is refused locally on a perp whose `meta` entry rules out cross margin: `marginMode` `"noCross"` (isolated only) or `"strictIsolated"` (isolated only, and margin cannot be removed from an open position), or the deprecated `onlyIsolated`, which stands for either. Most builder-dex perps are such coins. The reason names the coin and the member.
- A size is sent as its exact decimal. One that is not a whole number of 10^-`szDecimals`, or of the lot the registry entry holds, is rejected with `quantity_off_lot` and nothing is sent; it is never truncated. A size that is not positive is rejected. Prices have at most 5 significant figures and at most `6 - szDecimals` decimals on a perp, `8 - szDecimals` on a spot pair; an integer price is always valid.
- The executor trades three asset classes, each with its own numbering and metadata, and `HyperliquidExecutorOptions::assetClasses` says which ones (`perp`, `builderPerp`, `spot`; the default is `perp` only, `HyperliquidAssetClasses::all()` enables every one). The registry entry's `symbol` names the class by its spelling:

    | Class | Symbol | Asset number | Read from |
    |---|---|---|---|
    | perp of the first dex | the coin as `meta` names it, without `/`, `:`, `@` or `#`: `BTC` | its index in `meta`'s universe | `meta` |
    | perp of a builder-deployed dex | the coin with its dex prefix: `xyz:XYZ100` | 100000 + 10000 x the dex's index in `perpDexs` + the coin's index in its dex's universe | `perpDexs` and `allPerpMetas` |
    | spot pair | the pair's coin as `spotMeta` names it (`PURR/USDC`, `@107`), or `BASE/QUOTE` in token names (`HYPE/USDC`, resolved to `@107` on mainnet) | 10000 + the pair's `index` | `spotMeta` |

    A `BASE/QUOTE` spelling that matches more than one pair is refused; the pair's coin always works. A spot size follows the base token's `szDecimals`. A name starting with `#` is an outcome side, which the executor does not trade. A symbol of a class that is not enabled is refused without a request.
- The asset maps are read through the `/info` endpoint on the same host as the executor's `/exchange` URL, so an executor on the test network reads that network's numbering. The two clients must agree: when their URLs name different hosts, or the mainnet host (`api.hyperliquid.xyz`) while the exchange client signs for the testnet, or the testnet host (`api.hyperliquid-testnet.xyz`) while it signs for mainnet, the executor reads no asset map and refuses every call with that reason, logged once at construction. Otherwise the maps are read with one request per enabled class (two for builder-dex perps), all sent before the constructor waits, up to 15 s for all of them. Each class loads and fails on its own. Until a class is loaded, every call that names one of its symbols (orders, batches, cancels, TP/SL, leverage, isolated margin, TWAP) is refused with the class and its last failure in the reason. Each refused call also starts a new fetch of that class, at most once every 2 s, and does not wait for it; the answer loads the map for the calls that follow. `assetsLoaded()` says whether every enabled class is there, `assetsLoaded(HyperliquidAssetClass)` and `assetLoadError(HyperliquidAssetClass)` answer per class.
- The venue takes fewer actions on a spot pair than on a perp. The executor refuses these locally, with the venue's own text (recorded on testnet) in the reason: a reduce-only order, batch leg, modify or TWAP (`Reduce-only is invalid for spot trading.`); a trigger order and `placePosTpsl` (`Placing trigger orders is not enabled on spot trading yet.`); `TRAILING_STOP` (`Placing trailing stop orders is not enabled on spot trading yet.`); `setLeverage` and `updateIsolatedMargin` (`Spot not supported`). Limit and market orders, batches, cancels, modifies and TWAPs go out as on a perp.
- A coin whose `meta` entry has `isDelisted` takes no new order: `submitOrder`, each leg of `submitOrders`, `placePosTpsl`, `replaceOrder` and `submitTwap` are refused locally with a reason naming the coin as delisted. Cancels of orders already resting on it (`cancelOrder`, `cancelOrders`, `cancelTwap`) still go out, and so do `setLeverage` and `updateIsolatedMargin`. Delisted coins stay in `meta` and keep their index, so they are common in a recorded answer: every coin of some builder dexes is delisted.
- Each action takes its nonce from `hl::nextNonceMs()`, which returns the wall clock in milliseconds bumped past the last value handed out in the process. Two actions signed in the same millisecond never share a nonce.
- With a vault address configured, every signed action of the executor carries it in both the signature and the request body. Without one, neither does.
- `HyperliquidExecutorOptions` adds what the older constructors could not express: `expiresAfter` (every action carries an expiry, and the venue refuses one that waited in a queue longer instead of executing it late), a `builder` fee on every `order` action (`submitOrder`, `submitOrders`, `placePosTpsl`; the venue caps the fee, in tenths of a basis point, at 100 (0.1%) on a perp and 1000 (1%) on a spot pair, and an order whose class the fee exceeds is refused locally while the others still go out), an order `priorityRate` where the venue allows one, and `fastCancel` (on by default; never used for trigger orders, which a fast cancel cannot reach).
- `replaceOrder` sends HL's `modify` action addressed by the venue's order id, or by the cloid when the venue acknowledged the order without one. With neither known, the replacement is rejected. HL's `modify` without `always_place` takes a non-trigger order only, with tif `Alo` or a `Gtc` that would not execute, which the venue overrides to `Alo`; this connector does not send `always_place`, which would place the new order even when the cancel of the old one failed, so a trigger order is replaced by cancelling it and submitting a new one, and `replaceOrder` rejects a trigger order before anything is sent. The venue gives the replacement a new oid, which the answer does not carry, and keeps the cloid on it: the old oid reads `canceled`, `openOrders` lists the new oid under the cloid, and a `cancelByCloid` with that cloid cancels the replacement (observed on testnet), while `orderStatus` by the cloid still returns the old, canceled order until the replacement's own status changes. The replacement is never given the old oid. Until its oid is known it is cancelled by cloid; the user stream binds the oid when it reports the replacement, and otherwise the executor reads `openOrders` for the entry under the cloid (with `HyperliquidExecutorOptions::accountAddress` or `vaultAddress` set) and gives that oid to the tracker. A modify the venue carries out ends the old order with exactly one `REPLACED` whose `newOrder` is the replacement (`onOrderReplaced(old, new)`, as the simulator reports a replace). The replace commits in the ledger on whichever thread learns of it first: the executor's on the modify's answer, or the user stream's when it binds the replacement's new oid from the venue's frame, which often comes first. At that moment the ledger claims `REPLACED` as the old order's terminal status and holds the event for one publisher (`HyperliquidOrderLedger::takeReplace`); the door that committed publishes it under the old order's turn, the stream before anything else of the frame, the executor while it also holds the replacement's turn, so the `REPLACED` reaches the bus ahead of every event of the replacement. When no `SUBMITTED` of the old order went out before (its answer was lost and neither door had reported it), a `SUBMITTED` is published just ahead of the `REPLACED`: the venue had the order. The same door records the replace in the tracker before it publishes, so a listener can cancel the replacement as soon as it hears `REPLACED`; the replacement's `ACCEPTED` and fills come from the user stream. Neither door publishes a `SUBMITTED` of the replacement: the replace is reported on the old order, so the ledger counts the replacement's `SUBMITTED` as claimed when the replacement takes over the cloid, and its sequence starts with `ACCEPTED` or its fills. The replacement keeps the engine order id of the order or takes a new one; the id of another order is refused locally with `REPLACE_REJECTED`. Under the same id the tracker's entry starts anew with the replacement, and the ledger still tells the two orders apart. A `replaceOrder` naming an order the tracker does not know, or one that a modify has replaced under another id, is `REPLACE_REJECTED` on that id with reason `unknown_order`, as in a backtest.
- A modify whose answer was lost after the request left stays in flight, because the venue may have carried it out. The user stream settles it when it reports the replacement. The executor asks as well, after each wait of `venueQueryBackoff`: `orderStatus` of the old order and, when that reads `canceled`, `openOrders` and `orderStatus` by the cloid for a replacement under another oid. A replacement found is published as `REPLACED`, followed by what its status says when it has already ended. An old order that was filled or rejected, or that the venue does not know, is `REPLACE_REJECTED` at once. One that is still open, or canceled with no replacement in sight, is asked about again and is `REPLACE_REJECTED` after the last attempt, followed by `CANCELED` when it was canceled. When the last attempt got no usable answer, or neither `accountAddress` nor `vaultAddress` is set, an error is logged and the modify stays in flight until the user stream reports the replacement, which is `REPLACED`, or the end of the old order alone, which is `REPLACE_REJECTED`. Meanwhile a cancel of the old order goes by cloid, which names whichever of the two is live: once it is confirmed, the tracker marks the one that is left as canceled when the modify is settled. A cancel of a replacement that has a new id is refused with a reason that says to wait for `REPLACED`.
- With `HyperliquidExecutorOptions::vaultAddress` empty, actions are for the account the signer acts for: for an API wallet, its master account. `accountAddress` names that account for the venue queries the executor makes about its own orders (`orderStatus` and `openOrders` after a lost answer, `openOrders` for a replacement's oid), which go out for the vault when one is set; with neither, they are not made. `venueQueryBackoff` sets the waits before each attempt (by default 0.5, 1, 2, 4 and 8 s); after the last one an error is logged and the order is left as it is, except a modify the venue shows no trace of, which is `REPLACE_REJECTED`.
- Every order enters the tracker right before it is sent and gets its oid from the answer, so `cancelOrder` and `replaceOrder` work before the venue has answered: the request then goes by cloid. A refused order stays in the tracker as `REJECTED`. An order the tracker cannot take, because it is full of live orders or already has the id, is `REJECTED` without being sent. Give the user stream the same tracker: without it nothing tells the tracker that a resting order has filled, and it fills up with orders it counts as live. The id of a `REJECTED` order can be used again: a late answer, frame or fill about the rejected order is told apart by its cloid and does not touch the new one.
- A submit whose answer was lost after the request left stays pending: `cancelOrder` reaches it by cloid, the user stream may publish for it, and the executor asks `orderStatus` by cloid. `unknownOid` publishes `REJECTED` alone (the order never reached the venue); a rejected status publishes `SUBMITTED`, then `REJECTED`; any other status binds the oid, gives it to the tracker and publishes `SUBMITTED`, then what the status says (`PENDING_TRIGGER`, `TRIGGERED`, `CANCELED`, or for `filled` the order's filled size without a fill, since `orderStatus` carries no price). An order replaced meanwhile ends with its `REPLACED` instead. An answer whose oid is not the order's is not applied to it: an oid bound to another order (a modify's replacement), or one the order refuses because a modify of it was given up while it had an oid (the venue can have issued it only for that modify). The executor stops asking by the cloid, since the venue keeps naming that order under it. When the order has an oid of its own bound in the ledger (from the user stream, or from before a modify of it was given up), the executor asks `orderStatus` by that oid instead, with the same backoff, and settles the order from that answer as above; an answer that does not describe that oid (`unknownOid` included) settles nothing, and a replace committed meanwhile ends the order with its `REPLACED`. When the order has no oid of its own, the executor logs an error naming the oid, publishes nothing and tells the tracker nothing; the order stays pending until the user stream's reports of its own oid or a cancel settle it. A transport error reported before the transport's `post()` returned (the websocket post channel not connected or full, the HTTPS transport stopped or its queue full) proves the request never left and is `REJECTED` at once. A trailing stop carries no cloid on the wire, so one whose answer was lost cannot be asked about or cancelled: an error is logged and it stays pending in the tracker.
- The executor and the user stream both publish status events for an order, and each claims an event in the shared ledger first (`HyperliquidOrderLedger::claimStatus`): at most one terminal status goes out per order, `SUBMITTED` never after the stream's `ACCEPTED`, `ACCEPTED` never after `PENDING_TRIGGER`, and a refusal is not published twice. Claiming and publishing are two steps, so each door does both while it holds the order's turn in the ledger (`HyperliquidOrderLedger::turn`): what one door claims and publishes for a report, a fill's increment included, goes out before or after the other door's events of the same order, never between them, and the bus shows an order's events in the order they were claimed. A door waits for the other's turn at most 100 ms (the ledger's `turnWait`), because the holder may be blocked publishing on a bus whose consumer is the waiting thread; past it, the events go out without the turn and a warning is logged. That bound does not make a full bus safe: a publish on a full bus waits until every required consumer makes room, so a bus consumer that calls back into the executor (or destroys it) from inside its callback while the bus is full can block for good. The call may publish and wait for room only that consumer can make, or wait for a thread that is itself blocked publishing, and past the turn's wait it publishes anyway. Consumers must not block on the executor from inside a callback when the bus can fill, or the bus must be sized for the largest burst the executor and the user stream can publish. Whichever door speaks first, every order the venue had starts its sequence with exactly one `SUBMITTED`: each door claims `SUBMITTED` before its first event of the order and publishes it first when the claim succeeds, and the other door's `SUBMITTED` is then refused. That includes an answer that fills or rejects the order on arrival: the executor publishes `SUBMITTED`, then the fill or the rejection. An order the venue never had (refused locally, never sent, a whole action the venue refused) is `REJECTED` alone. A refused request about an order (`REPLACE_REJECTED`, `REJECTED_RATE_LIMIT`) does not count as its first word: while the order's answer is lost such a refusal can come before either door has heard of the order, and the order's `SUBMITTED` still follows when one does. A refused replace is `REPLACE_REJECTED` even when the order has ended meanwhile, so each replace gets one outcome, `REPLACED` or `REPLACE_REJECTED`. A refused cancel's `REJECTED` is not the order's end; it is published, under the order's turn, only while the order has no terminal status.
- Each action gets one info log line with its type, the local order ids or symbol, and the action itself. The signature is never logged.

### Hyperliquid fills: one execution, two reports

Hyperliquid reports one execution through two doors. The answer to the order request carries what the order filled on arrival, as a total (`totalSz` at `avgPx`). The private `userFills` feed carries every fill on its own (`sz` at `px`, with a trade id), including the ones the answer already counted, and replays the most recent fills each time it is subscribed. The two are separate connections, so either can arrive first, and the stream can report an order before the executor has heard its oid. A position tracker moves by whatever fill events reach it: the same quantity published twice is a position wrong by that quantity.

`HyperliquidOrderLedger` sits between the two. The executor and `HyperliquidUserStream` share one (`HyperliquidExecutorOptions::ledger`); without a user stream the executor keeps its own.

- Before an order is sent, the executor registers it under a fresh 128-bit cloid. The stream resolves a report by that cloid first and binds the oid from the order update (`bindOid`), so later reports that carry only the oid still resolve.
- Every report becomes an increment: what it adds to what was already published for the order. The answer's total publishes the part of `totalSz` not yet published (`onInlineTotal`), priced so that everything published for the order averages `avgPx`. A stream fill already seen by trade id adds nothing, and one the answer already counted adds nothing; otherwise the stream publishes what its running total adds beyond what was published (`onStreamFill`). Whichever door speaks first, the order's published total ends at what it filled, once.
- After a modify the venue keeps the cloid on the replacement under a new oid. The ledger completes the old order, keeps its oids so a late fill under an old oid still lands on it, and moves the cloid to the replacement (`replaceOrder`), whose total starts at zero.
- Frames can come after the answers, so an order may be modified before its own oid is known. An unknown oid under the cloid then goes to the earliest order that still waits for one. The exception relies on the venue's oids growing: an oid above the one a later order has is not the earlier order's, and an oid not above the last one of the orders it replaced is not the replacement's.
- A fill can come ahead of those frames, and while two orders under the cloid still wait for an oid it does not tell which of them it is of. The user stream then holds it, and the live fills after it, until an order update or an answer names the oid, at most `HyperliquidUserStreamConfig::fillOwnerWait` (2 s by default) from when the fill came. When that time runs out, which is logged as a warning, or the connection is lost, the fill goes to the earliest order.
- A fill that comes after its order has ended, by a cancel or a modify, is published and raises the order's filled quantity in the tracker. The order's status there stays as it was. When a replacement has taken over the id, the fill is published as `PARTIALLY_FILLED`, and the tracker, which holds the replacement under that id, does not count it.
- A finished order is remembered for 24 h by default (at most 250000 of them), because the other door's report of its last fill, or a reconnect's replay, can arrive after it finished.
- A fill that resolves to no order is not the ledger's: it belongs to another process, a person, a liquidation or a TWAP slice. The user stream hands it to `onForeignFill`, and the owner books it as a position change.

The ledger relies on the stream to report every fill of an order in the order they happened. The stream keeps a watermark (the time of the last fill passed on and every trade id seen at that time) and drops anything at or before it, so a resubscription's snapshot is not counted again. After a reconnect it closes the gap from `userFillsByTime`, page by page, before it passes on anything newer. The venue keeps only the 10000 most recent fills there; when the gap reaches past them, `onFillsLost` names the window and the owner reconciles positions from `clearinghouseState`. The owner persists the watermark to resume across restarts.

### Hyperliquid trades after a reconnect

Hyperliquid starts every `trades` subscription with the coin's last trades, 30 on the tapes recorded so far, and does not mark them. The connector subscribes again after every reconnect, so it keeps the time of the newest trade of each coin and every trade id seen at that time, and publishes only what came after:

- A trade that was already published is not published again.
- A trade made while the connection was down is published when it arrives, in order, with the venue's own time in `exchangeTsNs`. `onTrade`, bars and stops see it late but once. When more trades were made than the venue sends, the older ones are lost.
- A trade made before `start()` is not published: the first trade a strategy sees is one made while it ran.

## Threading: the transport and the rate-limit gate

Order submission is called from the strategy / event-bus consumer thread. Nothing on that path may wait for a venue, because a venue that accepts the connection and then says nothing is indistinguishable from a healthy one until a timeout fires — and while the thread waits, the engine processes no events at all, market data included.

Two components own that rule.

**`CurlTransport` is asynchronous.** `post()` copies the request, hands it to a sender thread and returns; `curl_easy_perform` and both completion callbacks run on that thread. The outcome reaches the strategy the way it always did — as an `OrderEvent` on the `OrderExecutionBus`, published from the callback — so a submit that could not be sent produces a `REJECTED` with the transport's reason, and nothing is dropped quietly. The defaults in `CurlDispatchConfig` are one sender thread, so requests leave in the order they were handed over (a cancel submitted after a place is sent after it), and a bounded queue: a full queue answers `onError` instead of growing, because a venue that has stopped draining is a condition the caller has to hear about rather than a buffer to absorb.

A `POST` goes onto the wire at most once. When a reused connection closes without an answer, libcurl would send the request again by itself, and a venue that had already taken the first copy would open a second order; the transport reports the error instead. `get()` has no such limit, since asking twice changes nothing.

Timeouts are milliseconds throughout — `CurlTimeoutConfig` and `postWithTimeout()` map onto `CURLOPT_TIMEOUT_MS` / `CURLOPT_CONNECTTIMEOUT_MS`, so 1500 ms is 1500 ms and 250 ms is 250 ms. Second-resolution options truncated both to one second, which is the whole resolution an order path needs.

**The rate-limit policy is a gate, not a check.** Every send path of every executor — submit, cancel, replace, on Bitget also `setLeverage`, `submitOrderWithLeverage`, `placePosTpsl` and `modifyPosTpsl`, and on Hyperliquid also the batches, `setLeverage`, `placePosTpsl`, `updateIsolatedMargin`, `scheduleCancel`, `submitTwap` and `cancelTwap` — hands its request to `ActiveRateLimitPolicy::gate()`, which decides whether it may leave and when. A path that consults nothing is a path the venue budget does not cover.

- A request that takes a token is sent inline on the calling thread: unchanged ordering, unchanged latency, nothing queued.
- `RateLimitPolicy::REJECT` and `CALLBACK` refuse it and publish `REJECTED_RATE_LIMIT` on the bus, so a cancel that never left the process cannot leave the tracker reporting the order live.
- `RateLimitPolicy::WAIT` defers: the request is queued on the policy's own sender thread, `gate()` returns immediately, and the sender sends it once the bucket really has a token — re-checking the budget after every sleep, since several deferred requests wake into the same refill and only the one that takes the token may send. While one is waiting, later requests queue behind it, so a cancel never overtakes the order it cancels. The deferral queue is bounded; past its depth the request is refused through the same `REJECTED_RATE_LIMIT` path as `REJECT`.

Both numbers of a `RateLimitConfig` must be above 0. With a `capacity` or a `refillRate` of 0, or with no `RateLimitConfig` at all, the constructor of a rate-limited executor throws `std::invalid_argument`. To send without a limit, use an executor whose policies have none, such as `BybitOrderExecutor` or `BybitOrderExecutorWithTimeout`. An `OrderTimeoutConfig` in which a time is 0 is refused in the same way; one zero would switch all of its timeouts off. An executor with timeouts that is given no `OrderTimeoutConfig` takes the defaults: 5 s for a submit and a replace, 3 s for a cancel.

Because a deferred request runs after its entry point returned, each send path owns what it needs — it copies the order, or re-reads the tracker — instead of borrowing from the caller's frame.

**Market data arrives on the WebSocket client's own thread**, and every `onOpen`, `onMessage` and `onClose` callback runs there. `IxWebSocketClient::stop()` returns only after that thread has exited, so once a connector's `stop()` has returned none of its callbacks is running or will run again, and the connector can be destroyed straight away. The close that `stop()` itself causes reaches the connector's disconnect callback synchronously, inside `stop()` and on the socket's thread, so a caller must not hold a lock its disconnect handler takes while it calls `stop()`. From inside one of those callbacks, `stop()` only requests the stop, because the thread cannot wait for itself; the next `start()` or the destructor collects the thread, and the client may be destroyed there too. `start()` and the callback setters called from inside a callback are refused with an error log, so restarting a connector from its own disconnect handler does nothing: restart it from another thread.

## The live fill contract

Every connector that reports fills must honour all of the following. The engine has no way to detect a violation — a fill that breaks one of these rules looks exactly like a correct fill, and the damage shows up as a wrong position or a wrong PnL much later.

- **`fillQty` is the size that just traded**, not the order's size and not the cumulative filled quantity. A venue that reports cumulatively (Bybit's `cumExecQty`, Bitget's `accBaseVolume`) must be differenced against what the connector has already published. The cumulative number belongs in `order.filledQuantity`.
- **`fillPrice` is the price it traded at.** `PositionTracker::onOrderPartiallyFilled(order, fillQty, fillPrice)` builds cost basis and realized PnL from it, so an unset `fillPrice` books the position at zero.
- **No fill without a price.** A fill is published only when the venue has reported the price it traded at. `Price` has no unset state — its default and a parsed `"0"` are the same bits — so an unpriced fill and a fill that traded at zero reach a listener as the same event, and the cost basis is built at zero. Bybit's order topic reports `avgPrice` `"0"` until something trades, which makes this the everyday shape rather than an edge case. An unpriced increment is *held*, not dropped: the watermark is left where it was, so the next report that does carry a price publishes the whole quantity the venue has accumulated since. The order's own status and cumulative quantity still go out, demoted to `ACCEPTED` so nothing moves a position.
- **An average is not the price of the last fill.** Bybit's `avgPrice` averages the whole order. The increment is priced so that everything published for the order averages it: after 1 at 100, a total of 2 at 105 is published as 1 at 110.
- **A fill goes out before the end of its order.** A cancel can report a quantity the connector has not published yet, because the two topics are not ordered. The connector publishes that fill first and `CANCELED` after it.
- **One event per execution.** Where a venue announces the same execution on more than one channel (Bybit's `order` and `execution` topics both report it), the connector publishes it once. Identity is the venue's own execution id and a per-order cumulative watermark: the first channel to report an execution advances the watermark and publishes the increment, the second computes a zero increment and publishes nothing. On Bybit the total of the `execution` topic is the sum of its `execQty`, each `execId` counted once.
- **A fee taken in the coin bought goes into `baseFee`.** A spot buy on Bybit pays its fee in the coin: of 1 BTC bought the account gets 0.999. `fillQty` stays 1, `baseFee` is 0.001, and the position trackers hold 0.999. It is negative for a rebate and zero for a fee in any other currency. Both topics tell of it, `execution` for one trade and `order` for the order so far, and it is published once. When it becomes known only after its fill, it goes out alone: `PARTIALLY_FILLED` with `fillQty` 0, which `OrderEvent::isFeeAlone()` tells from a fill. The Bybit connector fills the field; the Bitget and Hyperliquid connectors do not.
- **A size in the quote currency is not published.** A spot market buy on Bybit placed for 1000 USDT, from the web page for example, has an order size of 1000 while its fills are in BTC. The size appears as `order.quantity` 0 for "not known"; `fillQty` and `order.filledQuantity` are in the base currency. The connector's own orders are sent in the base currency.
- **The end of an order is published even when it brings no fill.** An order amended down to what it has already filled is `Filled` without a new trade. It goes out once as `FILLED` with `fillQty` 0, which moves no position.
- **`order.id` is the id the engine issued**, never the venue's. Executors send the engine's `OrderId` as the venue's client order id (Bybit `orderLinkId`, Bitget `clientOid`) and the connector reads it back off every private frame. Hyperliquid's `cloid` is 128 random bits instead, which the order ledger maps back to the engine's id ([one execution, two reports](#hyperliquid-fills-one-execution-two-reports)). The venue's own order id is the fallback for orders this engine did not place, where it is a number, and it belongs in the tracker's `exchangeOrderId`, not in `OrderEvent::order.id`.
- **A venue rejection publishes `REJECTED` with the venue's own reason text** and leaves no live order behind, in the tracker or in the strategy's belief.
- **`recvNs` is stamped on receipt and `sourceExchange` names the venue** on every event. Both are covered in [Building a custom connector](../how-to/custom-connector.md): without `sourceExchange`, `CompositeBookMatrix` drops the update and the cross-venue book is empty in live; without `recvNs`, its staleness sweep skips the venue and a frozen feed keeps being quoted.

`connectors/tests/unit_test_*_fill_contract.cpp` pins this per venue, offline, by feeding recorded frames into the connector's message handlers and asserting on what a real `IOrderExecutionListener` receives from a real `OrderExecutionBus`.

## Feed health

`IExchangeConnector` carries the framework's only generic health surface —
`setErrorCallbacks(onDisconnect, onSequenceGap, onStaleData)` — and every
connector in tree honours the same contract, so a supervisor wires the three
callbacks once and hears about all four venues the same way.

| Event | Every connector raises it when |
|---|---|
| `onDisconnect` | The WebSocket closed. Delivered from the socket's own close handler through the connector's public `handleDisconnect(code, reason)`; the reason carries both the close code and the venue's text. Both the public market-data socket and, where a venue has one, the private order stream report — losing the private stream stops fills reaching the engine. |
| `onSequenceGap` | The venue's own continuity field broke, so the local book is no longer a valid continuation of the venue's: Bybit's orderbook update id `u` skipped, a Bitget delta does not follow the frame before it, or a Bitget snapshot failed its checksum. In every case the offending frame is dropped, further deltas are suppressed, and the topic is re-subscribed so the venue re-sends a snapshot — the event never replaces the invalidation, it reports it. | A checksum of 0 is the venue saying it computed none for that push, which is how the depth-limited channels carry the field; such a snapshot is accepted unverified.
| `onStaleData` | A subscribed symbol stopped ticking. This is the failure a close handler cannot catch: the socket stays open and the data stops. |

A gap event carries `(expected, received)` update ids. On Bitget contracts
`expected` is the `seq` of the last frame taken and `received` the `pseq` of the
new one: the `seq` of the push the venue sent before it. `seq` grows by any
amount, so only `pseq` shows that a push was lost, and the spot channel does
not have it. On spot a lost frame is not detected; a gap there is a frame with a
lower `seq` than the last one, which is then `received`.

A Bitget checksum
failure means the same thing — the book is wrong and must be re-baselined —
and rides the same callback carrying the computed and received CRC32 values
instead; the log line at `error` level says which of the two fired.

Staleness is polled, not timed: no connector owns a timer, so the supervisor
calls `pollFeedHealth(now)` on its own cadence and each connector compares
`now` against its per-symbol last-arrival stamp. The window is
`<Config>::staleDataTimeoutMs` and defaults to **0, which disables the
check** — the right window is a property of the instrument's liquidity, not
of the venue, so there is no default the connector can pick. A symbol is
reported once per staleness episode, and fresh data re-arms it. Each
connector stamps every subscribed symbol at `start()`, so a feed that never
delivers a single frame ages out like one that stopped.

## Build

```bash
cmake -B build -DLRVX_BUILD_CONNECTORS=ON
cmake --build build --target lrvx-connectors
```

The result is `build/connectors/liblrvx-connectors.a`. To link against another target:

```cmake
target_link_libraries(my_target PRIVATE lrvx::connectors)
```

The Polymarket executor is a Rust FFI library. If `cargo` isn't on the path, the executor source is excluded from the build and a CMake warning surfaces instead of a configure error. Pass `-DLRVX_ENABLE_POLYMARKET_ORDER_EXECUTOR=OFF` to silence the warning when Rust isn't desired.

## Why monorepo

The connector code used to live in a separate `lrvx-connectors` repo, pulled in as a git submodule. Three reasons it moved:

- Cross-repo changes (a new event type in core needing a new field on the connector side) cost two PRs with submodule pinning. For a one-contributor project, the overhead is pure friction.
- AI agents reading lrvx without recursing into submodules saw zero connector code.
- Single dependency policy. `connectors/CMakeLists.txt` now uses the same `FetchContent` mechanism the parent uses for `lz4` and `tracy`, instead of bundling its own external/ submodule tree.

The trade-off: every push that touches connectors runs the full lrvx CI. The `connectors-build` job runs the connector tests on Ubuntu only, so the cost is bounded.

## Tests

`connectors/tests/` holds two kinds of test:

- `unit_test_*.cpp` are offline — no exchange endpoints and no credentials; the few that need a live session use a listener on `127.0.0.1`. Order-serialization tests fake the transport (`ITransport`) or the client-provided injection point and assert on the exact request body a connector builds; protocol tests feed raw WebSocket frames straight into a connector's message handler. They build and register with `ctest` whenever `LRVX_BUILD_CONNECTORS=ON` and `LRVX_BUILD_TESTS=ON` — no extra flag — and run in the default CI matrix.
- `integration_test_*.cpp` connect to the venues' real public endpoints (market-data WebSockets and REST instrument info), never with credentials. Building them is gated by both `LRVX_BUILD_TESTS=ON` and `LRVX_BUILD_CONNECTOR_INTEGRATION_TESTS=ON`; running them via `ctest` requires the further `LRVX_RUN_CONNECTOR_INTEGRATION_TESTS=ON`. The default lrvx CI build skips them entirely.

To build the integration tests locally:

```bash
cmake -B build -DLRVX_BUILD_CONNECTORS=ON \
                -DLRVX_BUILD_TESTS=ON \
                -DLRVX_BUILD_CONNECTOR_INTEGRATION_TESTS=ON
cmake --build build
```

### What each layer verifies

| Layer | How to run | Verifies |
|---|---|---|
| Default tests (`unit_test_*`) | `ctest` in any build with `LRVX_BUILD_CONNECTORS=ON` and `LRVX_BUILD_TESTS=ON`; no network | Instrument-info parsing and registration against recorded venue responses (`connectors/tests/fixtures/instrument_info/`) fed through an injected `instrumentFetch`; Polymarket's mid-session tick change from frames in the venue's documented shape (`connectors/tests/fixtures/polymarket/`); the tick rule on order prices; the exact request bodies the executors build, sent to a fake transport; WebSocket frame handling fed from strings or a loopback server; refusals turned into events. |
| Network tests (`integration_test_*`) | Build with `-DLRVX_BUILD_CONNECTOR_INTEGRATION_TESTS=ON`, then run the binaries under `build/connectors/tests/` directly, or add `-DLRVX_RUN_CONNECTOR_INTEGRATION_TESTS=ON` and run `ctest -R integration_test_` | Public endpoints only, no credentials. `integration_test_instrument_info` runs `loadInstrumentSpecs()` (the step `start()` runs before it opens a socket) with the default `instrumentInfoUrl` and the default libcurl fetch, for Bybit linear and spot `BTCUSDT`, Bitget futures and spot `BTCUSDT`, Hyperliquid `BTC` and a Polymarket token picked from `/sampling-markets`; it reads the same endpoint itself and checks the registered tick and size step against what the venue publishes at that moment, and that an unknown symbol is reported in `instrumentInfoError()` and left with its tick unknown. `integration_test_bybit`, `_bitget` and `_hyperliquid` start the connectors on the public market-data streams for 12 s and expect books and trades. |
| Venue credentials only | Not automated | Everything on a private endpoint: order submit, cancel, amend/modify, the venue's refusals of TP/SL and of off-tick prices, fills on the private stream, and Hyperliquid signing. Without real funds this is done on the venues' test environments: Bybit testnet (`api-testnet.bybit.com`), Bitget demo trading (demo products under a demo API key), Hyperliquid testnet (`api.hyperliquid-testnet.xyz`). For Hyperliquid, `integration_test_hyperliquid_testnet` runs every info request, every websocket feed and a round of signed L1 and user-signed actions against testnet when `LRVX_HL_TESTNET_ENV` names a file holding `HL_TESTNET_PRIVATE_KEY` and `HL_TESTNET_ADDRESS`, and skips otherwise. Polymarket's order path is not covered by any of them. |

## Hyperliquid signing

Hyperliquid has two signing schemes, and the action decides which applies. An L1 action (orders, cancels, leverage, most of the exchange endpoint) is hashed over its msgpack encoding with the nonce, the vault address and the expiry, and signed in the venue's phantom-agent EIP-712 domain; an API wallet approved for the account may sign it. A user-signed action (transfers, withdrawals, approvals) is signed as its own EIP-712 struct, and only the account's own key may sign it.

The clients hold an `hl::ISigner`, not a key, so where the key lives is the embedding program's choice:

- `hl::makeLocalSigner(key)` signs in the trading process. Keccak-256, the msgpack encoding of an action and secp256k1 signing (RFC 6979 nonces, low-s normalisation) are implemented in the connectors library, the curve arithmetic on the OpenSSL it already links. It produces the same `r`, `s`, `v` the official Python SDK produces for the same key and action, and covers both schemes. This is what an executor built with the client constructor normally signs with.
- `hl::makeDaemonSigner(key)` signs L1 actions through `hl_signerd`, described below. The daemon speaks the L1 scheme only, so user-signed actions fail with it. The older executor constructors sign this way, unchanged.
- Any other `ISigner` implementation (a hardware module, a signer in another process) plugs in the same way.

### The signing daemon

The older executor constructors sign through an off-process Python daemon; the C++ side talks to it over a local socket. The daemon wraps the official [`hyperliquid-python-sdk`](https://github.com/hyperliquid-dex/hyperliquid-python-sdk):

```bash
pip install git+https://github.com/hyperliquid-dex/hyperliquid-python-sdk.git
python3 connectors/utils/hl_signerd.py
```

The key travels to the daemon in every signing request, so the daemon does not keep the secret out of the trading process. In-process signing has the same exposure without the daemon and its socket on the order path.

**Transport rule: the key travels over a Unix socket private to its owner, or it does not travel.** The signing request contains the raw private key in its body, so the transport *is* the access control:

- The client speaks `AF_UNIX` only. There is no TCP fallback — loopback authenticates neither end, and any local process that binds the port first harvests the key.
- The socket path is `LRVX_HL_SIGNER_SOCKET`, defaulting to `/dev/shm/hl_sign.sock`. Set it on any host without `/dev/shm` (macOS, for one) rather than expecting a fallback.
- Before a byte is written the client checks the path itself: it must be a socket (checked with `lstat`, so a symlink is refused rather than followed), owned by the calling user, with no group or other permission bits. The daemon creates it `0600` under a narrowed umask so it is private from the moment it exists, not from the moment a `chmod` lands.
- The reply's length header comes from the peer, so it is a request for an allocation rather than a fact. A signature is a few hundred bytes; anything above 4 KiB is refused before memory is reserved.
- The socket's send and receive timeouts are 2 s. The daemon answers one request at a time, so a sign can queue behind another; the bound is for a daemon that is wedged, not one that is busy.

With no daemon reachable, signing fails and returns no signature. It never falls back to a transport it cannot authenticate.

## Adding a new venue

The expected pattern for a new connector:

1. Create `connectors/src/<venue>/` and `connectors/include/lrvx-connectors/<venue>/`.
2. Implement the venue-specific subclasses of the connector / executor abstractions in `lrvx::IExchangeConnector` (`lrvx/connector/abstract_exchange_connector.h`) and `lrvx::IOrderExecutor` (`lrvx/execution/abstract_executor.h`) — both live directly in namespace `lrvx`.
3. The CMake glob in `connectors/CMakeLists.txt` picks up new `.cpp` files automatically — no CMakeLists edit needed.
4. Add an integration test under `connectors/tests/integration_test_<venue>.cpp` (build-only by default).

The existing four adapters are concrete worked examples; a Hyperliquid-style off-process signer or a Polymarket-style Rust FFI is supported via the same gating pattern.

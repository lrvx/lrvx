# Advanced orders

Stop orders, take-profit, trailing stops, and execution flags. Python, Codon, C++ and QuickJS strategies can emit every order type below except `ICEBERG`, which is submitted to an executor. A Node.js strategy emits market and limit orders only: it has no stop, take-profit or trailing methods and has to watch those levels itself.

The examples below have no QuickJS tab. Its methods have the same names as in C++ without the `emit` prefix and take one options object, for example `this.stopMarket({ side: 'sell', trigger: 95.0, qty: 1 })`. The full list is in the [QuickJS strategy reference](../reference/quickjs/strategy.md).

## Order types

| Type | Use case |
|------|----------|
| `STOP_MARKET` | Stop loss, breakout entry |
| `STOP_LIMIT` | Stop with price control |
| `TAKE_PROFIT_MARKET` | Lock in profits |
| `TAKE_PROFIT_LIMIT` | Lock in profits with price control |
| `TRAILING_STOP` | Dynamic stop that follows price |
| `ICEBERG` | Large order shown in slices — see [Iceberg orders](iceberg-orders.md) |

OCO is not an `OrderType` and has no emit method. It is an executor-side call — `Executor.submit_oco(order1, order2)` in Python, `submitOco(order1, order2)` in Node — backed by the separate `supportsOCO` capability flag. An OCO signal reaches an attached executor as two limit orders with different ids, live and in a backtest alike: the first keeps the signal's order id, the second gets one the runner assigns, and either id names its leg in a later cancel or replace. The runner's ids count up from `0x1FFFFF00000001`: the block of subscriber id 2097151, which no strategy can hold, so a second leg never equals an id a strategy issued (those are `(subscriber id << 32) + n`). Every id in the block is exact as a JavaScript `Number`. From a strategy, use the manual TP/SL bracket below or [bracket orders](bracket-orders.md).

## Stop orders

Stop trigger logic: SELL stop fires when `price <= trigger`; BUY stop fires when `price >= trigger`.

=== "Python"

    ```python
    # Stop market: stop loss for a long
    self.stop_market(side="sell", trigger=95.0, qty=qty)

    # Stop limit
    self.stop_limit(side="sell", trigger=95.0, limit_price=94.5, qty=qty)
    ```

=== "Node.js"

    `EmitMethods` has no stop orders. Watch the level in `onTrade` and leave with `emit.closePosition()`, as the [manual bracket](#manual-tpsl-bracket) below does.

=== "Codon"

    ```python
    self.stop_market("sell", 95.0, qty)
    self.stop_limit("sell", 95.0, 94.5, qty)
    ```

=== "C++"

    ```cpp
    emitStopMarket(symbol, Side::SELL, Price::fromDouble(95.0), qty);
    emitStopLimit (symbol, Side::SELL, Price::fromDouble(95.0),
                                       Price::fromDouble(94.5), qty);
    ```

## Take-profit orders

SELL TP fires when `price >= trigger` (lock profit on a long); BUY TP fires when `price <= trigger`.

=== "Python"

    ```python
    self.take_profit_market(side="sell", trigger=110.0, qty=qty)
    self.take_profit_limit (side="sell", trigger=110.0, limit_price=109.5, qty=qty)
    ```

=== "Node.js"

    `EmitMethods` has no take-profit orders. Watch the level in `onTrade` and leave with `emit.closePosition()`, as the [manual bracket](#manual-tpsl-bracket) below does.

=== "Codon"

    ```python
    self.take_profit_market("sell", 110.0, qty)
    self.take_profit_limit ("sell", 110.0, 109.5, qty)
    ```

=== "C++"

    ```cpp
    emitTakeProfitMarket(symbol, Side::SELL, Price::fromDouble(110.0), qty);
    emitTakeProfitLimit (symbol, Side::SELL,
                          Price::fromDouble(110.0), Price::fromDouble(109.5), qty);
    ```

## Trailing stops

SELL trailing trigger follows price up; when price drops to trigger, the order executes.

=== "Python"

    ```python
    # Fixed-offset trailing stop (5.0 below price)
    self.trailing_stop(side="sell", offset=5.0, qty=qty)

    # Percentage trailing stop (2% = 200 bps)
    self.trailing_stop_percent(side="sell", callback_bps=200, qty=qty)
    ```

=== "Node.js"

    `EmitMethods` has no trailing stop. Keep the high yourself:

    ```javascript
    let peak = 0;

    function onTrade(ctx, trade, emit) {
      if (ctx.position <= 0) { peak = 0; return; }
      peak = Math.max(peak, trade.price);
      if (trade.price <= peak * 0.98) {   // 2% below the high
        peak = 0;
        emit.closePosition();
      }
    }
    ```

=== "Codon"

    ```python
    self.trailing_stop("sell", 5.0, qty)
    self.trailing_stop_percent("sell", 200, qty)
    ```

=== "C++"

    ```cpp
    emitTrailingStop       (symbol, Side::SELL, Price::fromDouble(5.0), qty);
    emitTrailingStopPercent(symbol, Side::SELL, /*callback_bps=*/200,   qty);
    ```

## Time-in-force

`IOC` (immediate-or-cancel), `FOK` (fill-or-kill), `POST_ONLY` (maker-only — reject if would cross spread).

=== "Python"

    ```python
    self.limit_buy(price, qty, tif="ioc")
    self.limit_buy(price, qty, tif="fok")
    self.limit_buy(price, qty, tif="post_only")
    ```

=== "Node.js"

    ```javascript
    emit.limitBuy(price, qty, /*tif=*/ "IOC");
    emit.limitBuy(price, qty, /*tif=*/ "FOK");
    emit.limitBuy(price, qty, /*tif=*/ "POST_ONLY");
    ```

=== "Codon"

    ```python
    self.limit_buy(price, qty, tif="ioc")
    self.limit_buy(price, qty, tif="fok")
    self.limit_buy(price, qty, tif="post_only")
    ```

=== "C++"

    ```cpp
    emitLimitBuy(symbol, price, qty, TimeInForce::IOC);
    emitLimitBuy(symbol, price, qty, TimeInForce::FOK);
    emitLimitBuy(symbol, price, qty, TimeInForce::POST_ONLY);
    ```

`POST_ONLY` orders that would cross the book are rejected at submit time (matches real-exchange behaviour, including in `BacktestRunner` since [#124](https://github.com/lrvx/lrvx/pull/124)).

## Close current position

`close_position` issues a reduce-only market order sized to flatten the existing position.

=== "Python"

    ```python
    self.close_position()         # primary symbol
    self.close_position("BTCUSDT")
    ```

=== "Node.js"

    ```javascript
    emit.closePosition();
    emit.closePosition("BTCUSDT");
    ```

=== "Codon"

    ```python
    self.close_position()
    ```

=== "C++"

    ```cpp
    emitClosePosition(symbol);
    ```

## Manual TP/SL bracket

A common pattern: when the entry fills, place a take-profit and a stop; when one of them fills, cancel the other. The callback that reports a fill is `on_fill` (`onFill` in Node.js, `onSymbolFill` in C++). A method under any other name is never called, and the position then runs without a stop.

=== "Python"

    ```python
    --8<-- "examples/python_manual_bracket.py"
    ```

=== "Node.js"

    ```javascript
    // A Node.js strategy cannot rest a stop order, so it watches both levels.
    function manualBracket(symbol) {
      let entered = false;
      let takeProfit = null;
      let stop = null;

      return {
        symbols: [symbol],

        onFill(ctx, ev, emit) {
          if (ev.side === 'buy') {
            takeProfit = ev.fillPrice * 1.06;
            stop = ev.fillPrice * 0.98;
          }
        },

        onTrade(ctx, trade, emit) {
          if (!entered) {
            entered = true;
            emit.marketBuy(1);
          } else if (stop !== null && (trade.price <= stop || trade.price >= takeProfit)) {
            stop = takeProfit = null;
            emit.closePosition();
          }
        },
      };
    }
    ```

=== "C++"

    ```cpp
    void onSymbolFill(SymbolContext& ctx, const OrderEvent& ev) override {
      if (ev.order.side == Side::BUY) {
        cancelExits();
        const Price tick = ctx.book.tickSize();
        auto onTick = [&](double price) {
          const auto px = Price::fromDouble(price);
          return Price::fromRaw(px.raw() - px.raw() % tick.raw());
        };
        const double entry = ev.fillPrice.toDouble();
        _tpId = emitTakeProfitMarket(ev.order.symbol, Side::SELL,
                                     onTick(entry * 1.06), ctx.position);
        _slId = emitStopMarket(ev.order.symbol, Side::SELL,
                               onTick(entry * 0.98), ctx.position);
      } else if (ctx.position.isZero()) {
        cancelExits(ev.order.id);
      }
    }

    void cancelExits(OrderId filled = 0) {
      for (OrderId id : {_tpId, _slId}) {
        if (id != 0 && id != filled) {
          emitCancel(id);
        }
      }
      _tpId = _slId = 0;
    }

    OrderId _tpId = 0;
    OrderId _slId = 0;
    ```

Things that break this recipe quietly:

- **Off-tick triggers.** A trigger between two ticks is rejected with `trigger_off_tick`, and the position stays unprotected. Round the level first, as the examples do.
- **Ids in a backtest.** A market entry can fill inside the call that sends it, before `market_buy` returns the id. Comparing `ev.order_id` with a stored entry id misses that fill; compare the side instead.
- **An exit that fills in pieces.** The other exit is cancelled only when the position is flat. Until then it carries the full size, and if it triggers in between it sells more than is left.

The Node.js version holds its levels in the strategy, not at the venue: they stop working when the process does, and the exit is a market order sent after the level has traded. If you drive a `SimulatedExecutor` yourself, [`submit_bracket`](bracket-orders.md) links the three orders for you.

## Checking exchange capabilities

Real exchanges support different subsets of order types. Before using an advanced feature in live trading, ask the executor what it supports.

=== "C++"

    ```cpp
    auto caps = engine().executor().capabilities();
    bool hasTrailing = caps.supports(OrderType::TRAILING_STOP);
    bool hasOCO      = caps.supportsOCO;
    ```

=== "Python"

    ```python
    caps = executor.capabilities()      # lrvx.ExchangeCapabilities
    has_trailing = caps.trailing_stop
    has_oco      = caps.oco
    ```

    `ExchangeCapabilities` carries one bool per feature: `stop_market`, `stop_limit`,
    `take_profit_market`, `take_profit_limit`, `trailing_stop`, `iceberg`, `oco`,
    `gtc`, `ioc`, `fok`, `gtd`, `post_only`, `reduce_only`, `close_position`.
    There is no `supports(OrderType)` helper in the bindings — read the flag directly.
    `capabilities()` is a hook on `Executor`; a binding-supplied executor overrides it
    and the engine queries it inline. `SimulatedExecutor` does not expose it.

=== "Node.js"

    ```javascript
    const caps = executor.capabilities();
    const hasTrailing = caps.trailingStop;
    const hasOco      = caps.oco;
    ```

    Same flags, camelCased, all optional. `Executor` is an interface you implement;
    `capabilities()` is queried by the engine.

=== "Codon"

    Capabilities introspection is not exposed in the Codon API — check the
    [exchange's connector source](../bindings/README.md) or fall back to manual TP/SL.

## See also

- [Order Types reference](../reference/api/common.md)
- [Time-In-Force](../reference/api/common.md)
- [Order structure](../reference/api/execution/order.md)
- [Exchange capabilities](../reference/api/execution/exchange_capabilities.md)

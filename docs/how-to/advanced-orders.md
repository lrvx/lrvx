# Advanced orders

Stop orders, take-profit, trailing stops, and execution flags. Python and C++ strategies can emit every order type below except `ICEBERG`, which is submitted to an executor.

## Order types

| Type | Use case |
|------|----------|
| `STOP_MARKET` | Stop loss, breakout entry |
| `STOP_LIMIT` | Stop with price control |
| `TAKE_PROFIT_MARKET` | Lock in profits |
| `TAKE_PROFIT_LIMIT` | Lock in profits with price control |
| `TRAILING_STOP` | Dynamic stop that follows price |
| `ICEBERG` | Large order shown in slices — see [Iceberg orders](iceberg-orders.md) |

OCO is not an `OrderType` and has no emit method. It is an executor-side call — `Executor.submit_oco(order1, order2)` in Python — backed by the separate `supportsOCO` capability flag. An OCO signal reaches an attached executor as two limit orders with different ids, live and in a backtest alike: the first keeps the signal's order id, the second gets one the runner assigns, and either id names its leg in a later cancel or replace. The runner's ids count up from `0x1FFFFF00000001`: the block of subscriber id 2097151, which no strategy can hold, so a second leg never equals an id a strategy issued (those are `(subscriber id << 32) + n`). From a strategy, use the manual TP/SL bracket below or [bracket orders](bracket-orders.md).

## Stop orders

Stop trigger logic: SELL stop fires when `price <= trigger`; BUY stop fires when `price >= trigger`.

=== "Python"

    ```python
    # Stop market: stop loss for a long
    self.stop_market(side="sell", trigger=95.0, qty=qty)

    # Stop limit
    self.stop_limit(side="sell", trigger=95.0, limit_price=94.5, qty=qty)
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

=== "C++"

    ```cpp
    emitTakeProfitMarket(symbol, Side::SELL, Price::fromDouble(110.0), qty);
    emitTakeProfitLimit (symbol, Side::SELL,
                          Price::fromDouble(110.0), Price::fromDouble(109.5), qty);
    ```

## Trailing stops

SELL trailing trigger follows price up; when price drops to trigger, the order executes. A BUY is the mirror image: its trigger follows price down, and the order executes when price rises to it.

In a backtest a trailing stop sent before the first price, from `on_start` for example, starts from the first trade or bar.

=== "Python"

    ```python
    # Fixed-offset trailing stop (5.0 below price)
    self.trailing_stop(side="sell", offset=5.0, qty=qty)

    # Percentage trailing stop (2% = 200 bps)
    self.trailing_stop_percent(side="sell", callback_bps=200, qty=qty)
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

=== "C++"

    ```cpp
    emitClosePosition(symbol);
    ```

## Manual TP/SL bracket

A common pattern: when the entry fills, place a take-profit and a stop; when one of them fills, cancel the other. The callback that reports a fill is `on_fill` in Python and `onSymbolFill` in C++. A method under any other name is never called, and the position then runs without a stop.

=== "Python"

    ```python
    --8<-- "examples/python_manual_bracket.py"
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

If you drive a `SimulatedExecutor` yourself, [`submit_bracket`](bracket-orders.md) links the three orders for you.

## Checking exchange capabilities

Real exchanges support different subsets of order types. Before using an advanced feature in live trading, ask the executor what it supports. The engine does not ask for you: an order of a type the executor does not list is sent to it all the same.

=== "C++"

    ```cpp
    // executor: the IOrderExecutor you gave to the engine
    auto caps = executor.capabilities();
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
    `gtc`, `ioc`, `fok`, `gtd`, `post_only`, `reduce_only`, `close_position`, `batch_submit`.
    Python has no `supports(OrderType)` helper: read the flag directly.
    `capabilities()` is a hook on `Executor`, and an executor written in Python overrides it.
    `SimulatedExecutor` does not expose it.

## See also

- [Order Types reference](../reference/api/common.md)
- [Time-In-Force](../reference/api/common.md)
- [Order structure](../reference/api/execution/order.md)
- [Exchange capabilities](../reference/api/execution/exchange_capabilities.md)

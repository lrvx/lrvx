# Compose multi-symbol multi-TF entry conditions declaratively

Multi-symbol multi-TF strategies often look like a tangle of nested `if` statements that pull values from per-(symbol, timeframe) caches and check warmup at every step. The composite-condition DSL builds the same logic as a tree of indicator handles and operators, so the boolean state machine is the readable structure.

The DSL pulls bars from the per-(symbol, timeframe) ring populated by `Strategy.last_n_closed_bars`. Warmup is uniform: a condition reports `is_ready() = False` until every leaf in the tree has its window of bars.

## Quick start

```python
from lrvx import Strategy
from lrvx.composite import when, TIME_BARS

H4_NS = 4 * 3600 * 1_000_000_000
M5_NS = 5 * 60 * 1_000_000_000

class TrendFollow(Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.btc_id = symbols[0]
        self.entry = None

    def on_start(self):
        self.entry = (
            when(self, self.btc_id, TIME_BARS, H4_NS).ema(50)
            > when(self, self.btc_id, TIME_BARS, H4_NS).ema(200)
        ) & (
            when(self, self.btc_id, TIME_BARS, M5_NS).rsi(14) < 30
        )

    def on_bar(self, ctx, bar):
        if self.entry.is_ready() and self.entry.value():
            self.emit_market_buy(ctx.symbol_id, 0.01)
```

There is no `setup()` hook. The strategy hooks are `on_start`, `on_stop`, `on_trade`, `on_bar`, `on_book_update`, `on_touch`, `on_fill`, `on_order_update`, `on_queue_position_change`, `on_market_position_change`. Building the tree inside `on_bar` works too — the nodes are lazy, so rebuilding per bar costs only the tree allocation.

## Building blocks

- `when(strategy, symbol_id, bar_type, param)` returns a handle bound to that timeframe. `param` is the bar's `bar_type_param`: nanoseconds for time bars, the count for tick bars, and for volume, Renko and range bars the threshold as a raw fixed-point value (1e-8 units), so a volume threshold of 300 is `300 * 10**8`.
- `.sma(period)`, `.ema(period)`, `.rsi(period)`, `.close()` return indicator nodes that compute lazily from the ring.
- Comparison operators (`<`, `<=`, `>`, `>=`, `==`, `!=`) on a node produce a `Condition`. The right-hand side may be another node or a plain number.
- Conditions compose with `&` (and), `|` (or), `~` (not).

Nodes have **no arithmetic operators** — `*`, `+`, `-`, `/` on a node raise `TypeError`. Only comparison and boolean composition are overloaded.

Evaluating a condition directly as a Python boolean (`if cond:`, `and`, `or`, `not`, or chained comparisons like `a < b < c`) raises `TypeError` — call `.value()` for the result and combine conditions with `&`, `|`, `~`.

## Cross-symbol pair trade

Because there is no arithmetic on nodes, a scaled comparison is done on the resolved values:

```python
self.btc_close = when(self, btc_id, TIME_BARS, H1_NS).close()
self.eth_sma = when(self, eth_id, TIME_BARS, H1_NS).sma(20)

def spread_short(self) -> bool:
    if not (self.btc_close.is_ready() and self.eth_sma.is_ready()):
        return False
    return self.btc_close.value() > 1.05 * self.eth_sma.value()
```

## Warmup contract

A node returns `nan` for `.value()` when it does not yet have the bars it needs. A condition returns `False` for `.value()` until every leaf in its tree is ready. This includes `~cond`, `!=` and `a | b` with only one side ready. `False` before the warmup does not mean that the condition was checked, so guard with `.is_ready()` when the difference matters.

## Performance

The DSL is pure Python and re-evaluates lazily on every `.value()` call. For multi-symbol multi-TF strategies that fire at the rate the engine dispatches bars (per minute, per hour) this is comfortably fast. For per-tick high-frequency code paths, push the comparison logic into the strategy class directly.

## Indicator-grid sugar

When the same indicator runs on every symbol × timeframe slot, declare the cross-product in one shot:

```python
from lrvx.composite import grid, TIME_BARS

H4 = 14_400_000_000_000
M5 = 300_000_000_000

self.ema50 = grid(self, [btc_id, eth_id], [H4, M5]).ema(50)
self.ema50[(btc_id, H4)].value()
for (sym, bt, param), ind in self.ema50:
    if ind.is_ready():
        ...
```

Each cell is a regular `_Indicator` and slots straight into the comparison / boolean operators. Timeframes can be plain integers (treated as Time-bar interval in nanoseconds) or `(bar_type, param)` tuples for tick / volume / range bars.

A cell is looked up as `g[(symbol, bar_type, param)]`, or as `g[(symbol, interval_ns)]` for a time bar.

## Not the engine's indicators

The DSL's `.ema()` and `.rsi()` are lightweight window computations, not the engine's indicators: `.ema()` seeds from the first value in the window (the engine seeds from the SMA of the first `period` values over the full series), and `.rsi()` is a simple gain/loss average (the engine uses Wilder smoothing). Use them for composite entry conditions; for the exact engine values use `lrvx.ema(...)` / `lrvx.rsi(...)` directly.

## See also

- [Multi-TF context helpers](multi-tf-context.md). The `last_closed_bar` / `last_n_closed_bars` accessors the DSL is built on.
- [Multi-symbol indicators](multi-symbol-indicators.md). When the same indicator runs on every symbol.

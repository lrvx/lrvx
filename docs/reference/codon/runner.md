# Runner, LiveEngine, BacktestRunner

```codon
from lrvx.runner import Runner, BacktestRunner
```

---

## Signal

Emitted by a strategy when it places an order.

| Field | Type | Description |
|-------|------|-------------|
| `order_id` | `int` | Order ID |
| `symbol` | `int` | Symbol ID |
| `side` | `str` | `"buy"` or `"sell"` |
| `order_type` | `str` | `"market"`, `"limit"`, `"stop_market"`, `"stop_limit"`, `"tp_market"`, `"tp_limit"`, `"trailing_stop"`, `"cancel"`, `"cancel_all"`, `"modify"` |
| `price` | `float` | Limit price (0 for market orders) |
| `quantity` | `float` | Order quantity |
| `trigger_price` | `float` | Stop/take-profit trigger |
| `trailing_offset` | `float` | Trailing stop absolute offset |
| `trailing_bps` | `int` | Trailing stop callback rate (basis points) |
| `new_price` | `float` | Modify: updated price |
| `new_quantity` | `float` | Modify: updated quantity |

---

## Runner

Synchronous strategy host. Push market data; strategy callbacks fire before the call returns. Pass `threaded=True` to use a Disruptor ring buffer with strategy callbacks running in a background C++ thread.

```codon
from lrvx.runner import Runner

def on_signal(sig: Signal):
    print(sig.side, sig.quantity, sig.price)

runner = Runner(registry, on_signal)          # synchronous
runner = Runner(registry, on_signal, True)    # threaded

runner.add_strategy(my_strategy)
runner.start()
runner.on_trade(btc, 67000.0, 0.01, True, ts_ns)
runner.on_book_snapshot(btc, bid_prices, bid_qtys, ask_prices, ask_qtys, ts_ns)
runner.stop()
```

### Constructor

```codon
Runner(registry: cobj, on_signal, threaded: bool = False)
```

| Parameter | Description |
|-----------|-------------|
| `registry` | Handle from `lrvx_registry_create()` |
| `on_signal` | Called when a strategy emits an order |
| `threaded` | If `True`, use Disruptor-based consumer thread |

### Methods

| Method | Description |
|--------|-------------|
| `add_strategy(strategy)` | Register a strategy instance and install its event callbacks. A strategy constructed without a `strategy_id` is given one no other strategy on this runner holds; raises `ValueError` when the strategy's explicit id is already attached here |
| `start()` | Start the runner |
| `stop()` | Stop the runner: wait for the callbacks in progress, then call `on_stop`, each strategy's last callback unless another thread goes on reporting order events. A callback must not wait for `on_stop`. A threaded runner may drop the market data still queued: stop the feed and call `drain()` first to have it delivered |
| `drain()` | Return once a threaded runner's strategies have been handed everything published so far. Stop the feed first: while it publishes faster than the callbacks run, there is always something left to wait for. Never call it from a strategy callback |
| `on_trade(symbol, price, qty, is_buy, ts_ns)` | Push a trade tick |
| `on_book_snapshot(symbol, bid_prices, bid_qtys, ask_prices, ask_qtys, ts_ns)` | Push a full L2 snapshot |
| `on_book_top(symbol, has_bid, bid_price, bid_qty, has_ask, ask_price, ask_qty, ts_ns)` | Push a touch-only frame: moves the strategy's touch without a book callback. A side whose has-flag is false is empty |
| `on_bar(symbol, open, high, low, close, volume=0.0, buy_volume=0.0, start_time_ns=0, end_time_ns=0, bar_type=0, bar_type_param=0, close_reason=0)` | Push a closed bar. `bar_type_param` is nanoseconds for time bars, the count for tick bars, and for volume, Renko and range bars the threshold as a raw fixed-point value (1e-8 units, 0.5 = `50000000`) |
| `set_market_data_recorder(recorder_handle)` | Attach a market-data recorder handle so pushed events are also written to a tape |

`symbol` is typed `int`. Codon compiles statically, so there is no duck-typed overload accepting an
object with a `symbol_id` property — resolve the id yourself before calling.

---

## BacktestRunner

Replays OHLCV data through a strategy. Emitted orders go to `SimulatedExecutor` automatically.

```codon
from lrvx.runner import BacktestRunner

bt = BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000.0)
bt.set_strategy(my_strategy)

stats = bt.run_csv("data/btcusdt.csv", "BTCUSDT")
stats = bt.run_ohlcv(timestamps, closes, "BTCUSDT")
stats = bt.run_tape_bars("data/tape", 300.0, "BTCUSDT")
print(stats.return_pct, stats.sharpe_ratio)
```

### Constructor

```codon
BacktestRunner(registry: cobj, fee_rate: float = 0.0004, initial_capital: float = 10_000.0,
               slippage_model: str = "none", slippage_ticks: int = 0,
               slippage_tick_size: float = 0.0, slippage_bps: float = 0.0,
               slippage_impact_coeff: float = 0.0,
               submit_ack_latency_ns: int = 0, submit_ack_jitter_ns: int = 0,
               cancel_ack_latency_ns: int = 0, cancel_ack_jitter_ns: int = 0,
               cancel_ack_seed: int = 42,
               replace_ack_latency_ns: int = 0, replace_ack_jitter_ns: int = 0,
               latency = None)
```

The arguments after `initial_capital` set the built-in executor's slippage and latency with the
names and meaning of the Python runner (see
[BacktestRunner constructor](../python/strategy.md#constructor)); `latency` is a model from
`lrvx.latency` and must outlive the runner. An invalid setting raises `ValueError`.

### Methods

`run_csv`, `run_ohlcv` and `run_bars` take a registered symbol's name. With `symbol=""` they
replay for the first symbol registered.

| Method | Returns | Description |
|--------|---------|-------------|
| `set_strategy(strategy)` | `None` | Attach a strategy and install its event callbacks |
| `run_csv(path, symbol)` | `BacktestStats` | Replay a CSV file (columns: timestamp, open, high, low, close, volume). Raises `ValueError` with the reason on a file that cannot be opened, a row that cannot be parsed or a `symbol` the registry does not hold |
| `run_ohlcv(timestamps, closes, symbol)` | `BacktestStats` | Replay raw arrays (`List[int]` timestamps in ns, `List[float]` closes). Raises `ValueError` on a `symbol` the registry does not hold |
| `run_bars(start_ns, end_ns, opens, highs, lows, closes, volumes, symbol, bar_type=0, bar_type_param=0)` | `BacktestStats` | Replay full OHLCV bars. `Strategy.on_bar` fires; `on_trade` does **not**. Raises `ValueError` on a `symbol` the registry does not hold |
| `run_tape(path)` | `BacktestStats` | Replay one `.lrvx` tape directory. Raises `ValueError` with the reason on a missing or unreadable tape |
| `run_tape_bars(path, interval_seconds, symbol="")` | `BacktestStats` | Replay a `.lrvx` tape as time bars, aggregated while it streams; each closed bar goes to `on_bar` with `run_bars`' fill rules. Same result as `aggregate_time_bars` -> `run_bars` on the tape's trades. `symbol` is required when the tape holds more than one |
| `run_tape_bars_on_ticks(path, interval_seconds, symbol="")` | `BacktestStats` | Decide on bars, fill on ticks: `on_bar` receives the `run_tape_bars` bars, the executor is fed every trade and book record as `run_tape` feeds it. An order sent from bar n's `on_bar` can first match against the first trade stamped at or after the end of bar n (with a submit latency L, the first record at or after the end + L). `symbol` as for `run_tape_bars`. See [Decide on bars, fill on ticks](../../how-to/backtest.md#decide-on-bars-fill-on-ticks) |
| `run_tapes(paths)` | `BacktestStats` | Replay N `.lrvx` tapes merged on read. Raises `ValueError` with the reason on bad paths or overlapping book streams |
| `equity_curve()` | `Tuple[List[int], List[float], List[float]]` | `(timestamps_ns, equity, drawdown_pct)` from the most recent run, all the same length. Raises if no run has completed |
| `trades()` | 9 parallel lists | `(symbol, side, entry_price, exit_price, quantity, pnl, fee, entry_time_ns, exit_time_ns)` for the closed trades of the most recent run. `side` is 0 for long, 1 for short |
| `open_positions()` | 6 parallel lists | `(symbol, side, quantity, entry_price, mark_price, unrealized_pnl)` for the positions the most recent run left open, marked at the last price it replayed per symbol (the last bar's close on bar replay, the last trade on tick replay); ascending symbol id, `side` 0 long, 1 short. Their sum is the stats' `unrealized_pnl`. Raises if no run has completed |
| `close()` | `None` | Free resources |

See [Backtest](backtest.md) for the `BacktestStats` field reference.

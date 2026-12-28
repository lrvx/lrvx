# Record and replay market data with `lrvx tape`

`lrvx tape` captures live market data into a `.lrvx` directory and replays it deterministically. The on-disk format is the same one the engine writes during backtests, so a session you record today drives a backtest tomorrow without conversion.

## Install

```bash
pip install "lrvx[ccxt]"
```

The `[ccxt]` extra pulls in `ccxt.pro` for the live feed. If you have your own data source, attach a `BinaryLogRecorderHook` (or a user `MarketDataRecorderHook` subclass) to the `Runner` directly and skip the extra.

## Record a session

```bash
lrvx tape record bybit BTCUSDT --duration 1h --output ./tapes/bybit-btc-2026-05-07
```

Arguments:

| Argument | Purpose |
|----------|---------|
| `bybit` | Exchange id from ccxt (`bybit`, `bitget`, `binance`, etc). |
| `BTCUSDT` | Symbol. Either flat (`BTCUSDT`) or slash form (`BTC/USDT`); both are accepted. |
| `--duration 1h` | How long to record. Suffixes: `s`, `m`, `h`, `d`. Omit to record until Ctrl+C. |
| `--output PATH` | Destination directory. Created if it does not exist. |

The CLI writes a `.lrvx` segment directory at the output path and rotates segments at `--max-segment-mb` (default 256 MB).

When recording stops, you get a summary:

```
  trades written      : 14523
  book updates written: 9821
```

The command exits with 1 and prints `WRITE-ERRORS: N` when some of the events did not reach the disk.

Recording again into the same directory adds to the tape, so an interrupted recording can be taken up with the same command. Give another symbol, exchange or market a directory of its own: the command numbers its symbols from 1, and refuses an id that already means another symbol ([`E_INPUT_004`](../errors/E_INPUT_004.md)).

Both trades and book updates are captured. The recorder writes them via `BinaryLogWriter` inside C++, so there's no per-event Python callback.

## Inspect a tape

```bash
lrvx tape inspect ./tapes/bybit-btc-2026-05-07
```

Prints the count of each event kind, the first and last exchange timestamps across the tape, and the symbols seen in trades.

## Diff two tapes

```bash
lrvx tape diff ./tapes/run-a ./tapes/run-b
```

Compares trades, book snapshots, book deltas, top-of-book updates, option quotes, and pool-state records in the reader's timestamp order. Books are compared level by level. Receive timestamps, trade IDs, and book sequence numbers are recorder metadata and are ignored.

The result includes per-kind counts for both tapes and labels the events in each mismatch. Python `left_count` and `right_count` retain their trade-count meaning. The divergence index counts all events. An extra event at the end shows a missing event on the shorter side. The command exits 0 for equal tapes, 1 for divergence, and 2 for an input or read error.

`--ts-tolerance-ns N` allows exchange timestamps to differ by up to `N` nanoseconds. `--max-mismatches K` limits the recorded details while the comparison continues to count every event. A cap of zero keeps all mismatches. `--json` emits the structured result.

The comparison streams events and retries with the buffered reader when it encounters a late event. A missing directory raises an error.

The C++ engine provides the same detailed diff to Python, Node, and QuickJS. Codon provides the headline result.

=== "Python"

    ```python
    from lrvx.tape import diff_tapes

    diff = diff_tapes("./tapes/run-a", "./tapes/run-b",
                     max_mismatches=16, field_tolerance_ns=0)
    if not diff.equal:
        print(f"first divergence at index {diff.first_divergence_index}")
        for m in diff.mismatches[:3]:
            print(m)
    ```

=== "Node.js"

    ```javascript
    const lrvx = require('@lrvx/lrvx');

    const diff = lrvx.tapeDiff('./tapes/run-a', './tapes/run-b',
                                { maxMismatches: 16, fieldToleranceNs: 0 });
    if (!diff.equal) {
      console.log(`first divergence at index ${diff.firstDivergenceIndex}`);
      for (const m of diff.mismatches.slice(0, 3)) console.log(m);
    }
    ```

=== "Codon"

    ```python
    from lrvx.tape_diff import diff_tapes

    summary = diff_tapes("./tapes/run-a", "./tapes/run-b")
    if not summary.equal:
        print("first divergence at index", summary.first_divergence_index)
        print("total mismatches recorded:", summary.mismatch_count)
    ```

    Codon exposes the headline summary. For per-record mismatch
    payloads, use the Python or Node binding.

=== "QuickJS"

    ```javascript
    const diff = lrvx.tapeDiff("./tapes/run-a", "./tapes/run-b");
    if (!diff.equal) {
      console.log("first divergence at index " + diff.firstDivergenceIndex);
    }
    ```

## Replay a tape

```bash
lrvx tape replay ./tapes/bybit-btc-2026-05-07 --limit 100
```

Walks the trades in exchange-timestamp order and prints one summary line: how many trades it dispatched and how many the tape holds. `--limit` stops after that many trades; drop it to replay the whole tape. The replay reads the same fixed-point types the engine writes, so prices and quantities round-trip exactly.

For programmatic replay inside a strategy or notebook:

```python
from lrvx.tape import replay_tape

def on_trade(ts_ns, sym_id, price, qty, side):
    print(ts_ns, price, qty, side)

n = replay_tape("./tapes/bybit-btc-2026-05-07", on_trade=on_trade)
print(f"replayed {n} trades")
```

`side` is the aggressor: `0` buy, `1` sell, the same encoding as `lrvx::Side` and as the `TradeRecord` row of [the tape-format spec](../spec/lrvx.md). The C++ replay readers used to decode it the other way round and so inverted the aggressor on every tape; results produced by `ReplayConnector`, `BacktestRunner.run_tape`, `StrategyPump` or `preagg_bars` before that fix need recomputing. The tapes on disk were always correct and need no migration.

## Use it from a strategy

The recorder is a `BinaryLogRecorderHook`. Attach it to any `Runner`, not just the CLI:

```python
import lrvx
from lrvx.tape import make_recorder_hook

registry = lrvx.SymbolRegistry()
sym = registry.add_symbol("bybit", "BTCUSDT", tick_size=0.01)

recorder = make_recorder_hook("./tapes/run-1", max_segment_mb=64)
runner = lrvx.Runner(registry, on_signal=lambda sig: None)
runner.set_market_data_recorder(recorder)

# ... feed events through runner.on_trade(...) ...

recorder.close()
print(recorder.stats())
```

`recorder.stats()` returns a dict with `trades_written`, `book_updates_written`, `bytes_written`, `segments_created`, and `errors`: the events that were refused, and at least 1 when anything else did not reach the disk.

## Historical backfill

`lrvx tape record` is the live capture path. For historical data — anything you need before the recorder was running — there is no built-in backfill CLI. Two reasons: each exchange exposes a different historical surface (some return trades back N days, some only klines, some neither), and the redistribution rules vary. The framework leaves the choice to the strategy author.

The canonical pattern when you want a tape covering past data:

1. Pull the raw history with `ccxt.fetch_ohlcv` (or `fetch_trades` if the exchange supports it). This is plain ccxt — no lrvx layer.
2. Feed the rows into a `Runner` whose `BinaryLogRecorderHook` writes them to a `.lrvx`. The recorder does not care whether the trades are live or replayed from history; the wire format is the same.

```python
import time, ccxt
import lrvx
from lrvx.tape import make_recorder_hook

ex = ccxt.bybit({"enableRateLimit": True})
since_ms = ex.parse8601("2026-04-01T00:00:00Z")
end_ms = ex.parse8601("2026-04-08T00:00:00Z")

registry = lrvx.SymbolRegistry()
sym = registry.add_symbol("bybit", "BTCUSDT", tick_size=0.01)
recorder = make_recorder_hook("./tapes/bybit-btc-apr-week-1", max_segment_mb=64)
runner = lrvx.Runner(registry, on_signal=lambda s: None)
runner.set_market_data_recorder(recorder)

while since_ms < end_ms:
    bars = ex.fetch_ohlcv("BTC/USDT", "1m", since=since_ms, limit=1000)
    if not bars:
        break
    for ts_ms, o, h, l, c, v in bars:
        # one synthetic trade per bar at close price; replace with
        # fetch_trades + per-trade emission for full fidelity if the
        # exchange exposes it.
        runner.on_trade(sym, price=c, qty=v, is_buy=True,
                        ts_ns=ts_ms * 1_000_000)
    since_ms = bars[-1][0] + 60_000
    time.sleep(ex.rateLimit / 1000)

recorder.close()
print(recorder.stats())
```

Use `fetch_trades` when fidelity matters (every print, with native side and id) and `fetch_ohlcv` when you need a longer window than the exchange exposes for trades. Either way the resulting `.lrvx` plugs into backtest the same way as a live recording.

## Limitations

* Trade IDs are written as `0`. Replay deduplicates by `(symbol_id, exchange_ts_ns, price_raw, qty_raw)` instead.
* The format version is `v1`. A reader from a newer lrvx release reads v1 tapes; a v1 reader does not read newer tapes. Migration paths come with the public format spec.

## Runnable example

A complete record-then-replay round-trip with synthetic trades, no ccxt needed:

```python
--8<-- "examples/python_tape_roundtrip.py"
```

Runs in CI as the regression test for the recorder hook plus
replay reader.

## See also

* [Backtest with realistic fills](backtest-realistic-fills.md). Drive a backtest off a recorded tape.
* [CCXT adapter](ccxt-adapter.md). The live-feed source that `lrvx tape record` wraps.

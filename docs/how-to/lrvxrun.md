# Record a strategy run as `.lrvxrun`

A `.lrvx` tape holds what the exchange sent. A `.lrvxrun` directory holds what the strategy did with it: the signals, order events, and fills it produced. The two formats live next to each other so a viewer or a diff tool can line them up on one timeline.

This page covers the write-then-read loop. Format details live in the [lrvxrun spec](../spec/lrvxrun.md).

## When to write a `.lrvxrun`

- During a backtest, so the viewer can scrub through signals and orders alongside the input tape.
- During paper trading, so a post-run diff confirms the strategy did what its expected output says it should.
- During live trading, when you want a structured trace separate from the engine log.
- Inside a `lrvx bundle pack` artifact as the canonical "expected output". `lrvx bundle pack` writes it to `expected.lrvxrun/`.

## Quick start

```python
from lrvx._lrvx import (
    FillLiquidity, OrderEventKind, TapeRef, TraceReader, TraceRecorder,
)

rec = TraceRecorder(
    path="run.lrvxrun",
    strategy_id="ratio-cross",
    strategy_hash="sha256:abc",
    run_started_ns=1_700_000_000_000_000_000,
    tape_refs=[TapeRef("BTCUSDT.lrvx", "sha256:def", 0, 0)],
)
rec.write_signal(
    run_ts_ns=1_700_000_000_100_000_000,
    signal_id=42,
    name="ratio-cross",
    symbol_ids=[1, 2],
    payload=b'{"src":"ETH","dst":"BTC"}',
)
rec.write_order_event(
    run_ts_ns=1_700_000_000_200_000_000,
    order_id=7,
    parent_signal_id=42,
    symbol_id=1,
    event_kind=OrderEventKind.SUBMIT,
    side=0,
    order_type=1,
    price_raw=5_000_000_000_000,
    qty_raw=100_000_000,
)
rec.write_fill(
    run_ts_ns=1_700_000_000_300_000_000,
    order_id=7,
    fill_id=12345,
    price_raw=5_000_000_000_000,
    qty_raw=100_000_000,
    liquidity=FillLiquidity.MAKER,
)
rec.close()

reader = TraceReader("run.lrvxrun")
print(reader.strategy_id, len(reader.read_all_signals()))
```

## Keeping a run across restarts

Use a fresh directory for each run. If it already contains `manifest.json` or any of the three segment files, `TraceRecorder` raises `RuntimeError` and leaves the old trace alone. To discard a previous run deliberately, pass `overwrite=True`. This removes the old manifest and all three known segment files, even for event types the next run never writes. Other files stay in place. Never point two writers at the same directory.

By default, `flush_every=1` flushes each record to the operating system. If the process stops without closing, open the directory with `TraceReader` to recover complete records. For high-volume runs, `flush_every=1000` flushes each segment every thousand records. Zero leaves flushing to the stream buffer and `close()`. Larger batches and zero can lose the records still buffered when a process stops. A flush does not guarantee persistence through a power failure.

The C++ options are `TraceRecorderOptions::overwrite` and `TraceRecorderOptions::flush_every`.

## Multi-symbol decisions

A signal can carry several symbol ids. A pair-trade signal that goes long ETH and short BTC lists both. Like every write, this comes before `rec.close()`:

```python
rec.write_signal(
    run_ts_ns=now_ns,
    name="pair-rotate",
    symbol_ids=[btc_id, eth_id],
    flags=lrvx._lrvx.SIGNAL_FLAG_REBALANCE,
    payload=b'{"target_ratio": 0.5}',
)
```

This is why `.lrvxrun` does not live inside `.lrvx`. A tape captures one feed for one symbol; writing a cross-symbol decision into one of those tapes would lie about its scope. The trace lists the symbols a signal touches; each tape stays scoped to its own feed.

## Aligning trace events with tape events

Every record carries two timestamps:

- `run_ts_ns` is wall-clock when the strategy emitted the event.
- `feed_ts_ns` is the tape event timestamp that triggered the decision.

To line up a trace against the tape that produced it, merge on `feed_ts_ns`. To inspect strategy behavior on its own wall clock (latency between feed event and decision, for instance), order by `run_ts_ns`. A diff tool comparing two runs against the same tape uses `feed_ts_ns` as the alignment key.

If a record was not triggered by a specific tape event (a periodic rebalance, an order placed by hand), set `feed_ts_ns = 0`.

## Reading back

The reader returns parsed records in the order they were written. If a run never wrote a given record kind, its accessor returns an empty list; the format does not require every segment file to exist.

```python
reader = TraceReader("run.lrvxrun")
print("strategy:", reader.strategy_id)
print("tapes:", [t["path"] for t in reader.tape_refs])
for s in reader.read_all_signals():
    print(s["run_ts_ns"], s["name"], s["symbol_ids"])
for e in reader.read_all_order_events():
    print(e["run_ts_ns"], e["order_id"], e["event_kind"])
for f in reader.read_all_fills():
    print(f["run_ts_ns"], f["order_id"], f["price_raw"], f["qty_raw"])
```

A signal has two id fields. `signal_id` is the low 32 bits and `signal_id64` is the whole id; in
C++ they are `SignalRecord::signal_id` and `SignalRecord::signalId64()`. They are equal for an id
below 2^32. A signal a runner captured carries the id of the order it asks for,
`(subscriber id << 32) + n`: join it to that order's events on `signal_id64 == order_id`, and to
the events the C++ capture listener writes on `parent_signal_id` as well.

`write_signal` takes the whole 64-bit id in `signal_id=`, so an order id can be passed as it is.

## What is in a `.lrvxrun` directory

```
run.lrvxrun/
├── manifest.json         strategy id, hash, tape refs, segment index
├── signals-000000.bin    SignalRecord frames
├── orders-000000.bin     OrderEventRecord frames
└── fills-000000.bin      FillRecord frames
```

`manifest.json` is JSON; the segment files are little-endian binary with the same `FrameHeader` and CRC layout as `.lrvx`. Segment files only exist for kinds the recorder actually wrote; an empty run produces only `manifest.json`.

### When the disk is full

A `write_*` call raises `RuntimeError` when its record does not get to the file, and so does every later one for the same file. With buffering enabled, a write failure can surface later in `close()`.

What was written before that is not lost. `close()` cuts each file after its last whole record, and `TraceReader` reads the bundle as usual. It cannot tell that the trace is incomplete, only the error of `close()` does. If there is no room for `manifest.json` either, `close()` says so; free some space and call it again.

### Reading a bundle you did not write

A `.lrvxrun` is meant to travel, so the reader treats one as untrusted input.
It raises `std::runtime_error` (`RuntimeError` in Python) rather than reading
past the end of a segment or outside the bundle directory:

- A record whose declared name, symbol-list or payload length runs past its own
  frame is rejected. Those lengths live inside the bytes the frame CRC covers,
  so a checksum that matches proves nothing about them.
- A segment name in the manifest has to be a relative path inside the bundle.
  An absolute path, or one that climbs out with `..`, is refused.

A bundle written by the recorder never hits either case.

## See also

- [lrvxrun spec v1.0](../spec/lrvxrun.md). Wire layout, manifest schema, frame types.
- [lrvx spec v1.0](../spec/lrvx.md). The companion market-data format.
- [Record and replay tapes](tape-record.md). The CLI surface for the input side.

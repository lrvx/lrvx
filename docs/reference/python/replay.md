# Replay

Read, write, and record market data in lrvx binary format. Supports LZ4 compression, time-range filtering, and symbol filtering.

## inspect()

Quick summary of a data directory without loading all data.

```python
info = lrvx.inspect(data_dir="./data")
print(f"Events: {info['total_events']}, Duration: {info['duration_seconds']:.0f}s")
```

**Returns dict:**

| Key | Type | Description |
|-----|------|-------------|
| `first_event_ns` | `int` | Earliest event timestamp (see below) |
| `last_event_ns` | `int` | Latest event timestamp (see below) |
| `total_events` | `int` | Total event count |
| `segment_count` | `int` | Number of segment files |
| `total_bytes` | `int` | Total data size |
| `duration_seconds` | `float` | `last_event_ns - first_event_ns`, in seconds |
| `fully_indexed` | `bool` | Whether all segments have indexes |

`first_event_ns` / `last_event_ns` are exact for every segment flagged
`Sorted` (a compressed one costs reading its index and one block). A segment
without the `Sorted` flag contributes the first and last event it *wrote*,
which need not be its earliest and latest: finding those would take a walk of
the whole segment. `DataReader.summary()` and `DataReader.time_range()` report
the same values. See [Reported time range](../api/replay/binary_log_reader.md#reported-time-range).

---

## DataReader

Read trades and book updates from binary log files.

```python
reader = lrvx.DataReader(
    data_dir="./data",
    from_ns=None,             # start timestamp filter
    to_ns=None,               # end timestamp filter
    symbols=None,             # list of symbol IDs to filter
    reorder_window_ns=None,   # cross-block reorder window (default 10s)
    order_segments_by_time=True,  # False: read segments in file-name order
    skip_segments_by_time=True,   # False: decode every segment of a ranged read
)
```

Segments are read in time order of their first event, not in file-name order, so a tape filled out of order (day 3 imported before day 1) still reads forward in time. `Sorted` segments whose ranges overlap are merged event by event, with equal timestamps going to the segment whose file name sorts first. A segment without the `Sorted` flag, such as one still being written, keeps its file-name position. See [Ordering guarantee](../api/replay/binary_log_reader.md#ordering-guarantee).

With `from_ns` or `to_ns` set, segments whose proven time bounds lie outside the range are not decoded (`stats()["segments_skipped"]`); `skip_segments_by_time=False` decodes every segment. The events returned are the same either way. See [Time-ranged reads](../api/replay/binary_log_reader.md#time-ranged-reads).

`reorder_window_ns` controls the bounded reorder buffer used by `run()` and `streamForEach` on segments without the `Sorted` flag. Events arriving more than `reorder_window_ns` behind the watermark are dropped and counted in `stats()["late_dropped"]`; with `strict_ordering=True` the first one raises `LrvxError(code="E_DATA_002")`. A negative window raises `E_VAL_002`. See [Aggregate tape events](../../how-to/aggregate-tape-events.md#out-of-order-tapes-and-the-reorder-buffer) for details.

A `data_dir` that does not exist raises `FileNotFoundError` with its path. A directory without segments is an empty tape.

### Methods

#### `summary() -> dict`

Dataset summary (same keys as `inspect()` plus `data_dir` and `symbols`).

#### `count() -> int`

Total event count.

#### `symbols() -> set[int]`

Set of available symbol IDs.

#### `time_range() -> tuple[int, int] | None`

`(start_ns, end_ns)`: the earliest and latest event timestamp, the same values
as `summary()["first_event_ns"]` / `["last_event_ns"]` (exact for `Sorted`
segments; see [inspect()](#inspect)). `None` if empty.

#### `read_trades() -> ndarray`

Read all trades as a numpy structured array with `PyTrade` dtype.

```python
trades = reader.read_trades()
prices = trades['price_raw'] / 1e8
quantities = trades['qty_raw'] / 1e8
```

#### `read_trades_from(start_ts_ns) -> ndarray`

Read trades starting from a given timestamp.

```python
trades = reader.read_trades_from(start_ts_ns=1704067200_000_000_000)
```

#### `read_option_quotes_from(start_ts_ns) -> ndarray`

Read option quotes (mark price, implied vol, index price, open interest) from a
given timestamp as a numpy structured array with `PyOptionQuote` dtype.

```python
quotes = reader.read_option_quotes_from(start_ts_ns=1704067200_000_000_000)
marks = quotes['mark_price_raw'] / 1e8
ivs = quotes['iv_raw'] / 1e8
```

The walk is bounded by the reader's `to_ns`: quotes stamped at or past `to_ns`
are dropped, and the walk itself aborts once the event cursor passes
`to_ns` plus a 10-minute reorder slack. Without that bound a huge segment can
exhaust memory before the window ends.

#### `read_bbo() -> ndarray`

Read top-of-book (best bid/ask) from every book update event as a numpy structured array with `PyBBO` dtype.

```python
bbos = reader.read_bbo()
mids = (bbos['bid_price_raw'] + bbos['ask_price_raw']) / 2 / 1e8
```

#### `read_bbo_from(start_ts_ns) -> ndarray`

Same as `read_bbo()` but starts iterating from the first event whose `exchange_ts_ns >= start_ts_ns`.

```python
bbos = reader.read_bbo_from(start_ts_ns=1704067200_000_000_000)
```

#### `read_book_updates() -> tuple[ndarray, ndarray]`

Read every book update event with full depth. Returns `(headers, levels)`:

- `headers` — structured array of `PyBookUpdateHeader`. Each row carries `level_offset`, `bid_count`, `ask_count` for slicing the levels array.
- `levels` — single flat structured array of `PyLevel` shared by all events; bids first, then asks, per event.

```python
headers, levels = reader.read_book_updates()
for h in headers:
    off, nb, na = h['level_offset'], h['bid_count'], h['ask_count']
    bids = levels[off : off + nb]
    asks = levels[off + nb : off + nb + na]
```

#### `read_book_updates_from(start_ts_ns) -> tuple[ndarray, ndarray]`

Same as `read_book_updates()` but starts iterating from the first event whose `exchange_ts_ns >= start_ts_ns`.

```python
headers, levels = reader.read_book_updates_from(start_ts_ns=1704067200_000_000_000)
```

#### `stats() -> dict`

Reader statistics.

| Key | Type | Description |
|-----|------|-------------|
| `files_read` | `int` | Segment files read |
| `segments_skipped` | `int` | Segments not decoded because their recorded time bounds lie outside `from_ns`/`to_ns` |
| `events_read` | `int` | Total events processed |
| `trades_read` | `int` | Trade events |
| `book_updates_read` | `int` | Book update events |
| `bytes_read` | `int` | Segment-file bytes read as event data: every frame (header and payload) of an uncompressed segment, every block (header and compressed payload) of a compressed one. The segment header, the index and the directory scan are not counted, and a segment the range skips adds nothing, so a full read counts the bytes between each segment's header and its index. The same on every read path and thread count |
| `crc_errors` | `int` | Frames skipped because their payload failed its CRC (or, of a known type, was too short to parse). The read goes on with the next frame |
| `late_dropped` | `int` | Events dropped for arriving past `reorder_window_ns` |
| `unknown_frames_skipped` | `int` | Frames of a record type this build does not know, stepped over by their length |
| `segments_reordered` | `int` | Segments read at a different position than their file name gives them |
| `segments_interleaved` | `int` | Segments whose events were merged with another segment's because their time ranges overlap |
| `segments_truncated` | `int` | Segments whose read stopped early on data that cannot be decoded: a compressed block that fails to decompress or has a bad header, an uncompressed frame claiming more than 10 MiB. The rest of such a segment is not delivered; the read goes on with the next segment |
| `segments_unreadable` | `int` | Segment files left out because they cannot be opened or do not start with a valid segment header (a file of 0 bytes included). Counted once, at the first read, and logged with their path; the other segments are read. A segment with a valid header and no events is not one |

Counters accumulate over the reader's lifetime, on every read path and thread
count.

#### `run(aggregators, n_threads=0, progress_callback=None, progress_interval_ms=1000) -> bool`

Single-pass streaming aggregator dispatch. Walks the tape once and forwards each event to every aggregator's `onEvent`, then calls `finalize()` once on each. The GIL is released for the whole walk; aggregators must be self-contained. An empty list is a no-op with no decompression.

```python
reader.run([stats, peaks, quantiles])           # n_threads=0 → auto
reader.run([stats, peaks, quantiles], 4)        # 4 workers
reader.run([stats, peaks, quantiles], 1)        # explicit single-thread

def on_progress(pct, cursor_ts_ns):
    print(f"{pct:.1%} @ {cursor_ts_ns}")
    return True                                  # return False to cancel

reader.run([stats], n_threads=1, progress_callback=on_progress,
           progress_interval_ms=500)
```

Every `n_threads` delivers events in the order `n_threads=1` does: `Sorted`
segments whose time ranges overlap are merged event by event on one thread,
and only the other segments are partitioned across workers. See
[Parallel execution](../../how-to/aggregate-tape-events.md#parallel-execution).

`progress_callback` fires inside the run loop at most once per
`progress_interval_ms` with `(pct: float in [0, 1], cursor_ts_ns: int)`, the
cursor being the last event delivered. A run that completes ends with one
more call at `1.0` and that same cursor.
Returning `False` cancels the run; raising stops it and re-raises after
`finalize()`. Progress is reported only on the single-thread path — multi-thread
runs ignore the callback, because per-event GIL re-acquisition would defeat the
parallelism.

`n_threads` policy:

- `0` (default): auto, resolved to `min(blocks_per_segment / 2, hardware_concurrency())`.
- `1`: explicit single-thread.
- `>1`: explicit worker count, capped to the effective block count per segment.

Parallel mode partitions the segment at the compressed-block level. Each worker holds a panel cloned via `cloneEmpty()` and walks its assigned block range; results merge via `merge()` before `finalize()`. See [Aggregate tape events](../../how-to/aggregate-tape-events.md#parallel-execution) for boundary semantics on sliding-window aggregators.

#### `segment_files() -> list[str]`

Segment file paths, in file-name order. Like `segments()`, it scans the
directory on first use, so a fresh reader answers without a prior read.

#### `segments() -> list[dict]`

Segment metadata, in file-name order.

| Key | Type | Description |
|-----|------|-------------|
| `path` | `str` | File path |
| `first_event_ns` | `int` | First event timestamp |
| `last_event_ns` | `int` | Last event timestamp |
| `event_count` | `int` | Events in segment |
| `has_index` | `bool` | Whether segment has an index |

### PyTrade Dtype

| Field | Type | Description |
|-------|------|-------------|
| `exchange_ts_ns` | `int64` | Exchange timestamp (ns) |
| `recv_ts_ns` | `int64` | Local receive timestamp (ns) |
| `price_raw` | `int64` | Price * 10^8 |
| `qty_raw` | `int64` | Quantity * 10^8 |
| `trade_id` | `uint64` | Exchange trade ID |
| `symbol_id` | `uint32` | Symbol ID |
| `side` | `uint8` | 0 = buy, 1 = sell |

What `recv_ts_ns` holds depends on who wrote the tape: see [Receive time](../../spec/lrvx.md#receive-time).

### PyBBO Dtype

| Field | Type | Description |
|-------|------|-------------|
| `exchange_ts_ns` | `int64` | Exchange timestamp (ns) |
| `recv_ts_ns` | `int64` | Local receive timestamp (ns) |
| `seq` | `int64` | Exchange sequence number |
| `symbol_id` | `uint32` | Symbol ID |
| `event_type` | `uint8` | 0 = snapshot, 1 = delta, 2 = top-of-book (the record byte, not the frame type) |
| `bid_price_raw` | `int64` | Best bid price * 10^8 (0 if absent) |
| `bid_qty_raw` | `int64` | Best bid quantity * 10^8 |
| `ask_price_raw` | `int64` | Best ask price * 10^8 (0 if absent) |
| `ask_qty_raw` | `int64` | Best ask quantity * 10^8 |

### PyBookUpdateHeader Dtype

| Field | Type | Description |
|-------|------|-------------|
| `exchange_ts_ns` | `int64` | Exchange timestamp (ns) |
| `recv_ts_ns` | `int64` | Local receive timestamp (ns) |
| `seq` | `int64` | Exchange sequence number |
| `symbol_id` | `uint32` | Symbol ID |
| `bid_count` | `uint16` | Number of bid levels for this event |
| `ask_count` | `uint16` | Number of ask levels for this event |
| `level_offset` | `uint32` | Index of this event's first level in the levels array |
| `event_type` | `uint8` | 0 = snapshot, 1 = delta, 2 = top-of-book (the record byte, not the frame type) |

### PyLevel Dtype

| Field | Type | Description |
|-------|------|-------------|
| `price_raw` | `int64` | Price * 10^8 |
| `qty_raw` | `int64` | Quantity * 10^8 |
| `side` | `uint8` | 0 = bid, 1 = ask |

### PyOptionQuote Dtype

Mixed scales: `mark_price_raw`, `index_price_raw`, `underlying_price_raw`,
`bid_price_raw` and `ask_price_raw` use `PRICE_SCALE` (10^8); `iv_raw`,
`bid_iv_raw` and `ask_iv_raw` use 10^8; `bid_size_raw`, `ask_size_raw` and
`open_interest_raw` use `QUANTITY_SCALE` (10^8).

| Field | Type | Description |
|-------|------|-------------|
| `exchange_ts_ns` | `int64` | Exchange timestamp (ns) |
| `recv_ts_ns` | `int64` | Local receive timestamp (ns) |
| `mark_price_raw` | `int64` | Mark price * 10^8 |
| `index_price_raw` | `int64` | Spot index price * 10^8 |
| `underlying_price_raw` | `int64` | Per-expiry forward used for pricing / moneyness * 10^8 |
| `iv_raw` | `int64` | Mark implied vol * 10^8 |
| `bid_price_raw` | `int64` | Best bid * 10^8 |
| `ask_price_raw` | `int64` | Best ask * 10^8 |
| `bid_size_raw` | `int64` | Best bid size * 10^8 |
| `ask_size_raw` | `int64` | Best ask size * 10^8 |
| `bid_iv_raw` | `int64` | Implied vol at the bid * 10^8 |
| `ask_iv_raw` | `int64` | Implied vol at the ask * 10^8 |
| `open_interest_raw` | `int64` | Open interest * 10^8 |
| `symbol_id` | `uint32` | Symbol ID |
| `instrument` | `uint8` | Instrument kind |

---

## DataWriter

Write trade data to binary log files.

```python
writer = lrvx.DataWriter(
    output_dir="./output",
    max_segment_mb=256,
    exchange_id=0,
    compression="none",   # "none" or "lz4"
)
```

`max_segment_mb=0` is the 256 MB default, for `DataWriter` and `BinaryLogRecorderHook` alike. It
used to be a bound of zero bytes, which gave every event a segment of its own.

`DataWriter` writes no `metadata.json`, so its tapes have no symbol names; `MergedTapeReader` needs
one. Use `BinaryLogRecorderHook` for those.

### Methods

#### `write_trade(exchange_ts_ns, recv_ts_ns, price, qty, trade_id, symbol_id, side) -> bool`

Write a single trade. Returns `True` on success. `side` is `0` (buy) or `1` (sell). Another
side, and a price or a quantity that is NaN, infinite or too large for `Price` or `Quantity`,
raises `ValueError`. A negative price is allowed.

```python
writer.write_trade(
    exchange_ts_ns=1704067200_000_000_000,
    recv_ts_ns=1704067200_001_000_000,
    price=50000.0,
    qty=1.5,
    trade_id=12345,
    symbol_id=1,
    side=0,
)
```

#### `write_trades(exchange_ts_ns, recv_ts_ns, prices, quantities, trade_ids, symbol_ids, sides) -> int`

Vectorized write from numpy arrays. Returns number of trades written. A value that
`write_trade` refuses raises `ValueError` with the number of its row, counted from 0, and
nothing is written.

```python
count = writer.write_trades(
    exchange_ts_ns=ts_array,
    recv_ts_ns=recv_array,
    prices=price_array,
    quantities=qty_array,
    trade_ids=id_array,
    symbol_ids=sym_array,
    sides=side_array,
)
```

#### `write_book(exchange_ts_ns, recv_ts_ns, seq, symbol_id, is_snapshot=False, bids=None, asks=None, update_type=None) -> bool`

Write a single book update. `bids` and `asks` are [`PyLevel`](#pylevel-dtype)
structured arrays; `None` writes no levels on that side. Prices and quantities
are integers at 10^8, and `side` is ignored, since the argument says it. An array
without exactly these fields, such as an `(n, 2)` array of prices and quantities,
raises `TypeError` and writes nothing. `update_type` is the record byte that
`read_book_updates()` returns in `event_type`: `0` snapshot, `1` delta, `2`
top-of-book. When given it decides the type; `is_snapshot` is the older
two-way form, and `is_snapshot=True` with an `update_type` other than `0`
raises `ValueError`.

```python
LEVEL = np.dtype([('price_raw', 'i8'), ('qty_raw', 'i8'), ('side', 'u1')])

def as_levels(prices, quantities):
    levels = np.zeros(len(prices), dtype=LEVEL)
    levels['price_raw'] = np.rint(np.asarray(prices) * 1e8)
    levels['qty_raw'] = np.rint(np.asarray(quantities) * 1e8)
    return levels

bid_levels = as_levels([99.99, 99.98], [1.5, 4.0])
ask_levels = as_levels([100.01, 100.02], [2.0, 3.5])

writer.write_book(
    exchange_ts_ns=1704067200_000_000_000,
    recv_ts_ns=1704067200_001_000_000,
    seq=42,
    symbol_id=1,
    is_snapshot=True,
    bids=bid_levels,
    asks=ask_levels,
)

writer.write_book(
    exchange_ts_ns=1704067200_002_000_000,
    recv_ts_ns=1704067200_002_000_000,
    seq=43,
    symbol_id=1,
    bids=bid_levels[:1],
    asks=ask_levels[:1],
    update_type=2,  # a top: one level per side
)
```

#### `write_books(headers, levels) -> int`

Batched book writer. Takes the same `(headers, levels)` pair that
`DataReader.read_book_updates()` returns, so a read/write round-trip is
lossless: `event_type` is the record byte, `0` snapshot, `1` delta, `2` top.
Rows from `MergedTapeReader.read_books()` carry frame types (`2`, `3`, `6`) in
the same field and need mapping first. A row with `event_type` above `2`,
or one whose levels reach past the end of `levels`, raises `ValueError` before
anything is written, and `headers` or `levels` without the fields of
`PyBookUpdateHeader` and `PyLevel` raise `TypeError`.

#### `write_option_quotes(exchange_ts_ns, recv_ts_ns, mark_prices, index_prices, ivs, open_interest, symbol_ids, bid_prices=None, ask_prices=None, underlying_prices=None, bid_sizes=None, ask_sizes=None, bid_ivs=None, ask_ivs=None) -> int`

Bulk-write option quotes. `mark_prices` / `index_prices` are doubles at
`PRICE_SCALE`, `ivs` are doubles (e.g. `0.65`), `open_interest` is a double at
`QUANTITY_SCALE`. The trailing arguments are optional and default to zero:
`bid_prices` / `ask_prices` and `bid_sizes` / `ask_sizes` give the touch the
fill model crosses; `underlying_prices` is the per-expiry forward used for
pricing and moneyness, as opposed to `index_prices` (spot index); `bid_ivs` /
`ask_ivs` are the vol at each touch. Returns the count written.

Zero means no quote. A NaN or an infinite value raises `LrvxError`
[`E_VAL_002`](../../errors/E_VAL_002.md) with its column and row, and nothing
is written: fill the gaps with `fillna(0)` first.

#### `flush()`

Flush buffered data to disk. Raises `LrvxError`
[`E_IO_002`](../../errors/E_IO_002.md) when some of the events did not reach
it, with the file and the reason.

#### `close()`

Close the writer and finalize all segments. Raises as `flush()` does.

#### `stats() -> dict`

Writer statistics.

| Key | Type | Description |
|-----|------|-------------|
| `bytes_written` | `int` | Total bytes |
| `events_written` | `int` | Total events |
| `segments_created` | `int` | Segment files created |
| `trades_written` | `int` | Trade events |
| `book_updates_written` | `int` | Book update events |
| `blocks_written` | `int` | Data blocks |
| `uncompressed_bytes` | `int` | Uncompressed size |
| `compressed_bytes` | `int` | Compressed size |

#### `current_segment_path() -> str`

Path of the current segment being written.

---

## BinaryLogRecorderHook

Built-in `.lrvx` recorder. Plug into a `Runner` via
`runner.set_market_data_recorder(hook)`. Lifecycle is driven by the
engine; both trades and book updates are captured.

```python
hook = lrvx.BinaryLogRecorderHook(
    "./recordings",
    max_segment_mb=256,
    exchange_id=0,
    compression="none",       # or "lz4"
    exchange_name="binance",
    instrument_type="perpetual",
)
hook.add_symbol(1, "BTCUSDT", base="BTC", quote="USDT",
                price_precision=2, qty_precision=6)
runner.set_market_data_recorder(hook)
```

`exchange_name` is stamped into the recording's `metadata.json` as
`metadata.exchange`, and `instrument_type` as `metadata.instrument_type`
(`"spot"`, `"perpetual"`, `"futures"`, `"option"`). `MergedTapeReader` keys
symbols by `(exchange, name)` — tapes recorded without an exchange name refuse
to merge.

### Methods

#### `add_symbol(symbol_id, name, base="", quote="", price_precision=8, qty_precision=8)`

Register a symbol in the recording metadata. Raises `LrvxError`
[`E_INPUT_004`](../../errors/E_INPUT_004.md) when the id is that of another
symbol, in this recording or in the `metadata.json` of the segments that are
in `output_dir` already.

#### `flush()`

Flush buffered bytes to disk.

#### `close()`

Stop the underlying writer (idempotent — also called by the engine's
on-stop lifecycle).

#### `current_segment_path() -> str`

Path of the segment currently being written. Empty before `start()`.

#### `stats() -> dict`

| Key | Type | Description |
|-----|------|-------------|
| `trades_written` | `int` | Trades recorded |
| `book_updates_written` | `int` | Book updates recorded |
| `bytes_written` | `int` | Bytes written |
| `segments_created` | `int` | Segments written |
| `errors` | `int` | Events that were refused, and at least 1 when anything else did not reach the disk. Look at it after `close()`, which does not raise |

The numbers cover all runs of the hook.

### Recording into the same directory again

A second recording into a directory, after a restart for example, adds its
symbols and counts to the `metadata.json` there. An id that would stand for two
symbols, or another `exchange_name` or `instrument_type`, raises
[`E_INPUT_004`](../../errors/E_INPUT_004.md) before anything is written.
`metadata.json` is there from the first event on; until the recording ends its
counts are 0, which means "not known".

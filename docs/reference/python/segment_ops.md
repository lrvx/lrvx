# Segment Operations

Utilities for merging, splitting, exporting, validating, and partitioning binary log data.

## Output files and damaged inputs

`merge`, `split`, `export_data`, `recompress`, `extract_symbols` and `extract_time_range` write to a
temporary file in the directory of the output and rename it over the output when it is complete:

- The output may be the input itself, or one of the inputs of `merge`. Only the text formats of
  `export_data` (`"csv"`, `"json"`, `"jsonlines"`) refuse that.
- After a failure a file that was at the output is as it was.
- When nothing matched, no segment is written and a file at the output stays.

An input that is damaged, so that some of it cannot be decoded or does not match its checksum, is a
failure that names the file, and nothing is written; `merge` and `merge_dir` have a rule of their
own, below. The tail of a segment that is still being written, cut short at the end of the file, is
not damage.

### `metadata.json`

A segment written to another directory takes the `metadata.json` of its input directory with it:
the exchange, the scales, and the names of the symbols the segment holds. The counts and the time
range are those of the events written. Text that differs between the input directories is left out,
and a `metadata.json` that is already at the output is extended.

None is written, and one at the output stays as it is, when

- an input directory has none, or the inputs are of different exchanges, kinds of instrument or
  scales;
- the output directory holds other segments and no `metadata.json`. A list without their symbols
  would make `MergedTapeReader` leave their events out.

The log says why. When the files give one symbol id to two instruments, an event of that symbol
cannot be written, and the operation fails with an error that names the symbol.

## Merge

### `merge(input_paths, output_dir, output_name="merged", compression="none", sort=True) -> dict`

Merge multiple segment files into one. `output_name` gets the extension `.lrvx` when it has no
extension of a segment (`.lrvx`, `.floxlog`).

```python
result = lrvx.merge(
    input_paths=["seg1.lrvx", "seg2.lrvx"],
    output_dir="./merged",
    output_name="combined",
    compression="lz4",
    sort=True,
)
print(f"Merged {result['segments_merged']} segments, {result['events_written']} events")
```

**Returns dict:**

| Key | Type | Description |
|-----|------|-------------|
| `success` | `bool` | `True` only when every input was merged and at least one event was written |
| `output_path` | `str` | Output file path, `""` when no file was written |
| `segments_merged` | `int` | Input segments that were read whole |
| `events_written` | `int` | Events in output |
| `bytes_written` | `int` | Size of the output file |
| `errors` | `list` | Error messages |

### `merge_dir(input_dir, output_dir) -> dict`

Merge all segments in a directory (shorthand for `merge`). The output is named after the current
time, `<time_ns>_merged.lrvx`, so every call writes a new file. A second call with the same
`output_dir` leaves the first file there, and a reader of that directory gets every event twice.
Use an empty `output_dir`, or `merge` with a fixed `output_name`.

```python
result = lrvx.merge_dir("./raw_data", "./merged_data")
```

A segment that cannot be opened is skipped and listed in `errors` as `"Cannot open: <path>"`; a
damaged one is listed too and gives the events that could be read. The others are still merged,
`segments_merged` counts them, and `success` is `False` because `errors` is not empty. `merge`
follows the same rule. A partial result does not replace a file: if one is at the output it stays,
`errors` says so, and `events_written` and `bytes_written` are 0. With `merge_dir` no file is at the
new name, so the partial file is written: check `success` before you read it.

---

## Split

### `split(input_path, output_dir, mode="time", time_interval_ns=3600000000000, events_per_file=1000000, bytes_per_file=268435456) -> dict`

Split a segment file into multiple files.

```python
result = lrvx.split(
    input_path="large_file.lrvx",
    output_dir="./split",
    mode="time",
    time_interval_ns=3600_000_000_000,  # 1 hour
)
```

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `mode` | `str` | `"time"` | Split mode: `"time"`, `"event_count"`, `"size"`, `"symbol"` |
| `time_interval_ns` | `int` | 1 hour | Time interval for `"time"` mode |
| `events_per_file` | `int` | 1000000 | Events per file for `"event_count"` mode |
| `bytes_per_file` | `int` | 256 MB | Size at which `"size"` mode starts the next file |

The files are put in place together, when the whole input was read and all of them are written. A
name that an earlier file of the same call has gets `_2`, `_3`, ... before the extension, for
example when an event goes back to an earlier hour.

A file that is there already is replaced when it is the input or the same part from an earlier call,
so the same call can be repeated. Any other file under the name of a part, for example a part of
another recording, is an error (`there is another file of this name`), and nothing is written.

**Returns dict:**

| Key | Type | Description |
|-----|------|-------------|
| `success` | `bool` | Whether split succeeded |
| `output_paths` | `list[str]` | Output file paths |
| `segments_created` | `int` | Files created |
| `events_written` | `int` | Total events |
| `errors` | `list` | Error messages |

---

## Export

### `export_data(input_path, output_path, format="csv", from_ns=None, to_ns=None, symbols=None) -> dict`

Export binary data to CSV, JSON, or JSONLines.

```python
result = lrvx.export_data(
    input_path="data.lrvx",
    output_path="trades.csv",
    format="csv",
    symbols=[1, 2],
)
```

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `format` | `str` | `"csv"` | Output format: `"csv"`, `"json"`, `"jsonlines"`, `"binary"` |
| `from_ns` | `int` | `None` | Start timestamp filter |
| `to_ns` | `int` | `None` | End timestamp filter |
| `symbols` | `list[int]` | `None` | Symbol ID filter |

In the text formats prices and quantities are the raw integers of the tape: divide them by `1e8`
to get the decimal value. The JSON keys are `price_raw` and `qty_raw`. The CSV has a row for every event, with the event kind in the column
`type`. A book row has `price` and `qty` 0 and only the number of levels.

**Returns dict:**

| Key | Type | Description |
|-----|------|-------------|
| `success` | `bool` | Whether export succeeded |
| `output_path` | `str` | Output file path |
| `events_exported` | `int` | Events exported |
| `bytes_written` | `int` | Size of the output file |
| `errors` | `list` | Error messages |

---

## Other Operations

### `recompress(input_path, output_path, compression="lz4") -> bool`

Re-compress a segment file. Returns `True` on success, `False` when the input cannot be read whole
or the output cannot be written.

```python
ok = lrvx.recompress("uncompressed.lrvx", "compressed.lrvx", "lz4")
```

### `extract_symbols(input_path, output_path, symbols) -> int`

Extract specific symbols to a new file. Returns event count.

```python
count = lrvx.extract_symbols("all_data.lrvx", "btc_only.lrvx", [1])
```

### `extract_time_range(input_path, output_path, from_ns, to_ns) -> int`

Extract a time range to a new file. Returns event count.

```python
count = lrvx.extract_time_range("data.lrvx", "morning.lrvx",
                                 from_ns=start, to_ns=end)
```

Damage outside the part of the file that is read for the range is not an error.

### `last_error() -> str`

Why the last `recompress` returned `False` or the last `extract_symbols` / `extract_time_range`
returned `0`: a string that opens with the C function's name and names the file that could not
be read or written. Each of the three clears it on entry, so `''` means the call did not fail; an
extract that matched nothing returns `0` with `''`. `FundingSchedule.load_tape(path)` reports a
file it could not open the same way. The record is per thread.

```python
if not lrvx.recompress("in.lrvx", "out.lrvx", "lz4"):
    print(lrvx.last_error())
```

---

## Validation

### `validate(segment_path, verify_crc=True, verify_timestamps=True) -> dict`

Validate a single segment file.

```python
result = lrvx.validate("data.lrvx")
if not result['valid']:
    for issue in result['issues']:
        print(f"[{issue['severity']}] {issue['message']}")
```

**Returns dict:**

| Key | Type | Description |
|-----|------|-------------|
| `path` | `str` | File path |
| `valid` | `bool` | Overall validity |
| `header_valid` | `bool` | Header integrity |
| `reported_event_count` | `int` | Events per header |
| `actual_event_count` | `int` | Events found |
| `has_index` | `bool` | Has index section |
| `index_valid` | `bool` | Index integrity |
| `trades_found` | `int` | Trade count |
| `book_updates_found` | `int` | Book update count |
| `crc_errors` | `int` | CRC failures |
| `timestamp_anomalies` | `int` | Out-of-order timestamps |
| `has_errors` | `bool` | Has error-level issues |
| `has_critical` | `bool` | Has critical issues |
| `issues` | `list[dict]` | Issue details |

Each issue is a dict with `type`, `message`, `severity` (0 info, 1 warning, 2 error, 3 critical),
`file_offset`, `event_index` and `timestamp_ns`. `event_index` is the index, counted from 0, of the
event an issue was found at, for the issues found at one event (a CRC mismatch, a timestamp out of
order, a timestamp jump), with that event's timestamp in `timestamp_ns`; both are 0 for an issue of
the whole file. For a CRC mismatch `timestamp_ns` is 0, use `event_index` or `file_offset`. The key used to be absent, and the index was only in the message. `type` is an int that says which check failed; compare it with
the module constants:

| Constant | Meaning |
|----------|---------|
| `ISSUE_INVALID_MAGIC`, `ISSUE_INVALID_VERSION`, `ISSUE_INVALID_FLAGS`, `ISSUE_HEADER_CORRUPTED` | the segment header |
| `ISSUE_FRAME_CRC_MISMATCH`, `ISSUE_FRAME_SIZE_TOO_LARGE`, `ISSUE_FRAME_TYPE_UNKNOWN`, `ISSUE_FRAME_TRUNCATED` | one frame |
| `ISSUE_BLOCK_MAGIC_INVALID`, `ISSUE_BLOCK_DECOMPRESSION_FAILED`, `ISSUE_BLOCK_SIZE_MISMATCH` | one compressed block |
| `ISSUE_INDEX_CRC_MISMATCH`, `ISSUE_INDEX_MAGIC_INVALID`, `ISSUE_INDEX_OUT_OF_BOUNDS`, `ISSUE_INDEX_NOT_SORTED` | the index |
| `ISSUE_TIMESTAMP_OUT_OF_ORDER`, `ISSUE_TIMESTAMP_JUMP_TOO_LARGE`, `ISSUE_EVENT_COUNT_MISMATCH`, `ISSUE_FILE_TRUNCATED` | the events as a whole |
| `ISSUE_FILE_NOT_FOUND`, `ISSUE_FILE_READ_ERROR` | the file or directory could not be read |
| `ISSUE_SEGMENT_RANGE_OVERLAP` | dataset level: two segments cover intersecting time ranges |

```python
missing = [i for i in result["issues"] if i["type"] == lrvx.ISSUE_FILE_NOT_FOUND]
```

The issues of `validate_dataset` (its own `issues` list and each segment's) carry `type` too.

### `validate_dataset(data_dir) -> dict`

Validate all segments in a directory.

```python
result = lrvx.validate_dataset("./data")
print(f"{result['valid_segments']}/{result['total_segments']} valid")
```

---

## Partitioner

Partition datasets for parallel processing or walk-forward backtesting.

```python
part = lrvx.Partitioner(data_dir="./data")
```

Every event is in exactly one partition of a call. `to_ns` is the last
nanosecond that belongs to the partition, so both bounds can go straight into
`DataReader(data_dir, from_ns=..., to_ns=...)`.

### Methods

#### `partition_by_time(num_partitions, warmup_ns=0) -> list[dict]`

Split into N equal time-based partitions. A tape with fewer than N nanoseconds,
such as a tape with one trade, gives fewer.

```python
partitions = part.partition_by_time(num_partitions=4, warmup_ns=3600_000_000_000)
```

#### `partition_by_duration(duration_ns, warmup_ns=0) -> list[dict]`

Partition by fixed time duration.

#### `partition_by_calendar(unit, warmup_ns=0) -> list[dict]`

Partition by calendar unit, at UTC borders. The first and the last partition can
be shorter than the unit.

| Unit | Description |
|------|-------------|
| `"hour"` | Hourly partitions |
| `"day"` | Daily partitions |
| `"week"` | Weekly partitions, from Monday |
| `"month"` | Monthly partitions |

#### `partition_by_symbol(num_partitions) -> list[dict]`

Group symbols into N partitions.

#### `partition_per_symbol() -> list[dict]`

One partition per symbol.

#### `partition_by_event_count(num_partitions) -> list[dict]`

Split by event count. The cuts are at segment boundaries only, so a directory with one segment gives
one partition. To cut inside a segment use `partition_by_time`, or cut the file first with
`lrvx.split(..., mode="event_count")`.

### Partition Dict

Each partition is a dict:

| Key | Type | Description |
|-----|------|-------------|
| `partition_id` | `int` | Partition index |
| `from_ns` | `int` | Start timestamp |
| `to_ns` | `int` | End timestamp, included |
| `warmup_from_ns` | `int` | Warmup start timestamp |
| `estimated_events` | `int` | Estimated event count: the events of each segment shared out by the part of its time range the partition covers. Never 0 for a partition that overlaps a segment with events; exact for a partition that covers whole segments |
| `estimated_bytes` | `int` | Estimated data size |
| `symbols` | `list[int]` | Symbols in partition |

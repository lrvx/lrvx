# BinaryLogRecorderHook

`lrvx::replay::BinaryLogRecorderHook` is the built-in market-data
recorder that plugs into the recorder slot on a `Runner` or
`LiveEngine` and writes both trades and book updates to a `.lrvx`
directory.

Lives at `include/lrvx/replay/binary_log_recorder_hook.h`; replaced
the older `MarketDataRecorder` class in v0.6.0.

```cpp
struct BinaryLogRecorderHookConfig {
  std::filesystem::path output_dir;
  uint64_t max_segment_bytes{256ull << 20};   // 256 MB
  uint8_t exchange_id{0};
  CompressionType compression{CompressionType::None};
  std::optional<RecordingMetadata> metadata;
};

class BinaryLogRecorderHook {
public:
  explicit BinaryLogRecorderHook(BinaryLogRecorderHookConfig config);

  void start();
  void stop();
  bool isRecording() const noexcept;

  void onTrade(uint32_t symbol_id, int64_t price_raw, int64_t qty_raw,
               bool is_buy, int64_t exchange_ts_ns,
               int64_t recv_ts_ns) noexcept;
  void onBookUpdate(uint32_t symbol_id, bool is_snapshot,
                    const BookLevel* bids, uint32_t n_bids,
                    const BookLevel* asks, uint32_t n_asks,
                    int64_t exchange_ts_ns,
                    int64_t recv_ts_ns) noexcept;

  void addSymbol(const SymbolInfo& info);
  void flush();
  RecorderStats stats() const noexcept;
  std::filesystem::path currentSegmentPath() const;
};
```

Its methods may be called from several threads: `stats()` or `addSymbol()` while the engine
delivers events. After `stop()` has returned nothing more is written.

`start()` after a `stop()` goes on in the same directory, in a new segment. `metadata.json` keeps the
symbols and the counts of all runs, and `stats()` counts on.

## A directory that already holds a tape

Recording again into a directory, after a restart for example, adds to its `metadata.json`: the
symbols of both recordings stay in it. When the two cannot share one, because an id would stand for
two symbols or the exchange is another, the constructor, `start()` and `addSymbol()` throw
`LrvxError` [`E_INPUT_004`](../../../errors/E_INPUT_004.md). See
[`metadata.json`](binary_log_writer.md#metadatajson) for the rules.

## Events that did not reach the disk

`stats().errors` counts the events that were refused, and is at least 1 when anything else could not
be written: a full disk can show only when a buffer is flushed or the segment is closed. Look at it
after `stop()`.

## Attaching to an engine

The hook is wired through the C-API:

```cpp
auto handle = lrvx_binary_log_recorder_hook_create(
    "/data/btcusdt", 256, /*exchange_id=*/0, /*compression=*/0);

lrvx_binary_log_recorder_hook_add_symbol(handle, 1, "BTCUSDT", "BTC",
                                         "USDT", 2, 3);

lrvx_runner_set_market_data_recorder(
    runner, lrvx_binary_log_recorder_hook_as_recorder(handle));

// ... runner runs ...

lrvx_binary_log_recorder_hook_destroy(handle);
```

`lrvx_runner_set_market_data_recorder` accepts the same handle type
that `lrvx_market_data_recorder_create` (user-callback flavour) yields,
so the two flavours of recorder are interchangeable at the attach
point. Internally `start()` / `stop()` fire on the engine's lifecycle.

## Bindings

| Language | Class |
|----------|-------|
| Python | `lrvx.BinaryLogRecorderHook` |
| Node.js | `lrvx.BinaryLogRecorderHook` |
| QuickJS | `BinaryLogRecorderHook` |
| Codon | `BinaryLogRecorderHook` |

All four accept the same constructor signature `(output_dir,
max_segment_mb, exchange_id, compression, exchange_name,
instrument_type)` and expose `add_symbol`, `flush` and `stats`; Python
and Codon have `close` as well.

## Configuration

| Field | Default | Description |
|-------|---------|-------------|
| `output_dir` | — | Directory for recorded segments. |
| `max_segment_bytes` | 256 MB | Maximum segment size before rotation; `0` is the default. |
| `exchange_id` | 0 | Exchange identifier in segment headers. |
| `compression` | `None` | `None` or `LZ4`. |
| `metadata` | `nullopt` | `RecordingMetadata` for the `metadata.json` beside the segments. The file is written without it too, with the symbols of `addSymbol()`. |

## See also

- [BinaryLogWriter](binary_log_writer.md) — low-level writer.
- [BinaryLogReader](binary_log_reader.md) — reading recorded data.
- [Recording Data Tutorial](../../../tutorials/recording-data.md).
- [`lrvx tape` CLI](../../../how-to/tape-record.md).

# BinaryLogRecorderHook

`lrvx::replay::BinaryLogRecorderHook` is the built-in market-data
recorder. It writes both trades and book updates to a `.lrvx`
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
  // update_type: 1 snapshot, 0 delta, 2 top of book
  void onBookUpdate(uint32_t symbol_id, uint8_t update_type,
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

In C++, own the hook and call it from your market data handlers:

```cpp
#include "lrvx/replay/binary_log_recorder_hook.h"

lrvx::replay::BinaryLogRecorderHookConfig cfg;
cfg.output_dir = "/data/btcusdt";
lrvx::replay::BinaryLogRecorderHook hook(std::move(cfg));

hook.start();  // nothing is written before this
hook.onTrade(symbolId, priceRaw, qtyRaw, isBuy, exchangeTsNs, recvTsNs);
// ... hook.onBookUpdate(...) for book events ...
hook.stop();
```

In Python, attach it to a `Runner`. The runner feeds it trades and book updates on the C++ side, with
no Python call per event, and calls `start()` / `stop()` with its own:

```python
hook = lrvx.BinaryLogRecorderHook("/data/btcusdt", max_segment_mb=256)
hook.add_symbol(1, "BTCUSDT", base="BTC", quote="USDT",
                price_precision=2, qty_precision=3)
runner.set_market_data_recorder(hook)
```

`set_market_data_recorder` also takes a `MarketDataRecorderHook`, the recorder with Python callbacks.
A runner has one recorder slot, so setting one replaces the other.

The Python constructor is `(output_dir, max_segment_mb=256, exchange_id=0, compression="none",
exchange_name="", instrument_type="")`, and the class has `add_symbol`, `flush`, `stats`,
`current_segment_path` and `close`. The full walkthrough is
[Recording data](../../../tutorials/recording-data.md#using-binarylogrecorderhook).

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

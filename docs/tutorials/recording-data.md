# Recording Data

Capture live market data to disk for later replay and backtesting. The same `.lrvx` binary format is produced by every binding — record from Python or Node.js and replay from C++ later, or vice versa.

## Prerequisites

- Completed [First Strategy](first-strategy.md)
- Optional: LZ4 library for compression (`-DLRVX_ENABLE_LZ4=ON`)

## What gets recorded

lrvx writes a custom binary format optimised for sequential writes and fast sequential / indexed reads, with optional LZ4 compression and automatic segment rotation.

## Basic recording

Two ways to write a `.lrvx`:

1. **Attach a `BinaryLogRecorderHook` to a `Runner`** (recommended). The runner feeds trades and book updates straight into the writer on the C++ side — no per-event managed-language callback.
2. **Use the low-level `DataWriter`** directly when you're synthesising data outside a runner (e.g. converting an arbitrary archive into `.lrvx`).

=== "Python — runner attach"

    ```python
    import lrvx

    hook = lrvx.BinaryLogRecorderHook(
        "/data/btcusdt",
        max_segment_mb=256,
        exchange_id=0,
        compression="none",   # or "lz4"
    )
    hook.add_symbol(1, "BTCUSDT", base="BTC", quote="USDT",
                    price_precision=2, qty_precision=3)

    runner = lrvx.Runner(registry, on_signal=lambda _s: None)
    runner.set_market_data_recorder(hook)
    runner.start()
    # ... events flow through the runner ...
    runner.stop()
    print(hook.stats())
    ```

=== "Python — direct DataWriter"

    ```python
    import lrvx
    import numpy as np

    w = lrvx.DataWriter("/data/btcusdt", max_segment_mb=256, exchange_id=0,
                        compression="none")
    w.write_trade(exchange_ts_ns=ts_ns, recv_ts_ns=ts_ns,
                  price=10050.0, qty=0.5, trade_id=0, symbol_id=1, side=0)

    bids = np.array([(1005000000000, 50000000, 0)],
                    dtype=[("price_raw","i8"),("qty_raw","i8"),("side","u1")])
    asks = np.array([(1005100000000, 30000000, 1)], dtype=bids.dtype)
    w.write_book(exchange_ts_ns=ts_ns, recv_ts_ns=ts_ns, seq=0,
                 symbol_id=1, is_snapshot=True, bids=bids, asks=asks)
    w.close()
    ```

=== "Node.js — runner attach"

    ```javascript
    const hook = new lrvx.BinaryLogRecorderHook(
      "/data/btcusdt", 256, 0, "none");
    hook.addSymbol(1n, "BTCUSDT", "BTC", "USDT", 2, 3);

    runner.setMarketDataRecorder(hook);
    runner.start();
    // ... events flow ...
    runner.stop();
    console.log(hook.stats());
    ```

=== "Node.js — direct DataWriter"

    ```javascript
    const w = new lrvx.DataWriter("/data/btcusdt", 256, 0);
    w.writeTrade(tsNs, tsNs, 10050.0, 0.5, 0n, 1, 0);
    // Book levels are flat BigInt64Array: [price_raw, qty_raw, ...]
    const bids = new BigInt64Array([1005000000000n, 50000000n]);
    const asks = new BigInt64Array([1005100000000n, 30000000n]);
    w.writeBook(tsNs, tsNs, 0n, 1, true, bids, asks);
    w.close();
    ```

=== "C++"

    ```cpp
    #include "lrvx/book/book_update.h"
    #include "lrvx/replay/writers/binary_log_writer.h"

    #include <cstdint>
    #include <vector>

    using namespace lrvx::replay;

    int main()
    {
      WriterConfig config;
      config.output_dir = "/data/market_data";
      config.max_segment_bytes = 256 * 1024 * 1024;
      config.create_index = true;
      config.compression = CompressionType::None;  // or LZ4

      BinaryLogWriter writer(config);

      const int64_t ts_ns = 1'735'732'800'000'000'000;

      // Prices and quantities are fixed-point integers, scaled by 1e8.
      TradeRecord trade{.exchange_ts_ns = ts_ns,
                        .recv_ts_ns = ts_ns,
                        .price_raw = 10050'00000000,
                        .qty_raw = 50000000,
                        .symbol_id = 42,
                        .side = 0};  // 0 = buy, 1 = sell
      writer.writeTrade(trade);

      std::vector<BookLevel> bids{{10049'00000000, 1'00000000}};
      std::vector<BookLevel> asks{{10051'00000000, 1'00000000}};
      BookRecordHeader header{
          .exchange_ts_ns = ts_ns,
          .recv_ts_ns = ts_ns,
          .symbol_id = 42,
          .bid_count = static_cast<uint16_t>(bids.size()),
          .ask_count = static_cast<uint16_t>(asks.size()),
          .type = static_cast<uint8_t>(lrvx::BookUpdateType::SNAPSHOT)};
      writer.writeBook(header, bids, asks);

      writer.close();
    }
    ```

## Recording from live connectors

The usual way to record a live feed is
[`BinaryLogRecorderHook`](#using-binarylogrecorderhook), attached to your
runner or live engine. Write your own subscriber, as below, only if the hook
does not do what you need, for example when your connectors publish to market
data buses that you run yourself.

```cpp
#include "lrvx/book/bus/book_update_bus.h"
#include "lrvx/book/bus/trade_bus.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/util/base/time.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

// Bespoke subscriber that writes both buses into one .lrvx.
class CustomBusRecorder : public lrvx::IMarketDataSubscriber
{
public:
  explicit CustomBusRecorder(const std::filesystem::path& output_dir)
    : _writer(createConfig(output_dir)) {}

  lrvx::SubscriberId id() const override {
    return reinterpret_cast<lrvx::SubscriberId>(this);
  }

  void onTrade(const lrvx::TradeEvent& ev) override {
    lrvx::replay::TradeRecord record;
    record.symbol_id = ev.trade.symbol;
    record.price_raw = ev.trade.price.raw();
    record.qty_raw = ev.trade.quantity.raw();
    record.side = ev.trade.isBuy ? 0 : 1;  // 0 = buy, 1 = sell
    record.exchange_ts_ns = ev.trade.exchangeTsNs.raw();

    record.recv_ts_ns = lrvx::nowUnixNanos().raw();
    record.trade_id = ev.trade_id;
    record.instrument = static_cast<uint8_t>(ev.trade.instrument);

    _writer.writeTrade(record);
  }

  void onBookUpdate(const lrvx::BookUpdateEvent& ev) override {
    std::vector<lrvx::replay::BookLevel> bids, asks;
    for (const auto& b : ev.update.bids) {
      bids.push_back({b.price.raw(), b.quantity.raw()});
    }
    for (const auto& a : ev.update.asks) {
      asks.push_back({a.price.raw(), a.quantity.raw()});
    }

    lrvx::replay::BookRecordHeader header;
    header.symbol_id = ev.update.symbol;
    header.type = static_cast<uint8_t>(ev.update.type);
    header.bid_count = static_cast<uint16_t>(bids.size());
    header.ask_count = static_cast<uint16_t>(asks.size());
    header.exchange_ts_ns = ev.update.exchangeTsNs.raw();

    header.recv_ts_ns = lrvx::nowUnixNanos().raw();
    header.seq = ev.seq;
    header.instrument = static_cast<uint8_t>(ev.update.instrument);

    _writer.writeBook(header, bids, asks);
  }

  void flush() { _writer.flush(); }
  void close() { _writer.close(); }
  lrvx::replay::WriterStats stats() const { return _writer.stats(); }

private:
  static lrvx::replay::WriterConfig createConfig(const std::filesystem::path& dir) {
    lrvx::replay::WriterConfig cfg;
    cfg.output_dir = dir;
    cfg.max_segment_bytes = 256 << 20;
    cfg.create_index = true;
    return cfg;
  }

  lrvx::replay::BinaryLogWriter _writer;
};

// Wire it up. The recorder has to outlive the buses' delivery.
std::unique_ptr<CustomBusRecorder> attachRecorder(lrvx::TradeBus& tradeBus,
                                                  lrvx::BookUpdateBus& bookBus)
{
  auto recorder = std::make_unique<CustomBusRecorder>("/data/live");
  tradeBus.subscribe(recorder.get());
  bookBus.subscribe(recorder.get());
  return recorder;
}
```

## Writer configuration

| Option | Default | Description |
|--------|---------|-------------|
| `output_dir` | Required | Directory for segment files |
| `output_filename` | Auto | Override auto-generated filename; a file with that name is an error |
| `replace_existing` | false | Write over a file named `output_filename` |
| `max_segment_bytes` | 256 MB | Rotate to new file at this size |
| `buffer_size` | 64 KB | Write buffer size |
| `sync_on_rotate` | true | fsync before starting new segment |
| `create_index` | true | Write index for fast seeking |
| `index_interval` | 1000 | Events between index entries |
| `compression` | None | `None` or `LZ4` |

## File format

lrvx creates `.lrvx` segment files with embedded index:

```
/data/market_data/
├── metadata.json                    # Recording metadata (exchange, symbols, etc.)
├── .manifest                        # Optional: binary segment index, rebuildable
├── 1735732800000000000.lrvx      # First segment (index embedded at end)
├── 1735733700000000000.lrvx      # Second segment (after rotation)
└── index.lrvxidx                    # Optional: global index across all segments
```

Segments are named `<created_ns>.lrvx` by default — the wall-clock
nanosecond timestamp at which the writer opened them. Set a
`rotation_callback` on the writer config to choose your own names.
Trades and book updates are interleaved in one timestamp-ordered
stream; there is no per-type file split. Full byte layout:
[`.lrvx` format spec](../spec/lrvx.md).

Segment structure:
```
┌──────────────────┐
│  SegmentHeader   │  Magic, version, compression, timestamps, index_offset
├──────────────────┤
│  Event Frames    │  Trade and book update records
│  ...             │
├──────────────────┤
│  SegmentIndex    │  Embedded: timestamp → offset mapping (if create_index=true)
└──────────────────┘
```

The global index (`index.lrvxidx`) can be built separately using `GlobalIndexBuilder` to enable fast lookup across multiple segment files.

## Recording metadata

Each recording includes a `metadata.json` file with source information:

```json
{
  "exchange": "binance",
  "exchange_type": "cex",
  "instrument_type": "perpetual",

  "symbols": [
    {
      "symbol_id": 1,
      "name": "BTCUSDT",
      "base_asset": "BTC",
      "quote_asset": "USDT",
      "price_precision": 2,
      "qty_precision": 3
    }
  ],

  "has_trades": true,
  "has_book_snapshots": true,
  "has_book_deltas": true,
  "book_depth": 20,

  "recording_start": "2025-01-15T10:30:00.000Z",
  "recording_end": "2025-01-15T18:45:00.000Z",

  "price_scale": 100000000,
  "qty_scale": 100000000
}
```

### Using BinaryLogRecorderHook

`lrvx::replay::BinaryLogRecorderHook` plugs into a Runner / LiveEngine
via `lrvx_runner_set_market_data_recorder` and writes both trades and
books on the engine thread:

```cpp
#include "lrvx/replay/binary_log_recorder_hook.h"

lrvx::replay::BinaryLogRecorderHookConfig cfg;
cfg.output_dir = "/data/btcusdt";
cfg.max_segment_bytes = 256ull << 20;
cfg.exchange_id = 0;
cfg.compression = lrvx::replay::CompressionType::None;

lrvx::replay::BinaryLogRecorderHook hook(std::move(cfg));

lrvx::replay::SymbolInfo sym;
sym.symbol_id = 1;
sym.name = "BTCUSDT";
sym.base_asset = "BTC";
sym.quote_asset = "USDT";
sym.price_precision = 2;
sym.qty_precision = 3;
hook.addSymbol(sym);

// Attach via lrvx_runner_set_market_data_recorder (see the C-API
// recorder-hook section); start/stop fire automatically with the
// runner. metadata.json is there from the first event on, and complete
// after stop().
```

### Manual Metadata with BinaryLogWriter

```cpp
#include "lrvx/replay/recording_metadata.h"

RecordingMetadata meta;
meta.exchange = "bybit";
meta.instrument_type = "spot";
meta.has_trades = true;

WriterConfig config;
config.output_dir = "/data/spot";
config.metadata = meta;

BinaryLogWriter writer(config);
writer.addSymbol({.symbol_id = 1, .name = "ETHUSDT"});
// ... write events ...
writer.close();  // Completes metadata.json
```

### Recording into the same directory again

A recording into a directory that holds segments adds its symbols to the
`metadata.json` there, so a recorder may be restarted into the same
directory. The ids have to mean the same symbols: an id that already
stands for another one is refused before anything is recorded
([`E_INPUT_004`](../errors/E_INPUT_004.md)). Use a directory per exchange
and market.

## Monitoring recording

```cpp
// Periodically check stats
WriterStats stats = writer.stats();
std::cout << "Events: " << stats.events_written
          << ", Trades: " << stats.trades_written
          << ", Books: " << stats.book_updates_written
          << ", Segments: " << stats.segments_created
          << ", Bytes: " << stats.bytes_written << std::endl;
```

## Compression

Enable LZ4 for 3-5x size reduction:

```bash
cmake .. -DLRVX_ENABLE_LZ4=ON
```

```cpp
WriterConfig config;
config.compression = CompressionType::LZ4;
// Everything else works the same
```

## Next Steps

- [Backtesting](backtesting.md) — Replay recorded data through your strategy
- [Binary Format](../reference/api/replay/binary_format.md) — Recording format specification

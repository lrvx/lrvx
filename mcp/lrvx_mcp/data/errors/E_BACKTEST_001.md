---
code: E_BACKTEST_001
title: Bar type unsupported by writer
severity: error
since: 0.5.7
---

# E_BACKTEST_001 — Bar type unsupported by writer

`MmapBarWriter` only supports time-based bars. A non-time bar
(tick / volume / range / Renko / Heikin-Ashi) reached `flush()` or
`writeBars()`, which cannot name a file for it.

`MmapBarWriter` is a C++ class. It is not available from Python.

## How to fix

Give the writer only time timeframes. It subscribes to the bar bus, so
every interval the aggregator is configured with lands in its buffers —
a tick or volume interval blows up on the next `flush()`, not at
subscribe time:

```cpp
lrvx::MultiTimeframeAggregator<4> aggregator(&bus);
aggregator.addTimeInterval(std::chrono::seconds(60));    // written as bars_60s.bin
// aggregator.addTickInterval(1000);                      // ✗ not mmappable
// aggregator.addVolumeInterval(50.0);                    // ✗ not mmappable

lrvx::MmapBarWriter writer("/data/bybit/BTCUSDT/bars");
bus.subscribe(&writer);
```

Writing a batch directly carries the same constraint — the `TimeframeId`
has to be a time one:

```cpp
writer.writeBars(lrvx::TimeframeId::time(std::chrono::seconds(60)), bars);

// TimeframeId::tick(1000), ::volume(n), ::range(n) and ::renko(n) all
// throw E_BACKTEST_001 here.
```

If you need a variable-duration bar type, keep it out of the writer and
aggregate it per run. In Python the batch aggregators cover every type:
`lrvx.aggregate_tick_bars`, `lrvx.aggregate_volume_bars`,
`lrvx.aggregate_range_bars`, `lrvx.aggregate_renko_bars`,
`lrvx.aggregate_heikin_ashi_bars`. Their output goes to
`BacktestRunner.run_bars` with no bar file in between — see
[Bar aggregation](../how-to/bar-aggregation.md).

## Why

The mmap format relies on a fixed bar duration to compute file offsets
in O(1), and the filename itself encodes that duration (`bars_60s.bin`).
Variable-duration bars (tick/volume/range/Renko) need a different
storage layout — open an issue if you need that.

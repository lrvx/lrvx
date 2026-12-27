# BarEvent

`BarEvent` is the event wrapper for delivering completed bars through the event bus system.

```cpp
struct BarEvent {
  using Listener = IMarketDataSubscriber;

  SymbolId symbol{};
  InstrumentType instrument = InstrumentType::Spot;
  BarType barType{};
  // Time: interval in nanoseconds. Tick: trade count. Volume, Renko, Range:
  // the threshold as a raw fixed-point value (1e-8 units, so a range of 0.5
  // is 50000000), the same as TimeframeId::volume/renko/range(threshold).
  uint64_t barTypeParam{};
  Bar bar{};

  uint64_t tickSequence = 0;  // internal, set by bus
};
```

## Fields

| Field | Type | Description |
|-------|------|-------------|
| `symbol` | `SymbolId` | Symbol identifier for this bar. |
| `instrument` | `InstrumentType` | Instrument type (Spot, Perpetual, etc.). |
| `barType` | `BarType` | Type of bar (Time, Tick, Volume, etc.). |
| `barTypeParam` | `uint64_t` | Bar-type-specific parameter (see below). |
| `bar` | `Bar` | The actual OHLCV bar data. |
| `tickSequence` | `uint64_t` | Internal sequence number, set by bus. |

## barTypeParam Interpretation

The meaning of `barTypeParam` depends on `barType`:

| BarType | barTypeParam Meaning |
|---------|---------------------|
| `Time` | Interval in nanoseconds |
| `Tick` | Number of trades per bar |
| `Volume` | Volume threshold as a raw fixed-point value (1e-8 units, `Volume::fromDouble(x).raw()`) |
| `Renko` | Brick size as a raw fixed-point value (1e-8 units, `Price::fromDouble(x).raw()`) |
| `Range` | Range size as a raw fixed-point value (1e-8 units, `Price::fromDouble(x).raw()`) |
| `HeikinAshi` | Interval in nanoseconds |

A range of 0.5 is `50000000` and one of 0.2 is `20000000`, so the two are two series; `TimeframeId::range(0.5)`, `renko(x)` and `volume(x)` give the same value. It used to be the threshold cut to a whole number, so every threshold below 1 was 0. Code that compares it with a whole number needs the raw value: a volume threshold of 300 is `30000000000`.

## Example Usage

```cpp
void onBar(const BarEvent& ev) override {
  if (ev.barType == BarType::Time) {
    auto intervalNs = ev.barTypeParam;
    auto intervalSec = intervalNs / 1'000'000'000;
    // Handle time bar
  }

  // Access bar data
  Price close = ev.bar.close;
  Volume delta = ev.bar.buyVolume;
}
```

## See Also

* [Bar](../bar.md) — Bar data structure
* [BarBus](../bus/bar_bus.md) — Event bus for bar distribution
* [IMarketDataSubscriber](../../engine/abstract_market_data_subscriber.md) — Listener interface

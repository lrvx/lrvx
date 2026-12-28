# Order books, positions, profiles, statistics

---

## Order book

```javascript
const book = new OrderBook(0.01);  // tick size
book.applySnapshot([50000, 49999], [1.5, 2.0], [50001, 50002], [0.5, 1.0]);
book.bestBid();    // 50000
book.bestAsk();    // 50001
book.mid();
book.spread();
book.getBids(5);   // [[price, qty], ...]
book.getAsks(5);

// L3 (order-level)
const l3 = new L3Book();
l3.addOrder(1, 50000, 1.5, 'buy');
l3.removeOrder(1);
l3.bestBid();
```

An argument that is left out takes its default; a `0` that is written is passed
on as `0`. That holds wherever the default is not zero: `getBids(0)` and
`getAsks(0)` return no level (20 when left out), `new lrvx.DeltaBookEncoder({
anchorEvery: 0 })` writes a snapshot for every event (an anchor every 100 when
left out), `Partitioner.byTime(0)` returns no partition (2 when left out), and
the same for the `symbol` of `SimulatedExecutor.submitOrder` / `submitBracket`
/ `submitIceberg` (1), the `depth` of `setQueueModel` (1), the `seed` of
`VenueAvailability.autoRandomOutages`, the `annualizationFactor` of
`BacktestResult` (252), the tick of `VolumeProfile` / `FootprintBar` /
`MarketProfile` (0.01) and its `periodMinutes` (30), and `maxOrders` /
`maxRecordsPerOrder` of `OrderJourneyTracer`. Each of these replaced a written
`0` with its default.

The tick size defaults to 0.01 when the argument is omitted. An explicit value
must be positive; `new OrderBook(0)` throws a `RangeError`. The smallest
representable tick is `1e-8`, since prices are fixed-point with a scale of 1e8.
The book covers 8192 consecutive ticks centred on the market and re-anchors
that window as a delta feed walks the price away from the last snapshot. See
[The order book's tick window](../../explanation/order-book-tick-window.md).

---

## Composite book

Aggregates books across multiple exchanges per symbol.

```javascript
const matrix = new CompositeBook();
matrix.applySnapshot(exchangeId, symbol, bidPrices, bidQtys, askPrices, askQtys, recvNs);
matrix.applyDelta(exchangeId, symbol, bidPrices, bidQtys, askPrices, askQtys, recvNs);
matrix.bestBid(symbol);      // { price, qty } | null
matrix.bestAsk(symbol);      // { price, qty } | null
matrix.hasArbitrage(symbol);
matrix.markStale(exchangeId, symbol);
matrix.checkStaleness(nowNs, thresholdNs);
```

`applySnapshot` replaces both sides of that exchange's top-of-book wholesale,
including clearing a side that arrives as an empty array. `applyDelta` only
touches the side(s) actually present in the call -- a side passed as an empty
array is left exactly as it was, not zeroed. `recvNs` feeds `checkStaleness`'s
staleness clock; pass the actual receive timestamp if you use staleness
eviction.

---

## Position tracking

```javascript
const tracker = new PositionTracker();
tracker.onFill(symbolId, 'buy', 50000, 1.0);
tracker.onFill(symbolId, 'sell', 50100, 1.0);
tracker.position(symbolId);        // 0
tracker.realizedPnl(symbolId);     // 100
tracker.totalRealizedPnl();

// Group tracking
const groups = new PositionGroupTracker();
const pid = groups.openPosition(orderId, symbolId, 'buy', 50000, 1.0);
groups.netPosition(symbolId);      // 1
groups.closePosition(pid, 50500);
groups.realizedPnl(symbolId);      // 500
groups.totalRealizedPnl();
```

`openPosition` returns the id of the new position. `closePosition` takes that
id, not the order id.

---

## Profiles

```javascript
// Volume profile (volume is notional: price times quantity, in the quote currency)
const vp = new VolumeProfile(0.01);
vp.addTrade(50000, 1.0, true);
vp.poc();
vp.valueAreaHigh();
vp.valueAreaLow();

// Market profile
const mp = new MarketProfile(0.01, 30, 0);
mp.addTrade(Date.now() * 1e6, 50000, 1.0, true);
mp.poc();
mp.initialBalanceHigh();
mp.isPoorHigh();

// Footprint
const fp = new FootprintBar(0.01);
fp.addTrade(50000, 1.0, true);
fp.totalDelta();
fp.totalVolume();  // in units of the instrument
```

---

## Statistics

```javascript
lrvx.correlation([1, 2, 3], [1, 2, 3]);
lrvx.profitFactor([100, -50, 200, -30]);
lrvx.winRate([100, -50, 200, -30]);
lrvx.bootstrapCI([1, 2, 3, 4, 5], 0.95, 10000);  // { lower, median, upper }
lrvx.permutationTest([1, 2, 3], [4, 5, 6], 10000); // p-value
```

A `NaN` in the data makes every number in the result `NaN`. For
`permutationTest` and `bootstrapCI`, so do an infinity in the data, an empty
group, 0 samples and a `NaN` confidence level. The p-value is
`(count + 1) / (samples + 1)`, the same as in C++, Python and Node.js.

---

## Segment operations

Segment directories use the `.lrvx` extension.

```javascript
lrvx.validateSegment('/path/to/segment.lrvx');

// A path with the extension .lrvx or .floxlog is the file to write; any other,
// and one that is a directory, is the directory to write to.
lrvx.mergeSegments('/path/to/input_dir', '/path/to/merged.lrvx');
```

Extended operations:

| Call | Description |
|------|-------------|
| `lrvx.mergeDir(inputDir, outputDir)` | Merge a directory into an output directory. Returns `{ success, segmentsMerged, eventsWritten, bytesWritten, outputPath, errors }`, the object Node's `mergeDir` returns: `outputPath` is the segment written (`''` when none was) and `errors` an array with one string per thing that went wrong, `"Cannot open: <path>"` for an input that was skipped, and one for a damaged input, which gives the events that could be read |
| `lrvx.splitSegment(inputPath, outputDir, mode, timeIntervalNs, perFile)` | Split one segment into many: by time (mode 0, `timeIntervalNs` a file), by count (1, `perFile` events), by size (2, `perFile` bytes) or by symbol (3). The files are put in place together; a name that an earlier file of the same call has gets `_2`, `_3`, ... before the extension. A file that is there already is replaced when it is the input or the same part from an earlier call; any other is an error, and nothing is written |
| `lrvx.exportSegment(inputPath, outputPath, format, fromNs, toNs, symbols)` | Export a range to another format. A text format does not take the input itself as the output |
| `lrvx.validateSegmentFull(path, verifyCrc, verifyTimestamps)` | Full validation. Both checks are on when the flag is left out; pass `false` to turn one off |
| `lrvx.validateDataset(dataDir)` | Validate every segment in a dataset directory. Returns `{ valid, totalSegments, validSegments, corruptedSegments, totalEvents, totalBytes, firstTimestamp, lastTimestamp }`; the two timestamps are nanoseconds as `BigInt` |
| `lrvx.recompressSegment(inputPath, outputPath, level)` | Recompress at a different level |
| `lrvx.extractSymbols(inputPath, outputPath, symbols)` | Extract selected symbols |
| `lrvx.extractTimeRange(inputPath, outputPath, fromNs, toNs)` | Extract a time window |
| `lrvx.lastError()` | Why the last `recompressSegment` returned `false` or the last `extractSymbols` / `extractTimeRange` returned `0`: a string that opens with the C function's name and names the file that could not be read whole or written. Each of the three clears it on entry, so `''` means the call did not fail; an extract that matched nothing returns `0` with `''`. `splitSegment` and `exportSegment` clear it on entry too and leave the reason here when `success` is `false`. `validateSegment` and `mergeSegments` clear it too: `validateSegment` returns `false` for a segment that fails its checks (`''`) and for a file that could not be read (the reason), and `mergeSegments` returns `true` only when every input was merged and at least one event was written, as `mergeDir`'s `success` does: it returns `false` with the reason when no segment was merged, and `false` with `merged N segment(s); errors: Cannot open: <path>; ...` when some inputs could not be opened or are damaged (the output is still written from what could be read) |
| `lrvx.version()` | The release the library was built from (`lrvx_version()`), the string Python reports as `lrvx.__version__` |

The operations that write a segment or an export write to a temporary file in the directory of the
output and rename it over the output when it is complete. The output may be the input itself, except
for a text export, and after a failure a file that was at the output is as it was. A merge that
could not read all of its inputs does not replace a file at the output either.
[`metadata.json`](../python/segment_ops.md#metadatajson) goes with the segments.

---

## Bar aggregation

Each helper takes `(timestamps, prices, quantities, sides, param)`. `lrvx.renkoBars` can return
more bars than there were input trades: a trade that gaps past more than one brick width closes
the brick that was forming and synthesizes the bricks in between (see [bar types](../../explanation/bar-types.md#renko-bars)).
Every other helper here closes at most one bar per input trade.

| Call | `param` |
|------|---------|
| `lrvx.timeBars(ts, px, qty, sides, intervalNs)` | Interval in nanoseconds — `60000000000` is one minute |
| `lrvx.tickBars(ts, px, qty, sides, ticksPerBar)` | Trades per bar |
| `lrvx.volumeBars(ts, px, qty, sides, volumePerBar)` | Notional volume per bar (price times quantity, in the quote currency) |
| `lrvx.rangeBars(ts, px, qty, sides, rangeSize)` | High-low range |
| `lrvx.renkoBars(ts, px, qty, sides, brickSize)` | Brick size |
| `lrvx.heikinBars(ts, px, qty, sides, intervalNs)` | Interval in nanoseconds |

A `param` that the library refuses, such as a brick size of `0`, throws a `RangeError` that names
the argument and the value.

A nanosecond interval may be a `Number` or a `BigInt`. Each bar comes back
with `ts` (the bar start, a nanosecond `BigInt`), `open`, `high`, `low`,
`close`, `volume`, `buyVolume` and `trades` (`volume` and `buyVolume` are
notional: price times quantity, in the quote currency). Only closed bars are
returned:
a bar still forming when the tape ends is not one of them.

---

## Data reader / writer / recorder

Read trades and book updates from binary log segments, or record live data.

```javascript
const reader = new DataReader('./data');
// Filtered reader:
//   new DataReader({ dir: './data', fromNs, toNs, symbols })
// Throws when the directory does not exist; one without segments is an empty tape.

reader.count;            // total events
reader.summary();        // { firstEventNs, lastEventNs, totalEvents, segmentCount, totalBytes, durationSeconds }
reader.stats();          // { filesRead, eventsRead, tradesRead, bookUpdatesRead, bytesRead, crcErrors, ..., segmentsUnreadable }
                         // segmentsUnreadable: files that cannot be opened or have no valid header

const trades = reader.readTrades(maxTrades = 0);   // 0 = all
const bbos = reader.readBBO(maxEvents = 0);
const events = reader.readBookUpdates();

// Mid-stream seek: start from a given timestamp
const tradesFrom = reader.readTradesFrom(startTsNs, maxTrades = 0);
const bbosFrom = reader.readBBOFrom(startTsNs, maxEvents = 0);
const eventsFrom = reader.readBookUpdatesFrom(startTsNs);

reader.destroy();
```

Record shapes:

- **Trade**: `{ exchangeTsNs, recvTsNs, price, qty, tradeId, symbolId, side }`
- **BBO**: `{ exchangeTsNs, recvTsNs, seq, symbolId, eventType, bidPrice, bidQty, askPrice, askQty }`
- **Book update**: `{ exchangeTsNs, recvTsNs, seq, symbolId, eventType, bids: [{price, qty}, ...], asks: [{price, qty}, ...] }`

`eventType` is the record byte: `0` snapshot, `1` delta, `2` top-of-book.

`tradeId` is a `bigint`: it is an unsigned 64-bit number, and a JS `number` is
exact only up to 2^53. `writeTrade` takes a `number` or a `bigint` from 0 to
2^64 - 1. Pass a `bigint` for an id above 2^53; a larger `number` throws.

`maxSegmentMb` of 0, or left out, is the 256 MB default.

```javascript
const writer = new DataWriter('./out', maxSegmentMb, exchangeId);
writer.writeTrade(exchangeTsNs, recvTsNs, price, qty, tradeId, symbolId, isBuy);  // isBuy: true for a buy
// Raw int64 book levels — flat BigInt64Array as [price_raw, qty_raw, ...]
writer.writeBook(exchangeTsNs, recvTsNs, seq, symbolId, isSnapshot, bidsBuf, asksBuf);
// updateType, optional, is the record byte above (0, 1, 2) and decides when given
writer.writeBook(exchangeTsNs, recvTsNs, seq, symbolId, false, bidsBuf, asksBuf, 2);
writer.flush();
writer.close();
writer.stats();          // { bytesWritten, eventsWritten, segmentsCreated, tradesWritten }

const hook = new BinaryLogRecorderHook('./out', maxSegmentMb, exchangeId, 'none');
hook.addSymbol(symbolId, name, base, quote, pricePrecision, qtyPrecision);
// attach via the runner's market-data-recorder slot; lifecycle is engine-driven.
hook.stats();            // { tradesWritten, bookUpdatesWritten, bytesWritten, segmentsCreated, errors }
hook.destroy();
```

`flush()` and `close()` of `DataWriter` throw when some of the events did not reach the disk, with
the file and the reason. `errors` of the hook counts the events that were refused, and is at least 1
when anything else did not reach the disk; look at it once the recorder has stopped.

A second recording into a directory adds its symbols and counts to the `metadata.json` there.
`addSymbol` throws when the id is that of another symbol, in this recording or in that file
([`E_INPUT_004`](../../errors/E_INPUT_004.md)), and the constructor when `exchangeName` or
`instrumentType` is another than in the file.

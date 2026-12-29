# The touch and the book

A strategy has two views of the inside market. The book is the depth feed applied level by level, and it is only as fresh as the venue's last depth frame. The touch is the best bid and ask as last reported by any frame, including the one-level frames a venue sends between depth updates. This page says where the two come from, who reads which, and how the one-level frame travels through the engine, the backtester and the tape.

## Two feeds, one price

A venue may throttle its depth stream and run a separate best-bid/offer stream next to it. Hyperliquid is the case in the tree: it throttles `l2Book` server-side and offers `bbo` for the top. A strategy fed only `l2Book` sees a touch that is stale by up to one throttle interval; a strategy that merges `bbo` into its depth book corrupts the book.

The engine keeps the two apart with a third kind of book update. `BookUpdateType` has `SNAPSHOT` (replace the book), `DELTA` (apply changes) and `TOP_OF_BOOK`: one level per side, nothing deeper. The Hyperliquid connector subscribes `bbo` next to `l2Book` by default (`subscribeBbo`) and publishes each frame as `TOP_OF_BOOK`. Bybit (`orderbook.1`) and Bitget (`books1`) do the same when their config's `subscribeBbo` is set, off by default since their depth streams are not throttled. Polymarket publishes depth only, and its best bid and ask are the top of that depth. A Python feed publishes a top with `Runner.on_book_top`, which the ccxt adapter's `bbo` stream drives from `watch_bids_asks`. A custom C++ connector publishes the type directly.

## The contract of a top-of-book frame

A `TOP_OF_BOOK` frame is the venue's complete word on the touch and nothing else:

- it carries at most one level per side;
- an empty side means that side of the book is empty, not "unchanged" (that is the difference from a `DELTA`, which only carries the sides that changed);
- it says nothing about levels behind the touch.

A depth book cannot apply such a frame. Merging it as a delta leaves a stale better level in place when the top moves away; replacing the book with it as a snapshot throws the depth away. So consumers split into two groups.

Consumers that take the touch from it:

- `CompositeBookMatrix`, the cross-venue matrix: a top becomes the quote of that venue. Levels better than it are dropped from the venue's book, the deeper ones stay for the deltas that follow.
- `SymbolContext`, the per-symbol state every strategy callback receives: a top writes the touch fields and fires `onSymbolTouch` when they changed (next section).
- `SimulatedExecutor`, the backtest venue: a top moves the touch, drops its own levels that are more aggressive than it, keeps the deeper levels from the last depth frame, then runs the same matching pass as a depth update. The backtest runner routes top frames there, and a hand-driven executor takes one through `on_top_of_book` in Python. The one-level `on_best_levels` feed goes the same way. A strategy that sees a fresher touch than the last depth frame therefore fills at that touch, not at the depth frame's best.

Consumers that ignore it:

- `NLevelOrderBook`, the depth book inside `SymbolContext` and anywhere else it is used.
- `BookSnapshotBinAggregator`, which reconstructs depth from snapshots and deltas.

## What the strategy sees

`SymbolContext` carries both views.

| | The book | The touch |
|---|---|---|
| State | `book` (an `NLevelOrderBook`) | `touchBid`, `touchAsk` (each an optional `BookLevel`) |
| Mid | `mid()` | `touchMid()` |
| Written by | depth frames | depth frames and `TOP_OF_BOOK` frames |
| Stamp | `lastUpdateNs` | `lastTouchNs` |

A depth frame writes both: it applies the book, refreshes the touch from the book's best levels, and stamps `lastUpdateNs` and `lastTouchNs` with the frame's exchange timestamp. A top writes the touch and `lastTouchNs` only. Trades and bars stamp `lastUpdateNs` and leave the touch alone; order events write neither.

A top fires `onSymbolTouch`, never `onSymbolBook`: the depth book did not move, and `onSymbolBook` would hand the strategy the previous depth frame's book at touch rate, stamped fresh. `onSymbolTouch` fires whenever the touch changes, price or size on either side or a side appearing or emptying, whichever frame moved it. On a depth frame that moves the touch it fires after `onSymbolBook`, so the strategy gets two callbacks for that one frame. A top that repeats the touch fires nothing and only restamps `lastTouchNs`; a depth frame that leaves the touch where it was fires `onSymbolBook` alone.

In the other callbacks the stamps tell what happened in between: `lastTouchNs` later than the `lastUpdateNs` a strategy saw on its last book callback means a top arrived since the last depth frame it was shown. The stamps are the venue's, at the venue's resolution. Hyperliquid stamps `l2Book` and `bbo` in milliseconds, so a top in the same millisecond as a depth frame carries the same stamp and reads as no move, and a frame the venue sends without a time is stamped 0. `onSymbolTouch` compares the quotes, not the stamps, so it sees those moves too.

Python reads the touch, not the book, wherever it exposes a best price:

| | Best bid, best ask, mid | Stamps |
|---|---|---|
| C++ | `touchBid`, `touchAsk`, `touchMid()`; the depth book stays `book`, `mid()` | `lastTouchNs`, `lastUpdateNs` |
| Python | `best_bid`, `best_ask`, `mid_price` | `last_touch_ns`, `last_update_ns` |

`None` on a side (an empty optional in C++) means that side of the touch is empty. A price of exactly zero is a price, never the empty marker.

The callback is `onSymbolTouch` in C++ and `on_touch` in Python.

## On the tape

The recorder keeps the frame as its own kind. A top is frame type `6` (`BookTop`) after `2` snapshot and `3` delta, with the same payload shape as a depth frame: a `BookRecordHeader` whose `type` byte is `2`, followed by up to one level per side. The frame is additive in the sense the format spec gives the word: a reader that predates it skips the frame by its size and goes on.

Two byte spaces meet here and the readers say which they speak. The record byte is `0` snapshot, `1` delta, `2` top, and that is what `event_type` carries on the rows of `DataReader.read_book_updates()` and `read_bbo()`. The frame type is `2`, `3`, `6`, and that is what `event_type` carries on the rows of `MergedTapeReader.read_books()`. A consumer that reconstructs depth from either must treat the top value as a touch, or skip it; applying it as a delta is the stranded-level failure above.

The C++ recorder hook has a byte space of its own: the `update_type` argument of `BinaryLogRecorderHook::onBookUpdate` is `1` snapshot, `0` delta, `2` top. In Python the book callback takes a bool, `is_snapshot`, for snapshots and deltas, and a top goes to a separate `on_book_top`, one level or `None` per side: this holds for `MarketDataRecorderHook`, `MergedTapeReader.stream_events` and `replay_tapes`. Defining it does not take anything away from the bool-shaped callback, which still receives every snapshot and delta, and code that does not define it skips tops the way an old reader skips the frame. `DataWriter.write_book` writes a top when given `update_type=2`, the record byte, and the batched `write_books` takes the same byte, so rows read back from `read_book_updates()` write back as they were. `metadata.json` carries `has_book_tops` next to `has_book_snapshots` and `has_book_deltas`, and `EventTypeStatsAggregator` counts tops in a `book_tops` column next to its snapshot and delta columns.

A backtest from such a tape replays the frame the way live delivered it: the strategy's touch moves and `onSymbolTouch` fires, the depth book stays put, and the simulated venue fills at the touch the strategy saw.

## See also

- [Read the touch from a strategy](../how-to/read-the-touch.md), with a runnable example
- [BookUpdate](../reference/api/book/book_update.md) and [NLevelOrderBook](../reference/api/book/nlevel_order_book.md)
- [SymbolContext](../reference/api/strategy/symbol_context.md)
- [CompositeBookMatrix](../reference/api/cex/composite_book_matrix.md)
- [The `.lrvx` format](../spec/lrvx.md)
- [Connectors](connectors.md), for the Hyperliquid `bbo` channel

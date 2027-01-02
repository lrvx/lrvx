# How replay works

Replay turns a recorded tape back into the events a strategy saw live. This page follows an event from the disk to the strategy: how segments and tapes become one stream in time order, what the simulated exchange does with each record and in what order, what has to hold for two runs to give the same result, and what each step costs.

## The whole path

```mermaid
flowchart TD
    T1[Tape: a directory of segments] --> R1[BinaryLogReader<br/>puts the segments of one tape in time order]
    T2[Several tapes] --> R2[MergedTapeReader<br/>one symbol table, one time order]
    OWN[Your own source] --> S

    R1 --> S([One stream of ReplayEvent])
    R2 --> S

    S --> BR
    S --> PUMP[StrategyPump, aggregators,<br/>your callback]

    subgraph BR["BacktestRunner: one thread, no buses"]
        direction TB
        CLK[1. Simulated clock] --> EXE[2. SimulatedExecutor]
        EXE --> ST[3. Strategy]
        ST -->|orders| EXE
    end

    R1 --> RC[ReplayConnector<br/>own thread, chosen speed]
    RC --> CB[Connector callbacks] --> BUS[Buses, aggregators, strategy:<br/>the live path]
```

There are two ways to replay, and they answer different questions.

- **`BacktestRunner`** answers "what would this strategy have earned?". It is a loop on the caller's thread. Nothing in it waits for real time, and every event is finished before the next one is read.
- **`ReplayConnector`** answers "does my live system work?". It looks like an exchange connector to everything behind it, and can play the tape at the speed it was recorded.

Both read tapes with the same reader, so both get the same events in the same order.

## A small run, step by step

The rest of the page explains why this output looks the way it does. The tape holds five records. The strategy sends a market order on the first book and a limit order on the first trade, and every order needs 5 ms to reach the venue.

```python
--8<-- "examples/python_replay_trace.py"
```

```text
  0 ms  on_book_update  ask 100.0  position 0.0
  0 ms    market order SUBMITTED
  3 ms  on_book_update  ask 101.0  position 0.0
  7 ms    market order ACCEPTED
  7 ms    market order FILLED at 101.0
  7 ms  on_trade        price 101.0  position 1.0
  7 ms    limit order SUBMITTED
  9 ms  on_book_update  ask 102.0  position 1.0
 14 ms    limit order ACCEPTED
 14 ms    limit order FILLED at 100.0
 14 ms  on_trade        price 99.5  position 2.0
```

- **0 ms.** The strategy sees an ask of 100 and buys. The order is on its way and nothing fills.
- **3 ms.** The ask moves to 101. The order has 2 ms to go.
- **7 ms.** The order was due at 5 ms, but no record has that time, and [time moves only with records](#one-event-in-a-backtest). The trade at 7 ms is the first event after it. The executor lets the order in before it matches anything against the trade, and the order buys at 101 from the book that has stood since 3 ms. The decision was made at 100, so the delay cost 1.
- **7 ms, `on_trade`.** The strategy is called last. The position it sees already has the fill in it. It sends a limit order to buy at 100, which is due at 12 ms.
- **14 ms.** The limit order comes in at the next record, a trade at 99.5. The book still asks 102, so the order rests, and then the trade goes through its price and fills it at 100.

Run it again and the output is the same, line for line.

## The event stream

A tape is a directory of segment files. Trades, book records and side-channel records share one stream of frames inside a segment, so the order between a trade and the book update next to it is on the disk and does not have to be guessed later. The bytes are described in the [tape format specification](../spec/lrvx.md), which is enough to read a tape without lrvx.

A reader decodes each frame into a `ReplayEvent`: a type, a timestamp in Unix nanoseconds, and the record. Prices and quantities stay the fixed-point integers they were recorded as. A frame that fails its CRC is skipped and counted, and a frame of an unknown type is stepped over; the read goes on with the next frame. Damage that hides where the next frame begins, such as a broken length, costs the rest of that segment. The reader counts the segment in `segments_truncated` and goes on with the next one.

Everything behind the reader sees one interface, `IMultiSegmentReader`. Its `forEach` calls you back once per event, and a callback that returns `false` stops the walk. `BacktestRunner::run` takes any implementation of it. To replay data that is not on a tape, implement `forEach` and hand over events in time order.

## One tape in time order

**The timestamp of an event is the exchange's, not the recorder's.** Events are ordered by `exchange_ts_ns`. The receive time is on the tape too, but it depends on the machine and the network of the recorder, and two recorders do not share a clock. A backtest can still show each event to the strategy when it was received, with the exchange at its own time: [`strategy_time="receive"`](../how-to/backtest-with-latency.md#the-strategy-behind-the-exchange).

### Segments that overlap

File names carry the time a segment was opened, which is not the time of its events: an archive import can write day 3 before day 1, and two captures of one day cover the same hours. The order of files is therefore not the order of events.

A segment with the `Sorted` flag holds its events in time order, so its beginning is known without reading it whole. The reader sorts such segments by their first event and walks along the time axis. It opens the next segment only when that segment could hold an event earlier than the ones it already has at hand:

```text
time       ------------------------------------------>
a.lrvx     [=============]
b.lrvx             [=================]
c.lrvx                                   [===========]

open       a      a and b       b         c
```

While several segments are open, a heap holds the next event of each. The reader hands out the earliest one and takes the following event from the same file. With *k* segments open that is about log *k* comparisons per event, and the memory is one 64 KiB buffer or one decompressed block for each of them. A tape that was recorded in order never has two files open, and is read as a plain walk through the files.

**Ties have a fixed rule.** An exchange that sends updates in batches puts many events on one nanosecond, so ties are common. Equal timestamps go by file name, then by position in the segment. The rule itself matters less than having one: without it two runs over the same files could differ.

**A segment without the `Sorted` flag proves nothing.** It can be one that is still being written, or come from a tool that does not sort. It stays where its file name puts it. If it starts before the segments in front of it end, time steps back at that point.

### Events that come late

Inside a segment without the flag, an event can come after others with a later timestamp. There are two ways to put them right.

`forEach`, which `BacktestRunner` and `ReplayConnector` use, reads the whole segment and sorts it. Nothing is lost, and the price is memory for every event of the segment.

`streamForEach` and `run(aggregators)` keep a reorder window, 10 s by default. The reader remembers the latest timestamp it has seen. The boundary is that timestamp minus the window. An event waits in a heap until the boundary has passed it. An event that arrives already behind the boundary is late: it is dropped and counted in `late_dropped`, or raises [E_DATA_002](../errors/E_DATA_002.md) when `strict_ordering` is set. With a window of 10 ms:

| Arrives | Boundary | Handed out | Waiting |
|---|---|---|---|
| 100 | 90 | | 100 |
| 104 | 94 | | 100, 104 |
| 102 | 94 | | 100, 102, 104 |
| 115 | 105 | 100, 102, 104 | 115 |
| 103 | 105 | late, dropped | 115 |
| 120 | 110 | | 115, 120 |
| end of the segment | | 115, 120 | |

The output is in order whatever the input was. Everything handed out lies before the boundary, everything accepted later lies at it or after it, and the boundary never moves back. What the window decides is only how much is dropped, and how many events wait: about the window times the event rate.

One event out of place is enough to need this. A recording that is read often is worth copying once through `BinaryLogWriter` in the order the reader gives, because the copy gets the `Sorted` flag. [What it costs](#what-it-costs) has the difference in numbers, and [Ordering guarantee](../reference/api/replay/binary_log_reader.md#ordering-guarantee) has the full rules.

### Starting in the middle

A segment ends with an index: a timestamp and a file offset for every 1000 events. In a compressed segment events are packed in blocks of up to 1000, the writer sorts each block before it compresses it, and the index has one entry per block with the earliest time in it.

To start at a given time the reader takes the last entry that is strictly earlier, goes to its offset, and passes over the events before the start. Strictly, because events with one timestamp can lie on both sides of an entry. This works only when everything after an entry is at least as late as the entry, so the index is used for `Sorted` segments. A segment with no usable index, or without the flag, is read from its beginning, and each event is compared with the start.

A run that starts in the middle has no book until the next snapshot. How often the recorder writes one decides how much of the beginning is lost.

## Several tapes at once

Each tape records one venue, and tapes are merged when they are read, not when they are written. A recorder that fails then takes down one venue, and any set of tapes can be combined later.

`MergedTapeReader` does two things:

1. **It gives symbols new ids.** The ids on a tape are local to it. The merge keys symbols by exchange and name, so one symbol on two tapes gets one id, and the same name on two exchanges gets two.
2. **It merges the streams by time.** Each tape is first put in order on its own, as above. Then a heap with one entry per tape picks the earliest event. Equal timestamps go by the order the tapes were passed in. Pass them in the same order to get the same run.

It is stricter than the reader of a single tape. If one segment of a tape has no `Sorted` flag, the whole tape goes through the reorder window, and a late event is always an error. Two tapes that hold the book of one symbol over the same time are refused, because there is no right answer to which of the two books a delta belongs to. See [Merge multiple tapes on read](../how-to/multi-tape.md).

## One event in a backtest

`BacktestRunner` handles each event to the end before it reads the next:

```mermaid
sequenceDiagram
    participant R as Reader
    participant B as BacktestRunner
    participant E as SimulatedExecutor
    participant S as Strategy

    R->>B: ReplayEvent
    B->>B: move the clock to the event's time
    B->>E: trade or book
    E->>S: fills of orders that were already waiting
    B->>S: onTrade or onBookUpdate
    S->>E: new order, through the runner's pre-trade gates
    E->>S: order events, and a fill if it can trade now
    B->>R: next event
```

**The clock moves only with events.** The simulated clock is set to the timestamp of the event. It never goes back, even if an event does. Between two events no time passes, so the speed of the machine cannot change a result.

**The executor comes before the strategy.** An order that was already resting meets the event first. The strategy then reacts to a market in which its earlier orders are settled, and an order it sends now cannot trade against the past.

**The executor gets whole books, the strategy gets records.** A delta holds only the levels that changed. The runner keeps the book of each symbol and gives the executor all of it after a delta. That needs a snapshot to start from: deltas before the first snapshot do not reach the executor. The strategy gets every delta as it was recorded, as it would live.

**It all happens on one thread, without the event buses.** With one thread the order of calls is the order of events, and there is no scheduler that could change it. To use more cores, run several backtests side by side, each with its own runner.

### Inside the executor

What the executor does with a record has a fixed order too, and results depend on it.

| | A trade | A book |
|---|---|---|
| 1 | The last price is updated. If the symbol has no book, the touch is too | Requests that were due before this record arrive and meet the book that stood until now |
| 2 | Requests that are due by now arrive: new orders, cancels, replaces, in the order they reach the venue. Orders past their time expire | The new book replaces the old one, and what your orders had taken from it is back. Places in the queue are updated |
| 3 | Resting limit orders fill if the trade went through their price, then those whose turn in the queue has come | Requests that are due at the time of this record arrive, and orders past their time expire |
| 4 | Stops and take-profits that are triggered go off | Resting limit orders fill if the other side has reached their price |
| 5 | Trailing stops follow the price | Stops and take-profits that are triggered go off |
| then | `onTrade` | `onBookUpdate` |

Four consequences are easy to miss:

- A cancel that is due at the time of a trade is in time: it takes the order away before the trade can fill it.
- A trade that moves a trailing stop cannot trigger it. The next event can.
- Which resting orders a trade fills is decided before the first fill is reported. An order you send from `onFill` is not among them, even if the trade went through its price too. It is matched when you send it, against the book; if the symbol has no book, against the price of that trade.
- A limit order larger than the size shown takes that size and waits with the rest. The next book fills the rest only with the size it shows on top of the last one, not all of it ([limit orders](../reference/api/backtest/simulated_executor.md#limit-orders)).

### When an order arrives

With no latency configured, an order is matched inside the call that sends it, against the state the strategy sees. A market order from `onTrade` or `onBookUpdate` fills against the current book, or at the price of the last trade when the tape has no book. That is optimistic: nobody trades on a price in the moment they see it.

With a [latency model](../how-to/backtest-with-latency.md) the delay is drawn once, when the order is sent, and gives the time the order is due. The runner has no timers. Only records move the clock, so the order comes in with the first record at that time or later, of any symbol, and its events carry the time of that record. ([`strategy_time="receive"`](../how-to/backtest-with-latency.md#the-strategy-behind-the-exchange) is the exception: there the order comes in at the very time it is due, and so does the answer.) What it meets is the book of the time it was due: a book stands until the next one replaces it.

Take a market order that is due at 5 ms, and a book that has asked 101 since 3 ms:

| The first record from 5 ms on | The order fills at |
|---|---|
| a trade at 9 ms | 101, from the book that stood at 5 ms |
| a record of another symbol at 7 ms | 101, from the same book |
| a book at 9 ms that asks 103 | 101, from the same book: the order comes in before it is replaced |
| a book at exactly 5 ms that asks 103 | 103, from the new book |

If earlier orders have already taken everything that side of the book shows, a market order pays the price of the last trade. When a trade brings the order in, that is the trade itself, not the last one from before 5 ms.

Two things have no standing book to offer:

- **A tape without books.** A trade is over the moment it is printed. The order meets the first trade at its time or later. If a record of another symbol comes in before that trade, the order comes in with it and takes the last price of its own symbol.
- **An outage that takes the venue down.** The book from before the outage says nothing about the market after it. If its symbol had a book, an order due after the outage began waits for the first one after it, and so does a change of an order's price or size. A bar of the symbol will do as well, at its own price; a trade or a record of another symbol will not. If the tape ends without a book or a bar of the symbol, the order never comes in. A symbol that never had a book has nothing to wait for, and its orders come in as on any tape without books. A cancel needs no price and goes through with the first record, unless an earlier request about the same order is still waiting.

The time between books is still a limit on how fine a latency can be: on a tape that has nothing but a book snapshot every 100 ms, orders with 5 ms and with 50 ms of latency meet the same book.

### Bars

A bar has no record of the way the price took inside it, so the executor walks a fixed one: open, low, high, close. When the stop and the target of a position both lie inside a bar, the low decides first: a long position is stopped out, and a short one reaches its target. A stop fills at the far end of the step that crossed it, so a stop to sell fills at the low of the bar ([what fills where](../how-to/backtest.md#decide-on-bars-fill-on-ticks)).

A bar is over when the strategy sees it: its open, high, low and close are all in the past. If an order from `onBar` could fill inside that bar, the strategy would trade on prices it could not have had. The runner therefore holds the order until the next bar of that symbol opens. An order that already rests in the book and is changed from `onBar` waits for the same open: the change is in force at once, but the order meets no price before that.

`runTapeBarsOnTicks` takes a middle way. The strategy gets bars, and the executor gets the trades and books of the tape. A bar reaches the strategy when the first trade at or after its end arrives. With no latency configured, an order from `onBar` is first matched on that trade, against the book of that moment; book records between the end of the bar and that trade do not fill it. A change of an order in the book reaches the venue on that trade too. See [Decide on bars, fill on ticks](../how-to/backtest.md#decide-on-bars-fill-on-ticks).

### Pausing

`start` runs the same loop, but can stop between two events, step through them one at a time, and break on a time, a count or a condition of your own. The events and their handling are those of `run`. See [Interactive backtest mode](../how-to/interactive-backtest.md).

## Replay through the live path

`ReplayConnector` implements `IExchangeConnector`. It reads one tape on a thread of its own and hands trades and books to the same callbacks a real connector calls, so the code behind it needs no change. One field has another meaning: `recvNs` holds the receive time from the tape, not a reading of the local steady clock, so do not measure latency with it.

**Speed.** At `max()` events go out as fast as they are read. At any other speed the thread waits until each event is due. The due time is counted from one fixed pair, a time on the tape and the moment it was played:

```text
due = played_at + (event_time - tape_time) / speed
```

Waiting for the gap between two neighbours would be simpler, but every wait ends a little late, and the errors would add up over a day of tape. Counted from a fixed pair they do not. If something behind the connector is slow for a while, the replay runs late and then catches up. A change of speed starts a new pair. An event that is due in less than a millisecond goes out at once, so short bursts keep their order but not their spacing.

**Slow consumers.** An event bus makes the publisher wait for [consumers that are required](disruptor.md#required-vs-optional-consumers). At `max()` the replay therefore runs at the speed of the slowest of them, and no event is lost.

**Seek.** `seekTo` opens the tape again at the new time. It also works after the end of the tape. The segment index makes it cheap on `Sorted` segments. A seek does not restore the state of what is behind the connector: a book built from deltas is right again only after the next snapshot.

**Order.** The connector makes its calls in the order of the tape. What happens next is up to the live path. When trades and books go to separate buses, each bus calls the strategy from its own thread, and the order between a trade and a book update can differ from run to run. Use `BacktestRunner` for numbers you want to compare.

## When two runs are the same

A backtest repeats exactly when everything that could differ is fixed:

| What could differ | What fixes it | Where that ends |
|---|---|---|
| The order of events | the tie rules | renamed segment files, or tapes passed in another order, change the order of events with one timestamp |
| Time | the clock is set from the tape | a strategy that reads the system clock |
| The order of calls | one thread | the live path behind `ReplayConnector` |
| Prices and quantities | they stay the integers that are on the tape | |
| Random delays | seeds | see below |
| What the last run left | each run clears fills, orders, positions, the clock, the books, and what the strategy has seen of the market | fields of your own strategy class are yours to reset |

The delays of the venue (`submitAckLatencyNs` and the others) are drawn from a seed in the configuration, and every run starts from it again. A `LatencyModel` is an object you own, and it goes on from where the last run stopped: call `reset(seed)` before the next one. The C++ standard does not say how its normal, exponential and integer distributions compute their values, so one seed can give other delays with another standard library. Compare runs with random delays on one platform.

[Reruns](../reference/api/backtest/backtest_runner.md#reruns) lists what is cleared and what is not. The [replay-equivalence gate](replay-equivalence-gate.md) checks in CI that a small tape repeats, and [Venue-stack reproducibility](venue-stack-reproducibility.md) goes through each source of randomness in the simulated venue.

## What it costs

Measured on one core of an Apple M4 Pro, in a release build with link-time optimization, on tapes already in the file cache. The tape has a million events, half of them trades and half book records: deltas of five levels a side, and a snapshot of twenty every 2000 events. Each figure is the best of at least five runs. Expect other numbers on another machine; the proportions are what to take from here.

**Reading**

| Tape | Per event |
|---|---|
| uncompressed, 136 bytes an event | 22 ns |
| LZ4, 65 bytes an event | 49 ns |
| 16 segments, one after another | 22 ns |
| 4 segments over the same time | 32 ns |
| 16 segments over the same time | 45 ns |
| 4 tapes merged | 30 ns |
| 16 tapes merged | 35 ns |

Merging is cheap: sixteen sources cost about as much more as decompression does. The index pays off when a run needs a part of the tape: the last thousand events take 0.1 ms, and reading everything takes 22 ms.

**One event out of place**

The same tape with a single event 5 ms late, so that its one segment has no `Sorted` flag:

| Path | Per event | Peak memory |
|---|---|---|
| `Sorted`, read as it is | 22 ns | 1.3 MB |
| reorder window of 10 s, here 10,000 events | 168 ns | 17 MB |
| whole segment sorted, as `BacktestRunner` does | 317 ns | 1.06 GB |

**Backtest with an empty strategy**, reading included

| Tape | Per event |
|---|---|
| trades only | 20 ns |
| a book of 10 levels a side | 120 ns |
| a book of 50 levels a side | 210 ns |
| a book of 200 levels a side | 560 ns |
| a book of 1000 levels a side | 2000 ns |

The tapes with a book hold book records only: a snapshot every 1000 records, and deltas of at most five levels a side in between.

A trade costs about 8 ns on top of reading it. The cost of a book record grows with the depth of the book, however small the delta is, because the executor gets the whole book each time. If the strategy and its orders stay near the touch, a tape with fewer levels makes the run faster. Resting orders add up as well, since a trade is checked against each of them: 10 orders bring a trade to 70 ns, 100 orders to 420 ns.

## The choices behind it

| Choice | What it gives | What it costs |
|---|---|---|
| The backtest is a loop, not the live engine fed from a tape | The same result every time, and no cost for threads | It does not test your live wiring. `ReplayConnector` is for that |
| Events go by exchange time, not by receive time | Tapes of different recorders fit together, and a slow recorder changes nothing | On two venues the strategy sees the far one earlier than it could live, unless the run has [`strategy_time="receive"`](../how-to/backtest-with-latency.md#the-strategy-behind-the-exchange) |
| Tapes are merged when they are read | One recorder per venue, any combination later | A few nanoseconds per event, and an open file per tape |
| Only records move the clock, there is no queue of timers | One order of events, the one on the tape | An order that arrives between two records is reported at the time of the next, unless the run has `strategy_time="receive"` |
| The executor gets the whole book after each delta | Matching always sees a complete book | The cost of a record grows with the depth of the book |

## What replay leaves out

- **The delay of the feed.** The strategy sees an event at its exchange time. The receive time stays on the tape, and the runner does not use it unless you ask for [`strategy_time="receive"`](../how-to/backtest-with-latency.md#the-strategy-behind-the-exchange). A strategy that compares venues can check how old each quote is with [`MultiFeedClock`](../how-to/multi-feed-clock.md).
- **Your effect on the market.** The tape does not react to your orders. The executor models a place in the queue and slippage, but the recorded trades and books stay as they were. What a market order takes from the book is back with the next book record.
- **Side-channel records.** Option quotes and pool states are read and counted, and not given to the strategy. Read them from the tape directly.
- **Events that were not recorded.** A gap in the tape is a gap in the replay. The [validator](../reference/api/replay/validator.md) reports damaged segments.

## Which one to use

| You want | Use |
|---|---|
| Profit and fills of a strategy on ticks | `BacktestRunner::runTape` |
| The same over several venues | `BacktestRunner::runTapes` |
| A strategy that works on bars | `runTapeBars`, or `runTapeBarsOnTicks` for fills on ticks |
| To step through a run and look inside | `BacktestRunner::start` |
| To run the live system from a recording | [`ReplayConnector`](../reference/api/replay/replay_connector.md) |
| To check a signal over a tape, with no orders | [`StrategyPump`](../how-to/strategy-pump.md) |
| Statistics over a tape | [Aggregators](../how-to/aggregate-tape-events.md) |
| The raw events in Python | [`replay_tape`](../how-to/tape-record.md#replay-a-tape) or `replay_tapes` |

`BacktestRunner` has the same methods in Python, in snake case: `run_tape`, `run_tapes`, `run_tape_bars`, `run_tape_bars_on_ticks`. `ReplayConnector`, `StrategyPump` and the interactive mode are C++ only.

## Where it is in the code

| Part | File |
|---|---|
| Reader interface, `createMultiSegmentReader` | `include/lrvx/replay/abstract_event_reader.h` |
| One tape: order, reorder window, index | `src/replay/binary_log_reader.cpp` |
| Several tapes | `src/replay/merged_tape_reader.cpp` |
| Backtest loop | `src/backtest/backtest_runner.cpp`, `processEvent` |
| Matching | `src/backtest/simulated_executor.cpp` |
| Replay at a chosen speed | `src/replay/replay_connector.cpp` |

## See also

- [Record and replay tapes](../how-to/tape-record.md)
- [Running a backtest](../how-to/backtest.md)
- [Clock domains](clock-domains.md)
- [The touch and the book](the-touch.md)

# How replay works

Replay turns a recorded tape back into the events a strategy saw live. This page follows one event from the disk to the strategy, and gives the reason for each step on the way: who puts events in order, who moves the clock, when an order can fill, and what has to hold for two runs to give the same result.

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

## The event stream

A tape is a directory of segment files. Trades, book records and side-channel records share one stream of frames inside a segment, so the order between a trade and the book update next to it is on the disk and does not have to be guessed later. The bytes are described in the [tape format specification](../spec/lrvx.md), which is enough to read a tape without lrvx.

A reader decodes each frame into a `ReplayEvent`: a type, a timestamp in Unix nanoseconds, and the record. Prices and quantities stay the fixed-point integers they were recorded as. A frame that fails its CRC is skipped and counted, and a frame of an unknown type is stepped over; the read goes on with the next frame. Damage that hides where the next frame begins, such as a broken length, costs the rest of that segment. The reader counts the segment in `segments_truncated` and goes on with the next one.

Everything behind the reader sees one interface, `IMultiSegmentReader`. Its `forEach` calls you back once per event, and a callback that returns `false` stops the walk. `BacktestRunner::run` takes any implementation of it. To replay data that is not on a tape, implement `forEach` and hand over events in time order.

## Who puts events in order

**The timestamp of an event is the exchange's, not the recorder's.** Events are ordered by `exchange_ts_ns`. The receive time is on the tape too, but it depends on the machine and the network of the recorder, and two recorders do not share a clock.

**Segments are ordered by what they prove.** File names carry the time a segment was opened, which is not the time of its events: an archive import can write day 3 before day 1. A segment with the `Sorted` flag proves where its events start. The reader visits such segments in time order and merges those that overlap, event by event. A segment without the flag, such as one that is still being written, proves nothing and stays where its file name puts it. If it starts before the segments in front of it end, time steps back at that point.

**Ties have a fixed rule.** An exchange that sends updates in batches puts many events on one nanosecond, so ties are common. Equal timestamps go by file name, then by position in the segment. The rule itself matters less than having one: without it two runs over the same files could differ.

**Late events depend on the way you read.** In a segment without the `Sorted` flag an event can come after others with a later timestamp.

| Read path | What it does with a segment that is not `Sorted` | Memory |
|---|---|---|
| `forEach`, used by `BacktestRunner` and `ReplayConnector` | reads the whole segment and sorts it, nothing is lost | one segment |
| `streamForEach`, `run(aggregators)` | keeps a reorder window, 10 s by default; an event later than that is dropped and counted | the window |

A `Sorted` segment is streamed on both paths and needs neither. The full rules are in [Ordering guarantee](../reference/api/replay/binary_log_reader.md#ordering-guarantee).

## Several tapes at once

Each tape records one venue, and tapes are merged when they are read, not when they are written. A recorder that fails then takes down one venue, and any set of tapes can be combined later.

`MergedTapeReader` does two things:

1. **It gives symbols new ids.** The ids on a tape are local to it. The merge keys symbols by exchange and name, so one symbol on two tapes gets one id, and the same name on two exchanges gets two.
2. **It merges the streams by time.** Equal timestamps go by the order the tapes were passed in. Pass them in the same order to get the same run.

It is stricter than the reader of a single tape. An event later than the reorder window is always an error here ([E_DATA_002](../errors/E_DATA_002.md)). Two tapes that hold the book of one symbol over the same time are refused, because there is no right answer to which of the two books a delta belongs to. See [Merge multiple tapes on read](../how-to/multi-tape.md).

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

**A new order trades against the state the strategy sees.** With no latency configured, a market order sent from `onTrade` or `onBookUpdate` fills at once against the current book, or at the price of the last trade when the tape has no book. That is optimistic. With a [latency model](../how-to/backtest-with-latency.md) the order waits, and meets the market as it is when the order arrives.

**The executor gets whole books, the strategy gets records.** A delta holds only the levels that changed. The runner keeps the book of each symbol and gives the executor all of it after a delta. That needs a snapshot to start from: deltas before the first snapshot do not reach the executor. The strategy gets every delta as it was recorded, as it would live.

**It all happens on one thread, without the event buses.** The buses exist to pass events between threads. A backtest has nothing to pass: with one thread the order of calls is the order of events, and there is no scheduler that could change it. To use more cores, run several backtests side by side, each with its own runner.

### Bars

A bar is over when the strategy sees it: its open, high, low and close are all in the past. If an order from `onBar` could fill inside that bar, the strategy would trade on prices it could not have had. The runner therefore holds the order until the next bar of that symbol opens.

`runTapeBarsOnTicks` takes a middle way. The strategy gets bars, and the executor gets the trades and books of the tape. A bar reaches the strategy when the first trade at or after its end arrives. With no latency configured, an order from `onBar` is first matched on that trade, against the book of that moment; book records between the end of the bar and that trade do not fill it. See [Decide on bars, fill on ticks](../how-to/backtest.md#decide-on-bars-fill-on-ticks).

### Pausing

`start` runs the same loop, but can stop between two events, step through them one at a time, and break on a time, a count or a condition of your own. The events and their handling are those of `run`. See [Interactive backtest mode](../how-to/interactive-backtest.md).

## Replay through the live path

`ReplayConnector` implements `IExchangeConnector`. It reads one tape on a thread of its own and hands trades and books to the same callbacks a real connector calls, so the code behind it needs no change. One field has another meaning: `recvNs` holds the receive time from the tape, not a reading of the local steady clock, so do not measure latency with it.

**Speed.** At `max()` events go out as fast as they are read. At any other speed the thread waits until each event is due, counted from the timestamps on the tape. An event that is due in less than a millisecond goes out at once.

**Seek.** `seekTo` opens the tape again at the new time. It also works after the end of the tape. The segment index makes it cheap on `Sorted` segments. A seek does not restore the state of what is behind the connector: a book built from deltas is right again only after the next snapshot.

**Order.** The connector makes its calls in the order of the tape. What happens next is up to the live path. When trades and books go to separate buses, each bus calls the strategy from its own thread, and the order between a trade and a book update can differ from run to run. Use `BacktestRunner` for numbers you want to compare.

## When two runs are the same

A backtest repeats exactly when these stay the same:

- the tape, and for several tapes the order they are passed in;
- the configuration, including the seeds of the latency models;
- the strategy, if it takes the time from the events and not from the system clock.

Each run starts by clearing what the last one left: fills, orders, positions, the clock, the books, and what the strategy has seen of the market. Fields of your own strategy class are yours to reset. [Reruns](../reference/api/backtest/backtest_runner.md#reruns) lists what is cleared and what is not.

The [replay-equivalence gate](replay-equivalence-gate.md) checks this in CI for a small tape, and [Venue-stack reproducibility](venue-stack-reproducibility.md) goes through each source of randomness in the simulated venue.

## What replay leaves out

- **The delay of the feed.** The strategy sees an event at its exchange time. The receive time stays on the tape, and the runner does not use it.
- **Your effect on the market.** The tape does not react to your orders. The executor models a place in the queue and slippage, but the recorded trades and books stay as they were.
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

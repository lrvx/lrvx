# Reproducibility bundles with `lrvx bundle`

A bundle is a single tarball that encodes everything needed to reproduce a backtest result on another machine: strategy code, the captured tape it ran against, the engine version, and the expected output. `lrvx bundle pack` captures a run; `lrvx bundle validate` replays it and compares the result with the expected output field by field (trade count, every fill's symbol, side, price and quantity, total filled quantity), along with the strategy and tape hashes, the engine version and the run's trace, record by record for a bundle packed now.

**`lrvx bundle replay` and `lrvx bundle validate` run the strategy code shipped inside the bundle.** A bundle is designed to be shared, which is exactly why this matters: replaying one is the same as running any other code someone handed you. Only replay or validate a bundle from a source you trust. Nothing in the format authenticates who produced it.

## Why this exists

Backtest divergence is the most common bug in algorithmic trading. A strategy passes on your laptop, fails on someone else's machine, or behaves differently after an engine bump. A bundle pins all the inputs (strategy SHA, tape SHA, engine version, slippage config) and the recorded output, so divergence becomes a hard CI failure instead of a slow erosion of trust.

## Layout

```
bundle.tar
├── manifest.json          # versions + integrity hashes + config
├── strategy/
│   └── my_strategy.py     # your strategy module, under its own file name
├── config/
│   └── params.json        # runtime params (slippage, queue model, ...)
├── tape/                  # the tape this run drove against
│   ├── metadata.json
│   └── *.lrvx
├── expected_output.json   # fill sequence, totals, trade count (legacy JSON summary)
└── expected.lrvxrun/      # per-run trace: signals, orders, fills
    ├── manifest.json
    ├── signals-*.bin
    ├── orders-*.bin
    └── fills-*.bin
```

Older bundles produced before the `.lrvxrun` ride-along landed contain only `expected_output.json`. The replay path falls back to JSON-only diff for those; new bundles ship both, so a reader can do richer signal / order / fill comparisons against the bundled trace.

## Pack

```bash
lrvx bundle pack \
    --strategy ./my_strategy.py \
    --tape ./tapes/bybit-btc-2026-05-07 \
    --output ./bundles/strat-2026-05-07.tar \
    --slippage-model fixed_bps --slippage-bps 5
```

Pack runs the strategy through the supplied tape with the given config, captures the fill sequence as `expected_output.json`, and writes the bundle. The tarball is reproducible-friendly: same inputs produce a manifest with the same SHAs.

### The run is a backtest

Pack and replay give the tape's trades to the strategy in a `BacktestRunner` session, so the fills in the bundle are the fills `BacktestRunner` makes on the same trades with the same slippage and tick. The strategy hears its own fills and order updates: `on_fill` and `on_order_update` are called, `position()` and `ctx.position` hold what it has, and an order's time in force, `post_only`, reduce-only and close-position flags count.

The manifest of a bundle packed this way has `backtest_session: true`. A bundle without the key was packed by a run that told the strategy nothing about its orders: `position()` was always 0, so a strategy that buys when it is flat bought on every trade. Its replay runs it the same way, so it validates as it did, but its fills are not those of a backtest. Pack it again to get them.

### Slippage

`--slippage-model` picks the simulator's slippage, and each model takes its size from its own option:

| Model | Option | Fill moves by |
|---|---|---|
| `fixed_ticks` | `--slippage-ticks N`, with `--tick-size` as the price of one tick | N ticks |
| `fixed_bps` | `--slippage-bps B` | B basis points of the price |

A model without its option, or with a size that is not positive, stops pack with a message and exit code 2, and so does a size option of another model: either would pack a run with a slippage other than the one asked for.

`volume_impact` is refused too, by `pack_bundle` itself, with a `ValueError` (exit code 2 from the CLI). It moves a price by the order's share of the touch quantity, and a bundle replays trades only, so with no order book it would never move one. A bundle packed with it before this check still replays as it did.

### The tick

Pack learns the symbol's tick from `--tick-size` (`pack_bundle(tick_size=...)`) and nowhere else; it reads nothing about the tick from the tape. Without it the symbol is registered with no declared tick, so order and trigger prices are not checked against one -- the same as running the strategy on a symbol registered without `tick_size`. With it, prices off that tick are refused at pack and at every replay. The manifest records the choice as `tick_size_declared` (with `tick_size` beside it, 0.01 when none was declared).

Bundles packed before `tick_size_declared` existed have no such key. Pack then always declared its tick (0.01 unless `--tick-size` said otherwise), so replay of such a manifest declares `tick_size`, or 0.01 when that key is absent too: an old bundle replays exactly as it always has.

## Replay

```bash
lrvx bundle replay ./bundles/strat-2026-05-07.tar
```

Extracts the bundle, runs the strategy through the bundled tape with the bundled config, and prints actual versus expected counts. Replay does not assert; for the assertion use `validate`.

## Validate

```bash
lrvx bundle validate ./bundles/strat-2026-05-07.tar
```

Replay plus a strict comparison against the recorded `expected_output.json`. Exits `0` on match, `1` on divergence with a per-key diff printed to stderr. This is the form to wire into CI.

## What's compared

The validator checks `trade_count`, `fill_count`, the per-fill `(symbol, side, price, quantity)` tuples in order, and `total_filled_quantity`, plus `cancel_count`, `modify_count` and `reject_count` (see [Cancels, modifies and refused orders](#cancels-modifies-and-refused-orders)). An older bundle is compared on the counts its `expected_output.json` has. The JSON summary carries no order ids; for a bundle packed now they are compared in the trace (below).

It also recomputes `strategy_sha256` and `tape_sha256` from what was actually extracted and re-hashes the running engine's version, then compares all three against the values the manifest recorded at pack time. This catches a bundle whose strategy file or tape changed after packing, even if `expected_output.json` was re-recorded to match the new content. It is not a substitute for signing: the manifest lives unsigned in the same archive it describes, so a party who edits the strategy can recompute these hashes too. What it does catch is accidental drift and an engine-version mismatch, which is the common case this format exists for.

When the bundle ships an `expected.lrvxrun/` trace, the validator also compares it with a trace captured from the replay. What is compared depends on what the expected trace holds, and the result says which in `lrvxrun_compared` (the same value in `actual` and `expected`):

| Bundle | Expected trace holds | Compared | `lrvxrun_compared` |
|--------|----------------------|----------|--------------------|
| Manifest has `lrvxrun_records_comparable: true` (every bundle packed now) | one signal per signal the strategy sent, the order events (see [Cancels, modifies and refused orders](#cancels-modifies-and-refused-orders)), one fill per fill | the three counts below, and every record in order, field by field, except `run_ts_ns`: `lrvxrun_signals`, `lrvxrun_order_events`, `lrvxrun_fills` | `signal, order event and fill records` |
| Manifest has `lrvxrun_signals_recorded: true` but not `lrvxrun_records_comparable` | the same three record kinds | `lrvxrun_signal_count`, `lrvxrun_order_count`, `lrvxrun_fill_count` | `signals, order events, fills` |
| No `lrvxrun_signals_recorded`, and the trace has at least one signal or order event | the same three record kinds | the same three counts | `signals, order events, fills` |
| No `lrvxrun_signals_recorded`, and the trace has no signal and no order event | fills only | `lrvxrun_fill_count` | `fills` |
| No `expected.lrvxrun/` at all | nothing | the JSON fields alone | key absent |

The third row is a bundle packed while pack lost its signals: the runner's order ids are `(subscriber id << 32) + n`, the trace writer took a 32-bit signal id, and the refused write was swallowed together with the order event that followed it. Such a trace has fills and nothing else, so it cannot say how many signals the run emitted; the replay's signal and order-event counts are left out of both sides instead of being compared with zero. A trace from that time with any signal or order event in it recorded all of them, because one run's ids are all in the same range.

Pack now writes the signal with its whole 64-bit id (`signal_id64` on the record is the order id, and the order event's and the fill's `order_id` equal it), and a signal or order event that cannot be written fails the pack or the replay with a `RuntimeError` naming the trace and the writer's error. Nothing about the trace is skipped quietly.

Each record of the trace pack writes carries the fields the [`.lrvxrun` spec](../spec/lrvxrun.md) gives it. `feed_ts_ns` is the tape event the record belongs to: for a signal and its order event the trade the strategy was handling, for a fill the simulator's time of the fill. `run_ts_ns` is the wall clock at the moment the record was produced, so a fill sorts between the order that caused it and whatever the strategy did next. `fill_id` numbers the run's fills 1, 2, 3, ... (the simulator issues no fill ids of its own), so two fills of one order are two ids. `liquidity` says whether the simulator filled the order as maker or taker; without `backtest_session` in the manifest it is taker on every fill. Before this, every fill was written after the run had ended, with one `run_ts_ns` for all of them, `feed_ts_ns` 0, and the order's id in `fill_id`.

### Triggers of conditional orders

An order event record has one price field, `price_raw`, and pack writes the order's limit price there, as the capture listener does: 0 for a `stop_market` or `tp_market`, the limit for a `stop_limit` or `tp_limit`. The record has no field for a trigger, so pack writes it into the payload of the order's submit signal, as compact JSON with sorted keys:

| Order type | Payload |
|---|---|
| `stop_market`, `stop_limit`, `tp_market`, `tp_limit` | `{"trigger_price_raw": N}`, the trigger the simulator arms (the signal's price when it names no trigger), scale 1e8 |
| `trailing_stop` | `{"trailing_bps": N, "trailing_offset_raw": N}`, the distance its trigger follows the market by |

Any other order's signal has an empty payload. Validate compares payloads with the rest of the record, so a stop at another trigger is a diff on `lrvxrun_signals[i]`; before this a submit record of a `stop_market` carried `price_raw` 0 and no trigger, and two runs with their stops at different triggers wrote the same trace.

The manifest of a bundle packed this way has `conditional_triggers_recorded: true`. A bundle without the key was packed when the trace held no trigger; its replay writes none, so it validates as it did.

### Order flags

Every order event has the order's post-only, reduce-only and ioc marks in `flags`, the same as the C++ capture listener writes, and validate compares them with the rest of the record. The manifest of a bundle packed this way has `order_flags_recorded: true`. A bundle without the key was packed when `flags` was always 0; its replay writes 0, so it validates as it did.

### Record by record

A bundle packed now records `lrvxrun_records_comparable: true` in its manifest, and validate reads every signal, order-event and fill record from both traces and compares them in order, field by field. A record that differs is one diff line naming the record and the fields, for example `lrvxrun_fills[1]: price_raw actual=10100000000 expected=10100000001`; a record that one side has and the other does not is named as missing. Before this the comparison was of the counts alone, so a fill at another price, an order on the other side or a signal under another name passed as long as the number of records agreed.

One field is left out: `run_ts_ns`, on every record kind. It is the wall clock at the moment the record was produced, so no two runs agree on it, in one process or in two. Everything else is the same at each replay of one bundle, including in another process: `feed_ts_ns` comes from the tape and the simulator's clock; the order ids (`signal_id`, `signal_id64`, `order_id`, `parent_signal_id`) are `(subscriber id << 32) + n` from the one strategy pack attaches, numbered by that strategy alone; `fill_id` numbers the run's fills; prices, quantities, fees, sides, kinds, flags, names, symbol ids and payloads follow from the tape and the strategy. The trace's manifest (`run_started_ns`, `run_ended_ns`) is not compared, since it is wall clock too.

A bundle packed before that marker validates as it did: the comparison is of the record counts in the table above, never of ids or timestamps.

A trace that is present but cannot be read fails validation with a `lrvxrun_read_error` diff line naming the side and the reader's error; it is never skipped.

If you need stricter comparison (per-fill timestamps, intermediate equity curve), open an issue. The current set is the minimum that catches engine-level regressions; extending it is cheap once a real divergence shows up.

## Strategy file rules

The strategy file is a normal Python module. Pack expects exactly one `lrvx.Strategy` subclass; multiple subclasses fail with a clear error. The class is instantiated with the symbol list pack registered; if your `__init__` does not accept that, pack falls back to a no-arg constructor.

```python
import lrvx


class MyStrategy(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self._fired = False

    def on_trade(self, ctx, trade):
        if self._fired:
            return
        self._fired = True
        self.market_buy(0.01)
```

Strategy state should reset every run (no global side effects, no clock dependencies, no random-without-seed). If your strategy uses `random`, seed it from the trade timestamp or pin a seed in the strategy code.

## Cancels, modifies and refused orders

A strategy's `cancel_order`, `cancel_all_orders` and `modify_order` act in a bundle as they do in any backtest. For a modify, the new price becomes the trigger of a `stop_market`, `tp_market` or `trailing_stop` order and the limit of any other order, and the new quantity is what is left to work. An off-tick modify, or one naming an order that is no longer working, is refused and leaves the order as it was. A cancelled order no longer fills, and a modified one fills at its new price and size, at pack and at every replay.

The trace has a signal for each call, named `cancel`, `cancel_all` or `modify`, whose `signal_id64` is the order's id (0 for a cancel-all), and an order event for each thing the simulator did to an order, in the order it did them:

| Event | When |
|---|---|
| `SUBMIT` | the simulator took the order |
| `REJECT` | it refused the order, with its reason in `reason`. An order refused before it was taken, such as one priced off the tick, has a `REJECT` and no `SUBMIT` |
| `CANCEL` | the order was taken off: by the strategy, or by the simulator itself, as what is left of an `ioc` order is |
| `MODIFY` | the simulator took the new price and quantity |
| `EXPIRE` | the order's time ran out |

A `MODIFY` has the price the modify moved: the trigger of a `stop_market`, `tp_market` or `trailing_stop`, the limit of any other order. A cancel of an order that has already filled or been cancelled, and a refused modify, write the signal and no order event.

`expected_output.json` counts the events as `cancel_count` (every `CANCEL`), `modify_count` and `reject_count`, and validate compares the three, along with the records.

Older bundles replay as they were packed:

- without `backtest_session` in the manifest, the trace has a `SUBMIT` for every order sent, refused or not, there is no `REJECT`, `EXPIRE` or `reject_count`, and `cancel_count` counts the strategy's cancels only;
- without `cancels_and_modifies_routed` too, the strategy's cancels and modifies were dropped when it was packed, and its replay drops them again.

## What's not handled

- Order book events of the tape. The run gets the tape's trades only, so there is no spread, no queue and no depth in it.
- Fees, order latency and a lot size. A bundle has no setting for them: the run charges no fee, orders arrive at once, and quantities are not checked against a step.
- The DEX liquidity signals (`provide_liquidity`, `withdraw_liquidity`). They are in the trace, and the simulator does nothing with them, as in a backtest.
- Multi-strategy ensembles. Pack supports one strategy per bundle.
- Network or exchange-stub bundles. The tape is the only input source.

## Versioning

`bundle_format_version` is recorded in the manifest. A reader from a newer lrvx release reads `v1` bundles; a `v1` reader rejects newer bundles with a clear error rather than parsing them wrong. Migration paths land alongside any future format bump.

## See also

* [Record and replay tapes](tape-record.md). Bundles consume the same `.lrvx` format.
* [Paper trading](paper-trading.md). Paper mode and bundle replay run the same backtest session.
* [Backtest with realistic fills](backtest-realistic-fills.md). The slippage / queue knobs flow into bundles unchanged.

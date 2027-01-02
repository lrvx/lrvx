# Add latency to a backtest

A backtest runs in instant mode by default: no order latency. On tick and book replay an order is tried the moment it is submitted, against the market state the strategy is reacting to, so a market order sent from `on_trade` takes the book standing at that moment, or that trade's own price when the tape carries no book, not the next print. On bar replay an order sent from the bar callback is held and fills at that symbol's next bar open, because the simulator has already walked the bar the strategy was shown (see [Bar callbacks fill at the next open](../reference/api/backtest/backtest_runner.md#bar-callbacks-fill-at-the-next-open)). That is fine for bar-driven strategies on minute-or-larger timeframes. For market-making, latency arbitrage, and HFT-style work, the gap between event arrival, decision, and round-trip to the exchange is what determines whether a fill happens at all.

Latency models live in the C++ engine and have the same surface in Python. Each draw covers `feed` (event arrival to engine), `order` (engine submit to exchange), and `fill` (exchange match to engine notification).

`BacktestConfig::latency` takes one of these models and the simulator applies its `order_delay()` itself: an order submitted at `T` is not marketable until `T + order_delay()`, and its fill is stamped at the time it actually matched. A cancel and a replace take effect `order_delay()` later too. In Python the same field is the `latency` argument of `BacktestRunner`, next to the venue ack latencies. `feed_delay()` and `fill_delay()` are used by a run with [`strategy_time="receive"`](#the-strategy-behind-the-exchange), where the strategy learns of everything late; without it they are a sampling primitive the user app applies to its own timestamps -- see [What is wired, what is not](#what-is-wired-what-is-not). On bar replay a deferred order moves by whole bars -- see [Latency on bar replay](#latency-on-bar-replay).

## The models

| Model | Use when |
|---|---|
| `ConstantLatency` | Baseline. A fixed delay per component. Good for "what if my round-trip were always 5ms" experiments. |
| `GaussianLatency` | Symmetric jitter around a mean. Good for stable links with a tight measured standard deviation. |
| `ExponentialLatency` | Heavy right tail. Default for network-bound latency where the histogram is one-sided. |
| `EmpiricalLatency` | Resample with replacement from observed values. Use this when you have a recording of live latencies and want backtest realism that matches the distribution shape, including bimodality. |
| `RecordedLatency` | Take the delay of each record from the tape itself. For [`strategy_time="receive"`](#the-strategy-behind-the-exchange) only. |

Every model implements `feed_delay() / order_delay() / fill_delay()` returning non-negative nanoseconds, plus a `sample()` that bundles all three. `RecordedLatency` has an `order_delay()` only: its other delays belong to a record, so asking the model for them raises.

## Quick start

```python
from lrvx.latency_models import GaussianLatency

latency = GaussianLatency(
    feed_mean_ns=600_000, feed_stddev_ns=80_000,
    order_mean_ns=1_200_000, order_stddev_ns=200_000,
    fill_mean_ns=600_000, fill_stddev_ns=80_000,
    seed=42,
)
s = latency.sample()
print(s.feed_ns, s.order_ns, s.fill_ns)
```

Pass `seed` for reproducible runs. `reset(seed)` replays the same sequence.

## Define your own model

Subclass `LatencyModel` and implement all three snake-case methods. The runner
checks these methods when it is constructed. A method may return any real
number, a NumPy one included: its fraction is dropped, and a negative value is
treated as zero, just like the built-in stochastic models. Anything else is an
error that names the method. An error of the model, this one or its own, is
raised by the run once the data is through: the order it was asked for has no
answer, so the numbers of that run mean nothing.

```python
import lrvx

class FixedOrderDelay(lrvx.LatencyModel):
    def feed_delay(self) -> int:
        return 0

    def order_delay(self) -> int:
        return 5_000_000  # 5 ms

    def fill_delay(self) -> int:
        return 0

registry = lrvx.SymbolRegistry()
bt = lrvx.BacktestRunner(registry, latency=FixedOrderDelay())
```

To change one delay of a built-in model, subclass that model. The methods you do
not define keep its answers, and `super()` gives you the one you replace:

```python
import lrvx

class SlowEveryTenth(lrvx.GaussianLatency):
    orders = 0

    def order_delay(self) -> int:
        self.orders += 1
        extra = 50_000_000 if self.orders % 10 == 0 else 0  # 50 ms
        return super().order_delay() + extra

latency = SlowEveryTenth(order_mean_ns=5_000_000, order_stddev_ns=1_000_000, seed=7)
bt = lrvx.BacktestRunner(lrvx.SymbolRegistry(), latency=latency)
```

## Order latency the engine applies for you

Attach a model to the runner and the executor holds each order out of matching
for the delay it draws, and carries out each cancel and replace that much later:

=== "Python"

    ```python
    import lrvx

    bt = lrvx.BacktestRunner(
        reg, fee_rate=0.0004, initial_capital=10_000.0,
        latency=lrvx.ConstantLatency(0, 5_000_000, 0),   # 5 ms order delay
        submit_ack_latency_ns=2_000_000,                  # plus 2 ms venue ack
    )
    ```

=== "C++"

    ```cpp
    BacktestConfig cfg;
    cfg.latency = std::make_shared<ConstantLatency>(/*feed_ns=*/0,
                                                    /*order_ns=*/5'000'000,
                                                    /*fill_ns=*/0);
    cfg.submitAckLatencyNs = 2'000'000;
    BacktestRunner runner(cfg);
    ```

Driving a `SimulatedExecutor` by hand in C++, the same config applies to it:

```cpp
BacktestConfig cfg;
cfg.latency = std::make_shared<ConstantLatency>(/*feed_ns=*/0,
                                                /*order_ns=*/5'000'000,
                                                /*fill_ns=*/0);

SimulatedExecutor exec(clock);
exec.applyConfig(cfg);           // or exec.setLatencyModel(model) directly

exec.submitOrder(marketBuy);     // SUBMITTED fires; nothing fills yet
clock.advanceTo(submitNs + 5'000'000);
exec.onBookUpdate(...);          // ACCEPTED, then the fill, stamped here
```

The delay is drawn once per request and added to the venue's own ack latency
for it (`submit_ack_latency_ns`, `cancel_ack_latency_ns` or
`replace_ack_latency_ns`), so a model and an ack profile compose rather than
override each other. The branch is on the sampled value, not on whether a
model is attached: a `ConstantLatency(0, 0, 0)` reproduces the instant
baseline to the nanosecond.

The market is free to move inside the window, which is the point: the order
does not fill against the book the strategy saw, but against the one that
stands when it arrives. Its events carry the time of the first record stamped
at or after the arrival: see
[When an order arrives](../explanation/replay.md#when-an-order-arrives).

A cancel or a replace inside that window is under way, not done. The strategy
gets `PENDING_CANCEL` or `REPLACE_SUBMITTED` at once, the order stays live and
can fill, and `CANCELED` or `REPLACED` comes when the request arrives. An order
that filled first answers with `REJECTED` and `late_cancel_after_fill`: see
[Model cancellation ack latency](cancel-latency-modeling.md).

- A cancel-all is one request: one draw, the same for all its orders.
- A request never arrives before the order it is about.
- A request that the venue does not get takes no draw: one refused by the rate
  limit, one for an order that is gone, or one for an order that still waits for
  the next bar's open.
- What the venue does by itself is not delayed: the other leg of an OCO or a
  bracket, the end of a GTD order.

A stochastic model keeps drawing from where it left off across a re-run; call
`model.reset(seed)` before the second run to replay the same sequence.

### Which delay to set

By default the runner hands an event to the strategy at the time the exchange
stamped it. A live strategy gets the same event later, and the runner does not
add that part: it asks a model for `order_delay()` only. So `order_delay()` has
to hold the whole way from the event to the matching engine:

**`order_delay()` = the delay of the data + the time of the decision + the way of the order to the exchange**

With the way of the order alone, the order arrives earlier than a live one could
and meets prices the live one would miss.

With [`strategy_time="receive"`](#the-strategy-behind-the-exchange) the runner
adds the delay of the data itself, and `order_delay()` is only the rest: the time
of the decision and the way of the order.

Cancels and replaces go the same way and take the same delay. Without it a quote
is pulled in the same instant the market moves.

=== "Python"

    ```python
    data_ns = 50_000_000    # exchange -> strategy, from a tape of yours
    order_ns = 10_000_000   # strategy -> matching engine, from your own orders
    total_ns = data_ns + order_ns

    bt = lrvx.BacktestRunner(
        reg, fee_rate=0.0004, initial_capital=10_000.0,
        latency=lrvx.ConstantLatency(0, total_ns, 0),
    )
    ```

=== "C++"

    ```cpp
    const int64_t dataNs = 50'000'000;
    const int64_t orderNs = 10'000'000;
    const int64_t totalNs = dataNs + orderNs;

    BacktestConfig cfg;
    cfg.latency = std::make_shared<ConstantLatency>(0, totalNs, 0);
    BacktestRunner runner(cfg);
    ```

The numbers are placeholders. Leave `submit_ack_latency_ns`,
`cancel_ack_latency_ns` and `replace_ack_latency_ns` at `0` when the sum already
goes all the way to the matching engine: they are added on top. A run that has
the whole way in `cancel_ack_latency_ns` or `replace_ack_latency_ns` next to a
model counts it twice.

#### Measure the delay of the data

Record a tape on the machine and the network the strategy will run on
([Record and replay market data](tape-record.md)). Each record has the time of
the exchange and the time the host was fed the event, and the difference is the
delay. Use the records the strategy acts on: trades and books can differ.

```python
import numpy as np
import lrvx

CLOCK_MS = 0.0   # what has to be added to the clock of the recording host

reader = lrvx.DataReader("/data/tapes/live")
books, _levels = reader.read_book_updates()
for kind, rows in (("trades", reader.read_trades()), ("books", books)):
    for symbol in np.unique(rows["symbol_id"]):
        one = rows[(rows["symbol_id"] == symbol) & (rows["recv_ts_ns"] > 0)]
        if len(one) == 0:
            print(f"{kind} of symbol {symbol}: no receive time on this tape")
            continue
        sent = one["exchange_ts_ns"].astype(np.int64)
        delay = (one["recv_ts_ns"].astype(np.int64) - sent) / 1e6 + CLOCK_MS
        p50, p99 = np.percentile(delay, [50, 99])
        print(f"{kind} of symbol {symbol}: median {p50:.1f} ms, p99 {p99:.1f} ms, "
              f"least {delay.min():.1f} ms, {len(one)} records")
```

- **The clock.** An error of the host clock goes into the result in full. Run
  `sntp pool.ntp.org` before and after the recording: it prints the offset to
  add to the clock and how far that offset itself can be off. On a Linux host
  with chrony, `chronyc tracking` tells the same. A least delay below
  zero means the clock is wrong by at least that much.
- **The tape.** Recordings made before lrvx wrote the receive time have `0`
  there, and a tape imported from an archive repeats the time of the exchange,
  so its delay is zero ([Receive time](../spec/lrvx.md#receive-time)). The CCXT
  adapter takes the local time when an exchange sends none, and that also looks
  like no delay.

One short example, two minutes of Binance BTC futures on a laptop over Wi-Fi:
the median of the trades was -29 ms. The clock was 84 ms slow, give or take
43 ms. Corrected, the median was 55 ms and the p99 172 ms. Measure your own.

The way of the order comes from your own orders: the time of the exchange on
its answer minus the time you sent the request. Measured on the same host, this
carries the error of the clock with the opposite sign, so in the sum the two
cancel out: leave both uncorrected, or correct both. If all you have is the time
from the request to the answer, use all of it: that is too long rather than too
short. It does not depend on the clock, so correct the delay of the data.

Run the backtest with the median first and with the p99 after that. A result
that holds only with the median depends on how often the delay is longer.

#### What one number leaves out

[`strategy_time="receive"`](#the-strategy-behind-the-exchange) covers the first
and the third of these, and the delay of the data in the second.

- **Exchanges with different delays.** There is one model for the run, and
  `order_delay()` is not told the symbol. For a strategy that reads several
  exchanges take the slowest data and the slowest way of an order. Then it never
  acts on what it could not have seen, but an order that needs only the fast
  exchange is sent too late.
- **Bursts.** Data can be late just when the market moves, which is when many
  strategies trade. A constant does not know that, and neither does a random
  model, since it draws each order on its own. The run with the p99 shows how
  much depends on it.
- **The report of a fill.** `fill_delay()` is not applied: the strategy knows of
  a fill and of its new position at once, live only after the report has
  arrived. An order sent from `on_fill` does get the whole sum.
- **Bar replay.** Any sum from 1 ns up to the length of a bar gives the same
  run: orders one bar later than without a delay, cancels still before the next
  bar. See [Latency on bar replay](#latency-on-bar-replay).

## The strategy behind the exchange

With `strategy_time="receive"` the exchange lives by its own time, and the
strategy is behind it. Each exchange has three delays:

- `feed_delay()`: a trade or a book gets to the strategy that much later;
- `order_delay()`: an order, a cancel or a replace gets to the exchange that much
  after the strategy has sent it;
- `fill_delay()`: the answer, a fill or a refusal, is back that much later.

Use it for a strategy that quotes, that reads one exchange and trades on
another, or that depends on when it learns of a fill.

=== "Python"

    ```python
    MS = 1_000_000

    bt = lrvx.BacktestRunner(
        reg, fee_rate=0.0004, initial_capital=10_000.0,
        strategy_time="receive",
        latency={
            "binance": lrvx.ConstantLatency(52 * MS, 50 * MS, 50 * MS),
            "bybit": lrvx.RecordedLatency(order_ns=50 * MS),
        },
    )
    ```

=== "C++"

    ```cpp
    constexpr int64_t kMs = 1'000'000;

    BacktestConfig cfg;
    cfg.strategyTime = StrategyTime::Receive;
    cfg.latencyByExchange = {
        {"binance", std::make_shared<ConstantLatency>(52 * kMs, 50 * kMs, 50 * kMs)},
        {"bybit", std::make_shared<RecordedLatency>(/*order_ns=*/50 * kMs)},
    };
    BacktestRunner runner(cfg);
    ```

The keys are the exchange names of the symbol registry. One model in place of the
dict (`cfg.latency` in C++) stands for every exchange. The numbers are
placeholders: [Which delay to set](#which-delay-to-set) says how to measure yours.
Correct all of them for the clock: here each delay is used on its own, and the
errors do not cancel out.

With 52, 50 and 50 ms, a quote on an exchange whose price falls at 0 ms:

| At | What happens |
|---|---|
| 0 ms | The price falls |
| 52 ms | The strategy sees it and cancels the quote |
| 80 ms | Somebody trades through the quote: it is filled |
| 102 ms | The cancel gets to the exchange, too late |
| 130 ms | The strategy hears of the fill |

Without the mode and without a model the cancel takes effect at 0 ms and the
quote is never filled. This example does that 20 times, with Binance as the
exchange that is read and Bybit as the one that is traded:

```python
--8<-- "examples/python_receive_time.py"
```

It prints:

```text
falls: 20
exchange: bought 0 times, net +0.00
 receive: bought 12 times, net -12.00
 binance: 40 records, 52 ms late, 0 fills while a cancel was on its way
   bybit: 60 records, 52 ms late, 8 fills while a cancel was on its way
```

### What is late

| Of the moment of the exchange | Of the moment the strategy has got to |
|---|---|
| Matching, stops, the end of a GTD order, the other leg of an OCO | `on_trade`, `on_book_update`, `on_touch`, the book and the prices in `ctx` |
| The account of a venue stack, its funding and liquidation | `on_fill` and `on_order_update`, for refusals by the exchange and a liquidation too |
| `trades()`, `equity_curve()` and the stats of the run | `position()`, the entry price, the open orders and the order statuses |
| | The risk checks before an order, the PnL trackers and the other market-data subscribers |

What the strategy does on its own side is known at once: `SUBMITTED`,
`PENDING_CANCEL`, `REPLACE_SUBMITTED` and a refusal by a check before the order
is sent.

- A request gets to the exchange at its own time, not with the next record, so
  its fill carries that time. The strategy can act on the answer before the next
  record comes.
- At one and the same time the record of the exchange goes first, then the
  request, then the delivery to the strategy.
- A model that draws its delays never lets a later record of an exchange
  overtake an earlier one. Records of different exchanges do overtake each other.
  The reports of one exchange keep their order.
- The times on trades, books and order events stay those of the exchange.
- After the last record, what is on its way to the strategy is still delivered,
  and then `on_stop` is called. A request that would arrive after the last
  delivery is not carried out, and neither is one sent from `on_stop`: a cancel
  from there is answered with `PENDING_CANCEL` and nothing more.
- A request about an order that is already over at the exchange counts towards its
  [rate limit](rate-limits.md) like any other, since the exchange has to
  answer it.

The venue ack latencies (`submit_ack_latency_ns`, `cancel_ack_latency_ns`,
`replace_ack_latency_ns`) are the exchange's own time and come on top. If a number
of yours already holds the way there and back, leave them at `0`, or the network
is counted twice.

A [venue stack](realistic-backtest.md#attach-a-venuestack-to-backtestrunner) is
the exchange, and so are the fills of the runner. Reading them from the strategy
during the run would show what no one has told it yet, so in Python a call of the
stack's executor, account, liquidation engine or fee schedule, and of
`session_fills()`, raises [E_RUN_005](../errors/E_RUN_005.md). C++ does not stop
you: there, do not read them from the strategy.

### Delays from the tape

`RecordedLatency` is for a tape you recorded live
([Record and replay market data](tape-record.md)). Each trade and each book
reaches the strategy at its own time of receipt, so a burst that was late when it
was recorded is late in the backtest too. A report takes as long as the last book
of that exchange did. The way of a request is not on the tape: give it as
`order_ns`.

`clock_offset_ns` is added to the times of receipt. It is what `sntp` printed for
the host that recorded the tape: with a clock that was 84 ms slow, pass
`84_000_000`.

The run fails, rather than take a delay of zero, when

- a record has no time of receipt, or the tape repeats the time of the exchange
  there, as an import from an archive does;
- more than 1% of the records of an exchange were received before they were sent.
  The clock is off: the error names the smallest delay. Once an exchange has 1,000
  records and more than half of them are early, the run stops right there;
- a report is due and the tape has had no book of that exchange yet.

Up to 1% of early records are delivered at the time of the exchange and counted.
Tapes that were recorded on different machines have different clocks. Nothing on
the tape tells them apart, so correct each one on its own.

### What the run measured

`run_tape` and `run_tapes` add `delays` to the stats, one entry for each exchange
(`BacktestRunner::receiveStats()` in C++):

| Key | Meaning |
|---|---|
| `records` | Trades and books of the exchange |
| `typical_delay_ns` | Half of the records took longer |
| `worst_1pct_delay_ns` | One in a hundred took longer |
| `smallest_delay_ns` | Below zero when a record was received before it was sent |
| `early_records` | How many of those there were |
| `fills_during_cancel` | Fills of orders whose cancel was already sent |

### What it does not do

- It is for `run_tape` and `run_tapes` (`run`, `runTape` and `runTapes` in C++).
  Bars, `run_tape_bars_on_ticks`, `run_csv`, `run_ohlcv`, the interactive mode and
  an executor set with `set_executor` are refused.
- A tape does not know how long your requests would have taken during a burst.
  Only orders of your own can tell.

## Latency on bar replay

A bar has no clock inside it. On bar replay (`run_bars` and `run_tape_bars`
in Python, `runBars` and `runTapeBars` in C++) the simulated clock reads a bar's end time from the
moment the bar is walked until the next bar arrives, and an order sent from the
bar callback is submitted at the next bar's open with that next bar's end on
the clock. An order whose total deferral (`order_delay()` plus the drawn submit
ack latency) is `L > 0` is accepted at the first step whose clock has reached
`end(n+1) + L` -- the open of a later bar -- and fills there:

| Deferral `L`, bars of length `T` | Callback on bar `n` fills at |
|---|---|
| `0` (default) | open of bar `n+1` |
| `0 < L <= T` | open of bar `n+2` |
| `T < L <= 2T` | open of bar `n+3` |
| in general | open of bar `n+1+ceil(L/T)`, for contiguous bars |

So any positive submit latency costs at least one whole bar: 5 ms on 5-minute
bars moves the fill five minutes. That is the honest reading of bar data --
a fill inside bar `n+1` would need a price at `start(n+1) + L`, and the bar
reports only its open (earlier than the order's arrival) and a high, low and
close with no times. If a sub-bar delay matters to the strategy, the run needs
tick or book data, where the clock moves with every event: `run_tape`, or, for
a bar strategy, `run_tape_bars_on_ticks`, where an order sent from bar `n`'s
callback with deferral `L` fills at the first trade or book record stamped at
or after `end(n) + L`
([Decide on bars, fill on ticks](backtest.md#decide-on-bars-fill-on-ticks)).

Cancels and replaces follow the same clock, with `order_delay()` plus their own
ack latency as the delay. A cancel sent from a bar callback with a delay up to
one bar arrives at the next bar's first step, before that bar can fill the order:
the fills are those of an instant cancel. A longer one leaves the order live, and
able to fill, for the bars in between.

## Applying feed and fill samples in your backtest loop

A `SimulatedExecutor` that you drive yourself leaves the other two components to
your app. The pattern is:

```python
import lrvx
from lrvx.latency_models import ExponentialLatency

sim = lrvx.SimulatedExecutor()
latency = ExponentialLatency(
    feed_mean_ns=400_000,
    order_mean_ns=900_000,
    fill_mean_ns=400_000,
    seed=7,
)

def on_trade(ts_ns, sym_id, price, qty, is_buy):
    s = latency.sample()
    sim.advance_clock(ts_ns + s.feed_ns)
    sim.on_trade_qty(sym_id, price, qty, is_buy)
```

The pattern is always the same: pull a sample, add the right component to the relevant timestamp, hand the delayed value to the simulator.

## Calibrating from a recording

If you have measured latencies from a live run, hand the arrays to `EmpiricalLatency`:

```python
from lrvx.latency_models import calibrate_from_samples

latency = calibrate_from_samples(
    feed_samples=feed_arr,
    order_samples=order_arr,
    fill_samples=fill_arr,
    seed=11,
)
```

Sampling is uniform with replacement. The resulting distribution shape matches the recording exactly, no smoothing or kernel density estimate. For a smoothed distribution, fit a parametric model and use `GaussianLatency` or `ExponentialLatency` instead.

## When to skip latency entirely

For bar-driven strategies on minute-or-larger timeframes, instant mode is the right default: the next-open rule already keeps a bar callback from trading at a price it reacted to, and a sub-bar latency on bar replay only shifts every fill by a whole bar (see [Latency on bar replay](#latency-on-bar-replay)). Reach for this module when:

- You are market-making and round-trip determines whether you get a fill at all.
- You are testing a latency-arbitrage strategy where round-trip is the whole point.
- A live recording diverges from the instant-mode backtest and you want to localize whether the gap is latency-driven.

## What is wired, what is not

| Component | Applied by | Effect |
|---|---|---|
| `order_delay()` | The engine, from `BacktestConfig::latency` (the runners' `latency` argument) | The order is not marketable until the delay has elapsed; the fill is stamped when it matched. A cancel or a replace takes effect after the delay, and the order can fill until then |
| `feed_delay()` | The runner with [`strategy_time="receive"`](#the-strategy-behind-the-exchange), otherwise your app | Records reach the strategy that much later. In your app, add it to the event timestamp before handing the event to the simulator. With a runner at its default, make it part of `order_delay()`: see [Which delay to set](#which-delay-to-set) |
| `fill_delay()` | The runner with `strategy_time="receive"`, otherwise your app | Fills and the other answers of the exchange reach the strategy that much later. The simulator itself dispatches the fill callback as soon as the order matches |

With `strategy_time="receive"` each exchange can have its own model. Calibration per symbol is not covered.

The venue ack latencies are independent of the models above and wired into the
fill path too. On `BacktestRunner` they are constructor arguments
(`submit_ack_latency_ns`, `submit_ack_jitter_ns`, `cancel_ack_latency_ns`,
`cancel_ack_jitter_ns`, `cancel_ack_seed`, `replace_ack_latency_ns`,
`replace_ack_jitter_ns`); on a `SimulatedExecutor` you drive
yourself they are setters:

| Setter | Effect |
|---|---|
| `set_submit_ack_latency(latency_ns, jitter_ns=0)` | Defers `ACCEPTED` after submit |
| `set_cancel_ack_latency(latency_ns, jitter_ns=0)` | Defers `CANCELED`; the order can still fill in the window |
| `set_replace_ack_latency(latency_ns, jitter_ns=0)` | Defers the replace ack |
| `set_submit_ack_latency_distribution(dist)` | Same, driven by a `LatencyDistribution` |
| `set_cancel_ack_latency_distribution(dist)` | Same |
| `set_replace_ack_latency_distribution(dist)` | Same |
| `apply_latency_profile(name)` | Sets all three from a named venue profile |

`LatencyDistribution` is a separate type from the `*Latency` models above. See [Model cancellation ack latency](cancel-latency-modeling.md).

## See also

- [Backtest with realistic fills](backtest-realistic-fills.md). Slippage and queue position, the companion knobs already wired into `SimulatedExecutor`.
- [Reproducibility bundles](reproducibility-bundles.md). Seed the latency model from the bundle's manifest to make the draws part of the reproducibility contract.
- [Replay-equivalence gate](../explanation/replay-equivalence-gate.md). Pins the instant-mode fills of four order scenarios; it attaches no latency model.

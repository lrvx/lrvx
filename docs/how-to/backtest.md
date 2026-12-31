# Running a Backtest

Replay an SMA crossover strategy against historical data and read the stats out.

## Build / install

=== "Python"

    ```bash
    pip install lrvx
    ```

    Or build from source: `cmake -B build -DLRVX_BUILD_PYTHON=ON -DLRVX_ENABLE_BACKTEST=ON && cmake --build build` and put `build/python` on `PYTHONPATH`.

=== "C++"

    ```bash
    cmake -B build -DLRVX_ENABLE_BACKTEST=ON -DCMAKE_BUILD_TYPE=Release
    cmake --build build -j
    ```

## Strategy

A 10/20 SMA crossover. Buy when fast crosses above slow, sell on the reverse.

=== "Python"

    ```python
    import lrvx
    from collections import deque

    class SmaCrossover(lrvx.Strategy):
        def __init__(self, symbols, fast=10, slow=20, size=1.0):
            super().__init__(symbols)
            self.fast, self.slow, self.size = fast, slow, size
            self.prices = deque(maxlen=slow)
            self.prev_above = False

        # run_csv and run_tape call on_trade; the bar runs below call on_bar.
        def on_trade(self, ctx, trade):
            self.on_price(ctx, trade.price)

        def on_bar(self, ctx, bar):
            self.on_price(ctx, bar.close)

        def on_price(self, ctx, price):
            self.prices.append(price)
            if len(self.prices) < self.slow:
                return
            fast_sma = sum(list(self.prices)[-self.fast:]) / self.fast
            slow_sma = sum(self.prices) / self.slow
            above = fast_sma > slow_sma
            if above and not self.prev_above and ctx.is_flat():
                self.market_buy(self.size)
            elif not above and self.prev_above and ctx.is_long():
                self.market_sell(self.size)
            self.prev_above = above
    ```

=== "C++"

    ```cpp
    #include "lrvx/strategy/strategy.h"
    #include <deque>

    using namespace lrvx;

    class SmaCrossover : public Strategy {
    public:
      SmaCrossover(SymbolId symbol, size_t fast, size_t slow, Quantity size,
                   const SymbolRegistry& registry)
          : Strategy(1, symbol, registry), _fast(fast), _slow(slow), _size(size) {}

      void start() override { _running = true; }
      void stop() override  { _running = false; }

    protected:
      // A tick run calls onSymbolTrade; the bar runs below call onSymbolBar.
      void onSymbolTrade(SymbolContext& /*ctx*/, const TradeEvent& ev) override
      {
        onPrice(ev.trade.price.toDouble());
      }
      void onSymbolBar(SymbolContext& /*ctx*/, const BarEvent& ev) override
      {
        onPrice(ev.bar.close.toDouble());
      }

    private:
      void onPrice(double price)
      {
        if (!_running) return;
        _prices.push_back(price);
        if (_prices.size() > _slow) _prices.pop_front();
        if (_prices.size() < _slow) return;

        double fast_sma = sma(_fast), slow_sma = sma(_slow);
        bool above = fast_sma > slow_sma;
        if (above && !_prev_above && !_long) { emitMarketBuy(symbol(), _size); _long = true; _short = false; }
        else if (!above && _prev_above && !_short) { emitMarketSell(symbol(), _size); _short = true; _long = false; }
        _prev_above = above;
      }

      double sma(size_t n) const {
        double sum = 0; auto it = _prices.end();
        for (size_t i = 0; i < n; ++i) sum += *--it;
        return sum / n;
      }
      size_t _fast, _slow;
      Quantity _size;
      std::deque<double> _prices;
      bool _running{false}, _prev_above{false}, _long{false}, _short{false};
    };
    ```

## Run the backtest

=== "Python"

    ```python
    reg = lrvx.SymbolRegistry()
    btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)

    strat = SmaCrossover([btc])
    bt = lrvx.BacktestRunner(reg, fee_rate=0.0004, initial_capital=10_000)
    bt.set_strategy(strat)

    stats = bt.run_csv("data/btcusdt_1m.csv", "BTCUSDT")
    print(f"Final ${stats['final_capital']:.2f}  return {stats['return_pct']:.2f}%  "
          f"trades {stats['total_trades']}  Sharpe {stats['sharpe_ratio']:.2f}  "
          f"DD {stats['max_drawdown_pct']:.2f}%")
    ```

=== "C++"

    ```cpp
    #include "lrvx/backtest/backtest_runner.h"
    #include "lrvx/replay/abstract_event_reader.h"

    int main() {
      replay::ReaderFilter filter;
      filter.symbols = {1};
      auto reader = replay::createMultiSegmentReader("/data/btcusdt", filter);

      BacktestConfig config{ .initialCapital = 10000.0, .feeRate = 0.0004 };
      BacktestRunner runner(config);

      SymbolRegistry registry;
      SymbolInfo info{ .exchange = "binance", .symbol = "BTCUSDT",
                        .tickSize = Price::fromDouble(0.01) };
      registry.registerSymbol(info);

      SmaCrossover strat(1, 10, 20, Quantity::fromDouble(1.0), registry);
      runner.setStrategy(&strat);

      auto result = runner.run(*reader);
      auto stats = result.computeStats();
      std::cout << "Final " << stats.finalCapital
                << "  return " << stats.returnPct << "%\n";
    }
    ```

## Bars from a tape in one call

A bar strategy over a recorded `.lrvx` tape is one call: `run_tape_bars`
aggregates the tape's trades into time bars while it streams and hands each
closed bar to `on_bar`. The trades never reach Python, so a three-month tape
runs in the memory its bars need.

=== "Python"

    ```python
    bt = lrvx.BacktestRunner(reg, fee_rate=0.0004, initial_capital=10_000,
                             slippage_model="fixed_bps", slippage_bps=1.0)
    bt.set_strategy(SmaCrossover([btc]))   # a new object: the old one still holds the last run's prices
    stats = bt.run_tape_bars("data/tape", interval_seconds=300, symbol="BTCUSDT")
    ```

=== "C++"

    ```cpp
    BacktestRunner runner(config);
    SmaCrossover barStrat(btcId, 10, 20, Quantity::fromDouble(1.0), registry);
    runner.setStrategy(&barStrat);
    auto result = runner.runTapeBars("data/tape", std::chrono::minutes(5), btcId);
    ```

What it does, exactly:

- Bars are wall-clock aligned (a 300 s bar starts on a multiple of five
  minutes, UTC), built by the same time-bar policy as `aggregate_time_bars`: a
  trade later than its bar's bucket is dropped, and the last bar, still open
  when the tape ends, is not delivered. An interval with no trades has no bar.
- The executor is fed the bars, not the ticks, so the fill rules are
  `run_bars`' rules: an order sent from `on_bar` fills at that symbol's next
  bar open, and resting and conditional orders walk open, low, high, close.
  `on_trade` does not fire, and book records in the tape are not used.
- One symbol per run. `symbol` names the registered symbol whose registry id is
  the tape's symbol id; it may be left out only when the tape holds a single
  symbol, and a tape with more than one raises instead of mixing them.
- Each bar carries `bar_type` 0 (time), `bar_type_param` = the interval in
  nanoseconds, and its buy volume, as a live time aggregator would set them.

The result is the result of the explicit route -- `DataReader.read_trades`,
`aggregate_time_bars`, `run_bars` -- for the same interval: same fills, same
`trades()`, same `equity_curve()`. This example runs both and checks it:

```python
--8<-- "examples/python_run_tape_bars.py"
```

Two differences a strategy can see, neither of which reaches a fill: the
explicit route passes no buy volume (`run_bars` takes none), and it carries
each bar's volume through a float, so a bar whose notional exceeds about
9e7 quote units arrives rounded to the nearest representable value where the
one-call route delivers it exact. Use the explicit form when the bars are
reused across many runs -- load or aggregate them once and hand the same arrays
to every run, as in [Sweep parameters over bars](sweep-over-bars.md).

Slippage and latency arguments are covered in
[Realistic backtest fills](backtest-realistic-fills.md) and
[Add latency to a backtest](backtest-with-latency.md). On bars, any positive
submit latency moves a fill to a later bar's open:
[Latency on bar replay](backtest-with-latency.md#latency-on-bar-replay).

## Several runs at once

In Python, a run releases the GIL while the engine works: `run_tape`,
`run_tapes`, `run_tape_bars`, `run_tape_bars_on_ticks`, `run_bars`, `run_csv`
and `run_ohlcv`. Runs on several threads, each with its own runner and
strategy, then go at the same time:

```python
--8<-- "examples/python_runs_on_threads.py"
```

- The callbacks are Python code, and one thread at a time runs Python. Threads
  help when the engine does most of the work: bars made from a tape with many
  trades per bar, or a strategy without a handler for most events. An event
  without a handler does not enter Python.
- A strategy called on every event, such as `on_trade` on every trade or
  `on_bar` in `run_bars`, gains nothing from threads. Use
  [a process pool](sweep-over-bars.md#the-sweep) for it.
- Each run measures what it waits for the GIL. When that is more than it gains,
  it keeps the GIL until it ends, so threads are not slower than the same runs
  one after another. A runner with a venue stack or a latency model keeps the
  GIL throughout.
- The results do not depend on any of this. A call to the runner or its
  strategy from another thread waits for the run's next callback or its end,
  and an order from another thread is refused with
  [`E_RUN_004`](../errors/E_RUN_004.md).
- A second run of the same runner from another thread is such a call too: the
  first run returns only after it. Give every thread its own runner.

## Decide on bars, fill on ticks

A tape holds every print, and a bar hides them: on bar replay a stop that
triggers inside a bar fills at the bar's low, while the tape says it filled a
tick or two past its trigger. `run_tape_bars_on_ticks` keeps both: the
strategy is shown the bars `run_tape_bars` builds, and the simulated executor
is fed the tape's own trades and book records, as `run_tape` feeds it.

=== "Python"

    ```python
    bt.set_strategy(SmaCrossover([btc]))
    stats = bt.run_tape_bars_on_ticks("data/tape", interval_seconds=300, symbol="BTCUSDT")
    ```

=== "C++"

    ```cpp
    SmaCrossover tickStrat(btcId, 10, 20, Quantity::fromDouble(1.0), registry);
    runner.setStrategy(&tickStrat);
    auto result = runner.runTapeBarsOnTicks("data/tape", std::chrono::minutes(5), btcId);
    ```

The three ways to run a strategy over a tape, side by side:

| | `run_tape` | `run_tape_bars` | `run_tape_bars_on_ticks` |
|---|---|---|---|
| The strategy sees | every trade (`on_trade`) and book record | closed time bars (`on_bar`) | closed time bars (`on_bar`) |
| The executor matches against | every trade and book record, a delta applied to the book before it | each bar's open, low, high, close | every trade and book record |
| An order sent from the callback first trades at | the current market (the record just shown) | the next bar's open | the first trade stamped at or after the bar's end |
| A stop triggered inside a bar fills at | the print that crossed it | the bar's low (high for a buy stop) | the print that crossed it |
| Submit latency of L | moves the fill to now + L: the book that stands then, or the first trade from then on when the tape has no book | moves the fill to a later bar's open | moves the fill to the bar's end + L, by the same rule |
| Use it for | strategies that react to prints or the book | fast sweeps of a bar strategy, and parity with bar data | a bar strategy whose fills should be the tape's |

The rules of `run_tape_bars_on_ticks`, exactly:

- Bar n reaches `on_bar` when the first trade stamped at or after its end
  arrives, and before that trade reaches the executor. The bar is over by
  then, and nothing it contains is new to the strategy. The callback runs on
  a clock set to the bar's end, or later when book records stamped past the
  end came first.
- An order sent from that callback is submitted then, through the full submit
  path (rate limits, reduce-only, the sampled latency), and is not matched
  inside the call. With no latency it can first match against that trade: the
  first trade stamped at or after the end of bar n, a trade stamped exactly at
  the end included. With a submit latency L it is due at the bar's end + L and
  comes in with the first record from then on: 5 ms of latency moves a fill by
  milliseconds, not by a bar.
- `modify_order` of an order in the book follows the same rule: with no latency
  the change is in force from the next record on, and until then the order
  stands as it was. An order that waits on its trigger is changed at once.
- Stops, take-profits, trailing stops and limits already working are matched
  by the trades inside the following bars, by `run_tape`'s rules. A
  conditional order never fills better than its trigger.
- The bars are the bars `run_tape_bars` delivers for the same interval, bit
  for bit, and the last bar, still open when the tape ends, is not delivered.
  A trade later than its bar's bucket is left out of the bar and still reaches
  the executor.
- `on_trade` and `on_book_update` do not fire.
- One symbol per run, as for `run_tape_bars`: `symbol` names it, and without
  it a trade or book record of a second symbol raises.
- The result has the same shape as the other runners' (stats, `trades()`,
  `equity_curve()`); the stats also carry `skipped_option_quotes` and
  `skipped_pool_states`, as `run_tape`'s do. The tape is streamed: memory does
  not grow with the number of trades.

A strategy that sends only market orders from `on_bar` gets exactly the fills
`run_tape` gives the same orders sent from `on_trade` of the first trade at or
after each bar's end. Choose `run_tape_bars` when bars are all the data there
is, or to sweep many parameters fast; choose `run_tape_bars_on_ticks` for the
fills of a bar strategy that the tape can actually support.

## Output

The Python run on the sample file of the repository, `docs/examples/data/btcusdt_1m.csv`, prints:

```
Final $4911.48  return -50.89%  trades 81  Sharpe -6.60  DD 50.58%
```

The strategy trades one whole BTC on a 10,000 account, and 4,913 of the 5,089 lost are fees.

### Two stats shapes, one set of key names

Every producer names the risk ratios the same way: `sharpe_ratio` /
`sortino_ratio` / `calmar_ratio` in Python, `sharpeRatio` / `sortinoRatio` /
`calmarRatio` in the C++ `BacktestStats`.

What still differs between producers is the *field set*, not the names:

| Producer | Field set |
|---|---|
| `BacktestRunner.run_csv` / `run_ohlcv` / `run_bars` / `run_tape` / `run_tapes` / `run_tape_bars` / `run_tape_bars_on_ticks` | Headline metrics plus all three risk ratios; the tape runs `run_tape`, `run_tapes` and `run_tape_bars_on_ticks` add `skipped_option_quotes` and `skipped_pool_states` |
| `BacktestResult.stats()` | The full set |
| `GridSearch.run()[i]["stats"]` | Whatever the factory returned (normally the `run_*` shape) |
| `WalkForwardRunner` fold stats | The fold shape: the `run_*` set minus `avg_win` / `avg_loss` |

`BacktestResult.stats()` is the only one carrying the full metric set:
`time_weighted_return`, `avg_win_loss_ratio`, `max_consecutive_wins` /
`max_consecutive_losses`, `avg_trade_duration_ns` /
`median_trade_duration_ns` / `max_trade_duration_ns`, `start_time_ns` and
`end_time_ns`.

## Fees: one rate, or one per side

`fee_rate` charges every fill the same. That is a maker/taker *average*, and it
understates any strategy that mostly posts on a venue where making is cheaper
than taking — sometimes a rebate.

Fills carry `is_maker`, so both sides can be priced separately:

=== "Python"

    ```python
    r = lrvx.BacktestResult(
        initial_capital=10_000.0,
        fee_rate=0.0004,          # still the fallback for either side
        maker_fee_rate=0.0001,    # charged when the fill provided liquidity
        taker_fee_rate=0.0005,    # charged when it took liquidity
    )
    ```

=== "C++"

    ```cpp
    BacktestConfig config{};
    config.feeRate = 0.0004;
    config.makerFeeRate = 0.0001;
    config.takerFeeRate = 0.0005;
    ```

Both default to *unset* (`None` in Python, an empty `std::optional` in C++),
in which case `fee_rate` applies to both sides and results are unchanged. A
rate you set is used as given, sign and all: zero is a real maker rate, and a
negative one is a rebate the venue pays you for posting. Fixed-fee mode
(`use_percentage_fee=False`) ignores the side entirely.

=== "Python"

    ```python
    r = lrvx.BacktestResult(
        initial_capital=10_000.0,
        fee_rate=0.0004,
        maker_fee_rate=-0.00005,  # the venue pays 0.5 bp for posting
        taker_fee_rate=0.0005,
    )
    ```

=== "C++"

    ```cpp
    BacktestConfig config{};
    config.feeRate = 0.0004;
    config.makerFeeRate = -0.00005;
    config.takerFeeRate = 0.0005;
    ```

`is_maker` is also on every fill in `fills_list()` and in the `fills()` numpy
dtype, so a fee model of your own can read it directly. What this does *not*
give you is a venue's 30-day volume tiering — for that see
[Realistic backtest in one call](realistic-backtest.md).

## Pre-aggregated bars (faster replay)

For repeated parameter sweeps over the same data, pre-aggregate bars once and replay them. `run_bars` in Python takes arrays of closed OHLC bars; C++ has dedicated mmap storage.

=== "Python"

    ```python
    import numpy as np
    bt.set_strategy(SmaCrossover([btc]))
    stats = bt.run_bars(
        start_time_ns = ts_start_arr.astype(np.int64),
        end_time_ns   = ts_end_arr.astype(np.int64),
        open  = opens,  high = highs, low = lows, close = closes, volume = vols,
        symbol = "BTCUSDT",
    )
    ```

=== "C++"

    Pre-aggregate offline with the `preagg_bars` tool, then replay via `MmapBarReplaySource`:

    ```cpp
    auto tf = TimeframeId::time(std::chrono::seconds(60));
    MmapBarReplaySource source(
        std::make_unique<MmapBarStorage>("/data/BTCUSDT/bars"), btcId);
    std::vector<BarEvent> bars;
    source.replay([&](const BarEvent& ev) {   // the bars of every timeframe in the folder
      if (ev.barType == tf.type && ev.barTypeParam == tf.param) bars.push_back(ev);
    });

    SmaCrossover barStrat(btcId, 10, 20, Quantity::fromDouble(1.0), registry);
    runner.setStrategy(&barStrat);
    auto result = runner.runBars(bars);
    ```

## See Also

- [Grid Search Optimization](grid-search.md) — parameter optimization
- [Bar Aggregation Pipeline](bar-aggregation.md) — pre-aggregating bars
- [Interactive Mode](interactive-backtest.md) — step-by-step execution
- [Realistic fills](backtest-realistic-fills.md) — slippage and queue position

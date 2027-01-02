# BacktestRunner

`BacktestRunner` replays historical market data through a strategy, simulates order execution, and collects performance statistics. Supports both batch and interactive modes.

```cpp
class BacktestRunner : public ISignalHandler
{
public:
  using EventCallback = std::function<void(const replay::ReplayEvent&, const BacktestState&)>;
  using PauseCallback = std::function<void(const BacktestState&)>;

  explicit BacktestRunner(const BacktestConfig& config = {});

  // Strategy setup
  void setStrategy(IStrategy* strategy);
  void addMarketDataSubscriber(IMarketDataSubscriber* subscriber);
  void addExecutionListener(IOrderExecutionListener* listener);

  // Custom executor / pre-trade gates
  void setExecutor(IOrderExecutor* executor) noexcept;
  IOrderExecutor* customExecutor() const noexcept;
  void setVenueStack(VenueStack* stack, bool trackAccount = true);
  void setSimulatedExecutor(SimulatedExecutor* executor, SimulatedClock* clock);
  void setRiskManager(IRiskManager* rm) noexcept;
  void setOrderValidator(IOrderValidator* ov) noexcept;
  void setKillSwitch(IKillSwitch* ks) noexcept;
  void setPnLTracker(IPnLTracker* tracker) noexcept;

  // Non-interactive mode
  BacktestResult run(replay::IMultiSegmentReader& reader);
  BacktestResult runBars(const std::vector<BarEvent>& bars);
  BacktestResult runTape(const std::filesystem::path& data_dir);
  BacktestResult runTapes(const std::vector<std::filesystem::path>& data_dirs);
  BacktestResult runTapeBars(const std::filesystem::path& data_dir,
                             std::chrono::nanoseconds interval,
                             std::optional<SymbolId> symbol = std::nullopt);
  BacktestResult runTapeBarsOnTicks(const std::filesystem::path& data_dir,
                                    std::chrono::nanoseconds interval,
                                    std::optional<SymbolId> symbol = std::nullopt);

  // Interactive mode
  void start(replay::IMultiSegmentReader& reader);
  void resume();
  void step();
  void stepUntil(BacktestMode mode);
  void pause();
  void stop();

  // Breakpoints
  void addBreakpoint(Breakpoint bp);
  void clearBreakpoints();
  void setBreakOnSignal(bool enable);

  // State inspection
  BacktestState state() const;
  bool isPaused() const;
  bool isFinished() const;

  // Callbacks (interactive mode)
  void setEventCallback(EventCallback cb);
  void setPauseCallback(PauseCallback cb);

  // Results
  BacktestResult result() const;
  BacktestResult extractResult();  // Move results out (clears internal state)
  std::vector<ReceiveStats> receiveStats() const;  // Delays by exchange, see below
  void noteLastPrice(SymbolId symbol, Price price);  // Price that values an open position

  // ISignalHandler
  void onSignal(const Signal& signal) override;

  // Access internals
  SimulatedExecutor& executor() noexcept;
  IClock& clock() noexcept;
  const BacktestConfig& config() const noexcept;
};
```

## Entry Points

| Method | Input | Notes |
|--------|-------|-------|
| `run(reader)` | An `IMultiSegmentReader` | The general path |
| `runBars(bars)` | A `std::vector<BarEvent>` | Each bar updates the `SimulatedExecutor` — open first, then low, high and close, so resting orders and SL/TP match against the intrabar extremes — and is then dispatched to `Strategy::onBar` and any registered subscriber. Neighbouring bars of different symbols with one `endTime` are one moment: all of them update the executor before the first is dispatched. An order the callback emits is held for the next bar's open (see below). Bars must be in non-decreasing `endTime` order |
| `runTape(dir)` | One `.lrvx` directory | Opens the tape via `replay::createMultiSegmentReader`. Throws if `dir` is not a `.lrvx` directory or holds no segment it can read |
| `runTapeBars(dir, interval, symbol)` | One `.lrvx` directory, replayed as time bars | The tape's trades are aggregated into wall-clock-aligned bars of `interval` while it streams (`TimeBarPolicy`, the policy `aggregate_time_bars` uses: late trades dropped, the last still-open bar not delivered), and each closed bar goes through the same step as `runBars` -- so the next-open rule below applies. Each `BarEvent` carries `BarType::Time`, `barTypeParam` = interval in ns, buy volume and trade count; bar times are Unix nanoseconds, as `runBars` takes them. One symbol per run: with `symbol` only its trades are read, and a tape with none throws `std::invalid_argument`; without it a second symbol's trade stops the run with `std::invalid_argument`. A non-positive interval throws `std::invalid_argument`. Book records are not used |
| `runTapeBarsOnTicks(dir, interval, symbol)` | One `.lrvx` directory: bars for the strategy, records for the executor | The executor is fed every trade and book record in time order, as `runTape` feeds it, with the latency, queue and slippage settings of tick replay. The bars `runTapeBars` builds for the same interval (the same bars, bit for bit) go to `Strategy::onBar` and the subscribers; `onTrade` and `onBookUpdate` are not called. Bar n is delivered when the first trade stamped at or after its end arrives, before that trade reaches the executor, on a clock set to the bar's end. An order sent from that callback is submitted then and never matched inside the call (`SimulatedExecutor::NextEventScope`): it first meets that trade. With a submit deferral L it is due at the bar's end + L and meets the book that stands then, or on a tape without books the first trade from then on (see [When an order arrives](../../../explanation/replay.md#when-an-order-arrives)). Working stops and limits fill on the trades inside the next bars, a conditional never better than its trigger. One symbol per run as for `runTapeBars`, except that a book record of a second symbol stops the run too. Option-quote and pool-state records are counted as in `runTape` |
| `runTapes(dirs)` | N `.lrvx` directories, merged on read | Symbols are rekeyed into the engine registry via `(metadata.exchange, name)`, so strategies that pre-resolved venue-tagged symbols see the merger's ids. Throws if any input is not `.lrvx`, or if two inputs declare overlapping book streams for the same symbol (`OverlappingBookStreamError`). `runTapes({t})` equals `runTape(t)` modulo the rekey |

## Book deltas and outages in tick replay

A delta record holds only the levels that changed. The runner keeps the book of every symbol and gives
the simulator the whole book after each delta, so orders match against all of it. A delta before the
symbol's first snapshot has no book to belong to and does not reach the simulator. A top-of-book record
moves the touch of the simulator and is not a part of the book that deltas change. The strategy and the
subscribers get each record as it was recorded.

A record the venue would not have sent during an outage (see
[Simulate venue downtime](../../../how-to/venue-downtime.md)) reaches neither the simulator nor the
strategy and the subscribers. The event callback and the event counters see every record, and so does
the book the runner keeps.

## The strategy behind the exchange

With `BacktestConfig::strategyTime` at `StrategyTime::Receive` the strategy and the subscribers get a
record when it arrives, a request gets to the simulator when it arrives there, and its answer comes
back later still. The delays come from `BacktestConfig::latency`, one model for every exchange, or
from `BacktestConfig::latencyByExchange`, a model by the exchange name of the symbol registry. What is
late and what is not:
[The strategy behind the exchange](../../../how-to/backtest-with-latency.md#the-strategy-behind-the-exchange).

It is for `run`, `runTape` and `runTapes`. The bar runs, `runTapeBarsOnTicks`, `start` and a run with
`setExecutor` throw `std::invalid_argument`, and so does a run on an exchange that has no model, before
its first record. With models that are `ConstantLatency(0, 0, 0)` a run is the one without the mode, bit
for bit.

`receiveStats()` has one `ReceiveStats` for each exchange of the last run: `records`, `typicalDelayNs`,
`worst1PctDelayNs`, `smallestDelayNs`, `earlyRecords` and `fillsDuringCancel`. Without the mode it is
empty.

`executor()`, the account of a venue stack and the event callback are at the moment of the exchange. Do
not read them from the strategy: they know of fills it has not heard of.

## Records tick replay does not deliver

`run`, `runTape` and `runTapes` deliver trades and book records (snapshot, delta, top of book) to
the simulator, the strategy and every subscriber; `runTapeBarsOnTicks` delivers them to the
simulator only. A tape can also carry option-quote records
(`EventType::OptionQuote`) and DEX pool-state records (`EventType::PoolState`). Nothing in the
runner consumes either: there is no strategy or subscriber callback for them and the
`SimulatedExecutor` does not match against them. They are read, advance the clock and count in
`eventCount`, and are otherwise skipped -- counted per kind in `state().optionQuoteCount` and
`state().poolStateCount`, with one warning logged on the first. The Python `run_tape` /
`run_tapes` / `run_tape_bars_on_ticks` stats report the same counts as `skipped_option_quotes` and
`skipped_pool_states`. To use the records, read the tape's option quotes directly
(`DataReader.read_option_quotes_from`) or drive pool state through `PoolStateReplay`.

## Bar callbacks fill at the next open

The strategy is shown a bar the simulator has already walked, so open, high, low and close are all
in the market state when its callback runs. An order emitted from there is held and released at the
**next bar's open** for that symbol — the first price that exists after the strategy could have
decided to send it. It is not matched against the bar it was shown, and not against the next bar's
extremes either.

- An order emitted on the last bar never fills: there is no next open. It is still held when the run
  ends, visible as `executor().heldOrderCount()`.
- Deferring does not drop, split or resize the order, and a cancel in the same callback pulls it
  before it is ever submitted.
- An order in the book that the callback changes to another price or a larger quantity waits for the same
  open, and from there does what a new order does. The change itself is in force at once.
- An order emitted for a *different* symbol waits for that symbol's next bar, not for the next bar
  of any symbol. The bar of that symbol with the same `endTime` is over too, in whatever order the two
  were passed.
- With bars of several lengths the next bar can have opened before the order was sent. The order goes
  out at the close of such a bar: a strategy that saw the 10:01 bar of one symbol does not trade at the
  10:00 open of a five-minute bar of another.
- This applies to the built-in simulator. A custom executor installed with `setExecutor` receives
  signals directly and owns its own matching, so it is on its own here.

Tick and book replay (`run`, `runTape`, `runTapes`) is not affected: there the next event is the
next price, and the strategy callback runs after the event has been matched. `runTapeBars` is bar
replay and follows the rule above. `runTapeBarsOnTicks` follows neither: its orders from `onBar`
are not held for a bar but deferred to the next record of the tape, the first trade at or after the
bar's end (see the table above), and so are its changes of orders in the book.

On bar replay the clock reads each bar's end time. A held order released at the next open with a
positive submit deferral (`BacktestConfig::latency` order delay plus the submit ack latency) is
therefore accepted at a later bar's open, never inside the bar it was released in: see
[Latency on bar replay](../../../how-to/backtest-with-latency.md#latency-on-bar-replay).

## Reruns

Every entry point — `run`, `runBars`, `runTape`, `runTapes`, `runTapeBars`, `runTapeBarsOnTicks` and interactive `start` — clears the
previous run first: the executor's fills, live, held and conditional orders, market state and
ladder, the built-in position tracker, the clock, the event counters, and what the strategy has seen
of the market: the book, touch, last trade and entry price in `ctx`, and its closed bars. A second run
therefore reports that run, not the sum of every run so far, and repeats bit for bit, except that the
strategy goes on numbering its orders.

What is **not** cleared: configuration of any kind (slippage, queue model, latencies, rate limits,
gates, listeners, subscribers, breakpoints) and anything owned outside the runner — a `VenueStack`'s
account, fee schedule, funding state and liquidation engine, and any book pushed by hand into the
executor before the run. A run that [keeps the account of a stack](#venue-stack) does put its balance,
positions and insurance fund back to what they were before the last run. Push the book again if the run
depends on it. A latency model with random delays
goes on with its random sequence: call `reset(seed)` on it to repeat a run. Fields and indicators of
your own strategy class are yours to reset, in `start()` for example.

## Pre-Trade Gates

All four hooks are optional; an unset hook is a no-op. The runner holds raw pointers and does not
delete them.

Gates fire on entry-type signals (`Market`, `Limit`, `Stop*`, `TakeProfit*`, `TrailingStop`) and on
the order they produce. `Cancel` and `CancelAll` pass through ungated — they reduce, not add,
exposure. Reduce-only orders also bypass: when caps tighten you do not want to be stuck in a position.

A `Modify` can make a resting order larger or move it through the market. It passes ungated only when it
surely does not add risk: the price the order works at stays and the new quantity is not above what is
left to work, or the order is reduce-only. Any other one is put to the gates as the order it would
become: id, symbol, side and type of the order, the new quantity, and the new price where the order works
(the trigger of a stop-market, take-profit-market or trailing order, the limit of everything else). A
gate recognises it by an order id it was asked about before. A refused `Modify` leaves the order as it
is, and its `SignalDrop` names the symbol and side of the order. A `Modify` of an id that is not at work
goes to the executor, which answers it.

The strategy is told of a refusal by an order event: `REJECTED` for a new order, `REPLACE_REJECTED` for a
`Modify`. Its `rejectReason` is the token of the gate (`kill_switch`, `order_validator: <what the validator
said>`, `risk_manager`) or `unsupported_by_executor`. The event comes after the callback that sent the order has
returned, at the time of the market event in progress; execution listeners hear it too, and no position, fill or PnL
changes. An order refused in answer to such an event is told with the next market event, or at the end of the run.

What is left to work is the simulator's own count. With a custom executor it is the whole quantity the
order was last given, because the runner hears of none of its fills.

`setExecutor` replaces the built-in `SimulatedExecutor` for signal routing (submit, cancel, replace,
OCO, cancelAll). The simulator is left intact to match live data into `BacktestResult`; the custom
executor must report fills through its own execution-listener path. Pass `nullptr` to revert. The
caller retains ownership.

A signal that needs a call the executor leaves out (its `implements()` says so) is not sent. It reaches
the handler of `setSignalDropHandler` with the token `unsupported_by_executor`; see
[Calls an executor leaves out](../execution/abstract_executor.md#calls-an-executor-leaves-out).

## Venue stack

`setVenueStack(&stack)` runs the backtest on the executor, clock and fees of a `VenueStack` and keeps the
stack's account: the run starts with the account's equity, books every fill and fee there, pays funding
from the stack's `FundingSchedule` and liquidates the account when it goes under water. `BacktestStats`
holds `totalFunding`, `coveredLoss` and `liquidations`, `BacktestResult::fundingPayments()` the payments.
See [Liquidation in a replay](../../../how-to/realistic-backtest.md#liquidation-in-a-replay) for the rules.

- `trackAccount = false` uses the fills and fees alone. `setSimulatedExecutor(executor, clock)` does the
  same for an executor without a stack.
- `nullptr` goes back to the built-in executor. The stack must outlive the runner, or be taken off first.
- At the start of a run `std::invalid_argument` is thrown for an account on isolated margin or with a
  position opened by hand. During a run `std::runtime_error` is thrown when somebody else changes the
  balance or the positions, or when auto-deleveraging closes a position of the run.

## Two Modes

### Non-Interactive Mode

Synchronous execution from start to end:

```cpp
BacktestRunner runner(config);
runner.setStrategy(&strategy);

// Blocks until complete
BacktestResult result = runner.run(*reader);
```

### Interactive Mode

Async execution with pause/step control. See [Interactive Backtest Mode](../../../how-to/interactive-backtest.md) for full documentation.

```cpp
BacktestRunner runner(config);
runner.setStrategy(&strategy);

// Start in background (begins paused)
std::thread t([&]() { runner.start(*reader); });

// Control execution
runner.step();    // One event
runner.resume();  // Run until breakpoint/end
runner.pause();   // Pause execution

t.join();
```

## Strategy Setup

```cpp
void setStrategy(IStrategy* strategy);
void addMarketDataSubscriber(IMarketDataSubscriber* subscriber);
void setSymbolRegistry(const SymbolRegistry* registry);
const SymbolRegistry* symbolRegistry() const noexcept;
```

`setStrategy` connects the strategy to receive market events. Use `addMarketDataSubscriber` to add additional subscribers (e.g., bar aggregators, analytics).

The simulator reads each symbol's tick and rejects an order priced off a known tick the way a venue rejects it (see [SimulatedExecutor](./simulated_executor.md#order-prices-and-the-tick)). By default a C++ `BacktestRunner` takes the ticks from the strategy: an `lrvx::Strategy` keeps a copy of each symbol's registry entry from its constructor (`symbolInfos()`), so the same strategy and data are checked the same way in C++ as in the Python `BacktestRunner`, which passes the registry it is constructed with. The copy means the registry does not have to outlive the strategy. It is not frozen: a tick or lot a connector applies to the strategy's registry afterwards (`applyVenueTick` / `applyVenueLot`) is the one the runner's executor checks the next order against, whether it was applied before or after `setStrategy`.

`setSymbolRegistry` overrides that source, whether it is called before or after `setStrategy`; `nullptr` goes back to the strategy's symbols, and `symbolRegistry()` returns the one in use. A strategy that implements `IStrategy` directly, without deriving from `lrvx::Strategy`, carries no symbol entries: its orders are checked only when a registry is passed here. A venue stack attached with `setSimulatedExecutor` reads the same source. `WalkForwardRunner` builds a runner per fold and gets the same default from the strategy each fold's factory returns.

## Data Flow

```mermaid
flowchart TB
    RE[ReplayEvent] --> BR[BacktestRunner]

    BR --> SE1[SimulatedExecutor.onTrade/onBookUpdate]
    BR --> ST[Strategy.onTrade/onBookUpdate]

    ST --> Emit[emitMarketBuy / emitMarketSell]
    Emit --> Signal[BacktestRunner.onSignal]
    Signal --> Submit[SimulatedExecutor.submitOrder]
    Submit --> Hold[held to the next bar open, bar runs only]
    Hold --> Fill[Fill]
    Submit --> Fill
    Fill --> Result[BacktestResult]
```

## Usage

```cpp
// 1. Config
BacktestConfig config;
config.initialCapital = 10000.0;
config.feeRate = 0.0004;

// Optional: realistic fill simulation.
config.defaultSlippage = {SlippageModel::FIXED_BPS, 0, Price{}, 1.0, 0.0};
config.queueModel = QueueModel::TOB;
config.riskFreeRate = 0.0;
config.metricsAnnualizationFactor = 252.0;

BacktestRunner runner(config);

// 2. Strategy
MyStrategy strategy(/*params*/);
runner.setStrategy(&strategy);

// 3. Execution listeners (optional)
runner.addExecutionListener(&positionTracker);

// 4. Data
replay::ReaderFilter filter;
filter.symbols = {1};
auto reader = replay::createMultiSegmentReader("./data", filter);

// 5. Run
BacktestResult result = runner.run(*reader);
auto stats = result.computeStats();

std::cout << "Return: " << stats.returnPct << "%\n";
std::cout << "Sharpe: " << stats.sharpeRatio << "\n";
```

## Notes

- Virtual clock advances based on event timestamps from reader.
- Strategy receives events in the same order as in real-time.
- Signals are converted to orders and submitted to `SimulatedExecutor`.
- The runner calls `executor.applyConfig(config)` at construction, so slippage, per-symbol overrides, and queue simulation are ready before any events are processed.
- Trade events from the replay stream pass their quantities to the executor via `onTrade(symbol, price, qty, isBuy)`, which is required for queue-simulated fills.
- All fills are recorded in `BacktestResult`.
- Each run starts from a clean executor and position tracker; see [Reruns](#reruns).

## See Also

- [How replay works](../../../explanation/replay.md) — One event from the tape to the strategy, and the reasons for the order of the steps
- [Interactive Backtest Mode](../../../how-to/interactive-backtest.md) — Pause, step, breakpoints
- [SimulatedExecutor](./simulated_executor.md) — Order execution simulation
- [BacktestResult](./backtest_result.md) — Performance statistics
- [Slippage](./slippage.md)
- [Queue simulation](./queue_simulation.md)

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/bar.h"
#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/funding_schedule.h"
#include "lrvx/backtest/liquidation_engine.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/backtest/venue_stack.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/killswitch/abstract_killswitch.h"
#include "lrvx/metrics/abstract_pnl_tracker.h"
#include "lrvx/position/multi_mode_position_tracker.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/delta_book.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/strategy/abstract_signal_handler.h"
#include "lrvx/strategy/refused_order.h"
#include "lrvx/strategy/strategy.h"
#include "lrvx/validation/abstract_order_validator.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lrvx
{

class StrategyLink;

/// Execution mode for interactive backtest
enum class BacktestMode
{
  Run,       ///< Run continuously until end or breakpoint
  Step,      ///< Execute one event then pause
  StepTrade  ///< Execute until next trade
};

/// Breakpoint condition
struct Breakpoint
{
  enum class Type
  {
    Time,        ///< Break at specific timestamp
    EventCount,  ///< Break after N events
    TradeCount,  ///< Break after N trades
    Signal,      ///< Break when strategy emits signal
    Custom       ///< Custom predicate
  };

  Type type{Type::EventCount};
  UnixNanos timestampNs{0};
  uint64_t count{0};
  std::function<bool(const replay::ReplayEvent&)> predicate;

  static Breakpoint atTime(UnixNanos ts) { return {.type = Type::Time, .timestampNs = ts}; }
  static Breakpoint afterEvents(uint64_t n) { return {.type = Type::EventCount, .count = n}; }
  static Breakpoint afterTrades(uint64_t n) { return {.type = Type::TradeCount, .count = n}; }
  static Breakpoint onSignal() { return {.type = Type::Signal}; }
  static Breakpoint when(std::function<bool(const replay::ReplayEvent&)> pred)
  {
    return {.type = Type::Custom, .predicate = std::move(pred)};
  }
};

/// Current state snapshot for inspection
struct BacktestState
{
  UnixNanos currentTimeNs{0};
  uint64_t eventCount{0};
  uint64_t tradeCount{0};
  uint64_t bookUpdateCount{0};
  uint64_t signalCount{0};
  // Option-quote and pool-state records read off the tape. No strategy
  // callback, market-data subscriber or the simulated executor consumes
  // either kind, so the runner delivers them to nobody: these counts are how
  // a run says how much of the tape it did not act on. Both are part of
  // eventCount.
  uint64_t optionQuoteCount{0};
  uint64_t poolStateCount{0};
  bool isRunning{false};
  bool isPaused{false};
  bool isFinished{false};

  std::optional<replay::EventType> lastEventType;
};

/// What the delays of one exchange came to in a run with
/// BacktestConfig::strategyTime Receive.
struct ReceiveStats
{
  std::string exchange;
  uint64_t records{0};
  /// Half of the records took longer, and one in a hundred.
  int64_t typicalDelayNs{0};
  int64_t worst1PctDelayNs{0};
  /// Below zero when a record says it was received before it was sent.
  int64_t smallestDelayNs{0};
  /// These were delivered at their exchange time.
  uint64_t earlyRecords{0};
  /// Of orders that the strategy had sent a cancel of.
  uint64_t fillsDuringCancel{0};
};

/// Backtest runner with optional interactive mode (pause/step/breakpoints)
class BacktestRunner : public ISignalHandler
{
 public:
  using EventCallback = std::function<void(const replay::ReplayEvent&, const BacktestState&)>;
  using PauseCallback = std::function<void(const BacktestState&)>;

  explicit BacktestRunner(const BacktestConfig& config = {});
  ~BacktestRunner();

  // Strategy setup
  void setStrategy(IStrategy* strategy);
  void addMarketDataSubscriber(IMarketDataSubscriber* subscriber);
  void addExecutionListener(IOrderExecutionListener* listener);

  /// Replace the built-in SimulatedExecutor with a binding-supplied
  /// IOrderExecutor. When set, all signals (submit / cancel / replace /
  /// OCO / cancelAll) are routed to the custom executor instead of the
  /// built-in simulator. The simulator is left intact for matching live
  /// data into BacktestResult; the custom executor is responsible for
  /// reporting fills via its own ExecutionListener path. Pass nullptr
  /// to revert to the simulated executor.
  /// Caller retains ownership; the runner does not delete the executor.
  void setExecutor(IOrderExecutor* executor) noexcept { _customExecutor = executor; }
  IOrderExecutor* customExecutor() const noexcept { return _customExecutor; }

  /// Run on a venue stack: its executor and fees as setSimulatedExecutor()
  /// takes them and, with `trackAccount`, its account, funding schedule and
  /// liquidation engine.
  ///
  /// The run then keeps the account by itself. The balance follows every fill
  /// with its fee and PnL, funding is paid at each settlement, and a position
  /// under its maintenance margin is closed inside the run: all open orders
  /// are canceled and a market order goes out at the mark, which is the last
  /// trade price or a price on the path of a bar. The strategy hears of both,
  /// and its result carries totalFunding, liquidations and coveredLoss. A
  /// stack without an engine or a schedule runs without liquidation or
  /// without funding.
  ///
  /// The run starts with the equity of the account, BacktestConfig's
  /// initialCapital is not used. A second run starts from the same equity and
  /// insurance fund again, unless the caller set them in between.
  ///
  /// The account must be on cross margin and hold no position of the caller
  /// when a run starts (std::invalid_argument), and nobody else may write to
  /// it during the run (std::runtime_error). With `trackAccount` false the run
  /// uses the executor and the fees alone, and the caller drives the rest.
  ///
  /// Caller retains ownership of the stack. nullptr reverts to the built-in
  /// executor.
  void setVenueStack(VenueStack* stack, bool trackAccount = true);
  /// The equity the next run starts with, empty unless a stack's account is
  /// tracked. Throws std::invalid_argument for an account no run can keep: on
  /// isolated margin, or with a position opened by hand.
  std::optional<Volume> trackedEquity() const;

  /// Drive the run against an externally owned SimulatedExecutor —
  /// typically VenueStack::executor().
  ///
  /// This differs from setExecutor() in both directions: the runner
  /// FEEDS this executor market data (bars, trades, book updates) and
  /// HARVESTS its fills into BacktestResult, so a venue stack does not
  /// have to be driven by hand. Order events are routed through the same
  /// position tracker, PnL tracker and listener chain as the built-in
  /// executor.
  ///
  /// `clock` must be the clock the executor was constructed with
  /// (VenueStack::clock()). The runner advances it in lockstep with its
  /// own, otherwise ack latency and queue timing would never progress.
  ///
  /// What this DOES bring in from the stack:
  ///   - The execution mechanics its executor was wired with — queue model
  ///     and depth, iceberg refresh latency, venue availability (downtime)
  ///     and the rate-limit policy. BacktestConfig is not applied to the
  ///     executor, so those settings are not overwritten.
  ///   - Fees. result() and extractResult() hand the executor's
  ///     FeeSchedule to BacktestResult, which bills each fill at the tier
  ///     the account's 30-day notional resolves to, maker or taker by
  ///     Fill::isMaker. A ladder with no tiers falls back to BacktestConfig's
  ///     flat rates, and BacktestConfig::usePercentageFee = false replaces
  ///     both with fixedFeePerTrade.
  ///
  /// What it does NOT bring in: the account, funding and liquidation. Give the
  /// whole stack to setVenueStack() for those; a call here takes them off again.
  ///
  /// Caller retains ownership. Pass (nullptr, nullptr) to revert to the
  /// built-in executor.
  ///
  /// The executor keeps the symbol registry of this runner. If it is going to
  /// outlive the runner or that registry, call releaseSimulatedExecutor()
  /// first.
  void setSimulatedExecutor(SimulatedExecutor* executor, SimulatedClock* clock);
  /// Reverts to the built-in executor and takes the callback and the symbol
  /// registry of this runner back from the one it was given, which must still
  /// exist. An executor that another runner has been given since is left as
  /// it is.
  void releaseSimulatedExecutor();
  SimulatedExecutor* simulatedExecutorOverride() const noexcept { return _venueExecutor; }

  /// Where the simulated executor reads each symbol's tick; it refuses
  /// orders priced off a known tick (SimulatedExecutor::setSymbolRegistry).
  /// A venue stack attached with setSimulatedExecutor gets the same source.
  ///
  /// Without this call the runner uses the symbols the strategy was built
  /// with: an lrvx::Strategy keeps a copy of each symbol's registry entry, so
  /// its declared ticks are checked by default, as in Python. A
  /// registry passed here takes precedence over the strategy's; nullptr goes
  /// back to the strategy's. A strategy that is an IStrategy but not an
  /// lrvx::Strategy carries no symbol entries, and its orders are checked
  /// only against a registry passed here. Caller retains ownership.
  void setSymbolRegistry(const SymbolRegistry* registry);
  /// The registry the executor reads ticks from: the one passed to
  /// setSymbolRegistry, else the strategy's symbols, else nullptr.
  const SymbolRegistry* symbolRegistry() const noexcept
  {
    return _registry != nullptr ? _registry : _strategySymbols.get();
  }

  /// Pre-trade gate parity with the live `Runner`. All four hooks are
  /// optional; an unset hook is a no-op (let the order through).
  ///
  /// Gates fire on entry-type signals (Market / Limit / Stop* / TP* /
  /// TrailingStop) and on the order they produce. Cancel / CancelAll
  /// pass through without gating — they reduce, not add, exposure.
  /// Reduce-only orders also bypass: when caps tighten you do not want
  /// to be stuck in a position.
  ///
  /// A Modify can add risk, so it passes without gating only when it
  /// surely does not: the price the order works at stays and the new
  /// quantity is not above what is left to work, or the order is
  /// reduce-only. Any other Modify is put to the gates as the order it
  /// would become: id, symbol, side and type of the order, the new
  /// quantity, and the new price where the order works (the trigger of
  /// a stop-market, take-profit-market or trailing order, the limit of
  /// everything else). A gate recognises one by an order id it was
  /// asked about before. A refused Modify leaves the order as it is.
  ///
  /// What is left is the simulator's own count. A custom executor
  /// (setExecutor) reports no fill to the runner, so there it is the
  /// whole quantity the order was last given. A Modify of an id that is
  /// not at work goes to the executor, which answers it; the gates are
  /// not asked. The live runners share the rule
  /// (modifyPassesPreTradeGatesUnasked).
  ///
  /// Caller retains ownership of every hook; the runner holds raw
  /// pointers and does not delete them.
  void setRiskManager(IRiskManager* rm) noexcept { _riskManager = rm; }
  void setOrderValidator(IOrderValidator* ov) noexcept { _orderValidator = ov; }
  void setKillSwitch(IKillSwitch* ks) noexcept { _killSwitch = ks; }
  void setPnLTracker(IPnLTracker* tracker) noexcept { _pnlTracker = tracker; }

  /// A signal a pre-trade gate dropped, or the custom executor has no call
  /// for (IOrderExecutor::implements). `gate` reads "kill switch", "order
  /// validator", "risk manager" or "executor"; `token` is the same with an
  /// underscore, "unsupported_by_executor" for the last; `detail` is the
  /// reason the order validator gave or the call that is missing, empty
  /// otherwise. A Modify a gate dropped carries the symbol and side of the
  /// order it names.
  struct SignalDrop
  {
    const Signal& signal;
    std::string_view gate;
    std::string_view token;
    std::string_view detail;
  };
  using SignalDropHandler = std::function<void(const SignalDrop&)>;

  /// Called once for every signal that is dropped, on the thread that emitted
  /// it, before onSignal returns. An OCO whose either leg is refused is one
  /// drop. The strategy and the execution listeners are told as well, with
  /// REJECTED, or REPLACE_REJECTED for a Modify of an order on record, once the
  /// callback the signal came from has returned.
  void setSignalDropHandler(SignalDropHandler handler) { _onSignalDrop = std::move(handler); }

  /// Tells the strategy of the orders refused so far. A run does it after every
  /// event; for a caller that hands the events to the strategy itself.
  void tellRefused();

  // ========== Non-interactive mode ==========

  /// Run backtest synchronously from start to end
  BacktestResult run(replay::IMultiSegmentReader& reader);

  /// Every run entry point starts from a clean state: the executor's fills,
  /// live orders and market state, the built-in position tracker, the clock,
  /// the event counters and what an lrvx::Strategy has seen of the market
  /// (Strategy::resetMarketState) are cleared before the first event. A second
  /// run therefore reports that run. What is NOT cleared is configuration --
  /// slippage, queue model, latencies, rate limits, gates, listeners -- and
  /// anything owned outside the runner: a VenueStack's fee schedule, and any
  /// book the caller pushed by hand before the run. The account of a stack
  /// given to setVenueStack() goes back to where the last run started.
  ///
  /// Replay a sequence of pre-built BarEvents through the strategy.
  /// Each bar updates the SimulatedExecutor (so resting orders / SL/TP get
  /// matched against bar.high / bar.low / bar.close) and is dispatched to
  /// Strategy::onBar and any registered IMarketDataSubscriber.
  /// Bars must be in non-decreasing endTime order.
  ///
  /// Neighbouring bars of different symbols with the same endTime are one
  /// moment: the executor walks all of them before the strategy sees the
  /// first, so an order sent from onBar never trades inside a bar that ended
  /// at the same time. It goes out at the open of the next bar of its symbol,
  /// or at the close when that bar had opened before the order was sent (bars
  /// of several lengths).
  BacktestResult runBars(const std::vector<BarEvent>& bars);

  /// Run the backtest off a `.lrvx` tape directory. Opens the tape
  /// via `replay::createMultiSegmentReader` and dispatches every event
  /// through `processEvent`. A book delta is delivered as it was recorded,
  /// while the executor matches against the whole book it leaves; deltas
  /// before the symbol's first snapshot do not reach the executor. Records
  /// the venue would not have sent during an outage are not delivered
  /// (setVenueAvailability). With BacktestConfig::strategyTime Receive the
  /// strategy and the subscribers get a record when it arrives, and the tape
  /// ends for them when the last one has; throws std::invalid_argument for a
  /// record that does not say when it was received when its latency model is a
  /// RecordedLatency, and for a tape whose times of receipt cannot be right.
  /// Use this to drive the strategy off a
  /// recorded session (the canonical path: `lrvx tape record` → write
  /// `.lrvx` → `bt.run_tape(path)`). Throws if `data_dir` is not a
  /// `.lrvx` directory or contains no segments.
  BacktestResult runTape(const std::filesystem::path& data_dir);

  /// Run the backtest off N `.lrvx` tapes merged on read. Symbols
  /// are rekeyed into the engine's symbol registry via
  /// `(metadata.exchange, name)` — strategies that pre-resolved
  /// venue-tagged symbols see the same ids the merger uses. Throws
  /// if any input is not a `.lrvx` directory, or if two inputs
  /// declare overlapping book streams for the same symbol
  /// (`OverlappingBookStreamError`). `runTapes({t})` is equivalent
  /// to `runTape(t)` modulo the rekey.
  BacktestResult runTapes(const std::vector<std::filesystem::path>& data_dirs);

  /// Replay a `.lrvx` tape as time bars: the tape's trades are aggregated
  /// into wall-clock-aligned bars of `interval` while the tape streams, and
  /// every closed bar goes through the same per-bar step as runBars(). The
  /// executor is fed bars, not ticks, so the fill rules are runBars' rules:
  /// an order sent from onBar fills at that symbol's next bar open, and
  /// resting and conditional orders walk open, low, high, close.
  ///
  /// The bars are the ones TimeBarPolicy produces over the same trades
  /// (the batch `aggregate_time_bars` helpers, BarAggregator): a trade later
  /// than its bar's bucket is dropped, and the last bar, still open when the
  /// tape ends, is not delivered. Each BarEvent carries BarType::Time,
  /// barTypeParam = interval in ns, and the bar's buy volume and trade count.
  /// Bar times are Unix nanoseconds, as runBars() takes them. Book records
  /// in the tape are not used.
  ///
  /// One symbol per run. With `symbol` set, only that symbol's trades are
  /// read; a tape with no trade for it throws std::invalid_argument after
  /// the (empty) run. Without it the tape must hold a single symbol: a
  /// trade of a second symbol stops the run and throws std::invalid_argument.
  /// Throws std::invalid_argument for a non-positive interval and
  /// std::runtime_error when `data_dir` is not a readable `.lrvx` directory.
  BacktestResult runTapeBars(const std::filesystem::path& data_dir,
                             std::chrono::nanoseconds interval,
                             std::optional<SymbolId> symbol = std::nullopt);

  /// The strategy decides on bars, the executor matches on the tape. The
  /// tape's records drive the simulated executor exactly as run() / runTape()
  /// drive it: every trade and book record, in time order, with the latency,
  /// queue and slippage settings of tick replay. Time bars of `interval` are
  /// built from the same trades as runTapeBars() builds them (same bars, bit
  /// for bit; the bar still open at the end is not delivered) and reach
  /// Strategy::onBar and the market-data subscribers. Strategy::onTrade and
  /// onBookUpdate are not called.
  ///
  /// Bar n is delivered when the first trade with a timestamp at or after its
  /// end arrives, before that trade reaches the executor. The callback runs on
  /// a clock set to the bar's end (or later, when book records past the end
  /// came first). An order sent from it is submitted then, with its sampled
  /// latency, and is never matched inside the call: with no latency its first
  /// possible match is that trade, the first one stamped at or after the end
  /// of bar n. With latency L it is due at submit time + L: it meets the book
  /// that stands then, or on a tape without books the first trade from then on.
  /// Orders, stops and take-profits already working are triggered and filled by
  /// the trades inside the bars, by tick-replay rules (a conditional never
  /// fills better than its trigger).
  ///
  /// One symbol per run, as runTapeBars(): with `symbol` set only its records
  /// are read; without it a trade or book record of a second symbol stops the
  /// run and throws std::invalid_argument. Option-quote and pool-state records
  /// are counted, as in run(). Throws std::invalid_argument for a non-positive
  /// interval or a `symbol` with no trade on the tape, and std::runtime_error
  /// when `data_dir` is not a readable `.lrvx` directory.
  BacktestResult runTapeBarsOnTicks(const std::filesystem::path& data_dir,
                                    std::chrono::nanoseconds interval,
                                    std::optional<SymbolId> symbol = std::nullopt);

  // ========== Interactive mode ==========

  /// Start backtest in interactive mode (starts paused, must call from separate thread)
  void start(replay::IMultiSegmentReader& reader);

  /// Run until end or breakpoint
  void resume();

  /// Execute one event then pause
  void step();

  /// Execute until condition (trade, etc.)
  void stepUntil(BacktestMode mode);

  /// Pause execution
  void pause();

  /// Stop execution completely
  void stop();

  // Breakpoints
  void addBreakpoint(Breakpoint bp);
  void clearBreakpoints();
  void setBreakOnSignal(bool enable);

  // State inspection
  [[nodiscard]] BacktestState state() const;
  /// By the name of the exchange; empty without strategyTime Receive.
  [[nodiscard]] std::vector<ReceiveStats> receiveStats() const;
  bool isPaused() const { return _paused.load(std::memory_order_acquire); }
  bool isFinished() const { return _finished.load(std::memory_order_acquire); }

  // Callbacks (interactive mode only)
  void setEventCallback(EventCallback cb) { _eventCallback = std::move(cb); }
  void setPauseCallback(PauseCallback cb) { _pauseCallback = std::move(cb); }

  // Results
  [[nodiscard]] BacktestResult result() const;
  [[nodiscard]] BacktestResult extractResult();

  /// Sets the price the results value an open position of `symbol` at: the
  /// last one this run replayed, a trade's price or a bar's close. Book
  /// records do not move it. The runs call this themselves; a caller that
  /// feeds executor() trade by trade instead has to call it for every trade.
  void noteLastPrice(SymbolId symbol, Price price);

  // ISignalHandler
  void onSignal(const Signal& signal) override;

  // Access internals
  SimulatedExecutor& executor() noexcept { return _executor; }
  IClock& clock() noexcept { return _clock; }
  const BacktestConfig& config() const noexcept { return _config; }

 private:
  // Feeds one record to the executor and, with dispatchMarketData, hands it
  // to the strategy and the market-data subscribers.
  void processEvent(const replay::ReplayEvent& event, bool dispatchMarketData = true);
  void deliver(const TradeEvent& ev);
  void deliver(const BookUpdateEvent& ev);
  std::optional<SymbolInfo> symbolInfo(SymbolId symbol) const;
  void refuseReceive(const char* caller, const char* why) const;
  // The venues of the symbols of merged tapes, by the ids the merger gave them.
  using TapeExchanges = std::unordered_map<SymbolId, std::string>;
  BacktestResult runFrom(replay::IMultiSegmentReader& reader, TapeExchanges tapeExchanges);
  // Clears everything a previous run left behind so run() / runBars() /
  // runTape() report their own run and not the sum of every run so far.
  void resetRunState(TapeExchanges tapeExchanges = {});
  // The bar replay loop, split so runBars() and runTapeBars() share every
  // step: beginBarRun() resets and starts, stepBars() is the bars of one
  // moment, and endBarRun() stops and returns the result.
  void beginBarRun();
  void stepBars(std::span<const BarEvent> bars);
  BacktestResult endBarRun();
  // Whether the venue sends this feed now. The strategy is not shown what an
  // outage hides from the simulator.
  bool venueSends(bool (VenueAvailability::*feed)(int64_t));
  bool checkBreakpoints(const replay::ReplayEvent& event);
  void waitForResume();
  void notifyPaused();
  Order signalToOrder(const Signal& sig);
  // The order at work under `id`: as the simulator holds it, or as it was last
  // handed to a custom executor.
  std::optional<Order> orderOnRecord(OrderId id) const;
  // A Modify signal names an order and its new price and quantity, nothing
  // else. This is `onRecord` with the two fields changed: same id, symbol,
  // side and type, so the executor still finds it under the id the strategy
  // holds.
  Order modifiedOrder(const Signal& sig, const std::optional<Order>& onRecord);
  std::optional<SymbolId> symbolOfSent(OrderId id);
  // `order` as the gates' rule for the Modify `sig` reads it.
  OrderAtWork atWork(const Order& order, const Signal& sig) const;
  // The reason of the gate that says no, nullopt when all let the order pass.
  std::optional<std::string> preTradeRefusal(const Order& order, const Signal& signal);
  bool canTake(const IOrderExecutor& executor, ExecutorCall call, const Signal& signal);
  // Keeps the answer to a dropped signal until tellRefused().
  void answer(OrderEvent event);
  SignalDropHandler _onSignalDrop;
  HeldOrderEvents _refused;
  // Routes an executor's order events into the position tracker, PnL
  // tracker and listener chain. Called by the built-in executor and by a
  // venue executor.
  void onExecutorEvent(const OrderEvent& ev);
  // The part of it that is the strategy's side: the event has got to it.
  void hear(const OrderEvent& ev);
  void attachVenue(SimulatedExecutor* executor, SimulatedClock* clock);
  // The account of the venue stack, kept by the run. _live holds the books; the
  // account gets the position and the balance after every fill and payment.
  struct AccountGuard
  {
    BacktestRunner& runner;
    int exceptions{std::uncaught_exceptions()};
    ~AccountGuard() { runner.leaveAccount(std::uncaught_exceptions() > exceptions); }
  };
  void enterAccount();
  void leaveAccount(bool failed) noexcept;
  // Before and after a record is matched.
  void openRecord();
  void closeRecord(SymbolId symbol);
  // The same for a record without a price.
  void closeRecord();
  void finishAccount();
  void refuseHandWrites() const;
  // False for an event of a closing order that is not the run's.
  bool bookEvent(const OrderEvent& ev);
  void bookFill(const Fill& fill);
  Price accountMark(SymbolId symbol) const;
  void setAccountMark(SymbolId symbol, Price price);
  void payFunding(int64_t untilNs);
  void payFunding(SymbolId symbol, int64_t atNs);
  bool underWater(const Account& account) const;
  // A quick look that spares the exact one: true when the only leg of the
  // account is far from liquidation at every price from `a` to `b`.
  bool farFromWater(const Account& account, Price a, Price b) const;
  bool engineHoldsOthers() const;
  void checkAccount(SymbolId symbol);
  // The bars of one moment: before the first is walked, one bar, and after all.
  void openMoment(std::span<const BarEvent> bars);
  void openBar(const BarEvent& ev);
  void closeBar(const BarEvent& ev);
  void closeMoment(std::span<const BarEvent> bars);
  // Takes the price of a bar to the next of its four, with a stop where the
  // account goes under water.
  void walkTo(SymbolId symbol, Price target, int64_t atNs);
  void settleInsideBar(SymbolId symbol);
  // Where on the way the account goes under water: the last price before it and
  // the price itself, or the limit order that has to trade first.
  struct Sink
  {
    Price before{};
    Price price{};
    const Order* limit{nullptr};
  };
  std::optional<Sink> nextSink(SymbolId symbol, Price from, Price target,
                               std::vector<Order>& limits);
  // Stops the venue executor's events, whether it still exists or not.
  void cutVenueLink() noexcept;
  // Points the built-in and venue executors at symbolRegistry().
  void attachSymbolRegistry();
  // The executor that receives market data and owns the fills for this
  // run: the venue override when set, otherwise the built-in one.
  SimulatedExecutor& sim() noexcept
  {
    return _venueExecutor != nullptr ? *_venueExecutor : _executor;
  }
  const SimulatedExecutor& sim() const noexcept
  {
    return _venueExecutor != nullptr ? *_venueExecutor : _executor;
  }
  // Keeps a venue executor's clock in lockstep with the runner's.
  void advanceClocks(UnixNanos ns);
  // Hands the venue's fee ladder (when there is one) to a result before it
  // replays the fills, so the fills are priced at the venue's tier.
  void attachFeeSchedule(BacktestResult& res) const;
  bool hasLastPrice(SymbolId symbol) const;
  // Marks every open position in `res` at the last price the run saw for
  // its symbol.
  void applyMarks(BacktestResult& res) const;

  BacktestConfig _config;
  SimulatedClock _clock;
  SimulatedExecutor _executor;
  // Optional binding-supplied executor. When non-null, signals are routed
  // here instead of to the built-in SimulatedExecutor.
  IOrderExecutor* _customExecutor{nullptr};
  // Orders handed to _customExecutor, by id. The runner cannot ask a custom
  // executor what it holds, so this is where a Modify finds the order it
  // names, and only an order that was placed is here. The runner hears of no
  // fill from a custom executor either, so an entry stays until its cancel or
  // the next run. Unused while the built-in or venue executor takes the
  // orders.
  std::unordered_map<OrderId, Order> _customOrders;
  // The symbol of every order this run sent, by id: a Modify carries none,
  // and one that names a finished order has no live order to read it from.
  // Few runs have such a Modify, so an order only goes to the end of the list,
  // and symbolOfSent() moves the list into the map when it is asked.
  std::vector<std::pair<OrderId, SymbolId>> _sentOrders;
  std::unordered_map<OrderId, SymbolId> _orderSymbols;
  // Optional externally owned SimulatedExecutor (VenueStack::executor()).
  // When non-null it receives market data and owns the run's fills.
  SimulatedExecutor* _venueExecutor{nullptr};
  SimulatedClock* _venueClock{nullptr};
  // The parts of the stack given to setVenueStack(), null when the run does not
  // keep its account.
  Account* _account{nullptr};
  LiquidationEngine* _liquidation{nullptr};
  FundingSchedule* _funding{nullptr};
  std::unique_ptr<BacktestResult> _live;
  bool _accountRunning{false};
  // What the run started from, and the executor its engine had.
  Volume _startEquity{};
  double _startFund{0.0};
  SimulatedExecutor* _engineExecutor{nullptr};
  size_t _legs{0};
  // The account changed since the engine last looked at it.
  bool _checkDue{false};
  int64_t _nextSettlementNs{0};
  // The bar being walked: its start, 0 when it has none, and the last price.
  int64_t _barStartNs{0};
  std::optional<Price> _walkedTo;
  // The account as it would be at a price on the way.
  Account _planned;
  // What the callback in the venue executor reaches this runner through. The
  // executor can outlive the runner; the link then holds nullptr.
  std::shared_ptr<BacktestRunner*> _venueLink;
  const SymbolRegistry* _registry{nullptr};
  // The strategy's own symbol entries, rebuilt by setStrategy; the tick
  // source when no registry was passed.
  std::unique_ptr<SymbolRegistry> _strategySymbols;
  IStrategy* _strategy{nullptr};
  // Pre-trade gate stack — parity with live Runner. Caller-owned;
  // runner does not delete.
  IRiskManager* _riskManager{nullptr};
  IOrderValidator* _orderValidator{nullptr};
  IKillSwitch* _killSwitch{nullptr};
  IPnLTracker* _pnlTracker{nullptr};
  // Built-in position tracker. Wired as an execution listener at
  // construction and attached to the strategy in setStrategy() so
  // `ctx.position` / `ctx.is_long()` / `ctx.is_flat()` reflect fills
  // the simulator dispatches. Subscriber id is internal — does not
  // collide with user-registered listeners.
  MultiModePositionTracker _positionTracker{0xFEFEFEFEu};
  std::vector<IMarketDataSubscriber*> _marketDataSubscribers;
  std::vector<IOrderExecutionListener*> _executionListeners;
  OrderId _nextOrderId{kRunnerOrderIdBase + 1};

  // Interactive state
  std::atomic<bool> _running{false};
  std::atomic<bool> _paused{false};
  std::atomic<bool> _finished{false};
  std::atomic<bool> _stepRequested{false};
  std::atomic<BacktestMode> _stepMode{BacktestMode::Step};
  bool _interactiveMode{false};

  uint64_t _eventCount{0};
  uint64_t _tradeCount{0};
  uint64_t _bookUpdateCount{0};
  uint64_t _signalCount{0};
  uint64_t _optionQuoteCount{0};  // read, delivered to no consumer (see BacktestState)
  uint64_t _poolStateCount{0};    // read, delivered to no consumer (see BacktestState)
  std::optional<replay::EventType> _lastEventType;

  // noteLastPrice's table: symbol ids below kFlatMarks by index, the rest
  // in a short list.
  static constexpr size_t kFlatMarks = BacktestResult::kMaxSymbols;
  std::array<Price, kFlatMarks> _lastPrices{};
  std::array<bool, kFlatMarks> _hasLastPrice{};
  std::vector<std::pair<SymbolId, Price>> _lastPricesOverflow;

  // Breakpoints
  std::vector<Breakpoint> _breakpoints;
  bool _breakOnSignal{false};
  bool _signalEmitted{false};

  // Synchronization
  mutable std::mutex _mutex;
  std::condition_variable _cv;

  // Callbacks
  EventCallback _eventCallback;
  PauseCallback _pauseCallback;

  // The book of every symbol as the tape has left it, for its delta records.
  replay::DeltaBookReplayer _books;

  // Keeps the memory of the last book event for the next one. Blocks above the
  // limit go to the system every time, and libstdc++ puts it at 4 KiB by itself,
  // which is 256 levels.
  std::pmr::unsynchronized_pool_resource _bookMemory{
      std::pmr::pool_options{.max_blocks_per_chunk = 0, .largest_required_pool_block = 1024 * 1024}};

  friend class StrategyLink;
  // Set with strategyTime Receive. Holds book events, so it goes before their
  // memory.
  std::unique_ptr<StrategyLink> _link;
};

}  // namespace lrvx

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/backtest_runner.h"

#include "lrvx/aggregator/open_bar.h"
#include "lrvx/aggregator/policies/time_bar_policy.h"
#include "lrvx/backtest/modified_order.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/log/log.h"
#include "lrvx/replay/merged_tape_reader.h"
#include "lrvx/strategy/signal_order.h"
#include "lrvx/strategy/signal_refusal.h"
#include "lrvx/strategy/strategy.h"

#include "strategy_link.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory_resource>
#include <stdexcept>
#include <string>

namespace lrvx
{

namespace
{

// When the bar started, or 0 when it does not say so.
int64_t barStart(const BarEvent& ev, int64_t endNs)
{
  const int64_t startNs = ev.bar.startTime.time_since_epoch().count();
  return startNs > 0 && startNs <= endNs ? startNs : 0;
}

// Between the best bid and the best ask, zero without one of them.
Price middleOf(std::span<const BookLevel> bids, std::span<const BookLevel> asks)
{
  Price bid{};
  Price ask{};
  for (const BookLevel& level : bids)
  {
    if (level.quantity.raw() > 0 && level.price > bid)
    {
      bid = level.price;
    }
  }
  for (const BookLevel& level : asks)
  {
    if (level.quantity.raw() > 0 && level.price.raw() > 0 && (ask.isZero() || level.price < ask))
    {
      ask = level.price;
    }
  }
  if (bid.isZero() || ask.isZero())
  {
    return {};
  }
  return Price::fromRaw(bid.raw() + (ask.raw() - bid.raw()) / 2);
}

}  // namespace

namespace
{

// The config of the simulator: with strategyTime Receive the latency model is
// of the way to it, not of itself.
BacktestConfig venueConfig(const BacktestConfig& config)
{
  const auto refuse = [](const char* why)
  {
    throw std::invalid_argument(std::string("BacktestConfig: ") + why);
  };
  BacktestConfig venue = config;
  if (config.strategyTime != StrategyTime::Receive)
  {
    if (!config.latencyByExchange.empty())
    {
      refuse(
          "a latency model for each exchange is for strategyTime Receive; without it give one "
          "model");
    }
    if (dynamic_cast<const RecordedLatency*>(config.latency.get()) != nullptr)
    {
      refuse("RecordedLatency is for strategyTime Receive: it reads the delays of each record");
    }
    return venue;
  }
  if (config.latency && !config.latencyByExchange.empty())
  {
    refuse("give one latency model for all exchanges or one for each, not both");
  }
  if (!config.latency && config.latencyByExchange.empty())
  {
    refuse(
        "strategyTime Receive needs a latency model: it says how long records, requests and "
        "reports are on their way");
  }
  if (std::ranges::any_of(config.latencyByExchange, [](const auto& entry)
                          { return entry.second == nullptr; }))
  {
    refuse("a latency model of latencyByExchange is null");
  }
  venue.latency = nullptr;
  return venue;
}

}  // namespace

BacktestRunner::BacktestRunner(const BacktestConfig& config)
    : _config(config), _executor(_clock)
{
  _executor.applyConfig(venueConfig(_config));
  _executor.setOrderEventCallback([this](const OrderEvent& ev)
                                  { onExecutorEvent(ev); });
  if (_config.strategyTime == StrategyTime::Receive)
  {
    _link = std::make_unique<StrategyLink>(*this);
  }
}

BacktestRunner::~BacktestRunner() { cutVenueLink(); }

void BacktestRunner::onExecutorEvent(const OrderEvent& ev)
{
  // The account first: whoever hears of a fill reads it with the fill in it.
  if (_accountRunning && !bookEvent(ev))
  {
    return;
  }
  if (_link)
  {
    _link->report(ev);
  }
  else
  {
    hear(ev);
  }
  // This fill may have closed the position that an order of the venue waits to
  // close. A position opened since is not the one it was sent for.
  if (_accountRunning && sim()._runClosing != 0 && ev.order.id != sim()._runClosing &&
      (ev.status == OrderEventStatus::FILLED ||
       ev.status == OrderEventStatus::PARTIALLY_FILLED))
  {
    _liquidation->dropStrayOrders();
  }
}

void BacktestRunner::hear(const OrderEvent& ev)
{
  // The built-in position tracker has to receive fills before
  // any user listener — strategies that read `ctx.position`
  // inside an order-event handler need the tracker already
  // updated when their listener fires. User listeners are
  // appended after via addExecutionListener().
  ev.dispatchTo(_positionTracker);
  // PnL tracker parity with live Runner: an attached tracker
  // sees every fill (PARTIALLY_FILLED + FILLED) regardless of
  // whether user listeners are wired. Mirrors the live path,
  // so a strategy validated in backtest produces the same
  // tracker timeline in production.
  if (_pnlTracker != nullptr &&
      (ev.status == OrderEventStatus::FILLED ||
       ev.status == OrderEventStatus::PARTIALLY_FILLED))
  {
    _pnlTracker->onOrderFilled(ev.order);
  }
  for (auto* listener : _executionListeners)
  {
    // dispatchTo() ends with listener->onOrderEvent(ev) itself now, so
    // the call that used to sit here would deliver every event twice.
    ev.dispatchTo(*listener);
  }
  // Forward to the attached strategy so user-side `on_fill` /
  // `on_order_update` hooks fire. Without this the strategy
  // never learns its emitted orders filled — native stops are
  // unusable, and exit logic that wants to confirm a close
  // has no callback to hang on.
  if (_strategy)
  {
    _strategy->onOrderEvent(ev);
  }
}

void BacktestRunner::cutVenueLink() noexcept
{
  if (_venueLink)
  {
    *_venueLink = nullptr;
    _venueLink.reset();
  }
}

void BacktestRunner::releaseSimulatedExecutor()
{
  if (_venueExecutor != nullptr && _venueExecutor->runner() == this)
  {
    _venueExecutor->setRunner(nullptr);
    _venueExecutor->setOrderEventCallback({});
    _venueExecutor->setSymbolRegistry(nullptr);
  }
  setSimulatedExecutor(nullptr, nullptr);
}

void BacktestRunner::setSimulatedExecutor(SimulatedExecutor* executor, SimulatedClock* clock)
{
  _account = nullptr;
  _liquidation = nullptr;
  _funding = nullptr;
  _live.reset();
  attachVenue(executor, clock);
}

void BacktestRunner::attachVenue(SimulatedExecutor* executor, SimulatedClock* clock)
{
  cutVenueLink();
  _venueExecutor = executor;
  _venueClock = clock;
  if (executor != nullptr)
  {
    // Deliberately no applyConfig(): the stack arrives already configured
    // for its venue, and applyConfig() would overwrite that with
    // BacktestConfig's flat defaults. Fees come from the stack's own
    // FeeSchedule, which the venue wiring hands to the executor and which
    // result() forwards to BacktestResult, so each fill is billed at the
    // tier the account's 30-day notional resolves to.
    _venueLink = std::make_shared<BacktestRunner*>(this);
    executor->setOrderEventCallback(
        [link = _venueLink](const OrderEvent& ev)
        {
          if (*link != nullptr)
          {
            (*link)->onExecutorEvent(ev);
          }
        });
    executor->setRunner(this);
    attachSymbolRegistry();
    if (clock != nullptr)
    {
      clock->advanceTo(_clock.nowNs());
    }
  }
}

void BacktestRunner::setSymbolRegistry(const SymbolRegistry* registry)
{
  _registry = registry;
  attachSymbolRegistry();
}

void BacktestRunner::attachSymbolRegistry()
{
  const SymbolRegistry* registry = symbolRegistry();
  // The strategy's own entries are a copy; the log of the registry they were
  // copied from carries what a connector applies to it afterwards.
  std::shared_ptr<const VenueTickLog> sourceLog;
  if (_registry == nullptr && registry != nullptr)
  {
    if (const auto* built = dynamic_cast<const Strategy*>(_strategy))
    {
      sourceLog = built->venueTickLog();
    }
  }
  const auto attach = [&](SimulatedExecutor& executor)
  {
    executor.setSymbolRegistry(registry);
    if (sourceLog)
    {
      executor.setVenueTickLog(sourceLog);
    }
  };
  attach(_executor);
  if (_venueExecutor != nullptr && _venueExecutor->runner() == this)
  {
    attach(*_venueExecutor);
  }
}

void BacktestRunner::advanceClocks(UnixNanos ns)
{
  _clock.advanceTo(ns);
  if (_venueClock != nullptr)
  {
    _venueClock->advanceTo(ns);
  }
}

void BacktestRunner::setStrategy(IStrategy* strategy)
{
  if (strategy == nullptr)
  {
    // Every other use of _strategy is already null-checked, so a runner with
    // no strategy replays the data and reports an empty result. Refusing the
    // null here keeps that behaviour instead of dereferencing it.
    LRVX_LOG_ERROR("BacktestRunner: setStrategy(nullptr) ignored");
    return;
  }
  if (strategy->id() == kRunnerOrderIdSubscriber)
  {
    throw std::invalid_argument(
        "subscriber id " + std::to_string(kRunnerOrderIdSubscriber) +
        " is the block the runner takes its own order ids from; give the strategy another id");
  }
  _strategy = strategy;
  strategy->setSignalHandler(this);
  // The symbols an lrvx::Strategy was built with, so its ticks are checked
  // without a setSymbolRegistry call. The previous table stays alive until the
  // executors have been pointed at the new one.
  std::unique_ptr<SymbolRegistry> strategySymbols;
  if (const auto* built = dynamic_cast<const Strategy*>(strategy))
  {
    strategySymbols = std::make_unique<SymbolRegistry>();
    for (const SymbolInfo& info : built->symbolInfos())
    {
      strategySymbols->registerSymbol(info);
    }
  }
  _strategySymbols.swap(strategySymbols);
  attachSymbolRegistry();
  // Without this wire `ctx.position` / `ctx.is_long()` / `ctx.is_flat()`
  // never reflect fills the executor dispatches. Strategy::onTrade /
  // onBar / onBookUpdate refresh the per-symbol context from this
  // tracker once per event, before its handlers.
  strategy->setPositionManager(&_positionTracker);
}

void BacktestRunner::addMarketDataSubscriber(IMarketDataSubscriber* subscriber)
{
  _marketDataSubscribers.push_back(subscriber);
}

void BacktestRunner::addExecutionListener(IOrderExecutionListener* listener)
{
  _executionListeners.push_back(listener);
}

namespace
{

std::unique_ptr<replay::IMultiSegmentReader> openTapeDir(const std::filesystem::path& data_dir,
                                                         const replay::ReaderFilter& filter,
                                                         const char* caller)
{
  if (!std::filesystem::exists(data_dir))
  {
    throw std::runtime_error(std::string("BacktestRunner.") + caller +
                             ": directory does not exist: " + data_dir.string());
  }
  if (!std::filesystem::is_directory(data_dir))
  {
    throw std::runtime_error(std::string("BacktestRunner.") + caller +
                             ": path is not a directory: " + data_dir.string());
  }
  auto reader = replay::createMultiSegmentReader(data_dir, filter);
  if (!reader)
  {
    throw std::runtime_error(std::string("BacktestRunner.") + caller +
                             ": cannot open `.lrvx` directory: " + data_dir.string());
  }
  if (reader->segments().empty())
  {
    throw std::runtime_error(std::string("BacktestRunner.") + caller +
                             ": no readable segment in directory: " + data_dir.string());
  }
  return reader;
}

}  // namespace

// ========== Non-interactive mode ==========

// Everything a finished run leaves behind. Without it a second run reports the
// sum of both: cumulative fills, a position carried over from the first pass,
// and a clock that never rewinds, so the equity curve still starts at the
// first run's timestamps. The strategy would start on the last quotes and
// closed bars of the first run.
void BacktestRunner::resetRunState(TapeExchanges tapeExchanges)
{
  if (_venueExecutor != nullptr && _venueExecutor->runner() != this)
  {
    // Another runner was given the executor since: its events go to the
    // runner that runs.
    attachVenue(_venueExecutor, _venueClock);
  }
  sim().reset();
  _positionTracker.reset();
  _clock.reset();
  if (_venueClock != nullptr)
  {
    _venueClock->reset();
  }
  _nextOrderId = kRunnerOrderIdBase + 1;
  _customOrders.clear();
  _sentOrders.clear();
  _orderSymbols.clear();
  _refused.clear();
  _eventCount = 0;
  _tradeCount = 0;
  _bookUpdateCount = 0;
  _signalCount = 0;
  _optionQuoteCount = 0;
  _poolStateCount = 0;
  _lastEventType.reset();
  _signalEmitted = false;
  _hasLastPrice.fill(false);
  _lastPricesOverflow.clear();
  _books.resetAll();
  if (auto* strategy = dynamic_cast<Strategy*>(_strategy))
  {
    strategy->resetMarketState();
  }
  if (_link)
  {
    _link->reset(std::move(tapeExchanges));
  }
  enterAccount();
}

bool BacktestRunner::venueSends(bool (VenueAvailability::*feed)(int64_t))
{
  VenueAvailability* venue = sim().venueAvailability();
  return venue == nullptr || (venue->*feed)(_clock.nowNs().raw());
}

bool BacktestRunner::hasLastPrice(SymbolId symbol) const
{
  return symbol < kFlatMarks
             ? _hasLastPrice[symbol]
             : std::ranges::contains(_lastPricesOverflow, symbol,
                                     &std::pair<SymbolId, Price>::first);
}

void BacktestRunner::noteLastPrice(SymbolId symbol, Price price)
{
  if (symbol < kFlatMarks) [[likely]]
  {
    _lastPrices[symbol] = price;
    _hasLastPrice[symbol] = true;
    return;
  }
  for (auto& [id, p] : _lastPricesOverflow)
  {
    if (id == symbol)
    {
      p = price;
      return;
    }
  }
  _lastPricesOverflow.emplace_back(symbol, price);
}

void BacktestRunner::applyMarks(BacktestResult& res) const
{
  for (size_t sym = 0; sym < kFlatMarks; ++sym)
  {
    if (_hasLastPrice[sym])
    {
      res.markPrice(static_cast<SymbolId>(sym), _lastPrices[sym]);
    }
  }
  for (const auto& [id, price] : _lastPricesOverflow)
  {
    res.markPrice(id, price);
  }
}

BacktestResult BacktestRunner::run(replay::IMultiSegmentReader& reader)
{
  return runFrom(reader, {});
}

BacktestResult BacktestRunner::runFrom(replay::IMultiSegmentReader& reader,
                                       TapeExchanges tapeExchanges)
{
  const AccountGuard guard{*this};
  if (_link)
  {
    if (_customExecutor != nullptr)
    {
      throw std::invalid_argument(
          "BacktestRunner: strategyTime Receive is for the simulator: an executor of your own "
          "reports to nobody the runner could pass it on to later");
    }
    if (sim().latencyModel() != nullptr)
    {
      throw std::invalid_argument(
          "BacktestRunner: strategyTime Receive: the executor of the venue stack has a latency "
          "model of its own, and a request would be on its way twice; give the model to the "
          "runner alone");
    }
  }
  resetRunState(std::move(tapeExchanges));
  _interactiveMode = false;
  _running.store(true, std::memory_order_release);
  _paused.store(false, std::memory_order_release);
  _finished.store(false, std::memory_order_release);

  if (_strategy)
  {
    _strategy->start();
    tellRefused();
  }

  reader.forEach([this](const replay::ReplayEvent& event) -> bool
                 {
    processEvent(event);
    return true; });
  if (_link)
  {
    _link->finish();
  }

  if (_strategy)
  {
    _strategy->stop();
    tellRefused();
  }
  finishAccount();

  _finished.store(true, std::memory_order_release);
  _running.store(false, std::memory_order_release);

  return result();
}

BacktestResult BacktestRunner::runTape(const std::filesystem::path& data_dir)
{
  auto reader = openTapeDir(data_dir, {}, "runTape");
  return run(*reader);
}

BacktestResult BacktestRunner::runTapes(
    const std::vector<std::filesystem::path>& data_dirs)
{
  if (data_dirs.empty())
  {
    throw std::runtime_error("BacktestRunner.runTapes: empty paths list");
  }
  for (const auto& d : data_dirs)
  {
    if (!std::filesystem::exists(d) || !std::filesystem::is_directory(d))
    {
      throw std::runtime_error(
          "BacktestRunner.runTapes: not a directory: " + d.string());
    }
  }
  replay::MergedTapeReaderConfig cfg{};
  cfg.tape_dirs = data_dirs;
  replay::MergedTapeReader merger(std::move(cfg));
  for (const auto& d : data_dirs)
  {
    if (replay::BinaryLogReader(replay::ReaderConfig{.data_dir = d}).segments().empty())
    {
      throw std::runtime_error(
          "BacktestRunner.runTapes: no readable segment in directory: " + d.string());
    }
  }
  TapeExchanges exchanges;
  if (_link)
  {
    for (const replay::MergedSymbol& symbol : merger.symbols())
    {
      exchanges.emplace(symbol.global_id, symbol.exchange);
    }
  }
  auto adapter = merger.asMultiSegmentReader();
  return runFrom(*adapter, std::move(exchanges));
}

BacktestResult BacktestRunner::runBars(const std::vector<BarEvent>& bars)
{
  refuseReceive("runBars", "a bar has no time of receipt; replay the tape it was built from");
  const AccountGuard guard{*this};
  beginBarRun();
  const std::span<const BarEvent> all{bars};
  // The number of the moment a symbol last had a bar in.
  std::unordered_map<SymbolId, size_t> momentOf;
  size_t moment = 0;
  for (size_t first = 0; first < all.size();)
  {
    ++moment;
    size_t next = first + 1;
    const bool timed = all[first].bar.endTime != TimePoint{};
    if (timed && next < all.size() && all[next].bar.endTime == all[first].bar.endTime)
    {
      momentOf[all[first].symbol] = moment;
      while (next < all.size() && all[next].bar.endTime == all[first].bar.endTime &&
             std::exchange(momentOf[all[next].symbol], moment) != moment)
      {
        ++next;
      }
    }
    stepBars(all.subspan(first, next - first));
    first = next;
  }
  return endBarRun();
}

void BacktestRunner::beginBarRun()
{
  resetRunState();
  _interactiveMode = false;
  _running.store(true, std::memory_order_release);
  _paused.store(false, std::memory_order_release);
  _finished.store(false, std::memory_order_release);

  if (_strategy)
  {
    _strategy->start();
    tellRefused();
  }
}

void BacktestRunner::stepBars(std::span<const BarEvent> bars)
{
  advanceClocks(UnixNanos::fromRaw(bars.front().bar.endTime.time_since_epoch().count()));
  if (_accountRunning)
  {
    openMoment(bars);
  }

  // Feed the bar's full range so resting stops/take-profits match against the
  // intrabar high/low, not just the close. The open leads: it is where the
  // orders held back from the previous bar's callback are matched.
  for (const BarEvent& ev : bars)
  {
    ++_eventCount;
    if (_accountRunning)
    {
      openBar(ev);
    }
    sim().onBar(ev.symbol, ev.bar.open, ev.bar.high, ev.bar.low, ev.bar.close,
                UnixNanos::fromRaw(ev.bar.startTime.time_since_epoch().count()));
    if (_accountRunning)
    {
      closeBar(ev);
    }
    noteLastPrice(ev.symbol, ev.bar.close);
  }
  if (_accountRunning)
  {
    closeMoment(bars);
  }
  if (!venueSends(&VenueAvailability::isUp))
  {
    return;
  }

  // The strategy is shown a bar the simulator has already walked, so every
  // price it can react to is in the market state. Anything it submits from
  // here is held until the next bar for that symbol. The scope closes the
  // window on every way out of this block -- including a callback that throws,
  // which would otherwise leave it open and hold every later order for the
  // rest of the run.
  SimulatedExecutor::BarCallbackScope window(sim());
  for (const BarEvent& ev : bars)
  {
    if (_strategy)
    {
      _strategy->onBar(ev);
    }
    for (auto* sub : _marketDataSubscribers)
    {
      sub->onBar(ev);
    }
  }
  tellRefused();
}

BacktestResult BacktestRunner::endBarRun()
{
  if (_strategy)
  {
    _strategy->stop();
    tellRefused();
  }
  finishAccount();

  _finished.store(true, std::memory_order_release);
  _running.store(false, std::memory_order_release);

  return result();
}

namespace
{

TradeEvent tradeFromRecord(const replay::ReplayEvent& event)
{
  TradeEvent trade;
  trade.trade.symbol = event.trade.symbol_id;
  trade.trade.price = Price::fromRaw(event.trade.price_raw);
  trade.trade.quantity = Quantity::fromRaw(event.trade.qty_raw);
  trade.trade.isBuy = (event.trade.side == 0);
  trade.trade.exchangeTsNs = UnixNanos::fromRaw(event.trade.exchange_ts_ns);
  trade.trade.instrument = static_cast<InstrumentType>(event.trade.instrument);
  return trade;
}

// The time bars of one symbol's trades, closed the way the batch aggregators
// close them (doAggregate in python/aggregator_bindings.h): the same steps
// (OpenBar), and the bar still open at the end is never emitted. runTapeBars
// and runTapeBarsOnTicks both build their bars here, so the one-call routes and
// the explicit read_trades -> aggregate_time_bars -> run_bars route all see the
// same bars.
class TapeTimeBars
{
 public:
  explicit TapeTimeBars(std::chrono::nanoseconds interval) : _policy(interval) {}

  bool anyTrade() const noexcept { return _open.isOpen(); }

  // Folds `trade` in. Each bar it completes is passed to `onClosed` as a
  // BarEvent (bar times as Unix nanoseconds, as runBars() takes them) before
  // the next bar opens. A trade held as far ahead can complete two bars at
  // once, when the next trade shows it was real.
  template <typename OnClosed>
  void add(const TradeEvent& trade, SymbolId symbol, OnClosed&& onClosed)
  {
    _open.add(_policy, trade, _dropped, closer(symbol, onClosed));
  }

  // Applies a trade still held as far ahead, at the end of the recording.
  template <typename OnClosed>
  void finish(SymbolId symbol, OnClosed&& onClosed)
  {
    _open.finish(_policy, _dropped, closer(symbol, onClosed));
  }

 private:
  template <typename OnClosed>
  auto closer(SymbolId symbol, OnClosed& onClosed)
  {
    return [this, symbol, &onClosed](const Bar& bar, InstrumentType instrument)
    {
      BarEvent closed{};
      closed.symbol = symbol;
      closed.instrument = instrument;
      closed.barType = BarType::Time;
      closed.barTypeParam = _policy.param();
      closed.bar = bar;
      // The aggregator keeps bar times on the engine clock.
      closed.bar.startTime = unixPoint(bar.startTime);
      closed.bar.endTime = unixPoint(bar.endTime);
      onClosed(closed);
    };
  }

  static TimePoint unixPoint(TimePoint tp)
  {
    const int64_t lrvxNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
    return TimePoint{std::chrono::nanoseconds{
        lrvxNs - unix_to_lrvx_offset_ns().load(std::memory_order_relaxed)}};
  }

  TimeBarPolicy _policy;
  OpenBar _open;
  DroppedTradeCounts _dropped;
};

bool isMarketRecord(const replay::ReplayEvent& event)
{
  return event.type == replay::EventType::Trade ||
         event.type == replay::EventType::BookSnapshot ||
         event.type == replay::EventType::BookDelta ||
         event.type == replay::EventType::BookTop;
}

SymbolId marketRecordSymbol(const replay::ReplayEvent& event)
{
  return event.type == replay::EventType::Trade ? event.trade.symbol_id
                                                : event.book_header.symbol_id;
}

}  // namespace

BacktestResult BacktestRunner::runTapeBars(const std::filesystem::path& data_dir,
                                           std::chrono::nanoseconds interval,
                                           std::optional<SymbolId> symbol)
{
  refuseReceive("runTapeBars", "a bar has no time of receipt; use runTape");
  if (interval.count() <= 0)
  {
    throw std::invalid_argument("BacktestRunner.runTapeBars: interval must be positive, got " +
                                std::to_string(interval.count()) + " ns");
  }
  replay::ReaderFilter filter{};
  if (symbol)
  {
    filter.symbols.insert(*symbol);
  }
  auto reader = openTapeDir(data_dir, filter, "runTapeBars");

  TapeTimeBars bars(interval);
  std::optional<SymbolId> barSymbol = symbol;
  std::optional<SymbolId> otherSymbol;

  const AccountGuard guard{*this};
  beginBarRun();
  reader->forEach(
      [&](const replay::ReplayEvent& event) -> bool
      {
        if (event.type != replay::EventType::Trade)
        {
          return true;
        }
        const SymbolId sid = event.trade.symbol_id;
        if (!barSymbol)
        {
          barSymbol = sid;
        }
        else if (sid != *barSymbol)
        {
          otherSymbol = sid;
          return false;
        }
        bars.add(tradeFromRecord(event), sid, [&](BarEvent& closed)
                 { stepBars({&closed, 1}); });
        return true;
      });
  if (barSymbol && !otherSymbol)
  {
    bars.finish(*barSymbol, [&](BarEvent& closed)
                { stepBars({&closed, 1}); });
  }
  BacktestResult res = endBarRun();

  if (otherSymbol)
  {
    throw std::invalid_argument(
        "BacktestRunner.runTapeBars: the tape holds trades of more than one symbol (ids " +
        std::to_string(*barSymbol) + " and " + std::to_string(*otherSymbol) +
        "); pass the symbol to replay");
  }
  if (symbol && !bars.anyTrade())
  {
    throw std::invalid_argument("BacktestRunner.runTapeBars: the tape has no trade for symbol id " +
                                std::to_string(*symbol));
  }
  return res;
}

BacktestResult BacktestRunner::runTapeBarsOnTicks(const std::filesystem::path& data_dir,
                                                  std::chrono::nanoseconds interval,
                                                  std::optional<SymbolId> symbol)
{
  refuseReceive("runTapeBarsOnTicks", "its bars close by exchange time; use runTape");
  if (interval.count() <= 0)
  {
    throw std::invalid_argument(
        "BacktestRunner.runTapeBarsOnTicks: interval must be positive, got " +
        std::to_string(interval.count()) + " ns");
  }
  replay::ReaderFilter filter{};
  if (symbol)
  {
    filter.symbols.insert(*symbol);
  }
  auto reader = openTapeDir(data_dir, filter, "runTapeBarsOnTicks");

  TapeTimeBars bars(interval);
  std::optional<SymbolId> runSymbol = symbol;
  std::optional<SymbolId> otherSymbol;
  const auto closeBar = [&](const BarEvent& closed)
  {
    advanceClocks(UnixNanos::fromRaw(closed.bar.endTime.time_since_epoch().count()));
    if (_accountRunning)
    {
      openRecord();
      closeRecord();
    }
    if (venueSends(&VenueAvailability::isUp))
    {
      SimulatedExecutor::NextEventScope window(sim());
      if (_strategy)
      {
        _strategy->onBar(closed);
      }
      for (auto* sub : _marketDataSubscribers)
      {
        sub->onBar(closed);
      }
      tellRefused();
    }
  };

  // The executor is fed record by record, exactly as run() feeds it; only the
  // strategy's view is bars.
  const AccountGuard guard{*this};
  resetRunState();
  _interactiveMode = false;
  _running.store(true, std::memory_order_release);
  _paused.store(false, std::memory_order_release);
  _finished.store(false, std::memory_order_release);
  if (_strategy)
  {
    _strategy->start();
    tellRefused();
  }

  reader->forEach(
      [&](const replay::ReplayEvent& event) -> bool
      {
        if (isMarketRecord(event))
        {
          const SymbolId sid = marketRecordSymbol(event);
          if (!runSymbol)
          {
            runSymbol = sid;
          }
          else if (sid != *runSymbol)
          {
            otherSymbol = sid;
            return false;
          }
        }
        if (event.type == replay::EventType::Trade)
        {
          // A bar closes when this trade is the first one at or after its
          // end: the bar is over, and the trade has not reached the executor
          // yet. The strategy decides at the bar's end (later, when book
          // records past the end came first), and what it sends waits for the
          // next market event, which is this trade. Nothing it sends can meet a
          // print from inside the bar it is reacting to.
          bars.add(tradeFromRecord(event), event.trade.symbol_id, closeBar);
        }
        processEvent(event, /*dispatchMarketData=*/false);
        return true;
      });
  if (runSymbol && !otherSymbol)
  {
    bars.finish(*runSymbol, closeBar);
  }

  if (_strategy)
  {
    _strategy->stop();
    tellRefused();
  }
  finishAccount();
  _finished.store(true, std::memory_order_release);
  _running.store(false, std::memory_order_release);
  BacktestResult res = result();

  if (otherSymbol)
  {
    throw std::invalid_argument(
        "BacktestRunner.runTapeBarsOnTicks: the tape holds records of more than one symbol "
        "(ids " +
        std::to_string(*runSymbol) + " and " + std::to_string(*otherSymbol) +
        "); pass the symbol to replay");
  }
  if (symbol && !bars.anyTrade())
  {
    throw std::invalid_argument(
        "BacktestRunner.runTapeBarsOnTicks: the tape has no trade for symbol id " +
        std::to_string(*symbol));
  }
  return res;
}

// ========== Interactive mode ==========

void BacktestRunner::start(replay::IMultiSegmentReader& reader)
{
  refuseReceive("start", "a step is one record at its exchange time; use run");
  const AccountGuard guard{*this};
  resetRunState();
  _interactiveMode = true;
  _running.store(true, std::memory_order_release);
  _paused.store(true, std::memory_order_release);
  _finished.store(false, std::memory_order_release);

  if (_strategy)
  {
    _strategy->start();
    tellRefused();
  }

  reader.forEach(
      [this](const replay::ReplayEvent& event) -> bool
      {
        if (!_running.load(std::memory_order_acquire))
        {
          return false;
        }

        // Check if we should pause
        if (_paused.load(std::memory_order_acquire) && !_stepRequested.load(std::memory_order_acquire))
        {
          notifyPaused();
          waitForResume();
          if (!_running.load(std::memory_order_acquire))
          {
            return false;
          }
        }

        // Process the event
        processEvent(event);

        // Check breakpoints after processing
        if (checkBreakpoints(event))
        {
          _paused.store(true, std::memory_order_release);
          notifyPaused();
        }

        // Handle step mode
        if (_stepRequested.load(std::memory_order_acquire))
        {
          BacktestMode mode = _stepMode.load(std::memory_order_acquire);
          bool shouldPause = false;

          switch (mode)
          {
            case BacktestMode::Step:
              shouldPause = true;
              break;
            case BacktestMode::StepTrade:
              shouldPause = (event.type == replay::EventType::Trade);
              break;
            case BacktestMode::Run:
              shouldPause = false;
              break;
          }

          if (shouldPause)
          {
            _stepRequested.store(false, std::memory_order_release);
            _paused.store(true, std::memory_order_release);
          }
        }

        return true;
      });

  _finished.store(true, std::memory_order_release);
  _running.store(false, std::memory_order_release);

  if (_strategy)
  {
    _strategy->stop();
    tellRefused();
  }
  finishAccount();

  notifyPaused();
}

void BacktestRunner::deliver(const TradeEvent& ev)
{
  if (_strategy)
  {
    _strategy->onTrade(ev);
  }
  for (auto* subscriber : _marketDataSubscribers)
  {
    subscriber->onTrade(ev);
  }
}

void BacktestRunner::deliver(const BookUpdateEvent& ev)
{
  if (_strategy)
  {
    _strategy->onBookUpdate(ev);
  }
  for (auto* subscriber : _marketDataSubscribers)
  {
    subscriber->onBookUpdate(ev);
  }
}

std::optional<SymbolInfo> BacktestRunner::symbolInfo(SymbolId symbol) const
{
  const SymbolRegistry* registry = symbolRegistry();
  return registry != nullptr ? registry->getSymbolInfo(symbol) : std::nullopt;
}

void BacktestRunner::refuseReceive(const char* caller, const char* why) const
{
  if (_link)
  {
    throw std::invalid_argument(std::string("BacktestRunner.") + caller +
                                ": strategyTime Receive is for run, runTape and runTapes: " + why);
  }
}

void BacktestRunner::processEvent(const replay::ReplayEvent& event, bool dispatchMarketData)
{
  if (_link) [[unlikely]]
  {
    _link->passTime(event.timestamp_ns);
  }
  advanceClocks(UnixNanos::fromRaw(event.timestamp_ns));
  ++_eventCount;
  _lastEventType = event.type;
  if (_accountRunning)
  {
    openRecord();
  }

  if (event.type == replay::EventType::Trade)
  {
    ++_tradeCount;

    TradeEvent trade_ev;
    trade_ev.trade.symbol = event.trade.symbol_id;
    trade_ev.trade.price = Price::fromRaw(event.trade.price_raw);
    trade_ev.trade.quantity = Quantity::fromRaw(event.trade.qty_raw);
    trade_ev.trade.isBuy = (event.trade.side == 0);
    trade_ev.trade.exchangeTsNs = UnixNanos::fromRaw(event.trade.exchange_ts_ns);
    trade_ev.trade.instrument = static_cast<InstrumentType>(event.trade.instrument);
    trade_ev.exchangeMsgTsNs = UnixNanos::fromRaw(event.trade.exchange_ts_ns);

    if (_accountRunning)
    {
      setAccountMark(trade_ev.trade.symbol, trade_ev.trade.price);
    }
    sim().onTrade(trade_ev.trade.symbol, trade_ev.trade.price, trade_ev.trade.quantity,
                  trade_ev.trade.isBuy);
    noteLastPrice(trade_ev.trade.symbol, trade_ev.trade.price);
    if (_link) [[unlikely]]
    {
      _link->noteSettled();
    }
    if (_accountRunning)
    {
      closeRecord(trade_ev.trade.symbol);
    }

    if (dispatchMarketData && venueSends(&VenueAvailability::tradesAllowed))
    {
      if (_link) [[unlikely]]
      {
        _link->sendTrade(trade_ev, event.trade.recv_ts_ns);
      }
      else
      {
        deliver(trade_ev);
      }
    }
  }
  else if (event.type == replay::EventType::BookSnapshot ||
           event.type == replay::EventType::BookDelta ||
           event.type == replay::EventType::BookTop)
  {
    ++_bookUpdateCount;

    BookUpdateEvent book_ev(&_bookMemory);
    book_ev.update.symbol = event.book_header.symbol_id;
    book_ev.update.type = (event.type == replay::EventType::BookSnapshot) ? BookUpdateType::SNAPSHOT
                          : (event.type == replay::EventType::BookTop)
                              ? BookUpdateType::TOP_OF_BOOK
                              : BookUpdateType::DELTA;
    book_ev.update.instrument = static_cast<InstrumentType>(event.book_header.instrument);
    book_ev.update.exchangeTsNs = UnixNanos::fromRaw(event.book_header.exchange_ts_ns);
    book_ev.seq = event.book_header.seq;

    const auto copyLevels = [](const auto& records, std::pmr::vector<BookLevel>& levels)
    {
      levels.reserve(records.size());
      for (const auto& level : records)
      {
        levels.emplace_back(Price::fromRaw(level.price_raw), Quantity::fromRaw(level.qty_raw));
      }
    };
    copyLevels(event.bids, book_ev.update.bids);
    copyLevels(event.asks, book_ev.update.asks);

    // A top frame repositions the simulated venue's touch without replacing
    // its ladder; depth frames replace it wholesale, so a delta is matched as
    // the book it leaves.
    const SymbolId symbol = book_ev.update.symbol;
    // Until a symbol trades, the middle of its book is the mark.
    const auto markMiddle = [&](const auto& bids, const auto& asks)
    {
      if (_accountRunning && !hasLastPrice(symbol))
      {
        setAccountMark(symbol, middleOf(bids, asks));
      }
    };
    switch (book_ev.update.type)
    {
      case BookUpdateType::TOP_OF_BOOK:
        markMiddle(book_ev.update.bids, book_ev.update.asks);
        sim().applyBook(symbol, book_ev.update.bids, book_ev.update.asks, /*wholeDepth=*/false,
                        /*outOfReach=*/true);
        break;
      case BookUpdateType::SNAPSHOT:
        _books.update(/*type=*/0, symbol, event.bids, event.asks);
        markMiddle(book_ev.update.bids, book_ev.update.asks);
        sim().applyBook(symbol, book_ev.update.bids, book_ev.update.asks, /*wholeDepth=*/true,
                        /*outOfReach=*/true);
        break;
      case BookUpdateType::DELTA:
        if (const auto& book = _books.update(/*type=*/1, symbol, event.bids, event.asks);
            book.anchored)
        {
          std::pmr::vector<BookLevel> bids(&_bookMemory);
          std::pmr::vector<BookLevel> asks(&_bookMemory);
          copyLevels(book.bids, bids);
          copyLevels(book.asks, asks);
          markMiddle(bids, asks);
          sim().applyBook(symbol, bids, asks, /*wholeDepth=*/true, /*outOfReach=*/true);
        }
        break;
    }

    if (_link) [[unlikely]]
    {
      _link->noteSettled();
    }
    if (_accountRunning)
    {
      closeRecord(symbol);
    }

    if (dispatchMarketData && venueSends(&VenueAvailability::bookUpdatesAllowed))
    {
      if (_link) [[unlikely]]
      {
        _link->sendBook(book_ev, event.book_header.recv_ts_ns);
      }
      else
      {
        deliver(book_ev);
      }
    }
  }
  else if (event.type == replay::EventType::OptionQuote ||
           event.type == replay::EventType::PoolState)
  {
    // Not dispatched: no strategy callback, market-data subscriber or the
    // simulated executor takes option-quote or pool-state records. Count each
    // kind (BacktestState, and the bindings' run stats) and warn once, so a
    // tape that is mostly these records does not look fully replayed.
    const bool firstSkipped = _optionQuoteCount + _poolStateCount == 0;
    if (event.type == replay::EventType::OptionQuote)
    {
      ++_optionQuoteCount;
    }
    else
    {
      ++_poolStateCount;
    }
    if (firstSkipped)
    {
      LRVX_LOG_WARN(
          "[BacktestRunner] tape contains OptionQuote/PoolState records "
          "that this runner does not dispatch; they are counted in "
          "optionQuoteCount / poolStateCount, not delivered to the strategy");
    }
    if (_accountRunning)
    {
      closeRecord();
    }
  }

  // Invoke callback if set (interactive mode)
  if (_eventCallback)
  {
    _eventCallback(event, state());
  }

  // Last, for the callback may have had the strategy send an order.
  tellRefused();
}

bool BacktestRunner::checkBreakpoints(const replay::ReplayEvent& event)
{
  if (!_interactiveMode)
  {
    return false;
  }

  // Check signal breakpoint
  if (_breakOnSignal && _signalEmitted)
  {
    _signalEmitted = false;
    return true;
  }

  for (const auto& bp : _breakpoints)
  {
    switch (bp.type)
    {
      case Breakpoint::Type::Time:
        if (event.timestamp_ns >= bp.timestampNs.raw())
        {
          return true;
        }
        break;
      case Breakpoint::Type::EventCount:
        if (_eventCount >= bp.count)
        {
          return true;
        }
        break;
      case Breakpoint::Type::TradeCount:
        if (_tradeCount >= bp.count)
        {
          return true;
        }
        break;
      case Breakpoint::Type::Signal:
        // Handled above with _signalEmitted
        break;
      case Breakpoint::Type::Custom:
        if (bp.predicate && bp.predicate(event))
        {
          return true;
        }
        break;
    }
  }
  return false;
}

void BacktestRunner::waitForResume()
{
  std::unique_lock lock(_mutex);
  _cv.wait(lock,
           [this]
           {
             return !_paused.load(std::memory_order_acquire) || _stepRequested.load(std::memory_order_acquire) ||
                    !_running.load(std::memory_order_acquire);
           });
}

void BacktestRunner::notifyPaused()
{
  if (_pauseCallback)
  {
    _pauseCallback(state());
  }
}

// The flag stores below happen under _mutex: waitForResume evaluates its
// predicate with the lock held, so a store+notify outside the lock can land
// between the predicate check and the sleep and the wakeup is lost forever.

void BacktestRunner::resume()
{
  {
    std::lock_guard lock(_mutex);
    _stepRequested.store(false, std::memory_order_release);
    _paused.store(false, std::memory_order_release);
  }
  _cv.notify_all();
}

void BacktestRunner::step()
{
  {
    std::lock_guard lock(_mutex);
    _stepMode.store(BacktestMode::Step, std::memory_order_release);
    _stepRequested.store(true, std::memory_order_release);
    _paused.store(false, std::memory_order_release);
  }
  _cv.notify_all();
}

void BacktestRunner::stepUntil(BacktestMode mode)
{
  {
    std::lock_guard lock(_mutex);
    _stepMode.store(mode, std::memory_order_release);
    _stepRequested.store(true, std::memory_order_release);
    _paused.store(false, std::memory_order_release);
  }
  _cv.notify_all();
}

void BacktestRunner::pause()
{
  std::lock_guard lock(_mutex);
  _paused.store(true, std::memory_order_release);
}

void BacktestRunner::stop()
{
  {
    std::lock_guard lock(_mutex);
    _running.store(false, std::memory_order_release);
    _paused.store(false, std::memory_order_release);
  }
  _cv.notify_all();
}

void BacktestRunner::addBreakpoint(Breakpoint bp)
{
  std::lock_guard lock(_mutex);
  _breakpoints.push_back(std::move(bp));
}

void BacktestRunner::clearBreakpoints()
{
  std::lock_guard lock(_mutex);
  _breakpoints.clear();
}

void BacktestRunner::setBreakOnSignal(bool enable)
{
  _breakOnSignal = enable;
}

BacktestState BacktestRunner::state() const
{
  return BacktestState{.currentTimeNs = static_cast<UnixNanos>(_clock.nowNs()),
                       .eventCount = _eventCount,
                       .tradeCount = _tradeCount,
                       .bookUpdateCount = _bookUpdateCount,
                       .signalCount = _signalCount,
                       .optionQuoteCount = _optionQuoteCount,
                       .poolStateCount = _poolStateCount,
                       .isRunning = _running.load(std::memory_order_acquire),
                       .isPaused = _paused.load(std::memory_order_acquire),
                       .isFinished = _finished.load(std::memory_order_acquire),
                       .lastEventType = _lastEventType};
}

std::vector<ReceiveStats> BacktestRunner::receiveStats() const
{
  return _link ? _link->stats() : std::vector<ReceiveStats>{};
}

// A result built off a venue executor prices its fills through that venue's
// fee ladder; a plain run has no schedule attached and keeps charging the
// flat BacktestConfig rate.
void BacktestRunner::attachFeeSchedule(BacktestResult& res) const
{
  if (const FeeSchedule* fees = sim().feeSchedule(); fees != nullptr)
  {
    res.setFeeSchedule(*fees);
  }
}

BacktestResult BacktestRunner::result() const
{
  if (_live)
  {
    return *_live;
  }
  BacktestResult res(_config, sim().fills().size());
  attachFeeSchedule(res);
  for (const auto& fill : sim().fills())
  {
    res.recordFill(fill);
  }
  applyMarks(res);
  return res;
}

BacktestResult BacktestRunner::extractResult()
{
  if (_live)
  {
    sim().extractFills();
    return result();
  }
  BacktestResult res(_config, sim().fills().size());
  attachFeeSchedule(res);
  auto fills = sim().extractFills();
  for (auto& fill : fills)
  {
    res.recordFill(fill);
  }
  applyMarks(res);
  return res;
}

bool BacktestRunner::canTake(const IOrderExecutor& executor, ExecutorCall call,
                             const Signal& signal)
{
  if (executor.implements(call))
  {
    return true;
  }
  if (_onSignalDrop)
  {
    _onSignalDrop(SignalDrop{signal, "executor", kUnsupportedByExecutor, missingCallDetail(call)});
  }
  return false;
}

// ========== The account of a venue stack ==========

void BacktestRunner::setVenueStack(VenueStack* stack, bool trackAccount)
{
  if (stack == nullptr)
  {
    setSimulatedExecutor(nullptr, nullptr);
    return;
  }
  if (trackAccount && stack->_account == nullptr)
  {
    throw std::invalid_argument(
        "setVenueStack: the stack has no account to keep; pass trackAccount = false "
        "(track_account=False in Python) to use its executor and fees alone");
  }
  setSimulatedExecutor(stack->_executor.get(), stack->_clock.get());
  if (trackAccount)
  {
    _account = stack->_account.get();
    _liquidation = stack->_liquidation.get();
    _funding = stack->_funding.get();
  }
}

std::optional<Volume> BacktestRunner::trackedEquity() const
{
  if (_account == nullptr)
  {
    return std::nullopt;
  }
  if (_account->marginMode() != MarginMode::Cross)
  {
    throw std::invalid_argument(
        "setVenueStack: a run keeps an account on cross margin only, and this one is on isolated "
        "margin; pass trackAccount = false (track_account=False in Python) to keep it by hand");
  }
  if (!std::ranges::all_of(_account->_positions, &LeveragedPosition::ofRun))
  {
    throw std::invalid_argument(
        "setVenueStack: the account holds a position that was opened by hand, and a run starts "
        "flat; close it, or pass trackAccount = false (track_account=False in Python) to keep the "
        "account by hand");
  }
  return _account->_beforeRun.value_or(_account->_equity);
}

void BacktestRunner::enterAccount()
{
  _live.reset();
  const std::optional<Volume> equity = trackedEquity();
  if (!equity)
  {
    return;
  }

  _startEquity = *equity;
  _account->_positions.clear();
  _account->_marks.clear();
  _account->_equity = _startEquity;
  _account->_beforeRun = _startEquity;
  _legs = 0;
  _checkDue = false;
  constexpr auto kNever = std::numeric_limits<int64_t>::max();
  _nextSettlementNs = _funding != nullptr ? std::numeric_limits<int64_t>::min() : kNever;

  BacktestConfig config = _config;
  config.initialCapital = _startEquity.toDouble();
  _live = std::make_unique<BacktestResult>(config);
  attachFeeSchedule(*_live);

  if (_liquidation != nullptr)
  {
    _startFund = _liquidation->_fundBeforeRun.value_or(_liquidation->_insuranceFund);
    _liquidation->_insuranceFund = _startFund;
    _liquidation->_fundBeforeRun = _startFund;
    _liquidation->_closedLegs.erase(_account);
    _liquidation->attachAccount(_account);
    _liquidation->_runAccount = _account;
    _liquidation->_runLiquidations = 0;
    _liquidation->_runDebt = Volume{};
    _engineExecutor = _liquidation->executor();
    _liquidation->setExecutor(&sim());
  }
  sim()._walkBar = [this](SymbolId symbol, Price price, int64_t atNs)
  { walkTo(symbol, price, atNs); };
  _accountRunning = true;
}

void BacktestRunner::leaveAccount(bool failed) noexcept
{
  if (!std::exchange(_accountRunning, false))
  {
    return;
  }
  sim()._walkBar = nullptr;
  if (_liquidation != nullptr)
  {
    _liquidation->_runAccount = nullptr;
    _liquidation->setExecutor(_engineExecutor);
  }
  for (LeveragedPosition& leg : _account->_positions)
  {
    leg.liquidationOrderId = 0;
    leg.ofRun = true;
  }
  if (failed)
  {
    // The next run does not carry on from one that broke off.
    _account->_beforeRun = _startEquity;
    if (_liquidation != nullptr)
    {
      _liquidation->_fundBeforeRun = _startFund;
    }
  }
}

void BacktestRunner::refuseHandWrites() const
{
  if (_account->_beforeRun && _account->_positions.size() == _legs)
  {
    return;
  }
  throw std::runtime_error(
      "the account of the venue stack was changed by hand while the run keeps it; leave it to the "
      "run, or pass trackAccount = false (track_account=False in Python) to setVenueStack and "
      "keep it by hand");
}

Price BacktestRunner::accountMark(SymbolId symbol) const
{
  const auto& pos = _live->getPosition(symbol);
  return pos.marked ? pos.mark : pos.lastFillPrice;
}

void BacktestRunner::setAccountMark(SymbolId symbol, Price price)
{
  auto& pos = _live->getPosition(symbol);
  if (price.raw() <= 0 || (pos.marked && pos.mark == price))
  {
    return;
  }
  pos.mark = price;
  pos.marked = true;
  if (!pos.quantity.isZero())
  {
    _account->setMark(symbol, price);
    _checkDue = true;
  }
}

bool BacktestRunner::bookEvent(const OrderEvent& ev)
{
  const bool traded =
      ev.status == OrderEventStatus::FILLED || ev.status == OrderEventStatus::PARTIALLY_FILLED;
  if (ev.order.id != sim()._runClosing && sim()._liquidationFills.contains(ev.order.id))
  {
    if (traded)
    {
      // It closed a position of its owner, not one of the run.
      const int64_t raw = ev.fillQty.raw();
      sim()._netPositionRaw[ev.order.symbol] -= ev.order.side == Side::BUY ? raw : -raw;
      _checkDue = true;
    }
    return false;
  }
  if (traded)
  {
    bookFill(sim().fills().back());
  }
  return true;
}

void BacktestRunner::bookFill(const Fill& fill)
{
  const size_t trades = _live->_trades.size();
  _live->recordFill(fill);

  const auto& pos = _live->getPosition(fill.symbol);
  auto& legs = _account->_positions;
  auto leg = std::ranges::lower_bound(legs, fill.symbol, {}, &LeveragedPosition::symbol);
  const bool held = leg != legs.end() && leg->symbol == fill.symbol;
  if (!pos.quantity.isZero())
  {
    if (!held)
    {
      leg = legs.insert(leg, {.accountId = _account->accountId(), .symbol = fill.symbol});
      ++_legs;
    }
    leg->quantity = pos.quantity;
    leg->entryPrice = pos.average.price;
    if (!held || !pos.marked)
    {
      _account->setMark(fill.symbol, accountMark(fill.symbol));
    }
  }
  else if (held)
  {
    legs.erase(leg);
    --_legs;
  }
  _account->_equity = _live->balance();
  if (_liquidation != nullptr && _live->_trades.size() > trades)
  {
    const TradeRecord& closed = _live->_trades.back();
    _liquidation->noteClosedLeg(*_account, closed.symbol, closed.side == Side::BUY,
                                closed.pnl.toDouble());
  }
  _checkDue = true;
}

void BacktestRunner::payFunding(int64_t untilNs)
{
  if (_nextSettlementNs > untilNs)
  {
    return;
  }
  if (_nextSettlementNs != std::numeric_limits<int64_t>::min())
  {
    while (_nextSettlementNs <= untilNs && !_account->_positions.empty())
    {
      for (const LeveragedPosition& leg : _account->_positions)
      {
        payFunding(leg.symbol, _nextSettlementNs);
      }
      _nextSettlementNs = _funding->nextSettlementAfter(_nextSettlementNs);
    }
  }
  _nextSettlementNs = std::max(_nextSettlementNs, _funding->nextSettlementAfter(untilNs));
}

void BacktestRunner::payFunding(SymbolId symbol, int64_t atNs)
{
  const double rate = _funding->rateFor(symbol, atNs);
  const double quantity = _live->getPosition(symbol).quantity.toDouble();
  if (rate == 0.0 || quantity == 0.0)
  {
    return;
  }
  const double mark = accountMark(symbol).toDouble();
  _live->recordFunding({.timestampNs = UnixNanos::fromRaw(atNs),
                        .symbol = symbol,
                        .rate = rate,
                        .markPrice = mark,
                        .positionSigned = quantity,
                        .amount = -quantity * mark * rate});
  _account->_equity = _live->balance();
  _checkDue = true;
}

void BacktestRunner::openRecord()
{
  refuseHandWrites();
  payFunding(_clock.nowNs().raw());
}

void BacktestRunner::finishAccount()
{
  if (_accountRunning)
  {
    refuseHandWrites();
    closeRecord();
  }
}

void BacktestRunner::closeRecord(SymbolId symbol)
{
  if (_checkDue || sim()._runClosing != 0)
  {
    checkAccount(symbol);
  }
}

void BacktestRunner::closeRecord()
{
  if (!_live->fills().empty())
  {
    closeRecord(_live->fills().back().symbol);
  }
}

bool BacktestRunner::engineHoldsOthers() const
{
  return _liquidation != nullptr &&
         (_liquidation->_accounts.size() > 1 || !_liquidation->_positions.empty());
}

bool BacktestRunner::farFromWater(const Account& account, Price a, Price b) const
{
  const auto& legs = account._positions;
  if (legs.size() != 1 || a.raw() <= 0 || b.raw() <= 0)
  {
    return false;
  }
  const double quantity = legs.front().quantity.toDouble();
  const double most = std::abs(quantity) * std::max(a, b).toDouble();
  // The highest rate of all tiers the leg can be in on the way. With one rate
  // the headroom is a straight line, lowest at one of the ends.
  double rate = 0.0;
  for (const auto& tier : _liquidation->tiers())
  {
    if (rate > 0.0 && tier.minNotional > most * 1.000001)
    {
      break;
    }
    rate = std::max(rate, tier.mmFraction);
  }
  const double entry = legs.front().entryPrice.toDouble();
  const double equity = account._equity.toDouble();
  const auto headroomAt = [&](Price price)
  {
    const double at = price.toDouble();
    return equity + quantity * (at - entry) - std::abs(quantity) * at * rate;
  };
  // Far more than the exact sums can differ from these by rounding.
  const double margin = 0.01 + 0.000001 * (most + std::abs(quantity) * entry + std::abs(equity));
  return std::min(headroomAt(a), headroomAt(b)) > margin;
}

bool BacktestRunner::underWater(const Account& account) const
{
  if (account._positions.size() == 1)
  {
    const Price mark = account.markFor(account._positions.front().symbol);
    if (farFromWater(account, mark, mark))
    {
      return false;
    }
  }
  const double notional = account.marginNotional().toDouble();
  return account.crossHeadroom(_liquidation->mmFractionFor(notional)).raw() < 0;
}

void BacktestRunner::checkAccount(SymbolId symbol)
{
  refuseHandWrites();
  if (_liquidation == nullptr)
  {
    _checkDue = false;
    return;
  }
  if (!venueSends(&VenueAvailability::isUp))
  {
    return;
  }
  if (sim()._runClosing == 0 && !underWater(*_account) && !engineHoldsOthers())
  {
    if (std::exchange(_checkDue, false))
    {
      _liquidation->_closedLegs.erase(_account);
    }
    return;
  }

  if (accountMark(symbol).raw() <= 0 && !_live->fills().empty())
  {
    symbol = _live->fills().back().symbol;
  }
  const Price mark = accountMark(symbol);
  const uint64_t deleveraged = _liquidation->adlCloseoutsCount();
  _liquidation->setExecutor(&sim());
  _liquidation->onMark(symbol, mark.toDouble());
  if (!_account->_beforeRun && _liquidation->adlCloseoutsCount() > deleveraged)
  {
    throw std::runtime_error(
        "auto-deleveraging closed a position of the run to pay for another account, and a run "
        "that keeps its account cannot book that; switch it off with setAdlEnabled(false), or "
        "pass trackAccount = false (track_account=False in Python) to setVenueStack");
  }
  if (_liquidation->markImpactModel() != LiquidationEngine::MarkImpactModel::None)
  {
    _account->setMark(symbol, mark);
  }
  _live->_liquidations = _liquidation->_runLiquidations;
  if (const Volume debt = std::exchange(_liquidation->_runDebt, {}); debt.raw() != 0)
  {
    _live->recordCoveredLoss(debt);
  }
  _checkDue = underWater(*_account);
}

void BacktestRunner::openMoment(std::span<const BarEvent> bars)
{
  refuseHandWrites();
  const int64_t endNs = _clock.nowNs().raw();
  if (_nextSettlementNs == std::numeric_limits<int64_t>::min())
  {
    // Nothing is held before the first bars, so nothing is settled before one
    // of them starts.
    int64_t firstNs = std::max<int64_t>(endNs - 1, 0);
    for (const BarEvent& ev : bars)
    {
      const int64_t startNs = barStart(ev, endNs);
      firstNs = startNs > 0 ? std::min(firstNs, startNs) : firstNs;
    }
    _nextSettlementNs = _funding->nextSettlementAfter(firstNs);
  }
  // What a position owes before the open of its bar, at the last mark. A
  // moment inside the bar is settled at the open, by settleInsideBar().
  for (int64_t atNs = _nextSettlementNs; atNs < endNs && !_account->_positions.empty();
       atNs = _funding->nextSettlementAfter(atNs))
  {
    for (const LeveragedPosition& leg : _account->_positions)
    {
      const auto bar = std::ranges::find(bars, leg.symbol, &BarEvent::symbol);
      if (bar == bars.end() || barStart(*bar, endNs) >= atNs)
      {
        payFunding(leg.symbol, atNs);
      }
    }
  }
}

void BacktestRunner::openBar(const BarEvent& ev)
{
  _barStartNs = barStart(ev, _clock.nowNs().raw());
  _walkedTo.reset();
  setAccountMark(ev.symbol, ev.bar.open);
}

void BacktestRunner::closeBar(const BarEvent& ev)
{
  if (!_walkedTo)
  {
    // An outage hid the bar, or bars before it cover a part of it.
    settleInsideBar(ev.symbol);
  }
  setAccountMark(ev.symbol, ev.bar.close);
}

void BacktestRunner::closeMoment(std::span<const BarEvent> bars)
{
  const auto check = [&]
  {
    // One look is enough for the run's account, the positions of others need
    // the price of each symbol.
    const bool each = _checkDue && engineHoldsOthers();
    for (const BarEvent& ev : bars)
    {
      _checkDue |= each;
      closeRecord(ev.symbol);
    }
  };
  check();
  const int64_t endNs = _clock.nowNs().raw();
  if (_nextSettlementNs > endNs)
  {
    return;
  }
  const size_t payments = _live->fundingPayments().size();
  if (_funding->nextSettlementAfter(endNs - 1) == endNs)
  {
    for (const LeveragedPosition& leg : _account->_positions)
    {
      payFunding(leg.symbol, endNs);
    }
  }
  _nextSettlementNs = _funding->nextSettlementAfter(endNs);
  if (_live->fundingPayments().size() > payments)
  {
    check();
  }
}

void BacktestRunner::settleInsideBar(SymbolId symbol)
{
  const int64_t endNs = _clock.nowNs().raw();
  if (_nextSettlementNs >= endNs)
  {
    return;
  }
  for (int64_t atNs = std::max(_nextSettlementNs, _funding->nextSettlementAfter(_barStartNs));
       atNs < endNs; atNs = _funding->nextSettlementAfter(atNs))
  {
    payFunding(symbol, atNs);
  }
}

void BacktestRunner::walkTo(SymbolId symbol, Price target, int64_t atNs)
{
  // On the way the marks of the other symbols are not known, so an account that
  // holds one of them is looked at when all bars of the moment are walked.
  const auto alone = [&]
  {
    const auto& legs = _account->_positions;
    return legs.empty() || (legs.size() == 1 && legs.front().symbol == symbol);
  };
  const uint64_t run = sim()._run;
  const auto check = [&]
  {
    if (alone())
    {
      closeRecord(symbol);
      sim().leaveIfOver(run);
    }
  };
  const auto step = [&](Price price)
  {
    setAccountMark(symbol, price);
    sim().stepBarPrice(symbol, price, atNs);
    _walkedTo = price;
    check();
  };
  if (!_walkedTo)
  {
    step(target);
    settleInsideBar(symbol);
    return;
  }
  // A strategy that answers every closing with an order must not keep the price
  // where it is for ever.
  const auto turnsAtAPrice = [&]
  { return 2 * (sim()._pending_orders.size() + sim()._conditional_orders.size()) + 64; };
  std::vector<Order> limits;
  Price turnsAt = *_walkedTo;
  size_t turns = turnsAtAPrice();
  while (alone())
  {
    if (*_walkedTo != turnsAt)
    {
      turnsAt = *_walkedTo;
      turns = turnsAtAPrice();
    }
    if (turns-- == 0)
    {
      break;
    }
    if (_checkDue)
    {
      // Something traded or the price moved, both to where the path is now.
      check();
      if (sim()._runClosing != 0)
      {
        break;
      }
      continue;
    }
    const auto sink = nextSink(symbol, *_walkedTo, target, limits);
    if (!sink)
    {
      break;
    }
    if (sink->before != *_walkedTo)
    {
      step(sink->before);
      continue;
    }
    const Price price = sink->limit != nullptr ? sink->limit->price : sink->price;
    sim().setBarMarketState(symbol, price);
    setAccountMark(symbol, price);
    _walkedTo = price;
    if (sink->limit != nullptr)
    {
      const int64_t beyond = sink->limit->side == Side::BUY ? -1 : 1;
      sim().fillCrossed({sink->limit->id}, Price::fromRaw(price.raw() + beyond));
    }
  }
  step(target);
}

std::optional<BacktestRunner::Sink> BacktestRunner::nextSink(SymbolId symbol, Price from,
                                                             Price target,
                                                             std::vector<Order>& limits)
{
  if (_liquidation == nullptr || from == target || sim()._runClosing != 0)
  {
    return std::nullopt;
  }
  limits = sim().limitsBefore(symbol, from, target);
  if (limits.empty() && (_account->_positions.empty() || farFromWater(*_account, from, target)))
  {
    return std::nullopt;
  }

  // The prices on the way by number: 0 is `from`, then every whole tick, and
  // `target` is the last.
  const bool down = target < from;
  const int64_t tick = std::max<int64_t>(sim().orderTickRaw(symbol), 1);
  const int64_t firstTick = down ? (from.raw() - 1) / tick : from.raw() / tick + 1;
  const int64_t lastTick = down ? target.raw() / tick + 1 : (target.raw() - 1) / tick;
  const int64_t last = std::max<int64_t>(down ? firstTick - lastTick : lastTick - firstTick, -1) + 2;
  const auto priceAt = [&](int64_t number)
  {
    if (number == 0 || number == last)
    {
      return number == 0 ? from : target;
    }
    return Price::fromRaw((down ? firstTick - number + 1 : firstTick + number - 1) * tick);
  };
  const auto numberOf = [&](Price price)
  {
    if (price == from)
    {
      return int64_t{0};
    }
    const int64_t whole = price.raw() / tick;
    return down ? firstTick - whole + 1 : whole + (price.raw() % tick != 0) - firstTick + 1;
  };

  auto pos = _live->getPosition(symbol);
  _planned._positions.assign(1, {.symbol = symbol});
  _planned._equity = _account->_equity;
  LeveragedPosition& leg = _planned._positions.front();
  const auto tierAt = [&](int64_t number)
  {
    _planned.setMark(symbol, priceAt(number));
    return _liquidation->mmFractionFor(_planned.marginNotional().toDouble());
  };
  const auto sinksAt = [&](int64_t number)
  {
    _planned.setMark(symbol, priceAt(number));
    return underWater(_planned);
  };
  // The first number in (low, high] that `is` holds for, when it holds for high
  // and not for low.
  const auto firstWhere = [](int64_t low, int64_t high, const auto& is)
  {
    while (high - low > 1)
    {
      const int64_t middle = low + (high - low) / 2;
      (is(middle) ? high : low) = middle;
    }
    return high;
  };
  // The first price in (low, high] under water, 0 when there is none. Between
  // two margin tiers the headroom moves one way.
  const auto firstSink = [&](int64_t low, int64_t high) -> int64_t
  {
    leg.quantity = pos.quantity;
    leg.entryPrice = pos.average.price;
    while (low < high)
    {
      ++low;
      if (sinksAt(low))
      {
        return low;
      }
      const double tier = tierAt(low);
      int64_t end = high;
      if (tierAt(high) != tier)
      {
        end = firstWhere(low, high, [&](int64_t number)
                         { return tierAt(number) != tier; }) -
              1;
      }
      if (sinksAt(end))
      {
        return firstWhere(low, end, sinksAt);
      }
      low = end;
    }
    return 0;
  };
  const auto sinkAt = [&](int64_t number, bool byLimit) -> Sink
  {
    Sink sink{.before = priceAt(std::max<int64_t>(number - 1, 0)), .price = priceAt(number)};
    // From the price before it, the limit orders on this side of the sink go
    // first, one at a time.
    if (sink.before == from && !limits.empty() && (byLimit || limits.front().price == from))
    {
      sink.limit = &limits.front();
    }
    return sink;
  };

  int64_t reached = 0;
  for (const Order& order : limits)
  {
    const int64_t number = numberOf(order.price);
    if (const int64_t sink = firstSink(reached, number); sink != 0)
    {
      return sinkAt(sink, false);
    }
    const Quantity quantity = Quantity::fromRaw(sim().tradableAtOnceRaw(order));
    const bool buys = order.side == Side::BUY;
    const int64_t heldRaw = buys ? -pos.quantity.raw() : pos.quantity.raw();
    _live->requireFillFits(
        pos, {.side = order.side, .price = order.price, .quantity = quantity, .isMaker = true});
    if (heldRaw > 0)
    {
      _planned._equity += pos.average.close(Quantity::fromRaw(heldRaw),
                                            Quantity::fromRaw(std::min(heldRaw, quantity.raw())),
                                            order.price, /*isLong=*/!buys);
    }
    _planned._equity = _planned._equity -
                       _live->feeOf(order.price, quantity, /*isMaker=*/true, _clock.nowNs());
    BacktestResult::updatePosition(pos, order.side, quantity, order.price, _clock.nowNs());
    leg.quantity = pos.quantity;
    leg.entryPrice = pos.average.price;
    if (sinksAt(number))
    {
      return sinkAt(number, true);
    }
    reached = number;
  }
  if (const int64_t sink = firstSink(reached, last); sink != 0)
  {
    return sinkAt(sink, false);
  }
  return std::nullopt;
}

// Pre-trade gates. Returns nullopt if the order should pass through, and why
// not if any gate rejected it. Which signals are not asked about is the
// rule the runner and the live engine share: passesPreTradeGatesUnasked, and
// modifyPassesPreTradeGatesUnasked for a Modify, which its case in onSignal
// asks before it comes here.
std::optional<std::string> BacktestRunner::preTradeRefusal(const Order& order,
                                                           const Signal& signal)
{
  if (passesPreTradeGatesUnasked(signal))
  {
    return std::nullopt;
  }
  const auto dropped = [this, &signal](std::string_view gate, std::string_view token,
                                       std::string_view detail = {})
  {
    if (_onSignalDrop)
    {
      _onSignalDrop(SignalDrop{signal, gate, token, detail});
    }
    return refusalReason(token, detail);
  };
  if (_killSwitch != nullptr)
  {
    // Engine contract: check(order) may flip state; isTriggered()
    // reads the current state. Call check first so a per-order rule
    // (e.g. "trip if cumulative loss > X") gets evaluated for this
    // order before we read the trigger.
    _killSwitch->check(order);
    if (_killSwitch->isTriggered())
    {
      return dropped("kill switch", "kill_switch");
    }
  }
  if (_orderValidator != nullptr)
  {
    std::string reason;
    if (!_orderValidator->validate(order, reason))
    {
      return dropped("order validator", "order_validator", reason);
    }
  }
  if (_riskManager != nullptr && !_riskManager->allow(order))
  {
    return dropped("risk manager", "risk_manager");
  }
  return std::nullopt;
}

void BacktestRunner::answer(OrderEvent event)
{
  event.exchangeTsNs = _clock.nowNs();
  if (event.status == OrderEventStatus::REJECTED)
  {
    event.timestamps.rejectedAtNs = event.exchangeTsNs;
  }
  _refused.add(std::move(event));
}

void BacktestRunner::tellRefused()
{
  if (!_refused.empty())
  {
    _refused.handOver(
        [this](const OrderEvent& event)
        {
          // An answer of the strategy's own side is on no way.
          _link ? hear(event) : onExecutorEvent(event);
        });
  }
}

void BacktestRunner::onSignal(const Signal& signal)
{
  ++_signalCount;
  _signalEmitted = true;

  // Route to custom executor if attached, else to the built-in simulator.
  IOrderExecutor& exec = _customExecutor != nullptr ? *_customExecutor
                         : _link                    ? static_cast<IOrderExecutor&>(*_link)
                                                    : static_cast<IOrderExecutor&>(sim());

  switch (signal.type)
  {
    case SignalType::Market:
    case SignalType::Limit:
    case SignalType::StopMarket:
    case SignalType::StopLimit:
    case SignalType::TakeProfitMarket:
    case SignalType::TakeProfitLimit:
    case SignalType::TrailingStop:
    {
      Order order = signalToOrder(signal);
      if (auto reason = preTradeRefusal(order, signal))
      {
        answer(refusedPlacement(order, std::move(*reason)));
        return;
      }
      _sentOrders.emplace_back(order.id, order.symbol);
      // A market order never rests, so there is nothing of it to modify.
      if (_customExecutor != nullptr && order.type != OrderType::MARKET)
      {
        _customOrders[order.id] = order;
      }
      exec.submitOrder(order);
      break;
    }
    case SignalType::Cancel:
      // Cancel / CancelAll never reach the gate: see
      // passesPreTradeGatesUnasked.
      if (!canTake(exec, ExecutorCall::Cancel, signal))
      {
        return;
      }
      _customOrders.erase(signal.orderId);
      exec.cancelOrder(signal.orderId);
      break;
    case SignalType::CancelAll:
    {
      const bool oneByOne = !exec.implements(ExecutorCall::CancelAll);
      if (oneByOne && !canTake(exec, ExecutorCall::Cancel, signal))
      {
        return;
      }
      std::vector<OrderId> ids;
      // order: not observable -- the ids are sorted below
      std::erase_if(_customOrders,
                    [&](const auto& entry)
                    {
                      const bool ours = entry.second.symbol == signal.symbol;
                      if (ours && oneByOne)
                      {
                        ids.push_back(entry.first);
                      }
                      return ours;
                    });
      if (!oneByOne)
      {
        exec.cancelAllOrders(signal.symbol);
        break;
      }
      std::ranges::sort(ids);
      for (const OrderId id : ids)
      {
        exec.cancelOrder(id);
      }
      break;
    }
    case SignalType::Modify:
    {
      const std::optional<Order> onRecord = orderOnRecord(signal.orderId);
      Order newOrder = modifiedOrder(signal, onRecord);
      if (onRecord && !modifyPassesPreTradeGatesUnasked(signal, atWork(*onRecord, signal)))
      {
        Signal named = signal;
        named.symbol = onRecord->symbol;
        named.side = onRecord->side;
        if (auto reason = preTradeRefusal(newOrder, named))
        {
          answer(refusedChange(*onRecord, newOrder, std::move(*reason)));
          return;
        }
        // A gate is host code: it may have had the order cancelled.
        if (!orderOnRecord(signal.orderId))
        {
          newOrder = modifiedOrder(signal, std::nullopt);
        }
      }
      if (!canTake(exec, ExecutorCall::Replace, signal))
      {
        if (onRecord)
        {
          answer(refusedChange(*onRecord, newOrder, refusalReason(kUnsupportedByExecutor)));
        }
        return;
      }
      if (const auto it = _customOrders.find(signal.orderId); it != _customOrders.end())
      {
        it->second = newOrder;
      }
      exec.replaceOrder(signal.orderId, newOrder);
      break;
    }
    case SignalType::OCO:
    {
      // OCO creates two linked limit orders. The signal carries the second
      // one's price in triggerPrice; neither leg has a trigger.
      Order order1 = signalToOrder(signal);
      order1.type = OrderType::LIMIT;
      order1.price = signal.price;
      order1.triggerPrice = Price{};

      Order order2{.id = _nextOrderId++,
                   .side = signal.side,
                   .price = signal.triggerPrice,
                   .quantity = signal.quantity,
                   .type = OrderType::LIMIT,
                   .symbol = signal.symbol,
                   .timeInForce = signal.timeInForce,
                   .flags = {.reduceOnly = signal.reduceOnly, .postOnly = signal.postOnly}};

      // Both legs of an OCO need to pass; rejecting either drops the pair.
      auto reason = preTradeRefusal(order1, signal);
      if (!reason)
      {
        reason = preTradeRefusal(order2, signal);
      }
      if (!reason && !canTake(exec, ExecutorCall::SubmitOco, signal))
      {
        reason = refusalReason(kUnsupportedByExecutor);
      }
      if (reason)
      {
        answer(refusedPlacement(order1, std::move(*reason)));
        return;
      }
      _sentOrders.emplace_back(order1.id, order1.symbol);
      _sentOrders.emplace_back(order2.id, order2.symbol);
      if (_customExecutor != nullptr)
      {
        _customOrders[order1.id] = order1;
        _customOrders[order2.id] = order2;
      }
      OCOParams params{.order1 = order1, .order2 = order2};
      exec.submitOCO(params);
      break;
    }
    case SignalType::ProvideLiquidity:
    case SignalType::WithdrawLiquidity:
      // DEX/AMM liquidity ops are executed by the on-chain connector, not
      // the backtest CEX execution path.
      break;
  }
}

std::optional<Order> BacktestRunner::orderOnRecord(OrderId id) const
{
  if (_customExecutor != nullptr)
  {
    const auto it = _customOrders.find(id);
    return it == _customOrders.end() ? std::nullopt : std::optional<Order>{it->second};
  }
  return _link ? _link->orderAsRequested(id) : sim().orderAsRequested(id);
}

OrderAtWork BacktestRunner::atWork(const Order& order, const Signal& sig) const
{
  Price price = workingPrice(order);
  if (_customExecutor == nullptr && order.type == OrderType::TRAILING_STOP &&
      sig.newPrice.isZero())
  {
    // A replacement that names no trigger leaves it where the simulator has it.
    price = sig.newPrice;
  }
  return {.price = price,
          .quantity = order.quantity,
          .filled = order.filledQuantity,
          .reduceOnly = order.flags.reduceOnly != 0};
}

std::optional<SymbolId> BacktestRunner::symbolOfSent(OrderId id)
{
  for (const auto& [sent, symbol] : _sentOrders)
  {
    _orderSymbols[sent] = symbol;
  }
  _sentOrders.clear();
  const auto it = _orderSymbols.find(id);
  return it == _orderSymbols.end() ? std::nullopt : std::optional{it->second};
}

Order BacktestRunner::modifiedOrder(const Signal& sig, const std::optional<Order>& onRecord)
{
  // An id nobody holds still goes to the executor under that id, so a custom
  // executor sees the request and the built-in one finds nothing to replace.
  Order order = onRecord.value_or(Order{.id = sig.orderId, .symbol = sig.symbol});
  // An order that already finished is no longer anywhere to copy from. Its
  // symbol still routes the executor's refusal back to the strategy.
  if (order.symbol == SymbolId{})
  {
    order.symbol = symbolOfSent(sig.orderId).value_or(SymbolId{});
  }
  applyModify(order, sig.newPrice, sig.newQuantity);
  return order;
}

Order BacktestRunner::signalToOrder(const Signal& sig)
{
  Order order = orderFromSignal(sig);
  if (order.id == 0)
  {
    order.id = _nextOrderId++;
  }
  return order;
}

}  // namespace lrvx

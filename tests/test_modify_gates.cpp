/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A Modify can add risk: it can grow a resting order or move it through the
// market. One that surely takes risk away passes the pre-trade gates unasked;
// every other one is put to them as the order it would become. The rule is the
// same on the synchronous runner, the live engine and the backtest runner, so
// most cases below run on all of them.

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/backtest/venue_availability.h"
#include "lrvx/common.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/execution/order.h"
#include "lrvx/killswitch/abstract_killswitch.h"
#include "lrvx/live/live_engine.h"
#include "lrvx/live/runner.h"
#include "lrvx/replay/ohlcv_replay_source.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/strategy/signal.h"
#include "lrvx/strategy/signal_order.h"
#include "lrvx/strategy/signal_refusal.h"
#include "lrvx/strategy/strategy.h"
#include "lrvx/validation/abstract_order_validator.h"

#include "support/live_host_parts.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using lrvx::ExecutionFlags;
using lrvx::Order;
using lrvx::OrderEvent;
using lrvx::OrderId;
using lrvx::OrderType;
using lrvx::Price;
using lrvx::Quantity;
using lrvx::Side;
using lrvx::Signal;
using lrvx::SignalType;
using lrvx::SymbolId;

constexpr Side kBuy = Side::BUY;
constexpr Side kSell = Side::SELL;
constexpr double kMarket = 100.0;

int64_t raw(double v)
{
  return Price::fromDouble(v).raw();
}

enum class Host
{
  SyncRunner,
  LiveEngine,
  Simulator,
  CustomExecutor,
};

bool isLive(Host host)
{
  return host == Host::SyncRunner || host == Host::LiveEngine;
}

std::string nameOf(Host host)
{
  switch (host)
  {
    case Host::SyncRunner:
      return "Runner";
    case Host::LiveEngine:
      return "LiveEngine";
    case Host::Simulator:
      return "BacktestSimulator";
    case Host::CustomExecutor:
      return "BacktestCustomExecutor";
  }
  return "";
}

enum class Kind
{
  Limit,
  StopMarket,
  StopLimit,
  TakeProfitMarket,
  TakeProfitLimit,
  Trailing,
  TrailingPercent,
};

std::string nameOf(Kind kind)
{
  const char* names[] = {"Limit", "StopMarket", "StopLimit", "TakeProfitMarket",
                         "TakeProfitLimit", "Trailing", "TrailingPercent"};
  return names[static_cast<size_t>(kind)];
}

// An order's terms, in the fields a gate and an executor read them from.
struct Terms
{
  SignalType signalType{};
  OrderType orderType{};
  double price{0};
  double trigger{0};
  double offset{0};
  int32_t bps{0};
  bool worksAtTrigger{false};
  lrvx::TimeInForce tif{lrvx::TimeInForce::GTC};
  ExecutionFlags flags{};

  double workingPrice() const { return worksAtTrigger ? trigger : price; }
  Terms movedTo(double newPrice) const
  {
    Terms t = *this;
    (worksAtTrigger ? t.trigger : t.price) = newPrice;
    return t;
  }
};

// Every order here waits: none is marketable or triggered at kMarket, nor
// after a move of 1 either way. A trailing stop is placed with a distance and
// no trigger, so its trigger on record is 0.
Terms termsOf(Kind kind, Side side)
{
  // Towards the side an order of this side rests on: below the market for a
  // buy, above it for a sell.
  const double away = side == kBuy ? -1.0 : 1.0;
  switch (kind)
  {
    case Kind::Limit:
      return {SignalType::Limit, OrderType::LIMIT, kMarket + away * 10};
    case Kind::StopMarket:
      return {SignalType::StopMarket, OrderType::STOP_MARKET, 0, kMarket - away * 10, 0, 0,
              true};
    case Kind::StopLimit:
      return {SignalType::StopLimit, OrderType::STOP_LIMIT, kMarket - away * 12,
              kMarket - away * 10};
    case Kind::TakeProfitMarket:
      return {SignalType::TakeProfitMarket, OrderType::TAKE_PROFIT_MARKET, 0,
              kMarket + away * 10, 0, 0, true};
    case Kind::TakeProfitLimit:
      return {SignalType::TakeProfitLimit, OrderType::TAKE_PROFIT_LIMIT,
              kMarket + away * 8, kMarket + away * 10};
    case Kind::Trailing:
      return {SignalType::TrailingStop, OrderType::TRAILING_STOP, 0, 0, 5, 0, true};
    case Kind::TrailingPercent:
      return {SignalType::TrailingStop, OrderType::TRAILING_STOP, 0, 0, 0, 500, true};
  }
  return {};
}

enum class Move
{
  Same,
  Better,
  Worse,
};

// Better for the order's owner is a cheaper buy or a dearer sell.
double moved(Kind kind, Side side, Move move)
{
  const double from = termsOf(kind, side).workingPrice();
  if (move == Move::Same)
  {
    return from;
  }
  const double better = side == kBuy ? -1.0 : 1.0;
  const double step = move == Move::Better ? better : -better;
  if (kind == Kind::Trailing || kind == Kind::TrailingPercent)
  {
    return kMarket + (side == kBuy ? 5.0 : -5.0) + step;
  }
  return from + step;
}

std::string text(const ExecutionFlags& f)
{
  std::ostringstream out;
  out << "reduce_only:" << int{f.reduceOnly} << ",close_position:" << int{f.closePosition}
      << ",post_only:" << int{f.postOnly} << ",hold_side:" << int{f.holdSide};
  return out.str();
}

std::string text(const Signal& s)
{
  std::ostringstream out;
  out << "id=" << s.orderId << " symbol=" << s.symbol << " side=" << static_cast<int>(s.side)
      << " type=" << static_cast<int>(s.type) << " price=" << s.price.toDouble()
      << " qty=" << s.quantity.toDouble() << " trigger=" << s.triggerPrice.toDouble()
      << " offset=" << s.trailingOffset.toDouble() << " bps=" << s.trailingCallbackRate
      << " new_price=" << s.newPrice.toDouble() << " new_qty=" << s.newQuantity.toDouble()
      << " range=" << s.priceLower.toDouble() << ".." << s.priceUpper.toDouble()
      << " liquidity=" << s.liquidity.toDouble() << " tif=" << static_cast<int>(s.timeInForce)
      << " flags=" << text(ExecutionFlags{.reduceOnly = s.reduceOnly, .postOnly = s.postOnly});
  return out.str();
}

std::string text(const Order& o)
{
  std::ostringstream out;
  out << "id=" << o.id << " symbol=" << o.symbol << " side=" << static_cast<int>(o.side)
      << " type=" << static_cast<int>(o.type) << " price=" << o.price.raw()
      << " qty=" << o.quantity.raw() << " filled=" << o.filledQuantity.raw()
      << " trigger=" << o.triggerPrice.raw() << " offset=" << o.trailingOffset.raw()
      << " tif=" << static_cast<int>(o.timeInForce) << " flags=" << text(o.flags);
  return out.str();
}

// The signal a gate is asked about for an order on these terms, new or
// modified: a modified order is described like a new one.
std::string gateView(const Terms& t, uint64_t id, SymbolId symbol, Side side, double qty)
{
  return text(Signal{.type = t.signalType,
                     .symbol = symbol,
                     .side = side,
                     .price = Price::fromDouble(t.price),
                     .quantity = Quantity::fromDouble(qty),
                     .orderId = id,
                     .triggerPrice = Price::fromDouble(t.trigger),
                     .trailingOffset = Price::fromDouble(t.offset),
                     .trailingCallbackRate = t.bps,
                     .timeInForce = t.tif,
                     .reduceOnly = t.flags.reduceOnly != 0,
                     .postOnly = t.flags.postOnly != 0});
}

std::string replacement(const Terms& t, uint64_t id, SymbolId symbol, Side side, double qty)
{
  return text(Order{.id = id,
                    .side = side,
                    .price = Price::fromDouble(t.price),
                    .quantity = Quantity::fromDouble(qty),
                    .type = t.orderType,
                    .symbol = symbol,
                    .timeInForce = t.tif,
                    .flags = t.flags,
                    .triggerPrice = Price::fromDouble(t.trigger),
                    .trailingOffset = Price::fromDouble(t.offset)});
}

// What a gate answers about a signal; empty for no gate.
using Ask = std::function<bool(const Signal&)>;

// Three gates that keep what they were asked, in the order they were asked:
// 'k' kill switch, 'v' order validator, 'r' risk manager. The one named by
// `refusing` says no.
struct Gates
{
  std::string asked;
  std::vector<std::string> saw;
  char refusing{0};

  Ask gate(char name)
  {
    return [this, name](const Signal& s)
    {
      asked += name;
      saw.push_back(text(s));
      return refusing != name;
    };
  }
};

// A backtest asks its gates about an order. They are shown to the test as the
// signal that would place it, which is what a live gate is asked about.
class BacktestKillSwitch : public lrvx::IKillSwitch
{
 public:
  explicit BacktestKillSwitch(Ask ask) : _ask(std::move(ask)) {}
  void check(const Order& order) override
  {
    if (!_ask(lrvx::signalFromOrder(order)))
    {
      _triggered = true;
    }
  }
  void trigger(const std::string&) override { _triggered = true; }
  bool isTriggered() const override { return _triggered; }
  std::string reason() const override { return {}; }

 private:
  Ask _ask;
  bool _triggered{false};
};

class BacktestValidator : public lrvx::IOrderValidator
{
 public:
  explicit BacktestValidator(Ask ask) : _ask(std::move(ask)) {}
  bool validate(const Order& order, std::string&) const override
  {
    return _ask(lrvx::signalFromOrder(order));
  }

 private:
  Ask _ask;
};

class BacktestRiskManager : public lrvx::IRiskManager
{
 public:
  explicit BacktestRiskManager(Ask ask) : _ask(std::move(ask)) {}
  bool allow(const Order& order) const override { return _ask(lrvx::signalFromOrder(order)); }

 private:
  Ask _ask;
};

const char* gateName(char gate)
{
  return gate == 'k' ? "kill switch" : gate == 'v' ? "order validator"
                                                   : "risk manager";
}

const char* gateToken(char gate)
{
  return gate == 'k' ? "kill_switch" : gate == 'v' ? "order_validator"
                                                   : "risk_manager";
}

// What an executor was sent.
struct FakeExecutor
{
  std::vector<Order> submitted;
  std::vector<Order> replaced;
  std::vector<uint64_t> replacedIds;
  std::vector<int32_t> replacedBps;
};

class RecordingPort : public lrvx::IOrderExecutor
{
 public:
  explicit RecordingPort(FakeExecutor& to) : _to(to) {}
  void submitOrder(const Order& order) override { _to.submitted.push_back(order); }
  void submitOCO(const lrvx::OCOParams& oco) override
  {
    _to.submitted.push_back(oco.order1);
    _to.submitted.push_back(oco.order2);
  }
  void replaceOrder(OrderId id, const Order& order) override
  {
    _to.replacedIds.push_back(id);
    _to.replaced.push_back(order);
    _to.replacedBps.push_back(order.trailingCallbackRate);
  }

 private:
  FakeExecutor& _to;
};

// Why the last signal emitted on this thread was dropped; empty when it was not.
thread_local std::string lastRefusal;

// What one Modify did, everywhere it could have shown.
struct Outcome
{
  std::string asked;
  std::vector<std::string> saw;
  std::vector<std::string> replaced;
  size_t onSignal{0};
  size_t pnl{0};
  size_t stored{0};
  std::string error;

  std::string describe() const
  {
    std::ostringstream out;
    out << "  gates asked: '" << asked << "'\n";
    for (const auto& s : saw)
    {
      out << "    saw " << s << "\n";
    }
    out << "  replacements: " << replaced.size() << "\n";
    for (const auto& r : replaced)
    {
      out << "    " << r << "\n";
    }
    out << "  on_signal " << onSignal << ", pnl " << pnl << ", storage " << stored << "\n"
        << "  refused: '" << error << "'";
    return out.str();
  }
};

// One host with its strategies, gates and executor. The strategies trade
// symbols whose ids are neither 0 nor 1, so a default symbol cannot pass for
// the real one.
class Bench
{
  // Hands what its strategy hears to the hooks of the bench.
  class BenchStrategy : public lrvx::Strategy
  {
   public:
    BenchStrategy(Bench& bench, lrvx::SubscriberId id, SymbolId symbol)
        : Strategy(id, symbol, bench.registry), _bench(bench)
    {
    }
    using Strategy::position;

   protected:
    void onSymbolTrade(lrvx::SymbolContext&, const lrvx::TradeEvent&) override
    {
      if (_bench.tradeHook)
      {
        _bench.tradeHook();
      }
    }
    void onSymbolBar(lrvx::SymbolContext&, const lrvx::BarEvent&) override
    {
      if (_bench.barHook)
      {
        _bench.barHook();
      }
    }
    void onSymbolFill(lrvx::SymbolContext&, const OrderEvent& ev) override
    {
      if (_bench.fillHook)
      {
        _bench.fillHook(ev);
      }
    }

   private:
    Bench& _bench;
  };

  class SimulatorEvents : public lrvx::IOrderExecutionListener
  {
   public:
    explicit SimulatorEvents(Bench& bench) : IOrderExecutionListener(1), _bench(bench) {}
    void onOrderAccepted(const Order& order) override { _bench.simAccepted.push_back(order); }
    void onOrderFilled(const Order& order) override { _bench.simFilled.push_back(order); }
    void onOrderReplaced(const Order&, const Order& now) override
    {
      _bench.simReplaced.push_back(now);
    }
    void onOrderReplaceRejected(const Order&, const Order& now, const std::string& why) override
    {
      _bench.simRefused.push_back(std::to_string(now.id) + " " + why);
    }

   private:
    Bench& _bench;
  };

 public:
  explicit Bench(Host h) : host(h)
  {
    addSymbol("FILLER1");
    addSymbol("FILLER2");
    symbols[0] = addSymbol("BTC");
    symbols[1] = addSymbol("ETH");
    for (uint32_t i = 0; i < 2; ++i)
    {
      strategies[i] = std::make_unique<BenchStrategy>(*this, i + 1, symbols[i]);
    }
    const auto onSignal = [this](const Signal& s)
    {
      signals.push_back(text(s));
      if (signalHook)
      {
        signalHook(s);
      }
    };
    switch (host)
    {
      case Host::SyncRunner:
        _runner.emplace(onSignal);
        _runner->addStrategy(*strategies[0]);
        _runner->addStrategy(*strategies[1]);
        break;
      case Host::LiveEngine:
        _engine.emplace();
        _engine->addStrategy(*strategies[0], onSignal);
        _engine->addStrategy(*strategies[1], onSignal);
        break;
      case Host::Simulator:
      case Host::CustomExecutor:
      {
        lrvx::BacktestConfig config;
        config.initialCapital = 100000.0;
        config.feeRate = 0.0;
        config.usePercentageFee = true;
        _backtest.emplace(config);
        _backtest->setSymbolRegistry(&registry);
        _backtest->setStrategy(strategies[0].get());
        _backtest->addExecutionListener(&_simulatorEvents);
        _backtest->setSignalDropHandler(
            [](const lrvx::BacktestRunner::SignalDrop& drop)
            {
              lastRefusal = lrvx::droppedSignalReason(drop.signal, drop.gate, drop.token,
                                                      drop.detail, "it reached no executor");
            });
        break;
      }
    }
    if (lrvx::SignalPath* path = livePath())
    {
      path->setPnLTracker([this](const Signal& s)
                          { pnlSaw.push_back(text(s)); });
      path->setStorageSink([this](const Signal& s)
                           { stored.push_back(text(s)); });
      path->setRefusalHandler([](const lrvx::SignalRefusal& refusal)
                              { lastRefusal = refusal.reason; });
    }
    lastRefusal.clear();
  }

  Bench(const Bench&) = delete;
  Bench& operator=(const Bench&) = delete;

  // A backtest gets a new kill switch every time, as one that said no stays
  // triggered. An empty Ask detaches.
  void attachKillSwitch(Ask ask)
  {
    if (lrvx::SignalPath* path = livePath())
    {
      path->setKillSwitch(std::move(ask));
      return;
    }
    auto next = ask ? std::make_unique<BacktestKillSwitch>(std::move(ask)) : nullptr;
    _backtest->setKillSwitch(next.get());
    _killSwitch = std::move(next);
  }
  void setKillSwitch(bool on) { attachKillSwitch(on ? gates.gate('k') : Ask{}); }
  void setOrderValidator(bool on)
  {
    if (lrvx::SignalPath* path = livePath())
    {
      path->setOrderValidator(on ? gates.gate('v') : Ask{});
      return;
    }
    auto next = on ? std::make_unique<BacktestValidator>(gates.gate('v')) : nullptr;
    _backtest->setOrderValidator(next.get());
    _validator = std::move(next);
  }
  void setRiskManager(bool on)
  {
    if (lrvx::SignalPath* path = livePath())
    {
      path->setRiskManager(on ? gates.gate('r') : Ask{});
      return;
    }
    auto next = on ? std::make_unique<BacktestRiskManager>(gates.gate('r')) : nullptr;
    _backtest->setRiskManager(next.get());
    _riskManager = std::move(next);
  }
  void setGates(bool on)
  {
    setKillSwitch(on);
    setOrderValidator(on);
    setRiskManager(on);
  }
  // The built-in simulator is there without being attached. A live host keeps
  // its record when the executor it has is attached once more, so this one is
  // new every time.
  void setExecutor(FakeExecutor* to)
  {
    auto next = to != nullptr ? std::make_shared<RecordingPort>(*to) : nullptr;
    if (lrvx::SignalPath* path = livePath())
    {
      path->setExecutor(next);
    }
    else if (host == Host::CustomExecutor)
    {
      _backtest->setExecutor(next.get());
    }
    _executor = std::move(next);
  }
  Bench& withGates()
  {
    setGates(true);
    return *this;
  }
  Bench& withExecutor()
  {
    setExecutor(&fake);
    return *this;
  }

  // Runs `body` where a strategy emits from: at once on a live host, inside
  // the first on_trade of a one-trade replay on a backtest one.
  void session(const std::function<void()>& body)
  {
    if (isLive(host))
    {
      body();
      return;
    }
    bool ran = false;
    tradeHook = [&]
    {
      if (!std::exchange(ran, true))
      {
        body();
      }
    };
    lrvx::OhlcvReplaySource tape({{.ts_ns = 1'700'000'000'000'000'000LL,
                                   .price_raw = raw(kMarket),
                                   .symbol_id = symbols[0]}});
    _backtest->run(tape);
    tradeHook = nullptr;
    EXPECT_TRUE(ran);
  }

  struct Bar
  {
    double open, high, low, close;
  };
  // Replays the bars and calls `script` with the bar's index from on_bar.
  void replayBars(const std::vector<Bar>& bars, const std::function<void(size_t)>& script)
  {
    size_t seen = 0;
    barHook = [&]
    { script(seen++); };
    constexpr std::chrono::nanoseconds kMinute = std::chrono::minutes{1};
    lrvx::TimePoint start{std::chrono::nanoseconds{1'700'000'000'000'000'000LL}};
    std::vector<lrvx::BarEvent> events;
    for (const Bar& b : bars)
    {
      lrvx::BarEvent ev;
      ev.symbol = symbols[0];
      ev.barType = lrvx::BarType::Time;
      ev.barTypeParam = static_cast<uint64_t>(kMinute.count());
      ev.bar.open = Price::fromDouble(b.open);
      ev.bar.high = Price::fromDouble(b.high);
      ev.bar.low = Price::fromDouble(b.low);
      ev.bar.close = Price::fromDouble(b.close);
      ev.bar.startTime = start;
      ev.bar.endTime = start + kMinute;
      events.push_back(ev);
      start += kMinute;
    }
    _backtest->runBars(events);
    barHook = nullptr;
    EXPECT_EQ(seen, bars.size());
  }

  uint64_t place(Kind kind, Side side, double qty, size_t strategy = 0)
  {
    const Terms t = termsOf(kind, side);
    BenchStrategy& s = *strategies[strategy];
    const SymbolId symbol = symbols[strategy];
    const Price price = Price::fromDouble(t.price);
    const Price trigger = Price::fromDouble(t.trigger);
    const Quantity quantity = Quantity::fromDouble(qty);
    switch (kind)
    {
      case Kind::Limit:
        return side == kBuy ? s.emitLimitBuy(symbol, price, quantity)
                            : s.emitLimitSell(symbol, price, quantity);
      case Kind::StopMarket:
        return s.emitStopMarket(symbol, side, trigger, quantity);
      case Kind::StopLimit:
        return s.emitStopLimit(symbol, side, trigger, price, quantity);
      case Kind::TakeProfitMarket:
        return s.emitTakeProfitMarket(symbol, side, trigger, quantity);
      case Kind::TakeProfitLimit:
        return s.emitTakeProfitLimit(symbol, side, trigger, price, quantity);
      case Kind::Trailing:
        return s.emitTrailingStop(symbol, side, Price::fromDouble(t.offset), quantity);
      case Kind::TrailingPercent:
        return s.emitTrailingStopPercent(symbol, side, t.bps, quantity);
    }
    return 0;
  }

  void emit(const Signal& signal) { strategies[0]->emit(signal); }

  Outcome modify(uint64_t id, double price, double qty, size_t strategy = 0)
  {
    gates.asked.clear();
    gates.saw.clear();
    const size_t replacedBefore = replacements().size();
    const size_t signalsBefore = signals.size();
    const size_t pnlBefore = pnlSaw.size();
    const size_t storedBefore = stored.size();
    lastRefusal.clear();
    strategies[strategy]->emitModify(id, Price::fromDouble(price), Quantity::fromDouble(qty));
    Outcome out;
    out.error = std::exchange(lastRefusal, {});
    out.asked = gates.asked;
    out.saw = gates.saw;
    for (size_t i = replacedBefore; i < replacements().size(); ++i)
    {
      out.replaced.push_back(text(replacements()[i]));
    }
    out.onSignal = signals.size() - signalsBefore;
    out.pnl = pnlSaw.size() - pnlBefore;
    out.stored = stored.size() - storedBefore;
    return out;
  }

  void report(uint64_t id, lrvx::OrderEventStatus status, double fillQty = 0,
              size_t strategy = 0, bool isOfEarlierOrder = false)
  {
    OrderEvent ev;
    ev.status = status;
    ev.order.id = id;
    ev.order.symbol = symbols[strategy];
    ev.order.type = OrderType::LIMIT;
    ev.fillQty = Quantity::fromDouble(fillQty);
    ev.fillPrice = Price::fromDouble(fillQty > 0 ? kMarket : 0);
    ev.isOfEarlierOrder = isOfEarlierOrder;
    _engine ? _engine->reportOrderEvent(ev) : _runner->onOrderEvent(ev);
  }
  void reportFill(uint64_t id, double qty, size_t strategy = 0)
  {
    report(id, lrvx::OrderEventStatus::PARTIALLY_FILLED, qty, strategy);
  }
  void orderClosed(uint64_t id)
  {
    _engine ? _engine->orderClosed(id) : _runner->orderClosed(id);
  }

  lrvx::LiveEngine& liveEngine() { return *_engine; }

  const std::vector<Order>& replacements() const
  {
    return host == Host::Simulator ? simReplaced : fake.replaced;
  }
  const std::vector<Order>& placed() const
  {
    return host == Host::Simulator ? simAccepted : fake.submitted;
  }

  const Host host;
  Gates gates;
  FakeExecutor fake;
  FakeExecutor otherFake;
  std::vector<Order> simAccepted;
  std::vector<Order> simReplaced;
  std::vector<std::string> simRefused;
  std::vector<Order> simFilled;
  std::vector<std::string> signals;
  std::vector<std::string> pnlSaw;
  std::vector<std::string> stored;
  std::function<void(const Signal&)> signalHook;
  std::function<void()> tradeHook;
  std::function<void()> barHook;
  std::function<void(const OrderEvent&)> fillHook;

  lrvx::SymbolRegistry registry;
  SymbolId symbols[2]{0, 0};
  std::unique_ptr<BenchStrategy> strategies[2];

 private:
  SymbolId addSymbol(const char* name)
  {
    lrvx::SymbolInfo info;
    info.exchange = "test";
    info.symbol = name;
    info.tickSize = Price::fromDouble(0.01);
    info.tickSizeKnown = true;
    return registry.registerSymbol(info);
  }

  // Null in a backtest.
  lrvx::SignalPath* livePath()
  {
    return _runner ? &_runner->signals() : _engine ? &_engine->signals()
                                                   : nullptr;
  }

  SimulatorEvents _simulatorEvents{*this};
  std::shared_ptr<RecordingPort> _executor;
  std::unique_ptr<BacktestKillSwitch> _killSwitch;
  std::unique_ptr<BacktestValidator> _validator;
  std::unique_ptr<BacktestRiskManager> _riskManager;
  // Last, so that a host goes before everything it points to.
  std::optional<lrvx::Runner> _runner;
  std::optional<lrvx::LiveEngine> _engine;
  std::optional<lrvx::BacktestRunner> _backtest;
};

// A kill switch of its own on the bench for as long as it lives: it runs `hook`
// and says yes.
class ScopedKillSwitch
{
 public:
  ScopedKillSwitch(Bench& bench, std::function<void(const Signal&)> hook) : _bench(bench)
  {
    _bench.attachKillSwitch(
        [hook = std::move(hook)](const Signal& s)
        {
          hook(s);
          return true;
        });
  }
  ~ScopedKillSwitch() { _bench.setKillSwitch(true); }
  ScopedKillSwitch(const ScopedKillSwitch&) = delete;
  ScopedKillSwitch& operator=(const ScopedKillSwitch&) = delete;

 private:
  Bench& _bench;
};

// An order as it stands, and what a Modify of it has to do.
struct Resting
{
  const Bench& bench;
  uint64_t id;
  Terms terms;
  Side side;
  double left;
  size_t strategy{0};
  bool hasExecutor{true};

  // The gates that are asked, in order, when `refusing` says no.
  static std::string askedUntil(char refusing)
  {
    const std::string all = "kvr";
    const size_t at = all.find(refusing);
    return refusing == 0 || at == std::string::npos ? all : all.substr(0, at + 1);
  }

  Outcome dropped(double price, double qty, char refusing) const
  {
    Outcome want;
    want.asked = askedUntil(refusing);
    want.saw.assign(want.asked.size(), gateView(terms.movedTo(price), id, symbol(), side, qty));
    const char* outcome = isLive(bench.host) ? "it reached neither on_signal nor the executor"
                                             : "it reached no executor";
    want.error = "emit: modify signal for order " + std::to_string(id) + " on symbol " +
                 std::to_string(symbol()) + " was dropped by the " + gateName(refusing) + "; " +
                 outcome + " [" + gateToken(refusing) + "]";
    return want;
  }

  Outcome sent(double price, double qty, bool asked) const
  {
    Outcome want;
    if (asked)
    {
      want.asked = askedUntil(0);
      want.saw.assign(3, gateView(terms.movedTo(price), id, symbol(), side, qty));
    }
    if (hasExecutor)
    {
      want.replaced.push_back(replacement(terms.movedTo(price), id, symbol(), side, qty));
    }
    want.onSignal = want.pnl = want.stored = isLive(bench.host) ? 1 : 0;
    return want;
  }

  bool isAsked(double price, double qty) const
  {
    return price != terms.workingPrice() || qty > left;
  }

  // The whole rule, all three gates attached.
  Outcome expected(double price, double qty, char refusing) const
  {
    const bool asked = isAsked(price, qty);
    return asked && refusing != 0 ? dropped(price, qty, refusing) : sent(price, qty, asked);
  }

  void take(double price, double qty)
  {
    terms = terms.movedTo(price);
    left = qty;
  }

  SymbolId symbol() const { return bench.symbols[strategy]; }
};

// Collects the rows that differ and prints the first few in full, so a table
// that fails throughout still reads.
class Rows
{
 public:
  void check(const std::string& row, const Outcome& got, const Outcome& want)
  {
    ++_rows;
    const std::string g = got.describe();
    const std::string w = want.describe();
    if (g == w)
    {
      return;
    }
    ++_failed;
    if (_failed <= kShown)
    {
      _details += "\nrow: " + row + "\n got\n" + g + "\n want\n" + w + "\n";
    }
    else
    {
      _names += "\n  " + row;
    }
  }
  ~Rows()
  {
    EXPECT_GT(_rows, 0u);
    if (_failed != 0)
    {
      ADD_FAILURE() << _failed << " of " << _rows << " rows differ" << _details
                    << (_names.empty() ? "" : "\nand also:") << _names;
    }
  }

 private:
  static constexpr size_t kShown = 3;
  size_t _rows{0};
  size_t _failed{0};
  std::string _details;
  std::string _names;
};

// ── The table ────────────────────────────────────────────────

TEST(ModifyRule, AnOrderFilledBeyondItsQuantityHasNothingLeftNotLess)
{
  const auto passes = [](double quantity)
  {
    return lrvx::modifyPassesPreTradeGatesUnasked(
        lrvx::Signal::modify(1, lrvx::Price::fromDouble(90.0),
                             lrvx::Quantity::fromDouble(quantity)),
        {.price = lrvx::Price::fromDouble(90.0),
         .quantity = lrvx::Quantity::fromDouble(3.0),
         .filled = lrvx::Quantity::fromDouble(5.0)});
  };
  EXPECT_TRUE(passes(0.0));
  EXPECT_FALSE(passes(1.0));
}

class ModifyTable : public ::testing::TestWithParam<std::tuple<Host, Kind>>
{
};

TEST_P(ModifyTable, IsAskedAboutUnlessItSurelyTakesRiskAway)
{
  const auto [host, kind] = GetParam();
  struct Size
  {
    const char* name;
    double qty;
  };
  const Size sizes[] = {{"below what is left", 2.0},
                        {"equal to what is left", 3.0},
                        {"above what is left", 3.5}};
  const std::pair<const char*, Move> moves[] = {
      {"same price", Move::Same}, {"better price", Move::Better}, {"worse price", Move::Worse}};
  // An order of 3, or one of 4 with 1 reported filled: 3 are left either way.
  // The backtest hosts fill no resting order in part.
  const std::vector<double> fills =
      isLive(host) ? std::vector<double>{0.0, 1.0} : std::vector<double>{0.0};

  Rows rows;
  for (const Side side : {kBuy, kSell})
  {
    for (const double filled : fills)
    {
      for (const Size& size : sizes)
      {
        for (const auto& [moveName, move] : moves)
        {
          for (const char refusing : {'\0', 'k', 'v', 'r'})
          {
            std::string row = nameOf(host) + ", " + (side == kBuy ? "buy " : "sell ") +
                              nameOf(kind) + ", " + size.name + ", " + moveName + ", " +
                              (refusing == 0 ? "no gate refuses"
                                             : std::string(gateName(refusing)) + " refuses");
            if (filled > 0)
            {
              row += ", partly filled";
            }
            Bench bench(host);
            bench.withGates().withExecutor();
            bench.session(
                [&]
                {
                  const uint64_t id = bench.place(kind, side, 3.0 + filled);
                  if (filled > 0)
                  {
                    bench.reportFill(id, filled);
                  }
                  Resting order{bench, id, termsOf(kind, side), side, 3.0};
                  const double price = moved(kind, side, move);
                  bench.gates.refusing = refusing;

                  const bool stands = order.isAsked(price, size.qty) && refusing != 0;
                  const Outcome want = order.expected(price, size.qty, refusing);
                  rows.check(row, bench.modify(id, price, size.qty), want);
                  // What the next Modify is measured against tells what the
                  // host holds now.
                  if (stands)
                  {
                    rows.check(row + ", then the same request again",
                               bench.modify(id, price, size.qty), want);
                    const double own = order.terms.workingPrice();
                    rows.check(row + ", then the terms it still has",
                               bench.modify(id, own, order.left),
                               order.sent(own, order.left, /*asked=*/false));
                  }
                  else
                  {
                    order.take(price, size.qty);
                    rows.check(row + ", then the same terms again",
                               bench.modify(id, price, size.qty),
                               order.sent(price, size.qty, /*asked=*/false));
                    rows.check(row + ", then one more",
                               bench.modify(id, price, size.qty + 1.0),
                               order.expected(price, size.qty + 1.0, refusing));
                  }
                });
          }
        }
      }
    }
  }
}

// The gates read a new order in the same form, on every host.
TEST_P(ModifyTable, ANewOrderIsShownToTheGatesWithAllItsTerms)
{
  const auto [host, kind] = GetParam();
  for (const Side side : {kBuy, kSell})
  {
    SCOPED_TRACE(side == kBuy ? "buy" : "sell");
    Bench bench(host);
    bench.withGates().withExecutor();
    bench.session(
        [&]
        {
          const uint64_t id = bench.place(kind, side, 3.0);
          EXPECT_EQ(bench.gates.asked, "kvr");
          const std::string want =
              gateView(termsOf(kind, side), id, bench.symbols[0], side, 3.0);
          EXPECT_EQ(bench.gates.saw, std::vector<std::string>(3, want));
        });
  }
}

INSTANTIATE_TEST_SUITE_P(
    EveryHostAndOrderType, ModifyTable,
    ::testing::Combine(::testing::Values(Host::SyncRunner, Host::LiveEngine, Host::Simulator,
                                         Host::CustomExecutor),
                       ::testing::Values(Kind::Limit, Kind::StopMarket, Kind::StopLimit,
                                         Kind::TakeProfitMarket, Kind::TakeProfitLimit,
                                         Kind::Trailing, Kind::TrailingPercent)),
    [](const auto& info)
    { return nameOf(std::get<0>(info.param)) + "_" + nameOf(std::get<1>(info.param)); });

// ── Direct cases, every host ─────────────────────────────────

#define EXPECT_OUTCOME(got, want) EXPECT_EQ((got).describe(), (want).describe())

class ModifyOnEveryHost : public ::testing::TestWithParam<Host>
{
 protected:
  // A resting buy limit at 90.
  static Resting buyLimit(Bench& bench, double qty)
  {
    const uint64_t id = bench.place(Kind::Limit, kBuy, qty);
    return Resting{bench, id, termsOf(Kind::Limit, kBuy), kBuy, qty};
  }
};

TEST_P(ModifyOnEveryHost, ARefusedOneLeavesTheOrderToJudgeTheNextOneAgainst)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        Resting order = buyLimit(bench, 3.0);
        bench.gates.refusing = 'r';
        EXPECT_OUTCOME(bench.modify(order.id, 90, 10), order.dropped(90, 10, 'r'));
        // Below the size that was refused, above the one that stands.
        EXPECT_OUTCOME(bench.modify(order.id, 90, 5), order.dropped(90, 5, 'r'));
        EXPECT_OUTCOME(bench.modify(order.id, 95, 3), order.dropped(95, 3, 'r'));
        // Same price as the one that was refused: still a change.
        EXPECT_OUTCOME(bench.modify(order.id, 95, 2), order.dropped(95, 2, 'r'));
        EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.sent(90, 3, false));

        bench.gates.refusing = 0;
        EXPECT_OUTCOME(bench.modify(order.id, 90, 5), order.sent(90, 5, true));
      });
}

TEST_P(ModifyOnEveryHost, AnAcceptedGrowthMovesTheLineAndAShrinkMovesItBack)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        Resting order = buyLimit(bench, 3.0);
        EXPECT_OUTCOME(bench.modify(order.id, 90, 5), order.sent(90, 5, true));
        bench.gates.refusing = 'v';
        EXPECT_OUTCOME(bench.modify(order.id, 90, 4), order.sent(90, 4, false));
        EXPECT_OUTCOME(bench.modify(order.id, 90, 4.5), order.dropped(90, 4.5, 'v'));
        EXPECT_OUTCOME(bench.modify(order.id, 90, 1), order.sent(90, 1, false));
        EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.dropped(90, 3, 'v'));
      });
}

// The order it would become is what a limit on size has to see, not the
// difference to the order as it is.
TEST_P(ModifyOnEveryHost, APriceMoveIsAskedAboutWithTheWholeQuantity)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        Resting order = buyLimit(bench, 3.0);
        bench.gates.refusing = 'r';
        // Through the market, and away from it with a smaller size.
        EXPECT_OUTCOME(bench.modify(order.id, 101, 3), order.dropped(101, 3, 'r'));
        EXPECT_OUTCOME(bench.modify(order.id, 80, 1), order.dropped(80, 1, 'r'));
      });
}

TEST_P(ModifyOnEveryHost, AGateAttachedAfterTheOrderWasPlacedIsAsked)
{
  for (const char gate : {'k', 'v', 'r'})
  {
    SCOPED_TRACE(gateName(gate));
    Bench bench(GetParam());
    bench.withExecutor();
    bench.session(
        [&]
        {
          Resting order = buyLimit(bench, 3.0);
          bench.gates.refusing = gate;
          bench.setKillSwitch(gate == 'k');
          bench.setOrderValidator(gate == 'v');
          bench.setRiskManager(gate == 'r');

          Outcome want = order.dropped(90, 100, gate);
          want.asked = std::string(1, gate);
          want.saw.resize(1);
          EXPECT_OUTCOME(bench.modify(order.id, 90, 100), want);
          EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.sent(90, 3, false));
        });
  }
}

TEST_P(ModifyOnEveryHost, WithNoGateAttachedAnyModifyGoesToTheExecutor)
{
  Bench bench(GetParam());
  bench.withExecutor();
  bench.session(
      [&]
      {
        Resting order = buyLimit(bench, 3.0);
        EXPECT_OUTCOME(bench.modify(order.id, 91, 100), order.sent(91, 100, false));
        EXPECT_OUTCOME(bench.modify(order.id, 89, 1), order.sent(89, 1, false));
      });
}

// Only a trailing stop in the simulator has a trigger that a 0 leaves alone.
TEST_P(ModifyOnEveryHost, APriceOfZeroIsAPriceMove)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        Resting limit = buyLimit(bench, 3.0);
        const Resting stop{bench, bench.place(Kind::StopMarket, kSell, 3.0),
                           termsOf(Kind::StopMarket, kSell), kSell, 3.0};
        bench.gates.refusing = 'r';
        EXPECT_OUTCOME(bench.modify(limit.id, 0, 3), limit.dropped(0, 3, 'r'));
        EXPECT_OUTCOME(bench.modify(stop.id, 0, 3), stop.dropped(0, 3, 'r'));
      });
}

TEST_P(ModifyOnEveryHost, APostOnlyOrderIsAskedAboutLikeAnyOther)
{
  constexpr uint64_t kId = (uint64_t{1} << 32) + 900;
  const lrvx::Signal limit =
      lrvx::Signal::limitSell(1, lrvx::Price::fromDouble(110.0),
                              lrvx::Quantity::fromDouble(3.0), kId);
  Terms byFlag = termsOf(Kind::Limit, kSell);
  byFlag.flags.postOnly = 1;
  Terms byTimeInForce = termsOf(Kind::Limit, kSell);
  byTimeInForce.tif = lrvx::TimeInForce::POST_ONLY;
  const std::pair<lrvx::Signal, Terms> ways[] = {
      {lrvx::Signal(limit).withPostOnly(), byFlag},
      {lrvx::Signal(limit).withTimeInForce(lrvx::TimeInForce::POST_ONLY), byTimeInForce},
  };
  for (const auto& [placed, terms] : ways)
  {
    SCOPED_TRACE(placed.postOnly ? "by the flag" : "by the time in force");
    Bench bench(GetParam());
    bench.withGates().withExecutor();
    lrvx::Signal signal = placed;
    signal.symbol = bench.symbols[0];
    bench.session(
        [&]
        {
          bench.emit(signal);
          EXPECT_EQ(bench.gates.saw, std::vector<std::string>(
                                         3, gateView(terms, kId, bench.symbols[0], kSell, 3.0)));
          ASSERT_EQ(bench.placed().size(), 1u);
          EXPECT_EQ(text(bench.placed()[0].flags), text(terms.flags));
          EXPECT_EQ(bench.placed()[0].timeInForce, terms.tif);
          const Resting order{bench, kId, terms, kSell, 3.0};
          EXPECT_OUTCOME(bench.modify(kId, 111, 4), order.sent(111, 4, true));
          bench.gates.refusing = 'k';
          EXPECT_OUTCOME(bench.modify(kId, 111, 4), order.sent(111, 4, false));
          EXPECT_OUTCOME(bench.modify(kId, 111, 5), order.dropped(111, 5, 'k'));
        });
  }
}

TEST_P(ModifyOnEveryHost, AReduceOnlyOrderIsModifiedUnasked)
{
  constexpr uint64_t kId = (uint64_t{1} << 32) + 900;
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  const auto place = [&]
  {
    bench.emit(lrvx::Signal::limitSell(bench.symbols[0], lrvx::Price::fromDouble(110.0),
                                       lrvx::Quantity::fromDouble(3.0), kId)
                   .withReduceOnly());
  };
  const auto modify = [&]
  {
    ASSERT_FALSE(bench.placed().empty());
    ASSERT_EQ(bench.placed().back().id, kId);
    ASSERT_NE(bench.placed().back().flags.reduceOnly, 0) << "it is reduce-only";

    Terms terms = termsOf(Kind::Limit, kSell);
    terms.flags.reduceOnly = 1;
    const Resting order{bench, kId, terms, kSell, 3.0};
    bench.gates.refusing = 'k';
    EXPECT_OUTCOME(bench.modify(kId, 109, 3), order.sent(109, 3, false));
    EXPECT_OUTCOME(bench.modify(kId, 109, 5), order.sent(109, 5, false));
    EXPECT_OUTCOME(bench.modify(kId, 111, 2), order.sent(111, 2, false));
    ASSERT_FALSE(bench.replacements().empty());
    EXPECT_NE(bench.replacements().back().flags.reduceOnly, 0) << "it stays reduce-only";
  };

  if (GetParam() != Host::Simulator)
  {
    bench.session(
        [&]
        {
          place();
          modify();
        });
    return;
  }
  // The simulator takes a reduce-only order only against a position, so one is bought first.
  bench.replayBars({{100, 100.5, 99.5, 100}, {100, 100.5, 99.5, 100}, {100, 100.5, 99.5, 100}},
                   [&](size_t bar)
                   {
                     if (bar == 0)
                     {
                       bench.strategies[0]->emitMarketBuy(bench.symbols[0],
                                                          Quantity::fromDouble(3.0));
                     }
                     else if (bar == 1)
                     {
                       ASSERT_EQ(bench.strategies[0]->position(bench.symbols[0]).raw(),
                                 raw(3.0));
                       place();
                     }
                     else
                     {
                       modify();
                     }
                   });
}

// The legs of an OCO: two limit orders, each modified by its own id.
class OcoLegs : public ModifyOnEveryHost
{
 protected:
  static constexpr uint64_t kFirst = (uint64_t{1} << 32) + 900;

  static void placeOco(Bench& bench)
  {
    bench.emit(lrvx::Signal::oco(bench.symbols[0], lrvx::Side::SELL,
                                 lrvx::Price::fromDouble(110.0), lrvx::Price::fromDouble(120.0),
                                 lrvx::Quantity::fromDouble(3.0), kFirst));
    ASSERT_EQ(bench.placed().size(), 2u);
    ASSERT_EQ(bench.placed()[0].id, kFirst);
  }
  static Terms limitAt(double price)
  {
    Terms t = termsOf(Kind::Limit, kSell);
    t.price = price;
    return t;
  }
};

TEST_P(OcoLegs, TheSecondIsJudgedAsTheLimitOrderItIs)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        placeOco(bench);
        if (HasFatalFailure())
        {
          return;
        }
        const uint64_t second = bench.placed()[1].id;
        EXPECT_NE(second, kFirst);
        const Resting leg{bench, second, limitAt(120.0), kSell, 3.0};

        for (const char refusing : {'v', 'r', 'k'})
        {
          SCOPED_TRACE(gateName(refusing));
          bench.gates.refusing = refusing;
          EXPECT_OUTCOME(bench.modify(second, 120, 4), leg.dropped(120, 4, refusing));
          EXPECT_OUTCOME(bench.modify(second, 119, 3), leg.dropped(119, 3, refusing));
        }
        EXPECT_OUTCOME(bench.modify(second, 120, 2), leg.sent(120, 2, false));
      });
}

TEST_P(OcoLegs, AnAcceptedChangeOfTheSecondLeavesTheFirstAsItWas)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        placeOco(bench);
        if (HasFatalFailure())
        {
          return;
        }
        const uint64_t second = bench.placed()[1].id;
        const Resting leg{bench, second, limitAt(120.0), kSell, 3.0};
        EXPECT_OUTCOME(bench.modify(second, 121, 5), leg.sent(121, 5, true));
        EXPECT_OUTCOME(bench.modify(second, 121, 5), leg.sent(121, 5, false));

        // The first still has 3 at 110: 5 is a growth of it, 3 is not.
        bench.gates.refusing = 'r';
        Outcome grown = bench.modify(kFirst, 110, 5);
        EXPECT_EQ(grown.asked, "kvr");
        EXPECT_TRUE(grown.replaced.empty());
        Outcome kept = bench.modify(kFirst, 110, 3);
        EXPECT_EQ(kept.asked, "");
        EXPECT_EQ(kept.replaced.size(), 1u);
        EXPECT_EQ(kept.error, "");
      });
}

// The OCO signal carries the second price where a stop carries its trigger.
// A leg has no trigger.
TEST_P(OcoLegs, TheFirstIsShownToTheGatesWithoutATrigger)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        placeOco(bench);
        if (HasFatalFailure())
        {
          return;
        }
        const Resting leg{bench, kFirst, limitAt(110.0), kSell, 3.0};
        bench.gates.refusing = 'r';
        EXPECT_OUTCOME(bench.modify(kFirst, 110, 4), leg.dropped(110, 4, 'r'));
        EXPECT_OUTCOME(bench.modify(kFirst, 109, 3), leg.dropped(109, 3, 'r'));
      });
}

TEST_P(OcoLegs, BothArePlacedAndReplacedWithoutATrigger)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        placeOco(bench);
        if (HasFatalFailure())
        {
          return;
        }
        const uint64_t second = bench.placed()[1].id;
        const uint32_t symbol = bench.symbols[0];
        EXPECT_EQ(text(bench.placed()[0]), replacement(limitAt(110.0), kFirst, symbol, kSell, 3.0));
        EXPECT_EQ(text(bench.placed()[1]), replacement(limitAt(120.0), second, symbol, kSell, 3.0));

        // A live gate is asked once, about the pair; a backtest gate about each leg.
        Terms pair = limitAt(110.0);
        pair.signalType = SignalType::OCO;
        pair.trigger = 120.0;
        const std::vector<std::string> live(3, gateView(pair, kFirst, symbol, kSell, 3.0));
        std::vector<std::string> legs(3, gateView(limitAt(110.0), kFirst, symbol, kSell, 3.0));
        legs.insert(legs.end(), 3, gateView(limitAt(120.0), second, symbol, kSell, 3.0));
        EXPECT_EQ(bench.gates.saw, isLive(GetParam()) ? live : legs);

        const Resting first{bench, kFirst, limitAt(110.0), kSell, 3.0};
        EXPECT_OUTCOME(bench.modify(kFirst, 111, 4), first.sent(111, 4, true));
      });
}

INSTANTIATE_TEST_SUITE_P(EveryHost, ModifyOnEveryHost,
                         ::testing::Values(Host::SyncRunner, Host::LiveEngine, Host::Simulator,
                                           Host::CustomExecutor),
                         [](const auto& info)
                         { return nameOf(info.param); });
INSTANTIATE_TEST_SUITE_P(EveryHost, OcoLegs,
                         ::testing::Values(Host::SyncRunner, Host::LiveEngine, Host::Simulator,
                                           Host::CustomExecutor),
                         [](const auto& info)
                         { return nameOf(info.param); });

// ── The runner and the live engine ───────────────────────────

class ModifyOnALiveHost : public ModifyOnEveryHost
{
 protected:
  // The refusal of an executor that never got the order.
  static Outcome unknownToTheExecutor(uint64_t id)
  {
    Outcome want;
    want.error = "modify: order " + std::to_string(id) +
                 " is not on record with this executor (never sent to it, not an order that "
                 "rests, cancelled, or reported closed); nothing was sent [unknown_order]";
    want.onSignal = want.pnl = want.stored = 1;
    return want;
  }

  // The refusal of a host that has gates and no executor: nothing was asked
  // and nobody saw the request.
  static void expectUnknownToTheGates(const Outcome& got, uint64_t id)
  {
    const std::string token = "[unknown_order]";
    EXPECT_TRUE(got.error.size() > token.size() &&
                got.error.compare(got.error.size() - token.size(), token.size(), token) == 0)
        << got.describe();
    EXPECT_NE(got.error.find("order " + std::to_string(id) + " "), std::string::npos)
        << got.describe();
    EXPECT_EQ(got.asked, "") << got.describe();
    EXPECT_EQ(got.onSignal + got.pnl + got.stored + got.replaced.size(), 0u) << got.describe();
  }
};

TEST_P(ModifyOnALiveHost, WhatIsLeftIsTheQuantityMinusTheReportedFills)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  Resting order = buyLimit(bench, 10.0);
  bench.reportFill(order.id, 1.0);
  bench.reportFill(order.id, 3.0);
  bench.gates.refusing = 'r';

  EXPECT_OUTCOME(bench.modify(order.id, 90, 8), order.dropped(90, 8, 'r'));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 6.5), order.dropped(90, 6.5, 'r'));
  // The refusals did not touch the count: 6 are left.
  EXPECT_OUTCOME(bench.modify(order.id, 90, 6), order.sent(90, 6, false));
}

TEST_P(ModifyOnALiveHost, AfterAnAcceptedOneTheNewQuantityIsWhatIsLeft)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  Resting order = buyLimit(bench, 10.0);
  bench.reportFill(order.id, 4.0);

  EXPECT_OUTCOME(bench.modify(order.id, 90, 8), order.sent(90, 8, true));
  // The 4 filled before the replacement are not counted against it.
  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(order.id, 90, 8), order.sent(90, 8, false));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 8.5), order.dropped(90, 8.5, 'r'));

  // The ones after it are.
  bench.reportFill(order.id, 3.0);
  EXPECT_OUTCOME(bench.modify(order.id, 90, 6), order.dropped(90, 6, 'r'));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 5), order.sent(90, 5, false));
}

// The venue placed a new order for the change, and the one before it reports a
// fill only now.
TEST_P(ModifyOnALiveHost, ALateFillOfTheOrderBeforeIsNotCountedAgainstTheNewOne)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  Resting order = buyLimit(bench, 10.0);
  EXPECT_OUTCOME(bench.modify(order.id, 90, 8), order.sent(90, 8, false));

  bench.report(order.id, lrvx::OrderEventStatus::PARTIALLY_FILLED, 3.0, 0, true);
  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(order.id, 90, 8.5), order.dropped(90, 8.5, 'r'));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 8), order.sent(90, 8, false));
}

TEST_P(ModifyOnALiveHost, FillsAreCountedPerOrderAndOnlyWhenSomethingFilled)
{
  using Status = lrvx::OrderEventStatus;
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  Resting first = buyLimit(bench, 3.0);
  Resting second = buyLimit(bench, 3.0);
  bench.report(first.id, Status::SUBMITTED);
  bench.report(first.id, Status::ACCEPTED);
  bench.reportFill(second.id, 2.0);
  bench.gates.refusing = 'k';

  EXPECT_OUTCOME(bench.modify(first.id, 90, 3), first.sent(90, 3, false));
  EXPECT_OUTCOME(bench.modify(second.id, 90, 3), second.dropped(90, 3, 'k'));
  EXPECT_OUTCOME(bench.modify(second.id, 90, 1), second.sent(90, 1, false));

  // Filled whole and not reported closed: nothing is left, anything is more.
  bench.report(first.id, Status::FILLED, 3.0);
  EXPECT_OUTCOME(bench.modify(first.id, 90, 1), first.dropped(90, 1, 'k'));
}

TEST_P(ModifyOnALiveHost, AnOrderFilledBeyondItsQuantityHasNothingLeft)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  const Resting order = buyLimit(bench, 10.0);
  bench.reportFill(order.id, 7.0);
  bench.reportFill(order.id, 7.0);
  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(order.id, 90, 0.5), order.dropped(90, 0.5, 'r'));

  bench.gates.refusing = 0;
  EXPECT_OUTCOME(bench.modify(order.id, 90, 5), order.sent(90, 5, true));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 5), order.sent(90, 5, false));
}

TEST_P(ModifyOnALiveHost, AReportOfLessThanNothingFilledIsNoFill)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  Resting order = buyLimit(bench, 10.0);
  bench.reportFill(order.id, 4.0);
  bench.reportFill(order.id, -3.0);
  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(order.id, 90, 6.5), order.dropped(90, 6.5, 'r'));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 6), order.sent(90, 6, false));
}

TEST_P(ModifyOnALiveHost, AStrategyThatHearsOfAFillIsJudgedWithItCounted)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  const Resting order = buyLimit(bench, 10.0);
  size_t heard = 0;
  bench.fillHook = [&](const OrderEvent& ev)
  {
    ++heard;
    EXPECT_EQ(ev.order.id, order.id);
    bench.gates.refusing = 'r';
    EXPECT_OUTCOME(bench.modify(order.id, 90, 8), order.dropped(90, 8, 'r'));
    EXPECT_OUTCOME(bench.modify(order.id, 90, 6), order.sent(90, 6, false));
  };
  bench.reportFill(order.id, 4.0);
  bench.fillHook = nullptr;
  EXPECT_EQ(heard, 1u);

  // What it was modified to has nothing filled yet.
  EXPECT_OUTCOME(bench.modify(order.id, 90, 6), order.sent(90, 6, false));
}

TEST_P(ModifyOnALiveHost, FillsOfTheSecondOcoLegAreCountedForIt)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  const uint64_t firstId = (uint64_t{1} << 32) + 900;
  bench.emit(lrvx::Signal::oco(bench.symbols[0], lrvx::Side::SELL, lrvx::Price::fromDouble(110.0),
                               lrvx::Price::fromDouble(120.0), lrvx::Quantity::fromDouble(3.0),
                               firstId));
  ASSERT_EQ(bench.placed().size(), 2u);
  const uint64_t secondId = bench.placed()[1].id;
  EXPECT_EQ(secondId, lrvx::kRunnerOrderIdBase + 1);
  bench.reportFill(secondId, 1.0);
  bench.gates.refusing = 'r';

  Terms at120 = termsOf(Kind::Limit, kSell);
  at120.price = 120;
  const Resting second{bench, secondId, at120, kSell, 2.0};
  EXPECT_OUTCOME(bench.modify(secondId, 120, 3), second.dropped(120, 3, 'r'));
  EXPECT_OUTCOME(bench.modify(secondId, 120, 2), second.sent(120, 2, false));
  EXPECT_EQ(bench.modify(firstId, 110, 3).asked, "") << "the first leg has all 3 left";
}

TEST_P(ModifyOnALiveHost, AnOrderOffTheRecordIsRefusedWithoutAskingTheGates)
{
  struct Case
  {
    const char* name;
    std::function<void(Bench&, uint64_t)> close;
  };
  const Case cases[] = {
      {"cancelled", [](Bench& b, uint64_t id)
       { b.strategies[0]->emitCancel(id); }},
      {"all cancelled", [](Bench& b, uint64_t)
       { b.strategies[0]->emitCancelAll(b.symbols[0]); }},
      {"reported closed", [](Bench& b, uint64_t id)
       { b.orderClosed(id); }},
      {"executor swapped", [](Bench& b, uint64_t)
       { b.setExecutor(&b.otherFake); }},
      {"executor attached again", [](Bench& b, uint64_t)
       { b.setExecutor(&b.fake); }},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Bench bench(GetParam());
    bench.withGates().withExecutor();
    const Resting order = buyLimit(bench, 3.0);
    c.close(bench, order.id);
    bench.gates.refusing = 'k';
    EXPECT_OUTCOME(bench.modify(order.id, 90, 100), unknownToTheExecutor(order.id));
    EXPECT_OUTCOME(bench.modify(order.id, 90, 1), unknownToTheExecutor(order.id));
    EXPECT_TRUE(bench.otherFake.replaced.empty());
  }
}

TEST_P(ModifyOnALiveHost, AnIdTheExecutorNeverGotIsRefusedWithoutAskingTheGates)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  EXPECT_OUTCOME(bench.modify(12345, 90, 1), unknownToTheExecutor(12345));

  // Refused on its way in, or answered at once: neither rests anywhere.
  bench.gates.refusing = 'r';
  const uint64_t refused = bench.place(Kind::Limit, kBuy, 3.0);
  bench.gates.refusing = 0;
  EXPECT_OUTCOME(bench.modify(refused, 90, 1), unknownToTheExecutor(refused));
  const uint64_t market =
      bench.strategies[0]->emitMarketBuy(bench.symbols[0], Quantity::fromDouble(3.0));
  EXPECT_OUTCOME(bench.modify(market, 0, 1), unknownToTheExecutor(market));
  for (const auto tif : {lrvx::TimeInForce::IOC, lrvx::TimeInForce::FOK})
  {
    const uint64_t id = bench.strategies[0]->emitLimitBuy(
        bench.symbols[0], Price::fromDouble(90.0), Quantity::fromDouble(3.0), tif);
    EXPECT_OUTCOME(bench.modify(id, 90, 1), unknownToTheExecutor(id));
  }
}

TEST_P(ModifyOnALiveHost, AnOrderPlacedBeforeTheExecutorWasAttachedIsUnknownToIt)
{
  for (const bool gated : {false, true})
  {
    SCOPED_TRACE(gated ? "gates attached" : "no gates");
    Bench bench(GetParam());
    bench.setGates(gated);
    const Resting order = buyLimit(bench, 3.0);
    bench.withExecutor();
    EXPECT_OUTCOME(bench.modify(order.id, 90, 1), unknownToTheExecutor(order.id));
    EXPECT_OUTCOME(bench.modify(order.id, 90, 5), unknownToTheExecutor(order.id));
  }
}

TEST_P(ModifyOnALiveHost, AStrategyModifyingAnothersOrderIsJudgedOnThatOrder)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  const uint64_t id = bench.place(Kind::StopMarket, kSell, 3.0, /*strategy=*/0);
  ASSERT_NE(bench.symbols[0], bench.symbols[1]);
  Resting order{bench, id, termsOf(Kind::StopMarket, kSell), kSell, 3.0};
  bench.reportFill(id, 1.0);

  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(id, 90, 3, /*strategy=*/1), order.dropped(90, 3, 'r'));
  EXPECT_OUTCOME(bench.modify(id, 90, 2, /*strategy=*/1), order.sent(90, 2, false));
  // The change the other strategy made is what its owner is measured by.
  bench.gates.refusing = 'k';
  EXPECT_OUTCOME(bench.modify(id, 90, 2.5, /*strategy=*/0), order.dropped(90, 2.5, 'k'));
  bench.gates.refusing = 0;
  EXPECT_OUTCOME(bench.modify(id, 91, 6, /*strategy=*/1), order.sent(91, 6, true));
  EXPECT_OUTCOME(bench.modify(id, 91, 6, /*strategy=*/0), order.sent(91, 6, false));
}

TEST_P(ModifyOnALiveHost, TheSignalThatPassedStillNamesTheRequest)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  const Resting order = buyLimit(bench, 3.0);
  bench.modify(order.id, 91, 5);

  const Signal want =
      Signal::modify(order.id, Price::fromDouble(91), Quantity::fromDouble(5));
  ASSERT_EQ(bench.signals.size(), 2u);
  EXPECT_EQ(bench.signals[1], text(want));
  ASSERT_EQ(bench.stored.size(), 2u);
  EXPECT_EQ(bench.stored[1], text(want));
  ASSERT_EQ(bench.pnlSaw.size(), 2u);
  EXPECT_EQ(bench.pnlSaw[1], text(want));
}

// Gates are host code and may answer for the order while they are asked about
// it. An order that is gone by the time they said yes is not modified.
TEST_P(ModifyOnALiveHost, AnOrderReportedClosedWhileAGateRunsIsUnknown)
{
  for (const bool hasExecutor : {true, false})
  {
    SCOPED_TRACE(hasExecutor ? "with an executor" : "without an executor");
    Bench bench(GetParam());
    bench.withGates();
    if (hasExecutor)
    {
      bench.withExecutor();
    }
    const Resting order = buyLimit(bench, 3.0);
    ScopedKillSwitch closing(bench, [&](const Signal& s)
                             { bench.orderClosed(s.orderId); });

    Outcome want;
    if (hasExecutor)
    {
      want = unknownToTheExecutor(order.id);
    }
    else
    {
      want.error = "modify: order " + std::to_string(order.id) +
                   " is not on record with this runner (not seen while a gate was attached, not "
                   "an order that rests, cancelled, or reported closed); on_signal did not see "
                   "the request [unknown_order]";
    }
    Outcome first = want;
    first.asked = "vr";
    first.saw.assign(2, gateView(order.terms, order.id, bench.symbols[0], kBuy, 5));
    EXPECT_OUTCOME(bench.modify(order.id, 90, 5), first);
    EXPECT_OUTCOME(bench.modify(order.id, 90, 5), want);
  }
}

// ── A host that routes orders itself, from on_signal ─────────

TEST_P(ModifyOnALiveHost, WithoutAnExecutorTheGatesJudgeTheSameWay)
{
  for (const Kind kind : {Kind::Limit, Kind::StopMarket, Kind::StopLimit, Kind::TrailingPercent})
  {
    SCOPED_TRACE(nameOf(kind));
    Bench bench(GetParam());
    bench.withGates();
    const uint64_t id = bench.place(kind, kSell, 10.0);
    Resting order{bench, id, termsOf(kind, kSell), kSell, 10.0};
    order.hasExecutor = false;
    const double own = order.terms.workingPrice();
    const double other = moved(kind, kSell, Move::Better);
    bench.reportFill(id, 4.0);

    for (const char refusing : {'k', 'v', 'r'})
    {
      bench.gates.refusing = refusing;
      EXPECT_OUTCOME(bench.modify(id, own, 8), order.dropped(own, 8, refusing));
      EXPECT_OUTCOME(bench.modify(id, other, 6), order.dropped(other, 6, refusing));
    }
    EXPECT_OUTCOME(bench.modify(id, own, 6), order.sent(own, 6, false));
    EXPECT_OUTCOME(bench.modify(id, own, 5), order.sent(own, 5, false));

    // Seen without an executor, a Modify still moves the line.
    EXPECT_OUTCOME(bench.modify(id, own, 5.5), order.dropped(own, 5.5, 'r'));
    bench.gates.refusing = 0;
    EXPECT_OUTCOME(bench.modify(id, other, 7), order.sent(other, 7, true));
    bench.gates.refusing = 'r';
    order.take(other, 7);
    EXPECT_OUTCOME(bench.modify(id, other, 7), order.sent(other, 7, false));
    EXPECT_OUTCOME(bench.modify(id, own, 7), order.dropped(own, 7, 'r'));
  }
}

TEST_P(ModifyOnALiveHost, WithoutAnExecutorOneGateIsEnoughToKeepTheRecord)
{
  for (const char gate : {'k', 'v', 'r'})
  {
    SCOPED_TRACE(gateName(gate));
    Bench bench(GetParam());
    bench.setKillSwitch(gate == 'k');
    bench.setOrderValidator(gate == 'v');
    bench.setRiskManager(gate == 'r');
    Resting order = buyLimit(bench, 3.0);
    order.hasExecutor = false;
    bench.gates.refusing = gate;
    Outcome want = order.dropped(90, 100, gate);
    want.asked = std::string(1, gate);
    want.saw.resize(1);
    EXPECT_OUTCOME(bench.modify(order.id, 90, 100), want);
    EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.sent(90, 3, false));
  }
}

TEST_P(ModifyOnALiveHost, WithoutAnExecutorAnOrderOffTheRecordIsHiddenFromOnSignal)
{
  struct Case
  {
    const char* name;
    std::function<uint64_t(Bench&)> make;
  };
  const auto limit = [](Bench& b)
  { return b.place(Kind::Limit, kBuy, 3.0); };
  const Case cases[] = {
      {"never placed", [](Bench&)
       { return uint64_t{12345}; }},
      {"cancelled", [&](Bench& b)
       {
         const uint64_t id = limit(b);
         b.strategies[0]->emitCancel(id);
         return id;
       }},
      {"all cancelled", [&](Bench& b)
       {
         const uint64_t id = limit(b);
         b.strategies[0]->emitCancelAll(b.symbols[0]);
         return id;
       }},
      {"reported closed", [&](Bench& b)
       {
         const uint64_t id = limit(b);
         b.orderClosed(id);
         return id;
       }},
      {"reported closed from on_signal", [&](Bench& b)
       {
         b.signalHook = [&b](const Signal& s)
         { b.orderClosed(s.orderId); };
         const uint64_t id = limit(b);
         b.signalHook = nullptr;
         return id;
       }},
      {"refused by a gate", [&](Bench& b)
       {
         b.gates.refusing = 'r';
         const uint64_t id = limit(b);
         b.gates.refusing = 0;
         return id;
       }},
      {"a market order", [](Bench& b)
       { return b.strategies[0]->emitMarketBuy(b.symbols[0], Quantity::fromDouble(3.0)); }},
      {"an IOC order", [](Bench& b)
       {
         return b.strategies[0]->emitLimitBuy(b.symbols[0], Price::fromDouble(90.0),
                                              Quantity::fromDouble(3.0), lrvx::TimeInForce::IOC);
       }},
      {"the first leg of an IOC OCO", [](Bench& b)
       {
         const uint64_t id = (uint64_t{1} << 32) + 900;
         b.emit(lrvx::Signal::oco(b.symbols[0], lrvx::Side::SELL, lrvx::Price::fromDouble(110.0),
                                  lrvx::Price::fromDouble(120.0),
                                  lrvx::Quantity::fromDouble(3.0), id)
                    .withTimeInForce(lrvx::TimeInForce::IOC));
         return id;
       }},
      {"sent to an executor since detached", [&](Bench& b)
       {
         b.withExecutor();
         const uint64_t id = limit(b);
         b.setExecutor(nullptr);
         return id;
       }},
      {"placed before any gate was attached", [&](Bench& b)
       {
         b.setGates(false);
         const uint64_t id = limit(b);
         b.setGates(true);
         return id;
       }},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Bench bench(GetParam());
    bench.withGates();
    const uint64_t id = c.make(bench);
    expectUnknownToTheGates(bench.modify(id, 90, 100), id);
    expectUnknownToTheGates(bench.modify(id, 90, 1), id);
  }
}

TEST_P(ModifyOnALiveHost, WithoutAnExecutorTheFirstOcoLegIsJudgedAsTheLimitOrderItIs)
{
  Bench bench(GetParam());
  bench.withGates();
  const uint64_t id = (uint64_t{1} << 32) + 900;
  bench.emit(lrvx::Signal::oco(bench.symbols[0], lrvx::Side::SELL, lrvx::Price::fromDouble(110.0),
                               lrvx::Price::fromDouble(120.0), lrvx::Quantity::fromDouble(3.0),
                               id));
  Terms at110 = termsOf(Kind::Limit, kSell);
  at110.price = 110;
  Resting leg{bench, id, at110, kSell, 3.0};
  leg.hasExecutor = false;
  bench.gates.refusing = 'v';
  EXPECT_OUTCOME(bench.modify(id, 110, 4), leg.dropped(110, 4, 'v'));
  EXPECT_OUTCOME(bench.modify(id, 120, 3), leg.dropped(120, 3, 'v'));
  EXPECT_OUTCOME(bench.modify(id, 110, 3), leg.sent(110, 3, false));
}

// The venue fills it or drops it at once, so neither leg is there to modify.
TEST_P(ModifyOnALiveHost, TheLegsOfAnOcoThatCannotRestAreUnknown)
{
  for (const lrvx::TimeInForce tif : {lrvx::TimeInForce::IOC, lrvx::TimeInForce::FOK, lrvx::TimeInForce::GTC})
  {
    SCOPED_TRACE(static_cast<int>(tif));
    Bench bench(GetParam());
    bench.withGates().withExecutor();
    const uint64_t firstId = (uint64_t{1} << 32) + 900;
    bench.emit(lrvx::Signal::oco(bench.symbols[0], lrvx::Side::SELL, lrvx::Price::fromDouble(110.0),
                                 lrvx::Price::fromDouble(120.0), lrvx::Quantity::fromDouble(3.0), firstId)
                   .withTimeInForce(tif));
    ASSERT_EQ(bench.placed().size(), 2u) << "the executor gets both all the same";
    const uint64_t secondId = bench.placed()[1].id;
    const bool rests = tif == lrvx::TimeInForce::GTC;
    for (const auto& [id, price] : {std::pair{firstId, 110.0}, std::pair{secondId, 120.0}})
    {
      SCOPED_TRACE(price);
      const Outcome same = bench.modify(id, price, 3);
      const Outcome grown = bench.modify(id, price, 4);
      EXPECT_EQ(same.asked, "");
      EXPECT_EQ(grown.asked, rests ? "kvr" : "");
      for (const Outcome& got : {same, grown})
      {
        EXPECT_EQ(got.replaced.size(), rests ? 1u : 0u) << got.describe();
        EXPECT_EQ(got.error.find("[unknown_order]") != std::string::npos, !rests) << got.describe();
      }
    }
  }
}

// Taking away an executor that is not there takes nothing away.
TEST_P(ModifyOnALiveHost, NoExecutorInPlaceOfNoneLeavesTheRecordToTheGates)
{
  Bench bench(GetParam());
  bench.withGates();
  Resting order = buyLimit(bench, 3.0);
  order.hasExecutor = false;
  bench.reportFill(order.id, 1.0);
  bench.setExecutor(nullptr);
  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.dropped(90, 3, 'r'));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 2), order.sent(90, 2, false));

  bench.gates.refusing = 0;
  bench.withExecutor();
  EXPECT_OUTCOME(bench.modify(order.id, 90, 2), unknownToTheExecutor(order.id));
  const Resting sent = buyLimit(bench, 3.0);
  EXPECT_OUTCOME(bench.modify(sent.id, 90, 3), sent.sent(90, 3, false));
  bench.setExecutor(nullptr);
  expectUnknownToTheGates(bench.modify(sent.id, 90, 3), sent.id);
  bench.setExecutor(nullptr);
  expectUnknownToTheGates(bench.modify(sent.id, 90, 3), sent.id);
}

// What was known of an order holds while somebody watches it: a gate, or the
// executor that works it.
TEST_P(ModifyOnALiveHost, TheRecordLastsWhileAGateOrTheExecutorStays)
{
  struct Case
  {
    const char* name;
    bool hasExecutor;
    std::function<void(Bench&)> change;
    bool kept;
  };
  const Case cases[] = {
      {"one gate for another of its kind", false,
       [](Bench& b)
       {
         b.setOrderValidator(false);
         b.setRiskManager(false);
         {
           const ScopedKillSwitch other(b, [](const Signal&) {});
         }
         b.setGates(true);
       },
       true},
      {"two of three detached", false,
       [](Bench& b)
       {
         b.setKillSwitch(false);
         b.setOrderValidator(false);
       },
       true},
      {"handed from the first gate to the last", false,
       [](Bench& b)
       {
         b.setOrderValidator(false);
         b.setRiskManager(false);
         b.setRiskManager(true);
         b.setKillSwitch(false);
       },
       true},
      {"left to the validator alone for a while", false,
       [](Bench& b)
       {
         b.setKillSwitch(false);
         b.setRiskManager(false);
         b.setRiskManager(true);
         b.setOrderValidator(false);
       },
       true},
      {"all detached and attached again", false,
       [](Bench& b)
       {
         b.setGates(false);
         b.setGates(true);
       },
       false},
      {"all detached and attached again beside an executor", true,
       [](Bench& b)
       {
         b.setGates(false);
         b.setGates(true);
       },
       true},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Bench bench(GetParam());
    bench.withGates();
    if (c.hasExecutor)
    {
      bench.withExecutor();
    }
    Resting order = buyLimit(bench, 3.0);
    order.hasExecutor = c.hasExecutor;
    c.change(bench);
    bench.gates.refusing = 'r';
    if (!c.kept)
    {
      expectUnknownToTheGates(bench.modify(order.id, 90, 3), order.id);
      continue;
    }
    const Outcome grown = bench.modify(order.id, 90, 4);
    EXPECT_NE(grown.error.find("[risk_manager]"), std::string::npos) << grown.describe();
    EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.sent(90, 3, false));
  }
}

// The strategies of an engine share its gates and its record.
TEST_P(ModifyOnALiveHost, WithoutAnExecutorAStrategyIsJudgedOnAnothersOrderToo)
{
  Bench bench(GetParam());
  bench.withGates();
  const uint64_t id = bench.place(Kind::StopMarket, kSell, 3.0, /*strategy=*/0);
  Resting order{bench, id, termsOf(Kind::StopMarket, kSell), kSell, 3.0};
  order.hasExecutor = false;
  bench.reportFill(id, 1.0);
  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(id, 90, 3, /*strategy=*/1), order.dropped(90, 3, 'r'));
  EXPECT_OUTCOME(bench.modify(id, 90, 2, /*strategy=*/1), order.sent(90, 2, false));
  EXPECT_OUTCOME(bench.modify(id, 90, 2.5, /*strategy=*/0), order.dropped(90, 2.5, 'r'));
}

// While no gate watched, the host may have made the order smaller. Its old
// size must not let a growth back to it through once a gate watches again.
TEST_P(ModifyOnALiveHost, AGateAttachedAgainDoesNotTrustAStaleSize)
{
  Bench bench(GetParam());
  bench.withGates();
  const Resting order = buyLimit(bench, 3.0);
  bench.setGates(false);
  EXPECT_EQ(bench.modify(order.id, 90, 1).onSignal, 1u);
  bench.setGates(true);
  bench.gates.refusing = 'k';
  const Outcome got = bench.modify(order.id, 90, 3);
  EXPECT_EQ(got.onSignal, 0u) << got.describe();
  EXPECT_NE(got.error, "") << got.describe();
}

TEST_P(ModifyOnALiveHost, WithNeitherGateNorExecutorOnSignalSeesEveryId)
{
  Bench bench(GetParam());
  Outcome want;
  want.onSignal = want.pnl = want.stored = 1;
  const Resting order = buyLimit(bench, 3.0);
  EXPECT_OUTCOME(bench.modify(order.id, 90, 100), want);
  EXPECT_OUTCOME(bench.modify(order.id, 95, 1), want);
  bench.strategies[0]->emitCancel(order.id);
  EXPECT_OUTCOME(bench.modify(order.id, 90, 100), want);
  for (uint64_t id = 1; id <= 200; ++id)
  {
    EXPECT_OUTCOME(bench.modify(id << 30, 90, 100), want);
  }
}

// ── From inside on_signal ────────────────────────────────────

// A host that routes orders itself has the order as soon as on_signal hands it
// over, and may answer with a Modify before that call returns. The order is on
// record by then, and what the Modify left there is not overwritten when the
// outer call goes on.
TEST_P(ModifyOnALiveHost, FromInsideOnSignalAHostWithoutAnExecutorFindsTheOrder)
{
  Bench bench(GetParam());
  bench.withGates();
  std::vector<Outcome> nested;
  bench.signalHook = [&](const Signal& s)
  {
    if (s.type == SignalType::Limit)
    {
      bench.gates.refusing = 'r';
      nested.push_back(bench.modify(s.orderId, 90, 100));
      nested.push_back(bench.modify(s.orderId, 90, 2));
    }
  };
  Resting order = buyLimit(bench, 3.0);
  order.hasExecutor = false;
  bench.signalHook = nullptr;

  ASSERT_EQ(nested.size(), 2u);
  EXPECT_OUTCOME(nested[0], order.dropped(90, 100, 'r'));
  EXPECT_OUTCOME(nested[1], order.sent(90, 2, false));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.dropped(90, 3, 'r'));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 2), order.sent(90, 2, false));
}

// An executor gets the order after on_signal returned. Until then it has
// nothing to replace, and a replacement sent ahead of the order would be
// undone by the order itself.
TEST_P(ModifyOnALiveHost, FromInsideOnSignalAnExecutorWithoutTheOrderIsSentNothing)
{
  for (const bool gated : {false, true})
  {
    SCOPED_TRACE(gated ? "gates attached" : "no gates");
    Bench bench(GetParam());
    bench.setGates(gated);
    bench.withExecutor();
    std::vector<Outcome> nested;
    bench.signalHook = [&](const Signal& s)
    {
      if (s.type == SignalType::Limit)
      {
        bench.gates.refusing = 'r';
        nested.push_back(bench.modify(s.orderId, 91, 5));
        nested.push_back(bench.modify(s.orderId, 90, 2));
      }
    };
    const Resting order = buyLimit(bench, 3.0);
    bench.signalHook = nullptr;

    ASSERT_EQ(nested.size(), 2u);
    EXPECT_OUTCOME(nested[0], unknownToTheExecutor(order.id));
    EXPECT_OUTCOME(nested[1], unknownToTheExecutor(order.id));
    ASSERT_EQ(bench.placed().size(), 1u);
    EXPECT_EQ(bench.placed()[0].quantity.raw(), raw(3.0));
    EXPECT_EQ(bench.placed()[0].price.raw(), raw(90.0));
    EXPECT_OUTCOME(bench.modify(order.id, 90, 3), order.sent(90, 3, false));
  }
}

TEST_P(ModifyOnALiveHost, AFillReportedFromInsideOnSignalIsCounted)
{
  Bench bench(GetParam());
  bench.withGates();
  bench.signalHook = [&](const Signal& s)
  {
    if (s.type == SignalType::Limit)
    {
      bench.reportFill(s.orderId, 4.0);
    }
  };
  Resting order = buyLimit(bench, 10.0);
  order.hasExecutor = false;
  bench.signalHook = nullptr;
  bench.gates.refusing = 'r';
  EXPECT_OUTCOME(bench.modify(order.id, 90, 8), order.dropped(90, 8, 'r'));
  EXPECT_OUTCOME(bench.modify(order.id, 90, 6), order.sent(90, 6, false));
}

INSTANTIATE_TEST_SUITE_P(LiveHosts, ModifyOnALiveHost,
                         ::testing::Values(Host::SyncRunner, Host::LiveEngine),
                         [](const auto& info)
                         { return nameOf(info.param); });

// A started engine: the strategy emits on its own thread and the fill comes
// in from another one.
TEST(ModifyOnAStartedEngine, TheEmittingThreadReadsTheRefusal)
{
  Bench bench(Host::LiveEngine);
  bench.withGates().withExecutor();
  uint64_t id = 0;
  std::vector<Outcome> outcomes;
  std::function<void()> step;
  bench.tradeHook = [&]
  { step(); };
  const auto run = [&](std::function<void()> s)
  {
    step = std::move(s);
    bench.liveEngine().publishTrade(lrvx::test_support::tradeAt(bench.symbols[0], kMarket));
    bench.liveEngine().drain();
  };
  bench.liveEngine().start();
  run([&]
      { id = bench.place(Kind::Limit, kBuy, 10.0); });
  bench.reportFill(id, 4.0);
  bench.liveEngine().drain();
  run([&]
      {
        bench.gates.refusing = 'k';
        outcomes.push_back(bench.modify(id, 90, 8));
        outcomes.push_back(bench.modify(id, 90, 6)); });
  bench.liveEngine().stop();

  const Resting order{bench, id, termsOf(Kind::Limit, kBuy), kBuy, 6.0};
  ASSERT_EQ(outcomes.size(), 2u);
  EXPECT_OUTCOME(outcomes[0], order.dropped(90, 8, 'k'));
  EXPECT_OUTCOME(outcomes[1], order.sent(90, 6, false));
}

// ── The backtest runner ──────────────────────────────────────

class ModifyInABacktest : public ModifyOnEveryHost
{
};

TEST_P(ModifyInABacktest, AnIdNobodyHoldsIsAnsweredByTheExecutorEveryTime)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        const Resting order = buyLimit(bench, 3.0);
        bench.strategies[0]->emitCancel(order.id);
        bench.gates.refusing = 'k';
        for (const uint64_t id : {order.id, uint64_t{12345}})
        {
          for (const double qty : {1.0, 100.0})
          {
            SCOPED_TRACE("order " + std::to_string(id) + ", quantity " + std::to_string(qty));
            bench.simRefused.clear();
            bench.fake.replacedIds.clear();
            const Outcome got = bench.modify(id, 90, qty);
            EXPECT_EQ(got.asked, "");
            EXPECT_EQ(got.error, "");
            if (GetParam() == Host::Simulator)
            {
              EXPECT_EQ(bench.simRefused,
                        std::vector<std::string>{std::to_string(id) + " unknown_order"});
              EXPECT_TRUE(got.replaced.empty());
            }
            else
            {
              EXPECT_EQ(bench.fake.replacedIds, std::vector<uint64_t>{id});
            }
          }
        }
      });
}

// An order that was refused was never placed, and one that a gate had cancelled
// is gone: a Modify of it is the executor's to answer, and leaves nothing behind
// that the next one could be judged against.
TEST_P(ModifyInABacktest, AnOrderThatNeverRestedOrLeftIsAnsweredByTheExecutor)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  const auto expectAnswered = [&](uint64_t id, const char* asked)
  {
    bench.simRefused.clear();
    bench.fake.replacedIds.clear();
    const Outcome got = bench.modify(id, 90, 5);
    EXPECT_EQ(got.asked, asked);
    EXPECT_EQ(got.error, "");
    if (GetParam() == Host::Simulator)
    {
      EXPECT_EQ(bench.simRefused, std::vector<std::string>{std::to_string(id) + " unknown_order"});
    }
    else
    {
      EXPECT_EQ(bench.fake.replacedIds, std::vector<uint64_t>{id});
    }
    return got.replaced;
  };
  bench.session(
      [&]
      {
        bench.gates.refusing = 'r';
        const uint64_t refused = bench.place(Kind::Limit, kBuy, 3.0);
        expectAnswered(refused, "");
        expectAnswered(refused, "");
        bench.gates.refusing = 0;

        expectAnswered(
            bench.strategies[0]->emitMarketBuy(bench.symbols[0], Quantity::fromDouble(3.0)), "");

        const uint64_t stop = bench.place(Kind::StopMarket, kSell, 3.0);
        ScopedKillSwitch cancelling(bench, [&](const Signal& s)
                                    { bench.strategies[0]->emitCancel(s.orderId); });
        // What is sent says no more of the order than the next request does.
        const auto sent = expectAnswered(stop, "vr");
        EXPECT_EQ(sent, expectAnswered(stop, ""));
      });
}

TEST_P(ModifyInABacktest, ACancelAllLeavesTheOrdersOfOtherSymbolsToBeJudged)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        const Resting gone = buyLimit(bench, 3.0);
        const Resting stays{bench,
                            bench.strategies[0]->emitLimitBuy(
                                bench.symbols[1], Price::fromDouble(90.0), Quantity::fromDouble(3.0)),
                            termsOf(Kind::Limit, kBuy), kBuy, 3.0, /*strategy=*/1};
        bench.strategies[0]->emitCancelAll(bench.symbols[0]);
        bench.gates.refusing = 'k';
        const Outcome got = bench.modify(gone.id, 90, 100);
        EXPECT_EQ(got.asked, "");
        EXPECT_EQ(got.error, "");
        EXPECT_OUTCOME(bench.modify(stays.id, 90, 3), stays.sent(90, 3, false));
        EXPECT_OUTCOME(bench.modify(stays.id, 90, 100), stays.dropped(90, 100, 'k'));
      });
}

TEST_P(ModifyInABacktest, AnOrderOfAnEarlierRunIsUnknown)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  uint64_t id = 0;
  bench.session([&]
                { id = bench.place(Kind::Limit, kBuy, 3.0); });
  bench.session(
      [&]
      {
        bench.gates.refusing = 'k';
        const Outcome got = bench.modify(id, 90, 100);
        EXPECT_EQ(got.asked, "");
        EXPECT_EQ(got.error, "");
      });
}

TEST_P(ModifyInABacktest, AKillSwitchThatSaidNoStaysTriggered)
{
  Bench bench(GetParam());
  bench.withGates().withExecutor();
  bench.session(
      [&]
      {
        const Resting order = buyLimit(bench, 3.0);
        ASSERT_EQ(bench.placed().size(), 1u);
        bench.gates.refusing = 'k';
        EXPECT_OUTCOME(bench.modify(order.id, 90, 100), order.dropped(90, 100, 'k'));
        bench.gates.refusing = 0;

        EXPECT_OUTCOME(bench.modify(order.id, 90, 4), order.dropped(90, 4, 'k'));
        lastRefusal.clear();
        bench.place(Kind::Limit, kBuy, 1.0);
        const std::string why = lastRefusal;
        EXPECT_NE(why.find("[kill_switch]"), std::string::npos) << why;
        EXPECT_EQ(bench.placed().size(), 1u);

        EXPECT_OUTCOME(bench.modify(order.id, 90, 2), order.sent(90, 2, false));
      });
}

INSTANTIATE_TEST_SUITE_P(BacktestHosts, ModifyInABacktest,
                         ::testing::Values(Host::Simulator, Host::CustomExecutor),
                         [](const auto& info)
                         { return nameOf(info.param); });

constexpr Bench::Bar kQuiet{100, 100.5, 99.5, 100};

// The size and the price that trade in the end are the ones that passed.
TEST(ModifyInABarReplay, ARefusedOneLeavesTheOldOrderToFill)
{
  struct Case
  {
    Kind kind;
    double through;  // a price that is marketable at 100
    Bench::Bar reaches;
  };
  const Case cases[] = {{Kind::Limit, 101, {100, 100.5, 89, 100}},
                        {Kind::StopMarket, 99, {100, 111, 99.5, 100}}};
  for (const Case& c : cases)
  {
    for (const char refusing : {'k', 'v', 'r'})
    {
      SCOPED_TRACE(nameOf(c.kind) + ", " + gateName(refusing) + " refuses");
      Bench bench(Host::Simulator);
      bench.withGates();
      Resting order{bench, 0, termsOf(c.kind, kBuy), kBuy, 1.0};
      bench.replayBars({kQuiet, kQuiet, kQuiet, c.reaches, kQuiet},
                       [&](size_t bar)
                       {
                         if (bar == 0)
                         {
                           order.id = bench.place(c.kind, kBuy, 1.0);
                         }
                         else if (bar == 1)
                         {
                           bench.gates.refusing = refusing;
                           const double own = order.terms.workingPrice();
                           EXPECT_OUTCOME(bench.modify(order.id, own, 100),
                                          order.dropped(own, 100, refusing));
                           EXPECT_OUTCOME(bench.modify(order.id, c.through, 1),
                                          order.dropped(c.through, 1, refusing));
                         }
                         else if (bar == 2)
                         {
                           EXPECT_TRUE(bench.simFilled.empty()) << "it moved into the market";
                         }
                       });
      ASSERT_EQ(bench.simFilled.size(), 1u);
      EXPECT_EQ(bench.simFilled[0].id, order.id);
      EXPECT_EQ(bench.simFilled[0].quantity.raw(), raw(1.0));
      EXPECT_EQ(bench.strategies[0]->position(bench.symbols[0]).raw(), raw(1.0));
    }
  }
}

// An order sent from on_bar waits for the next bar's open. Until then it is
// held by the simulator and can be modified like any other.
TEST(ModifyInABarReplay, AnOrderHeldForTheNextOpenIsJudgedToo)
{
  struct Case
  {
    const char* name;
    std::function<uint64_t(Bench&)> place;
    Terms terms;
  };
  Terms market;
  market.signalType = SignalType::Market;
  market.orderType = lrvx::OrderType::MARKET;
  const Case cases[] = {
      {"limit", [](Bench& b)
       { return b.place(Kind::Limit, kBuy, 1.0); },
       termsOf(Kind::Limit, kBuy)},
      {"market", [](Bench& b)
       { return b.strategies[0]->emitMarketBuy(b.symbols[0], Quantity::fromDouble(1.0)); },
       market},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Bench bench(Host::Simulator);
    bench.withGates();
    bench.replayBars({kQuiet, {100, 100.5, 89, 100}},
                     [&](size_t bar)
                     {
                       if (bar != 0)
                       {
                         return;
                       }
                       const uint64_t id = c.place(bench);
                       const Resting order{bench, id, c.terms, kBuy, 1.0};
                       bench.gates.refusing = 'r';
                       const double own = c.terms.price;
                       EXPECT_OUTCOME(bench.modify(id, own, 100), order.dropped(own, 100, 'r'));
                       EXPECT_OUTCOME(bench.modify(id, own, 1), order.sent(own, 1, false));
                     });
    EXPECT_EQ(bench.strategies[0]->position(bench.symbols[0]).raw(), raw(1.0));
  }
}

// The trigger moves with the market; the one it was placed with is history.
TEST(ModifyInABarReplay, ATrailingStopIsJudgedByTheTriggerItHasNow)
{
  Bench bench(Host::Simulator);
  bench.withGates();
  uint64_t id = 0;
  bench.replayBars({kQuiet, {100, 110, 100, 110}, {110, 110, 109.5, 110}},
                   [&](size_t bar)
                   {
                     if (bar == 0)
                     {
                       id = bench.place(Kind::Trailing, kSell, 1.0);
                     }
                     else if (bar == 1)
                     {
                       // 5 below the high of 110; it started 5 below the open.
                       const Resting order{bench, id, termsOf(Kind::Trailing, kSell).movedTo(105),
                                           kSell, 1.0};
                       bench.gates.refusing = 'r';
                       EXPECT_OUTCOME(bench.modify(id, 95, 1), order.dropped(95, 1, 'r'));
                       EXPECT_OUTCOME(bench.modify(id, 105, 2), order.dropped(105, 2, 'r'));
                       EXPECT_OUTCOME(bench.modify(id, 105, 1), order.sent(105, 1, false));
                     }
                   });
}

TEST(ModifyInABarReplay, EveryTrailingStopIsJudgedByItsOwnTrigger)
{
  Bench bench(Host::Simulator);
  bench.withGates();
  uint64_t near = 0;
  uint64_t far = 0;
  bench.replayBars({kQuiet, {100, 110, 100, 110}, {110, 110, 109.5, 110}},
                   [&](size_t bar)
                   {
                     if (bar == 0)
                     {
                       near = bench.place(Kind::Trailing, kSell, 1.0);
                       far = bench.place(Kind::TrailingPercent, kSell, 1.0);
                     }
                     else if (bar == 1)
                     {
                       // 5 and 5 percent below the high of 110.
                       const Resting first{bench, near, termsOf(Kind::Trailing, kSell), kSell, 1.0};
                       const Resting second{bench, far, termsOf(Kind::TrailingPercent, kSell),
                                            kSell, 1.0};
                       bench.gates.refusing = 'r';
                       EXPECT_OUTCOME(bench.modify(near, 104.5, 1), first.dropped(104.5, 1, 'r'));
                       EXPECT_OUTCOME(bench.modify(far, 105, 1), second.dropped(105, 1, 'r'));
                       EXPECT_OUTCOME(bench.modify(near, 105, 1), first.sent(105, 1, false));
                       EXPECT_OUTCOME(bench.modify(far, 104.5, 1), second.sent(104.5, 1, false));
                     }
                   });
}

// An executor of the host's own gets a trailing stop with the trigger it is
// modified to, 0 included, and is told the callback rate it was placed with.
TEST(ModifyOnAHostsOwnExecutor, ATrailingStopKeepsItsRateAndIsJudgedByTheTriggerLastSent)
{
  for (const Host host : {Host::SyncRunner, Host::LiveEngine, Host::CustomExecutor})
  {
    SCOPED_TRACE(nameOf(host));
    Bench bench(host);
    bench.withGates().withExecutor();
    bench.session(
        [&]
        {
          Resting order{bench, bench.place(Kind::TrailingPercent, kSell, 3.0),
                        termsOf(Kind::TrailingPercent, kSell), kSell, 3.0};
          EXPECT_OUTCOME(bench.modify(order.id, 95, 3), order.sent(95, 3, true));
          bench.gates.refusing = 'v';
          EXPECT_OUTCOME(bench.modify(order.id, 95, 2), order.sent(95, 2, false));
          EXPECT_OUTCOME(bench.modify(order.id, 0, 2), order.dropped(0, 2, 'v'));
          EXPECT_EQ(bench.fake.replacedBps, (std::vector<int32_t>{500, 500}));
        });
  }
}

// ── The backtest runner, trade by trade ──────────────────────

class TradesReader : public lrvx::replay::IMultiSegmentReader
{
 public:
  // {price, quantity}, each a sell into the bid. A book comes first that shows
  // nothing at the prices they trade at: an order there is next in line. Right
  // before each trade of `bookBefore` comes an empty one.
  TradesReader(SymbolId symbol, const std::vector<std::pair<double, double>>& trades,
               const std::set<size_t>& bookBefore = {})
  {
    const auto addBook = [&](int64_t atNs)
    {
      lrvx::replay::ReplayEvent book{};
      book.type = lrvx::replay::EventType::BookSnapshot;
      book.timestamp_ns = atNs;
      book.book_header.symbol_id = symbol;
      book.book_header.exchange_ts_ns = atNs;
      return &_events.emplace_back(book);
    };
    lrvx::replay::ReplayEvent* const first = addBook(1);
    first->bids = {{Price::fromDouble(1.0).raw(), Quantity::fromDouble(1.0).raw()}};
    first->asks = {{Price::fromDouble(1000.0).raw(), Quantity::fromDouble(1.0).raw()}};
    int64_t atNs = 0;
    for (size_t trade = 0; trade < trades.size(); ++trade)
    {
      const auto& [price, qty] = trades[trade];
      atNs += 1'000'000;
      if (bookBefore.contains(trade))
      {
        addBook(atNs);
      }
      lrvx::replay::ReplayEvent ev{};
      ev.type = lrvx::replay::EventType::Trade;
      ev.timestamp_ns = atNs;
      ev.trade.symbol_id = symbol;
      ev.trade.price_raw = Price::fromDouble(price).raw();
      ev.trade.qty_raw = Quantity::fromDouble(qty).raw();
      ev.trade.side = 1;
      ev.trade.exchange_ts_ns = ev.timestamp_ns;
      _events.push_back(ev);
    }
  }
  uint64_t forEach(EventCallback callback) override
  {
    uint64_t n = 0;
    for (const auto& ev : _events)
    {
      if (!callback(ev))
      {
        break;
      }
      ++n;
    }
    return n;
  }
  uint64_t forEachFrom(int64_t, EventCallback callback) override { return forEach(callback); }
  const std::vector<lrvx::replay::SegmentInfo>& segments() const override { return _segments; }
  uint64_t totalEvents() const override { return _events.size(); }

 private:
  std::vector<lrvx::replay::ReplayEvent> _events;
  std::vector<lrvx::replay::SegmentInfo> _segments;
};

class ScriptedStrategy : public lrvx::Strategy
{
 public:
  ScriptedStrategy(SymbolId symbol, const lrvx::SymbolRegistry& registry)
      : Strategy(1, std::vector<SymbolId>{symbol}, registry)
  {
  }
  using Strategy::emitCancel;
  using Strategy::emitLimitBuy;
  using Strategy::emitLimitSell;
  using Strategy::emitMarketBuy;
  using Strategy::emitModify;
  using Strategy::emitStopLimit;
  using Strategy::emitStopMarket;
  using Strategy::emitTrailingStop;
  std::function<void(size_t)> script;
  size_t seen() const { return _seen; }

  // Takes a step after every trade of the tape, also after those an outage
  // hides from the strategy.
  void playIn(lrvx::BacktestRunner& runner)
  {
    runner.setStrategy(this);
    runner.setEventCallback(
        [this](const lrvx::replay::ReplayEvent& event, const auto&)
        {
          if (event.type == lrvx::replay::EventType::Trade)
          {
            script(_seen++);
          }
        });
  }

 private:
  size_t _seen{0};
};

// Refuses more than `most`, and says how much was asked for.
class SizeLimit : public lrvx::IOrderValidator
{
 public:
  double most{0};
  mutable std::vector<Order> asked;
  bool validate(const Order& order, std::string& reason) const override
  {
    asked.push_back(order);
    if (order.quantity.toDouble() <= most)
    {
      return true;
    }
    reason = "over the limit";
    return false;
  }
};

class ReplaceCount : public lrvx::IOrderExecutionListener
{
 public:
  ReplaceCount() : IOrderExecutionListener(77) {}
  std::vector<double> quantities;
  void onOrderReplaced(const Order&, const Order& now) override
  {
    quantities.push_back(now.quantity.toDouble());
  }
};

struct Drop
{
  OrderId id;
  SymbolId symbol;
  SignalType type;
  std::string gate, token, detail;
};

// `external`: the run is driven against an executor owned outside the runner,
// as a venue stack's is.
class ModifyInTheCppRunner : public ::testing::TestWithParam<bool>
{
 protected:
  ModifyInTheCppRunner() : outside(clock), runner(queued())
  {
    lrvx::SymbolInfo info;
    info.exchange = "test";
    info.tickSize = Price::fromDouble(0.01);
    info.symbol = "FILLER";
    registry.registerSymbol(info);
    info.symbol = "BTC";
    symbol = registry.registerSymbol(info);
    strategy = std::make_unique<ScriptedStrategy>(symbol, registry);
    strategy->playIn(runner);
    if (GetParam())
    {
      outside.setQueueModel(lrvx::QueueModel::TOB, 1);
      runner.setSimulatedExecutor(&outside, &clock);
    }
    runner.setOrderValidator(&validator);
    runner.addExecutionListener(&listener);
    runner.setSignalDropHandler(
        [this](const lrvx::BacktestRunner::SignalDrop& d)
        {
          drops.push_back({d.signal.orderId, d.signal.symbol, d.signal.type, std::string(d.gate),
                           std::string(d.token), std::string(d.detail)});
        });
  }

  static lrvx::BacktestConfig queued()
  {
    lrvx::BacktestConfig config;
    config.queueModel = lrvx::QueueModel::TOB;
    return config;
  }

  double filledOf(OrderId id)
  {
    auto& exec = GetParam() ? outside : runner.executor();
    const Order* order = exec.findOrder(id);
    return order == nullptr ? -1.0 : order->filledQuantity.toDouble();
  }

  lrvx::SymbolRegistry registry;
  SymbolId symbol{0};
  lrvx::SimulatedClock clock;
  lrvx::SimulatedExecutor outside;
  lrvx::BacktestRunner runner;
  std::unique_ptr<ScriptedStrategy> strategy;
  SizeLimit validator;
  ReplaceCount listener;
  std::vector<Drop> drops;
};

TEST_P(ModifyInTheCppRunner, WhatIsLeftIsTheSimulatorsOwnCount)
{
  const auto px = Price::fromDouble(90.0);
  const auto qty = [](double q)
  { return Quantity::fromDouble(q); };
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      id = strategy->emitLimitBuy(symbol, px, qty(10));
      validator.asked.clear();
      validator.most = 0;
    }
    else if (trade == 1)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 4.0) << "the print of 4 filled a part of it";
      strategy->emitModify(id, px, qty(8));
      ASSERT_EQ(validator.asked.size(), 1u) << "6 are left, 8 is more";
      const Order& asked = validator.asked[0];
      EXPECT_EQ(asked.id, id);
      EXPECT_EQ(asked.symbol, symbol);
      EXPECT_EQ(asked.side, Side::BUY);
      EXPECT_EQ(asked.type, OrderType::LIMIT);
      EXPECT_EQ(asked.price, px);
      EXPECT_EQ(asked.quantity, qty(8));
      EXPECT_TRUE(listener.quantities.empty());
      EXPECT_DOUBLE_EQ(filledOf(id), 4.0) << "the refusal left the order as it was";

      strategy->emitModify(id, px, qty(6.5));
      EXPECT_EQ(validator.asked.size(), 2u);
      strategy->emitModify(id, px, qty(6));
      EXPECT_EQ(validator.asked.size(), 2u) << "6 are left, 6 is not more";
      EXPECT_EQ(listener.quantities, std::vector<double>{6.0});
      strategy->emitModify(id, px, qty(6));
      EXPECT_EQ(validator.asked.size(), 2u) << "the replacement has all 6 left";
      EXPECT_EQ(listener.quantities, (std::vector<double>{6.0, 6.0}));
    }
  };
  TradesReader reader(symbol, {{100.0, 1.0}, {90.0, 4.0}});
  runner.run(reader);
  ASSERT_EQ(drops.size(), 2u);
}

TEST_P(ModifyInTheCppRunner, ADropCarriesTheOrdersSymbolAndTheValidatorsReason)
{
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 3;
      id = strategy->emitLimitBuy(symbol, Price::fromDouble(90.0), Quantity::fromDouble(3.0));
      strategy->emitModify(id, Price::fromDouble(90.0), Quantity::fromDouble(5.0));
      strategy->emitModify(id, Price::fromDouble(91.0), Quantity::fromDouble(3.0));
    }
  };
  TradesReader reader(symbol, {{100.0, 1.0}});
  runner.run(reader);

  ASSERT_EQ(drops.size(), 1u);
  EXPECT_EQ(drops[0].id, id);
  EXPECT_EQ(drops[0].symbol, symbol);
  EXPECT_EQ(drops[0].type, SignalType::Modify);
  EXPECT_EQ(drops[0].gate, "order validator");
  EXPECT_EQ(drops[0].token, "order_validator");
  EXPECT_EQ(drops[0].detail, "over the limit");
  EXPECT_EQ(listener.quantities, std::vector<double>{3.0});
}

TEST_P(ModifyInTheCppRunner, ADropNamesTheRequestAndTheSideOfTheOrder)
{
  std::vector<Signal> dropped;
  runner.setSignalDropHandler([&](const lrvx::BacktestRunner::SignalDrop& d)
                              { dropped.push_back(d.signal); });
  OrderId id = 0;
  strategy->script = [&](size_t)
  {
    validator.most = 3;
    id = strategy->emitLimitSell(symbol, Price::fromDouble(110.0), Quantity::fromDouble(3.0));
    strategy->emitModify(id, Price::fromDouble(109.0), Quantity::fromDouble(5.0));
  };
  TradesReader reader(symbol, {{100.0, 1.0}});
  runner.run(reader);

  ASSERT_EQ(dropped.size(), 1u);
  EXPECT_EQ(dropped[0].type, SignalType::Modify);
  EXPECT_EQ(dropped[0].orderId, id);
  EXPECT_EQ(dropped[0].symbol, symbol);
  EXPECT_EQ(dropped[0].side, Side::SELL);
  EXPECT_EQ(dropped[0].newPrice, Price::fromDouble(109.0));
  EXPECT_EQ(dropped[0].newQuantity, Quantity::fromDouble(5.0));
}

INSTANTIATE_TEST_SUITE_P(BuiltInAndExternalExecutor, ModifyInTheCppRunner, ::testing::Bool(),
                         [](const auto& info)
                         { return info.param ? "External" : "BuiltIn"; });

constexpr int64_t kMs = 1'000'000;

Price px(double v)
{
  return Price::fromDouble(v);
}

Quantity qty(double v)
{
  return Quantity::fromDouble(v);
}

// A request the venue has not answered yet is part of what the order will be:
// the next Modify is judged against the order with it applied. Trade i comes at
// (i + 1) ms. The orders are sells, so that none of what the gates see is a
// default.
class ModifyWhileARequestWaits : public ModifyInTheCppRunner
{
 protected:
  lrvx::SimulatedExecutor& sim() { return GetParam() ? outside : runner.executor(); }

  // Trades 1 and 2 come while the venue is down, trade 3 after it is back.
  void goDown(lrvx::OutageType type)
  {
    venue.scheduleOutageEx(3 * kMs / 2, 2 * kMs, type, lrvx::OnOutage::HOLD);
    sim().setVenueAvailability(&venue);
  }

  void run(size_t trades)
  {
    run(std::vector<std::pair<double, double>>(trades, {100.0, 1.0}));
  }

  void run(const std::vector<std::pair<double, double>>& trades)
  {
    TradesReader reader(symbol, trades);
    runner.run(reader);
  }

  OrderId sellLimit(double price, double quantity)
  {
    return strategy->emitLimitSell(symbol, px(price), qty(quantity));
  }

  OrderId sellStop(double trigger, double quantity)
  {
    return strategy->emitStopMarket(symbol, Side::SELL, px(trigger), qty(quantity));
  }

  static double worksAt(const Order& order)
  {
    const bool isLimit = order.type == OrderType::LIMIT || order.type == OrderType::STOP_LIMIT;
    return (isLimit ? order.price : order.triggerPrice).toDouble();
  }

  // The gate is shown the order with the new price and quantity, and says no.
  void expectRefused(OrderId id, OrderType type, double price, double quantity, Side side = Side::SELL)
  {
    SCOPED_TRACE("refused, to " + std::to_string(price) + " x " + std::to_string(quantity));
    const size_t dropsBefore = drops.size();
    validator.asked.clear();
    validator.most = 0;
    strategy->emitModify(id, px(price), qty(quantity));
    validator.most = 100;
    ASSERT_EQ(validator.asked.size(), 1u);
    const Order& asked = validator.asked[0];
    EXPECT_EQ(asked.id, id);
    EXPECT_EQ(asked.symbol, symbol);
    EXPECT_EQ(asked.side, side);
    EXPECT_EQ(asked.type, type);
    EXPECT_DOUBLE_EQ(worksAt(asked), price);
    EXPECT_DOUBLE_EQ(asked.quantity.toDouble(), quantity);
    ASSERT_EQ(drops.size(), dropsBefore + 1);
    EXPECT_EQ(drops.back().id, id);
    EXPECT_EQ(drops.back().symbol, symbol);
  }

  void expectPassed(OrderId id, double price, double quantity, bool isAsked)
  {
    SCOPED_TRACE("passed, to " + std::to_string(price) + " x " + std::to_string(quantity));
    const size_t dropsBefore = drops.size();
    validator.asked.clear();
    validator.most = 100;
    strategy->emitModify(id, px(price), qty(quantity));
    EXPECT_EQ(validator.asked.size(), isAsked ? 1u : 0u);
    EXPECT_EQ(drops.size(), dropsBefore);
  }

  void expectWorking(OrderId id, OrderType type, double price, double quantity)
  {
    const Order* order = sim().findOrder(id);
    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order->symbol, symbol);
    EXPECT_EQ(order->side, Side::SELL);
    EXPECT_EQ(order->type, type);
    EXPECT_DOUBLE_EQ(worksAt(*order), price);
    EXPECT_DOUBLE_EQ(order->quantity.toDouble(), quantity);
  }

  // The trigger the next Modify of a trailing stop is compared with.
  void expectTrigger(OrderId id, double trigger)
  {
    const std::optional<Order> order = sim().orderAsRequested(id);
    ASSERT_TRUE(order.has_value());
    EXPECT_DOUBLE_EQ(order->triggerPrice.toDouble(), trigger);
  }

  lrvx::VenueAvailability venue;
};

TEST_P(ModifyWhileARequestWaits, InAnOutageARefusedOneLeavesTheOrderAsItWas)
{
  goDown(lrvx::OutageType::Total);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
    }
    else if (trade == 1)
    {
      expectRefused(limit, OrderType::LIMIT, 109, 3);
      expectRefused(limit, OrderType::LIMIT, 110, 5);
      expectRefused(stop, OrderType::STOP_MARKET, 91, 3);
      expectRefused(stop, OrderType::STOP_MARKET, 90, 5);
    }
    else if (trade == 3)
    {
      expectWorking(limit, OrderType::LIMIT, 110, 3);
      expectWorking(stop, OrderType::STOP_MARKET, 90, 3);
      EXPECT_TRUE(listener.quantities.empty());
    }
  };
  run(4);
}

TEST_P(ModifyWhileARequestWaits, InAnOutageAnAcceptedOneIsWhatTheNextIsJudgedAgainst)
{
  goDown(lrvx::OutageType::Total);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
    }
    else if (trade == 1)
    {
      expectPassed(limit, 109, 5, true);
      expectPassed(stop, 91, 5, true);
    }
    else if (trade == 2)
    {
      expectRefused(limit, OrderType::LIMIT, 110, 3);
      expectRefused(limit, OrderType::LIMIT, 109, 6);
      expectPassed(limit, 109, 4, false);
      expectRefused(limit, OrderType::LIMIT, 109, 5);
      expectRefused(stop, OrderType::STOP_MARKET, 90, 3);
      expectRefused(stop, OrderType::STOP_MARKET, 91, 6);
      expectPassed(stop, 91, 5, false);
      EXPECT_TRUE(listener.quantities.empty()) << "nothing reaches a venue that is down";
    }
    else if (trade == 3)
    {
      expectWorking(limit, OrderType::LIMIT, 109, 4);
      expectWorking(stop, OrderType::STOP_MARKET, 91, 5);
    }
  };
  run(4);
}

TEST_P(ModifyWhileARequestWaits, WhenOnlySubmitsAreDownTheGatesSeeTheSame)
{
  goDown(lrvx::OutageType::SubmitOnlyDown);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
    }
    else if (trade == 1)
    {
      expectRefused(limit, OrderType::LIMIT, 109, 3);
      expectPassed(limit, 109, 5, true);
      expectRefused(stop, OrderType::STOP_MARKET, 90, 5);
      expectPassed(stop, 90, 2, false);
    }
    else if (trade == 2)
    {
      expectRefused(limit, OrderType::LIMIT, 110, 3);
      expectPassed(limit, 109, 5, false);
      expectRefused(stop, OrderType::STOP_MARKET, 90, 3);
      expectWorking(limit, OrderType::LIMIT, 110, 3);
      expectWorking(stop, OrderType::STOP_MARKET, 90, 3);
    }
  };
  run(3);
}

TEST_P(ModifyWhileARequestWaits, AnOrderPlacedInAnOutageIsJudgedAsItWasPlaced)
{
  goDown(lrvx::OutageType::Total);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 1)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
      ASSERT_EQ(sim().findOrder(limit), nullptr) << "it waits for the venue";
      expectRefused(limit, OrderType::LIMIT, 110, 4);
      expectRefused(stop, OrderType::STOP_MARKET, 91, 3);
      expectPassed(limit, 110, 2, false);
      expectPassed(stop, 91, 2, true);
    }
    else if (trade == 2)
    {
      expectRefused(limit, OrderType::LIMIT, 110, 3);
      expectPassed(limit, 109, 2, true);
      expectPassed(stop, 91, 2, false);
    }
    else if (trade == 3)
    {
      expectWorking(limit, OrderType::LIMIT, 109, 2);
      expectWorking(stop, OrderType::STOP_MARKET, 91, 2);
    }
  };
  run(4);
}

TEST_P(ModifyWhileARequestWaits, AnOrderNotAcknowledgedYetIsJudgedAsItWasPlaced)
{
  sim().setSubmitAckLatency(3 * kMs / 2, 0);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
    }
    if (trade <= 1)
    {
      ASSERT_EQ(sim().findOrder(limit), nullptr) << "the ack is not there yet";
      expectRefused(limit, OrderType::LIMIT, 110, 5);
      expectRefused(limit, OrderType::LIMIT, 109, 3);
      expectRefused(stop, OrderType::STOP_MARKET, 90, 5);
      expectRefused(stop, OrderType::STOP_MARKET, 91, 3);
    }
    else
    {
      expectWorking(limit, OrderType::LIMIT, 110, 3);
      expectWorking(stop, OrderType::STOP_MARKET, 90, 3);
      expectRefused(limit, OrderType::LIMIT, 110, 5);
    }
  };
  run(3);
}

// The venue sets the trigger when it takes the order, so any price is a move.
TEST_P(ModifyWhileARequestWaits, ATrailingStopNotAcknowledgedYetHasNoTriggerToKeep)
{
  sim().setSubmitAckLatency(3 * kMs / 2, 0);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      id = strategy->emitTrailingStop(symbol, Side::SELL, px(5), qty(3));
      expectTrigger(id, 0);
      expectRefused(id, OrderType::TRAILING_STOP, 95, 3);
      expectRefused(id, OrderType::TRAILING_STOP, 0, 4);
    }
    else if (trade == 2)
    {
      expectTrigger(id, 95);
      expectPassed(id, 95, 3, false);
    }
  };
  run(3);
}

TEST_P(ModifyWhileARequestWaits, AReplacementNotAcknowledgedYetIsWhatTheNextIsJudgedAgainst)
{
  sim().setReplaceAckLatency(3 * kMs / 2, 0);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
      expectPassed(limit, 109, 5, true);
      expectPassed(stop, 91, 2, true);
    }
    else if (trade == 1)
    {
      expectWorking(limit, OrderType::LIMIT, 110, 3);
      expectWorking(stop, OrderType::STOP_MARKET, 90, 3);
      expectRefused(limit, OrderType::LIMIT, 110, 3);
      expectRefused(limit, OrderType::LIMIT, 109, 6);
      expectPassed(limit, 109, 4, false);
      expectRefused(stop, OrderType::STOP_MARKET, 90, 2);
      expectRefused(stop, OrderType::STOP_MARKET, 91, 3);
      expectPassed(stop, 91, 2, false);
    }
    else if (trade == 3)
    {
      expectWorking(limit, OrderType::LIMIT, 109, 4);
      expectWorking(stop, OrderType::STOP_MARKET, 91, 2);
    }
  };
  run(4);
}

TEST_P(ModifyWhileARequestWaits, AReplacementBeingAcceptedIsWhatTheNextIsJudgedAgainst)
{
  struct OnAccepted : lrvx::IOrderExecutionListener
  {
    OnAccepted() : IOrderExecutionListener(78) {}
    std::function<void(OrderId)> then;
    void onOrderReplaceAccepted(const Order& old, const Order&) override { then(old.id); }
  } onAccepted;
  runner.addExecutionListener(&onAccepted);
  sim().setReplaceAckLatency(kMs / 2, 0);
  OrderId limit = 0;
  OrderId stop = 0;
  size_t accepted = 0;
  onAccepted.then = [&](OrderId id)
  {
    ++accepted;
    if (id == limit)
    {
      expectRefused(limit, OrderType::LIMIT, 110, 3);
      expectRefused(limit, OrderType::LIMIT, 109, 2);
      return;
    }
    EXPECT_EQ(id, stop);
    expectRefused(stop, OrderType::STOP_MARKET, 90, 2);
    expectRefused(stop, OrderType::STOP_MARKET, 91, 3);
  };
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
      expectPassed(limit, 109, 1, true);
      expectPassed(stop, 91, 2, true);
    }
    else if (trade == 2)
    {
      EXPECT_EQ(accepted, 2u);
      expectWorking(limit, OrderType::LIMIT, 109, 1);
      expectWorking(stop, OrderType::STOP_MARKET, 91, 2);
    }
  };
  run(3);
}

// A trailing stop is the one order whose price a Modify can leave alone, with
// a price of 0.
TEST_P(ModifyWhileARequestWaits, ATriggerLeftAloneIsTheOneAskedForBefore)
{
  sim().setReplaceAckLatency(3 * kMs / 2, 0);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      id = strategy->emitTrailingStop(symbol, Side::SELL, px(5), qty(3));
      expectTrigger(id, 95);
      expectPassed(id, 96, 4, true);
    }
    else if (trade == 1)
    {
      expectRefused(id, OrderType::TRAILING_STOP, 0, 5);
      expectPassed(id, 0, 2, false);
    }
    else if (trade == 3)
    {
      expectTrigger(id, 96);
      ASSERT_NE(sim().findOrder(id), nullptr);
      EXPECT_EQ(sim().findOrder(id)->quantity, qty(2));
      EXPECT_EQ(sim().findOrder(id)->trailingOffset, px(5));
    }
  };
  run(4);
}

TEST_P(ModifyWhileARequestWaits, AnOrderWhoseCancelIsOnItsWayIsStillJudged)
{
  sim().setCancelAckLatency(3 * kMs / 2, 0);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
      strategy->emitCancel(limit);
      strategy->emitCancel(stop);
    }
    if (trade <= 1)
    {
      expectRefused(limit, OrderType::LIMIT, 110, 5);
      expectRefused(limit, OrderType::LIMIT, 109, 3);
      expectRefused(stop, OrderType::STOP_MARKET, 90, 5);
      expectPassed(limit, 110, 3, false);
      EXPECT_EQ(listener.quantities.size(), trade + 1);
    }
    else
    {
      ASSERT_EQ(sim().findOrder(limit), nullptr) << "the cancel landed";
      expectPassed(limit, 110, 5, false);
      EXPECT_EQ(listener.quantities.size(), 2u);
    }
  };
  run(3);
}

TEST_P(ModifyWhileARequestWaits, ACancelSentInAnOutageIsNotCountedEither)
{
  goDown(lrvx::OutageType::Total);
  OrderId limit = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
    }
    else if (trade == 1)
    {
      strategy->emitCancel(limit);
      expectRefused(limit, OrderType::LIMIT, 110, 5);
      expectRefused(limit, OrderType::LIMIT, 109, 3);
    }
    else if (trade == 3)
    {
      EXPECT_EQ(sim().findOrder(limit), nullptr);
      expectPassed(limit, 110, 5, false);
    }
  };
  run(4);
}

// An order that is gone is unknown, whatever was asked of it before or since:
// no gate is asked, and the venue answers.
TEST_P(ModifyWhileARequestWaits, AnOrderCancelledByAnOutageIsNotJudged)
{
  venue.scheduleOutage(3 * kMs / 2, 2 * kMs, lrvx::OnOutage::CANCEL_ALL);
  sim().setVenueAvailability(&venue);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      id = sellLimit(110, 3);
    }
    else if (trade == 1)
    {
      ASSERT_EQ(sim().findOrder(id), nullptr);
      expectPassed(id, 109, 5, false);
      expectPassed(id, 108, 6, false);
    }
    else if (trade == 3)
    {
      EXPECT_EQ(sim().findOrder(id), nullptr);
      EXPECT_TRUE(listener.quantities.empty());
    }
  };
  run(4);
}

TEST_P(ModifyWhileARequestWaits, AnOrderCancelledBesideItsReplacementIsNotJudged)
{
  sim().setReplaceAckLatency(3 * kMs / 2, 0);
  OrderId limit = 0;
  OrderId stop = 0;
  strategy->script = [&](size_t trade)
  {
    if (trade == 0)
    {
      validator.most = 100;
      limit = sellLimit(110, 3);
      stop = sellStop(90, 3);
      expectPassed(limit, 109, 3, true);
      expectPassed(stop, 91, 3, true);
      strategy->emitCancel(limit);
      strategy->emitCancel(stop);
      expectPassed(limit, 108, 5, false);
      expectPassed(stop, 92, 5, false);
    }
    else if (trade == 2)
    {
      EXPECT_EQ(sim().findOrder(limit), nullptr);
      EXPECT_EQ(sim().findOrder(stop), nullptr);
      EXPECT_TRUE(listener.quantities.empty());
    }
  };
  run(3);
}

TEST_P(ModifyWhileARequestWaits, AnOrderFilledBesideItsReplacementIsNotJudged)
{
  for (const bool heldBack : {false, true})
  {
    SCOPED_TRACE(heldBack ? "held back by an outage" : "waiting for its ack");
    if (heldBack)
    {
      venue.scheduleOutageEx(0, 9 * kMs, lrvx::OutageType::CancelOnlyDown, lrvx::OnOutage::HOLD);
      sim().setVenueAvailability(&venue);
    }
    else
    {
      sim().setReplaceAckLatency(50 * kMs, 0);
    }
    OrderId id = 0;
    const size_t before = strategy->seen();
    strategy->script = [&](size_t trade)
    {
      validator.most = 100;
      if (trade == before)
      {
        id = strategy->emitLimitBuy(symbol, px(90), qty(3));
        expectPassed(id, 89, 5, true);
        expectPassed(id, 89, 5, false);
      }
      else
      {
        ASSERT_EQ(sim().findOrder(id), nullptr);
        expectPassed(id, 88, 6, false);
      }
    };
    run({{100.0, 1.0}, {90.0, 3.0}});
  }
}

// What an accepted Modify asked for is what is left from then on: fills from
// before are not taken off it, fills from after are.
TEST_P(ModifyWhileARequestWaits, OnlyFillsSinceTheReplacementWasAskedForAreTakenOffIt)
{
  sim().setReplaceAckLatency(50 * kMs, 0);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 0)
    {
      id = strategy->emitLimitBuy(symbol, px(90), qty(10));
    }
    else if (trade == 1)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 4.0);
      expectRefused(id, OrderType::LIMIT, 90, 7, Side::BUY);
      expectPassed(id, 90, 6, false);
      expectRefused(id, OrderType::LIMIT, 90, 7, Side::BUY);
      expectPassed(id, 90, 6, false);
    }
    else if (trade == 2)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 5.0);
      expectRefused(id, OrderType::LIMIT, 90, 6, Side::BUY);
      expectPassed(id, 90, 5, false);
      expectPassed(id, 90, 5, false);
    }
  };
  run({{100.0, 1.0}, {90.0, 4.0}, {90.0, 1.0}});
}

TEST_P(ModifyWhileARequestWaits, FillsAreCountedForWhatAVenueThatStillTradesHoldsBack)
{
  // From between the second trade and the third.
  venue.scheduleOutageEx(5 * kMs / 2, 9 * kMs, lrvx::OutageType::SubmitOnlyDown, lrvx::OnOutage::HOLD);
  sim().setVenueAvailability(&venue);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 0)
    {
      id = strategy->emitLimitBuy(symbol, px(90), qty(10));
    }
    else if (trade == 2)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 4.0);
      expectPassed(id, 90, 6, false);
      expectPassed(id, 90, 6, false);
      expectRefused(id, OrderType::LIMIT, 90, 7, Side::BUY);
    }
    else if (trade == 3)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 5.0);
      expectRefused(id, OrderType::LIMIT, 90, 6, Side::BUY);
      expectPassed(id, 90, 5, false);
    }
  };
  run({{100.0, 1.0}, {90.0, 4.0}, {100.0, 1.0}, {90.0, 1.0}});
}

// The outages that follow hold the replacement back and send it on; the fills
// counted for it before are still taken off it.
TEST_P(ModifyWhileARequestWaits, FillsAreCountedOnWhenAnOutageSendsAReplacementOn)
{
  venue.scheduleOutageEx(kMs / 2, 2 * kMs, lrvx::OutageType::SubmitOnlyDown, lrvx::OnOutage::HOLD);
  venue.scheduleOutageEx(5 * kMs / 2, kMs, lrvx::OutageType::Total, lrvx::OnOutage::HOLD);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 0)
    {
      sim().setReplaceAckLatency(50 * kMs, 0);
      id = strategy->emitLimitBuy(symbol, px(90), qty(10));
      sim().setVenueAvailability(&venue);
      expectPassed(id, 90, 6, false);
    }
    else if (trade == 4)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 2.0);
      expectRefused(id, OrderType::LIMIT, 90, 5, Side::BUY);
      expectPassed(id, 90, 4, false);
    }
  };
  run({{100.0, 1.0}, {90.0, 2.0}, {100.0, 1.0}, {100.0, 1.0}, {100.0, 1.0}});
}

TEST_P(ModifyWhileARequestWaits, FillsAreCountedOnWhenAReplacementIsHeldBackAgain)
{
  venue.scheduleOutageEx(kMs / 2, 2 * kMs, lrvx::OutageType::SubmitOnlyDown, lrvx::OnOutage::HOLD);
  venue.scheduleOutageEx(5 * kMs / 2, kMs, lrvx::OutageType::Total, lrvx::OnOutage::HOLD);
  venue.scheduleOutageEx(7 * kMs / 2, 9 * kMs, lrvx::OutageType::CancelOnlyDown, lrvx::OnOutage::HOLD);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 0)
    {
      id = strategy->emitLimitBuy(symbol, px(90), qty(10));
      sim().setVenueAvailability(&venue);
      expectPassed(id, 90, 6, false);
    }
    else if (trade == 3)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 2.0);
      expectRefused(id, OrderType::LIMIT, 90, 5, Side::BUY);
    }
    else if (trade == 4)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 3.0);
      expectRefused(id, OrderType::LIMIT, 90, 4, Side::BUY);
      expectPassed(id, 90, 3, false);
    }
  };
  run({{100.0, 1.0}, {90.0, 2.0}, {100.0, 1.0}, {100.0, 1.0}, {90.0, 1.0}});
}

TEST_P(ModifyWhileARequestWaits, AFillOfAnOrderHeldBackWithItsReplacementIsTakenOffIt)
{
  goDown(lrvx::OutageType::Total);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 1)
    {
      sim().setReplaceAckLatency(50 * kMs, 0);
      id = strategy->emitLimitBuy(symbol, px(90), qty(10));
      expectPassed(id, 90, 8, false);
    }
    else if (trade == 3)
    {
      ASSERT_DOUBLE_EQ(filledOf(id), 3.0);
      expectRefused(id, OrderType::LIMIT, 90, 6, Side::BUY);
      expectPassed(id, 90, 5, false);
    }
  };
  run({{100.0, 1.0}, {100.0, 1.0}, {100.0, 1.0}, {90.0, 3.0}});
}

// The first request an outage sends on fills, and the strategy answers with a
// Modify of an order whose own requests have not had their turn.
TEST_P(ModifyWhileARequestWaits, AFillWhileRequestsAreSentOnFindsTheOthersStillWaiting)
{
  struct OnFill : lrvx::IOrderExecutionListener
  {
    OnFill() : IOrderExecutionListener(78) {}
    std::function<void(OrderId)> then;
    void onOrderFilled(const Order& order) override { then(order.id); }
  } onFill;
  runner.addExecutionListener(&onFill);
  goDown(lrvx::OutageType::Total);
  OrderId taker = 0;
  OrderId resting = 0;
  OrderId placed = 0;
  size_t fills = 0;
  onFill.then = [&](OrderId id)
  {
    ++fills;
    EXPECT_EQ(id, taker);
    expectRefused(resting, OrderType::LIMIT, 110, 3);
    expectRefused(resting, OrderType::LIMIT, 111, 3);
    expectRefused(placed, OrderType::LIMIT, 120, 2);
    expectRefused(placed, OrderType::LIMIT, 121, 2);
  };
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 0)
    {
      resting = sellLimit(110, 3);
    }
    else if (trade == 1)
    {
      taker = strategy->emitMarketBuy(symbol, qty(1));
      expectPassed(resting, 111, 2, true);
      placed = sellLimit(120, 2);
      expectPassed(placed, 121, 1, true);
    }
    else if (trade == 3)
    {
      EXPECT_EQ(fills, 1u);
      expectWorking(resting, OrderType::LIMIT, 111, 2);
      expectWorking(placed, OrderType::LIMIT, 121, 1);
    }
  };
  run(4);
}

// A trailing stop has two triggers while a replacement waits. The one asked
// for counts, with the quantity asked for beside it.
TEST_P(ModifyWhileARequestWaits, ATrailingStopIsComparedWithTheReplacementThatWaits)
{
  for (const bool heldBack : {false, true})
  {
    for (const Side side : {Side::SELL, Side::BUY})
    {
      SCOPED_TRACE(std::string(heldBack ? "held back" : "waiting for its ack") + (side == Side::BUY ? ", buy" : ", sell"));
      const double sign = side == Side::BUY ? -1 : 1;
      const double now = 100 - sign * 5;
      const double wider = 100 - sign * 10;
      sim().setReplaceAckLatency(heldBack ? 0 : 50 * kMs, 0);
      lrvx::VenueAvailability partly;
      partly.scheduleOutageEx(0, 900 * kMs, lrvx::OutageType::CancelOnlyDown, lrvx::OnOutage::HOLD);
      strategy->script = [&](size_t)
      {
        validator.most = 100;
        const OrderId id = strategy->emitTrailingStop(symbol, side, px(5), qty(3));
        sim().setVenueAvailability(heldBack ? &partly : nullptr);
        expectTrigger(id, now);
        expectPassed(id, now, 3, false);
        expectPassed(id, wider, 10, true);
        expectTrigger(id, wider);
        expectRefused(id, OrderType::TRAILING_STOP, now, 10, side);
        expectRefused(id, OrderType::TRAILING_STOP, wider, 11, side);
        expectPassed(id, wider, 10, false);
        expectPassed(id, now, 10, true);
        expectPassed(id, now, 9, false);
      };
      run(1);
      sim().setVenueAvailability(nullptr);
    }
  }
}

TEST_P(ModifyWhileARequestWaits, ATrailingStopThatTrailedIsComparedWithWhereItStands)
{
  sim().setReplaceAckLatency(3 * kMs / 2, 0);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 0)
    {
      id = strategy->emitTrailingStop(symbol, Side::SELL, px(5), qty(3));
    }
    else if (trade == 1)
    {
      expectTrigger(id, 98);
      expectRefused(id, OrderType::TRAILING_STOP, 95, 3);
      expectPassed(id, 98, 3, false);
      expectRefused(id, OrderType::TRAILING_STOP, 98, 4);
      expectPassed(id, 99, 3, true);
    }
    else if (trade == 2)
    {
      expectTrigger(id, 99);
      expectRefused(id, OrderType::TRAILING_STOP, 98, 3);
    }
    else if (trade == 3)
    {
      // The ack is in, and the trigger is the one that trails again.
      expectTrigger(id, 99);
      expectPassed(id, 99, 3, false);
    }
    else if (trade == 5)
    {
      expectTrigger(id, 101);
      expectRefused(id, OrderType::TRAILING_STOP, 99, 3);
      expectPassed(id, 101, 3, false);
    }
  };
  run({{100, 1}, {103, 1}, {103, 1}, {103, 1}, {103, 1}, {106, 1}});
}

// A replacement that left the trigger alone names none, so the next one that
// names any is a move, to where the order stands included.
TEST_P(ModifyWhileARequestWaits, AReplacementThatLeftTheTriggerAloneNamesNoneToCompareWith)
{
  sim().setReplaceAckLatency(3 * kMs / 2, 0);
  OrderId id = 0;
  strategy->script = [&](size_t trade)
  {
    validator.most = 100;
    if (trade == 0)
    {
      id = strategy->emitTrailingStop(symbol, Side::SELL, px(5), qty(3));
      expectPassed(id, 0, 2, false);
      expectTrigger(id, 0);
      expectRefused(id, OrderType::TRAILING_STOP, 95, 2);
      expectRefused(id, OrderType::TRAILING_STOP, 0, 3);
      expectPassed(id, 0, 2, false);
    }
    else if (trade == 2)
    {
      expectTrigger(id, 95);
      expectPassed(id, 95, 2, false);
    }
  };
  run(3);
}

INSTANTIATE_TEST_SUITE_P(BuiltInAndExternalExecutor, ModifyWhileARequestWaits, ::testing::Bool(),
                         [](const auto& info)
                         { return info.param ? "External" : "BuiltIn"; });

// A listener that answers an event of an order with a Modify of that order.
// While the order is submitted, accepted or triggered it is in no book, and it
// works on after the event.
//
// Cancels are down until trade 3 and everything is while it comes, so that what
// passes is held back, and carried out at trade 4. The market is at 94 at trade
// 2, at 100 at the others.
class ModifyFromTheOrdersOwnEvent : public ModifyWhileARequestWaits
{
 protected:
  struct Events : lrvx::IOrderExecutionListener
  {
    Events() : IOrderExecutionListener(79) {}
    std::function<void(const std::string&, const Order&)> then;
    void onOrderSubmitted(const Order& order) override { then("submitted", order); }
    void onOrderAccepted(const Order& order) override { then("accepted", order); }
    void onOrderTriggered(const Order& order) override { then("triggered", order); }
    void onOrderCanceled(const Order& order) override { then("canceled", order); }
  };

  // Places a limit and a stop limit at trade 0, answers each of their events
  // with `answer`, told which event of that order it is, and ends with `check`.
  void answerEach(int64_t submitAckNs, const std::function<void(const Order&, int)>& answer,
                  const std::function<void(OrderId limit, OrderId stop)>& check)
  {
    std::map<OrderType, std::vector<std::string>> told;
    events.then = [&](const std::string& event, const Order& order)
    {
      SCOPED_TRACE(event + ", type " + std::to_string(static_cast<int>(order.type)));
      told[order.type].push_back(event);
      answer(order, static_cast<int>(told[order.type].size()));
    };
    runner.addExecutionListener(&events);
    venue.scheduleOutageEx(0, 7 * kMs / 2, lrvx::OutageType::CancelOnlyDown, lrvx::OnOutage::HOLD);
    venue.scheduleOutageEx(7 * kMs / 2, kMs, lrvx::OutageType::Total, lrvx::OnOutage::HOLD);
    sim().setVenueAvailability(&venue);
    sim().setSubmitAckLatency(submitAckNs, 0);
    OrderId limit = 0;
    OrderId stop = 0;
    size_t checks = 0;
    strategy->script = [&](size_t trade)
    {
      if (trade == 0)
      {
        validator.most = 100;
        limit = sellLimit(110, 3);
        stop = strategy->emitStopLimit(symbol, Side::SELL, px(95), px(120), qty(3));
      }
      else if (trade == 4)
      {
        ++checks;
        check(limit, stop);
      }
    };
    run({{100, 1}, {100, 1}, {94, 1}, {100, 1}, {100, 1}});
    EXPECT_EQ(checks, 1u);
    EXPECT_EQ(told[OrderType::LIMIT], (std::vector<std::string>{"submitted", "accepted"}));
    EXPECT_EQ(told[OrderType::STOP_LIMIT], (std::vector<std::string>{"submitted", "accepted", "triggered"}));
  }

  static double placedAt(const Order& order) { return order.type == OrderType::LIMIT ? 110 : 120; }

  void refuseInEach(int64_t submitAckNs)
  {
    answerEach(
        submitAckNs,
        [&](const Order& order, int)
        {
          expectRefused(order.id, order.type, placedAt(order) - 1, 3);
          EXPECT_EQ(validator.asked.at(0).triggerPrice, order.triggerPrice);
          expectRefused(order.id, order.type, placedAt(order), 5);
        },
        [&](OrderId limit, OrderId stop)
        {
          expectWorking(limit, OrderType::LIMIT, 110, 3);
          expectWorking(stop, OrderType::STOP_LIMIT, 120, 3);
          EXPECT_TRUE(listener.quantities.empty());
        });
  }

  // Each event asks for one less in price and one more in size than the last.
  void acceptInEach(int64_t submitAckNs)
  {
    answerEach(
        submitAckNs,
        [&](const Order& order, int event)
        {
          expectPassed(order.id, placedAt(order) - event + 1, 2 + event, false);
          expectPassed(order.id, placedAt(order) - event, 3 + event, true);
          expectPassed(order.id, placedAt(order) - event, 3 + event, false);
        },
        [&](OrderId limit, OrderId stop)
        {
          expectWorking(limit, OrderType::LIMIT, 108, 5);
          expectWorking(stop, OrderType::STOP_LIMIT, 117, 6);
        });
  }

  Events events;
};

TEST_P(ModifyFromTheOrdersOwnEvent, ARefusedOneLeavesTheOrderAsItWas)
{
  refuseInEach(0);
}

TEST_P(ModifyFromTheOrdersOwnEvent, ARefusedOneLeavesTheOrderAsItWasWhenAcksTakeTime)
{
  refuseInEach(kMs / 2);
}

TEST_P(ModifyFromTheOrdersOwnEvent, AnAcceptedOneIsWhatTheNextIsJudgedAgainst)
{
  acceptInEach(0);
}

TEST_P(ModifyFromTheOrdersOwnEvent, AnAcceptedOneIsWhatTheNextIsJudgedAgainstWhenAcksTakeTime)
{
  acceptInEach(kMs / 2);
}

TEST_P(ModifyFromTheOrdersOwnEvent, IsNotJudgedOnceTheOrderHasEnded)
{
  std::vector<std::string> told;
  events.then = [&](const std::string& event, const Order& order)
  {
    SCOPED_TRACE(event);
    told.push_back(event);
    if (event != "canceled")
    {
      expectRefused(order.id, OrderType::LIMIT, 110, 5);
      return;
    }
    const size_t dropsBefore = drops.size();
    validator.asked.clear();
    validator.most = 0;
    strategy->emitModify(order.id, px(110), qty(5));
    EXPECT_TRUE(validator.asked.empty());
    EXPECT_EQ(drops.size(), dropsBefore);
  };
  runner.addExecutionListener(&events);
  strategy->script = [&](size_t)
  {
    validator.most = 100;
    strategy->emitLimitSell(symbol, px(110), qty(3), lrvx::TimeInForce::IOC);
  };
  run(1);
  EXPECT_EQ(told, (std::vector<std::string>{"submitted", "accepted", "canceled"}));
}

INSTANTIATE_TEST_SUITE_P(BuiltInAndExternalExecutor, ModifyFromTheOrdersOwnEvent, ::testing::Bool(),
                         [](const auto& info)
                         { return info.param ? "External" : "BuiltIn"; });

// ── What the simulator says an order will be ─────────────────

class RequestedOrder : public ::testing::Test
{
 protected:
  static constexpr SymbolId kSymbol = 1;
  static constexpr OrderId kId = 7;
  static constexpr OrderId kOther = 8;

  RequestedOrder() : sim(clock)
  {
    sim.setQueueModel(lrvx::QueueModel::TOB, 1);
    // Nothing rests at the prices the tests trade at.
    const std::pmr::vector<lrvx::BookLevel> bids{{px(1), qty(1)}};
    const std::pmr::vector<lrvx::BookLevel> asks{{px(1000), qty(1)}};
    sim.onBookUpdate(kSymbol, bids, asks);
    trade(100, 1);
  }

  void at(int64_t ns)
  {
    clock.advanceTo(lrvx::UnixNanos::fromRaw(ns));
    trade(100, 1);
  }

  void trade(double price, double quantity)
  {
    sim.onTrade(kSymbol, px(price), qty(quantity), false);
  }

  static Order buy(OrderId id, double price, double quantity)
  {
    Order order;
    order.id = id;
    order.symbol = kSymbol;
    order.side = Side::BUY;
    order.type = OrderType::LIMIT;
    order.price = px(price);
    order.quantity = qty(quantity);
    return order;
  }

  static Order sell(OrderId id, double price, double quantity)
  {
    Order order = buy(id, price, quantity);
    order.side = Side::SELL;
    return order;
  }

  // Trades with our sells; trade() trades with our buys.
  void lift(double price, double quantity)
  {
    sim.onTrade(kSymbol, px(price), qty(quantity), true);
  }

  static Order sellStop(OrderId id, double trigger, double quantity)
  {
    Order order = buy(id, 0, quantity);
    order.side = Side::SELL;
    order.type = OrderType::STOP_MARKET;
    order.triggerPrice = px(trigger);
    return order;
  }

  void replace(OrderId id, double price, double quantity)
  {
    sim.replaceOrder(id, buy(id, price, quantity));
  }

  void goDown(int64_t startNs, int64_t durationNs)
  {
    goDown(lrvx::OutageType::Total, startNs, durationNs);
  }

  void goDown(lrvx::OutageType type, int64_t startNs, int64_t durationNs)
  {
    venue.scheduleOutageEx(startNs, durationNs, type, lrvx::OnOutage::HOLD);
    sim.setVenueAvailability(&venue);
  }

  // {limit price, quantity, filled}
  static std::vector<double> termsOf(const Order& order)
  {
    return {order.price.toDouble(), order.quantity.toDouble(), order.filledQuantity.toDouble()};
  }

  // The same for the order as requested; empty when there is none.
  std::vector<double> requested(OrderId id = kId)
  {
    const std::optional<Order> order = sim.orderAsRequested(id);
    if (!order)
    {
      return {};
    }
    EXPECT_EQ(order->id, id);
    EXPECT_EQ(order->symbol, kSymbol);
    return termsOf(*order);
  }

  // And for the order the simulator works right now.
  std::vector<double> working(OrderId id = kId)
  {
    const Order* order = sim.findOrder(id);
    return order == nullptr ? std::vector<double>{} : termsOf(*order);
  }

  using Terms = std::vector<double>;

  lrvx::SimulatedClock clock;
  lrvx::SimulatedExecutor sim;
  lrvx::VenueAvailability venue;
};

TEST_F(RequestedOrder, IsTheOneAtWorkWhenNothingWaits)
{
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(sellStop(kOther, 80, 2));
  EXPECT_EQ(requested(), (Terms{90, 10, 0}));
  trade(90, 4);
  EXPECT_EQ(requested(), (Terms{90, 10, 4}));

  const std::optional<Order> stop = sim.orderAsRequested(kOther);
  ASSERT_TRUE(stop.has_value());
  EXPECT_EQ(stop->type, OrderType::STOP_MARKET);
  EXPECT_EQ(stop->side, Side::SELL);
  EXPECT_EQ(stop->triggerPrice, px(80));

  sim.cancelOrder(kId);
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);
  EXPECT_TRUE(sim.orderAsRequested(kOther).has_value());
}

TEST_F(RequestedOrder, IsTheHeldOneInsideABarCallback)
{
  const lrvx::SimulatedExecutor::BarCallbackScope window(sim);
  sim.submitOrder(buy(kId, 90, 10));
  EXPECT_EQ(requested(), (Terms{90, 10, 0}));
  replace(kId, 91, 5);
  EXPECT_EQ(requested(), (Terms{91, 5, 0}));
}

TEST_F(RequestedOrder, IsTheSubmittedOneBeforeItsAck)
{
  sim.setSubmitAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(buy(kOther, 80, 2));
  EXPECT_EQ(working(), Terms{});
  EXPECT_EQ(requested(), (Terms{90, 10, 0}));
  EXPECT_EQ(requested(kOther), (Terms{80, 2, 0}));
  EXPECT_EQ(sim.orderAsRequested(99), std::nullopt);

  at(5 * kMs);
  EXPECT_EQ(working(), (Terms{90, 10, 0}));
  EXPECT_EQ(requested(), (Terms{90, 10, 0}));
}

TEST_F(RequestedOrder, IsTheLastOfTwoReplacementsOnTheirWay)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(buy(kOther, 80, 2));
  replace(kId, 91, 8);
  EXPECT_EQ(requested(), (Terms{91, 8, 0}));
  replace(kId, 92, 6);
  replace(kOther, 81, 1);
  EXPECT_EQ(working(), (Terms{90, 10, 0}));
  EXPECT_EQ(requested(), (Terms{92, 6, 0}));
  EXPECT_EQ(requested(kOther), (Terms{81, 1, 0}));

  at(5 * kMs);
  EXPECT_EQ(working(), (Terms{92, 6, 0}));
  EXPECT_EQ(working(kOther), (Terms{81, 1, 0}));
}

// The ack of the first one can come after that of the second, and then the
// first is the one that stays.
TEST_F(RequestedOrder, IsTheReplacementWhoseAckComesLast)
{
  sim.submitOrder(buy(kId, 90, 10));
  sim.setReplaceAckLatency(9 * kMs, 0);
  replace(kId, 91, 8);
  sim.setReplaceAckLatency(5 * kMs, 0);
  replace(kId, 92, 6);
  EXPECT_EQ(requested(), (Terms{91, 8, 0}));

  at(5 * kMs);
  EXPECT_EQ(working(), (Terms{92, 6, 0}));
  EXPECT_EQ(requested(), (Terms{91, 8, 0}));
  at(9 * kMs);
  EXPECT_EQ(working(), (Terms{91, 8, 0}));
  EXPECT_EQ(requested(), (Terms{91, 8, 0}));
}

TEST_F(RequestedOrder, CountsWhatFilledSinceTheReplacementWasAskedFor)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 10));
  trade(90, 4);
  EXPECT_EQ(requested(), (Terms{90, 10, 4}));
  replace(kId, 90, 6);
  EXPECT_EQ(requested(), (Terms{90, 6, 0}));
  trade(90, 1);
  EXPECT_EQ(working(), (Terms{90, 10, 5}));
  EXPECT_EQ(requested(), (Terms{90, 6, 1}));
  trade(90, 2);
  EXPECT_EQ(requested(), (Terms{90, 6, 3}));
}

// A Modify is often the answer to a fill, sent while it is being told.
TEST_F(RequestedOrder, CountsAFillInTheEventThatTellsOfIt)
{
  std::vector<Terms> seen;
  sim.setOrderEventCallback(
      [&](const lrvx::OrderEvent& event)
      {
        if (event.status == lrvx::OrderEventStatus::PARTIALLY_FILLED)
        {
          seen.push_back(requested());
        }
      });
  sim.submitOrder(buy(kId, 90, 10));
  trade(90, 4);
  sim.setReplaceAckLatency(5 * kMs, 0);
  replace(kId, 90, 6);
  trade(90, 1);
  goDown(lrvx::OutageType::CancelOnlyDown, 0, kMs);
  replace(kId, 90, 5);
  trade(90, 2);
  EXPECT_EQ(seen, (std::vector<Terms>{{90, 10, 4}, {90, 6, 1}, {90, 5, 2}}));
}

// Trades go on while a venue takes no submits, or no cancels, and either keeps
// a replacement from it.
TEST_F(RequestedOrder, CountsWhatFilledSinceItWaitsForAVenueThatStillTrades)
{
  const auto check = [&](lrvx::OutageType down, OrderId id, double price)
  {
    SCOPED_TRACE(price);
    sim.setVenueAvailability(nullptr);
    sim.submitOrder(buy(id, price, 10));
    trade(price, 4);
    lrvx::VenueAvailability partly;
    partly.scheduleOutageEx(0, kMs, down, lrvx::OnOutage::HOLD);
    sim.setVenueAvailability(&partly);
    replace(id, price, 6);
    EXPECT_EQ(working(id), (Terms{price, 10, 4}));
    EXPECT_EQ(requested(id), (Terms{price, 6, 0}));
    trade(price, 1);
    EXPECT_EQ(requested(id), (Terms{price, 6, 1}));
    replace(id, price, 5);
    EXPECT_EQ(requested(id), (Terms{price, 5, 0}));
    trade(price, 2);
    EXPECT_EQ(requested(id), (Terms{price, 5, 2}));
    EXPECT_EQ(working(id), (Terms{price, 10, 7}));
    sim.setVenueAvailability(nullptr);
  };
  check(lrvx::OutageType::SubmitOnlyDown, kId, 90);
  check(lrvx::OutageType::CancelOnlyDown, kOther, 80);
}

TEST_F(RequestedOrder, CountsFillsForEachReplacementFromItsOwnRequest)
{
  sim.submitOrder(buy(kId, 90, 10));
  sim.setReplaceAckLatency(5 * kMs, 0);
  replace(kId, 90, 9);
  trade(90, 1);
  EXPECT_EQ(requested(), (Terms{90, 9, 1}));
  sim.setReplaceAckLatency(9 * kMs, 0);
  replace(kId, 90, 8);
  EXPECT_EQ(requested(), (Terms{90, 8, 0}));
  trade(90, 2);
  EXPECT_EQ(requested(), (Terms{90, 8, 2}));

  // The other way round: the first one is slower and stays the one that counts.
  sim.submitOrder(buy(kOther, 80, 10));
  replace(kOther, 80, 9);
  trade(80, 1);
  sim.setReplaceAckLatency(5 * kMs, 0);
  replace(kOther, 80, 8);
  trade(80, 2);
  EXPECT_EQ(requested(kOther), (Terms{80, 9, 3}));
}

TEST_F(RequestedOrder, DoesNotCountTheFillsOfAnotherOrder)
{
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(buy(kOther, 80, 10));
  sim.setReplaceAckLatency(5 * kMs, 0);
  replace(kId, 90, 9);
  replace(kOther, 80, 9);
  trade(90, 3);
  EXPECT_EQ(requested(), (Terms{90, 9, 3}));
  EXPECT_EQ(requested(kOther), (Terms{80, 9, 0}));

  goDown(lrvx::OutageType::CancelOnlyDown, 0, kMs);
  replace(kId, 90, 7);
  replace(kOther, 80, 7);
  trade(90, 1);
  EXPECT_EQ(requested(), (Terms{90, 7, 1}));
  EXPECT_EQ(requested(kOther), (Terms{80, 7, 0}));
}

// A replacement does not make an order: with the one it was meant for gone,
// the venue has nothing to replace.
TEST_F(RequestedOrder, IsNoneOnceItsOrderIsCancelledBesideAReplacement)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 3));
  sim.submitOrder(sellStop(kOther, 80, 3));
  replace(kId, 91, 3);
  sim.replaceOrder(kOther, sellStop(kOther, 81, 3));
  EXPECT_EQ(requested(), (Terms{91, 3, 0}));
  ASSERT_TRUE(sim.orderAsRequested(kOther).has_value());

  sim.cancelOrder(kId);
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);
  EXPECT_TRUE(sim.orderAsRequested(kOther).has_value());
  sim.cancelOrder(kOther);
  EXPECT_EQ(sim.orderAsRequested(kOther), std::nullopt);
}

TEST_F(RequestedOrder, IsNoneOnceItsOrderFilledBesideItsReplacements)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 3));
  sim.submitOrder(buy(kOther, 80, 3));
  replace(kId, 89, 3);
  replace(kId, 88, 3);
  trade(90, 2);
  EXPECT_EQ(requested(), (Terms{88, 3, 2}));
  trade(90, 1);
  ASSERT_EQ(working(), Terms{});
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);

  goDown(lrvx::OutageType::CancelOnlyDown, 0, kMs);
  replace(kOther, 79, 3);
  EXPECT_EQ(requested(kOther), (Terms{79, 3, 0}));
  trade(80, 3);
  ASSERT_EQ(working(kOther), Terms{});
  EXPECT_EQ(sim.orderAsRequested(kOther), std::nullopt);
}

TEST_F(RequestedOrder, IsNoneOnceABarFilledItsOrderBesideItsReplacements)
{
  lrvx::SimulatedExecutor bars(clock);
  bars.setReplaceAckLatency(5 * kMs, 0);
  bars.onBar(kSymbol, px(100));
  bars.submitOrder(buy(kId, 90, 3));
  bars.replaceOrder(kId, buy(kId, 89, 3));
  bars.replaceOrder(kId, buy(kId, 88, 3));
  ASSERT_TRUE(bars.orderAsRequested(kId).has_value());
  bars.onBar(kSymbol, px(89.5));
  ASSERT_EQ(bars.findOrder(kId), nullptr);
  EXPECT_EQ(bars.orderAsRequested(kId), std::nullopt);
}

TEST_F(RequestedOrder, IsNoneForAReplacementOfNothingUntilASubmitWaitsToo)
{
  goDown(0, 2 * kMs);
  trade(100, 1);
  replace(kId, 91, 8);
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);
  sim.submitOrder(buy(kOther, 80, 2));
  replace(kOther, 81, 1);
  EXPECT_EQ(requested(kOther), (Terms{81, 1, 0}));
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);
}

// A submit on its way, the replacement held back by an outage: the order is
// known before its ack and after it, until it is filled.
TEST_F(RequestedOrder, IsTheReplacementHeldBackForAnOrderOnItsWay)
{
  sim.setSubmitAckLatency(2 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 3));
  goDown(lrvx::OutageType::CancelOnlyDown, 0, 9 * kMs);
  replace(kId, 89, 4);
  EXPECT_EQ(working(), Terms{});
  EXPECT_EQ(requested(), (Terms{89, 4, 0}));
  at(2 * kMs);
  EXPECT_EQ(working(), (Terms{90, 3, 0}));
  EXPECT_EQ(requested(), (Terms{89, 4, 0}));
  trade(90, 3);
  EXPECT_EQ(working(), Terms{});
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);
}

// The order itself keeps the trigger it was given; where it stands after it
// trailed is what a Modify is compared with.
TEST_F(RequestedOrder, CarriesTheTriggerATrailingStopHasNow)
{
  Order trailing = sellStop(kId, 0, 3);
  trailing.type = OrderType::TRAILING_STOP;
  trailing.trailingOffset = px(5);
  sim.submitOrder(trailing);
  trailing.id = kOther;
  trailing.trailingOffset = px(7);
  sim.submitOrder(trailing);
  const auto trigger = [&](OrderId id)
  { return sim.orderAsRequested(id).value_or(Order{}).triggerPrice.toDouble(); };
  EXPECT_EQ(trigger(kId), 95);
  EXPECT_EQ(trigger(kOther), 93);
  trade(103, 1);
  EXPECT_EQ(trigger(kId), 98);
  EXPECT_EQ(trigger(kOther), 96);
  trade(101, 1);
  EXPECT_EQ(trigger(kId), 98);

  sim.setReplaceAckLatency(5 * kMs, 0);
  trailing.triggerPrice = px(90);
  sim.replaceOrder(kOther, trailing);
  EXPECT_EQ(trigger(kOther), 90);
  trade(104, 1);
  EXPECT_EQ(trigger(kOther), 90) << "what was asked for does not trail";
  EXPECT_EQ(trigger(kId), 99);
}

TEST_F(RequestedOrder, IsTheLastOneSentInAnOutage)
{
  sim.submitOrder(buy(kId, 90, 10));
  trade(90, 4);
  goDown(2 * kMs, 2 * kMs);
  at(2 * kMs);
  EXPECT_EQ(requested(), (Terms{90, 10, 4}));
  replace(kId, 91, 8);
  EXPECT_EQ(requested(), (Terms{91, 8, 0}));
  replace(kId, 92, 6);
  EXPECT_EQ(requested(), (Terms{92, 6, 0}));

  sim.submitOrder(buy(kOther, 80, 2));
  EXPECT_EQ(working(kOther), Terms{});
  EXPECT_EQ(requested(kOther), (Terms{80, 2, 0}));
  replace(kOther, 81, 1);
  EXPECT_EQ(requested(kOther), (Terms{81, 1, 0}));
  EXPECT_EQ(requested(), (Terms{92, 6, 0}));
  EXPECT_EQ(sim.orderAsRequested(99), std::nullopt);

  at(4 * kMs);
  EXPECT_EQ(working(), (Terms{92, 6, 0}));
  EXPECT_EQ(working(kOther), (Terms{81, 1, 0}));
}

// What is sent in an outage goes out when it ends, after everything the venue
// had before it.
TEST_F(RequestedOrder, IsTheOneSentInAnOutageOverOneOnItsWayBefore)
{
  sim.submitOrder(buy(kId, 90, 10));
  sim.setReplaceAckLatency(9 * kMs, 0);
  replace(kId, 91, 8);
  sim.setSubmitAckLatency(9 * kMs, 0);
  sim.submitOrder(buy(kOther, 80, 2));
  goDown(2 * kMs, 2 * kMs);
  at(2 * kMs);
  EXPECT_EQ(requested(), (Terms{91, 8, 0}));
  EXPECT_EQ(requested(kOther), (Terms{80, 2, 0}));
  replace(kId, 92, 6);
  replace(kOther, 81, 1);
  EXPECT_EQ(requested(), (Terms{92, 6, 0}));
  EXPECT_EQ(requested(kOther), (Terms{81, 1, 0}));
}

TEST_F(RequestedOrder, IsNotChangedByACancelThatWaits)
{
  sim.setCancelAckLatency(1 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(buy(kOther, 80, 2));
  sim.cancelOrder(kId);
  EXPECT_EQ(requested(), (Terms{90, 10, 0}));
  at(1 * kMs);
  EXPECT_EQ(sim.orderAsRequested(kId), std::nullopt);

  goDown(2 * kMs, 2 * kMs);
  at(2 * kMs);
  sim.cancelOrder(kOther);
  EXPECT_EQ(requested(kOther), (Terms{80, 2, 0}));
  sim.cancelAllOrders(kSymbol);
  EXPECT_EQ(requested(kOther), (Terms{80, 2, 0}));
}

// A flush gives a replacement a new ack to wait for, not a new count.
TEST_F(RequestedOrder, KeepsItsCountWhenAnOutageSendsItOn)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 10));
  goDown(lrvx::OutageType::SubmitOnlyDown, 0, 2 * kMs);
  replace(kId, 90, 6);
  trade(90, 2);
  EXPECT_EQ(requested(), (Terms{90, 6, 2})) << "held back";
  goDown(2 * kMs, 2 * kMs);
  at(3 * kMs);
  at(4 * kMs);
  EXPECT_EQ(working(), (Terms{90, 10, 2}));
  EXPECT_EQ(requested(), (Terms{90, 6, 2})) << "sent on";
  trade(90, 1);
  EXPECT_EQ(requested(), (Terms{90, 6, 3}));
}

TEST_F(RequestedOrder, KeepsACountForEachReplacementAnOutageSendsOn)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(sell(kOther, 110, 10));
  goDown(lrvx::OutageType::CancelOnlyDown, 0, 2 * kMs);
  replace(kId, 90, 9);
  sim.replaceOrder(kOther, sell(kOther, 110, 7));
  trade(90, 1);
  lift(110, 3);
  goDown(2 * kMs, 2 * kMs);
  at(3 * kMs);
  at(4 * kMs);
  EXPECT_EQ(requested(), (Terms{90, 9, 1}));
  EXPECT_EQ(requested(kOther), (Terms{110, 7, 3}));
}

// The venue comes back only in part, twice, and takes no replacement.
TEST_F(RequestedOrder, KeepsItsCountWhenItIsHeldBackAgain)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  sim.submitOrder(buy(kId, 90, 20));
  sim.submitOrder(sell(kOther, 110, 20));
  goDown(lrvx::OutageType::SubmitOnlyDown, 0, 2 * kMs);
  goDown(2 * kMs, 2 * kMs);
  goDown(lrvx::OutageType::CancelOnlyDown, 4 * kMs, 2 * kMs);
  goDown(6 * kMs, 2 * kMs);
  goDown(lrvx::OutageType::SubmitOnlyDown, 8 * kMs, 2 * kMs);
  goDown(10 * kMs, 2 * kMs);
  replace(kId, 90, 9);
  sim.replaceOrder(kOther, sell(kOther, 110, 7));
  trade(90, 1);
  lift(110, 2);
  at(2 * kMs);

  at(4 * kMs);
  EXPECT_EQ(requested(), (Terms{90, 9, 1})) << "held back again";
  EXPECT_EQ(requested(kOther), (Terms{110, 7, 2})) << "held back again";
  trade(90, 2);
  EXPECT_EQ(requested(), (Terms{90, 9, 3}));
  at(6 * kMs);

  at(8 * kMs);
  EXPECT_EQ(requested(), (Terms{90, 9, 3})) << "and once more";
  lift(110, 2);
  EXPECT_EQ(requested(kOther), (Terms{110, 7, 4}));
  at(10 * kMs);

  at(12 * kMs);
  EXPECT_EQ(working(), (Terms{90, 20, 3}));
  EXPECT_EQ(working(kOther), (Terms{110, 20, 4}));
  EXPECT_EQ(requested(), (Terms{90, 9, 3})) << "sent on";
  EXPECT_EQ(requested(kOther), (Terms{110, 7, 4})) << "sent on";
}

// The trade that shows the venue is back fills the order it has just taken in,
// while the replacement sent with it waits for its ack.
TEST_F(RequestedOrder, CountsAFillOfAnOrderHeldBackTogetherWithIt)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  goDown(0, 2 * kMs);
  trade(100, 1);
  sim.submitOrder(buy(kId, 90, 10));
  replace(kId, 90, 6);
  EXPECT_EQ(requested(), (Terms{90, 6, 0}));
  clock.advanceTo(lrvx::UnixNanos::fromRaw(2 * kMs));
  trade(90, 4);
  EXPECT_EQ(working(), (Terms{90, 10, 4}));
  EXPECT_EQ(requested(), (Terms{90, 6, 4}));
}

// A callback runs between two of the requests an outage held back. Those that
// have not had their turn still wait, and a fill counts for them.
TEST_F(RequestedOrder, IsStillTheHeldOneWhileTheOnesBeforeItAreSentOn)
{
  sim.setReplaceAckLatency(5 * kMs, 0);
  goDown(0, 2 * kMs);
  trade(100, 1);
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(buy(kOther, 80, 10));
  replace(kId, 90, 6);
  replace(kOther, 80, 7);
  size_t accepted = 0;
  sim.setOrderEventCallback(
      [&](const lrvx::OrderEvent& event)
      {
        if (event.status != lrvx::OrderEventStatus::ACCEPTED)
        {
          return;
        }
        ++accepted;
        if (event.order.id == kId)
        {
          EXPECT_EQ(working(kOther), Terms{});
          EXPECT_EQ(requested(kOther), (Terms{80, 7, 0}));
          return;
        }
        EXPECT_EQ(requested(), (Terms{90, 6, 0}));
        trade(90, 4);
        EXPECT_EQ(working(), (Terms{90, 10, 4}));
        EXPECT_EQ(requested(), (Terms{90, 6, 4}));
      });
  at(2 * kMs);
  EXPECT_EQ(accepted, 2u);
  EXPECT_EQ(requested(), (Terms{90, 6, 4}));
  EXPECT_EQ(requested(kOther), (Terms{80, 7, 0}));
}

// What is known of an order from inside its own events. SUBMITTED, ACCEPTED and
// TRIGGERED come while it is in no book, and it works on after them.
class OrderInItsOwnEvent : public RequestedOrder
{
 protected:
  using Status = lrvx::OrderEventStatus;
  using Told = std::vector<std::pair<Status, Terms>>;

  OrderInItsOwnEvent()
  {
    sim.setOrderEventCallback(
        [this](const lrvx::OrderEvent& event)
        {
          if (endsIt(event.status))
          {
            EXPECT_EQ(sim.orderAsRequested(event.order.id).has_value(), sim.findOrder(event.order.id) != nullptr);
          }
          else if (!worksOnAfter(event.status))
          {
            return;
          }
          told.emplace_back(event.status, requested(event.order.id));
          if (then)
          {
            then(event);
          }
        });
    quote();
  }

  static bool worksOnAfter(Status status)
  {
    return status == Status::SUBMITTED || status == Status::ACCEPTED || status == Status::TRIGGERED;
  }

  // The last one also comes for a request about an order that rests on.
  static bool endsIt(Status status)
  {
    return status == Status::FILLED || status == Status::CANCELED || status == Status::REJECTED ||
           status == Status::EXPIRED || status == Status::REJECTED_RATE_LIMIT;
  }

  void quote()
  {
    const std::pmr::vector<lrvx::BookLevel> bids{{px(99), qty(5)}, {px(1), qty(1)}};
    const std::pmr::vector<lrvx::BookLevel> asks{{px(101), qty(5)}, {px(1000), qty(1)}};
    sim.onBookUpdate(kSymbol, bids, asks);
  }

  // The acks that are due arrive with fresh quotes.
  void pass(int64_t ns)
  {
    clock.advanceTo(lrvx::UnixNanos::fromRaw(clock.nowNs().raw() + ns));
    quote();
  }

  // Goes through all three events: triggers at 105 and rests at 90.
  static Order buyStopLimit(OrderId id, double quantity)
  {
    Order order = buy(id, 90, quantity);
    order.type = OrderType::STOP_LIMIT;
    order.triggerPrice = px(105);
    return order;
  }

  static Order immediate(OrderId id, double price, double quantity, lrvx::TimeInForce timeInForce)
  {
    Order order = buy(id, price, quantity);
    order.timeInForce = timeInForce;
    return order;
  }

  Told told;
  std::function<void(const lrvx::OrderEvent&)> then;
};

TEST_F(OrderInItsOwnEvent, IsKnownAsTheEventCarriesIt)
{
  std::vector<double> triggers;
  then = [&](const lrvx::OrderEvent& event)
  {
    if (!worksOnAfter(event.status))
    {
      return;
    }
    const std::optional<Order> known = sim.orderAsRequested(event.order.id);
    ASSERT_TRUE(known.has_value());
    EXPECT_EQ(termsOf(*known), termsOf(event.order));
    EXPECT_EQ(known->triggerPrice, event.order.triggerPrice);
    EXPECT_EQ(known->type, event.order.type);
    EXPECT_EQ(known->side, event.order.side);
    EXPECT_EQ(known->trailingOffset, event.order.trailingOffset);
    triggers.push_back(known->triggerPrice.toDouble());
  };
  for (const int64_t ackNs : {int64_t{0}, kMs})
  {
    SCOPED_TRACE("acks take " + std::to_string(ackNs));
    sim.setSubmitAckLatency(ackNs, 0);
    const OrderId limit = ackNs == 0 ? 11 : 21;
    const OrderId stop = limit + 1;
    const OrderId trailing = limit + 2;

    // The host may know of fills from before.
    Order order = buy(limit, 80, 10);
    order.filledQuantity = qty(4);
    sim.submitOrder(order);
    pass(ackNs);
    EXPECT_EQ(told, (Told{{Status::SUBMITTED, {80, 10, 4}}, {Status::ACCEPTED, {80, 10, 4}}}));

    told.clear();
    triggers.clear();
    order = buyStopLimit(stop, 3);
    order.filledQuantity = qty(1);
    sim.submitOrder(order);
    pass(ackNs);
    trade(106, 1);
    EXPECT_EQ(told, (Told{{Status::SUBMITTED, {90, 3, 1}}, {Status::ACCEPTED, {90, 3, 1}}, {Status::TRIGGERED, {90, 3, 1}}}));
    EXPECT_EQ(triggers, (std::vector<double>{105, 105, 105}));

    // One that trails from 80 to 90, triggers there and fills at the market.
    sim.cancelOrder(stop);
    told.clear();
    triggers.clear();
    trade(100, 1);
    order = sellStop(trailing, 0, 2);
    order.type = OrderType::TRAILING_STOP;
    order.trailingOffset = px(20);
    sim.submitOrder(order);
    pass(ackNs);
    trade(110, 1);
    trade(89, 1);
    EXPECT_EQ(told, (Told{{Status::SUBMITTED, {0, 2, 0}}, {Status::ACCEPTED, {0, 2, 0}}, {Status::TRIGGERED, {0, 2, 0}}, {Status::FILLED, {}}}));
    EXPECT_EQ(triggers, (std::vector<double>{0, 0, 90}));
    told.clear();
  }
}

TEST_F(OrderInItsOwnEvent, IsKnownAsTheReplacementThatWaits)
{
  sim.submitOrder(buyStopLimit(kId, 3));
  sim.setReplaceAckLatency(5 * kMs, 0);
  Order order = buyStopLimit(kId, 2);
  order.price = px(91);
  sim.replaceOrder(kId, order);
  told.clear();
  trade(106, 1);
  EXPECT_EQ(told, (Told{{Status::TRIGGERED, {91, 2, 0}}}));

  told.clear();
  goDown(0, 2 * kMs);
  trade(100, 1);
  sim.submitOrder(buy(kOther, 80, 10));
  replace(kOther, 81, 6);
  EXPECT_EQ(told, Told{});
  at(2 * kMs);
  ASSERT_GE(told.size(), 2u);
  EXPECT_EQ(told[0], (Told::value_type{Status::SUBMITTED, {81, 6, 0}}));
  EXPECT_EQ(told[1], (Told::value_type{Status::ACCEPTED, {81, 6, 0}}));
}

TEST_F(OrderInItsOwnEvent, IsUnknownInTheEventThatEndsAnOrderThatNeverRested)
{
  using enum lrvx::TimeInForce;
  Order market = buy(0, 0, 3);
  market.type = OrderType::MARKET;
  Order reduceOnly = buy(0, 80, 3);
  reduceOnly.flags.reduceOnly = true;
  struct Case
  {
    const char* name;
    Order order;
    Status end;
  };
  const std::vector<Case> cases{
      {"post-only that crosses", immediate(0, 101, 3, POST_ONLY), Status::REJECTED},
      {"FOK for more than there is", immediate(0, 101, 9, FOK), Status::REJECTED},
      {"FOK", immediate(0, 101, 3, FOK), Status::FILLED},
      {"IOC that does not cross", immediate(0, 95, 3, IOC), Status::CANCELED},
      {"IOC", immediate(0, 101, 3, IOC), Status::FILLED},
      {"market", market, Status::FILLED},
      {"limit that crosses", buy(0, 101, 3), Status::FILLED},
  };
  OrderId next = 100;
  for (const int64_t ackNs : {int64_t{0}, kMs})
  {
    sim.setSubmitAckLatency(ackNs, 0);
    for (const Case& c : cases)
    {
      SCOPED_TRACE(std::string(c.name) + ", acks take " + std::to_string(ackNs));
      pass(kMs);
      told.clear();
      Order order = c.order;
      order.id = next++;
      const Terms terms = termsOf(order);
      sim.submitOrder(order);
      EXPECT_EQ(requested(order.id), ackNs == 0 ? Terms{} : terms);
      pass(ackNs);
      EXPECT_EQ(told, (Told{{Status::SUBMITTED, terms}, {Status::ACCEPTED, terms}, {c.end, {}}}));
      EXPECT_EQ(requested(order.id), Terms{});
    }
  }

  told.clear();
  sim.setSubmitAckLatency(0, 0);
  sim.submitOrder(sellStop(kId, 95, 3));
  trade(94, 1);
  EXPECT_EQ(told, (Told{{Status::SUBMITTED, {0, 3, 0}}, {Status::ACCEPTED, {0, 3, 0}}, {Status::TRIGGERED, {0, 3, 0}}, {Status::FILLED, {}}}));
  EXPECT_EQ(requested(), Terms{});

  told.clear();
  reduceOnly.id = kOther;
  sim.submitOrder(reduceOnly);
  EXPECT_EQ(told, (Told{{Status::REJECTED, {}}}));
  EXPECT_EQ(requested(kOther), Terms{});
}

TEST_F(OrderInItsOwnEvent, IsUnknownWhenARateLimitRefusesItAndKnownWhenItRests)
{
  lrvx::RateLimitPolicy one;
  one.addBucket("one request", 1000 * kMs, 1);
  sim.setRateLimitPolicy(one);
  sim.submitOrder(buy(kId, 90, 10));
  told.clear();
  sim.submitOrder(buy(kOther, 80, 2));
  EXPECT_EQ(told, (Told{{Status::REJECTED_RATE_LIMIT, {}}}));
  EXPECT_EQ(requested(kOther), Terms{});

  told.clear();
  sim.cancelOrder(kId);
  EXPECT_EQ(told, (Told{{Status::REJECTED_RATE_LIMIT, {90, 10, 0}}}));
  EXPECT_EQ(requested(), (Terms{90, 10, 0}));
}

TEST_F(OrderInItsOwnEvent, IsUnknownInTheCanceledOfAnOrderTakenOffItsBook)
{
  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(sellStop(kOther, 80, 2));
  told.clear();
  sim.cancelOrder(kId);
  sim.cancelOrder(kOther);
  EXPECT_EQ(told, (Told{{Status::CANCELED, {}}, {Status::CANCELED, {}}}));

  sim.submitOrder(buy(kId, 90, 10));
  sim.submitOrder(sellStop(kOther, 80, 2));
  told.clear();
  sim.cancelAllOrders(kSymbol);
  EXPECT_EQ(told, (Told{{Status::CANCELED, {}}, {Status::CANCELED, {}}}));
  EXPECT_EQ(requested(), Terms{});
  EXPECT_EQ(requested(kOther), Terms{});
}

// Inside these events a book may still have the order. What is known then is
// what the book has, and nothing once they are over.
TEST_F(OrderInItsOwnEvent, IsUnknownOnceTheEventThatEndedARestingOrderIsOver)
{
  const auto lastOf = [&]
  { return told.empty() ? Status::NEW : told.back().first; };

  sim.submitOrder(buy(kId, 90, 2));
  trade(90, 2);
  EXPECT_EQ(lastOf(), Status::FILLED);
  EXPECT_EQ(requested(), Terms{});

  Order order = immediate(kId, 90, 2, lrvx::TimeInForce::GTD);
  order.expiresAfter = lrvx::fromUnixNs(lrvx::UnixNanos::fromRaw(clock.nowNs().raw() + kMs));
  sim.submitOrder(order);
  EXPECT_EQ(requested(), (Terms{90, 2, 0}));
  pass(kMs);
  EXPECT_EQ(lastOf(), Status::EXPIRED);
  EXPECT_EQ(requested(), Terms{});

  sim.setCancelAckLatency(kMs, 0);
  sim.submitOrder(buy(kId, 90, 2));
  sim.cancelOrder(kId);
  EXPECT_EQ(requested(), (Terms{90, 2, 0}));
  pass(kMs);
  EXPECT_EQ(lastOf(), Status::CANCELED);
  EXPECT_EQ(requested(), Terms{});

  sim.submitOrder(buy(kId, 90, 2));
  EXPECT_EQ(lastOf(), Status::ACCEPTED);
  venue.scheduleOutageEx(clock.nowNs().raw() + kMs, kMs, lrvx::OutageType::Total, lrvx::OnOutage::CANCEL_ALL);
  sim.setVenueAvailability(&venue);
  at(clock.nowNs().raw() + kMs);
  EXPECT_EQ(lastOf(), Status::CANCELED);
  EXPECT_EQ(requested(), Terms{});
}

// From each event of an order another one is submitted, and from the ACCEPTED
// of that one a third, which ends at once.
TEST_F(OrderInItsOwnEvent, KnowsTheOutsideOnesTooWhenEventsAreNested)
{
  constexpr OrderId kThird = 9;
  using Known = std::vector<Terms>;
  const auto all = [&]
  { return Known{requested(), requested(kOther), requested(kThird)}; };
  const Terms outer{90, 3, 0};
  const Terms middle{80, 2, 0};
  const Terms inner{95, 1, 0};
  for (const Status from : {Status::SUBMITTED, Status::ACCEPTED, Status::TRIGGERED})
  {
    SCOPED_TRACE("from status " + std::to_string(static_cast<int>(from)));
    std::vector<std::pair<Status, Known>> nested;
    then = [&](const lrvx::OrderEvent& event)
    {
      if (event.order.id != kId)
      {
        nested.emplace_back(event.status, all());
      }
      if (event.order.id == kId && event.status == from)
      {
        EXPECT_EQ(all(), (Known{outer, {}, {}}));
        sim.submitOrder(buy(kOther, 80, 2));
        EXPECT_EQ(all(), (Known{outer, middle, {}}));
        EXPECT_NE(sim.findOrder(kOther), nullptr);
        sim.cancelOrder(kOther);
        EXPECT_EQ(all(), (Known{outer, {}, {}}));
      }
      else if (event.order.id == kOther && event.status == Status::ACCEPTED)
      {
        sim.submitOrder(immediate(kThird, 95, 1, lrvx::TimeInForce::IOC));
        EXPECT_EQ(all(), (Known{outer, middle, {}}));
      }
    };
    sim.submitOrder(buyStopLimit(kId, 3));
    trade(106, 1);
    EXPECT_EQ(nested, (std::vector<std::pair<Status, Known>>{
                          {Status::SUBMITTED, {outer, middle, {}}},
                          {Status::ACCEPTED, {outer, middle, {}}},
                          {Status::SUBMITTED, {outer, middle, inner}},
                          {Status::ACCEPTED, {outer, middle, inner}},
                          {Status::CANCELED, {outer, middle, {}}},
                          {Status::CANCELED, {outer, {}, {}}},
                      }));
    EXPECT_EQ(all(), (Known{outer, {}, {}}));
    EXPECT_NE(sim.findOrder(kId), nullptr);
    sim.cancelOrder(kId);
    EXPECT_EQ(all(), (Known{{}, {}, {}}));
    trade(100, 1);
  }
}

TEST_F(OrderInItsOwnEvent, IsNotKnownForAnEventLeftByAnException)
{
  struct Thrown
  {
  };
  for (const int64_t ackNs : {int64_t{0}, kMs})
  {
    sim.setSubmitAckLatency(ackNs, 0);
    for (const Status from : {Status::SUBMITTED, Status::ACCEPTED, Status::TRIGGERED})
    {
      SCOPED_TRACE("from status " + std::to_string(static_cast<int>(from)) + ", acks take " + std::to_string(ackNs));
      then = [&](const lrvx::OrderEvent& event)
      {
        if (event.status == from)
        {
          throw Thrown{};
        }
      };
      told.clear();
      EXPECT_THROW(
          {
            sim.submitOrder(buyStopLimit(kId, 3));
            pass(ackNs);
            trade(106, 1);
          },
          Thrown);
      ASSERT_FALSE(told.empty());
      EXPECT_EQ(told.back(), (Told::value_type{from, {90, 3, 0}}));
      EXPECT_EQ(requested(), working());

      // The same from inside the events of the next one.
      std::vector<Terms> first;
      then = [&](const lrvx::OrderEvent&)
      { first.push_back(requested()); };
      told.clear();
      sim.submitOrder(buy(kOther, 80, 2));
      pass(ackNs);
      EXPECT_EQ(told, (Told{{Status::SUBMITTED, {80, 2, 0}}, {Status::ACCEPTED, {80, 2, 0}}}));
      EXPECT_EQ(first, std::vector<Terms>(2, working()));
      sim.cancelOrder(kOther);
      trade(100, 1);
    }
  }
}

TEST_F(OrderInItsOwnEvent, StaysKnownWhenOneNestedInItIsLeftByAnException)
{
  size_t caught = 0;
  then = [&](const lrvx::OrderEvent& event)
  {
    if (event.order.id == kOther)
    {
      throw caught;
    }
    try
    {
      sim.submitOrder(buy(kOther, 80, 2));
    }
    catch (size_t)
    {
      ++caught;
    }
    EXPECT_EQ(requested(), (Terms{90, 3, 0}));
    EXPECT_EQ(requested(kOther), working(kOther));
  };
  sim.submitOrder(buyStopLimit(kId, 3));
  trade(106, 1);
  EXPECT_EQ(caught, 3u);
  EXPECT_EQ(requested(), (Terms{90, 3, 0}));
}

// Requests an outage held back, and the order in which the venue carries them
// out: an id and what became of it, for a replacement the new quantity too.
class HeldRequests : public RequestedOrder
{
 protected:
  static constexpr OrderId kThird = 9;
  static constexpr OrderId kFourth = 10;

  HeldRequests()
  {
    sim.submitOrder(buy(kId, 90, 10));
    sim.submitOrder(buy(kThird, 70, 1));
    sim.setOrderEventCallback(
        [this](const lrvx::OrderEvent& event)
        {
          const std::string id = std::to_string(event.order.id);
          if (event.status == lrvx::OrderEventStatus::ACCEPTED)
          {
            done.push_back(id + " in");
          }
          else if (event.status == lrvx::OrderEventStatus::CANCELED)
          {
            done.push_back(id + " out");
          }
          else if (event.status == lrvx::OrderEventStatus::REPLACED)
          {
            done.push_back(id + " x" + std::to_string(static_cast<int>(event.newOrder.quantity.toDouble())));
          }
        });
  }

  using Done = std::vector<std::string>;
  Done done;
};

TEST_F(HeldRequests, GoOutInTheOrderTheyWereMade)
{
  goDown(0, 2 * kMs);
  trade(100, 1);
  replace(kId, 91, 5);
  sim.submitOrder(buy(kOther, 80, 8));
  sim.cancelOrder(kThird);
  replace(kOther, 81, 6);
  replace(kId, 92, 4);
  sim.submitOrder(buy(kFourth, 60, 1));
  sim.cancelOrder(kOther);
  EXPECT_EQ(done, Done{});
  at(2 * kMs);
  EXPECT_EQ(done, (Done{"7 x5", "8 in", "9 out", "8 x6", "7 x4", "10 in", "8 out"}));
  EXPECT_EQ(working(), (Terms{92, 4, 0}));
  at(3 * kMs);
  EXPECT_EQ(done.size(), 7u);
}

TEST_F(HeldRequests, KeepTheirPlaceBeforeLaterOnesWhenCancelsStayDown)
{
  goDown(0, 2 * kMs);
  goDown(lrvx::OutageType::CancelOnlyDown, 2 * kMs, 2 * kMs);
  goDown(4 * kMs, 2 * kMs);
  trade(100, 1);
  replace(kId, 91, 5);
  sim.submitOrder(buy(kOther, 80, 8));
  sim.cancelOrder(kThird);
  replace(kOther, 81, 6);
  sim.submitOrder(buy(kFourth, 60, 1));
  at(2 * kMs);
  EXPECT_EQ(done, (Done{"8 in", "10 in"}));
  EXPECT_EQ(requested(), (Terms{91, 5, 0}));
  EXPECT_EQ(requested(kOther), (Terms{81, 6, 0}));

  done.clear();
  replace(kId, 92, 4);
  sim.cancelOrder(kFourth);
  EXPECT_EQ(requested(), (Terms{92, 4, 0}));
  at(4 * kMs);
  replace(kOther, 82, 3);
  EXPECT_EQ(done, Done{});
  at(6 * kMs);
  EXPECT_EQ(done, (Done{"7 x5", "9 out", "8 x6", "7 x4", "10 out", "8 x3"}));
  EXPECT_EQ(working(), (Terms{92, 4, 0}));
  EXPECT_EQ(working(kOther), (Terms{82, 3, 0}));
}

TEST_F(HeldRequests, KeepTheirPlaceBeforeLaterOnesWhenSubmitsStayDown)
{
  goDown(0, 2 * kMs);
  goDown(lrvx::OutageType::SubmitOnlyDown, 2 * kMs, 2 * kMs);
  goDown(4 * kMs, 2 * kMs);
  trade(100, 1);
  sim.submitOrder(buy(kOther, 80, 8));
  replace(kId, 91, 5);
  sim.cancelOrder(kThird);
  replace(kOther, 81, 6);
  sim.submitOrder(buy(kFourth, 60, 1));
  at(2 * kMs);
  EXPECT_EQ(done, (Done{"9 out"}));
  EXPECT_EQ(requested(kOther), (Terms{81, 6, 0}));

  done.clear();
  replace(kOther, 82, 3);
  replace(kId, 92, 4);
  at(4 * kMs);
  EXPECT_EQ(done, Done{});
  at(6 * kMs);
  EXPECT_EQ(done, (Done{"8 in", "7 x5", "8 x6", "10 in", "8 x3", "7 x4"}));
  EXPECT_EQ(working(), (Terms{92, 4, 0}));
  EXPECT_EQ(working(kOther), (Terms{82, 3, 0}));
}

// ── Random sequences ─────────────────────────────────────────
//
// What is placed, modified, filled, cancelled, attached and detached comes from
// a seeded generator; what must happen comes from a model that keeps one line
// per order and knows the rule. A failure prints the steps that led to it.

constexpr uint64_t kSequences = 500;

class Dice
{
 public:
  explicit Dice(uint64_t seed) : _rng(seed) {}
  // 0 .. n - 1. The standard distributions differ between libraries.
  int below(int n) { return static_cast<int>(_rng() % static_cast<uint64_t>(n)); }
  bool oneIn(int n) { return below(n) == 0; }
  template <typename Container>
  auto pick(const Container& from)
  {
    return *std::next(std::begin(from), below(static_cast<int>(std::size(from))));
  }

 private:
  std::mt19937_64 _rng;
};

struct Seen
{
  size_t asked{0};
  size_t refused{0};
  size_t unasked{0};
  size_t fills{0};
  size_t waited{0};           // judged by a replacement on its way
  size_t filledMeanwhile{0};  // the same, with fills since it was sent
  size_t sentOn{0};           // held back with fills, and then on its way
  size_t heldAgain{0};        // held back with fills, and then once more
  size_t filledAtOnce{0};     // an order taken in by the trade that filled it
  size_t severalWait{0};      // more than two replacements of an order
  // Sent while the submit of the order is on its way.
  size_t sentBeforeAccepted{0};
  size_t canceledBeforeAccepted{0};
  size_t landedAfterFills{0};
  size_t endedAtZero{0};       // the same, and nothing was left
  size_t overtakenCancels{0};  // by a replacement sent later
  // Judged while the event of its order was delivered.
  size_t whenSubmitted{0};
  size_t whenAccepted{0};
  size_t whenTriggered{0};
  size_t sentInItsEvent{0};  // the ones no gate refused
  size_t canceledInItsEvent{0};
};

// The gates that are attached, in the order they are asked.
class AttachedGates
{
 public:
  bool none() const { return _attached.empty(); }
  bool has(char gate) const { return _attached.count(gate) != 0; }
  void set(char gate, bool on)
  {
    if (on)
    {
      _attached.insert(gate);
    }
    else
    {
      _attached.erase(gate);
    }
  }
  // Which are asked when `refusing` says no, and whether all let it by.
  std::pair<std::string, bool> ask(char refusing) const
  {
    std::string asked;
    for (const char gate : std::string("kvr"))
    {
      if (has(gate))
      {
        asked += gate;
        if (gate == refusing)
        {
          return {asked, false};
        }
      }
    }
    return {asked, true};
  }
  char last() const { return ask(0).first.back(); }

 private:
  std::set<char> _attached;
};

class LiveSequence
{
 public:
  LiveSequence(Host host, uint64_t seed, Seen& seen) : _dice(seed), _bench(host), _seen(seen) {}

  // Empty, or the steps up to the first difference and the difference.
  std::string run()
  {
    for (const char gate : std::string("kvr"))
    {
      if (!_dice.oneIn(3))
      {
        attach(gate, true);
      }
    }
    if (!_dice.oneIn(3))
    {
      setExecutor(1);
    }
    for (int left = 10 + _dice.below(25); left > 0 && _wrong.str().empty(); --left)
    {
      _bench.gates.asked.clear();
      _bench.gates.saw.clear();
      step(_dice.below(20));
    }
    return _wrong.str().empty() ? "" : _steps.str() + "\n =>" + _wrong.str();
  }

 private:
  struct Line
  {
    Terms terms;
    Side side;
    size_t symbol;
    double left;
    bool reduceOnly{false};
    uint64_t sibling{0};
  };

  void step(int what)
  {
    const uint64_t id = !_record.empty() && !_dice.oneIn(5) ? _dice.pick(_record).first : _dice.pick(_ids);
    if (what < 4)
    {
      place();
    }
    else if (what < 7)
    {
      fill(id, (_dice.below(7) - 1) * 0.5);
    }
    else if (what == 7)
    {
      _steps << "\n cancel " << id;
      _bench.strategies[0]->emitCancel(id);
      drop(id);
    }
    else if (what == 8)
    {
      const size_t symbol = static_cast<size_t>(_dice.below(2));
      _steps << "\n cancel all of symbol " << symbol;
      _bench.strategies[symbol]->emitCancelAll(_bench.symbols[symbol]);
      std::erase_if(_record, [&](const auto& line)
                    { return line.second.symbol == symbol; });
    }
    else if (what == 9)
    {
      _steps << "\n closed " << id;
      _bench.orderClosed(id);
      drop(id);
    }
    else if (what == 10)
    {
      const char gate = _dice.pick(std::string("kvr"));
      attach(gate, !_gates.has(gate));
    }
    else if (what == 11)
    {
      if (const int executor = _dice.below(9); executor < 3)
      {
        setExecutor(executor);
      }
    }
    else
    {
      modify(id);
    }
  }

  bool keepsARecord() const { return !_gates.none() || _executor != 0; }
  FakeExecutor& sentTo() { return _executor == 2 ? _bench.otherFake : _bench.fake; }

  void attach(char gate, bool on)
  {
    _steps << "\n " << (on ? "attach " : "detach ") << gateToken(gate);
    if (gate == 'k')
    {
      _bench.setKillSwitch(on);
    }
    else if (gate == 'v')
    {
      _bench.setOrderValidator(on);
    }
    else
    {
      _bench.setRiskManager(on);
    }
    const bool none = _gates.none();
    _gates.set(gate, on);
    if (_executor == 0 && none != _gates.none())
    {
      _record.clear();
    }
  }

  void setExecutor(int which)
  {
    _steps << "\n executor " << which;
    _bench.setExecutor(which == 0 ? nullptr : which == 1 ? &_bench.fake
                                                         : &_bench.otherFake);
    if (which != 0 || _executor != 0)
    {
      _record.clear();
    }
    _executor = which;
  }

  void drop(uint64_t id)
  {
    if (const auto line = _record.find(id); line != _record.end())
    {
      const uint64_t sibling = line->second.sibling;
      _record.erase(line);
      _record.erase(sibling);
    }
  }

  void fill(uint64_t id, double quantity)
  {
    _steps << "\n fill " << id << " x " << quantity;
    _bench.reportFill(id, quantity);
    if (const auto line = _record.find(id); line != _record.end() && quantity > 0)
    {
      line->second.left = std::max(0.0, line->second.left - quantity);
      ++_seen.fills;
    }
  }

  void place()
  {
    const size_t symbol = static_cast<size_t>(_dice.below(2));
    const Side side = _dice.oneIn(2) ? kBuy : kSell;
    const double quantity = 1 + _dice.below(5);
    const char refusing = _dice.pick(std::string("kvr---"));
    _bench.gates.refusing = refusing;
    auto [asked, passes] = _gates.ask(refusing);
    const size_t sent = sentTo().submitted.size();
    const int what = _dice.below(12);
    Line line{termsOf(Kind::Limit, kSell), kSell, symbol, quantity};
    uint64_t id = _nextId++;
    bool rests = true;
    if (what < 8)
    {
      const Kind kind = static_cast<Kind>(_dice.below(7));
      line.terms = termsOf(kind, side);
      line.side = side;
      id = _bench.place(kind, side, quantity, symbol);
      _steps << "\n place " << nameOf(kind);
    }
    else if (what == 8)
    {
      line.reduceOnly = true;
      line.terms.flags.reduceOnly = 1;
      asked.clear();
      passes = true;
      _bench.emit(lrvx::Signal::limitSell(_bench.symbols[symbol], lrvx::Price::fromDouble(line.terms.price),
                                          lrvx::Quantity::fromDouble(quantity), id)
                      .withReduceOnly());
      _steps << "\n place reduce-only";
    }
    else if (what == 9)
    {
      rests = false;
      id = _bench.strategies[symbol]->emitMarketBuy(_bench.symbols[symbol], Quantity::fromDouble(quantity));
      _steps << "\n place market";
    }
    else if (what == 10)
    {
      rests = false;
      id = _bench.strategies[symbol]->emitLimitBuy(_bench.symbols[symbol], Price::fromDouble(90.0), Quantity::fromDouble(quantity), lrvx::TimeInForce::IOC);
      _steps << "\n place IOC";
    }
    else
    {
      using lrvx::TimeInForce;
      const TimeInForce tif = _dice.pick(std::vector<TimeInForce>{TimeInForce::GTC, TimeInForce::GTC, TimeInForce::IOC, TimeInForce::FOK});
      rests = tif == TimeInForce::GTC;
      _bench.emit(lrvx::Signal::oco(_bench.symbols[symbol], lrvx::Side::SELL,
                                    lrvx::Price::fromDouble(line.terms.price), lrvx::Price::fromDouble(120.0),
                                    lrvx::Quantity::fromDouble(quantity), id)
                      .withTimeInForce(tif));
      _steps << "\n place OCO, time in force " << static_cast<int>(tif);
    }
    _steps << " " << id << " side " << static_cast<int>(side) << " x " << quantity << ", refusing: " << refusing;
    _ids.push_back(id);
    if (_bench.gates.asked != asked)
    {
      _wrong << " asked '" << _bench.gates.asked << "', want '" << asked << "'";
    }
    const bool kept = rests && passes && keepsARecord();
    if (kept)
    {
      _record[id] = line;
    }
    if (what == 11 && passes && _executor != 0)
    {
      if (sentTo().submitted.size() != sent + 2)
      {
        _wrong << " the executor did not get both legs";
        return;
      }
      const uint64_t second = sentTo().submitted.back().id;
      _ids.push_back(second);
      if (kept)
      {
        _record[id].sibling = second;
        line.terms.price = 120.0;
        line.sibling = id;
        _record[second] = line;
      }
    }
  }

  void modify(uint64_t id)
  {
    const auto at = _record.find(id);
    const bool known = at != _record.end();
    const Line line = known ? at->second : Line{termsOf(Kind::Limit, kBuy), kBuy, 0, 3.0};
    const double price = line.terms.workingPrice();
    const double left = line.left;
    const double newPrice = _dice.oneIn(2) ? price : (price == 0 ? 95 : price) + _dice.below(5) - 2;
    const double newQuantity =
        std::max(0.5, _dice.pick(std::vector<double>{left, left, left + 0.5, left - 0.5, left + 2, 1, 100}));
    const char refusing = _dice.pick(std::string("kvr---"));
    _steps << "\n modify " << id << " to " << newPrice << " x " << newQuantity << ", refusing: " << refusing;
    _bench.gates.refusing = refusing;
    const size_t replacedBefore = sentTo().replaced.size();
    const Outcome got = _bench.modify(id, newPrice, newQuantity, static_cast<size_t>(_dice.below(2)));

    const bool addsRisk = known && !line.reduceOnly && (newPrice != price || newQuantity > left);
    const auto [asked, passes] = addsRisk ? _gates.ask(refusing) : std::pair{std::string(), true};
    const bool unknown = !known && keepsARecord();
    const size_t heard = !passes || (unknown && _executor == 0) ? 0 : 1;
    const std::string error = !passes ? "[" + std::string(gateToken(refusing)) + "]" : unknown ? "[unknown_order]"
                                                                                               : "";
    const Terms terms = line.terms.movedTo(newPrice);
    const std::string view = gateView(terms, id, _bench.symbols[line.symbol], line.side, newQuantity);
    if (got.asked != asked)
    {
      _wrong << " asked '" << got.asked << "', want '" << asked << "'";
    }
    for (const std::string& saw : got.saw)
    {
      if (saw != view)
      {
        _wrong << " saw " << saw << ", want " << view;
      }
    }
    if (got.onSignal != heard || got.pnl != heard || got.stored != heard)
    {
      _wrong << " on_signal " << got.onSignal << ", pnl " << got.pnl << ", stored " << got.stored << ", want " << heard;
    }
    if (error.empty() ? !got.error.empty() : got.error.find(error) == std::string::npos)
    {
      _wrong << " error '" << got.error << "', want '" << error << "'";
    }
    const std::vector<Order>& replaced = sentTo().replaced;
    if (known && passes && _executor != 0)
    {
      const std::string want = replacement(terms, id, _bench.symbols[line.symbol], line.side, newQuantity);
      if (replaced.size() != replacedBefore + 1 || text(replaced.back()) != want)
      {
        _wrong << " the executor did not get " << want;
      }
    }
    else if (replaced.size() != replacedBefore)
    {
      _wrong << " the executor got " << text(replaced.back());
    }

    if (known && !_gates.none())
    {
      ++(addsRisk ? _seen.asked : _seen.unasked);
      _seen.refused += passes ? 0 : 1;
    }
    if (known && passes)
    {
      at->second.terms = terms;
      at->second.left = newQuantity;
    }
  }

  Dice _dice;
  Bench _bench;
  Seen& _seen;
  AttachedGates _gates;
  int _executor{0};  // 0 for none, else one of the bench's two
  std::map<uint64_t, Line> _record;
  std::vector<uint64_t> _ids{12345};
  uint64_t _nextId{(uint64_t{1} << 32) + 1'000'000};
  std::ostringstream _steps;
  std::ostringstream _wrong;
};

class RandomLiveSequences : public ::testing::TestWithParam<Host>
{
};

TEST_P(RandomLiveSequences, FollowTheRule)
{
  Seen seen;
  for (uint64_t seed = 1; seed <= kSequences; ++seed)
  {
    ASSERT_EQ(LiveSequence(GetParam(), seed, seen).run(), "") << "seed " << seed;
  }
  EXPECT_GT(seen.asked, kSequences);
  EXPECT_GT(seen.refused, kSequences / 4);
  EXPECT_GT(seen.unasked, kSequences);
  EXPECT_GT(seen.fills, kSequences / 2);
}
INSTANTIATE_TEST_SUITE_P(LiveHosts, RandomLiveSequences, ::testing::Values(Host::SyncRunner, Host::LiveEngine),
                         [](const auto& info)
                         { return std::string(info.param == Host::SyncRunner ? "Runner" : "LiveEngine"); });

struct AskedGates
{
  std::string asked;
  std::vector<Order> saw;
  char refusing{0};
  bool ask(char gate, const Order& order)
  {
    asked += gate;
    saw.push_back(order);
    return gate != refusing;
  }
};

struct RandomKillSwitch : lrvx::IKillSwitch
{
  explicit RandomKillSwitch(AskedGates& gates) : gates(gates) {}
  void check(const Order& order) override { triggered = !gates.ask('k', order); }
  void trigger(const std::string&) override {}
  bool isTriggered() const override { return triggered; }
  std::string reason() const override { return {}; }
  AskedGates& gates;
  bool triggered{false};
};

struct RandomValidator : lrvx::IOrderValidator
{
  explicit RandomValidator(AskedGates& gates) : gates(gates) {}
  bool validate(const Order& order, std::string&) const override { return gates.ask('v', order); }
  AskedGates& gates;
};

struct RandomRisk : lrvx::IRiskManager
{
  explicit RandomRisk(AskedGates& gates) : gates(gates) {}
  bool allow(const Order& order) const override { return gates.ask('r', order); }
  AskedGates& gates;
};

struct RecordingExecutor : lrvx::IOrderExecutor
{
  void submitOrder(const Order&) override {}
  void replaceOrder(OrderId id, const Order& order) override { replaced.emplace_back(id, order); }
  std::vector<std::pair<OrderId, Order>> replaced;
};

class RandomStrategy : public ScriptedStrategy
{
 public:
  using ScriptedStrategy::ScriptedStrategy;
  using Strategy::emitCancelAll;
  using Strategy::emitTakeProfitMarket;
};

enum class Venue
{
  CustomExecutor,
  Prompt,   // the simulator answers at once
  Outages,  // the same, and takes no requests, or not all of them, now and then
  Latency,  // the simulator answers one and a half trades later
  OutagesAndLatency,
};

// What the venue takes at a trade.
enum class Reach
{
  All,
  Nothing,
  NoSubmits,
  NoCancels
};

// One step of the sequence per trade, a millisecond apart. An order is placed
// while the market is at 100, ten away from it, and moved only where it still
// rests, so that a fill seldom comes out of a request itself.
//
// What the market fills and triggers is told by the simulator, and the model
// checks that the order was in and its price reached. The rest the model says
// before the simulator does: when a request goes out and when it is carried
// out, which event comes next, what the order is after it and how much of it is
// left.
//
// Outages follow each other with and without a gap. What is due at the trade an
// outage starts with is due before the start or after it, never at the same
// time: which of the two comes first is not said anywhere. All orders are
// cancelled one by one, so each cancel waits only for what is held about its own
// order.
//
// Left open, because no gate sees a difference:
// - the order in which the cancels of one cancel-all are told, or those of an
//   outage that cancels all, and the order of the answers to the requests that
//   were waiting for an order as it filled;
// - whether a cancel-all gets an answer of its own when the order fills and
//   another cancel of it was on its way;
// - whether a request made in an event of the trade that fills its order comes
//   too late for the order or finds it gone;
// - the events that only say that a request was taken.
//
// What a gate refuses is told in the order it was asked for, after the step of
// the trade and before the next trade.
class BacktestSequence : public lrvx::IOrderExecutionListener
{
 public:
  BacktestSequence(Venue venue, uint64_t seed, Seen& seen)
      : IOrderExecutionListener(88), _venue(venue), _dice(seed), _seen(seen), _symbol(symbolIn(_registry)), _runner(config()), _strategy(_symbol, _registry)
  {
  }

  std::string run()
  {
    _strategy.playIn(_runner);
    _runner.addExecutionListener(this);
    if (_venue == Venue::CustomExecutor)
    {
      _runner.setExecutor(&_custom);
    }
    _runner.setSignalDropHandler([this](const lrvx::BacktestRunner::SignalDrop& drop)
                                 { _drops.emplace_back(drop.token); });
    for (const char gate : std::string("kvr"))
    {
      if (!_dice.oneIn(4))
      {
        attach(gate, true);
      }
    }
    const size_t trades = 12 + static_cast<size_t>(_dice.below(14));
    _reach.assign(trades, Reach::All);
    if (_venue == Venue::Outages || _venue == Venue::OutagesAndLatency)
    {
      scheduleOutages();
    }
    if (_venue == Venue::Latency || _venue == Venue::OutagesAndLatency)
    {
      setLatencies();
    }
    for (size_t i = 0; i < trades; ++i)
    {
      // Where requests wait, or have just been sent on, fills matter most.
      const bool matters = i > 0 && (_reach[i] != Reach::All || _reach[i - 1] != Reach::All);
      const bool quiet = _reach[i] == Reach::Nothing || i == 0 || _dice.oneIn(matters ? 5 : 2);
      const double price = quiet     ? kMarket
                           : matters ? _dice.pick(std::vector<double>{89, 90, 90, 90, 90, 90, 91, 110})
                                     : _dice.pick(std::vector<double>{88, 89, 90, 90, 90, 90, 91, 96, 104, 109, 110, 112});
      _trades.emplace_back(price, 0.5 * (1 + _dice.below(4)));
    }
    _strategy.script = [this](size_t trade)
    {
      meet(trade);
      _next = trade + 1;
      _stepping = true;
      if (_wrong.str().empty())
      {
        step();
      }
      _stepping = false;
    };
    // An outage of the whole venue takes the book.
    for (size_t i = 1; i < trades; ++i)
    {
      if (_reach[i] != Reach::Nothing && _reach[i - 1] == Reach::Nothing)
      {
        _comesWithABook.insert(i);
      }
    }
    TradesReader reader(_symbol, _trades, _comesWithABook);
    _runner.run(reader);
    missRefusals();
    return _wrong.str().empty() ? "" : _steps.str() + "\n =>" + _wrong.str();
  }

  void onOrderEvent(const lrvx::OrderEvent& event) override
  {
    const std::string name = nameOf(event.status);
    if (name.empty() || (event.status == Status::REJECTED && event.rejectReason == "unknown_order") || !_wrong.str().empty())
    {
      return;
    }
    const OrderId id = event.order.id;
    if (event.rejectReason == "kill_switch" || event.rejectReason == "order_validator" || event.rejectReason == "risk_manager")
    {
      hearOfRefusal(event);
      return;
    }
    // Events of a trade are told before the step that follows it.
    if (!_stepping)
    {
      meet(_next);
    }
    _steps << "\n   " << name << " " << id << " " << event.rejectReason;
    if (_placing != nullptr)
    {
      takeIn(id);
    }
    switch (event.status)
    {
      case Status::PARTIALLY_FILLED:
      case Status::FILLED:
        _steps << event.fillQty.toDouble();
        fill(id, event.fillQty.toDouble(), event.status == Status::FILLED);
        break;
      case Status::TRIGGERED:
        trigger(id);
        changeInItsEvent(id, _seen.whenTriggered);
        break;
      default:
        expect(event.status, id, event.rejectReason);
        if (event.status == Status::SUBMITTED)
        {
          changeInItsEvent(id, _seen.whenSubmitted);
        }
        else if (event.status == Status::ACCEPTED)
        {
          changeInItsEvent(id, _seen.whenAccepted);
        }
    }
  }

 private:
  using Status = lrvx::OrderEventStatus;

  enum class What
  {
    Submit,
    Cancel,
    CancelAll,
    Replace
  };

  struct Request
  {
    What what;
    OrderId id;
    std::vector<OrderId> all{};  // the orders there were when all were cancelled
    size_t together{0};          // the cancels that came of it
    size_t lands{0};             // at this trade, once it is on its way
  };

  struct Replacement
  {
    double price;
    double quantity;
    double filled{0};  // since it was asked for
    bool isSent{false};
  };

  struct Answer
  {
    Status status;
    OrderId id;
    std::set<std::string> reasons{""};
    size_t together{0};  // these come in any order
    bool mayBeMissing{false};
  };

  struct Refusal
  {
    Status status;
    OrderId id;
    std::string token;
  };

  struct Line
  {
    OrderType type{OrderType::LIMIT};
    Side side{Side::BUY};
    // At the venue: the trigger or the limit, and what is left to fill.
    double price{90};
    double left{3};
    double stopLimitTrigger{0};
    double trailing{0};
    bool isIn{false};
    bool isTriggered{false};
    std::deque<Replacement> waiting{};  // the last one asked for at the back

    double askedPrice() const { return waiting.empty() ? price : waiting.back().price; }
    double askedLeft() const
    {
      return waiting.empty() ? left : std::max(0.0, waiting.back().quantity - waiting.back().filled);
    }
  };

  static lrvx::BacktestConfig config()
  {
    lrvx::BacktestConfig config;
    config.queueModel = lrvx::QueueModel::TOB;
    return config;
  }
  static SymbolId symbolIn(lrvx::SymbolRegistry& registry)
  {
    lrvx::SymbolInfo info;
    info.exchange = "test";
    info.symbol = "BTC";
    info.tickSize = Price::fromDouble(0.01);
    return registry.registerSymbol(info);
  }

  // Empty for an event that changes nothing about its order.
  static std::string nameOf(Status status)
  {
    switch (status)
    {
      case Status::SUBMITTED:
        return "submitted";
      case Status::ACCEPTED:
        return "accepted";
      case Status::TRIGGERED:
        return "triggered";
      case Status::PARTIALLY_FILLED:
        return "partially filled";
      case Status::FILLED:
        return "filled";
      case Status::CANCELED:
        return "canceled";
      case Status::EXPIRED:
        return "expired";
      case Status::REJECTED:
        return "rejected";
      case Status::REPLACED:
        return "replaced";
      case Status::REPLACE_REJECTED:
        return "replace rejected";
      default:
        return "";
    }
  }

  void scheduleOutages()
  {
    size_t at = 1 + static_cast<size_t>(_dice.below(4));
    while (at < _reach.size())
    {
      Reach reach = _dice.oneIn(2) ? Reach::Nothing : partOfIt();
      const bool isLate = _dice.oneIn(2);
      while (at < _reach.size() && reach != Reach::All)
      {
        const size_t trades = std::min(1 + static_cast<size_t>(_dice.below(3)), _reach.size() - at);
        const bool cancels = reach == Reach::Nothing && _dice.oneIn(4);
        // Trade i comes at i + 1 milliseconds, and what is due then is due at
        // i + 0.5: before the outage starts or after.
        _outages.scheduleOutageEx(static_cast<int64_t>(at) * kMs + (isLate ? 3 : 1) * kMs / 4, static_cast<int64_t>(trades) * kMs,
                                  reach == Reach::NoSubmits   ? lrvx::OutageType::SubmitOnlyDown
                                  : reach == Reach::NoCancels ? lrvx::OutageType::CancelOnlyDown
                                                              : lrvx::OutageType::Total,
                                  cancels ? lrvx::OnOutage::CANCEL_ALL : lrvx::OnOutage::HOLD);
        std::fill_n(_reach.begin() + static_cast<std::ptrdiff_t>(at), trades, reach);
        if (cancels)
        {
          _cancelsAllAt.insert(at);
        }
        if (isLate)
        {
          _startsLateAt.insert(at);
        }
        at += trades;
        reach = _dice.pick(std::vector<Reach>{Reach::All, Reach::Nothing, partOfIt()});
      }
      at += 1 + static_cast<size_t>(_dice.below(6));
    }
    _runner.executor().setVenueAvailability(&_outages);
  }

  Reach partOfIt() { return _dice.oneIn(2) ? Reach::NoSubmits : Reach::NoCancels; }

  void setLatencies()
  {
    constexpr int64_t kLatency = kMs + kMs / 2;
    _submitTakes = _dice.oneIn(3) ? 0 : 2;
    _replaceTakes = _dice.oneIn(3) ? 0 : 2;
    _cancelTakes = _dice.oneIn(3) ? 0 : 2;
    _runner.executor().setSubmitAckLatency(_submitTakes == 0 ? 0 : kLatency, 0);
    _runner.executor().setReplaceAckLatency(_replaceTakes == 0 ? 0 : kLatency, 0);
    _runner.executor().setCancelAckLatency(_cancelTakes == 0 ? 0 : kLatency, 0);
  }

  void attach(char gate, bool on)
  {
    _steps << "\n " << (on ? "attach " : "detach ") << gateToken(gate);
    _gates.set(gate, on);
    if (gate == 'k')
    {
      _runner.setKillSwitch(on ? &_killSwitch : nullptr);
    }
    else if (gate == 'v')
    {
      _runner.setOrderValidator(on ? &_validator : nullptr);
    }
    else
    {
      _runner.setRiskManager(on ? &_risk : nullptr);
    }
  }

  void step()
  {
    finish();
    compareWithTheSimulator();
    for (int left = 1 + _dice.below(4); left > 0 && _wrong.str().empty(); --left)
    {
      _asked.asked.clear();
      _asked.saw.clear();
      const int what = _dice.below(14);
      OrderId id = _dice.oneIn(15) || _ids.empty() ? OrderId{777} : _dice.pick(_ids);
      if (!_orders.empty() && !_dice.oneIn(5))
      {
        id = _dice.pick(_orders).first;
      }
      if (what < 4 || _ids.empty())
      {
        place();
      }
      else if (what == 4)
      {
        const char gate = _dice.pick(std::string("kvr"));
        attach(gate, !_gates.has(gate));
      }
      else if (what == 5)
      {
        cancel(id);
      }
      else if (what == 6 && _dice.oneIn(4))
      {
        cancelAll();
      }
      else
      {
        modify(id);
      }
      finish();
      compareWithTheSimulator();
    }
  }

  double market() const { return _trades[_met].first; }

  // The last trade the venue has seen. What waited for a book comes in before
  // the trade that follows it.
  double lastTrade() const
  {
    const bool isBeforeTheTrade = _comesWithABook.contains(_met) && !_isMatched;
    return _reach[_met] == Reach::Nothing || isBeforeTheTrade ? _lastSeen : market();
  }

  // ── What the venue does by itself ──

  // The venue sees a trade, unless it is down.
  void meet(size_t trade)
  {
    if (trade == _met && trade != 0)
    {
      return;
    }
    if (trade >= _trades.size())
    {
      _wrong << " an event after the last trade";
      return;
    }
    missRefusals();
    if (trade != 0 && _reach[trade] != Reach::All && _reach[trade] != _reach[trade - 1])
    {
      countWhatIsHeldAgain();
    }
    _isStillUp = _startsLateAt.contains(trade) && _reach[trade - 1] != Reach::Nothing;
    _isToCancelAll = _cancelsAllAt.contains(trade);
    _met = trade;
    _isMatched = false;
    _seenBefore = _lastSeen;
    _arrived = 0;
    if (_wrong.str().empty())
    {
      _steps << "\ntrade " << trade << " at " << market() << " x " << _trades[trade].second << ", reach "
             << static_cast<int>(_reach[trade]) << (_isStillUp ? ", late" : "") << (_isToCancelAll ? ", cancels all" : "");
    }
  }

  void hearOfRefusal(const lrvx::OrderEvent& event)
  {
    if (_stepping)
    {
      _wrong << " a refusal is told inside the step";
    }
    if (_refusals.empty())
    {
      _wrong << " nothing was refused";
      return;
    }
    const Refusal want = _refusals.front();
    _refusals.pop_front();
    if (event.status != want.status || event.order.id != want.id || event.rejectReason != want.token)
    {
      _wrong << " heard of " << nameOf(event.status) << " " << event.order.id << " " << event.rejectReason << ", want "
             << nameOf(want.status) << " " << want.id << " " << want.token;
    }
  }

  void missRefusals()
  {
    if (!_refusals.empty())
    {
      _wrong << " not told that " << _refusals.front().id << " was refused by " << _refusals.front().token;
    }
  }

  void countWhatIsHeldAgain()
  {
    for (const auto& [id, line] : _orders)
    {
      _seen.heldAgain += std::count_if(line.waiting.begin(), line.waiting.end(), [](const Replacement& replacement)
                                       { return !replacement.isSent && replacement.filled > 0; });
    }
  }

  void cancelWhatIsIn()
  {
    ++_together;
    std::vector<OrderId> ids;
    for (const auto& [id, line] : _orders)
    {
      if (line.isIn)
      {
        ids.push_back(id);
      }
    }
    for (const OrderId id : ids)
    {
      carryOut({What::Cancel, id, {}, _together});
    }
  }

  // Does the next thing that comes without the market. False when there is none.
  bool goOn(bool afterTheMarket = true)
  {
    if (_entering != 0)
    {
      enter(std::exchange(_entering, 0));
      return true;
    }
    if (_reach[_met] != Reach::Nothing || _isStillUp)
    {
      const auto due = std::min_element(_onTheirWay.begin(), _onTheirWay.end(), [](const Request& a, const Request& b)
                                        { return a.lands < b.lands; });
      if (due != _onTheirWay.end() && due->lands <= _met)
      {
        const Request request = *due;
        _onTheirWay.erase(due);
        carryOut(request);
        return request.together == 0 || !isNextTogether(request) || goOn();
      }
      _isStillUp = false;
    }
    if (std::exchange(_isToCancelAll, false))
    {
      cancelWhatIsIn();
      return true;
    }
    for (size_t place = 0; place < _held.size(); ++place)
    {
      if (passes(_held[place], place))
      {
        const Request request = _held[place];
        _held.erase(_held.begin() + static_cast<std::ptrdiff_t>(place));
        goOut(request, place);
        return true;
      }
    }
    if (!afterTheMarket)
    {
      return false;
    }
    if (matchTheMarket())
    {
      return true;
    }
    if (!_fromEvents.empty())
    {
      const Request request = _fromEvents.front();
      _fromEvents.pop_front();
      send(request, _held.size());
      return true;
    }
    return false;
  }

  bool matchTheMarket()
  {
    if (std::exchange(_isMatched, true))
    {
      return false;
    }
    trail();
    return true;
  }

  void finish()
  {
    stopWaitingForWhatMayBeMissing();
    while (_answers.empty() && _wrong.str().empty() && goOn())
    {
    }
    if (_venue == Venue::CustomExecutor)
    {
      while (!_answers.empty())
      {
        _answers.clear();
        finish();
      }
    }
    if (!_answers.empty())
    {
      _wrong << " " << nameOf(_answers.front().status) << " " << _answers.front().id << " did not come";
    }
  }

  void expect(Status status, OrderId id, const std::string& reason)
  {
    while (_answers.empty() && goOn())
    {
    }
    if (_answers.empty())
    {
      _wrong << " nothing was to come";
      return;
    }
    const Answer next = _answers.front();
    for (auto answer = _answers.begin(); answer != _answers.end() && (answer == _answers.begin() || (next.together != 0 && answer->together == next.together)); ++answer)
    {
      if (answer->id == id && answer->status == status && answer->reasons.contains(reason))
      {
        _answers.erase(answer);
        return;
      }
    }
    if (next.mayBeMissing)
    {
      stopWaitingForWhatMayBeMissing();
      expect(status, id, reason);
      return;
    }
    _wrong << " " << nameOf(next.status) << " " << next.id << " " << *next.reasons.begin() << " was to come";
  }

  void stopWaitingForWhatMayBeMissing()
  {
    std::erase_if(_answers, [](const Answer& answer)
                  { return answer.mayBeMissing; });
  }

  // The market fills or triggers after the venue has done what is due, except
  // an order that has just come in or been moved.
  Line* movedByTheMarket(OrderId id)
  {
    stopWaitingForWhatMayBeMissing();
    if (_entering == id)
    {
      goOn();
    }
    if (_arrived != id)
    {
      while (_answers.empty() && goOn(false))
      {
      }
      matchTheMarket();
    }
    if (!_answers.empty())
    {
      _wrong << " " << nameOf(_answers.front().status) << " " << _answers.front().id << " was to come before";
    }
    const auto line = _orders.find(id);
    if (line == _orders.end() || !line->second.isIn)
    {
      _wrong << " " << id << " is not in";
      return nullptr;
    }
    return &line->second;
  }

  void trigger(OrderId id)
  {
    if (Line* line = movedByTheMarket(id))
    {
      const bool isAbove = (line->type == OrderType::TAKE_PROFIT_MARKET) == (line->side == Side::SELL);
      const auto isReachedBy = [&](double price)
      { return isAbove ? price >= line->price : price <= line->price; };
      // The book that comes before a trade triggers by the last trade before it.
      const bool isReached = isReachedBy(market()) || (_comesWithABook.contains(_met) && isReachedBy(_seenBefore));
      if (line->type == OrderType::LIMIT || !isReached)
      {
        _wrong << " the trigger is at " << line->price;
      }
      line->isTriggered = true;
    }
  }

  void fill(OrderId id, double quantity, bool whole)
  {
    Line* line = movedByTheMarket(id);
    if (line == nullptr)
    {
      return;
    }
    if (!line->isTriggered && (line->type != OrderType::LIMIT || (line->side == Side::BUY ? market() > line->price : market() < line->price)))
    {
      _wrong << " the order is at " << line->price;
    }
    line->left -= quantity;
    if (line->left < 0 || whole != (line->left == 0))
    {
      _wrong << " " << line->left << " are left";
    }
    for (Replacement& replacement : line->waiting)
    {
      replacement.filled += quantity;
    }
    ++_seen.fills;
    _seen.filledAtOnce += _arrived == id && !line->waiting.empty() ? 1 : 0;
    if (whole)
    {
      tellWhoWaitsForAFilledOrder(id);
      _orders.erase(id);
    }
  }

  // Each request gets its answer, in any order. One that is only being sent as
  // the order fills is late, or finds the order gone.
  void tellWhoWaitsForAFilledOrder(OrderId id)
  {
    ++_together;
    for (std::deque<Request>* requests : {&_onTheirWay, &_held, &_fromEvents})
    {
      for (size_t place = 0; place < requests->size();)
      {
        const Request request = (*requests)[place];
        const bool isWaiting = requests == &_onTheirWay;
        const bool isSent = isWaiting || passes(request, requests == &_held ? place : _held.size());
        if (isSent && request.id == id)
        {
          refuse(request, isWaiting);
          requests->erase(requests->begin() + static_cast<std::ptrdiff_t>(place));
          continue;
        }
        if (isSent && std::count(request.all.begin(), request.all.end(), id) != 0)
        {
          refuse({What::Cancel, id}, false);
        }
        ++place;
      }
    }
  }

  void refuse(const Request& request, bool isWaiting)
  {
    if (request.what == What::Cancel)
    {
      // A cancel-all has nothing to add to a cancel that is on its way.
      const bool isAnother = request.together != 0 && std::any_of(_answers.begin(), _answers.end(), [&](const Answer& answer)
                                                                  { return answer.status == Status::REJECTED; });
      const bool mayBeMissing = isAnother || !isWaiting;
      _answers.insert(mayBeMissing ? _answers.end() : _answers.begin(),
                      {Status::REJECTED, request.id, {"late_cancel_after_fill"}, _together, mayBeMissing});
      return;
    }
    std::set<std::string> reasons{"late_replace_after_fill"};
    if (_orders.at(request.id).isTriggered)
    {
      reasons.insert("late_replace_after_trigger");
    }
    if (!isWaiting)
    {
      reasons.insert("unknown_order");
    }
    _answers.insert(isWaiting ? _answers.begin() : _answers.end(), {Status::REPLACE_REJECTED, request.id, reasons, _together});
  }

  void trail()
  {
    if (_reach[_met] == Reach::Nothing)
    {
      return;
    }
    _lastSeen = market();
    for (auto& [id, line] : _orders)
    {
      if (line.isIn && line.type == OrderType::TRAILING_STOP && _venue != Venue::CustomExecutor)
      {
        const double sign = line.side == Side::SELL ? 1 : -1;
        line.price = sign * std::max(sign * line.price, sign * market() - line.trailing);
      }
    }
  }

  void enter(OrderId id)
  {
    Line& line = _orders.at(id);
    line.isIn = true;
    _arrived = id;
    if (line.type == OrderType::TRAILING_STOP && _venue != Venue::CustomExecutor)
    {
      line.price = lastTrade() - (line.side == Side::SELL ? 1 : -1) * line.trailing;
    }
  }

  // ── What becomes of a request ──

  // Whether the venue takes it now, with this many held before it. One about an
  // order waits behind an earlier one about it, a cancel not behind a
  // replacement. All are cancelled one by one.
  bool passes(const Request& request, size_t before) const
  {
    const Reach reach = _reach[_met];
    const bool isSubmit = request.what == What::Submit;
    const bool isReplace = request.what == What::Replace;
    if (reach != Reach::All && (reach == Reach::Nothing || isReplace || isSubmit == (reach == Reach::NoSubmits)))
    {
      return false;
    }
    return request.what == What::CancelAll ||
           std::none_of(_held.begin(), _held.begin() + static_cast<std::ptrdiff_t>(before), [&](const Request& earlier)
                        { return earlier.id == request.id && (isReplace || earlier.what != What::Replace); });
  }

  // The strategy asks for it. From inside an event it comes after everything
  // that is being done.
  void ask(const Request& request)
  {
    if (!_isInAnEvent)
    {
      send(request, _held.size());
    }
    else
    {
      (_isMatched ? _fromEvents : _held).push_back(request);
    }
  }

  void send(const Request& request, size_t place)
  {
    if (passes(request, place))
    {
      goOut(request, place);
    }
    else
    {
      _held.insert(_held.begin() + static_cast<std::ptrdiff_t>(place), request);
    }
  }

  void goOut(Request request, size_t place)
  {
    if (request.what == What::Submit)
    {
      _answers.push_back({Status::SUBMITTED, request.id});
      request.lands = _met + _submitTakes;
      if (_submitTakes == 0)
      {
        carryOut(request);
        return;
      }
    }
    else if (request.what == What::CancelAll)
    {
      ++_together;
      for (const OrderId id : request.all)
      {
        if (_orders.contains(id))
        {
          const size_t held = _held.size();
          send({What::Cancel, id, {}, _together}, place);
          place += _held.size() - held;
        }
      }
      return;
    }
    else if (!_orders.contains(request.id))
    {
      if (request.what == What::Replace)
      {
        _answers.push_back({Status::REPLACE_REJECTED, request.id, {"unknown_order"}});
      }
      return;
    }
    else
    {
      size_t takes = _cancelTakes;
      if (request.what == What::Replace)
      {
        takes = _replaceTakes;
        std::deque<Replacement>& waiting = _orders.at(request.id).waiting;
        const auto replacement = std::find_if(waiting.begin(), waiting.end(), [](const Replacement& each)
                                              { return !each.isSent; });
        replacement->isSent = true;
        _seen.sentOn += replacement->filled > 0 && takes != 0 ? 1 : 0;
      }
      const auto submit = std::find_if(_onTheirWay.begin(), _onTheirWay.end(), [&](const Request& before)
                                       { return before.what == What::Submit && before.id == request.id; });
      request.lands = std::max(_met + takes, submit == _onTheirWay.end() ? 0 : submit->lands);
      _seen.overtakenCancels += std::count_if(_onTheirWay.begin(), _onTheirWay.end(), [&](const Request& before)
                                              { return before.what == What::Cancel && before.id == request.id && before.lands > request.lands; });
      if (request.lands == _met)
      {
        carryOut(request);
        return;
      }
    }
    _onTheirWay.push_back(request);
  }

  bool isOnItsWay(What what, OrderId id) const
  {
    return std::any_of(_onTheirWay.begin(), _onTheirWay.end(), [&](const Request& request)
                       { return request.what == what && request.id == id; });
  }

  bool isNextTogether(const Request& request) const
  {
    return std::any_of(_onTheirWay.begin(), _onTheirWay.end(), [&](const Request& next)
                       { return next.together == request.together && next.lands == request.lands; });
  }

  void carryOut(const Request& request)
  {
    if (request.what == What::Submit)
    {
      _answers.push_back({Status::ACCEPTED, request.id});
      _entering = request.id;
      return;
    }
    if (request.what == What::Cancel)
    {
      _answers.push_back({Status::CANCELED, request.id, {""}, request.together});
      drop(request.id, request.together);
      return;
    }
    Line& line = _orders.at(request.id);
    const Replacement replacement = line.waiting.front();
    line.waiting.pop_front();
    line.price = replacement.price == 0 && _venue != Venue::CustomExecutor ? line.price : replacement.price;
    line.left = replacement.quantity - replacement.filled;
    _seen.landedAfterFills += replacement.filled > 0 ? 1 : 0;
    _seen.endedAtZero += line.left <= 0 ? 1 : 0;
    _arrived = request.id;
    _answers.push_back({Status::REPLACED, request.id});
    if (line.left <= 0)
    {
      _answers.push_back({Status::CANCELED, request.id});
      drop(request.id);
    }
  }

  // The order is cancelled, and every replacement on its way to it is refused.
  void drop(OrderId id, size_t together = 0)
  {
    for (const Request& request : _onTheirWay)
    {
      if (request.id == id && request.what == What::Replace)
      {
        _answers.push_back({Status::REPLACE_REJECTED, id, {"unknown_order"}, together});
      }
    }
    std::erase_if(_onTheirWay, [&](const Request& request)
                  { return request.id == id; });
    _orders.erase(id);
  }

  void compareWithTheSimulator()
  {
    if (_venue == Venue::CustomExecutor || !_wrong.str().empty())
    {
      return;
    }
    const auto& sim = _runner.executor();
    for (const auto& [id, line] : _orders)
    {
      const Order* live = sim.findOrder(id);
      if ((live != nullptr) != line.isIn)
      {
        _wrong << " " << id << (line.isIn ? " is gone" : " is in already");
        continue;
      }
      if (live != nullptr)
      {
        const double price = line.type == OrderType::TRAILING_STOP ? line.price : workingPrice(*live);
        const double left = (live->quantity - live->filledQuantity).toDouble();
        if (live->type != line.type || live->side != line.side || price != line.price || left != line.left)
        {
          _wrong << " " << id << " is at " << price << " with " << left << " left, want " << line.price << " with " << line.left;
        }
      }
      const std::optional<Order> asked = sim.orderAsRequested(id);
      if (!asked)
      {
        _wrong << " " << id << " is unknown";
        continue;
      }
      const double left = std::max(0.0, (asked->quantity - asked->filledQuantity).toDouble());
      if (asked->type != line.type || asked->side != line.side || workingPrice(*asked) != line.askedPrice() || left != line.askedLeft())
      {
        _wrong << " " << id << " was asked to be at " << workingPrice(*asked) << " with " << left << " left, want "
               << line.askedPrice() << " with " << line.askedLeft();
      }
      if (!line.waiting.empty() && asked->filledQuantity.toDouble() != line.waiting.back().filled)
      {
        _wrong << " " << id << " filled " << asked->filledQuantity.toDouble() << " since it was asked for, want " << line.waiting.back().filled;
      }
    }
    for (const OrderId id : _ids)
    {
      if (!_orders.contains(id) && sim.orderAsRequested(id))
      {
        _wrong << " " << id << " is still known";
      }
    }
  }

  static bool worksAtATrigger(OrderType type)
  {
    return type == OrderType::STOP_MARKET || type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TRAILING_STOP;
  }
  static double workingPrice(const Order& order)
  {
    return (worksAtATrigger(order.type) ? order.triggerPrice : order.price).toDouble();
  }

  // ── What the strategy does ──

  // The id of a new order is known from its first event, or once it is sent.
  void takeIn(OrderId id)
  {
    _orders[id] = *std::exchange(_placing, nullptr);
    ask({What::Submit, id});
  }

  void place()
  {
    if (market() != kMarket)
    {
      return;
    }
    Line line;
    const int what = _dice.below(7);
    // A trade is a sell into the bid: only a buy limit is filled in part.
    line.side = _dice.oneIn(what > 3 ? 4 : 2) ? Side::SELL : Side::BUY;
    line.left = 2 + _dice.below(6);
    const double up = line.side == Side::BUY ? 1 : -1;
    line.price = kMarket - up * 10;
    _asked.refusing = _dice.pick(std::string("kvr---"));
    const auto [asked, passes] = _gates.ask(_asked.refusing);
    _placing = passes ? &line : nullptr;
    _steps << "\n place";
    OrderId id = 0;
    if (what == 0)
    {
      line.type = OrderType::STOP_MARKET;
      line.price = kMarket + up * 10;
      id = _strategy.emitStopMarket(_symbol, line.side, px(line.price), qty(line.left));
    }
    else if (what == 1)
    {
      line.type = OrderType::TAKE_PROFIT_MARKET;
      id = _strategy.emitTakeProfitMarket(_symbol, line.side, px(line.price), qty(line.left));
    }
    else if (what == 2)
    {
      line.type = OrderType::TRAILING_STOP;
      line.trailing = 5;
      line.price = 0;
      id = _strategy.emitTrailingStop(_symbol, line.side, px(line.trailing), qty(line.left));
    }
    else if (what == 3 && _venue == Venue::CustomExecutor)
    {
      line.type = OrderType::STOP_LIMIT;
      line.stopLimitTrigger = kMarket + up * 10;
      line.price = kMarket + up * 12;
      id = _strategy.emitStopLimit(_symbol, line.side, px(line.stopLimitTrigger), px(line.price), qty(line.left));
    }
    else
    {
      id = line.side == Side::BUY ? _strategy.emitLimitBuy(_symbol, px(line.price), qty(line.left))
                                  : _strategy.emitLimitSell(_symbol, px(line.price), qty(line.left));
    }
    _steps << "\n   is " << id << ": type " << static_cast<int>(line.type) << " side " << static_cast<int>(line.side)
           << " at " << line.price << " x " << line.left << ", refusing: " << _asked.refusing;
    _ids.push_back(id);
    if (_placing != nullptr)
    {
      takeIn(id);
    }
    if (!passes)
    {
      _refusals.push_back({Status::REJECTED, id, gateToken(_asked.refusing)});
    }
    if (_asked.asked != asked)
    {
      _wrong << " asked '" << _asked.asked << "', want '" << asked << "'";
    }
  }

  void cancel(OrderId id)
  {
    _steps << "\n cancel " << id;
    _seen.canceledBeforeAccepted += isOnItsWay(What::Submit, id) ? 1 : 0;
    ask({What::Cancel, id});
    _strategy.emitCancel(id);
  }

  void cancelAll()
  {
    _steps << "\n cancel all";
    Request request{What::CancelAll, 0};
    for (const auto& [id, line] : _orders)
    {
      request.all.push_back(id);
    }
    ask(request);
    _strategy.emitCancelAll(_symbol);
  }

  void modify(OrderId id)
  {
    const auto at = _orders.find(id);
    const bool known = at != _orders.end();
    const Line line = known ? at->second : Line{};
    const double price = line.askedPrice();
    const double left = line.askedLeft();
    const double somewhere = price != 0 ? price : line.side == Side::SELL ? 95
                                                                          : 105;
    double newPrice = _dice.oneIn(2) ? price : somewhere + _dice.below(5) - 2;
    if (line.type == OrderType::TRAILING_STOP && _dice.oneIn(4))
    {
      newPrice = 0;
    }
    const double newQuantity =
        std::max(0.5, _dice.pick(std::vector<double>{left, left, left + 0.5, left - 0.5, left + 2, 0.5, 1, 1, 50}));
    const bool keepsTheTrigger =
        line.type == OrderType::TRAILING_STOP && newPrice == 0 && _venue != Venue::CustomExecutor;
    const bool restsBelow = (line.type == OrderType::LIMIT || line.type == OrderType::TAKE_PROFIT_MARKET) == (line.side == Side::BUY);
    if (_venue != Venue::CustomExecutor && !keepsTheTrigger &&
        (restsBelow ? newPrice >= market() : newPrice <= market()))
    {
      return;
    }
    const bool addsRisk = known && ((newPrice != price && !keepsTheTrigger) || newQuantity > left);
    _asked.refusing = _dice.pick(std::string("kvr---"));
    const auto [asked, passes] = addsRisk ? _gates.ask(_asked.refusing) : std::pair{std::string(), true};
    _steps << "\n modify " << id << " to " << newPrice << " x " << newQuantity << ", refusing: " << _asked.refusing;
    if (passes)
    {
      replace(id, newPrice, newQuantity);
    }
    _drops.clear();
    _custom.replaced.clear();
    _strategy.emitModify(id, px(newPrice), qty(newQuantity));
    if (known && !_gates.none())
    {
      ++(addsRisk ? _seen.asked : _seen.unasked);
      _seen.refused += passes ? 0 : 1;
      _seen.waited += line.waiting.empty() ? 0 : 1;
      _seen.filledMeanwhile += !line.waiting.empty() && line.waiting.back().filled > 0 ? 1 : 0;
    }

    compareTheAsked(id, line, newPrice, newQuantity, asked, passes);
    if (_venue == Venue::CustomExecutor)
    {
      if (_custom.replaced.size() != (passes ? 1 : 0))
      {
        _wrong << " the executor got " << _custom.replaced.size() << " replacements";
      }
      else if (known && passes &&
               (_custom.replaced[0].first != id || !isWhatItBecomes(_custom.replaced[0].second, line, newPrice, newQuantity)))
      {
        _wrong << " the executor got another order";
      }
    }
  }

  void replace(OrderId id, double price, double quantity)
  {
    if (const auto line = _orders.find(id); line != _orders.end())
    {
      line->second.waiting.push_back({price, quantity});
      _seen.severalWait += line->second.waiting.size() > 2 ? 1 : 0;
      _seen.sentBeforeAccepted += isOnItsWay(What::Submit, id) ? 1 : 0;
    }
    ask({What::Replace, id});
  }

  void compareTheAsked(OrderId id, const Line& line, double price, double quantity, const std::string& asked, bool passes)
  {
    if (_asked.asked != asked)
    {
      _wrong << " asked '" << _asked.asked << "', want '" << asked << "' with " << line.askedLeft() << " left at " << line.askedPrice();
    }
    for (const Order& saw : _asked.saw)
    {
      if (saw.id != id || !isWhatItBecomes(saw, line, price, quantity))
      {
        _wrong << " a gate saw side " << static_cast<int>(saw.side) << " type " << static_cast<int>(saw.type) << " at "
               << workingPrice(saw) << " x " << saw.quantity.toDouble();
      }
    }
    const std::vector<std::string> drops =
        passes ? std::vector<std::string>{} : std::vector<std::string>{gateToken(_asked.refusing)};
    if (!passes)
    {
      _refusals.push_back({Status::REPLACE_REJECTED, id, drops[0]});
    }
    if (_drops != drops)
    {
      _wrong << " " << _drops.size() << " drops, want " << drops.size() << (passes ? "" : " by " + drops[0]);
    }
  }

  // The order is in no book while it is submitted, accepted or triggered.
  void changeInItsEvent(OrderId id, size_t& seen)
  {
    const auto at = _orders.find(id);
    if (at == _orders.end() || _dice.oneIn(2) || !_wrong.str().empty())
    {
      return;
    }
    if (_dice.oneIn(6))
    {
      const bool outer = std::exchange(_isInAnEvent, true);
      cancel(id);
      _isInAnEvent = outer;
      ++_seen.canceledInItsEvent;
      return;
    }
    const Line line = at->second;
    // A trailing stop has no trigger until it is in, and another one after that.
    const bool isMoved = line.type != OrderType::TRAILING_STOP && _dice.oneIn(2);
    const double price = line.askedPrice() + (isMoved ? 1 : 0);
    const double quantity = std::max(0.5, line.askedLeft() + (isMoved ? 0 : _dice.pick(std::vector<double>{0.5, 0.5, -0.5})));
    const AskedGates askedBefore = std::exchange(_asked, AskedGates{});
    const std::vector<std::string> dropsBefore = std::exchange(_drops, {});
    _asked.refusing = _gates.none() || _dice.oneIn(2) ? '-' : _gates.last();
    const bool addsRisk = isMoved || quantity > line.askedLeft();
    const auto [asked, passes] = addsRisk ? _gates.ask(_asked.refusing) : std::pair{std::string(), true};
    _steps << "\n in this event: modify to " << price << " x " << quantity << (passes ? "" : ", refused");
    const bool outer = std::exchange(_isInAnEvent, true);
    if (passes)
    {
      replace(id, price, quantity);
    }
    _strategy.emitModify(id, px(price), qty(quantity));
    _isInAnEvent = outer;
    compareTheAsked(id, line, price, quantity, asked, passes);
    _asked = askedBefore;
    _drops = dropsBefore;
    ++seen;
    _seen.sentInItsEvent += passes ? 1 : 0;
  }

  bool isWhatItBecomes(const Order& order, const Line& line, double price, double quantity) const
  {
    return order.symbol == _symbol && order.side == line.side && order.type == line.type &&
           workingPrice(order) == price && order.quantity.toDouble() == quantity &&
           order.trailingOffset.toDouble() == line.trailing &&
           (line.type != OrderType::STOP_LIMIT || order.triggerPrice.toDouble() == line.stopLimitTrigger);
  }

  Venue _venue;
  Dice _dice;
  Seen& _seen;
  lrvx::SymbolRegistry _registry;
  SymbolId _symbol;
  lrvx::BacktestRunner _runner;
  RandomStrategy _strategy;
  AskedGates _asked;
  RandomKillSwitch _killSwitch{_asked};
  RandomValidator _validator{_asked};
  RandomRisk _risk{_asked};
  RecordingExecutor _custom;
  lrvx::VenueAvailability _outages;
  std::vector<Reach> _reach;  // by trade
  // By the first trade of an outage.
  std::set<size_t> _cancelsAllAt;
  std::set<size_t> _startsLateAt;
  std::vector<std::pair<double, double>> _trades;
  size_t _submitTakes{0};  // in trades
  size_t _replaceTakes{0};
  size_t _cancelTakes{0};
  size_t _next{0};  // the first trade the strategy has not seen
  size_t _met{std::numeric_limits<size_t>::max()};
  double _lastSeen{kMarket};    // by the venue
  double _seenBefore{kMarket};  // as the trade that was met came
  bool _stepping{false};
  bool _isInAnEvent{false};
  AttachedGates _gates;
  std::map<OrderId, Line> _orders;
  const Line* _placing{nullptr};
  // In the order they were made.
  std::deque<Request> _held;
  std::deque<Request> _onTheirWay;
  std::deque<Request> _fromEvents;
  std::deque<Answer> _answers;  // to come, before anything else is done
  size_t _together{0};
  OrderId _entering{0};              // is in once its ACCEPTED is over
  OrderId _arrived{0};               // the last one that came in or was moved
  std::set<size_t> _comesWithABook;  // the first trades after an outage of it all
  bool _isStillUp{false};            // for what is due before the outage starts
  bool _isToCancelAll{false};        // as the outage starts
  bool _isMatched{false};            // against the trade that was met
  std::vector<OrderId> _ids;
  std::vector<std::string> _drops;
  std::deque<Refusal> _refusals;  // not told yet
  std::ostringstream _steps;
  std::ostringstream _wrong;
};

class RandomBacktestSequences : public ::testing::TestWithParam<Venue>
{
};

TEST_P(RandomBacktestSequences, FollowTheRule)
{
  Seen seen;
  const uint64_t sequences = GetParam() == Venue::OutagesAndLatency ? 2 * kSequences : kSequences;
  for (uint64_t seed = 1; seed <= sequences; ++seed)
  {
    ASSERT_EQ(BacktestSequence(GetParam(), seed, seen).run(), "") << "seed " << seed;
  }
  EXPECT_GT(seen.asked, 4 * kSequences);
  EXPECT_GT(seen.refused, kSequences);
  EXPECT_GT(seen.unasked, 2 * kSequences);
  if (GetParam() != Venue::CustomExecutor)
  {
    EXPECT_GT(seen.fills, kSequences / 2);
    EXPECT_GT(seen.whenSubmitted, kSequences / 2);
    EXPECT_GT(seen.whenAccepted, kSequences / 2);
    EXPECT_GT(seen.whenTriggered, kSequences / 20);
    EXPECT_GT(seen.sentInItsEvent, kSequences);
    EXPECT_GT(seen.canceledInItsEvent, kSequences / 2);
  }
  const bool hasOutages = GetParam() == Venue::Outages || GetParam() == Venue::OutagesAndLatency;
  if (hasOutages || GetParam() == Venue::Latency)
  {
    EXPECT_GT(seen.waited, kSequences / 2);
    EXPECT_GT(seen.filledMeanwhile, kSequences / 50);
    EXPECT_GT(seen.severalWait, kSequences);
    EXPECT_GT(seen.landedAfterFills, kSequences / 20);
    EXPECT_GT(seen.endedAtZero, kSequences / 100);
  }
  if (GetParam() == Venue::Latency || GetParam() == Venue::OutagesAndLatency)
  {
    EXPECT_GT(seen.sentBeforeAccepted, kSequences);
    EXPECT_GT(seen.canceledBeforeAccepted, kSequences / 4);
    EXPECT_GT(seen.overtakenCancels, kSequences / 5);
  }
  if (hasOutages)
  {
    EXPECT_GT(seen.heldAgain, kSequences / 50);
  }
  if (GetParam() == Venue::OutagesAndLatency)
  {
    EXPECT_GT(seen.sentOn, kSequences / 50);
    EXPECT_GT(seen.filledAtOnce, kSequences / 50);
  }
}
INSTANTIATE_TEST_SUITE_P(Venues, RandomBacktestSequences,
                         ::testing::Values(Venue::CustomExecutor, Venue::Prompt, Venue::Outages, Venue::Latency,
                                           Venue::OutagesAndLatency),
                         [](const auto& info) -> std::string
                         {
                           switch (info.param)
                           {
                             case Venue::CustomExecutor:
                               return "CustomExecutor";
                             case Venue::Prompt:
                               return "Prompt";
                             case Venue::Outages:
                               return "Outages";
                             case Venue::Latency:
                               return "Latency";
                             default:
                               return "OutagesAndLatency";
                           }
                         });

}  // namespace

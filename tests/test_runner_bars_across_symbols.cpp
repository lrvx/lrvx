/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Bars of several symbols and of several lengths: which bars the simulator has
// walked when the strategy gets one, and at which price of which bar an order
// sent from a bar callback goes out.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/strategy/strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{

constexpr int64_t kMinuteNs = 60'000'000'000;
constexpr int64_t kT0 = 1'767'225'600LL * 1'000'000'000;  // a minute boundary

constexpr SymbolId A = 1;
constexpr SymbolId B = 2;

struct Prices
{
  double open;
  double high;
  double low;
  double close;
};

Prices flat(double price) { return {price, price, price, price}; }

TimePoint minute(int64_t n) { return TimePoint{std::chrono::nanoseconds{kT0 + n * kMinuteNs}}; }

BarEvent barAt(SymbolId sym, TimePoint start, TimePoint end, const Prices& p)
{
  BarEvent ev{};
  ev.symbol = sym;
  ev.barType = BarType::Time;
  ev.bar.open = Price::fromDouble(p.open);
  ev.bar.high = Price::fromDouble(p.high);
  ev.bar.low = Price::fromDouble(p.low);
  ev.bar.close = Price::fromDouble(p.close);
  ev.bar.volume = Volume::fromDouble(1000.0);
  ev.bar.startTime = start;
  ev.bar.endTime = end;
  return ev;
}

// The bar from minute `from` to minute `to`.
BarEvent bar(SymbolId sym, int64_t from, int64_t to, const Prices& p)
{
  return barAt(sym, minute(from), minute(to), p);
}

// A bar that ends at minute `to` and does not say when it opened.
BarEvent unopened(SymbolId sym, int64_t to, const Prices& p)
{
  return barAt(sym, TimePoint{}, minute(to), p);
}

BarEvent untimed(SymbolId sym, const Prices& p) { return barAt(sym, TimePoint{}, TimePoint{}, p); }

std::string spanOf(const BarEvent& ev)
{
  const auto mark = [](TimePoint t)
  {
    const int64_t ns = t.time_since_epoch().count();
    return ns == 0 ? std::string("?") : std::to_string((ns - kT0) / kMinuteNs);
  };
  return std::string(ev.symbol == A ? "A" : "B") + " " + mark(ev.bar.startTime) + "-" +
         mark(ev.bar.endTime);
}

// Sends orders and numbers them from 1 in every run.
class Bot : public Strategy
{
 public:
  explicit Bot(const SymbolRegistry& registry) : Strategy(1, {A, B}, registry) {}

  std::function<void(Bot&)> onStart;
  std::function<void(Bot&, const BarEvent&)> onBarHook;

  void start() override
  {
    _sentBefore = _sent;
    if (onStart)
    {
      onStart(*this);
    }
  }

  OrderId market(SymbolId sym, Side side, double qty = 1.0)
  {
    ++_sent;
    return side == Side::BUY ? emitMarketBuy(sym, Quantity::fromDouble(qty))
                             : emitMarketSell(sym, Quantity::fromDouble(qty));
  }
  OrderId limit(SymbolId sym, Side side, double price, double qty = 1.0)
  {
    ++_sent;
    return side == Side::BUY
               ? emitLimitBuy(sym, Price::fromDouble(price), Quantity::fromDouble(qty))
               : emitLimitSell(sym, Price::fromDouble(price), Quantity::fromDouble(qty));
  }
  OrderId stop(SymbolId sym, Side side, double trigger, double qty = 1.0)
  {
    ++_sent;
    return emitStopMarket(sym, side, Price::fromDouble(trigger), Quantity::fromDouble(qty));
  }
  OrderId takeProfit(SymbolId sym, Side side, double trigger, double qty = 1.0)
  {
    ++_sent;
    return emitTakeProfitMarket(sym, side, Price::fromDouble(trigger), Quantity::fromDouble(qty));
  }
  OrderId trailing(SymbolId sym, Side side, double offset, double qty = 1.0)
  {
    ++_sent;
    return emitTrailingStop(sym, side, Price::fromDouble(offset), Quantity::fromDouble(qty));
  }
  void cancel(OrderId id) { emitCancel(id); }
  void modify(OrderId id, double price, double qty)
  {
    emitModify(id, Price::fromDouble(price), Quantity::fromDouble(qty));
  }

  OrderId numberOf(OrderId id) const { return (id & 0xffff'ffffULL) - _sentBefore; }

 protected:
  void onSymbolBar(SymbolContext&, const BarEvent& ev) override { onBarHook(*this, ev); }

 private:
  uint64_t _sent{0};
  uint64_t _sentBefore{0};
};

// A runner with one strategy, and everything that happened in the last run in
// one list: "1: bar B 0-1" is the callback of a bar, "2: FILLED 1 1@120 taker"
// an order event, both with the minute of the simulated clock.
class Rig
{
 public:
  using Action = std::function<void(Bot&)>;

  Rig() : bot(registry()), _listener(*this)
  {
    bot.onBarHook = [this](Bot& b, const BarEvent& ev)
    {
      note("bar " + spanOf(ev));
      if (const auto it = _actions.find(spanOf(ev)); it != _actions.end())
      {
        it->second(b);
      }
    };
    runner.setStrategy(&bot);
    runner.addExecutionListener(&_listener);
  }

  // What the strategy does in the callback of a bar: on("A 0-1", ...).
  void on(const std::string& span, Action action) { _actions[span] = std::move(action); }
  // What it does in an order event: onOrder("FILLED 1 1@95 maker", ...).
  void onOrder(const std::string& event, Action action)
  {
    _orderActions[event] = std::move(action);
  }

  Trail run(const std::vector<BarEvent>& bars)
  {
    _log.clear();
    runner.runBars(bars);
    return _log;
  }

  // The events of the orders alone.
  Trail orders(const std::vector<BarEvent>& bars)
  {
    Trail lines = run(bars);
    std::erase_if(lines, [](const std::string& line)
                  { return line.find(": bar ") != std::string::npos; });
    return lines;
  }

  Trail fills(const std::vector<BarEvent>& bars)
  {
    Trail lines = run(bars);
    std::erase_if(lines, [](const std::string& line)
                  { return line.find(": FILLED ") == std::string::npos; });
    return lines;
  }

  size_t held() { return runner.executor().heldOrderCount(); }

  void note(const std::string& what)
  {
    const int64_t now = runner.clock().nowNs().raw();
    _log.push_back((now == 0 ? "0" : std::to_string((now - kT0) / kMinuteNs)) + ": " + what);
  }

  BacktestRunner runner;
  Bot bot;

 private:
  struct Listener : IOrderExecutionListener
  {
    explicit Listener(Rig& r) : IOrderExecutionListener(2), rig(r) {}
    void onOrderEvent(const OrderEvent& ev) override
    {
      if (ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED ||
          ev.status == OrderEventStatus::MARKET_POSITION_CHANGED)
      {
        return;
      }
      OrderEvent numbered = ev;
      numbered.order.id = rig.bot.numberOf(ev.order.id);
      numbered.newOrder.id = rig.bot.numberOf(ev.newOrder.id);
      const std::string event = describe(numbered);
      rig.note(event);
      if (const auto it = rig._orderActions.find(event); it != rig._orderActions.end())
      {
        it->second(rig.bot);
      }
    }
    Rig& rig;
  };

  static const SymbolRegistry& registry()
  {
    static const SymbolRegistry* const reg = []
    {
      auto* r = new SymbolRegistry();
      for (const char* name : {"AAA", "BBB"})
      {
        SymbolInfo info;
        info.exchange = "test";
        info.symbol = name;
        info.type = InstrumentType::Spot;
        info.tickSize = Price::fromDouble(0.01);
        r->registerSymbol(info);
      }
      return r;
    }();
    return *reg;
  }

  Listener _listener;
  std::map<std::string, Action> _actions;
  std::map<std::string, Action> _orderActions;
  Trail _log;
};

const char* nameOf(Side side) { return side == Side::BUY ? "buy" : "sell"; }

// The same bars with the two symbols of every pair in either order.
std::vector<std::vector<BarEvent>> eitherOrder(
    const std::vector<std::pair<BarEvent, BarEvent>>& pairs)
{
  std::vector<std::vector<BarEvent>> both(2);
  for (const auto& [first, second] : pairs)
  {
    both[0].push_back(first);
    both[0].push_back(second);
    both[1].push_back(second);
    both[1].push_back(first);
  }
  return both;
}

std::vector<BarEvent> joined(std::vector<BarEvent> bars, const std::vector<BarEvent>& more)
{
  bars.insert(bars.end(), more.begin(), more.end());
  return bars;
}

}  // namespace

// ===== One moment =====

TEST(RunnerBarsAcrossSymbols, EveryBarOfAMomentIsWalkedBeforeTheStrategyGetsOne)
{
  Rig rig;
  rig.on("A 0-1", [](Bot& b)
         {
           b.limit(A, Side::BUY, 95.0);
           b.limit(B, Side::BUY, 95.0); });

  const Trail log = rig.run({bar(A, 0, 1, flat(100.0)),
                             bar(B, 0, 1, flat(100.0)),
                             bar(A, 1, 2, {100.0, 101.0, 90.0, 98.0}),
                             bar(B, 1, 2, {100.0, 101.0, 90.0, 98.0})});

  EXPECT_EQ(log, (Trail{"1: bar A 0-1", "1: bar B 0-1",
                        "2: SUBMITTED 1", "2: ACCEPTED 1", "2: FILLED 1 1@95 maker",
                        "2: SUBMITTED 2", "2: ACCEPTED 2", "2: FILLED 2 1@95 maker",
                        "2: bar A 1-2", "2: bar B 1-2"}));
}

TEST(RunnerBarsAcrossSymbols, EveryBarIsAnEvent)
{
  const std::vector<BarEvent> bars{bar(A, 0, 1, flat(100.0)), bar(B, 0, 1, flat(50.0)),
                                   bar(A, 1, 2, flat(101.0)), bar(B, 1, 2, flat(51.0))};
  Rig rig;
  rig.run(bars);
  EXPECT_EQ(rig.runner.state().eventCount, bars.size());
}

TEST(RunnerBarsAcrossSymbols, CallbacksComeInTheOrderOfTheInput)
{
  struct Seen : IMarketDataSubscriber
  {
    explicit Seen(Rig& r) : rig(r) {}
    SubscriberId id() const override { return 3; }
    void onBar(const BarEvent& ev) override { rig.note("subscriber " + spanOf(ev)); }
    Rig& rig;
  };
  Rig rig;
  Seen subscriber(rig);
  rig.runner.addMarketDataSubscriber(&subscriber);

  const Trail log = rig.run({bar(B, 0, 1, flat(100.0)), bar(A, 0, 1, flat(100.0)),
                             bar(A, 1, 2, flat(100.0)), bar(B, 1, 2, flat(100.0))});

  EXPECT_EQ(log, (Trail{"1: bar B 0-1", "1: subscriber B 0-1", "1: bar A 0-1", "1: subscriber A 0-1",
                        "2: bar A 1-2", "2: subscriber A 1-2", "2: bar B 1-2",
                        "2: subscriber B 1-2"}));
}

// Bricks closed by one trade end at the same nanosecond. The second brick of a
// symbol is a moment of its own, with the bars that follow it.
TEST(RunnerBarsAcrossSymbols, ASecondBarOfASymbolStartsANewMoment)
{
  const auto brick = [](SymbolId sym, const Prices& p)
  { return barAt(sym, minute(1), minute(1), p); };
  Rig rig;
  int seen = 0;
  rig.on("A 1-1", [&seen](Bot& b)
         {
           if (++seen == 1)
           {
             b.market(A, Side::BUY);
             b.market(B, Side::BUY);
           } });

  const Trail log = rig.run({brick(A, {100.0, 101.0, 100.0, 101.0}),
                             brick(B, {200.0, 202.0, 200.0, 202.0}),
                             brick(A, {101.0, 102.0, 101.0, 102.0}),
                             brick(B, {202.0, 204.0, 202.0, 204.0})});

  EXPECT_EQ(log, (Trail{"1: bar A 1-1", "1: bar B 1-1",
                        "1: SUBMITTED 1", "1: ACCEPTED 1", "1: FILLED 1 1@101 taker",
                        "1: SUBMITTED 2", "1: ACCEPTED 2", "1: FILLED 2 1@202 taker",
                        "1: bar A 1-1", "1: bar B 1-1"}));
}

TEST(RunnerBarsAcrossSymbols, BarsWithoutATimeStayOneByOne)
{
  Rig rig;
  rig.bot.onStart = [](Bot& b)
  {
    b.limit(A, Side::BUY, 95.0);
    b.limit(B, Side::BUY, 95.0);
  };

  const Trail log = rig.run({untimed(A, {100.0, 101.0, 90.0, 98.0}),
                             untimed(B, {100.0, 101.0, 90.0, 98.0})});

  EXPECT_EQ(log, (Trail{"0: SUBMITTED 1", "0: ACCEPTED 1", "0: SUBMITTED 2", "0: ACCEPTED 2",
                        "0: FILLED 1 1@95 maker", "0: bar A ?-?",
                        "0: FILLED 2 1@95 maker", "0: bar B ?-?"}));
}

// ===== The next bar of the order's symbol =====

TEST(RunnerBarsAcrossSymbols, AnOrderForAnotherSymbolGoesOutAtItsNextOpen)
{
  for (const int64_t offset : kTimebaseOffsets)
  {
    const TimebaseOffset timebase(offset);
    for (const Side side : kBothSides)
    {
      for (const auto& bars : eitherOrder({
               {bar(A, 0, 1, flat(50.0)), bar(B, 0, 1, {110.0, 121.0, 108.0, 119.0})},
               {bar(A, 1, 2, flat(50.0)), bar(B, 1, 2, {120.0, 125.0, 115.0, 122.0})},
           }))
      {
        SCOPED_TRACE(std::string(nameOf(side)) + ", " + spanOf(bars[0]) + " first, offset " +
                     std::to_string(offset));
        Rig rig;
        rig.on("A 0-1", [side](Bot& b)
               { b.market(B, side); });

        EXPECT_EQ(rig.orders(bars),
                  (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "2: FILLED 1 1@120 taker"}));
        EXPECT_EQ(rig.held(), 0u);
      }
    }
  }
}

TEST(RunnerBarsAcrossSymbols, ABarThatOpenedAfterTheOrderTakesItAtItsOpen)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(nameOf(side));
    Rig rig;
    rig.on("A 0-1", [side](Bot& b)
           { b.market(B, side); });

    EXPECT_EQ(rig.fills({bar(A, 0, 1, flat(50.0)),
                         bar(A, 1, 2, flat(50.0)),
                         bar(B, 3, 4, {120.0, 125.0, 115.0, 122.0})}),
              (Trail{"4: FILLED 1 1@120 taker"}));
  }
}

TEST(RunnerBarsAcrossSymbols, ABarThatWasOpenAlreadyTakesTheOrderAtItsClose)
{
  for (const int64_t offset : kTimebaseOffsets)
  {
    const TimebaseOffset timebase(offset);
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE(std::string(nameOf(side)) + ", offset " + std::to_string(offset));
      Rig rig;
      rig.on("A 2-3", [side](Bot& b)
             { b.market(B, side); });

      EXPECT_EQ(rig.orders({bar(A, 2, 3, flat(50.0)),
                            bar(A, 3, 4, flat(50.0)),
                            bar(B, 0, 5, {110.0, 130.0, 90.0, 104.0}),
                            bar(B, 5, 6, flat(150.0))}),
                (Trail{"5: SUBMITTED 1", "5: ACCEPTED 1", "5: FILLED 1 1@104 taker"}));
    }
  }
}

TEST(RunnerBarsAcrossSymbols, ALimitOrderDoesNotTradeInsideABarOlderThanItself)
{
  struct Case
  {
    Side side;
    double price;
    Prices next;
    const char* fill;
  };
  const Case cases[] = {
      {Side::BUY, 95.0, {104.0, 105.0, 94.0, 99.0}, "6: FILLED 1 1@95 maker"},
      {Side::SELL, 125.0, {104.0, 126.0, 103.0, 120.0}, "6: FILLED 1 1@125 maker"},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(nameOf(c.side));
    Rig rig;
    rig.on("A 2-3", [&c](Bot& b)
           { b.limit(B, c.side, c.price); });

    EXPECT_EQ(rig.orders({bar(A, 2, 3, flat(50.0)),
                          bar(B, 0, 5, {110.0, 130.0, 90.0, 104.0}),
                          bar(B, 5, 6, c.next)}),
              (Trail{"5: SUBMITTED 1", "5: ACCEPTED 1", c.fill}));
  }
}

TEST(RunnerBarsAcrossSymbols, ALimitOrderThatCrossesTheCloseTakesIt)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(nameOf(side));
    Rig rig;
    rig.on("A 2-3", [side](Bot& b)
           { b.limit(B, side, side == Side::BUY ? 112.0 : 101.0); });

    EXPECT_EQ(rig.orders({bar(A, 2, 3, flat(50.0)),
                          bar(B, 0, 5, {110.0, 130.0, 90.0, 104.0})}),
              (Trail{"5: SUBMITTED 1", "5: ACCEPTED 1", "5: FILLED 1 1@104 taker"}));
  }
}

TEST(RunnerBarsAcrossSymbols, AStopIsNotTriggeredByABarOlderThanItself)
{
  struct Case
  {
    const char* name;
    std::function<void(Bot&)> send;
    Prices next;
    const char* fill;
  };
  const Case cases[] = {
      {"stop sell", [](Bot& b)
       { b.stop(B, Side::SELL, 95.0); },
       {104.0, 105.0, 94.0, 99.0},
       "6: FILLED 1 1@94 taker"},
      {"stop buy", [](Bot& b)
       { b.stop(B, Side::BUY, 125.0); },
       {104.0, 126.0, 103.0, 120.0},
       "6: FILLED 1 1@126 taker"},
      {"take profit sell", [](Bot& b)
       { b.takeProfit(B, Side::SELL, 125.0); },
       {104.0, 126.0, 103.0, 120.0},
       "6: FILLED 1 1@125 taker"},
      {"take profit buy", [](Bot& b)
       { b.takeProfit(B, Side::BUY, 95.0); },
       {104.0, 105.0, 94.0, 99.0},
       "6: FILLED 1 1@95 taker"},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Rig rig;
    rig.on("A 2-3", c.send);

    EXPECT_EQ(rig.orders({bar(A, 2, 3, flat(50.0)),
                          bar(B, 0, 5, {110.0, 130.0, 90.0, 104.0}),
                          bar(B, 5, 6, c.next)}),
              (Trail{"5: SUBMITTED 1", "5: ACCEPTED 1", "5: PENDING_TRIGGER 1", "6: TRIGGERED 1",
                     c.fill}));
  }
}

// The high and the low of the bar that was open already do not move the
// trigger either: it starts from the close, 104.
TEST(RunnerBarsAcrossSymbols, ATrailingStopStartsFromTheCloseOfABarOlderThanItself)
{
  struct Case
  {
    Side side;
    Prices sixth;
    Prices seventh;
    Trail trail;
  };
  const Case cases[] = {
      {Side::SELL, {103.0, 106.0, 102.0, 105.0}, {105.0, 105.0, 100.0, 104.0}, {"6: TRAILING_UPDATED 1 @101", "7: TRIGGERED 1", "7: FILLED 1 1@100 taker"}},
      {Side::BUY, {105.0, 106.0, 102.0, 103.0}, {103.0, 108.0, 103.0, 104.0}, {"6: TRAILING_UPDATED 1 @107", "7: TRIGGERED 1", "7: FILLED 1 1@108 taker"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(nameOf(c.side));
    Rig rig;
    rig.on("A 2-3", [&c](Bot& b)
           { b.trailing(B, c.side, 5.0); });

    EXPECT_EQ(rig.orders({bar(A, 2, 3, flat(50.0)),
                          bar(B, 0, 5, {110.0, 130.0, 90.0, 104.0}),
                          bar(B, 5, 6, c.sixth),
                          bar(B, 6, 7, c.seventh)}),
              concat({{"5: SUBMITTED 1", "5: ACCEPTED 1", "5: PENDING_TRIGGER 1"}, c.trail}));
  }
}

// Symbol B's bar of the same minute fell to 90 before the stop was sent.
TEST(RunnerBarsAcrossSymbols, AStopForAnotherSymbolIsNotTriggeredByTheMinuteItWasSentAfter)
{
  for (const auto& bars : eitherOrder({
           {bar(A, 0, 1, flat(50.0)), bar(B, 0, 1, {100.0, 101.0, 90.0, 98.0})},
           {bar(A, 1, 2, flat(50.0)), bar(B, 1, 2, {99.0, 100.0, 96.0, 97.0})},
           {bar(A, 2, 3, flat(50.0)), bar(B, 2, 3, {97.0, 98.0, 94.0, 95.5})},
       }))
  {
    SCOPED_TRACE(spanOf(bars[0]) + " first");
    Rig rig;
    rig.on("A 0-1", [](Bot& b)
           { b.stop(B, Side::SELL, 95.0); });

    EXPECT_EQ(rig.orders(bars), (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "2: PENDING_TRIGGER 1",
                                       "3: TRIGGERED 1", "3: FILLED 1 1@94 taker"}));
  }
}

TEST(RunnerBarsAcrossSymbols, EveryHeldOrderIsJudgedByItsOwnTime)
{
  Rig rig;
  rig.on("A 2-3", [](Bot& b)
         { b.market(B, Side::BUY); });
  rig.on("A 4-5", [](Bot& b)
         { b.market(B, Side::SELL); });

  EXPECT_EQ(rig.fills({bar(A, 2, 3, flat(50.0)),
                       bar(A, 4, 5, flat(50.0)),
                       bar(B, 4, 6, {110.0, 120.0, 105.0, 116.0})}),
            (Trail{"6: FILLED 1 1@110 taker", "6: FILLED 2 1@116 taker"}));
}

// The second brick of A separates the bars of minute 1, so the bar of B is
// walked after the callback. It is still a bar of the past for the order.
TEST(RunnerBarsAcrossSymbols, ABarThatEndedWhenTheOrderWasSentLeavesItWaiting)
{
  Rig rig;
  rig.on("A 0-1", [](Bot& b)
         { b.market(B, Side::BUY); });

  EXPECT_EQ(rig.run({bar(A, 0, 1, flat(50.0)),
                     bar(A, 1, 1, flat(50.0)),
                     bar(B, 0, 1, {110.0, 121.0, 108.0, 119.0}),
                     bar(B, 1, 2, {120.0, 125.0, 115.0, 122.0})}),
            (Trail{"1: bar A 0-1", "1: bar A 1-1", "1: bar B 0-1",
                   "2: SUBMITTED 1", "2: ACCEPTED 1", "2: FILLED 1 1@120 taker", "2: bar B 1-2"}));
}

// ===== A bar that does not say when it opened =====

TEST(RunnerBarsAcrossSymbols, ABarWithoutAnOpeningTimeTakesTheOrderOnceTheClockHasMoved)
{
  struct Case
  {
    const char* name;
    std::function<TimePoint(int64_t)> start;
  };
  const Case cases[] = {
      {"start is zero", [](int64_t)
       { return TimePoint{}; }},
      {"start is the end", [](int64_t end)
       { return minute(end); }},
      {"start is after the end", [](int64_t end)
       { return minute(end + 1); }},
  };
  for (const int64_t offset : kTimebaseOffsets)
  {
    const TimebaseOffset timebase(offset);
    for (const Case& c : cases)
    {
      const auto ending = [&c](SymbolId sym, int64_t end, const Prices& p)
      { return barAt(sym, c.start(end), minute(end), p); };
      for (const auto& bars : eitherOrder({
               {ending(A, 1, flat(50.0)), ending(B, 1, {110.0, 121.0, 108.0, 119.0})},
               {ending(A, 2, flat(50.0)), ending(B, 2, {120.0, 125.0, 115.0, 122.0})},
           }))
      {
        SCOPED_TRACE(std::string(c.name) + ", " + spanOf(bars[0]) + " first, offset " +
                     std::to_string(offset));
        Rig rig;
        rig.on(spanOf(ending(A, 1, {})), [](Bot& b)
               { b.market(B, Side::BUY); });

        EXPECT_EQ(rig.fills(bars), (Trail{"2: FILLED 1 1@120 taker"}));
      }
    }
  }
}

// Bars without a time leave the clock at zero, where it tells nothing.
TEST(RunnerBarsAcrossSymbols, BarsWithoutATimeTakeTheOrderAtTheNextOpenOfItsSymbol)
{
  const Prices first{110.0, 121.0, 108.0, 119.0};
  const Prices second{120.0, 125.0, 115.0, 122.0};
  for (const int64_t offset : kTimebaseOffsets)
  {
    SCOPED_TRACE(offset);
    const TimebaseOffset timebase(offset);
    Rig rig;
    int seen = 0;
    rig.on("A ?-?", [&seen](Bot& b)
           {
             if (++seen == 1)
             {
               b.market(A, Side::BUY);
               b.market(B, Side::BUY);
             } });

    EXPECT_EQ(rig.fills({untimed(A, flat(50.0)), untimed(A, flat(51.0)), untimed(B, first),
                         untimed(B, second)}),
              (Trail{"0: FILLED 1 1@51 taker", "0: FILLED 2 1@110 taker"}));
    seen = 0;
    EXPECT_EQ(rig.fills({untimed(B, first), untimed(A, flat(50.0)), untimed(A, flat(51.0)),
                         untimed(B, second)}),
              (Trail{"0: FILLED 1 1@51 taker", "0: FILLED 2 1@120 taker"}));
  }
}

namespace
{

void feedBar(Simulator& sim, SymbolId sym, const Prices& p,
             std::optional<UnixNanos> openedAt = std::nullopt)
{
  sim.exec.onBar(sym, Price::fromDouble(p.open), Price::fromDouble(p.high),
                 Price::fromDouble(p.low), Price::fromDouble(p.close), openedAt);
}

Order marketFor(OrderId id, SymbolId sym, Side side = Side::BUY)
{
  Order o = market(id, side, 1.0);
  o.symbol = sym;
  return o;
}

}  // namespace

TEST(RunnerBarsAcrossSymbols, ByHandOneSymbolGoesOutAtTheNextOpenWithoutAClock)
{
  for (const int64_t offset : kTimebaseOffsets)
  {
    const TimebaseOffset timebase(offset);
    Simulator sim;
    feedBar(sim, A, {100.0, 110.0, 90.0, 105.0});
    sim.inBarCallback([&]
                      { sim.exec.submitOrder(marketFor(1, A)); });
    feedBar(sim, A, {106.0, 108.0, 104.0, 107.0});
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@106 taker"}));

    sim.inBarCallback([&]
                      { sim.exec.submitOrder(marketFor(2, A, Side::SELL)); });
    feedBar(sim, A, {108.0, 109.0, 107.0, 108.5});
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@108 taker"}));
  }
}

// The order goes out at the open and the rest of the bar is walked after it,
// whether the symbol had a bar before or not.
TEST(RunnerBarsAcrossSymbols, ByHandAClockThatNeverMovedTellsNothing)
{
  for (const int64_t offset : kTimebaseOffsets)
  {
    for (const bool hadABar : {false, true})
    {
      SCOPED_TRACE(std::to_string(offset) + (hadABar ? ", a bar before" : ", the first bar"));
      const TimebaseOffset timebase(offset);
      Simulator sim;
      if (hadABar)
      {
        feedBar(sim, B, {110.0, 121.0, 108.0, 119.0});
      }
      feedBar(sim, A, flat(50.0));
      sim.inBarCallback(
          [&]
          {
            sim.exec.submitOrder(marketFor(1, B));
            Order resting = limit(2, Side::BUY, 1.0, 116.0);
            resting.symbol = B;
            sim.exec.submitOrder(resting);
          });
      feedBar(sim, B, {120.0, 125.0, 115.0, 122.0});
      EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@120 taker",
                                   "SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@116 maker"}));
      EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
    }
  }
}

TEST(RunnerBarsAcrossSymbols, ByHandAnotherSymbolsBarOfTheSameMomentLeavesTheOrderWaiting)
{
  for (const int64_t offset : kTimebaseOffsets)
  {
    const TimebaseOffset timebase(offset);
    Simulator sim;
    sim.at(1000);
    feedBar(sim, B, {110.0, 121.0, 108.0, 119.0});

    sim.at(2000);
    feedBar(sim, A, flat(50.0));
    sim.inBarCallback([&]
                      { sim.exec.submitOrder(marketFor(1, B)); });
    feedBar(sim, B, {120.0, 125.0, 115.0, 122.0});
    EXPECT_EQ(sim.take(), Trail{});
    EXPECT_EQ(sim.exec.heldOrderCount(), 1u);

    sim.at(3000);
    feedBar(sim, B, {123.0, 125.0, 121.0, 124.0});
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@123 taker"}));
    EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
  }
}

TEST(RunnerBarsAcrossSymbols, ByHandTheBarAfterOneOfTheSameTimeTakesTheOrder)
{
  Simulator sim;
  sim.at(2000);
  feedBar(sim, B, {110.0, 121.0, 108.0, 119.0});
  feedBar(sim, A, flat(50.0));
  sim.inBarCallback([&]
                    { sim.exec.submitOrder(marketFor(1, B)); });
  feedBar(sim, B, {120.0, 125.0, 115.0, 122.0});
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@120 taker"}));
}

TEST(RunnerBarsAcrossSymbols, ByHandAMovedClockIsEnoughForTheFirstBarOfASymbol)
{
  Simulator sim;
  sim.at(2000);
  feedBar(sim, A, flat(50.0));
  sim.inBarCallback([&]
                    { sim.exec.submitOrder(marketFor(1, B)); });
  sim.at(2001);
  feedBar(sim, B, {120.0, 125.0, 115.0, 122.0});
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@120 taker"}));
}

TEST(RunnerBarsAcrossSymbols, ByHandAnOpeningNotBeforeTheEndIsNoOpening)
{
  for (const int64_t opening : {2000, 2005})
  {
    SCOPED_TRACE(opening);
    Simulator sim;
    sim.at(2000);
    feedBar(sim, A, flat(50.0));
    sim.inBarCallback([&]
                      { sim.exec.submitOrder(marketFor(1, B)); });
    feedBar(sim, B, {120.0, 125.0, 115.0, 122.0}, UnixNanos::fromRaw(opening));
    EXPECT_EQ(sim.take(), Trail{});
    EXPECT_EQ(sim.exec.heldOrderCount(), 1u);

    sim.at(3000);
    feedBar(sim, B, {123.0, 125.0, 121.0, 124.0});
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@123 taker"}));
  }
}

// The forms that give the close alone, or no open.
TEST(RunnerBarsAcrossSymbols, ByHandTheShortFormsAreBarsToo)
{
  const Price p = Price::fromDouble(100.0);
  const std::function<void(Simulator&)> forms[] = {
      [&](Simulator& sim)
      { sim.exec.onBar(A, p); },
      [&](Simulator& sim)
      { sim.exec.onBar(A, p, p, p); },
  };
  for (const auto& shortBar : forms)
  {
    // A second bar of the same time takes what was sent after the first.
    Simulator sent;
    sent.at(100);
    shortBar(sent);
    sent.inBarCallback([&]
                       { sent.exec.submitOrder(marketFor(1, A)); });
    feedBar(sent, A, flat(101.0));
    EXPECT_EQ(sent.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@101 taker"}));

    // A bar that opened before the end of the short one adds its close.
    Simulator resting;
    resting.at(100);
    shortBar(resting);
    resting.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    resting.take();
    resting.at(200);
    feedBar(resting, A, {100.0, 101.0, 90.0, 100.0}, UnixNanos::fromRaw(50));
    EXPECT_EQ(resting.take(), Trail{});
    EXPECT_EQ(resting.left(1), 1.0);
  }
}

TEST(RunnerBarsAcrossSymbols, ByHandReleaseHeldOrdersTakesAllOfTheSymbol)
{
  Simulator sim;
  sim.at(100);
  feedBar(sim, A, flat(100.0));
  sim.inBarCallback(
      [&]
      {
        sim.exec.submitOrder(marketFor(1, A));
        sim.exec.submitOrder(marketFor(2, B));
      });
  sim.exec.releaseHeldOrders(A);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@100 taker"}));
  EXPECT_EQ(sim.exec.heldOrderCount(), 1u);
}

// ===== A held order that is canceled or replaced =====

// Sent at minute 1 the order would go out at the open of the bar 2-6. The
// replacement of minute 3 is younger than that open.
TEST(RunnerBarsAcrossSymbols, AReplacementOfAHeldOrderCountsFromWhenItWasMade)
{
  const std::vector<BarEvent> bars = {bar(A, 0, 1, flat(50.0)), bar(A, 2, 3, flat(50.0)),
                                      bar(B, 2, 6, {110.0, 130.0, 90.0, 116.0})};
  Rig rig;
  OrderId id{};
  rig.on("A 0-1", [&id](Bot& b)
         { id = b.limit(B, Side::BUY, 200.0); });
  EXPECT_EQ(rig.orders(bars),
            (Trail{"6: SUBMITTED 1", "6: ACCEPTED 1", "6: FILLED 1 1@110 taker"}));

  rig.on("A 2-3", [&id](Bot& b)
         { b.modify(id, 201.0, 2.0); });
  EXPECT_EQ(rig.orders(bars), (Trail{"3: REPLACED 1->1", "6: SUBMITTED 1", "6: ACCEPTED 1",
                                     "6: FILLED 1 2@116 taker"}));
}

TEST(RunnerBarsAcrossSymbols, ByHandAReplacementOfAHeldOrderCountsFromWhenItWasMade)
{
  Simulator sim;
  sim.at(1000);
  feedBar(sim, A, flat(50.0));
  sim.inBarCallback([&]
                    { sim.exec.submitOrder(marketFor(1, B)); });

  sim.at(2000);
  sim.inBarCallback([&]
                    { sim.exec.replaceOrder(1, marketFor(7, B)); });
  EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->7"}));
  feedBar(sim, B, {110.0, 121.0, 108.0, 119.0});
  EXPECT_EQ(sim.take(), Trail{});

  sim.at(3000);
  feedBar(sim, B, {120.0, 125.0, 115.0, 122.0});
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 7", "ACCEPTED 7", "FILLED 7 1@120 taker"}));
}

// The first of two held orders goes out, and the strategy answers its SUBMITTED
// by replacing the second: that one goes out at the same price.
TEST(RunnerBarsAcrossSymbols, AReplacementFromAnEventOfTheSameBarGoesOutWithIt)
{
  Rig rig;
  OrderId second{};
  rig.on("A 0-1", [&second](Bot& b)
         {
           b.market(B, Side::BUY);
           second = b.limit(B, Side::BUY, 200.0); });
  rig.onOrder("SUBMITTED 1", [&second](Bot& b)
              { b.modify(second, 201.0, 3.0); });

  // At the open of a bar that opened after the orders were sent.
  EXPECT_EQ(rig.orders({bar(A, 0, 1, flat(50.0)), bar(B, 1, 2, {120.0, 125.0, 115.0, 122.0}),
                        bar(B, 2, 3, flat(130.0))}),
            (Trail{"2: SUBMITTED 1", "2: REPLACED 2->2", "2: ACCEPTED 1", "2: FILLED 1 1@120 taker",
                   "2: SUBMITTED 2", "2: ACCEPTED 2", "2: FILLED 2 3@120 taker"}));
  // At the close of a bar that was open already.
  EXPECT_EQ(rig.orders({bar(A, 0, 1, flat(50.0)), bar(B, 0, 5, {110.0, 130.0, 90.0, 116.0}),
                        bar(B, 5, 6, flat(130.0))}),
            (Trail{"5: SUBMITTED 1", "5: REPLACED 2->2", "5: ACCEPTED 1", "5: FILLED 1 1@116 taker",
                   "5: SUBMITTED 2", "5: ACCEPTED 2", "5: FILLED 2 3@116 taker"}));
}

// Order 1 rests at 95 and fills on the way of the bar 2-6; order 2 of minute 3
// waits for the close of that bar, and so does what replaces it on the fill.
TEST(RunnerBarsAcrossSymbols, AReplacementOnAFillInsideTheBarGoesOutAtItsClose)
{
  Rig rig;
  OrderId second{};
  rig.on("A 0-1", [](Bot& b)
         { b.limit(B, Side::BUY, 95.0); });
  rig.on("A 2-3", [&second](Bot& b)
         { second = b.limit(B, Side::BUY, 200.0); });
  rig.onOrder("FILLED 1 1@95 maker", [&second](Bot& b)
              { b.modify(second, 201.0, 3.0); });

  EXPECT_EQ(rig.orders({bar(A, 0, 1, flat(50.0)), bar(B, 1, 2, flat(120.0)),
                        bar(A, 2, 3, flat(50.0)), bar(B, 2, 6, {110.0, 130.0, 90.0, 116.0}),
                        bar(B, 6, 7, flat(130.0))}),
            (Trail{"2: SUBMITTED 1", "2: ACCEPTED 1", "6: FILLED 1 1@95 maker", "6: REPLACED 2->2",
                   "6: SUBMITTED 2", "6: ACCEPTED 2", "6: FILLED 2 3@116 taker"}));
}

// The event is of a bar of A that ends at minute 2, so the replacement is as
// young as the end of B's bar of that minute.
TEST(RunnerBarsAcrossSymbols, AReplacementFromAnEventOfAnotherSymbolsBarCountsFromWhenItWasMade)
{
  const std::vector<BarEvent> bars = {bar(A, 0, 1, flat(50.0)), bar(A, 1, 2, flat(51.0)),
                                      bar(B, 1, 2, {110.0, 121.0, 108.0, 119.0}),
                                      bar(A, 2, 3, flat(52.0)),
                                      bar(B, 2, 3, {120.0, 125.0, 115.0, 122.0})};
  Rig rig;
  OrderId second{};
  rig.on("A 0-1", [&second](Bot& b)
         {
           b.market(A, Side::BUY);
           second = b.limit(B, Side::BUY, 200.0); });
  EXPECT_EQ(rig.fills(bars), (Trail{"2: FILLED 1 1@51 taker", "2: FILLED 2 1@110 taker"}));

  rig.onOrder("FILLED 1 1@51 taker", [&second](Bot& b)
              { b.modify(second, 201.0, 3.0); });
  EXPECT_EQ(rig.fills(bars), (Trail{"2: FILLED 1 1@51 taker", "3: FILLED 2 3@120 taker"}));
}

// By hand a bar has no opening time; the clock moved after the first order was
// sent and not after the replacement.
TEST(RunnerBarsAcrossSymbols, ByHandAReplacementFromAnEventOfTheSameBarGoesOutWithIt)
{
  for (const bool timed : {true, false})
  {
    SCOPED_TRACE(timed ? "the clock moves" : "the clock stands at zero");
    Simulator sim;
    if (timed)
    {
      sim.at(1000);
    }
    feedBar(sim, A, flat(50.0));
    sim.inBarCallback(
        [&]
        {
          sim.exec.submitOrder(marketFor(1, B));
          sim.exec.submitOrder(marketFor(2, B));
        });
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::SUBMITTED && ev.order.id == 1)
      {
        sim.exec.replaceOrder(2, marketFor(7, B, Side::SELL));
      }
    };
    if (timed)
    {
      sim.at(2000);
    }
    feedBar(sim, B, {120.0, 125.0, 115.0, 122.0});
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "REPLACED 2->7", "ACCEPTED 1",
                                 "FILLED 1 1@120 taker", "SUBMITTED 7", "ACCEPTED 7",
                                 "FILLED 7 1@120 taker"}));
    EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
  }
}

TEST(RunnerBarsAcrossSymbols, ACancelTakesAHeldOrderOut)
{
  Rig rig;
  OrderId id{};
  rig.on("A 0-1", [&id](Bot& b)
         {
           id = b.market(B, Side::BUY);
           b.market(B, Side::BUY, 3.0); });
  rig.on("A 2-3", [&id](Bot& b)
         { b.cancel(id); });

  EXPECT_EQ(rig.orders({bar(A, 0, 1, flat(50.0)), bar(A, 2, 3, flat(50.0)),
                        bar(B, 2, 6, {110.0, 130.0, 90.0, 116.0})}),
            (Trail{"3: CANCELED 1", "6: SUBMITTED 2", "6: ACCEPTED 2", "6: FILLED 2 3@110 taker"}));
  EXPECT_EQ(rig.held(), 0u);
}

// ===== Bars of one symbol that overlap =====

namespace
{

// Minute bars that stay between 96 and 104.
std::vector<BarEvent> quietMinutes(int64_t count)
{
  std::vector<BarEvent> bars;
  for (int64_t m = 0; m < count; ++m)
  {
    bars.push_back(bar(A, m, m + 1, {100.0, 104.0, 96.0, 100.0}));
  }
  return bars;
}

void restBothSides(Bot& b)
{
  b.limit(A, Side::BUY, 95.0);
  b.limit(A, Side::SELL, 108.0);
}

const Prices kWideFive{100.0, 110.0, 90.0, 102.0};

}  // namespace

TEST(RunnerBarsAcrossSymbols, ALongBarDoesNotFillOrdersYoungerThanItsExtremes)
{
  const std::vector<BarEvent> lastTwo[] = {
      {bar(A, 4, 5, {100.0, 103.0, 96.0, 102.0}), bar(A, 0, 5, kWideFive)},
      {bar(A, 0, 5, kWideFive), bar(A, 4, 5, {100.0, 103.0, 96.0, 102.0})},
  };
  for (const auto& pair : lastTwo)
  {
    SCOPED_TRACE(spanOf(pair[0]) + " first");
    Rig rig;
    rig.on("A 2-3", restBothSides);

    EXPECT_EQ(rig.fills(joined(joined(quietMinutes(4), pair),
                               {bar(A, 5, 6, {102.0, 109.0, 94.0, 100.0})})),
              (Trail{"6: FILLED 1 1@95 maker", "6: FILLED 2 1@108 maker"}));
  }
}

TEST(RunnerBarsAcrossSymbols, TheShorterOfTwoBarsThatEndTogetherIsWalkedInFull)
{
  const BarEvent longBar = bar(A, 0, 5, kWideFive);
  const BarEvent shortBar = bar(A, 4, 5, {100.0, 103.0, 94.0, 102.0});
  const auto lastMinute = [&](const std::vector<BarEvent>& pair)
  {
    Rig rig;
    rig.on("A 2-3", restBothSides);
    Trail log = rig.run(joined(quietMinutes(4), pair));
    std::erase_if(log, [](const std::string& line)
                  { return !line.starts_with("5: "); });
    return log;
  };

  EXPECT_EQ(lastMinute({shortBar, longBar}),
            (Trail{"5: FILLED 1 1@95 maker", "5: bar A 4-5", "5: bar A 0-5"}));
  EXPECT_EQ(lastMinute({longBar, shortBar}),
            (Trail{"5: bar A 0-5", "5: FILLED 1 1@95 maker", "5: bar A 4-5"}));
}

// There is no bar 4-5: the long bar is the only one to tell the price at
// minute 5.
TEST(RunnerBarsAcrossSymbols, AnOverlappingBarAddsItsClose)
{
  Rig rig;
  rig.on("A 2-3", restBothSides);
  EXPECT_EQ(rig.fills(joined(quietMinutes(4), {bar(A, 0, 5, {100.0, 110.0, 90.0, 94.5})})),
            (Trail{"5: FILLED 1 1@95 maker"}));

  Rig sent;
  sent.on("A 3-4", [](Bot& b)
          { b.market(A, Side::BUY); });
  EXPECT_EQ(sent.fills(joined(quietMinutes(4), {bar(A, 0, 5, {99.0, 110.0, 90.0, 94.5})})),
            (Trail{"5: FILLED 1 1@94.5 taker"}));
}

TEST(RunnerBarsAcrossSymbols, AnOverlappingBarDoesNotMoveATrailingStop)
{
  Rig rig;
  rig.on("A 2-3", [](Bot& b)
         { b.trailing(A, Side::SELL, 9.0); });

  // Bars 3-4 and 5-6 go up to 104 and 107: the trigger to 95 and 98.
  EXPECT_EQ(rig.orders(joined(quietMinutes(4),
                              {bar(A, 0, 5, {100.0, 110.0, 90.0, 102.0}),
                               bar(A, 5, 6, {102.0, 107.0, 101.0, 103.0}),
                               bar(A, 6, 7, {103.0, 103.0, 97.0, 99.0})})),
            (Trail{"4: SUBMITTED 1", "4: ACCEPTED 1", "4: PENDING_TRIGGER 1",
                   "4: TRAILING_UPDATED 1 @95", "6: TRAILING_UPDATED 1 @98", "7: TRIGGERED 1",
                   "7: FILLED 1 1@97 taker"}));
}

TEST(RunnerBarsAcrossSymbols, ALongBarWithoutAnOpeningTimeIsWalkedInFull)
{
  Rig rig;
  rig.on("A 2-3", restBothSides);
  EXPECT_EQ(rig.fills(joined(quietMinutes(4), {unopened(A, 5, kWideFive)})),
            (Trail{"5: FILLED 1 1@95 maker", "5: FILLED 2 1@108 maker"}));
}

TEST(RunnerBarsAcrossSymbols, BarsOfAnotherSymbolDoNotCutALongBarShort)
{
  Rig rig;
  rig.bot.onStart = [](Bot& b)
  {
    b.limit(B, Side::BUY, 95.0);
    b.limit(B, Side::SELL, 108.0);
  };
  EXPECT_EQ(rig.fills(joined(quietMinutes(4), {bar(B, 0, 5, kWideFive)})),
            (Trail{"5: FILLED 1 1@95 maker", "5: FILLED 2 1@108 maker"}));
}

// The other bar that ends at minute 5 is of the past for an order sent there.
TEST(RunnerBarsAcrossSymbols, AnOrderSentAfterOneOfTwoBarsThatEndTogetherWaitsForTheNext)
{
  const BarEvent longBar = bar(A, 0, 5, kWideFive);
  const BarEvent shortBar = bar(A, 4, 5, {101.0, 103.0, 96.0, 102.0});
  const std::pair<BarEvent, BarEvent> orders[] = {{shortBar, longBar}, {longBar, shortBar}};
  for (const auto& [first, second] : orders)
  {
    SCOPED_TRACE(spanOf(first) + " first");
    Rig rig;
    rig.on(spanOf(first), [](Bot& b)
           { b.market(A, Side::BUY); });

    EXPECT_EQ(rig.fills(joined(quietMinutes(4),
                               {first, second, bar(A, 5, 6, {107.0, 109.0, 94.0, 100.0})})),
              (Trail{"6: FILLED 1 1@107 taker"}));
  }
}

TEST(RunnerBarsAcrossSymbols, AnOrderSentBeforeTwoBarsThatEndTogetherGoesOutInTheFirst)
{
  const BarEvent longBar = bar(A, 0, 5, kWideFive);
  const BarEvent shortBar = bar(A, 4, 5, {101.0, 103.0, 96.0, 102.5});
  const auto fills = [](const BarEvent& first, const BarEvent& second)
  {
    Rig rig;
    rig.on("A 3-4", [](Bot& b)
           { b.market(A, Side::BUY); });
    return rig.fills(joined(quietMinutes(4), {first, second}));
  };
  EXPECT_EQ(fills(shortBar, longBar), (Trail{"5: FILLED 1 1@101 taker"}));
  EXPECT_EQ(fills(longBar, shortBar), (Trail{"5: FILLED 1 1@102 taker"}));
}

// ===== The end of a run and the run after it =====

TEST(RunnerBarsAcrossSymbols, AnOrderSentOnTheLastBarIsStillHeld)
{
  for (const auto& bars : eitherOrder({
           {bar(A, 0, 1, flat(50.0)), bar(B, 0, 1, {110.0, 121.0, 108.0, 119.0})},
       }))
  {
    SCOPED_TRACE(spanOf(bars[0]) + " first");
    Rig rig;
    rig.on("A 0-1", [](Bot& b)
           {
             b.market(A, Side::BUY);
             b.market(B, Side::BUY); });

    EXPECT_EQ(rig.orders(bars), Trail{});
    EXPECT_EQ(rig.held(), 2u);
    EXPECT_TRUE(rig.runner.executor().fills().empty());
  }
}

TEST(RunnerBarsAcrossSymbols, ASecondRunOfTheSameRunnerIsTheSame)
{
  Rig rig;
  rig.bot.onStart = [](Bot& b)
  { b.limit(A, Side::BUY, 95.0); };
  rig.on("A 0-1", [](Bot& b)
         { b.market(B, Side::BUY); });
  rig.on("A 2-3", [](Bot& b)
         { b.stop(B, Side::SELL, 95.0); });

  const std::vector<BarEvent> bars = {
      bar(A, 0, 1, {100.0, 101.0, 94.0, 98.0}),
      bar(B, 0, 1, {110.0, 121.0, 108.0, 119.0}),
      bar(A, 1, 2, flat(98.0)),
      bar(B, 1, 2, {120.0, 125.0, 115.0, 122.0}),
      bar(A, 2, 3, flat(98.0)),
      bar(B, 0, 5, {110.0, 125.0, 90.0, 104.0}),
      bar(B, 5, 6, {104.0, 105.0, 94.0, 99.0}),
  };
  const Trail expected{
      "0: SUBMITTED 1",
      "0: ACCEPTED 1",
      "1: FILLED 1 1@95 maker",
      "1: bar A 0-1",
      "1: bar B 0-1",
      "2: SUBMITTED 2",
      "2: ACCEPTED 2",
      "2: FILLED 2 1@120 taker",
      "2: bar A 1-2",
      "2: bar B 1-2",
      "3: bar A 2-3",
      "5: SUBMITTED 3",
      "5: ACCEPTED 3",
      "5: PENDING_TRIGGER 3",
      "5: bar B 0-5",
      "6: TRIGGERED 3",
      "6: FILLED 3 1@94 taker",
      "6: bar B 5-6",
  };
  EXPECT_EQ(rig.run(bars), expected);
  EXPECT_EQ(rig.run(bars), expected);
}

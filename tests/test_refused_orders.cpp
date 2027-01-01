/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What a strategy hears of an order that a pre-trade gate refused or that the
// executor has no call for: an order event, after the callback it sent the
// order from has returned. The same on the synchronous runner, the live engine
// and each way the backtest runner hands a strategy its events.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/engine_config.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/killswitch/abstract_killswitch.h"
#include "lrvx/live/live_engine.h"
#include "lrvx/live/runner.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/validation/abstract_order_validator.h"

#include "support/live_host_parts.h"
#include "support/partial_executor.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace lrvx;
using namespace lrvx::test_support;

constexpr SymbolId kSymbol = 1;
constexpr int64_t kFirstNs = 1'700'000'000'000'000'000;
constexpr int64_t kSecondNs = 1'000'000'000;

Quantity quantity(double value) { return Quantity::fromDouble(value); }
Price price(double value) { return Price::fromDouble(value); }

Signal limitBuy(uint64_t n, double qty = 3.0)
{
  return Signal::limitBuy(kSymbol, price(90.0), quantity(qty), orderIdOf(1, n));
}

std::string nameOf(OrderEventStatus status)
{
  switch (status)
  {
    case OrderEventStatus::REJECTED:
      return "rejected";
    case OrderEventStatus::REPLACE_REJECTED:
      return "replace rejected";
    case OrderEventStatus::ACCEPTED:
      return "accepted";
    case OrderEventStatus::FILLED:
      return "filled";
    default:
      return "another event";
  }
}

std::string lineOf(const OrderEvent& event)
{
  return nameOf(event.status) + " " + std::to_string(event.order.id & 0xffffffff) + " " +
         event.rejectReason;
}

// Says no to what `refuses` names.
struct Gates
{
  std::function<bool(OrderId)> refuses = [](OrderId)
  { return true; };
};

class RefusingRisk : public IRiskManager
{
 public:
  explicit RefusingRisk(const Gates& gates) : _gates(gates) {}
  bool allow(const Order& order) const override { return !_gates.refuses(order.id); }

 private:
  const Gates& _gates;
};

class WordyValidator : public IOrderValidator
{
 public:
  bool validate(const Order&, std::string& reason) const override
  {
    reason = "price off the grid";
    return false;
  }
};

class PulledKillSwitch : public IKillSwitch
{
 public:
  void check(const Order&) override {}
  void trigger(const std::string&) override {}
  bool isTriggered() const override { return true; }
  std::string reason() const override { return "drawdown"; }
};

enum class Kind
{
  Runner,
  LiveEngine,
  BacktestTicks,
  BacktestBars,
  BacktestBarsOnTicks,
  BacktestStepped,
};

std::string nameOf(Kind kind)
{
  const char* names[] = {"Runner", "LiveEngine", "BacktestTicks", "BacktestBars",
                         "BacktestBarsOnTicks", "BacktestStepped"};
  return names[static_cast<size_t>(kind)];
}

std::filesystem::path writeTape(const std::string& name, int trades)
{
  const auto dir = std::filesystem::temp_directory_path() / ("lrvx_test_refused_orders_" + name);
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  replay::WriterConfig config;
  config.output_dir = dir;
  config.create_index = false;
  replay::BinaryLogWriter writer(config);
  for (int i = 0; i < trades; ++i)
  {
    replay::TradeRecord record{};
    record.exchange_ts_ns = kFirstNs + i * kSecondNs;
    record.recv_ts_ns = record.exchange_ts_ns;
    record.price_raw = price(100.0).raw();
    record.qty_raw = quantity(1.0).raw();
    record.symbol_id = kSymbol;
    record.side = 1;
    record.trade_id = static_cast<uint64_t>(i) + 1;
    writer.writeTrade(record);
  }
  writer.close();
  return dir;
}

// Runs `strategy` against a risk manager over `events` trades or bars.
// `onEvent` gets the number of each, from 0.
class Stage
{
 public:
  explicit Stage(Kind kind) : _kind(kind) {}

  Journal journal;
  Gates gates;
  HookedStrategy strategy{1};
  std::function<void(int)> onEvent;
  std::shared_ptr<PartialExecutor> executor;
  IOrderExecutionListener* listener{nullptr};
  std::function<void(const OrderEvent&)> alsoOnOrder;

  void play(int events)
  {
    strategy.whenTrade = [this](const TradeEvent&)
    { next(); };
    strategy.whenBar = [this](const BarEvent&)
    { next(); };
    strategy.whenOrder = [this](const OrderEvent& event)
    {
      journal.add(lineOf(event));
      if (alsoOnOrder)
      {
        alsoOnOrder(event);
      }
    };
    switch (_kind)
    {
      case Kind::Runner:
        playLive<Runner>(events, [](Runner& host)
                         { host.onTrade(tradeAt(kSymbol, 100.0)); });
        break;
      case Kind::LiveEngine:
        playLive<LiveEngine>(events,
                             [](LiveEngine& host)
                             {
                               host.publishTrade(tradeAt(kSymbol, 100.0));
                               host.drain();
                             });
        break;
      default:
        playBacktest(events);
    }
  }

 private:
  void next() { onEvent(_events++); }

  template <typename Host, typename Feed>
  void playLive(int events, const Feed& feed)
  {
    Host host;
    host.addStrategy(strategy);
    host.signals().setRiskManager([this](const Signal& signal)
                                  { return !gates.refuses(signal.orderId); });
    if (executor)
    {
      host.signals().setExecutor(executor);
    }
    host.start();
    for (int i = 0; i < events; ++i)
    {
      feed(host);
    }
    host.stop();
  }

  void playBacktest(int events)
  {
    BacktestRunner runner;
    RefusingRisk risk(gates);
    runner.setRiskManager(&risk);
    runner.setStrategy(&strategy);
    if (executor)
    {
      runner.setExecutor(executor.get());
    }
    if (listener != nullptr)
    {
      runner.addExecutionListener(listener);
    }
    if (_kind == Kind::BacktestBars)
    {
      std::vector<BarEvent> bars(static_cast<size_t>(events));
      for (size_t i = 0; i < bars.size(); ++i)
      {
        const int64_t start = kFirstNs + static_cast<int64_t>(i) * kSecondNs;
        bars[i].symbol = kSymbol;
        bars[i].barType = BarType::Time;
        bars[i].barTypeParam = static_cast<uint64_t>(kSecondNs);
        bars[i].bar.open = bars[i].bar.high = bars[i].bar.low = bars[i].bar.close = price(100.0);
        bars[i].bar.volume = Volume::fromDouble(1.0);
        bars[i].bar.startTime = TimePoint{std::chrono::nanoseconds{start}};
        bars[i].bar.endTime = TimePoint{std::chrono::nanoseconds{start + kSecondNs}};
      }
      runner.runBars(bars);
      return;
    }
    // The bar that is still open at the end of a tape is not delivered.
    const bool isOnBars = _kind == Kind::BacktestBarsOnTicks;
    const auto tape = writeTape(nameOf(_kind), events + (isOnBars ? 1 : 0));
    if (isOnBars)
    {
      runner.runTapeBarsOnTicks(tape, std::chrono::seconds(1));
    }
    else if (_kind == Kind::BacktestStepped)
    {
      // Begins paused and is sent on from its own callback.
      runner.setPauseCallback([&runner](const BacktestState&)
                              { runner.resume(); });
      runner.start(*replay::createMultiSegmentReader(tape));
    }
    else
    {
      runner.runTape(tape);
    }
    std::filesystem::remove_all(tape);
  }

  Kind _kind;
  int _events{0};
};

class RefusedOrder : public testing::TestWithParam<Kind>
{
};

INSTANTIATE_TEST_SUITE_P(Hosts, RefusedOrder,
                         testing::Values(Kind::Runner, Kind::LiveEngine, Kind::BacktestTicks,
                                         Kind::BacktestBars, Kind::BacktestBarsOnTicks,
                                         Kind::BacktestStepped),
                         [](const auto& info)
                         { return nameOf(info.param); });

}  // namespace

TEST_P(RefusedOrder, IsToldOnceTheCallbackItWasSentFromHasReturned)
{
  Stage stage(GetParam());
  stage.onEvent = [&](int n)
  {
    stage.journal.add("event " + std::to_string(n));
    if (n == 0)
    {
      stage.strategy.emit(limitBuy(1));
      stage.strategy.emit(limitBuy(2));
      stage.journal.add("sent");
    }
  };
  stage.play(2);

  EXPECT_EQ(stage.journal.lines(), (Lines{"event 0", "sent", "rejected 1 risk_manager",
                                          "rejected 2 risk_manager", "event 1"}));
}

TEST_P(RefusedOrder, IsToldWithAllItsTerms)
{
  const OrderId id = orderIdOf(1, 1);
  Signal stop = Signal::stopLimit(kSymbol, Side::SELL, price(80.0), price(79.0), quantity(2.0), id);
  stop.withTimeInForce(TimeInForce::IOC);
  Stage stage(GetParam());
  stage.onEvent = [&](int n)
  {
    if (n == 0)
    {
      stage.strategy.emit(stop);
    }
  };
  std::vector<OrderEvent> heard;
  stage.alsoOnOrder = [&](const OrderEvent& event)
  {
    heard.push_back(event);
    EXPECT_EQ(stage.strategy.position(kSymbol), quantity(0.0));
  };
  stage.play(2);

  ASSERT_EQ(heard.size(), 1u);
  EXPECT_EQ(heard[0].status, OrderEventStatus::REJECTED);
  EXPECT_EQ(heard[0].rejectReason, "risk_manager");
  EXPECT_EQ(heard[0].fillQty, quantity(0.0));
  const Order& order = heard[0].order;
  EXPECT_EQ(order.id, id);
  EXPECT_EQ(order.symbol, kSymbol);
  EXPECT_EQ(order.side, Side::SELL);
  EXPECT_EQ(order.type, OrderType::STOP_LIMIT);
  EXPECT_EQ(order.price, price(79.0));
  EXPECT_EQ(order.triggerPrice, price(80.0));
  EXPECT_EQ(order.quantity, quantity(2.0));
  EXPECT_EQ(order.timeInForce, TimeInForce::IOC);
}

TEST_P(RefusedOrder, SentAgainFromItsEventIsToldWithTheNextEvent)
{
  Stage stage(GetParam());
  uint64_t sent = 0;
  stage.onEvent = [&](int n)
  {
    stage.journal.add("event " + std::to_string(n));
    if (n == 0)
    {
      stage.strategy.emit(limitBuy(++sent));
    }
  };
  stage.alsoOnOrder = [&](const OrderEvent&)
  {
    stage.strategy.emit(limitBuy(++sent));
    stage.journal.add("sent");
  };
  stage.play(3);

  const Lines lines = stage.journal.lines();
  Lines told;
  for (const std::string& line : lines)
  {
    if (line.starts_with("rejected"))
    {
      told.push_back(line);
    }
  }
  // One for each event, the trades under the bars included, and one as the run
  // ends.
  Lines expected;
  const int count = GetParam() == Kind::BacktestBarsOnTicks ? 7 : 4;
  for (int n = 1; n <= count; ++n)
  {
    expected.push_back("rejected " + std::to_string(n) + " risk_manager");
  }
  EXPECT_EQ(told, expected);
  // The engine has the next trade handled at the same time.
  for (size_t i = 0; i < lines.size() && GetParam() != Kind::LiveEngine; ++i)
  {
    if (lines[i].starts_with("rejected"))
    {
      ASSERT_LT(i + 1, lines.size());
      EXPECT_EQ(lines[i + 1], "sent");
    }
  }
}

TEST_P(RefusedOrder, SentAsTheStrategyStartsAndStopsIsToldAfterwards)
{
  Stage stage(GetParam());
  stage.strategy.whenStarted = [&]
  {
    stage.strategy.emit(limitBuy(1));
    stage.journal.add("started");
  };
  stage.strategy.whenStopped = [&]
  {
    stage.strategy.emit(limitBuy(2));
    stage.journal.add("stopped");
  };
  // A LiveEngine may hand over the event before the refusal: the two come on
  // threads of their own.
  const bool inTurn = GetParam() != Kind::LiveEngine;
  stage.onEvent = [&](int)
  {
    if (inTurn)
    {
      stage.journal.add("event");
    }
  };
  stage.play(1);

  EXPECT_EQ(stage.journal.lines(), inTurn ? (Lines{"started", "rejected 1 risk_manager", "event", "stopped", "rejected 2 risk_manager"})
                                          : (Lines{"started", "rejected 1 risk_manager", "stopped", "rejected 2 risk_manager"}));
}

TEST_P(RefusedOrder, AsAChangeLeavesTheOrderAsItWas)
{
  Stage stage(GetParam());
  stage.executor = std::make_shared<PartialExecutor>(
      std::initializer_list<ExecutorCall>{ExecutorCall::Cancel, ExecutorCall::Replace});
  bool isRefusing = false;
  stage.gates.refuses = [&](OrderId)
  { return isRefusing; };
  const OrderId id = orderIdOf(1, 1);
  stage.onEvent = [&](int n)
  {
    if (n == 0)
    {
      stage.strategy.emit(limitBuy(1, 3.0));
      isRefusing = true;
      stage.strategy.emit(Signal::modify(id, price(91.0), quantity(5.0)));
      stage.journal.add("sent");
    }
    else if (n == 1)
    {
      // No larger than what still stands: nobody is asked.
      stage.strategy.emit(Signal::modify(id, price(90.0), quantity(3.0)));
    }
  };
  std::vector<OrderEvent> heard;
  stage.alsoOnOrder = [&](const OrderEvent& event)
  { heard.push_back(event); };
  stage.play(2);

  EXPECT_EQ(stage.journal.lines(), (Lines{"sent", "replace rejected 1 risk_manager"}));
  ASSERT_EQ(heard.size(), 1u);
  EXPECT_EQ(heard[0].order.symbol, kSymbol);
  EXPECT_EQ(heard[0].order.price, price(90.0));
  EXPECT_EQ(heard[0].order.quantity, quantity(3.0));
  EXPECT_EQ(heard[0].newOrder.id, id);
  EXPECT_EQ(heard[0].newOrder.price, price(91.0));
  EXPECT_EQ(heard[0].newOrder.quantity, quantity(5.0));
  EXPECT_EQ(stage.executor->asked,
            (Lines{"submit " + std::to_string(id), "replace " + std::to_string(id)}));
}

TEST_P(RefusedOrder, AsAPairIsToldOfTheFirstLeg)
{
  Stage stage(GetParam());
  stage.onEvent = [&](int n)
  {
    if (n == 0)
    {
      stage.strategy.emit(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), quantity(2.0),
                                      orderIdOf(1, 1)));
    }
  };
  std::vector<OrderEvent> heard;
  stage.alsoOnOrder = [&](const OrderEvent& event)
  { heard.push_back(event); };
  stage.play(2);

  EXPECT_EQ(stage.journal.lines(), (Lines{"rejected 1 risk_manager"}));
  ASSERT_EQ(heard.size(), 1u);
  EXPECT_EQ(heard[0].order.type, OrderType::LIMIT);
  EXPECT_EQ(heard[0].order.price, price(110.0));
  EXPECT_EQ(heard[0].order.triggerPrice, price(0.0));
  EXPECT_EQ(heard[0].order.quantity, quantity(2.0));
}

TEST_P(RefusedOrder, ByAnExecutorThatLeavesTheCallOutIsToldTheSame)
{
  Stage stage(GetParam());
  stage.gates.refuses = [](OrderId)
  { return false; };
  stage.executor = std::make_shared<PartialExecutor>(std::initializer_list<ExecutorCall>{});
  const OrderId id = orderIdOf(1, 1);
  stage.onEvent = [&](int n)
  {
    if (n == 0)
    {
      stage.strategy.emit(limitBuy(1));
      stage.strategy.emit(Signal::modify(id, price(91.0), quantity(5.0)));
      stage.strategy.emit(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), quantity(2.0),
                                      orderIdOf(1, 2)));
      stage.journal.add("sent");
    }
  };
  stage.play(2);

  EXPECT_EQ(stage.journal.lines(),
            (Lines{"sent", "replace rejected 1 unsupported_by_executor",
                   "rejected 2 unsupported_by_executor"}));
  EXPECT_EQ(stage.executor->asked, (Lines{"submit " + std::to_string(id)}));
}

// A cancel, a pool deposit and the change of an order nobody knows name no order
// that an event could be about.
TEST_P(RefusedOrder, NothingIsToldOfWhatIsNoOrder)
{
  Stage stage(GetParam());
  stage.executor = std::make_shared<PartialExecutor>(std::initializer_list<ExecutorCall>{});
  const bool isLive = GetParam() == Kind::Runner || GetParam() == Kind::LiveEngine;
  stage.onEvent = [&](int n)
  {
    if (n == 0)
    {
      stage.strategy.emit(Signal::cancel(orderIdOf(1, 1)));
      stage.strategy.emit(Signal::cancelAll(kSymbol));
      stage.strategy.emit(Signal::modify(orderIdOf(1, 1), price(91.0), quantity(5.0)));
      if (isLive)
      {
        stage.strategy.emit(Signal::provideLiquidity(kSymbol, price(90.0), price(110.0),
                                                     quantity(1.0), orderIdOf(1, 2)));
        stage.strategy.emit(
            Signal::withdrawLiquidity(kSymbol, quantity(1.0), orderIdOf(1, 3)));
      }
    }
  };
  stage.play(2);

  EXPECT_EQ(stage.journal.lines(), Lines{});
}

namespace
{

// ── The live hosts ──

struct TokenCase
{
  std::string token;
  std::function<void(SignalPath&, SignalPath::Gate)> attach;
};

}  // namespace

TEST(RefusedOnARunner, ItsReasonIsTheTokenOfTheGate)
{
  const std::vector<TokenCase> cases = {
      {"kill_switch", [](SignalPath& path, SignalPath::Gate gate)
       { path.setKillSwitch(std::move(gate)); }},
      {"order_validator", [](SignalPath& path, SignalPath::Gate gate)
       { path.setOrderValidator(std::move(gate)); }},
      {"risk_manager", [](SignalPath& path, SignalPath::Gate gate)
       { path.setRiskManager(std::move(gate)); }},
  };
  for (const TokenCase& one : cases)
  {
    SCOPED_TRACE(one.token);
    Journal journal;
    HookedStrategy strategy(1);
    strategy.whenTrade = [&](const TradeEvent&)
    { strategy.emit(limitBuy(1)); };
    strategy.whenOrder = [&](const OrderEvent& event)
    { journal.add(lineOf(event)); };
    Runner runner;
    runner.addStrategy(strategy);
    one.attach(runner.signals(), [](const Signal&)
               { return false; });
    runner.onTrade(tradeAt(kSymbol, 100.0));
    EXPECT_EQ(journal.lines(), (Lines{"rejected 1 " + one.token}));
  }
}

TEST(RefusedOnARunner, TheOrderInTheEventOfAChangeKnowsWhatWasFilled)
{
  bool isRefusing = false;
  HookedStrategy strategy(1);
  Runner runner;
  runner.addStrategy(strategy);
  runner.signals().setRiskManager([&](const Signal&)
                                  { return !isRefusing; });
  std::vector<OrderEvent> heard;
  strategy.emit(limitBuy(1, 3.0));
  runner.onOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 90.0));
  isRefusing = true;
  strategy.whenOrder = [&](const OrderEvent& event)
  { heard.push_back(event); };
  strategy.whenTrade = [&](const TradeEvent&)
  { strategy.emit(Signal::modify(orderIdOf(1, 1), price(90.0), quantity(4.0))); };
  runner.onTrade(tradeAt(kSymbol, 100.0));

  ASSERT_EQ(heard.size(), 1u);
  EXPECT_EQ(heard[0].order.quantity, quantity(3.0));
  EXPECT_EQ(heard[0].order.filledQuantity, quantity(1.0));
  EXPECT_EQ(heard[0].newOrder.quantity, quantity(4.0));
}

TEST(RefusedOnARunner, OnlyTheStrategyThatSentItIsToldAfterAllHaveHadTheEvent)
{
  Journal journal;
  HookedStrategy first(1);
  HookedStrategy second(2);
  for (const auto& [strategy, name] :
       {std::pair{&first, std::string("first")}, std::pair{&second, std::string("second")}})
  {
    strategy->whenBar = [&journal, name](const BarEvent&)
    { journal.add(name + " has the bar"); };
    strategy->whenBook = [&journal, name](const BookUpdateEvent&)
    { journal.add(name + " has the book"); };
    strategy->whenTrade = [&journal, name](const TradeEvent&)
    { journal.add(name + " has the trade"); };
    strategy->whenOrder = [&journal, name](const OrderEvent& event)
    { journal.add(name + ": " + lineOf(event)); };
  }
  Runner runner;
  runner.addStrategy(first);
  runner.addStrategy(second);
  runner.signals().setRiskManager([](const Signal&)
                                  { return false; });

  // Sent outside a callback, it is told with the next event of any kind.
  first.emit(limitBuy(1));
  EXPECT_EQ(journal.lines(), Lines{});
  runner.onBar(BarEvent{});
  first.emit(limitBuy(2));
  runner.onBookUpdate(BookUpdateEvent(std::pmr::get_default_resource()));
  first.emit(limitBuy(3));
  runner.onTrade(tradeAt(kSymbol, 100.0));
  first.emit(limitBuy(4));
  runner.onOrderEvent(fillOf(orderIdOf(2, 1), kSymbol, Side::BUY, 1.0, 100.0));

  EXPECT_EQ(journal.lines(),
            (Lines{"first has the bar", "second has the bar", "first: rejected 1 risk_manager",
                   "first has the book", "second has the book", "first: rejected 2 risk_manager",
                   "first has the trade", "second has the trade", "first: rejected 3 risk_manager",
                   "second: filled 1 ", "first: rejected 4 risk_manager"}));
}

// An executor that answers inside submitOrder puts one callback into another.
TEST(RefusedOnARunner, InsideACallbackInsideACallbackWaitsForTheOuterOne)
{
  class AnsweringExecutor : public IOrderExecutor
  {
   public:
    explicit AnsweringExecutor(Runner& runner) : _runner(runner) {}
    void submitOrder(const Order& order) override
    {
      OrderEvent event;
      event.status = OrderEventStatus::ACCEPTED;
      event.order = order;
      _runner.onOrderEvent(event);
    }

   private:
    Runner& _runner;
  };

  Journal journal;
  HookedStrategy strategy(1);
  Runner runner;
  runner.addStrategy(strategy);
  runner.signals().setExecutor(std::make_shared<AnsweringExecutor>(runner));
  runner.signals().setRiskManager([](const Signal& signal)
                                  { return signal.orderId % 2 != 0; });
  strategy.whenTrade = [&](const TradeEvent&)
  {
    strategy.emit(limitBuy(1));
    journal.add("sent 1");
  };
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    journal.add(lineOf(event));
    if (event.order.id == orderIdOf(1, 1))
    {
      strategy.emit(limitBuy(2));
      journal.add("sent 2");
    }
    else if (event.order.id == orderIdOf(1, 2))
    {
      // Accepted, told at once, from inside the event of the refused one.
      strategy.emit(limitBuy(4));
      strategy.emit(limitBuy(3));
      journal.add("sent 4 and 3");
    }
  };
  runner.onTrade(tradeAt(kSymbol, 100.0));
  runner.onBar(BarEvent{});
  runner.signals().setExecutor(nullptr);

  EXPECT_EQ(journal.lines(), (Lines{"accepted 1 ", "sent 2", "sent 1", "rejected 2 risk_manager",
                                    "accepted 3 ", "sent 4 and 3", "rejected 4 risk_manager"}));
}

TEST(RefusedOnARunner, ACallbackThatThrowsLeavesTheRestToTheNextEvent)
{
  Journal journal;
  HookedStrategy strategy(1);
  Runner runner;
  runner.addStrategy(strategy);
  runner.signals().setRiskManager([](const Signal&)
                                  { return false; });
  strategy.whenTrade = [&](const TradeEvent&)
  {
    strategy.emit(limitBuy(1));
    strategy.emit(limitBuy(2));
    throw std::runtime_error("in a trade");
  };
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    journal.add(lineOf(event));
    if (event.order.id == orderIdOf(1, 1))
    {
      throw std::runtime_error("in an order event");
    }
  };
  EXPECT_THROW(runner.onTrade(tradeAt(kSymbol, 100.0)), std::runtime_error);
  EXPECT_EQ(journal.lines(), Lines{});
  EXPECT_THROW(runner.onBar(BarEvent{}), std::runtime_error);
  EXPECT_EQ(journal.lines(), (Lines{"rejected 1 risk_manager"}));
  runner.onBar(BarEvent{});
  EXPECT_EQ(journal.lines(), (Lines{"rejected 1 risk_manager", "rejected 2 risk_manager"}));
}

TEST(RefusedOnARunner, ItIsToldWhileTheExecutorStillRuns)
{
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenStarted = [&]
  { strategy.emit(limitBuy(1)); };
  strategy.whenStopped = [&]
  { strategy.emit(limitBuy(2)); };
  strategy.whenOrder = [&](const OrderEvent& event)
  { journal.add(lineOf(event)); };
  Runner runner;
  runner.addStrategy(strategy);
  runner.signals().setExecutor(std::make_shared<JournalExecutor>(journal));
  runner.signals().setRiskManager([](const Signal&)
                                  { return false; });
  runner.start();
  runner.stop();

  EXPECT_EQ(journal.lines(), (Lines{"executor start", "rejected 1 risk_manager",
                                    "rejected 2 risk_manager", "executor stop"}));
}

// Threads that feed different symbols share the count of callbacks: whoever
// leaves last tells, and nothing is told twice or lost.
TEST(RefusedOnARunner, EveryOneIsToldOnceWhenSeveralThreadsFeed)
{
  constexpr int kThreads = 4;
  constexpr int kEvents = 500;
  std::mutex mutex;
  std::map<OrderId, int> told;
  std::atomic<uint64_t> sent{0};
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  { strategy.emit(limitBuy(++sent)); };
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    const std::lock_guard lock(mutex);
    ++told[event.order.id];
  };
  Runner runner;
  runner.addStrategy(strategy);
  runner.signals().setRefusalHandler([](const SignalRefusal&) {});
  runner.signals().setRiskManager([](const Signal&)
                                  { return false; });
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i)
  {
    threads.emplace_back([&runner]
                         {
                           for (int n = 0; n < kEvents; ++n)
                           {
                             runner.onTrade(tradeAt(kSymbol, 100.0));
                           } });
  }
  for (std::thread& thread : threads)
  {
    thread.join();
  }
  runner.onBar(BarEvent{});

  EXPECT_EQ(told.size(), static_cast<size_t>(kThreads * kEvents));
  for (const auto& [id, times] : told)
  {
    EXPECT_EQ(times, 1) << id;
  }
}

// ── The live engine ──

namespace
{

// The thread of a call that does not return cannot be joined, so the program
// ends there.
void expectReturns(const std::string& what, const std::function<void()>& call)
{
  auto done = std::async(std::launch::async, call);
  if (done.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
  {
    std::fprintf(stderr, "%s did not return\n", what.c_str());
    std::_Exit(1);
  }
  done.get();
}

}  // namespace

TEST(RefusedOnALiveEngine, ItIsToldOnTheThreadOfTheOrderEventsAfterTheCallback)
{
  Journal journal;
  HeldCall callback;
  HookedStrategy strategy(1);
  std::thread::id ofOrders;
  std::thread::id ofTheRefusal;
  strategy.whenTrade = [&](const TradeEvent&)
  {
    strategy.emit(limitBuy(1));
    callback.hold();
    journal.add("trade is over");
  };
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    journal.add(lineOf(event));
    (event.status == OrderEventStatus::REJECTED ? ofTheRefusal : ofOrders) =
        std::this_thread::get_id();
  };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.signals().setRiskManager([](const Signal&)
                                  { return false; });
  engine.start();
  // Reported before the trade, so its consumer is free while the callback runs.
  engine.reportOrderEvent(fillOf(orderIdOf(1, 7), kSymbol, Side::BUY, 1.0, 100.0));
  engine.drain();
  engine.publishTrade(tradeAt(kSymbol, 100.0));
  callback.waitUntilEntered();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(journal.lines(), (Lines{"filled 7 "}));
  callback.release();
  engine.drain();
  EXPECT_EQ(journal.lines(), (Lines{"filled 7 ", "trade is over", "rejected 1 risk_manager"}));
  EXPECT_EQ(ofTheRefusal, ofOrders);
  EXPECT_NE(ofTheRefusal, std::thread::id{});
  engine.stop();
}

TEST(RefusedOnALiveEngine, ItIsToldWithoutAnotherEventWhoeverSentIt)
{
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    journal.add(lineOf(event));
    if (event.status == OrderEventStatus::FILLED)
    {
      strategy.emit(limitBuy(2));
    }
  };
  HookedStrategy other(2);
  other.whenOrder = [&](const OrderEvent&)
  { journal.add("the other one hears of it"); };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.addStrategy(other);
  engine.signals().setRiskManager([](const Signal&)
                                  { return false; });
  engine.start();
  strategy.emit(limitBuy(1));
  engine.drain();
  EXPECT_EQ(journal.lines(), (Lines{"rejected 1 risk_manager"}));
  engine.reportOrderEvent(fillOf(orderIdOf(1, 7), kSymbol, Side::BUY, 1.0, 100.0));
  engine.drain();
  EXPECT_EQ(journal.lines(),
            (Lines{"rejected 1 risk_manager", "filled 7 ", "rejected 2 risk_manager"}));
  engine.stop();
}

// The bus of the order events has room for fewer than this.
TEST(RefusedOnALiveEngine, MoreThanTheBusHoldsInOneCallbackAreAllTold)
{
  constexpr uint64_t kOrders = config::DEFAULT_EVENTBUS_CAPACITY * 2 + 10;
  std::vector<OrderId> told;
  HookedStrategy strategy(1);
  const auto sendAll = [&](uint64_t from)
  {
    for (uint64_t n = 0; n < kOrders; ++n)
    {
      strategy.emit(limitBuy(from + n));
    }
  };
  strategy.whenTrade = [&](const TradeEvent&)
  { sendAll(1); };
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    if (event.status == OrderEventStatus::FILLED)
    {
      sendAll(kOrders + 1);
      return;
    }
    told.push_back(event.order.id);
  };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.signals().setRefusalHandler([](const SignalRefusal&) {});
  engine.signals().setRiskManager([](const Signal&)
                                  { return false; });
  engine.start();
  expectReturns("the callback of a trade", [&]
                {
                  engine.publishTrade(tradeAt(kSymbol, 100.0));
                  engine.drain(); });
  expectReturns("the callback of an order event", [&]
                {
                  engine.reportOrderEvent(fillOf(orderIdOf(1, 0), kSymbol, Side::BUY, 1.0, 100.0));
                  engine.drain(); });
  engine.stop();

  ASSERT_EQ(told.size(), 2 * kOrders);
  for (size_t i = 0; i < told.size(); ++i)
  {
    ASSERT_EQ(told[i], orderIdOf(1, i + 1));
  }
}

// With the bus full there is no room to wake the strategy on; the next event
// does.
TEST(RefusedOnALiveEngine, WhileTheBusIsFullItWaitsForTheNextEvent)
{
  HeldCall orderEvent;
  std::atomic<int> filled{0};
  std::atomic<int> rejected{0};
  HookedStrategy strategy(1);
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    if (event.status == OrderEventStatus::REJECTED)
    {
      ++rejected;
    }
    else if (++filled == 1)
    {
      orderEvent.hold();
    }
  };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.signals().setRiskManager([](const Signal&)
                                  { return false; });
  engine.start();
  const auto fill = fillOf(orderIdOf(1, 7), kSymbol, Side::BUY, 1.0, 100.0);
  engine.reportOrderEvent(fill);
  orderEvent.waitUntilEntered();
  for (size_t i = 1; i < config::DEFAULT_EVENTBUS_CAPACITY; ++i)
  {
    engine.reportOrderEvent(fill);
  }
  expectReturns("an emit on a full bus", [&]
                { strategy.emit(limitBuy(1)); });
  orderEvent.release();
  engine.drain();
  engine.publishTrade(tradeAt(kSymbol, 100.0));
  engine.drain();
  EXPECT_EQ(rejected, 1);
  engine.stop();
  EXPECT_EQ(rejected, 1);
}

TEST(RefusedOnALiveEngine, RefusedOrdersLeaveTheRoomOnTheBusToTheEventsOfTheVenue)
{
  constexpr uint64_t kOrders = config::DEFAULT_EVENTBUS_CAPACITY * 2;
  HeldCall orderEvent;
  std::atomic<uint64_t> rejected{0};
  std::atomic<int> filled{0};
  HookedStrategy strategy(1);
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    if (event.status == OrderEventStatus::REJECTED)
    {
      ++rejected;
    }
    else if (++filled == 1)
    {
      orderEvent.hold();
    }
  };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.signals().setRefusalHandler([](const SignalRefusal&) {});
  engine.signals().setRiskManager([](const Signal&)
                                  { return false; });
  engine.start();
  const auto fill = fillOf(orderIdOf(1, 0), kSymbol, Side::BUY, 1.0, 100.0);
  engine.reportOrderEvent(fill);
  orderEvent.waitUntilEntered();
  for (uint64_t n = 1; n <= kOrders; ++n)
  {
    strategy.emit(limitBuy(n));
  }
  expectReturns("LiveEngine::reportOrderEvent()", [&]
                { engine.reportOrderEvent(fill); });
  orderEvent.release();
  engine.drain();
  EXPECT_EQ(rejected, kOrders);
  EXPECT_EQ(filled, 2);
  engine.stop();
}

// A callback that throws takes its strategy off the bus until the next start.
TEST(RefusedOnALiveEngine, AStrategyThatThrewIsToldInTheNextRun)
{
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    if (event.status == OrderEventStatus::FILLED)
    {
      throw std::runtime_error("in an order event");
    }
    journal.add(lineOf(event));
  };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.signals().setRiskManager([](const Signal&)
                                  { return false; });
  engine.start();
  engine.reportOrderEvent(fillOf(orderIdOf(1, 7), kSymbol, Side::BUY, 1.0, 100.0));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  strategy.emit(limitBuy(1));
  expectReturns("LiveEngine::stop()", [&engine]
                { engine.stop(); });
  EXPECT_EQ(journal.lines(), (Lines{"rejected 1 risk_manager"}));
  engine.start();
  strategy.emit(limitBuy(2));
  engine.drain();
  EXPECT_EQ(journal.lines(), (Lines{"rejected 1 risk_manager", "rejected 2 risk_manager"}));
  engine.stop();
}

// Of a strategy that sends every refused order again.
TEST(RefusedOnALiveEngine, EachEventOfAnyKindTellsOnceAndAStopEndsIt)
{
  const std::vector<std::pair<std::string, std::function<void(LiveEngine&)>>> events = {
      {"trade", [](LiveEngine& engine)
       { engine.publishTrade(tradeAt(kSymbol, 100.0)); }},
      {"bar", [](LiveEngine& engine)
       { engine.publishBar(BarEvent{}); }},
      {"book", [](LiveEngine& engine)
       { engine.publishBook(std::move(*engine.acquireBook())); }},
      {"order event", [](LiveEngine& engine)
       { engine.reportOrderEvent(fillOf(orderIdOf(1, 7), kSymbol, Side::BUY, 1.0, 100.0)); }},
  };
  std::atomic<int> rejected{0};
  std::atomic<uint64_t> sent{0};
  HookedStrategy strategy(1);
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    if (event.status == OrderEventStatus::REJECTED)
    {
      ++rejected;
      strategy.emit(limitBuy(++sent));
    }
  };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.signals().setRiskManager([](const Signal&)
                                  { return false; });
  for (int run = 0; run < 2; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    rejected = 0;
    engine.start();
    if (run == 0)
    {
      strategy.emit(limitBuy(++sent));
    }
    engine.drain();
    for (const auto& [name, publish] : events)
    {
      SCOPED_TRACE(name);
      rejected = 0;
      publish(engine);
      engine.drain();
      EXPECT_EQ(rejected, 1);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      EXPECT_EQ(rejected, 1);
    }
    rejected = 0;
    expectReturns("LiveEngine::stop()", [&engine]
                  { engine.stop(); });
    EXPECT_EQ(rejected, 1);
  }
}

// ── The backtest ──

TEST_P(RefusedOrder, IsToldToTheListenersOfABacktestAtTheTimeOfTheEvent)
{
  if (GetParam() == Kind::Runner || GetParam() == Kind::LiveEngine)
  {
    GTEST_SKIP() << "has no listeners";
  }
  class Listener : public IOrderExecutionListener
  {
   public:
    Listener() : IOrderExecutionListener(77) {}
    void onOrderEvent(const OrderEvent& event) override { events.push_back(event); }
    std::vector<OrderEvent> events;
  } listener;
  Stage stage(GetParam());
  stage.listener = &listener;
  stage.onEvent = [&](int n)
  {
    if (n == 1)
    {
      stage.strategy.emit(limitBuy(1));
    }
  };
  stage.play(3);

  // A bar is handed over at its end.
  const bool isOnBars =
      GetParam() == Kind::BacktestBars || GetParam() == Kind::BacktestBarsOnTicks;
  const int64_t at = kFirstNs + (isOnBars ? 2 : 1) * kSecondNs;
  ASSERT_EQ(listener.events.size(), 1u);
  EXPECT_EQ(lineOf(listener.events[0]), "rejected 1 risk_manager");
  EXPECT_EQ(listener.events[0].exchangeTsNs.raw(), at);
  EXPECT_EQ(listener.events[0].timestamps.rejectedAtNs.raw(), at);
}

TEST(RefusedInABacktest, ItsReasonIsTheTokenOfTheGateAndWhatTheValidatorSaid)
{
  WordyValidator validator;
  PulledKillSwitch killSwitch;
  const std::vector<BarEvent> bars = []
  {
    BarEvent bar{};
    bar.symbol = kSymbol;
    bar.bar.open = bar.bar.high = bar.bar.low = bar.bar.close = price(100.0);
    bar.bar.startTime = TimePoint{std::chrono::nanoseconds{kFirstNs}};
    bar.bar.endTime = TimePoint{std::chrono::nanoseconds{kFirstNs + kSecondNs}};
    return std::vector{bar};
  }();
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenBar = [&](const BarEvent&)
  { strategy.emit(limitBuy(1)); };
  strategy.whenOrder = [&](const OrderEvent& event)
  { journal.add(lineOf(event)); };
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  runner.setOrderValidator(&validator);
  const BacktestResult result = runner.runBars(bars);
  EXPECT_EQ(journal.lines(), (Lines{"rejected 1 order_validator: price off the grid"}));
  EXPECT_TRUE(result.fills().empty());

  runner.setKillSwitch(&killSwitch);
  runner.runBars(bars);
  EXPECT_EQ(journal.lines().back().rfind("rejected 1 kill_switch", 0), 0u) << journal.lines().back();
}

// The callback after each event may have the strategy send an order.
TEST(RefusedInABacktest, SentFromTheEventCallbackIsToldBeforeTheNextEvent)
{
  const auto tape = writeTape("event_callback", 2);
  Journal journal;
  Gates gates;
  RefusingRisk risk(gates);
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  { journal.add("trade"); };
  strategy.whenOrder = [&](const OrderEvent& event)
  { journal.add(lineOf(event)); };
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  runner.setRiskManager(&risk);
  int sent = 0;
  runner.setEventCallback(
      [&](const replay::ReplayEvent&, const BacktestState&)
      {
        strategy.emit(limitBuy(++sent));
        journal.add("sent");
      });
  runner.runTape(tape);
  std::filesystem::remove_all(tape);
  EXPECT_EQ(journal.lines(), (Lines{"trade", "sent", "rejected 1 risk_manager", "trade", "sent", "rejected 2 risk_manager"}));
}

// A run that ended in an exception does not leave its refusals to the next.
TEST(RefusedInABacktest, TheNextRunHearsNothingOfTheOneBefore)
{
  std::vector<BarEvent> bars(2);
  for (size_t i = 0; i < bars.size(); ++i)
  {
    bars[i].symbol = kSymbol;
    bars[i].bar.open = bars[i].bar.high = bars[i].bar.low = bars[i].bar.close = price(100.0);
    bars[i].bar.startTime = TimePoint{std::chrono::nanoseconds{kFirstNs + static_cast<int64_t>(i) * kSecondNs}};
    bars[i].bar.endTime = bars[i].bar.startTime + std::chrono::nanoseconds{kSecondNs};
  }
  Journal journal;
  Gates gates;
  RefusingRisk risk(gates);
  HookedStrategy strategy(1);
  strategy.whenOrder = [&](const OrderEvent& event)
  { journal.add(lineOf(event)); };
  strategy.whenBar = [&](const BarEvent&)
  {
    strategy.emit(limitBuy(1));
    throw std::runtime_error("in a bar");
  };
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  runner.setRiskManager(&risk);
  EXPECT_THROW(runner.runBars(bars), std::runtime_error);
  strategy.whenBar = nullptr;
  runner.runBars(bars);
  EXPECT_EQ(journal.lines(), Lines{});
}

// Each leg is an order of its own to the gates of a backtest.
TEST(RefusedInABacktest, APairWithARefusedSecondLegIsNotSent)
{
  BarEvent bar{};
  bar.symbol = kSymbol;
  bar.bar.open = bar.bar.high = bar.bar.low = bar.bar.close = price(100.0);
  bar.bar.startTime = TimePoint{std::chrono::nanoseconds{kFirstNs}};
  bar.bar.endTime = TimePoint{std::chrono::nanoseconds{kFirstNs + kSecondNs}};
  std::vector<OrderId> asked;
  Gates gates;
  gates.refuses = [&](OrderId id)
  {
    asked.push_back(id);
    return asked.size() == 2;
  };
  RefusingRisk risk(gates);
  PartialExecutor executor({ExecutorCall::SubmitOco});
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenBar = [&](const BarEvent&)
  {
    strategy.emit(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), quantity(2.0),
                              orderIdOf(1, 1)));
  };
  strategy.whenOrder = [&](const OrderEvent& event)
  { journal.add(lineOf(event)); };
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  runner.setRiskManager(&risk);
  runner.setExecutor(&executor);
  runner.runBars({bar});

  ASSERT_EQ(asked.size(), 2u);
  EXPECT_NE(asked[0], asked[1]);
  EXPECT_EQ(journal.lines(), (Lines{"rejected 1 risk_manager"}));
  EXPECT_EQ(executor.asked, Lines{});
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Runner: who hears of an event and in which order, and the parts of a host
// that are started and stopped with it.

#include "lrvx/live/runner.h"

#include "lrvx/live/attached.h"
#include "lrvx/live/live_engine.h"
#include "lrvx/strategy/strategy.h"
#include "support/live_host_parts.h"

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <memory_resource>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace lrvx;
using namespace lrvx::test_support;

constexpr SymbolId kSymbol = 5;
const Quantity kOne = Quantity::fromDouble(1.0);

Quantity quantity(double value) { return Quantity::fromDouble(value); }
Price price(double value) { return Price::fromDouble(value); }

// A part that counts its starts and stops.
template <typename Interface>
class Counting : public Interface
{
 public:
  void start() override { ++starts; }
  void stop() override { ++stops; }

  int starts = 0;
  int stops = 0;
};

// A part that writes down its calls and does what a test puts in them.
class HookedPart : public ISubsystem
{
 public:
  HookedPart(Journal& journal, std::string name) : _journal(journal), _name(std::move(name)) {}

  std::function<void()> whenStarted;
  std::function<void()> whenStopped;

  void start() override { call("start", whenStarted); }
  void stop() override { call("stop", whenStopped); }

 private:
  void call(const std::string& what, const std::function<void()>& hook)
  {
    _journal.add(_name + " " + what);
    if (hook)
    {
      hook();
    }
  }

  Journal& _journal;
  std::string _name;
};

class CountingRecorder : public Counting<IMarketDataRecorder>
{
};

class CountingExecutor : public Counting<IOrderExecutor>
{
 public:
  void submitOrder(const Order&) override {}
};

template <typename Part>
void expectRan(const Part& part, int starts, int stops)
{
  EXPECT_EQ(part.starts, starts);
  EXPECT_EQ(part.stops, stops);
}

struct RecorderOfAHost
{
  using Part = CountingRecorder;
  static void attach(Runner& runner, const std::shared_ptr<Part>& part)
  {
    runner.setMarketDataRecorder(part);
  }
};

struct ExecutorOfAHost
{
  using Part = CountingExecutor;
  static void attach(Runner& runner, const std::shared_ptr<Part>& part)
  {
    runner.signals().setExecutor(part);
  }
};

template <typename Slot>
class PartOfARunningHost : public testing::Test
{
};

using Slots = testing::Types<RecorderOfAHost, ExecutorOfAHost>;
TYPED_TEST_SUITE(PartOfARunningHost, Slots);

}  // namespace

TEST(Attached, HandsBackWhatItHeldAndIsEmptyAfterANull)
{
  Attached<int> slot;
  EXPECT_EQ(slot.get(), nullptr);

  const auto first = std::make_shared<int>(1);
  const auto second = std::make_shared<int>(2);
  EXPECT_EQ(slot.exchange(first), nullptr);
  EXPECT_EQ(slot.get(), first);
  EXPECT_EQ(slot.exchange(second), first);
  EXPECT_EQ(slot.get(), second);
  EXPECT_EQ(slot.exchange(nullptr), second);
  EXPECT_EQ(slot.get(), nullptr);

  EXPECT_EQ(first.use_count(), 1) << "a part that was swapped out is let go of";
  EXPECT_EQ(second.use_count(), 1);
}

TEST(AttachedSubsystem, TheTwoStepsOfASwapStartAndStopInTheSecond)
{
  AttachedSubsystem<ISubsystem> slot;
  const auto first = std::make_shared<Counting<ISubsystem>>();
  const auto second = std::make_shared<Counting<ISubsystem>>();
  slot.start();

  slot.exchange(first);
  slot.settle();
  expectRan(*first, 1, 0);

  const auto previous = slot.exchange(second);
  EXPECT_EQ(previous, first);
  EXPECT_EQ(slot.get(), second);
  expectRan(*first, 1, 0);
  expectRan(*second, 0, 0);
  slot.settle();
  expectRan(*first, 1, 1);
  expectRan(*second, 1, 0);

  slot.stop();
  expectRan(*first, 1, 1);
  expectRan(*second, 1, 1);
}

TEST(AttachedSubsystem, APartThatIsAttachedAgainIsLeftRunning)
{
  AttachedSubsystem<ISubsystem> slot;
  const auto part = std::make_shared<Counting<ISubsystem>>();
  slot.set(part);
  slot.start();
  slot.set(part);
  slot.start();
  expectRan(*part, 1, 0);
  slot.stop();
  slot.stop();
  expectRan(*part, 1, 1);
}

// The first part is held inside its stop() while another thread detaches the
// second, which nobody has started yet.
TEST(AttachedSubsystem, APartDetachedWhileItsPredecessorStopsIsNeverStarted)
{
  Journal journal;
  AttachedSubsystem<ISubsystem> slot;
  HeldCall stopping;
  const auto first = std::make_shared<HookedPart>(journal, "first");
  const auto second = std::make_shared<HookedPart>(journal, "second");
  first->whenStopped = [&]
  { stopping.hold(); };
  slot.set(first);
  slot.start();

  std::thread swapping([&]
                       { slot.set(second); });
  stopping.waitUntilEntered();
  slot.set(nullptr);
  stopping.release();
  swapping.join();

  EXPECT_EQ(journal.lines(), (Lines{"first start", "first stop"}));
}

TEST(AttachedSubsystem, APartDetachedInsideItsStartIsStoppedOnceItHasStarted)
{
  Journal journal;
  AttachedSubsystem<ISubsystem> slot;
  HeldCall starting;
  const auto part = std::make_shared<HookedPart>(journal, "part");
  part->whenStarted = [&]
  {
    starting.hold();
    journal.add("part has started");
  };
  slot.start();

  std::thread attaching([&]
                        { slot.set(part); });
  starting.waitUntilEntered();
  slot.set(nullptr);
  EXPECT_EQ(journal.lines(), (Lines{"part start"}));
  starting.release();
  attaching.join();

  EXPECT_EQ(journal.lines(), (Lines{"part start", "part has started", "part stop"}));
}

TEST(AttachedSubsystem, APartAttachedWhileTheHostStopsIsStartedWithTheNextRun)
{
  Journal journal;
  AttachedSubsystem<ISubsystem> slot;
  HeldCall stopping;
  const auto first = std::make_shared<HookedPart>(journal, "first");
  const auto second = std::make_shared<HookedPart>(journal, "second");
  first->whenStopped = [&]
  { stopping.hold(); };
  slot.set(first);
  slot.start();

  std::thread host([&]
                   { slot.stop(); });
  stopping.waitUntilEntered();
  slot.set(second);
  stopping.release();
  host.join();
  EXPECT_EQ(journal.lines(), (Lines{"first start", "first stop"}));

  slot.start();
  slot.stop();
  EXPECT_EQ(journal.lines(), (Lines{"first start", "first stop", "second start", "second stop"}));
}

TEST(AttachedSubsystem, APartMayReplaceItselfFromItsOwnStart)
{
  Journal journal;
  AttachedSubsystem<ISubsystem> slot;
  const auto first = std::make_shared<HookedPart>(journal, "first");
  const auto second = std::make_shared<HookedPart>(journal, "second");
  first->whenStarted = [&]
  { slot.set(second); };
  slot.set(first);
  slot.start();
  slot.stop();

  EXPECT_EQ(journal.lines(), (Lines{"first start", "first stop", "second start", "second stop"}));
}

TEST(AttachedSubsystem, APartThatCannotStartIsNotStoppedAndLeavesTheSlotUsable)
{
  Journal journal;
  AttachedSubsystem<ISubsystem> slot;
  const auto broken = std::make_shared<HookedPart>(journal, "broken");
  broken->whenStarted = []
  { throw std::runtime_error("no connection"); };
  slot.set(broken);
  EXPECT_THROW(slot.start(), std::runtime_error);

  slot.set(std::make_shared<HookedPart>(journal, "working"));
  slot.stop();
  EXPECT_EQ(journal.lines(), (Lines{"broken start", "working start", "working stop"}));
}

TYPED_TEST(PartOfARunningHost, IsStoppedByTheDestructorOfAHostThatRunsAndOnlyThen)
{
  const auto part = std::make_shared<typename TypeParam::Part>();
  {
    Runner runner;
    TypeParam::attach(runner, part);
  }
  expectRan(*part, 0, 0);
  {
    Runner runner;
    TypeParam::attach(runner, part);
    runner.start();
    runner.stop();
  }
  expectRan(*part, 1, 1);
  {
    Runner runner;
    TypeParam::attach(runner, part);
    runner.start();
  }
  expectRan(*part, 2, 2);
}

TYPED_TEST(PartOfARunningHost, IsStartedAndStoppedAsOftenAsItRuns)
{
  const auto attach = [](Runner& runner, const auto& part)
  { TypeParam::attach(runner, part); };
  using Part = typename TypeParam::Part;
  const auto never = std::make_shared<Part>();
  const auto fromTheStart = std::make_shared<Part>();
  const auto replacement = std::make_shared<Part>();
  const auto last = std::make_shared<Part>();
  const std::shared_ptr<Part> none;

  Runner runner;
  attach(runner, never);
  attach(runner, fromTheStart);
  expectRan(*never, 0, 0);
  expectRan(*fromTheStart, 0, 0);

  runner.start();
  expectRan(*fromTheStart, 1, 0);

  attach(runner, replacement);
  expectRan(*fromTheStart, 1, 1);
  expectRan(*replacement, 1, 0);

  attach(runner, none);
  expectRan(*replacement, 1, 1);

  attach(runner, last);
  expectRan(*last, 1, 0);
  runner.stop();
  expectRan(*last, 1, 1);

  runner.start();
  expectRan(*last, 2, 1);
  runner.stop();
  expectRan(*last, 2, 2);

  attach(runner, never);
  expectRan(*last, 2, 2);
  expectRan(*never, 0, 0);
  expectRan(*fromTheStart, 1, 1);
  expectRan(*replacement, 1, 1);
}

TEST(Runner, DestroyedWhileItRunsItStopsTheRecorderAndTheExecutorButNoStrategy)
{
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenStopped = [&]
  { journal.add("strategy stop"); };
  {
    Runner runner;
    runner.addStrategy(strategy);
    runner.setMarketDataRecorder(std::make_shared<JournalRecorder>(journal));
    runner.signals().setExecutor(std::make_shared<JournalExecutor>(journal));
    runner.start();
  }
  EXPECT_EQ(journal.lines(),
            (Lines{"executor start", "recorder start", "recorder stop", "executor stop"}));
}

// Also from inside the stop() of a strategy.
TEST(Runner, ASecondStartOrStopInARowChangesNothing)
{
  Runner runner;
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenStarted = [&]
  { journal.add("strategy start"); };
  strategy.whenStopped = [&]
  {
    journal.add("strategy stop");
    runner.stop();
  };
  runner.addStrategy(strategy);

  runner.stop();
  EXPECT_EQ(journal.lines(), Lines{});
  runner.start();
  runner.start();
  EXPECT_EQ(journal.lines(), Lines{"strategy start"});
  runner.stop();
  runner.stop();
  EXPECT_EQ(journal.lines(), (Lines{"strategy start", "strategy stop"}));
  runner.start();
  runner.stop();
  EXPECT_EQ(journal.lines(),
            (Lines{"strategy start", "strategy stop", "strategy start", "strategy stop"}));
}

// The executor runs for longer than the strategies: an order placed in start()
// and one sent from stop() both find it running.
TEST(Runner, StartsTheExecutorTheRecorderAndTheStrategiesAndStopsThemInReverse)
{
  Journal journal;
  HookedStrategy strategy(1);
  uint64_t orders = 0;
  strategy.whenStarted = [&]
  {
    journal.add("strategy start");
    strategy.emit(Signal::marketBuy(kSymbol, kOne, orderIdOf(1, ++orders)));
  };
  strategy.whenStopped = [&]
  {
    journal.add("strategy stop");
    strategy.emit(Signal::marketSell(kSymbol, kOne, orderIdOf(1, ++orders)));
  };
  Runner runner;
  runner.addStrategy(strategy);
  runner.setMarketDataRecorder(std::make_shared<JournalRecorder>(journal));
  runner.signals().setExecutor(std::make_shared<JournalExecutor>(journal));

  runner.start();
  runner.stop();

  EXPECT_EQ(journal.lines(),
            (Lines{"executor start", "recorder start", "strategy start",
                   "order " + std::to_string(orderIdOf(1, 1)), "strategy stop",
                   "order " + std::to_string(orderIdOf(1, 2)), "recorder stop",
                   "executor stop"}));
}

TEST(Runner, ItsObserverSeesTheSignalsOfEveryStrategyThatPassedTheGates)
{
  std::vector<OrderId> seen;
  HookedStrategy first(1);
  HookedStrategy second(2);
  Runner runner([&](const Signal& signal)
                { seen.push_back(signal.orderId); });
  runner.addStrategy(first);
  runner.addStrategy(second);
  runner.signals().setKillSwitch([](const Signal& signal)
                                 { return signal.side == Side::BUY; });

  first.emit(Signal::marketBuy(kSymbol, kOne, orderIdOf(1, 1)));
  second.emit(Signal::marketSell(kSymbol, kOne, orderIdOf(2, 1)));
  second.emit(Signal::marketBuy(kSymbol, kOne, orderIdOf(2, 2)));

  EXPECT_EQ(seen, (std::vector<OrderId>{orderIdOf(1, 1), orderIdOf(2, 2)}));
}

class KeepingExecutor : public IOrderExecutor
{
 public:
  void submitOrder(const Order& order) override { orders.push_back(order); }
  std::vector<Order> orders;
};

struct Terms
{
  TimeInForce timeInForce;
  bool reduceOnly;
  bool operator==(const Terms&) const = default;
};

Terms termsOf(const Signal& signal) { return {signal.timeInForce, signal.reduceOnly}; }

void PrintTo(const Terms& terms, std::ostream* os)
{
  *os << "tif " << static_cast<int>(terms.timeInForce) << (terms.reduceOnly ? " reduce-only" : "");
}

// Long 2.0 when it places its orders.
class OrderingStrategy : public Strategy
{
 public:
  OrderingStrategy(SymbolId symbol, const SymbolRegistry& registry)
      : Strategy(1, symbol, registry)
  {
  }

  void placeOrders()
  {
    emitLimitBuy(symbol(), price(90.0), kOne, TimeInForce::IOC);
    emitLimitSell(symbol(), price(110.0), kOne, TimeInForce::POST_ONLY);
    emitClosePosition(symbol());
  }

  static std::vector<Terms> termsOfItsOrders()
  {
    return {{TimeInForce::IOC, false}, {TimeInForce::POST_ONLY, false}, {TimeInForce::GTC, true}};
  }
};

// The gates judge by the terms, a reduce-only order passes them unasked, and a
// host without an executor places the order from the signal it observes.
template <typename Host, typename Attach>
void expectTheTermsOfOrdersToReachEverybody(const Attach& attach)
{
  SymbolRegistry registry;
  const SymbolId symbol = registry.registerSymbol("TEST", "BTCUSDT");
  OrderingStrategy strategy(symbol, registry);
  std::vector<Terms> observed;
  std::vector<Terms> judged;
  std::vector<Terms> counted;
  const auto executor = std::make_shared<KeepingExecutor>();
  const std::unique_ptr<Host> host = attach(strategy, [&](const Signal& signal)
                                            { observed.push_back(termsOf(signal)); });
  host->signals().setRiskManager(
      [&](const Signal& signal)
      {
        judged.push_back(termsOf(signal));
        return true;
      });
  host->signals().setPnLTracker([&](const Signal& signal)
                                { counted.push_back(termsOf(signal)); });
  host->signals().setExecutor(executor);
  host->seedPosition(strategy, symbol, quantity(2.0), price(100.0));

  strategy.placeOrders();

  std::vector<Terms> sent;
  for (const Order& order : executor->orders)
  {
    sent.push_back({order.timeInForce, order.flags.reduceOnly != 0});
  }
  const std::vector<Terms> asked = OrderingStrategy::termsOfItsOrders();
  EXPECT_EQ(judged, (std::vector<Terms>{asked[0], asked[1]}));
  EXPECT_EQ(observed, asked);
  EXPECT_EQ(sent, asked);
  EXPECT_EQ(counted, asked);
}

TEST(Runner, TheTimeInForceAndReduceOnlyOfAnOrderReachEverybody)
{
  expectTheTermsOfOrdersToReachEverybody<Runner>(
      [](IStrategy& strategy, SignalPath::Observer onSignal)
      {
        auto runner = std::make_unique<Runner>(std::move(onSignal));
        runner->addStrategy(strategy);
        return runner;
      });
}

TEST(LiveEngine, TheTimeInForceAndReduceOnlyOfAnOrderReachEverybody)
{
  expectTheTermsOfOrdersToReachEverybody<LiveEngine>(
      [](IStrategy& strategy, SignalPath::Observer onSignal)
      {
        auto engine = std::make_unique<LiveEngine>();
        engine->addStrategy(strategy, std::move(onSignal));
        return engine;
      });
}

// Writes down the status its order has inside each of its hooks.
class StatusStrategy : public Strategy
{
 public:
  StatusStrategy(SubscriberId id, SymbolId symbol, const SymbolRegistry& registry)
      : Strategy(id, symbol, registry)
  {
  }

  OrderId buy() { return emitLimitBuy(symbol(), price(90.0), kOne); }
  using Strategy::getOrderStatus;

  std::vector<std::optional<OrderEventStatus>> read;

 protected:
  void onSymbolFill(SymbolContext&, const OrderEvent& event) override
  {
    read.push_back(getOrderStatus(event.order.id));
  }
  void onSymbolOrderUpdate(SymbolContext&, const OrderEvent& event) override
  {
    read.push_back(getOrderStatus(event.order.id));
  }
};

template <typename Host, typename Report>
void expectAStrategyToKnowItsOwnOrders(const Report& report)
{
  using enum OrderEventStatus;
  SymbolRegistry registry;
  const SymbolId symbol = registry.registerSymbol("TEST", "BTCUSDT");
  StatusStrategy strategy(1, symbol, registry);
  StatusStrategy other(2, symbol, registry);
  Host host;
  host.addStrategy(strategy);
  host.addStrategy(other);
  host.start();
  const OrderId id = strategy.buy();
  EXPECT_EQ(strategy.getOrderStatus(id), std::nullopt);

  OrderEvent event = fillOf(id, symbol, Side::BUY, 1.0, 90.0);
  event.fillQty = quantity(0.0);
  event.status = ACCEPTED;
  report(host, event);
  event.fillQty = quantity(0.5);
  event.status = PARTIALLY_FILLED;
  report(host, event);
  event.status = FILLED;
  report(host, event);
  host.stop();

  EXPECT_EQ(strategy.read,
            (std::vector<std::optional<OrderEventStatus>>{ACCEPTED, PARTIALLY_FILLED, FILLED}));
  EXPECT_EQ(strategy.getOrderStatus(id), FILLED);
  EXPECT_TRUE(other.read.empty());
  EXPECT_EQ(other.getOrderStatus(id), std::nullopt);
}

TEST(Runner, AStrategyKnowsTheStatusOfItsOwnOrders)
{
  expectAStrategyToKnowItsOwnOrders<Runner>([](Runner& runner, const OrderEvent& event)
                                            { runner.onOrderEvent(event); });
}

TEST(LiveEngine, AStrategyKnowsTheStatusOfItsOwnOrders)
{
  expectAStrategyToKnowItsOwnOrders<LiveEngine>([](LiveEngine& engine, const OrderEvent& event)
                                                { engine.reportOrderEvent(event); });
}

TEST(Runner, TheRecorderSeesTheSameEventAfterEveryStrategy)
{
  class AddressRecorder : public IMarketDataRecorder
  {
   public:
    explicit AddressRecorder(std::vector<std::pair<std::string, const void*>>& seen) : _seen(seen)
    {
    }
    void onTrade(const TradeEvent& event, UnixNanos) override { _seen.emplace_back("recorder", &event); }
    void onBookUpdate(const BookUpdateEvent& event, UnixNanos) override
    {
      _seen.emplace_back("recorder", &event);
    }

   private:
    std::vector<std::pair<std::string, const void*>>& _seen;
  };

  std::vector<std::pair<std::string, const void*>> seen;
  HookedStrategy first(1);
  HookedStrategy second(2);
  const auto watch = [&seen](HookedStrategy& strategy, const std::string& name)
  {
    strategy.whenTrade = [&seen, name](const TradeEvent& event)
    { seen.emplace_back(name, &event); };
    strategy.whenBook = [&seen, name](const BookUpdateEvent& event)
    { seen.emplace_back(name, &event); };
    strategy.whenBar = [&seen, name](const BarEvent& event)
    { seen.emplace_back(name, &event); };
  };
  watch(first, "first");
  watch(second, "second");
  Runner runner;
  runner.addStrategy(first);
  runner.addStrategy(second);
  runner.setMarketDataRecorder(std::make_shared<AddressRecorder>(seen));
  runner.start();

  const TradeEvent trade = tradeAt(kSymbol, 100.0);
  const BookUpdateEvent book(std::pmr::get_default_resource());
  BarEvent bar;
  bar.symbol = kSymbol;
  runner.onTrade(trade);
  runner.onBookUpdate(book);
  runner.onBar(bar);
  runner.stop();

  using Seen = std::vector<std::pair<std::string, const void*>>;
  EXPECT_EQ(seen, (Seen{{"first", &trade}, {"second", &trade}, {"recorder", &trade}, {"first", &book}, {"second", &book}, {"recorder", &book}, {"first", &bar}, {"second", &bar}}))
      << "a bar is not shown to the recorder";
}

TEST(Runner, TheRecorderIsToldWhenTheRunnerWasFedNotWhenTheStrategiesWereDone)
{
  std::vector<UnixNanos> called;
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  { called.push_back(nowUnixNanos()); std::this_thread::sleep_for(std::chrono::milliseconds(2)); };
  strategy.whenBook = [&](const BookUpdateEvent&)
  { called.push_back(nowUnixNanos()); std::this_thread::sleep_for(std::chrono::milliseconds(2)); };
  const auto recorder = std::make_shared<ReceiptRecorder>();
  Runner runner;
  runner.addStrategy(strategy);
  runner.setMarketDataRecorder(recorder);
  runner.start();

  const TradeEvent trade = tradeAt(kSymbol, 100.0);
  const BookUpdateEvent book(std::pmr::get_default_resource());
  std::vector<UnixNanos> fed;
  fed.push_back(nowUnixNanos());
  runner.onTrade(trade);
  fed.push_back(nowUnixNanos());
  runner.onBookUpdate(book);
  runner.stop();

  const auto received = recorder->received();
  ASSERT_EQ(received.size(), 2u);
  ASSERT_EQ(called.size(), 2u);
  for (size_t i = 0; i < 2; ++i)
  {
    EXPECT_GE(received[i], fed[i]);
    EXPECT_LE(received[i], called[i]);
  }
}

TEST(Runner, ARecorderAttachedByAStrategyIsToldATimeToo)
{
  const auto recorder = std::make_shared<ReceiptRecorder>();
  Runner runner;
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  { runner.setMarketDataRecorder(recorder); };
  runner.addStrategy(strategy);
  runner.start();

  const UnixNanos before = nowUnixNanos();
  runner.onTrade(tradeAt(kSymbol, 100.0));
  const UnixNanos after = nowUnixNanos();
  runner.stop();

  const auto received = recorder->received();
  ASSERT_EQ(received.size(), 1u);
  EXPECT_GE(received[0], before);
  EXPECT_LE(received[0], after);
}

// The recorder is let go of by everybody but the call that is inside it.
TEST(Runner, AReplacedRecorderOutlivesTheCallThatIsInsideIt)
{
  class HeldRecorder : public CountingRecorder
  {
   public:
    HeldRecorder(HeldCall& call, double& last) : _call(call), _last(last) {}
    void onTrade(const TradeEvent& event, UnixNanos) override
    {
      _call.hold();
      _last = event.trade.price.toDouble() + _offset;
    }

   private:
    HeldCall& _call;
    double& _last;
    // Read after the hold: gone if the recorder is.
    double _offset{1000.0};
  };

  HeldCall call;
  double last = 0.0;
  Runner runner;
  auto replaced = std::make_shared<HeldRecorder>(call, last);
  const std::weak_ptr<HeldRecorder> watched = replaced;
  runner.setMarketDataRecorder(std::move(replaced));
  runner.start();
  std::thread feed([&]
                   { runner.onTrade(tradeAt(kSymbol, 100.0)); });
  call.waitUntilEntered();

  const auto next = std::make_shared<CountingRecorder>();
  runner.setMarketDataRecorder(next);
  EXPECT_FALSE(watched.expired());

  call.release();
  feed.join();
  EXPECT_EQ(last, 1100.0);
  EXPECT_TRUE(watched.expired());
  runner.stop();
  expectRan(*next, 1, 1);
}

TEST(Runner, AnOrderEventGoesToTheStrategyThatIssuedTheOrderAndAForeignOneToAll)
{
  Journal journal;
  HookedStrategy first(1);
  HookedStrategy second(2);
  const auto watch = [&journal](HookedStrategy& strategy, const std::string& name)
  {
    strategy.whenOrder = [&journal, &strategy, name](const OrderEvent& event)
    {
      journal.add(name + " hears of " + std::to_string(event.order.id) + " holding " +
                  std::to_string(static_cast<int>(strategy.position(kSymbol).toDouble())));
    };
  };
  watch(first, "first");
  watch(second, "second");
  Runner runner;
  runner.addStrategy(first);
  runner.addStrategy(second);
  runner.start();

  const OrderId own = orderIdOf(2, 1);
  const OrderId foreign = orderIdOf(9, 1);
  runner.onOrderEvent(fillOf(own, kSymbol, Side::BUY, 3.0, 100.0));
  runner.onOrderEvent(fillOf(foreign, kSymbol, Side::BUY, 5.0, 100.0));
  runner.stop();

  EXPECT_EQ(journal.lines(), (Lines{"second hears of " + std::to_string(own) + " holding 3",
                                    "first hears of " + std::to_string(foreign) + " holding 0",
                                    "second hears of " + std::to_string(foreign) + " holding 3"}));
  EXPECT_EQ(runner.positionsOf(first)->getPosition(kSymbol), quantity(0.0));
  EXPECT_EQ(runner.positionsOf(second)->getPosition(kSymbol), quantity(3.0));
}

// The strategy asks, from inside the callback, for more than is left and less
// than there was: the gate is asked only if the fill was counted already.
TEST(Runner, AFillIsCountedBeforeItsStrategyHearsOfIt)
{
  int asked = 0;
  HookedStrategy strategy(1);
  Runner runner;
  runner.addStrategy(strategy);
  runner.signals().setRiskManager([&](const Signal&)
                                  { ++asked; return true; });
  const OrderId id = orderIdOf(1, 1);
  strategy.whenOrder = [&](const OrderEvent&)
  { strategy.emit(Signal::modify(id, price(100.0), quantity(2.5))); };
  strategy.emit(Signal::limitBuy(kSymbol, price(100.0), quantity(3.0), id));
  ASSERT_EQ(asked, 1);

  runner.onOrderEvent(fillOf(id, kSymbol, Side::BUY, 1.0, 100.0));
  EXPECT_EQ(asked, 2);
}

// The fee of a spot exchange in the coin bought.
TEST(Runner, AFeeInTheCoinComesOffThePositionBeforeItsStrategyHearsOfTheFill)
{
  Runner runner;
  HookedStrategy strategy(1);
  std::vector<std::pair<Quantity, Quantity>> seen;
  strategy.whenOrder = [&](const OrderEvent& event)
  { seen.emplace_back(event.fillQty, strategy.position(kSymbol)); };
  runner.addStrategy(strategy);
  runner.start();
  const auto fill = [&](uint32_t n, Side side, double size, double at, double fee)
  {
    OrderEvent event = fillOf(orderIdOf(1, n), kSymbol, side, size, at);
    event.baseFee = quantity(fee);
    runner.onOrderEvent(event);
  };
  fill(1, Side::BUY, 1.0, 100.0, 0.001);
  fill(2, Side::BUY, 1.0, 100.0, -0.002);  // a rebate
  fill(3, Side::SELL, 1.0, 110.0, 0.0);
  fill(4, Side::SELL, 1.5, 110.0, 0.001);  // through zero
  runner.stop();

  EXPECT_EQ(seen, (std::vector<std::pair<Quantity, Quantity>>{{quantity(1.0), quantity(0.999)},
                                                              {quantity(1.0), quantity(2.001)},
                                                              {quantity(1.0), quantity(1.001)},
                                                              {quantity(1.5), quantity(-0.5)}}));
  const auto positions = runner.positionsOf(strategy);
  EXPECT_EQ(positions->getAverageEntryPrice(kSymbol), price(110.0));
  EXPECT_EQ(positions->getRealizedPnl(kSymbol), price(20.01));
}

// Nothing has traded, so there is no fill to tell the strategy of.
TEST(Runner, AFeeToldOfAfterItsFillOnlyChangesThePosition)
{
  Runner runner;
  HookedStrategy strategy(1);
  int heard = 0;
  strategy.whenOrder = [&](const OrderEvent&)
  { ++heard; };
  runner.addStrategy(strategy);
  runner.start();
  runner.onOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 100.0));
  OrderEvent fee = fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 0.0, 100.0);
  fee.status = OrderEventStatus::PARTIALLY_FILLED;
  fee.baseFee = quantity(0.001);
  runner.onOrderEvent(fee);
  // Nor of one of an order that no strategy here has sent.
  fee.order.id = orderIdOf(9, 1);
  runner.onOrderEvent(fee);
  runner.stop();
  EXPECT_EQ(heard, 1);
  EXPECT_EQ(strategy.position(kSymbol), quantity(0.999));
}

TEST(Runner, AFeeToldOfAfterItsFillGivesTheEntryPriceOfANewSideOnly)
{
  class Entries : public HookedStrategy
  {
   public:
    using HookedStrategy::HookedStrategy;
    void onPositionSet(SymbolId, std::optional<Price> entry) override { told.push_back(entry); }
    std::vector<std::optional<Price>> told;
  };
  Entries strategy(1);
  Runner runner;
  runner.addStrategy(strategy);
  runner.start();
  const auto tell = [&](uint32_t n, Side side, double size, double at, double fee)
  {
    OrderEvent event = fillOf(orderIdOf(1, n), kSymbol, side, size, at);
    event.status = OrderEventStatus::PARTIALLY_FILLED;
    event.baseFee = quantity(fee);
    runner.onOrderEvent(event);
  };
  tell(1, Side::BUY, 1.0, 100.0, 0.0);
  tell(1, Side::BUY, 0.0, 100.0, 0.001);  // 0.999
  tell(2, Side::SELL, 0.5, 120.0, 0.0);
  tell(2, Side::SELL, 0.0, 120.0, 0.5);  // -0.001
  tell(2, Side::SELL, 0.0, 120.0, 0.1);  // -0.101
  tell(2, Side::SELL, 0.0, 0.0, -0.2);   // 0.099, and the venue names no price
  runner.stop();
  EXPECT_EQ(strategy.told,
            (std::vector<std::optional<Price>>{std::nullopt, price(120.0), std::nullopt,
                                               price(120.0)}));
}

class OcoExecutor : public CountingExecutor
{
 public:
  void submitOCO(const OCOParams& params) override { ocos.push_back(params); }
  std::vector<OCOParams> ocos;
};

// The second legs carry ids of the host's own, which name no strategy.
TEST(Runner, BothLegsOfAnOcoBelongToTheStrategyThatAskedForIt)
{
  Journal journal;
  HookedStrategy first(1);
  HookedStrategy second(2);
  first.whenOrder = [&](const OrderEvent& event)
  { journal.add("first hears of " + std::to_string(event.order.id)); };
  second.whenOrder = [&](const OrderEvent& event)
  { journal.add("second hears of " + std::to_string(event.order.id)); };
  Runner runner;
  runner.addStrategy(first);
  runner.addStrategy(second);
  const auto executor = std::make_shared<OcoExecutor>();
  runner.signals().setExecutor(executor);
  first.emit(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, orderIdOf(1, 1)));
  second.emit(Signal::oco(kSymbol, Side::SELL, price(110.0), price(90.0), kOne, orderIdOf(2, 1)));
  ASSERT_EQ(executor->ocos.size(), 2u);

  Lines expected;
  for (size_t i = 0; i < 2; ++i)
  {
    for (const Order& leg : {executor->ocos[i].order1, executor->ocos[i].order2})
    {
      runner.onOrderEvent(fillOf(leg.id, kSymbol, Side::SELL, 1.0, 100.0));
      expected.push_back((i == 0 ? "first hears of " : "second hears of ") +
                         std::to_string(leg.id));
    }
  }
  EXPECT_EQ(journal.lines(), expected);
  EXPECT_EQ(runner.positionsOf(first)->getPosition(kSymbol), quantity(-2.0));
  EXPECT_EQ(runner.positionsOf(second)->getPosition(kSymbol), quantity(-2.0));
}

// The venue may fill the leg before the cancel gets there, and IOC and FOK
// pairs are never on record.
TEST(Runner, ALateFillOfASecondLegStillCountsForItsStrategy)
{
  int heardByOther = 0;
  HookedStrategy other(1);
  HookedStrategy strategy(2);
  other.whenOrder = [&](const OrderEvent&)
  { ++heardByOther; };
  Runner runner;
  runner.addStrategy(other);
  runner.addStrategy(strategy);
  const auto executor = std::make_shared<OcoExecutor>();
  runner.signals().setExecutor(executor);

  const OrderId id = orderIdOf(2, 1);
  const Signal oco = Signal::oco(kSymbol, Side::BUY, price(90.0), price(110.0), kOne, id);
  const std::vector<std::function<void()>> pairsOffTheRecord = {
      [&]
      { strategy.emit(oco); strategy.emit(Signal::cancel(id)); },
      [&]
      { strategy.emit(oco); runner.orderClosed(id); },
      [&]
      { strategy.emit(oco); runner.signals().setExecutor(nullptr); runner.signals().setExecutor(executor); },
      [&]
      { strategy.emit(Signal(oco).withTimeInForce(TimeInForce::IOC)); },
      [&]
      { strategy.emit(Signal(oco).withTimeInForce(TimeInForce::FOK)); },
  };
  for (size_t i = 0; i < pairsOffTheRecord.size(); ++i)
  {
    SCOPED_TRACE(i);
    pairsOffTheRecord[i]();
    ASSERT_EQ(executor->ocos.size(), i + 1);
    runner.onOrderEvent(fillOf(executor->ocos[i].order2.id, kSymbol, Side::BUY, 1.0, 110.0));
    EXPECT_EQ(runner.positionsOf(strategy)->getPosition(kSymbol),
              quantity(static_cast<double>(i + 1)));
  }
  EXPECT_EQ(heardByOther, 0);
}

TEST(Runner, AnOrderThatIsReportedClosedCanNoLongerBeModified)
{
  std::vector<std::string> refused;
  HookedStrategy strategy(1);
  Runner runner;
  runner.addStrategy(strategy);
  runner.signals().setRefusalHandler([&](const SignalRefusal& refusal)
                                     { refused.emplace_back(refusal.token); });
  runner.signals().setExecutor(std::make_shared<CountingExecutor>());
  const OrderId id = orderIdOf(1, 1);
  strategy.emit(Signal::limitBuy(kSymbol, price(100.0), kOne, id));
  strategy.emit(Signal::modify(id, price(101.0), kOne));
  EXPECT_TRUE(refused.empty());

  runner.orderClosed(id);
  strategy.emit(Signal::modify(id, price(102.0), kOne));
  EXPECT_EQ(refused, std::vector<std::string>{"unknown_order"});
}

// What is refused is not half attached either: it hears nothing, and the
// strategy whose ids it would have shared keeps its fills.
TEST(Runner, AStrategyThatWouldShareOrderIdsIsRefused)
{
  int heardByRefused = 0;
  HookedStrategy attached(1);
  HookedStrategy sameId(1);
  HookedStrategy hostsOwnId(kRunnerOrderIdSubscriber);
  sameId.whenStarted = [&]
  { ++heardByRefused; };
  sameId.whenTrade = [&](const TradeEvent&)
  { ++heardByRefused; };
  sameId.whenOrder = [&](const OrderEvent&)
  { ++heardByRefused; };
  Runner runner;
  runner.addStrategy(attached);

  EXPECT_THROW(runner.addStrategy(sameId), std::invalid_argument);
  EXPECT_THROW(runner.addStrategy(hostsOwnId), std::invalid_argument);

  EXPECT_EQ(runner.positionsOf(hostsOwnId), nullptr);
  runner.start();
  runner.onTrade(tradeAt(kSymbol, 100.0));
  runner.onOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 2.0, 100.0));
  runner.stop();
  EXPECT_EQ(heardByRefused, 0);
  EXPECT_EQ(runner.positionsOf(attached)->getPosition(kSymbol), quantity(2.0));
}

TEST(Runner, APositionIsSeededOnceAndOnlyForAnAttachedStrategy)
{
  HookedStrategy strategy(1);
  HookedStrategy stranger(2);
  Runner runner;
  runner.addStrategy(strategy);
  const auto seed = [&](const IStrategy& whose, SymbolId symbol, double position, double entry)
  { runner.seedPosition(whose, symbol, quantity(position), price(entry)); };

  EXPECT_THROW(seed(stranger, kSymbol, 1.0, 100.0), std::invalid_argument);

  seed(strategy, kSymbol, -2.0, 100.0);
  EXPECT_THROW(seed(strategy, kSymbol, 5.0, 90.0), std::invalid_argument);
  const auto positions = runner.positionsOf(strategy);
  ASSERT_NE(positions, nullptr);
  EXPECT_EQ(positions->getPosition(kSymbol), quantity(-2.0));
  EXPECT_EQ(positions->getAverageEntryPrice(kSymbol), price(100.0));

  constexpr SymbolId other = kSymbol + 1;
  runner.onOrderEvent(fillOf(orderIdOf(1, 1), other, Side::BUY, 1.0, 50.0));
  EXPECT_THROW(seed(strategy, other, 1.0, 50.0), std::invalid_argument)
      << "a fill was counted already";
  EXPECT_EQ(positions->getPosition(other), quantity(1.0));
}

TEST(Runner, ThePositionOfTheAccountTakesThePlaceOfTheOneHeld)
{
  struct Case
  {
    double held;
    double position;
    double entry;
    double expectedEntry;
  };
  for (const Case& c : std::vector<Case>{{2.0, 3.0, 120.0, 120.0},
                                         {2.0, 0.5, 120.0, 120.0},
                                         {2.0, 3.0, 0.0, 100.0},
                                         {-2.0, -0.5, 0.0, 100.0},
                                         {2.0, -3.0, 120.0, 120.0},
                                         {-2.0, 3.0, 120.0, 120.0},
                                         {2.0, -3.0, 0.0, 0.0},
                                         {0.0, 3.0, 120.0, 120.0},
                                         {0.0, -3.0, 0.0, 0.0},
                                         {2.0, 2.0, 120.0, 120.0}})
  {
    SCOPED_TRACE(testing::Message() << c.held << " -> " << c.position << " at " << c.entry);
    HookedStrategy strategy(1);
    int heard = 0;
    strategy.whenOrder = [&](const OrderEvent&)
    { ++heard; };
    Runner runner;
    runner.addStrategy(strategy);
    runner.seedPosition(strategy, kSymbol, quantity(c.held), price(100.0));
    runner.start();

    runner.correctPosition(strategy, kSymbol, quantity(c.position), price(c.entry));

    const auto positions = runner.positionsOf(strategy);
    EXPECT_EQ(positions->getPosition(kSymbol), quantity(c.position));
    EXPECT_EQ(positions->getAverageEntryPrice(kSymbol), price(c.expectedEntry));
    EXPECT_EQ(positions->getRealizedPnl(kSymbol), price(0.0));
    EXPECT_EQ(heard, 0);
  }
}

TEST(Runner, AStrategyIsToldOfAPositionOnceItHoldsIt)
{
  struct Told
  {
    SymbolId symbol;
    Quantity position;
    std::optional<Price> entry;

    bool operator==(const Told&) const = default;
  };
  std::vector<Told> told;
  HookedStrategy strategy(1);
  strategy.whenPositionSet = [&](SymbolId symbol, std::optional<Price> entry)
  { told.push_back({symbol, strategy.position(symbol), entry}); };
  Runner runner;
  runner.addStrategy(strategy);

  runner.seedPosition(strategy, kSymbol, quantity(2.0), price(100.0));
  runner.start();
  const auto correct = [&](double position, double entry)
  { runner.correctPosition(strategy, kSymbol, quantity(position), price(entry)); };
  correct(3.0, 120.0);
  // The side is the same, and the strategy knows its entry.
  correct(1.0, 0.0);
  correct(0.0, 0.0);
  correct(-1.0, 0.0);

  EXPECT_EQ(told, (std::vector<Told>{{kSymbol, quantity(2.0), price(100.0)},
                                     {kSymbol, quantity(3.0), price(120.0)},
                                     {kSymbol, quantity(1.0), std::nullopt},
                                     {kSymbol, quantity(0.0), price(0.0)},
                                     {kSymbol, quantity(-1.0), price(0.0)}}));
}

TEST(Runner, AfterACorrectionOfThePositionTheRealizedPnlIsWhatItWas)
{
  HookedStrategy strategy(1);
  Runner runner;
  runner.addStrategy(strategy);
  runner.start();
  runner.onOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 2.0, 100.0));
  runner.onOrderEvent(fillOf(orderIdOf(1, 2), kSymbol, Side::BUY, 1.0, 103.0));
  runner.onOrderEvent(fillOf(orderIdOf(1, 3), kSymbol, Side::SELL, 1.0, 110.0));
  const auto positions = runner.positionsOf(strategy);
  const Price realized = positions->getRealizedPnl(kSymbol);
  ASSERT_GT(realized, price(0.0));

  runner.correctPosition(strategy, kSymbol, quantity(0.0), price(0.0));
  EXPECT_EQ(positions->getPosition(kSymbol), quantity(0.0));
  EXPECT_EQ(positions->getRealizedPnl(kSymbol), realized);

  runner.onOrderEvent(fillOf(orderIdOf(1, 4), kSymbol, Side::BUY, 1.0, 120.0));
  EXPECT_EQ(positions->getPosition(kSymbol), quantity(1.0));
  EXPECT_EQ(positions->getAverageEntryPrice(kSymbol), price(120.0));
}

// The average entry of these two is cut to 0.00001234.
TEST(Runner, ACorrectionRealizesNothingWhenTheEntryIsNoWholeStep)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    HookedStrategy strategy(1);
    Runner runner;
    runner.addStrategy(strategy);
    runner.start();
    runner.onOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, side, 1e9, 0.00001234));
    runner.onOrderEvent(fillOf(orderIdOf(1, 2), kSymbol, side, 2e9, 0.00001235));

    runner.correctPosition(strategy, kSymbol, quantity(5e8), price(0.00001236));

    const auto positions = runner.positionsOf(strategy);
    EXPECT_EQ(positions->getRealizedPnl(kSymbol), price(0.0));
    EXPECT_EQ(positions->getPosition(kSymbol), quantity(5e8));
    EXPECT_EQ(positions->getAverageEntryPrice(kSymbol), price(0.00001236));
  }
}

class EntryReader : public Strategy
{
 public:
  EntryReader(SymbolId symbol, const SymbolRegistry& registry) : Strategy(1, symbol, registry) {}

  using Strategy::ctx;

  void start() override { entryAtStart = entry(); }

  std::optional<Price> entry() const { return ctx().entryPrice; }

  std::optional<Price> entryAtStart;
};

// What the strategy reads between two events, and what the next one leaves.
TEST(Runner, TheEntryOfAPositionThatWasSetIsKnownAtOnce)
{
  SymbolRegistry registry;
  const SymbolId symbol = registry.registerSymbol("TEST", "BTCUSDT");
  EntryReader strategy(symbol, registry);
  Runner runner;
  runner.addStrategy(strategy);
  runner.seedPosition(strategy, symbol, quantity(2.0), price(100.0));
  // It may hold what it does not trade.
  runner.seedPosition(strategy, symbol + 1, quantity(7.0), price(50.0));
  EXPECT_EQ(strategy.ctx(symbol + 1).entryPrice, std::nullopt);
  runner.start();
  EXPECT_EQ(strategy.entryAtStart, price(100.0));
  EXPECT_EQ(strategy.ctx().position, quantity(2.0));

  struct Step
  {
    double position;
    double entry;
    std::optional<Price> expectedEntry;
    uint32_t bars;
  };
  for (const Step& s : std::vector<Step>{{1.0, 120.0, price(120.0), 1},
                                         {3.0, 125.0, price(125.0), 2},
                                         {1.0, 0.0, price(125.0), 3},
                                         {4.0, 0.0, price(125.0), 4},
                                         {-1.0, 130.0, price(130.0), 1},
                                         {0.0, 0.0, std::nullopt, 0},
                                         {1.0, 90.0, price(90.0), 1}})
  {
    SCOPED_TRACE(testing::Message() << "to " << s.position << " at " << s.entry);
    runner.correctPosition(strategy, symbol, quantity(s.position), price(s.entry));
    EXPECT_EQ(strategy.entry(), s.expectedEntry);
    EXPECT_EQ(strategy.ctx().position, quantity(s.position));

    BarEvent bar{};
    bar.symbol = symbol;
    runner.onBar(bar);
    EXPECT_EQ(strategy.entry(), s.expectedEntry);
    EXPECT_EQ(strategy.ctx().barsInPosition, s.bars);
  }
}

// Bought at 100 and 130 and sold once, it has the entry 115. The tracker says
// 130: the first one was sold.
TEST(Runner, ACorrectionWithoutAnEntryKeepsTheOneTheStrategyReads)
{
  SymbolRegistry registry;
  const SymbolId symbol = registry.registerSymbol("TEST", "BTCUSDT");
  EntryReader strategy(symbol, registry);
  Runner runner;
  runner.addStrategy(strategy);
  runner.start();
  runner.onOrderEvent(fillOf(orderIdOf(1, 1), symbol, Side::BUY, 1.0, 100.0));
  runner.onOrderEvent(fillOf(orderIdOf(1, 2), symbol, Side::BUY, 1.0, 130.0));
  runner.onOrderEvent(fillOf(orderIdOf(1, 3), symbol, Side::SELL, 1.0, 140.0));
  ASSERT_EQ(strategy.entry(), price(115.0));

  runner.correctPosition(strategy, symbol, quantity(2.0), price(0.0));
  EXPECT_EQ(strategy.entry(), price(115.0));
}

TEST(Runner, ThePositionOfAStrategyThatIsNotAttachedIsNotCorrected)
{
  HookedStrategy attached(1);
  HookedStrategy namesake(1);
  Runner runner;
  runner.addStrategy(attached);
  EXPECT_THROW(runner.correctPosition(namesake, kSymbol, kOne, price(100.0)), std::invalid_argument);
  EXPECT_EQ(runner.positionsOf(attached)->getPosition(kSymbol), quantity(0.0));
}

// A strategy that was refused for its id shares the id with the one that is
// attached. Seeding it would move the other one's position.
TEST(Runner, AStrategyThatSharesAnIdWithTheAttachedOneHasNoPositionsHere)
{
  HookedStrategy attached(1);
  HookedStrategy namesake(1);
  Runner runner;
  runner.addStrategy(attached);

  EXPECT_EQ(runner.positionsOf(namesake).get(), nullptr);
  EXPECT_THROW(runner.seedPosition(namesake, kSymbol, kOne, price(100.0)), std::invalid_argument);
  EXPECT_EQ(runner.positionsOf(attached)->getPosition(kSymbol), quantity(0.0));
}

// A running host does not take a strategy: it would hear of the events that
// follow without having been started. A run is over once stop() has returned.
TEST(Runner, AStrategyIsNotTakenDuringARunAndIsStartedByTheNextOne)
{
  Journal heard;
  std::vector<std::string> threw;
  HookedStrategy late(2);
  late.whenStarted = [&]
  { heard.add("start"); };
  late.whenTrade = [&](const TradeEvent&)
  { heard.add("trade"); };
  late.whenStopped = [&]
  { heard.add("stop"); };

  Runner runner;
  const auto tryToAdd = [&](const std::string& from)
  {
    EXPECT_THROW(runner.addStrategy(late), std::logic_error) << from;
    EXPECT_EQ(runner.positionsOf(late), nullptr) << from;
    threw.push_back(from);
  };
  HookedStrategy first(1);
  first.whenStarted = [&]
  { tryToAdd("start"); };
  first.whenTrade = [&](const TradeEvent&)
  { tryToAdd("handler"); };
  first.whenStopped = [&]
  { tryToAdd("stop"); };

  ASSERT_NO_THROW(runner.addStrategy(first));
  runner.start();
  tryToAdd("host");
  runner.onTrade(tradeAt(kSymbol, 100.0));
  runner.stop();
  EXPECT_EQ(threw, (Lines{"start", "host", "handler", "stop"}));
  EXPECT_TRUE(heard.lines().empty());

  first.whenStarted = {};
  first.whenTrade = {};
  first.whenStopped = {};
  ASSERT_NO_THROW(runner.addStrategy(late));
  EXPECT_TRUE(heard.lines().empty()) << "added, not started yet";
  runner.start();
  runner.onTrade(tradeAt(kSymbol, 100.0));
  runner.stop();
  EXPECT_EQ(heard.lines(), (Lines{"start", "trade", "stop"}));
}

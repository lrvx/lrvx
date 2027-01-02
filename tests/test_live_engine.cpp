/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// LiveEngine: what may be added and when, what a stop and a destructor leave
// behind, and the book events it lends out.
//
// Every strategy of a started engine costs four threads, so no test starts one
// with more than two of them.

#include "lrvx/live/live_engine.h"

#include "lrvx/engine/engine_config.h"
#include "support/captured_log.h"
#include "support/live_host_parts.h"
#include "support/partial_executor.h"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <initializer_list>
#include <memory>
#include <memory_resource>
#include <optional>
#include <set>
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

using Book = pool::Handle<BookUpdateEvent>;

BarEvent barOf(SymbolId symbol)
{
  BarEvent event;
  event.symbol = symbol;
  return event;
}

void publishBookOf(LiveEngine& engine, SymbolId symbol)
{
  auto book = engine.acquireBook();
  ASSERT_TRUE(book.has_value());
  (*book)->update.symbol = symbol;
  (*book)->update.bids.push_back({Price::fromDouble(99.0), kOne});
  engine.publishBook(std::move(*book));
}

// Each publishes one event of a kind of market data.
const std::vector<std::function<void(LiveEngine&)>> kMarketData = {
    [](LiveEngine& engine)
    { engine.publishTrade(tradeAt(kSymbol, 100.0)); },
    [](LiveEngine& engine)
    { publishBookOf(engine, kSymbol); },
    [](LiveEngine& engine)
    { engine.publishBar(barOf(kSymbol)); },
};

void onMarketData(HookedStrategy& strategy, const std::function<void()>& call)
{
  strategy.whenTrade = [call](const TradeEvent&)
  { call(); };
  strategy.whenBook = [call](const BookUpdateEvent&)
  { call(); };
  strategy.whenBar = [call](const BarEvent&)
  { call(); };
}

// Stops the engine on another thread. Returns once that is under way: with a
// callback held open, a drain returns only because the engine runs no more.
std::future<void> beginStop(LiveEngine& engine)
{
  auto stopped = std::async(std::launch::async, [&engine]
                            { engine.stop(); });
  engine.drain();
  return stopped;
}

// The thread of a stop that does not return cannot be joined, so the program
// ends there.
void expectReturns(std::future<void>& stop)
{
  if (stop.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
  {
    std::fputs("LiveEngine::stop() did not return\n", stderr);
    std::_Exit(1);
  }
  stop.get();
}

// Writes every event the strategy hears of into the journal.
void journalEvents(HookedStrategy& strategy, Journal& journal)
{
  strategy.whenTrade = [&journal](const TradeEvent&)
  { journal.add("trade"); };
  strategy.whenBook = [&journal](const BookUpdateEvent&)
  { journal.add("book"); };
  strategy.whenBar = [&journal](const BarEvent&)
  { journal.add("bar"); };
  strategy.whenOrder = [&journal](const OrderEvent&)
  { journal.add("order event"); };
}

void fillEveryField(BookUpdateEvent& event)
{
  event.update.symbol = kSymbol;
  event.update.instrument = InstrumentType::Option;
  event.update.type = BookUpdateType::TOP_OF_BOOK;
  event.update.bids.push_back({Price::fromDouble(99.0), kOne});
  event.update.asks.push_back({Price::fromDouble(101.0), kOne});
  event.update.exchangeTsNs = UnixNanos::fromRaw(1);
  event.update.systemTsNs = UnixNanos::fromRaw(2);
  event.update.strike = Price::fromDouble(100.0);
  event.update.expiry = TimePoint{} + std::chrono::hours(1);
  event.update.optionType = OptionType::PUT;
  event.seq = 3;
  event.prevSeq = 4;
  event.tickSequence = 5;
  event.recvNs = MonoNanos::fromRaw(6);
  event.publishTsNs = MonoNanos::fromRaw(7);
  event.sourceExchange = 8;
}

void expectEmpty(const BookUpdateEvent& event)
{
  const BookUpdateEvent fresh(std::pmr::get_default_resource());
  EXPECT_EQ(event.update.symbol, fresh.update.symbol);
  EXPECT_EQ(event.update.instrument, fresh.update.instrument);
  EXPECT_EQ(event.update.type, fresh.update.type);
  EXPECT_TRUE(event.update.bids.empty());
  EXPECT_TRUE(event.update.asks.empty());
  EXPECT_EQ(event.update.exchangeTsNs.raw(), fresh.update.exchangeTsNs.raw());
  EXPECT_EQ(event.update.systemTsNs.raw(), fresh.update.systemTsNs.raw());
  EXPECT_FALSE(event.update.strike.has_value());
  EXPECT_FALSE(event.update.expiry.has_value());
  EXPECT_FALSE(event.update.optionType.has_value());
  EXPECT_EQ(event.seq, fresh.seq);
  EXPECT_EQ(event.prevSeq, fresh.prevSeq);
  EXPECT_EQ(event.tickSequence, fresh.tickSequence);
  EXPECT_EQ(event.recvNs.raw(), fresh.recvNs.raw());
  EXPECT_EQ(event.publishTsNs.raw(), fresh.publishTsNs.raw());
  EXPECT_EQ(event.sourceExchange, fresh.sourceExchange);
}

}  // namespace

// The refused strategy is not half attached: the engine that refused it takes
// it once it is stopped.
TEST(LiveEngine, AStrategyIsNotTakenWhileItRunsAndIsTakenOnceItIsStopped)
{
  Journal heardFirst;
  Journal heardLate;
  HookedStrategy first(1);
  HookedStrategy late(2);
  journalEvents(first, heardFirst);
  journalEvents(late, heardLate);
  late.whenStarted = [&]
  { heardLate.add("start"); };
  late.whenStopped = [&]
  { heardLate.add("stop"); };
  const auto feed = [](LiveEngine& engine)
  {
    engine.publishTrade(tradeAt(kSymbol, 100.0));
    publishBookOf(engine, kSymbol);
    engine.publishBar(barOf(kSymbol));
    // No attached strategy issued it, so all of them hear of it.
    engine.reportOrderEvent(fillOf(orderIdOf(9, 1), kSymbol, Side::BUY, 1.0, 100.0));
    engine.drain();
  };

  LiveEngine engine;
  engine.addStrategy(first);
  engine.start();
  EXPECT_THROW(engine.addStrategy(late), std::logic_error);
  EXPECT_EQ(engine.positionsOf(late), nullptr);
  feed(engine);
  engine.stop();
  EXPECT_EQ(heardFirst.lines().size(), 4u);
  EXPECT_TRUE(heardLate.lines().empty());

  ASSERT_NO_THROW(engine.addStrategy(late));
  engine.start();
  feed(engine);
  engine.stop();
  EXPECT_EQ(heardFirst.lines().size(), 8u);
  for (const char* line : {"start", "trade", "book", "bar", "order event", "stop"})
  {
    EXPECT_EQ(heardLate.count(line), 1u) << line;
  }
}

TEST(LiveEngine, AStrategyWithTheIdOfAnAttachedOneIsRefusedAndHearsNothing)
{
  Journal heardFirst;
  Journal heardTwin;
  Journal heardNext;
  HookedStrategy first(7);
  HookedStrategy twin(7);
  HookedStrategy next(8);
  journalEvents(first, heardFirst);
  journalEvents(twin, heardTwin);
  journalEvents(next, heardNext);
  LiveEngine engine;
  engine.addStrategy(first);

  try
  {
    engine.addStrategy(twin);
    ADD_FAILURE() << "the two would issue the same order ids";
  }
  catch (const std::invalid_argument& error)
  {
    EXPECT_NE(std::string(error.what()).find("subscriber id 7"), std::string::npos) << error.what();
  }
  engine.addStrategy(next);
  engine.start();
  for (const auto& publish : kMarketData)
  {
    publish(engine);
  }
  engine.reportOrderEvent(fillOf(orderIdOf(7, 1), kSymbol, Side::BUY, 1.0, 100.0));
  engine.reportOrderEvent(fillOf(orderIdOf(8, 1), kSymbol, Side::BUY, 1.0, 100.0));
  engine.drain();
  engine.stop();

  EXPECT_TRUE(heardTwin.lines().empty());
  for (const Journal* heard : {&heardFirst, &heardNext})
  {
    for (const char* line : {"trade", "book", "bar", "order event"})
    {
      EXPECT_EQ(heard->count(line), 1u) << line;
    }
  }
}

TEST(LiveEngine, AStrategyAddedLaterFindsTheOrdersOnRecordUntilTheExecutorIsReplaced)
{
  const CapturedLog log;
  const std::initializer_list<ExecutorCall> calls = {ExecutorCall::Replace};
  const auto executor = std::make_shared<PartialExecutor>(calls);
  const auto replacing = std::make_shared<PartialExecutor>(calls);
  const OrderId id = orderIdOf(1, 1);
  HookedStrategy placer(1);
  HookedStrategy late(2);
  LiveEngine engine;
  engine.signals().setExecutor(executor);
  engine.addStrategy(placer);
  placer.emit(Signal::limitSell(kSymbol, Price::fromDouble(101.0), kOne, id));

  engine.addStrategy(late);
  late.emit(Signal::modify(id, Price::fromDouble(102.0), kOne));
  ASSERT_EQ(executor->replacements.size(), 1u);
  EXPECT_EQ(executor->replacements[0].id, id);
  EXPECT_EQ(executor->replacements[0].symbol, kSymbol);
  EXPECT_EQ(executor->replacements[0].side, Side::SELL);
  EXPECT_TRUE(log.warnings().empty());

  engine.signals().setExecutor(replacing);
  late.emit(Signal::modify(id, Price::fromDouble(103.0), kOne));
  EXPECT_TRUE(replacing->asked.empty()) << "it never had that order";
  EXPECT_EQ(CapturedLog::mentioning(log.warnings(), "[unknown_order]"), 1u);
}

// Not started: that would take four threads for each of them.
TEST(LiveEngine, AStrategyTheBusesHaveNoRoomForIsRefused)
{
  std::vector<std::unique_ptr<HookedStrategy>> strategies;
  LiveEngine engine;
  for (size_t i = 0; i < config::DEFAULT_EVENTBUS_MAX_CONSUMERS; ++i)
  {
    strategies.push_back(std::make_unique<HookedStrategy>(i + 1));
    ASSERT_NO_THROW(engine.addStrategy(*strategies.back())) << "strategy " << i + 1;
  }
  HookedStrategy oneTooMany(config::DEFAULT_EVENTBUS_MAX_CONSUMERS + 1);

  EXPECT_THROW(engine.addStrategy(oneTooMany), std::logic_error);

  EXPECT_EQ(engine.positionsOf(oneTooMany), nullptr);
  EXPECT_NE(engine.positionsOf(*strategies.back()), nullptr);
}

TEST(LiveEngine, StartsTheExecutorTheRecorderAndTheStrategiesAndStopsThemInReverse)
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
  strategy.whenOrder = [&](const OrderEvent&)
  { journal.add("order event"); };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.setMarketDataRecorder(std::make_shared<JournalRecorder>(journal));
  engine.signals().setExecutor(std::make_shared<JournalExecutor>(journal));

  engine.start();
  engine.reportOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 100.0));
  engine.stop();

  EXPECT_EQ(journal.lines(),
            (Lines{"executor start", "recorder start", "strategy start",
                   "order " + std::to_string(orderIdOf(1, 1)), "order event", "strategy stop",
                   "order " + std::to_string(orderIdOf(1, 2)), "recorder stop",
                   "executor stop"}))
      << "the buses stop, and deliver what was reported, before any part does";
}

// The stop() of another thread returns while the first is still in the
// strategy's.
TEST(LiveEngine, ASecondStartOrStopInARowChangesNothing)
{
  HeldCall stopping;
  LiveEngine engine;
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenStarted = [&]
  { journal.add("strategy start"); };
  strategy.whenStopped = [&]
  {
    journal.add("strategy stop");
    if (journal.count("strategy stop") == 1)
    {
      stopping.hold();
    }
  };
  engine.addStrategy(strategy);

  engine.stop();
  EXPECT_EQ(journal.lines(), Lines{});
  engine.start();
  engine.start();
  EXPECT_EQ(journal.lines(), Lines{"strategy start"});
  std::thread first([&]
                    { engine.stop(); });
  stopping.waitUntilEntered();
  engine.stop();
  stopping.release();
  first.join();
  engine.stop();
  EXPECT_EQ(journal.lines(), (Lines{"strategy start", "strategy stop"}));
  engine.start();
  engine.stop();
  EXPECT_EQ(journal.lines(),
            (Lines{"strategy start", "strategy stop", "strategy start", "strategy stop"}));
}

// The executor starts first of the parts, and what it publishes from its
// start() is already read.
TEST(LiveEngine, TheBusesRunBeforeThePartsStart)
{
  Journal journal;
  std::promise<void> heard;
  auto reachedStrategy = heard.get_future();
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  { heard.set_value(); };
  LiveEngine engine;
  engine.addStrategy(strategy);
  const auto executor = std::make_shared<JournalExecutor>(journal);
  std::future_status status{};
  executor->whenStarted = [&]
  {
    engine.publishTrade(tradeAt(kSymbol, 100.0));
    // As long as it takes: the limit is for an engine that fails the test.
    status = reachedStrategy.wait_for(std::chrono::seconds(30));
  };
  engine.signals().setExecutor(executor);

  engine.start();
  engine.stop();

  EXPECT_EQ(status, std::future_status::ready);
}

// Market data a stop leaves in the queue is dropped with the run: the next run
// begins with what is published in it.
TEST(LiveEngine, ARestartedEngineDeliversEverythingPublishedInItsNewRunAndNothingOlder)
{
  constexpr int kLeftOver = 1000;
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent& event)
  { journal.add(event.trade.price == Price::fromDouble(200.0) ? "new trade" : "old trade"); };
  strategy.whenBook = [&](const BookUpdateEvent& event)
  { journal.add("book of " + std::to_string(event.update.symbol)); };
  strategy.whenBar = [&](const BarEvent& event)
  { journal.add("bar of " + std::to_string(event.symbol)); };
  strategy.whenOrder = [&](const OrderEvent&)
  { journal.add("order event"); };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.start();
  for (int i = 0; i < kLeftOver; ++i)
  {
    engine.publishTrade(tradeAt(kSymbol, 100.0));
    publishBookOf(engine, 1);
    engine.publishBar(barOf(1));
  }
  engine.stop();

  const size_t firstRun = journal.lines().size();
  engine.start();
  engine.publishTrade(tradeAt(kSymbol, 200.0));
  publishBookOf(engine, 2);
  engine.publishBar(barOf(2));
  engine.reportOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 200.0));
  engine.drain();
  engine.stop();

  const Lines all = journal.lines();
  const std::multiset<std::string> secondRun(
      all.begin() + static_cast<std::ptrdiff_t>(firstRun), all.end());
  EXPECT_EQ(secondRun, (std::multiset<std::string>{"new trade", "book of 2", "bar of 2", "order event"}));
}

// The strategy is held inside its first trade while the rest is queued, and is
// let go just before the engine goes, so the destructor finds work on every bus.
TEST(LiveEngine, DestroyedWhileItRunsItDeliversTheReportedOrderEventsAndStopsAllButTheStrategies)
{
  constexpr int kQueued = 500;
  HeldCall firstTrade;
  std::atomic<int> trades{0};
  std::atomic<int> stops{0};
  std::vector<OrderId> reported;
  std::vector<OrderId> heard;
  Journal journal;
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  {
    if (trades.fetch_add(1) == 0)
    {
      firstTrade.hold();
    }
  };
  strategy.whenOrder = [&](const OrderEvent& event)
  {
    heard.push_back(event.order.id);
    if (heard.size() == kQueued)
    {
      journal.add("last order event");
    }
  };
  strategy.whenStopped = [&]
  { ++stops; };
  auto engine = std::make_unique<LiveEngine>();
  engine->addStrategy(strategy);
  engine->setMarketDataRecorder(std::make_shared<JournalRecorder>(journal));
  engine->signals().setExecutor(std::make_shared<JournalExecutor>(journal));
  engine->start();
  engine->publishTrade(tradeAt(kSymbol, 100.0));
  firstTrade.waitUntilEntered();
  for (int i = 1; i <= kQueued; ++i)
  {
    engine->publishTrade(tradeAt(kSymbol, 100.0));
    publishBookOf(*engine, kSymbol);
    engine->publishBar(barOf(kSymbol));
    reported.push_back(orderIdOf(1, static_cast<uint64_t>(i)));
    engine->reportOrderEvent(fillOf(reported.back(), kSymbol, Side::BUY, 1.0, 100.0));
  }

  firstTrade.release();
  engine.reset();

  EXPECT_EQ(heard, reported);
  EXPECT_EQ(stops.load(), 0);
  EXPECT_EQ(journal.lines(), (Lines{"executor start", "recorder start", "last order event",
                                    "recorder stop", "executor stop"}));
}

TEST(LiveEngine, AnOrderEventGoesToTheStrategyThatIssuedTheOrderAndAForeignOneToAll)
{
  Journal heardFirst;
  Journal heardSecond;
  HookedStrategy first(1);
  HookedStrategy second(2);
  const auto watch = [](HookedStrategy& strategy, Journal& journal)
  {
    strategy.whenOrder = [&](const OrderEvent& event)
    {
      journal.add(std::to_string(event.order.id) + " holding " +
                  std::to_string(static_cast<int>(strategy.position(kSymbol).toDouble())));
    };
  };
  watch(first, heardFirst);
  watch(second, heardSecond);
  LiveEngine engine;
  engine.addStrategy(first);
  engine.addStrategy(second);
  engine.start();
  const OrderId own = orderIdOf(2, 1);
  const OrderId foreign = orderIdOf(9, 1);
  engine.reportOrderEvent(fillOf(own, kSymbol, Side::BUY, 3.0, 100.0));
  engine.reportOrderEvent(fillOf(foreign, kSymbol, Side::BUY, 5.0, 100.0));
  engine.stop();

  EXPECT_EQ(heardFirst.lines(), (Lines{std::to_string(foreign) + " holding 0"}));
  EXPECT_EQ(heardSecond.lines(), (Lines{std::to_string(own) + " holding 3",
                                        std::to_string(foreign) + " holding 3"}));
}

// One callback is held while an order event is reported behind it. The other
// strategy is told of a hundred events after that one, each on its way only
// when the last has arrived: by then the first would have arrived as well.
TEST(LiveEngine, AnOrderEventWaitsForTheMarketDataPublishedBeforeIt)
{
  for (size_t kind = 0; kind < kMarketData.size(); ++kind)
  {
    SCOPED_TRACE(kind);
    HeldCall marketData;
    Journal journal;
    HookedStrategy held(1);
    onMarketData(held, [&]
                 {
                   marketData.hold();
                   journal.add("market data"); });
    held.whenOrder = [&](const OrderEvent&)
    { journal.add("order event"); };
    HookedStrategy other(2);
    std::vector<std::promise<void>> arrivals(100);
    size_t arrived = 0;
    other.whenOrder = [&](const OrderEvent&)
    { arrivals[arrived++].set_value(); };
    LiveEngine engine;
    engine.addStrategy(held);
    engine.addStrategy(other);
    engine.start();

    kMarketData[kind](engine);
    marketData.waitUntilEntered();
    engine.reportOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 100.0));
    for (size_t i = 0; i < arrivals.size(); ++i)
    {
      engine.reportOrderEvent(fillOf(orderIdOf(2, i + 1), kSymbol, Side::BUY, 1.0, 100.0));
      arrivals[i].get_future().wait();
    }
    marketData.release();
    engine.stop();

    EXPECT_EQ(journal.lines(), (Lines{"market data", "order event"}));
  }
}

// The order event is delivered by the stop, and so is the market data it was
// reported after, which a stop would otherwise drop.
TEST(LiveEngine, AStopDeliversTheMarketDataAheadOfAReportedOrderEvent)
{
  constexpr int kQueued = 2000;
  for (size_t kind = 0; kind < kMarketData.size(); ++kind)
  {
    SCOPED_TRACE(kind);
    HeldCall firstCall;
    int calls = 0;
    Journal journal;
    HookedStrategy strategy(1);
    onMarketData(strategy, [&]
                 {
                   if (++calls == 1)
                   {
                     firstCall.hold();
                   }
                   journal.add("market data"); });
    strategy.whenOrder = [&](const OrderEvent&)
    { journal.add("order event"); };
    LiveEngine engine;
    engine.addStrategy(strategy);
    engine.start();
    for (int i = 0; i < kQueued; ++i)
    {
      kMarketData[kind](engine);
    }
    firstCall.waitUntilEntered();
    engine.reportOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 100.0));

    firstCall.release();
    engine.stop();

    EXPECT_EQ(journal.count("market data"), static_cast<size_t>(kQueued));
    EXPECT_EQ(journal.lines().back(), "order event");
  }
}

// The first strategy has nothing to do. It is still not told to stop before
// the callback of the second one returns.
TEST(LiveEngine, NoStrategyIsStoppedWhileAnotherIsStillInACallback)
{
  for (size_t kind = 0; kind < kMarketData.size(); ++kind)
  {
    SCOPED_TRACE(kind);
    HeldCall call;
    Journal journal;
    std::promise<void> firstStops;
    auto firstStopped = firstStops.get_future();
    HookedStrategy first(1);
    HookedStrategy second(2);
    first.whenStopped = [&]
    {
      journal.add("first stops");
      firstStops.set_value();
    };
    second.whenStopped = [&]
    { journal.add("second stops"); };
    onMarketData(second, [&]
                 {
                   call.hold();
                   journal.add("callback of the second returns"); });
    LiveEngine engine;
    engine.addStrategy(first);
    engine.addStrategy(second);
    engine.start();
    kMarketData[kind](engine);
    call.waitUntilEntered();

    auto stop = beginStop(engine);
    // Time for a stop that comes too early to be seen.
    EXPECT_EQ(firstStopped.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    call.release();
    expectReturns(stop);

    EXPECT_EQ(journal.lines(),
              (Lines{"callback of the second returns", "first stops", "second stops"}));
  }
}

TEST(LiveEngine, PartsReplacedWhileAStopWaitsForACallbackAreEachStartedAndStoppedOnce)
{
  HeldCall call;
  Journal replaced;
  Journal replacing;
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  { call.hold(); };
  {
    LiveEngine engine;
    engine.addStrategy(strategy);
    engine.signals().setExecutor(std::make_shared<JournalExecutor>(replaced));
    engine.setMarketDataRecorder(std::make_shared<JournalRecorder>(replaced));
    engine.start();
    engine.publishTrade(tradeAt(kSymbol, 100.0));
    call.waitUntilEntered();

    auto stop = beginStop(engine);
    engine.signals().setExecutor(std::make_shared<JournalExecutor>(replacing));
    engine.setMarketDataRecorder(std::make_shared<JournalRecorder>(replacing));
    EXPECT_EQ(replacing.lines(), (Lines{"executor start", "recorder start"}))
        << "the callback in progress may still send an order";
    call.release();
    expectReturns(stop);
  }

  EXPECT_EQ(replaced.lines(),
            (Lines{"executor start", "recorder start", "executor stop", "recorder stop"}));
  EXPECT_EQ(replacing.lines(),
            (Lines{"executor start", "recorder start", "recorder stop", "executor stop"}));
}

// The first stop waits for the callback in progress. The second one returns at
// once and ends no bus: the trades ahead of the order event still arrive.
TEST(LiveEngine, AStopDuringAnotherOneDropsNoTradeAheadOfAnOrderEvent)
{
  constexpr size_t kQueued = config::DEFAULT_EVENTBUS_CAPACITY;
  HeldCall firstTrade;
  std::atomic<size_t> trades{0};
  std::vector<size_t> tradesBeforeOrderEvent;
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  {
    if (++trades == 1)
    {
      firstTrade.hold();
    }
  };
  strategy.whenOrder = [&](const OrderEvent&)
  { tradesBeforeOrderEvent.push_back(trades.load()); };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.start();
  for (size_t i = 0; i < kQueued; ++i)
  {
    engine.publishTrade(tradeAt(kSymbol, 100.0));
  }
  firstTrade.waitUntilEntered();
  engine.reportOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 100.0));

  auto firstStop = beginStop(engine);
  auto secondStop = std::async(std::launch::async, [&]
                               { engine.stop(); });
  expectReturns(secondStop);
  EXPECT_EQ(trades.load(), 1u);
  firstTrade.release();
  expectReturns(firstStop);

  EXPECT_EQ(tradesBeforeOrderEvent, std::vector<size_t>{kQueued});
}

// The stop waits for the callback in progress, so the consumer threads of its
// run are still there: a start then would share the buses with them.
TEST(LiveEngine, AStartWhileAStopWaitsForACallbackIsRefusedAndTheNextRunDeliversAll)
{
  constexpr size_t kTrades = 10;
  HeldCall firstTrade;
  std::atomic<size_t> trades{0};
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  {
    if (++trades == 1)
    {
      firstTrade.hold();
    }
  };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.start();
  engine.publishTrade(tradeAt(kSymbol, 100.0));
  firstTrade.waitUntilEntered();

  auto stop = beginStop(engine);
  EXPECT_THROW(engine.start(), std::logic_error);
  firstTrade.release();
  expectReturns(stop);

  engine.start();
  for (size_t i = 0; i < kTrades; ++i)
  {
    engine.publishTrade(tradeAt(kSymbol, 100.0));
  }
  engine.drain();
  EXPECT_EQ(trades.load(), 1 + kTrades);
  engine.stop();
}

TEST(LiveEngine, AnOrderEventIsHandledOnTheReportingThreadWhileTheEngineDoesNotRun)
{
  std::vector<std::thread::id> threads;
  HookedStrategy strategy(1);
  strategy.whenOrder = [&](const OrderEvent&)
  { threads.push_back(std::this_thread::get_id()); };
  LiveEngine engine;
  engine.addStrategy(strategy);
  const auto report = [&](uint64_t n)
  { engine.reportOrderEvent(fillOf(orderIdOf(1, n), kSymbol, Side::BUY, 1.0, 100.0)); };

  report(1);
  engine.start();
  report(2);
  engine.stop();
  report(3);

  ASSERT_EQ(threads.size(), 3u);
  EXPECT_EQ(threads[0], std::this_thread::get_id());
  EXPECT_NE(threads[1], std::this_thread::get_id());
  EXPECT_EQ(threads[2], std::this_thread::get_id());
  EXPECT_EQ(engine.positionsOf(strategy)->getPosition(kSymbol), Quantity::fromDouble(3.0));
}

// The strategy is still busy with a trade and has not heard of the fill.
TEST(LiveEngine, AFillCountsAgainstItsOrderAsSoonAsItIsReported)
{
  HeldCall trade;
  int asked = 0;
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  { trade.hold(); };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.signals().setRiskManager([&](const Signal&)
                                  { ++asked; return true; });
  const OrderId id = orderIdOf(1, 1);
  const Price price = Price::fromDouble(100.0);
  strategy.emit(Signal::limitBuy(kSymbol, price, Quantity::fromDouble(3.0), id));
  ASSERT_EQ(asked, 1);
  engine.start();
  engine.publishTrade(tradeAt(kSymbol, 100.0));
  trade.waitUntilEntered();

  engine.reportOrderEvent(fillOf(id, kSymbol, Side::BUY, 1.0, 100.0));
  strategy.emit(Signal::modify(id, price, Quantity::fromDouble(2.5)));
  EXPECT_EQ(asked, 2) << "more than the 2.0 that are left";
  trade.release();
  engine.stop();
}

TEST(LiveEngine, TheRecorderSeesTradesAndBooksOnTheThreadThatPublishesThem)
{
  class SeeingRecorder : public IMarketDataRecorder
  {
   public:
    void onTrade(const TradeEvent& event, UnixNanos) override { see("trade", event.trade.symbol); }
    void onBookUpdate(const BookUpdateEvent& event, UnixNanos) override { see("book", event.update.symbol); }

    Lines seen;
    std::set<std::thread::id> threads;

   private:
    void see(const std::string& what, SymbolId symbol)
    {
      seen.push_back(what + " of " + std::to_string(symbol));
      threads.insert(std::this_thread::get_id());
    }
  };

  const auto recorder = std::make_shared<SeeingRecorder>();
  LiveEngine engine;
  engine.setMarketDataRecorder(recorder);
  engine.start();
  engine.publishTrade(tradeAt(1, 100.0));
  publishBookOf(engine, 2);
  engine.publishBar(barOf(3));
  engine.stop();

  EXPECT_EQ(recorder->seen, (Lines{"trade of 1", "book of 2"}));
  EXPECT_EQ(recorder->threads, std::set<std::thread::id>{std::this_thread::get_id()});
}

TEST(LiveEngine, TheRecorderIsToldWhenEachEventWasPublished)
{
  const auto recorder = std::make_shared<ReceiptRecorder>();
  LiveEngine engine;
  engine.setMarketDataRecorder(recorder);
  engine.start();
  std::vector<UnixNanos> clock{nowUnixNanos()};
  engine.publishTrade(tradeAt(1, 100.0));
  clock.push_back(nowUnixNanos());
  publishBookOf(engine, 2);
  clock.push_back(nowUnixNanos());
  engine.stop();

  const auto received = recorder->received();
  ASSERT_EQ(received.size(), 2u);
  for (size_t i = 0; i < 2; ++i)
  {
    EXPECT_GE(received[i], clock[i]);
    EXPECT_LE(received[i], clock[i + 1]);
  }
}

// The strategy holds the first trade until the bus is full and the publisher
// waits for room with one more.
TEST(LiveEngine, AWaitForRoomOnTheBusIsNotPartOfTheReceiveTime)
{
  constexpr size_t kTrades = config::DEFAULT_EVENTBUS_CAPACITY * 2;
  HeldCall first;
  std::atomic<bool> held{false};
  HookedStrategy strategy(1);
  strategy.whenTrade = [&](const TradeEvent&)
  {
    if (!held.exchange(true))
    {
      first.hold();
    }
  };
  const auto recorder = std::make_shared<ReceiptRecorder>();
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.setMarketDataRecorder(recorder);
  engine.start();

  std::atomic<size_t> begun{0};
  std::thread feed([&]
                   {
    for (size_t i = 0; i < kTrades; ++i)
    {
      ++begun;
      engine.publishTrade(tradeAt(kSymbol, 100.0));
    } });
  first.waitUntilEntered();
  for (size_t last = 0; last != begun.load() || last < config::DEFAULT_EVENTBUS_CAPACITY;)
  {
    last = begun.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  const size_t waiting = begun.load();
  const UnixNanos released = nowUnixNanos();
  first.release();
  feed.join();
  engine.stop();

  ASSERT_LT(waiting, kTrades) << "the bus never was full";
  const auto received = recorder->received();
  ASSERT_EQ(received.size(), kTrades);
  EXPECT_LE(received[waiting - 1], released);
  EXPECT_GE(received[waiting], released);
}

// Each callback publishes what the next one is called with, so there is always
// one more event on its way until the last. A drain that takes one look at the
// buses returns early only now and then, hence the many rounds and threads.
TEST(LiveEngine, ADrainWaitsForWhatTheCallbacksPublishInTurn)
{
  constexpr int kThreads = 4;
  constexpr int kRounds = 5000;
  constexpr int kCallsPerRound = 6;
  std::atomic<int> calls{0};
  std::atomic<int> early{0};
  HookedStrategy strategy(1);
  LiveEngine engine;
  strategy.whenTrade = [&](const TradeEvent&)
  {
    if (++calls % kCallsPerRound != 0)
    {
      engine.reportOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 100.0));
    }
  };
  strategy.whenOrder = [&](const OrderEvent&)
  {
    if (++calls % kCallsPerRound != 0)
    {
      engine.publishTrade(tradeAt(kSymbol, 100.0));
    }
  };
  engine.addStrategy(strategy);
  engine.start();

  std::barrier nextRound(kThreads, [&]() noexcept
                         { engine.publishTrade(tradeAt(kSymbol, 100.0)); });
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i)
  {
    threads.emplace_back(
        [&]
        {
          for (int round = 1; round <= kRounds; ++round)
          {
            nextRound.arrive_and_wait();
            engine.drain();
            early += calls.load() != round * kCallsPerRound;
          }
        });
  }
  for (std::thread& thread : threads)
  {
    thread.join();
  }
  engine.stop();

  EXPECT_EQ(early.load(), 0);
}

// A callback that throws ends the thread it was called on: its bus is handed
// to the strategy no more, and neither a drain nor an order event waits for it.
TEST(LiveEngine, ABusWhoseCallbackThrewIsNotWaitedFor)
{
  const CapturedLog log;
  int heard = 0;
  HookedStrategy strategy(1);
  strategy.whenTrade = [](const TradeEvent&)
  { throw std::runtime_error("bad trade"); };
  strategy.whenOrder = [&](const OrderEvent&)
  { ++heard; };
  LiveEngine engine;
  engine.addStrategy(strategy);
  engine.start();

  engine.publishTrade(tradeAt(kSymbol, 100.0));
  engine.reportOrderEvent(fillOf(orderIdOf(1, 1), kSymbol, Side::BUY, 1.0, 100.0));
  engine.drain();
  engine.stop();

  EXPECT_EQ(heard, 1);
  EXPECT_EQ(log.errors().size(), 1u);
}

// Every event of the pool is filled and given back, so whichever the engine
// lends next has been used.
TEST(LiveEngine, ABookEventIsLentEmptyAndNoneIsLentOnceAllAreHeld)
{
  LiveEngine engine;
  const auto takeAll = [&engine]
  {
    std::vector<Book> held;
    while (auto book = engine.acquireBook())
    {
      held.push_back(std::move(*book));
    }
    return held;
  };

  size_t lent = 0;
  {
    const std::vector<Book> all = takeAll();
    lent = all.size();
    ASSERT_GT(lent, 0u);
    for (const Book& book : all)
    {
      fillEveryField(*book);
    }
    EXPECT_FALSE(engine.acquireBook().has_value());
  }

  const std::vector<Book> again = takeAll();
  EXPECT_EQ(again.size(), lent) << "an event that was given back is lent again";
  for (const Book& book : again)
  {
    expectEmpty(*book);
    if (testing::Test::HasFailure())
    {
      break;
    }
  }
}

TEST(LiveEngine, AnObserverSeesTheSignalsOfItsOwnStrategyOnTheThreadThatEmits)
{
  struct Watched
  {
    explicit Watched(SubscriberId id) : strategy(id) {}

    HookedStrategy strategy;
    std::thread::id emitter;
    std::vector<OrderId> seen;
    bool seenElsewhere = false;
  };
  Watched first(1);
  Watched second(2);
  LiveEngine engine;
  for (Watched* watched : {&first, &second})
  {
    watched->strategy.whenTrade = [watched](const TradeEvent& event)
    {
      watched->emitter = std::this_thread::get_id();
      const auto n = static_cast<uint64_t>(event.trade.price.toDouble());
      watched->strategy.emit(
          Signal::marketBuy(event.trade.symbol, kOne, orderIdOf(watched->strategy.id(), n)));
    };
    engine.addStrategy(watched->strategy, [watched](const Signal& signal)
                       {
                         watched->seen.push_back(signal.orderId);
                         watched->seenElsewhere |= std::this_thread::get_id() != watched->emitter; });
  }

  engine.start();
  engine.publishTrade(tradeAt(kSymbol, 1.0));
  engine.publishTrade(tradeAt(kSymbol, 2.0));
  engine.drain();
  engine.stop();

  for (const Watched* watched : {&first, &second})
  {
    const SubscriberId id = watched->strategy.id();
    SCOPED_TRACE("strategy " + std::to_string(id));
    EXPECT_EQ(watched->seen, (std::vector<OrderId>{orderIdOf(id, 1), orderIdOf(id, 2)}));
    EXPECT_FALSE(watched->seenElsewhere);
    EXPECT_NE(watched->emitter, std::this_thread::get_id());
  }
}

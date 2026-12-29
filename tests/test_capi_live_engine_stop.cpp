/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// lrvx_live_engine_stop: on_stop is the last callback of a run and never
// overlaps another one, and an order event queued before the stop is still
// delivered. Market data that is still queued may be dropped.

#include "lrvx/capi/lrvx_capi.h"
#include "lrvx/common.h"
#include "lrvx/execution/events/order_event.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <iterator>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace
{

// How long a wait may last before the test fails.
constexpr auto kLimit = std::chrono::seconds(30);
// How long a callback that must not come is given to come.
constexpr auto kGrace = std::chrono::milliseconds(100);
// Fits in a bus (4096), so publishing never waits for a held consumer.
constexpr int kBacklog = 2000;

enum class Call : char
{
  START = '+',
  TRADE = 't',
  BOOK = 'b',
  BAR = 'r',
  FILL = 'f',
  SUBMIT = 'x',
  STOP = 's',
};

enum Who : int
{
  FIRST,
  SECOND,
  EXECUTOR,
  RECORDER,
};

struct Mark
{
  Who who;
  Call call;
  bool entered;  // false: the callback returned

  bool operator==(const Mark&) const = default;
};

std::ostream& operator<<(std::ostream& os, const Mark& m)
{
  return os << static_cast<int>(m.who) << static_cast<char>(m.call) << (m.entered ? '(' : ')');
}

// Every callback of a run, on whatever thread, in one sequence.
class Journal
{
 public:
  void note(Who who, Call call, bool entered)
  {
    {
      std::lock_guard lock(_mutex);
      _marks.push_back({who, call, entered});
    }
    _changed.notify_all();
  }
  bool waitForEntry(Who who, Call call, std::chrono::milliseconds limit)
  {
    std::unique_lock lock(_mutex);
    return _changed.wait_for(lock, limit, [&]
                             { return std::ranges::count(_marks, Mark{who, call, true}) > 0; });
  }
  std::vector<Mark> marks() const
  {
    std::lock_guard lock(_mutex);
    return _marks;
  }
  size_t entries(Who who, Call call) const
  {
    std::lock_guard lock(_mutex);
    return static_cast<size_t>(std::ranges::count(_marks, Mark{who, call, true}));
  }
  void clear()
  {
    std::lock_guard lock(_mutex);
    _marks.clear();
  }

 private:
  mutable std::mutex _mutex;
  std::condition_variable _changed;
  std::vector<Mark> _marks;
};

class Gate
{
 public:
  void open() { set(true); }
  void close() { set(false); }
  void pass()
  {
    std::unique_lock lock(_mutex);
    _changed.wait_for(lock, kLimit, [this]
                      { return _open; });
  }

 private:
  void set(bool open)
  {
    {
      std::lock_guard lock(_mutex);
      _open = open;
    }
    _changed.notify_all();
  }

  std::mutex _mutex;
  std::condition_variable _changed;
  bool _open{false};
};

struct Listener
{
  Who who;
  Journal* journal;
  Gate* gate;
  // The callback that waits at the gate.
  std::optional<Call> held{};
  // Set: every trade sends a market order.
  LrvxStrategyHandle ordering{nullptr};

  void heard(Call call, uint32_t symbol = 0)
  {
    journal->note(who, call, true);
    if (call == held)
    {
      gate->pass();
    }
    if (call == Call::TRADE && ordering != nullptr)
    {
      lrvx_emit_market_buy(ordering, symbol, 100000000LL);
    }
    journal->note(who, call, false);
  }

  static void onStart(void* ud) { static_cast<Listener*>(ud)->heard(Call::START); }
  static void onStop(void* ud) { static_cast<Listener*>(ud)->heard(Call::STOP); }
  static void onTrade(void* ud, const LrvxSymbolContext*, const LrvxTradeData* trade)
  {
    static_cast<Listener*>(ud)->heard(Call::TRADE, trade->symbol);
  }
  static void onBook(void* ud, const LrvxSymbolContext*, const LrvxBookData*)
  {
    static_cast<Listener*>(ud)->heard(Call::BOOK);
  }
  static void onBar(void* ud, const LrvxSymbolContext*, const LrvxBarData*)
  {
    static_cast<Listener*>(ud)->heard(Call::BAR);
  }
  static void onFill(void* ud, const LrvxSymbolContext*, const LrvxOrderEventData*)
  {
    static_cast<Listener*>(ud)->heard(Call::FILL);
  }
  static void onSubmit(void* ud, const LrvxOrder*)
  {
    static_cast<Listener*>(ud)->heard(Call::SUBMIT);
  }
};

class LiveEngineStop : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    registry = lrvx_registry_create();
    symbol = lrvx_registry_add_symbol(registry, "test", "BTC", 0.01);
    engine = lrvx_live_engine_create(registry);
    uint32_t syms[] = {symbol};
    for (int i = 0; i < 2; ++i)
    {
      LrvxStrategyCallbacks cb{};
      cb.on_start = &Listener::onStart;
      cb.on_stop = &Listener::onStop;
      cb.on_trade = &Listener::onTrade;
      cb.on_book = &Listener::onBook;
      cb.on_bar = &Listener::onBar;
      cb.on_fill = &Listener::onFill;
      cb.user_data = &listeners[i];
      strategies[i] = lrvx_strategy_create(static_cast<uint32_t>(i + 1), syms, 1, registry, cb);
      lrvx_live_engine_add_strategy(engine, strategies[i], nullptr, nullptr);
    }
  }
  void TearDown() override
  {
    gate.open();
    if (stopping.valid() && stopping.wait_for(kLimit) != std::future_status::ready)
    {
      // Its thread cannot be joined, so the program would hang here.
      std::fputs("lrvx_live_engine_stop did not return\n", stderr);
      std::_Exit(1);
    }
    lrvx_live_engine_destroy(engine);
    lrvx_strategy_destroy(strategies[0]);
    lrvx_strategy_destroy(strategies[1]);
    lrvx_registry_destroy(registry);
  }

  void publish(Call call, int i)
  {
    const int64_t ts = 1'000 + i;
    switch (call)
    {
      case Call::TRADE:
        lrvx_live_engine_publish_trade(engine, symbol, 100.0, 1.0, 1, ts);
        return;
      case Call::BOOK:
      {
        const double bid = 100.0;
        const double ask = 101.0;
        const double qty = 1.0;
        lrvx_live_engine_publish_book_snapshot(engine, symbol, &bid, &qty, 1, &ask, &qty, 1, ts);
        return;
      }
      case Call::BAR:
        lrvx_live_engine_publish_bar(engine, symbol, 0, 60, 100.0, 101.0, 99.0, 100.0, 1.0, 1.0,
                                     ts, ts + 1, 0);
        return;
      case Call::FILL:
      {
        // An order nobody issued: both strategies hear of it.
        LrvxOrderEventData ev{};
        ev.order_id = 77;
        ev.symbol_id = symbol;
        ev.status = static_cast<uint8_t>(lrvx::OrderEventStatus::PARTIALLY_FILLED);
        ev.fill_qty_raw = 1000000LL;
        ev.fill_price_raw = 10000000000LL;
        lrvx_live_engine_on_order_event(engine, &ev);
        return;
      }
      default:
        FAIL() << "nothing to publish for " << static_cast<char>(call);
    }
  }

  // Publishes kBacklog events while `whose` first callback is held, so that
  // all of them but that one are still queued.
  void queueBehindAHeldCallback(Call call, std::vector<Who> whose)
  {
    for (const Who who : whose)
    {
      listeners[who].held = call;
    }
    publish(call, 0);
    for (const Who who : whose)
    {
      ASSERT_TRUE(journal.waitForEntry(who, call, kLimit));
    }
    for (int i = 1; i < kBacklog; ++i)
    {
      publish(call, i);
    }
    for (const Who who : whose)
    {
      ASSERT_EQ(journal.entries(who, call), 1u) << "the rest is queued";
    }
  }

  // Returns once a stop on another thread is under way. A callback is held,
  // so drain can return for one reason only: the engine no longer runs.
  void beginStop()
  {
    stopping = std::async(std::launch::async, [this]
                          { lrvx_live_engine_stop(engine); });
    auto notRunning = std::async(std::launch::async, [this]
                                 { lrvx_live_engine_drain(engine); });
    const bool underWay = notRunning.wait_for(kLimit) == std::future_status::ready;
    if (!underWay)
    {
      gate.open();
    }
    ASSERT_TRUE(underWay) << "the engine still runs";
  }
  void finishStop()
  {
    gate.open();
    ASSERT_EQ(stopping.wait_for(kLimit), std::future_status::ready);
    stopping.get();
  }

  // The marks of one strategy end with on_stop, called once, and it found no
  // other callback in progress.
  void expectOnStopIsLast(Who who)
  {
    std::vector<Mark> own;
    std::ranges::copy_if(journal.marks(), std::back_inserter(own),
                         [who](const Mark& m)
                         { return m.who == who; });
    EXPECT_EQ(std::ranges::count(own, Mark{who, Call::STOP, true}), 1);
    ASSERT_GE(own.size(), 2u);
    EXPECT_EQ(own[own.size() - 2], (Mark{who, Call::STOP, true}));
    EXPECT_EQ(own.back(), (Mark{who, Call::STOP, false}));
    const auto entered = std::ranges::count_if(own, &Mark::entered);
    EXPECT_EQ(static_cast<size_t>(entered) * 2, own.size()) << "every callback returned";
  }

  Journal journal;
  Gate gate;
  Listener listeners[4]{{FIRST, &journal, &gate},
                        {SECOND, &journal, &gate},
                        {EXECUTOR, &journal, &gate},
                        {RECORDER, &journal, &gate}};
  LrvxStrategyHandle strategies[2]{nullptr, nullptr};
  LrvxRegistryHandle registry{nullptr};
  LrvxLiveEngineHandle engine{nullptr};
  uint32_t symbol{0};
  std::future<void> stopping;
};

std::string streamName(const ::testing::TestParamInfo<Call>& info)
{
  switch (info.param)
  {
    case Call::TRADE:
      return "Trades";
    case Call::BOOK:
      return "Books";
    case Call::BAR:
      return "Bars";
    default:
      return "OrderEvents";
  }
}

class LiveEngineStopWithBacklog : public LiveEngineStop,
                                  public ::testing::WithParamInterface<Call>
{
};

TEST_P(LiveEngineStopWithBacklog, OnStopWaitsForTheCallbackInProgressAndIsTheLast)
{
  lrvx_live_engine_start(engine);
  ASSERT_NO_FATAL_FAILURE(queueBehindAHeldCallback(GetParam(), {FIRST, SECOND}));
  ASSERT_NO_FATAL_FAILURE(beginStop());
  EXPECT_FALSE(journal.waitForEntry(FIRST, Call::STOP, kGrace)) << "a callback is in progress";
  EXPECT_EQ(journal.entries(SECOND, Call::STOP), 0u) << "a callback is in progress";
  ASSERT_NO_FATAL_FAILURE(finishStop());

  expectOnStopIsLast(FIRST);
  expectOnStopIsLast(SECOND);
  if (GetParam() == Call::FILL)
  {
    EXPECT_EQ(journal.entries(FIRST, Call::FILL), static_cast<size_t>(kBacklog));
    EXPECT_EQ(journal.entries(SECOND, Call::FILL), static_cast<size_t>(kBacklog));
  }
  else
  {
    EXPECT_LT(journal.entries(FIRST, GetParam()), static_cast<size_t>(kBacklog))
        << "stop does not wait for the market data still queued";
  }
}

INSTANTIATE_TEST_SUITE_P(EachStream, LiveEngineStopWithBacklog,
                         ::testing::Values(Call::TRADE, Call::BOOK, Call::BAR, Call::FILL),
                         streamName);

TEST_F(LiveEngineStop, NoStrategyIsStoppedWhileAnotherIsStillInACallback)
{
  lrvx_live_engine_start(engine);
  ASSERT_NO_FATAL_FAILURE(queueBehindAHeldCallback(Call::TRADE, {SECOND}));
  ASSERT_NO_FATAL_FAILURE(beginStop());
  EXPECT_FALSE(journal.waitForEntry(FIRST, Call::STOP, kGrace));
  ASSERT_NO_FATAL_FAILURE(finishStop());

  const auto marks = journal.marks();
  const std::vector<Mark> tail(marks.end() - 4, marks.end());
  EXPECT_EQ(tail, (std::vector<Mark>{{FIRST, Call::STOP, true},
                                     {FIRST, Call::STOP, false},
                                     {SECOND, Call::STOP, true},
                                     {SECOND, Call::STOP, false}}));
}

TEST_F(LiveEngineStop, StopsTheExecutorThenTheRecorderThenTheStrategiesAfterTheLastCallback)
{
  LrvxExecutorCallbacks ecb{};
  ecb.submit = &Listener::onSubmit;
  ecb.on_stop = &Listener::onStop;
  ecb.user_data = &listeners[EXECUTOR];
  LrvxExecutorHandle executor = lrvx_executor_create(ecb);
  lrvx_live_engine_set_executor(engine, executor);
  LrvxMarketDataRecorderCallbacks rcb{};
  rcb.on_stop = &Listener::onStop;
  rcb.user_data = &listeners[RECORDER];
  LrvxMarketDataRecorderHandle recorder = lrvx_market_data_recorder_create(rcb);
  lrvx_live_engine_set_market_data_recorder(engine, recorder);
  listeners[FIRST].ordering = strategies[0];

  lrvx_live_engine_start(engine);
  ASSERT_NO_FATAL_FAILURE(queueBehindAHeldCallback(Call::TRADE, {FIRST}));
  ASSERT_EQ(journal.entries(EXECUTOR, Call::SUBMIT), 0u);
  ASSERT_NO_FATAL_FAILURE(beginStop());
  EXPECT_FALSE(journal.waitForEntry(EXECUTOR, Call::STOP, kGrace)) << "an order is still to come";
  ASSERT_NO_FATAL_FAILURE(finishStop());

  EXPECT_GE(journal.entries(EXECUTOR, Call::SUBMIT), 1u) << "sent after the stop began";
  const auto marks = journal.marks();
  const std::vector<Mark> tail(marks.end() - 8, marks.end());
  EXPECT_EQ(tail, (std::vector<Mark>{{EXECUTOR, Call::STOP, true},
                                     {EXECUTOR, Call::STOP, false},
                                     {RECORDER, Call::STOP, true},
                                     {RECORDER, Call::STOP, false},
                                     {FIRST, Call::STOP, true},
                                     {FIRST, Call::STOP, false},
                                     {SECOND, Call::STOP, true},
                                     {SECOND, Call::STOP, false}}));

  // Detached from an engine that no longer runs: they have been stopped.
  lrvx_live_engine_set_executor(engine, nullptr);
  lrvx_live_engine_set_market_data_recorder(engine, nullptr);
  EXPECT_EQ(journal.entries(EXECUTOR, Call::STOP), 1u);
  EXPECT_EQ(journal.entries(RECORDER, Call::STOP), 1u);
  lrvx_executor_destroy(executor);
  lrvx_market_data_recorder_destroy(recorder);
}

TEST_F(LiveEngineStop, AnExecutorAndARecorderReplacedWhileItWaitsAreEachStoppedOnce)
{
  Journal later;
  Listener replacing[2]{{EXECUTOR, &later, &gate}, {RECORDER, &later, &gate}};
  LrvxExecutorHandle executors[2];
  LrvxMarketDataRecorderHandle recorders[2];
  for (int i = 0; i < 2; ++i)
  {
    LrvxExecutorCallbacks ecb{};
    ecb.on_start = &Listener::onStart;
    ecb.on_stop = &Listener::onStop;
    ecb.user_data = i == 0 ? &listeners[EXECUTOR] : &replacing[0];
    executors[i] = lrvx_executor_create(ecb);
    LrvxMarketDataRecorderCallbacks rcb{};
    rcb.on_start = &Listener::onStart;
    rcb.on_stop = &Listener::onStop;
    rcb.user_data = i == 0 ? &listeners[RECORDER] : &replacing[1];
    recorders[i] = lrvx_market_data_recorder_create(rcb);
  }
  lrvx_live_engine_set_executor(engine, executors[0]);
  lrvx_live_engine_set_market_data_recorder(engine, recorders[0]);

  lrvx_live_engine_start(engine);
  ASSERT_NO_FATAL_FAILURE(queueBehindAHeldCallback(Call::TRADE, {FIRST}));
  ASSERT_NO_FATAL_FAILURE(beginStop());
  lrvx_live_engine_set_executor(engine, executors[1]);
  lrvx_live_engine_set_market_data_recorder(engine, recorders[1]);
  ASSERT_NO_FATAL_FAILURE(finishStop());

  for (const Who who : {EXECUTOR, RECORDER})
  {
    for (const Call call : {Call::START, Call::STOP})
    {
      EXPECT_EQ(journal.entries(who, call), 1u) << Mark{who, call, true};
      EXPECT_EQ(later.entries(who, call), 1u) << Mark{who, call, true};
    }
  }

  lrvx_live_engine_set_executor(engine, nullptr);
  lrvx_live_engine_set_market_data_recorder(engine, nullptr);
  for (int i = 0; i < 2; ++i)
  {
    lrvx_executor_destroy(executors[i]);
    lrvx_market_data_recorder_destroy(recorders[i]);
  }
}

// An order event waits for the market data published before it, so that data
// is delivered too.
class LiveEngineStopBehindMarketData : public LiveEngineStop,
                                       public ::testing::WithParamInterface<Call>
{
};

TEST_P(LiveEngineStopBehindMarketData, OrderEventsAreDeliveredBeforeOnStop)
{
  constexpr size_t kFills = 50;
  lrvx_live_engine_start(engine);
  ASSERT_NO_FATAL_FAILURE(queueBehindAHeldCallback(GetParam(), {FIRST, SECOND}));
  for (size_t i = 0; i < kFills; ++i)
  {
    publish(Call::FILL, 0);
  }
  ASSERT_EQ(journal.entries(FIRST, Call::FILL), 0u);
  ASSERT_NO_FATAL_FAILURE(beginStop());
  ASSERT_NO_FATAL_FAILURE(finishStop());

  for (const Who who : {FIRST, SECOND})
  {
    std::string heard;
    for (const Mark& m : journal.marks())
    {
      if (m.who == who && m.entered)
      {
        heard += static_cast<char>(m.call);
      }
    }
    EXPECT_EQ(heard, "+" + std::string(kBacklog, static_cast<char>(GetParam())) +
                         std::string(kFills, 'f') + "s");
    expectOnStopIsLast(who);
  }
}

INSTANTIATE_TEST_SUITE_P(EachStream, LiveEngineStopBehindMarketData,
                         ::testing::Values(Call::TRADE, Call::BOOK, Call::BAR), streamName);

TEST_F(LiveEngineStop, DrainThenStopDeliversEverythingAndThenOnStop)
{
  lrvx_live_engine_start(engine);
  ASSERT_NO_FATAL_FAILURE(queueBehindAHeldCallback(Call::TRADE, {FIRST, SECOND}));
  for (int i = 0; i < kBacklog; ++i)
  {
    publish(Call::BOOK, i);
    publish(Call::BAR, i);
    publish(Call::FILL, i);
  }
  auto draining = std::async(std::launch::async, [this]
                             { lrvx_live_engine_drain(engine); });
  EXPECT_EQ(draining.wait_for(kGrace), std::future_status::timeout) << "events are queued";
  gate.open();
  ASSERT_EQ(draining.wait_for(kLimit), std::future_status::ready);
  for (const Who who : {FIRST, SECOND})
  {
    for (const Call call : {Call::TRADE, Call::BOOK, Call::BAR, Call::FILL})
    {
      EXPECT_EQ(journal.entries(who, call), static_cast<size_t>(kBacklog))
          << static_cast<char>(call);
    }
  }
  lrvx_live_engine_stop(engine);
  expectOnStopIsLast(FIRST);
  expectOnStopIsLast(SECOND);
}

TEST_F(LiveEngineStop, EveryRunOfARestartedEngineEndsWithOnStop)
{
  for (int run = 0; run < 3; ++run)
  {
    SCOPED_TRACE(run);
    journal.clear();
    gate.close();
    lrvx_live_engine_start(engine);
    ASSERT_NO_FATAL_FAILURE(queueBehindAHeldCallback(Call::TRADE, {FIRST, SECOND}));
    ASSERT_NO_FATAL_FAILURE(beginStop());
    ASSERT_NO_FATAL_FAILURE(finishStop());
    for (const Who who : {FIRST, SECOND})
    {
      EXPECT_EQ(journal.entries(who, Call::START), 1u);
      expectOnStopIsLast(who);
    }
  }
}

}  // namespace

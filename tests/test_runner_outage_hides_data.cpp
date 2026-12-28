/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What a strategy and the subscribers of a backtest hear while the venue of the
// simulator is down: nothing the venue did not send. The counters of the run,
// the event callback and the last price go on over the whole tape.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/venue_availability.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/strategy/abstract_strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{

constexpr int64_t kMsNs = 1'000'000;
constexpr int64_t kT0 = 1'767'225'600LL * 1'000'000'000;  // the start of a day

constexpr SymbolId A = 1;
constexpr SymbolId B = 2;

using Tape = std::vector<replay::ReplayEvent>;

constexpr int64_t atMs(int64_t ms) { return kT0 + ms * kMsNs; }

replay::ReplayEvent trade(int64_t ms, double price, SymbolId sym = A, double qty = 1.0)
{
  replay::ReplayEvent ev{};
  ev.type = replay::EventType::Trade;
  ev.timestamp_ns = atMs(ms);
  ev.trade.exchange_ts_ns = ev.timestamp_ns;
  ev.trade.recv_ts_ns = ev.timestamp_ns;
  ev.trade.symbol_id = sym;
  ev.trade.price_raw = Price::fromDouble(price).raw();
  ev.trade.qty_raw = Quantity::fromDouble(qty).raw();
  return ev;
}

// One level a side, five lots each.
replay::ReplayEvent book(int64_t ms, double bid, double ask,
                         replay::EventType type = replay::EventType::BookSnapshot, SymbolId sym = A)
{
  const auto level = [](double price)
  { return replay::BookLevel{Price::fromDouble(price).raw(), Quantity::fromDouble(5.0).raw()}; };
  replay::ReplayEvent ev{};
  ev.type = type;
  ev.timestamp_ns = atMs(ms);
  ev.book_header.exchange_ts_ns = ev.timestamp_ns;
  ev.book_header.recv_ts_ns = ev.timestamp_ns;
  ev.book_header.symbol_id = sym;
  ev.book_header.bid_count = 1;
  ev.book_header.ask_count = 1;
  ev.book_header.type = type == replay::EventType::BookSnapshot ? 0
                        : type == replay::EventType::BookDelta  ? 1
                                                                : 2;
  ev.bids = {level(bid)};
  ev.asks = {level(ask)};
  return ev;
}

// A flat bar over the given milliseconds.
BarEvent bar(int64_t fromMs, int64_t toMs, double price, SymbolId sym = A)
{
  BarEvent ev{};
  ev.symbol = sym;
  ev.barType = BarType::Time;
  ev.bar.open = ev.bar.high = ev.bar.low = ev.bar.close = Price::fromDouble(price);
  ev.bar.volume = Volume::fromDouble(1000.0);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{atMs(fromMs)}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{atMs(toMs)}};
  return ev;
}

class TapeReader : public replay::IMultiSegmentReader
{
 public:
  explicit TapeReader(const Tape& tape) : _tape(tape) {}

  uint64_t forEach(EventCallback callback) override
  {
    return forEachFrom(INT64_MIN, std::move(callback));
  }
  uint64_t forEachFrom(int64_t fromNs, EventCallback callback) override
  {
    uint64_t count = 0;
    for (const auto& ev : _tape)
    {
      if (ev.timestamp_ns < fromNs)
      {
        continue;
      }
      if (!callback(ev))
      {
        break;
      }
      ++count;
    }
    return count;
  }
  const std::vector<replay::SegmentInfo>& segments() const override { return _segments; }
  uint64_t totalEvents() const override { return _tape.size(); }

 private:
  const Tape& _tape;
  std::vector<replay::SegmentInfo> _segments;
};

// The tape in a folder of its own, removed at the end.
class TapeFolder
{
 public:
  explicit TapeFolder(const Tape& tape)
      : path(std::filesystem::temp_directory_path() /
             ("lrvx_outage_data_" + std::to_string(std::random_device{}())))
  {
    std::filesystem::create_directories(path);
    replay::WriterConfig cfg;
    cfg.output_dir = path;
    cfg.create_index = false;
    replay::RecordingMetadata meta;
    meta.exchange = "test";
    for (const auto& [id, name] : {std::pair{A, "AAA"}, std::pair{B, "BBB"}})
    {
      replay::SymbolInfo info;
      info.symbol_id = id;
      info.name = name;
      meta.symbols.push_back(info);
    }
    cfg.metadata = meta;
    replay::BinaryLogWriter writer(cfg);
    for (const auto& ev : tape)
    {
      ev.type == replay::EventType::Trade ? writer.writeTrade(ev.trade)
                                          : writer.writeBook(ev.book_header, ev.bids, ev.asks);
    }
    writer.close();
  }
  ~TapeFolder() { std::filesystem::remove_all(path); }
  TapeFolder(const TapeFolder&) = delete;
  TapeFolder& operator=(const TapeFolder&) = delete;

  const std::filesystem::path path;
};

// A line for everything heard, with the millisecond of the simulated clock:
// "1000 trade 100", "1500 book 99|101", "2000 bar 104".
struct Heard
{
  IClock* clock{nullptr};
  Trail lines;

  void add(const TradeEvent& ev)
  {
    std::ostringstream out;
    out << "trade " << ev.trade.price.toDouble();
    note(out.str(), ev.trade.symbol);
  }
  void add(const BookUpdateEvent& ev)
  {
    std::ostringstream out;
    out << (ev.update.type == BookUpdateType::SNAPSHOT ? "book "
            : ev.update.type == BookUpdateType::DELTA  ? "delta "
                                                       : "top ")
        << ev.update.bids.at(0).price.toDouble() << '|' << ev.update.asks.at(0).price.toDouble();
    note(out.str(), ev.update.symbol);
  }
  void add(const BarEvent& ev)
  {
    std::ostringstream out;
    out << "bar " << ev.bar.close.toDouble();
    note(out.str(), ev.symbol);
  }

 private:
  void note(const std::string& what, SymbolId sym)
  {
    lines.push_back(std::to_string((clock->nowNs().raw() - kT0) / kMsNs) + ' ' + what +
                    (sym == B ? " B" : ""));
  }
};

struct Strategy : IStrategy
{
  SubscriberId id() const override { return 1; }
  void start() override {}
  void stop() override {}
  void onTrade(const TradeEvent& ev) override
  {
    heard.add(ev);
    if (tradeHook)
    {
      tradeHook(ev);
    }
  }
  void onBookUpdate(const BookUpdateEvent& ev) override { heard.add(ev); }
  void onBar(const BarEvent& ev) override
  {
    heard.add(ev);
    if (barHook)
    {
      barHook(ev);
    }
  }

  Heard heard;
  std::function<void(const TradeEvent&)> tradeHook;
  std::function<void(const BarEvent&)> barHook;
};

struct Subscriber : IMarketDataSubscriber
{
  SubscriberId id() const override { return 2; }
  void onTrade(const TradeEvent& ev) override { heard.add(ev); }
  void onBookUpdate(const BookUpdateEvent& ev) override { heard.add(ev); }
  void onBar(const BarEvent& ev) override { heard.add(ev); }

  Heard heard;
};

// A runner whose simulator has a venue, one strategy and one subscriber.
struct Backtest
{
  Backtest()
  {
    strategy.heard.clock = &runner.clock();
    subscriber.heard.clock = &runner.clock();
    runner.setStrategy(&strategy);
    runner.addMarketDataSubscriber(&subscriber);
    runner.executor().setVenueAvailability(&venue);
  }

  // Down from `fromMs` up to but not including `toMs`; open orders stay.
  void outage(int64_t fromMs, int64_t toMs, OutageType type = OutageType::Total)
  {
    venue.scheduleOutageEx(atMs(fromMs), (toMs - fromMs) * kMsNs, type, OnOutage::HOLD);
  }

  // What the strategy heard in the run; the subscriber has to hear the same.
  Trail heardIn(const std::function<void(BacktestRunner&)>& run)
  {
    strategy.heard.lines.clear();
    subscriber.heard.lines.clear();
    run(runner);
    EXPECT_EQ(subscriber.heard.lines, strategy.heard.lines);
    return strategy.heard.lines;
  }

  void buy(OrderId id, double qty) { runner.executor().submitOrder(market(id, Side::BUY, qty)); }

  VenueAvailability venue;
  BacktestRunner runner;
  Strategy strategy;
  Subscriber subscriber;
};

using Play = std::function<void(BacktestRunner&, const Tape&)>;

void playRecords(BacktestRunner& runner, const Tape& tape)
{
  TapeReader reader(tape);
  runner.run(reader);
}

// The runs that hand a tape on record by record.
const std::vector<std::pair<const char*, Play>>& recordRuns()
{
  static const std::vector<std::pair<const char*, Play>> runs{
      {"run", playRecords},
      {"runTape", [](BacktestRunner& r, const Tape& tape)
       { r.runTape(TapeFolder(tape).path); }},
      {"runTapes", [](BacktestRunner& r, const Tape& tape)
       { r.runTapes({TapeFolder(tape).path}); }},
  };
  return runs;
}

// The runs that show the strategy one-second bars made of a tape's trades.
const std::vector<std::pair<const char*, Play>>& barRuns()
{
  static const std::vector<std::pair<const char*, Play>> runs{
      {"runTapeBars", [](BacktestRunner& r, const Tape& tape)
       { r.runTapeBars(TapeFolder(tape).path, std::chrono::seconds(1)); }},
      {"runTapeBarsOnTicks", [](BacktestRunner& r, const Tape& tape)
       { r.runTapeBarsOnTicks(TapeFolder(tape).path, std::chrono::seconds(1)); }},
  };
  return runs;
}

// The run begins paused and is sent on from its own callback.
void playInteractive(BacktestRunner& runner, const Tape& tape)
{
  runner.setPauseCallback([&runner](const BacktestState&)
                          { runner.resume(); });
  TapeReader reader(tape);
  runner.start(reader);
}

void runEach(const std::vector<std::pair<const char*, Play>>& runs,
             const std::function<void(const Play&)>& test)
{
  for (const auto& [name, play] : runs)
  {
    SCOPED_TRACE(name);
    test(play);
  }
}

// A trade and a book in turn, five seconds long.
Tape tradesAndBooks()
{
  return {book(0, 99, 101), trade(500, 100), book(1000, 98, 102), trade(1500, 101),
          book(2000, 97, 103), trade(2500, 102), book(3000, 96, 104), trade(3500, 103),
          book(4000, 95, 105), trade(4500, 104)};
}

// One trade in every second; the last bar never closes.
Tape tradeEverySecond()
{
  return {trade(100, 100), trade(1100, 101), trade(2100, 102), trade(3100, 103),
          trade(4100, 104), trade(5100, 105)};
}

}  // namespace

// ===== The venue is down =====

TEST(RunnerOutageHidesData, TradesAndBooksOfAnOutageAreNotShown)
{
  runEach(recordRuns(),
          [](const Play& play)
          {
            Backtest test;
            test.outage(1200, 3200);

            EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                   { play(r, tradesAndBooks()); }),
                      (Trail{"0 book 99|101", "500 trade 100", "1000 book 98|102",
                             "3500 trade 103", "4000 book 95|105", "4500 trade 104"}));
          });
}

TEST(RunnerOutageHidesData, AnInteractiveRunHidesThemToo)
{
  Backtest test;
  test.outage(1200, 3200);

  EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                         { playInteractive(r, tradesAndBooks()); }),
            (Trail{"0 book 99|101", "500 trade 100", "1000 book 98|102", "3500 trade 103",
                   "4000 book 95|105", "4500 trade 104"}));
}

// The first instant of an outage belongs to it, the instant it ends does not.
TEST(RunnerOutageHidesData, AnOutageBeginsWithItsStartAndIsOverAtItsEnd)
{
  runEach(recordRuns(),
          [](const Play& play)
          {
            Backtest test;
            test.outage(1000, 2500);

            EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                   { play(r, tradesAndBooks()); }),
                      (Trail{"0 book 99|101", "500 trade 100", "2500 trade 102",
                             "3000 book 96|104", "3500 trade 103", "4000 book 95|105",
                             "4500 trade 104"}));
          });
}

TEST(RunnerOutageHidesData, BarsThatEndInAnOutageAreNotShown)
{
  Backtest test;
  test.outage(2000, 4000);

  // The bar from 1000 to 2000 ends with the start of the outage, the one from
  // 3000 to 4000 with its end.
  EXPECT_EQ(test.heardIn(
                [](BacktestRunner& r)
                {
                  r.runBars({bar(0, 1000, 100), bar(1000, 2000, 101), bar(2000, 3000, 102),
                             bar(3000, 4000, 103), bar(4000, 5000, 104)});
                }),
            (Trail{"1000 bar 100", "4000 bar 103", "5000 bar 104"}));
}

TEST(RunnerOutageHidesData, BarsOfATapeThatCloseInAnOutageAreNotShown)
{
  runEach(barRuns(),
          [](const Play& play)
          {
            Backtest test;
            test.outage(2000, 4000);

            EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                   { play(r, tradeEverySecond()); }),
                      (Trail{"1000 bar 100", "4000 bar 103", "5000 bar 104"}));
          });
}

// A process may run its engine clock far from Unix time; the outages and the
// tape are in Unix time.
TEST(RunnerOutageHidesData, TheOffsetOfTheEngineClockDoesNotMatter)
{
  for (const int64_t offset : kTimebaseOffsets)
  {
    SCOPED_TRACE(offset);
    const TimebaseOffset anchored(offset);
    runEach(barRuns(),
            [](const Play& play)
            {
              Backtest test;
              test.outage(2000, 4000);
              EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                     { play(r, tradeEverySecond()); }),
                        (Trail{"1000 bar 100", "4000 bar 103", "5000 bar 104"}));
            });
    Backtest test;
    test.outage(1000, 2500);
    EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                           { r.runBars({bar(0, 1000, 100), bar(1000, 2500, 101),
                                        bar(2500, 3000, 102)}); }),
              (Trail{"2500 bar 101", "3000 bar 102"}));
  }
}

// A record past the end of the bar moves the clock before the bar is handed
// over, and it is that clock that counts, not the end of the bar.
TEST(RunnerOutageHidesData, BarsOnTicksAreJudgedAtTheClockOfTheirCallback)
{
  const Tape tape = {trade(100, 100), book(1200, 99, 101), trade(1500, 101), trade(2100, 102)};
  const auto heard = [&](int64_t fromMs, int64_t toMs)
  {
    Backtest test;
    test.outage(fromMs, toMs);
    return test.heardIn(
        [&](BacktestRunner& r)
        { r.runTapeBarsOnTicks(TapeFolder(tape).path, std::chrono::seconds(1)); });
  };

  EXPECT_EQ(heard(1100, 1300), (Trail{"2000 bar 101"}));
  EXPECT_EQ(heard(900, 1100), (Trail{"1200 bar 100", "2000 bar 101"}));
}

TEST(RunnerOutageHidesData, AVenueThatRecoversOnTheWrongSideWasDownAsWell)
{
  Backtest test;
  test.outage(1200, 3200, OutageType::WrongSideRecovery);

  EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                         { playRecords(r, tradesAndBooks()); }),
            (Trail{"0 book 99|101", "500 trade 100", "1000 book 98|102", "3500 trade 103",
                   "4000 book 95|105", "4500 trade 104"}));
  EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                         { r.runBars({bar(0, 1000, 100), bar(1000, 2000, 101),
                                      bar(2000, 4000, 102)}); }),
            (Trail{"1000 bar 100", "4000 bar 102"}));
}

TEST(RunnerOutageHidesData, EveryOutageHidesItsOwnPart)
{
  Backtest test;
  test.outage(400, 600);
  test.outage(1900, 2600);
  test.outage(2400, 3100);
  const Tape tape = tradesAndBooks();

  EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                         { playRecords(r, tape); }),
            (Trail{"0 book 99|101", "1000 book 98|102", "1500 trade 101", "3500 trade 103",
                   "4000 book 95|105", "4500 trade 104"}));
}

TEST(RunnerOutageHidesData, AnOutageIsOfTheVenueAndNotOfASymbol)
{
  Backtest test;
  test.outage(1000, 2000);

  EXPECT_EQ(test.heardIn(
                [](BacktestRunner& r)
                {
                  playRecords(
                      r, {trade(500, 100, A), trade(600, 200, B), trade(1500, 101, A),
                          trade(1600, 201, B), trade(2500, 102, A), trade(2600, 202, B)});
                }),
            (Trail{"500 trade 100", "600 trade 200 B", "2500 trade 102", "2600 trade 202 B"}));
  EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                         { r.runBars({bar(0, 500, 100, A), bar(0, 500, 200, B),
                                      bar(500, 1500, 101, A), bar(500, 1500, 201, B),
                                      bar(1500, 2500, 102, A), bar(1500, 2500, 202, B)}); }),
            (Trail{"500 bar 100", "500 bar 200 B", "2500 bar 102", "2500 bar 202 B"}));
}

TEST(RunnerOutageHidesData, ASecondRunMeetsTheSameOutage)
{
  Backtest test;
  test.outage(1200, 3200);
  const Tape tape = tradesAndBooks();
  const auto run = [&](BacktestRunner& r)
  { playRecords(r, tape); };

  const Trail first = test.heardIn(run);
  EXPECT_EQ(first.size(), 6u);
  EXPECT_EQ(test.heardIn(run), first);
}

TEST(RunnerOutageHidesData, TheVenueOfAnExecutorOfTheCallerCounts)
{
  Backtest test;
  SimulatedClock clock;
  SimulatedExecutor venueExecutor(clock);
  VenueAvailability its;
  its.scheduleOutage(atMs(1200), 2000 * kMsNs, OnOutage::HOLD);
  venueExecutor.setVenueAvailability(&its);
  test.runner.setSimulatedExecutor(&venueExecutor, &clock);
  // The built-in executor is out of use, and so is what its venue does.
  test.outage(0, 1100);
  const Tape tape = tradesAndBooks();

  EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                         { playRecords(r, tape); }),
            (Trail{"0 book 99|101", "500 trade 100", "1000 book 98|102", "3500 trade 103",
                   "4000 book 95|105", "4500 trade 104"}));
}

// Outages drawn at random hide exactly what the venue says it did not send.
TEST(RunnerOutageHidesData, RandomOutagesHideWhatTheVenueDidNotSend)
{
  constexpr int64_t kStepMs = 60'000;
  constexpr int64_t kMeanNs = 1'200'000 * kMsNs;
  Backtest test;
  test.venue.autoRandomOutages(20.0, kMeanNs, OnOutage::HOLD, 11);
  VenueAvailability same;
  same.autoRandomOutages(20.0, kMeanNs, OnOutage::HOLD, 11);

  Tape tape;
  Trail sent;
  for (int64_t n = 0; n < 2 * 24 * 60; ++n)
  {
    const int64_t ms = n * kStepMs;
    tape.push_back(trade(ms, 100));
    if (same.tradesAllowed(atMs(ms)))
    {
      sent.push_back(std::to_string(ms) + " trade 100");
    }
  }
  ASSERT_GT(sent.size(), 500u);
  ASSERT_LT(sent.size(), tape.size() - 500);

  EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                         { playRecords(r, tape); }),
            sent);
}

// ===== One feed is out =====

TEST(RunnerOutageHidesData, AStaleBookHidesTheBookAlone)
{
  runEach(recordRuns(),
          [](const Play& play)
          {
            Backtest test;
            test.outage(1000, 4000, OutageType::StaleBook);

            EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                   { play(r, tradesAndBooks()); }),
                      (Trail{"0 book 99|101", "500 trade 100", "1500 trade 101",
                             "2500 trade 102", "3500 trade 103", "4000 book 95|105",
                             "4500 trade 104"}));
          });
}

TEST(RunnerOutageHidesData, AStaleBookHidesEveryKindOfBookRecord)
{
  using replay::EventType;
  Backtest test;
  test.outage(1000, 2000, OutageType::StaleBook);

  EXPECT_EQ(test.heardIn(
                [](BacktestRunner& r)
                {
                  playRecords(
                      r, {book(0, 99, 101), book(100, 99, 102, EventType::BookDelta),
                          book(200, 98, 101, EventType::BookTop), book(1000, 97, 101),
                          book(1100, 97, 102, EventType::BookDelta),
                          book(1200, 96, 101, EventType::BookTop), book(2000, 95, 101),
                          book(2100, 95, 102, EventType::BookDelta),
                          book(2200, 94, 101, EventType::BookTop)});
                }),
            (Trail{"0 book 99|101", "100 delta 99|102", "200 top 98|101", "2000 book 95|101",
                   "2100 delta 95|102", "2200 top 94|101"}));
}

TEST(RunnerOutageHidesData, AStaleBookHidesNoBars)
{
  Backtest test;
  test.outage(0, 10'000, OutageType::StaleBook);

  EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                         { r.runBars({bar(0, 1000, 100), bar(1000, 2000, 101)}); }),
            (Trail{"1000 bar 100", "2000 bar 101"}));
  runEach(barRuns(),
          [&](const Play& play)
          {
            EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                   { play(r, tradeEverySecond()); }),
                      (Trail{"1000 bar 100", "2000 bar 101", "3000 bar 102", "4000 bar 103",
                             "5000 bar 104"}));
          });
}

// Where the venue goes on sending data, all of it is shown: an outage of
// requests, slow answers, a venue without outages, no venue at all.
TEST(RunnerOutageHidesData, WhatTheVenueSentIsShown)
{
  const Tape tape = tradesAndBooks();
  const Trail everything = {"0 book 99|101", "500 trade 100", "1000 book 98|102",
                            "1500 trade 101", "2000 book 97|103", "2500 trade 102",
                            "3000 book 96|104", "3500 trade 103", "4000 book 95|105",
                            "4500 trade 104"};
  const Trail everyBar = {"1000 bar 100", "2000 bar 101", "3000 bar 102", "4000 bar 103",
                          "5000 bar 104"};
  const auto expectEverything = [&](Backtest& test)
  {
    runEach(recordRuns(),
            [&](const Play& play)
            {
              EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                     { play(r, tape); }),
                        everything);
            });
    runEach(barRuns(),
            [&](const Play& play)
            {
              EXPECT_EQ(test.heardIn([&](BacktestRunner& r)
                                     { play(r, tradeEverySecond()); }),
                        everyBar);
            });
    EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                           { r.runBars({bar(0, 1000, 100), bar(1000, 2000, 101)}); }),
              (Trail{"1000 bar 100", "2000 bar 101"}));
  };

  for (const OutageType type : {OutageType::SubmitOnlyDown, OutageType::CancelOnlyDown,
                                OutageType::SlowDegradation})
  {
    SCOPED_TRACE(static_cast<int>(type));
    Backtest test;
    test.outage(0, 10'000, type);
    expectEverything(test);
  }
  {
    SCOPED_TRACE("no outage");
    Backtest test;
    expectEverything(test);
  }
  {
    SCOPED_TRACE("no venue");
    Backtest test;
    test.outage(0, 10'000);
    test.runner.executor().setVenueAvailability(nullptr);
    expectEverything(test);
  }
}

// ===== What follows for a strategy =====

TEST(RunnerOutageHidesData, AStrategyDoesNotActOnAPrintOfAnOutage)
{
  Backtest test;
  test.outage(1000, 2000);
  test.strategy.tradeHook = [&](const TradeEvent& ev)
  {
    if (ev.trade.price <= Price::fromDouble(90.0))
    {
      test.buy(ev.trade.price.toDouble() < 85.0 ? 1 : 2, 1.0);
    }
  };
  const Tape tape = {trade(500, 100), trade(1500, 80), trade(2500, 90), trade(3000, 95)};

  playRecords(test.runner, tape);

  const auto& fills = test.runner.executor().fills();
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].orderId, 2u);
  EXPECT_EQ(fills[0].price, Price::fromDouble(90.0));
}

TEST(RunnerOutageHidesData, AStrategyDoesNotActOnABarOfAnOutage)
{
  Backtest test;
  test.outage(2000, 3000);
  OrderId next = 0;
  test.strategy.barHook = [&](const BarEvent&)
  { test.buy(++next, 1.0); };

  test.runner.runBars({bar(0, 1000, 100), bar(1000, 2000, 101), bar(2000, 3000, 102),
                       bar(3000, 4000, 103), bar(4000, 5000, 104)});

  // One order for every bar shown, those that ended at 1000, 3000, 4000, 5000.
  EXPECT_EQ(next, 4u);
}

// The events of its orders are not market data: a venue that drops the open
// orders when it goes down says so.
TEST(RunnerOutageHidesData, EventsOfOrdersStillArrive)
{
  struct Listener : IOrderExecutionListener
  {
    Listener() : IOrderExecutionListener(3) {}
    void onOrderEvent(const OrderEvent& ev) override
    {
      if (ev.status != OrderEventStatus::MARKET_POSITION_CHANGED)
      {
        lines.push_back(describe(ev));
      }
    }
    Trail lines;
  };
  Backtest test;
  Listener listener;
  test.runner.addExecutionListener(&listener);
  test.venue.scheduleOutage(atMs(1000), 1000 * kMsNs, OnOutage::CANCEL_ALL);
  test.strategy.tradeHook = [&](const TradeEvent& ev)
  {
    if (ev.trade.price == Price::fromDouble(100.0))
    {
      test.runner.executor().submitOrder(limit(1, Side::BUY, 1.0, 50.0));
    }
  };

  playRecords(test.runner, {trade(500, 100), trade(1500, 101), trade(2500, 102)});

  EXPECT_EQ(listener.lines, (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}));
}

// ===== What goes on over the whole tape =====

TEST(RunnerOutageHidesData, TheCountersCountTheWholeTape)
{
  Backtest test;
  test.outage(1200, 3200);

  runEach(recordRuns(),
          [&](const Play& play)
          {
            play(test.runner, tradesAndBooks());
            const BacktestState state = test.runner.state();
            EXPECT_EQ(state.eventCount, 10u);
            EXPECT_EQ(state.tradeCount, 5u);
            EXPECT_EQ(state.bookUpdateCount, 5u);
          });
  test.runner.runBars({bar(0, 1000, 100), bar(1000, 2000, 101), bar(2000, 3000, 102),
                       bar(3000, 4000, 103)});
  EXPECT_EQ(test.runner.state().eventCount, 4u);
}

TEST(RunnerOutageHidesData, TheEventCallbackGetsTheWholeTape)
{
  Backtest test;
  test.outage(1200, 3200);
  std::vector<int64_t> times;
  std::vector<uint64_t> counts;
  test.runner.setEventCallback(
      [&](const replay::ReplayEvent& ev, const BacktestState& state)
      {
        times.push_back((ev.timestamp_ns - kT0) / kMsNs);
        counts.push_back(state.eventCount);
      });

  playInteractive(test.runner, tradesAndBooks());

  EXPECT_EQ(times, (std::vector<int64_t>{0, 500, 1000, 1500, 2000, 2500, 3000, 3500, 4000, 4500}));
  EXPECT_EQ(counts, (std::vector<uint64_t>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10}));
}

// One lot bought at 100 before the outage is worth what the tape says last,
// though nobody was told.
TEST(RunnerOutageHidesData, AnOpenPositionIsValuedAtTheLastPriceOfTheTape)
{
  const auto unrealized = [](Backtest& test)
  { return test.runner.result().computeStats().unrealizedPnl; };
  {
    SCOPED_TRACE("trades");
    Backtest test;
    test.outage(1000, 5000);
    test.strategy.tradeHook = [&](const TradeEvent&)
    { test.buy(1, 1.0); };
    EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                           { playRecords(
                                 r, {trade(500, 100), trade(1500, 110), trade(2500, 120)}); }),
              (Trail{"500 trade 100"}));
    EXPECT_DOUBLE_EQ(unrealized(test), 20.0);
  }
  {
    SCOPED_TRACE("bars");
    Backtest test;
    test.outage(2500, 9000);
    test.strategy.barHook = [&](const BarEvent& ev)
    {
      if (ev.bar.close == Price::fromDouble(90.0))
      {
        test.buy(1, 1.0);
      }
    };
    EXPECT_EQ(test.heardIn([](BacktestRunner& r)
                           { r.runBars({bar(0, 1000, 90), bar(1000, 2000, 100),
                                        bar(2000, 3000, 110), bar(3000, 4000, 125)}); }),
              (Trail{"1000 bar 90", "2000 bar 100"}));
    EXPECT_DOUBLE_EQ(unrealized(test), 25.0);
  }
}

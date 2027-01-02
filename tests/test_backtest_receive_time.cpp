/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// BacktestConfig::strategyTime Receive, the records: the exchange takes one at
// its exchange time, the strategy when it arrives.

#include "lrvx/backtest/venue_stack.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include "support/receive_rig.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <limits>

using namespace lrvx;
using namespace lrvx::test_receive;

TEST(BacktestReceiveTime, EachRecordComesAtItsTimeOfReceiptAndNoneIsMissed)
{
  Rig rig(recorded());
  Tape tape;
  tape.trade(1, at(0), 100, at(30))
      .trade(3, at(10), 200, at(12))
      .book(1, at(20), 99, 101, at(50))
      .book(3, at(40), 199, 201, at(41), replay::EventType::BookTop)
      .trade(1, at(60), 102, at(90));
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log, (Log{"start", "12 trade 3 200", "30 trade 1 100",
                                   "41 top 3 | 199x5 | 201x5 seq 4 at 40",
                                   "50 book 1 | 99x5 | 101x5 seq 3 at 20", "90 trade 1 102",
                                   "90 stop"}));
}

TEST(BacktestReceiveTime, OnARandomTapeEachRecordComesOnceAtItsArrival)
{
  std::mt19937 rng(5);
  Rig rig(recorded());
  Tape tape;
  std::multimap<int64_t, std::string> expected;
  int64_t ms = 0;
  for (int i = 0; i < 3000; ++i)
  {
    ms += static_cast<int64_t>(rng() % 4);
    const int64_t arrival = ms + 1 + static_cast<int64_t>(rng() % 40);
    const SymbolId symbol = 1 + rng() % 4;
    tape.trade(symbol, at(ms), 100 + i * 0.01, at(arrival));
    std::ostringstream line;
    line << arrival << " trade " << symbol << " " << px(100 + i * 0.01).toDouble();
    expected.emplace(arrival, line.str());
  }
  rig.runner.run(tape);
  Log want{"start"};
  for (const auto& [when, line] : expected)
  {
    want.push_back(line);
  }
  ASSERT_EQ(rig.strategy.log.size(), want.size() + 1);
  rig.strategy.log.pop_back();
  EXPECT_EQ(rig.strategy.log, want);
}

TEST(BacktestReceiveTime, RecordsOfOneMomentKeepTheOrderOfTheTape)
{
  Rig rig(recorded());
  Tape tape;
  for (int i = 0; i < 40; ++i)
  {
    tape.trade(1 + i % 4, at(i), 100 + i, at(100));
  }
  rig.runner.run(tape);
  ASSERT_EQ(rig.strategy.log.size(), 42u);
  for (int i = 0; i < 40; ++i)
  {
    EXPECT_EQ(rig.strategy.log[1 + i],
              "100 trade " + std::to_string(1 + i % 4) + " " + std::to_string(100 + i));
  }
}

TEST(BacktestReceiveTime, ADrawnDelayOvertakesNothingOfItsExchange)
{
  Rig rig(std::make_shared<Delays>(std::deque<int64_t>{50 * kMs, 1 * kMs}));
  Tape tape;
  tape.trade(1, at(0), 100).trade(2, at(5), 200).trade(3, at(6), 300).book(1, at(60), 99, 101);
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log,
            (Log{"start", "7 trade 3 300", "50 trade 1 100", "50 trade 2 200",
                 "61 book 1 | 99x5 | 101x5 seq 4 at 60", "61 stop"}));
}

TEST(BacktestReceiveTime, RecordedTradesOvertakeAndTheBooksOfASymbolDoNot)
{
  Rig rig(recorded());
  Tape tape;
  tape.book(1, at(0), 99, 101, at(40))
      .book(1, at(1), 98, 102, at(20))
      .book(2, at(2), 97, 103, at(21))
      .trade(1, at(3), 100, at(10))
      .trade(1, at(4), 101, at(9));
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log,
            (Log{"start", "9 trade 1 101", "10 trade 1 100", "21 book 2 | 97x5 | 103x5 seq 3 at 2",
                 "40 book 1 | 99x5 | 101x5 seq 1 at 0", "40 book 1 | 98x5 | 102x5 seq 2 at 1",
                 "40 stop"}));
}

TEST(BacktestReceiveTime, EachExchangeHasItsOwnModel)
{
  Rig rig(Models{{"a", ways(50, 0, 0)}, {"b", recorded()}});
  Tape tape;
  tape.trade(1, at(0), 100, at(1)).trade(3, at(5), 300, at(9)).trade(4, at(6), 400, at(8));
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log, (Log{"start", "8 trade 4 400", "9 trade 3 300", "50 trade 1 100",
                                   "50 stop"}));
}

TEST(BacktestReceiveTime, AnInstantExchangeIsSeenAtOnceBesideASlowOne)
{
  Rig rig(Models{{"a", ways(0, 0, 0)}, {"b", ways(20, 0, 0)}});
  rig.strategy.onPrice = [&](SymbolId symbol, double)
  {
    if (symbol == 1)
    {
      rig.strategy.emitMarketBuy(1, qty(1));
    }
  };
  Tape tape;
  tape.book(3, at(0), 99, 100).book(1, at(5), 199, 200).trade(3, at(30), 100);
  rig.runner.run(tape);
  EXPECT_EQ(rig.orders(), (Log{"5 1 SUBMITTED", "5 1 ACCEPTED", "5 1 FILLED 200x1"}));
  EXPECT_EQ(rig.strategy.log[1], "5 book 1 | 199x5 | 200x5 seq 2 at 5");
}

TEST(BacktestReceiveTime, AnExchangeWithoutAModelFailsTheRunBeforeItsFirstRecord)
{
  Tape tape;
  tape.trade(1, at(0), 100);
  {
    Rig rig(Models{{"a", ways(1, 1, 1)}, {"c", ways(1, 1, 1)}});
    const std::string text = rig.refusal(tape);
    EXPECT_TRUE(has(text, "no latency model for the exchange 'b' of BTC (id 3)")) << text;
    EXPECT_TRUE(has(text, "'a', 'c'")) << text;
    EXPECT_TRUE(rig.strategy.log.empty());
    EXPECT_FALSE(rig.runner.state().isRunning);
  }
  {
    Rig rig(Models{{"a", ways(1, 1, 1)}}, {{"", "BTC"}});
    const std::string text = rig.refusal(tape);
    EXPECT_TRUE(has(text, "BTC (id 1) has no exchange name")) << text;
  }
  {
    // A record of a symbol that nobody has named before.
    Rig rig(Models{{"a", ways(1, 1, 1)}}, {{"a", "BTC"}});
    Tape stray;
    stray.trade(9, at(0), 100);
    const std::string text = rig.refusal(stray);
    EXPECT_TRUE(has(text, "symbol id 9 has no exchange name")) << text;
  }
}

TEST(BacktestReceiveTime, OneModelTakesSymbolsOfNoKnownExchangeAsOfOne)
{
  Rig rig(std::make_shared<Delays>(std::deque<int64_t>{50 * kMs, 1 * kMs}));
  struct Ids : IMarketDataSubscriber
  {
    std::vector<SymbolId> seen;
    SubscriberId id() const override { return 77; }
    void onTrade(const TradeEvent& ev) override { seen.push_back(ev.trade.symbol); }
  } subscriber;
  rig.runner.addMarketDataSubscriber(&subscriber);
  Tape tape;
  tape.trade(40, at(0), 100).trade(41, at(5), 200).trade(3, at(6), 300);
  rig.runner.run(tape);
  EXPECT_EQ(subscriber.seen, (std::vector<SymbolId>{3, 40, 41}));
}

TEST(BacktestReceiveTime, DelaysOutOfRangeAreKeptInIt)
{
  Rig rig(std::make_shared<Delays>(
      std::deque<int64_t>{-50, std::numeric_limits<int64_t>::max(), 1 * kMs}));
  Tape tape;
  tape.trade(1, at(0), 100).trade(1, at(1), 101).trade(3, at(2), 300);
  rig.runner.run(tape);
  ASSERT_EQ(rig.strategy.log.size(), 5u);
  EXPECT_EQ(rig.strategy.log[1], "0 trade 1 100");
  EXPECT_EQ(rig.strategy.log[2], "3 trade 3 300");
  EXPECT_TRUE(has(rig.strategy.log[3], "trade 1 101"));
}

// ── The clock of a recording ────────────────────────────────────────

TEST(BacktestReceiveTime, ARecordWithoutATimeOfReceiptFailsTheRun)
{
  Rig rig(recorded());
  Tape tape;
  tape.trade(3, at(0), 100, at(1)).book(3, at(1), 99, 100);
  const std::string text = rig.refusal(tape);
  EXPECT_TRUE(has(text, "the book record of 'b' at " + std::to_string(at(1)))) << text;
  EXPECT_TRUE(has(text, "does not say when it was received")) << text;
  EXPECT_FALSE(rig.runner.state().isRunning);
}

TEST(BacktestReceiveTime, AnArchiveIsNoRecordingOfTimesOfReceipt)
{
  for (const int same : {2, 3})
  {
    Rig rig(recorded());
    Tape tape;
    for (int i = 0; i < 4; ++i)
    {
      tape.trade(1, at(i), 100, i < same ? at(i) : at(i) + 1);
    }
    const std::string text = rig.refusal(tape);
    if (same == 2)
    {
      EXPECT_EQ(text, "");
      continue;
    }
    EXPECT_TRUE(has(text, "3 of 4 records of 'a'")) << text;
    EXPECT_TRUE(has(text, "no time of receipt")) << text;
  }
}

TEST(BacktestReceiveTime, AFewRecordsAheadOfTheirTimeAreCountedAndCannotBeEarly)
{
  Rig rig(recorded());
  Tape tape;
  for (int i = 0; i < 200; ++i)
  {
    const bool early = i == 50 || i == 100;
    tape.trade(1, at(10 * i), 100 + i, early ? at(10 * i - i / 50) : at(10 * i + 4));
  }
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log[51], "500 trade 1 150");
  EXPECT_EQ(rig.strategy.log[101], "1000 trade 1 200");
  const ReceiveStats a = rig.stats("a");
  EXPECT_EQ(a.records, 200u);
  EXPECT_EQ(a.earlyRecords, 2u);
  EXPECT_EQ(a.smallestDelayNs, -2 * kMs);
  EXPECT_EQ(rig.stats("b").records, 0u);
  EXPECT_EQ(rig.stats("b").smallestDelayNs, 0);
}

TEST(BacktestReceiveTime, MoreThanOneInAHundredAheadOfItsTimeFailsTheRunAtItsEnd)
{
  Rig rig(recorded());
  Tape tape;
  for (int i = 0; i < 299; ++i)
  {
    tape.trade(1, at(10 * i), 100, at(10 * i + (i % 100 == 0 ? -i / 100 - 1 : 4)));
  }
  const std::string text = rig.refusal(tape);
  EXPECT_TRUE(has(text, "3 of 299 records of 'a'")) << text;
  EXPECT_TRUE(has(text, "one by 3.000 ms")) << text;
  EXPECT_TRUE(has(text, "clock_offset")) << text;
  EXPECT_EQ(rig.runner.state().eventCount, 299u);
  EXPECT_FALSE(rig.runner.state().isRunning);
  // The strategy has not been stopped as after a good run.
  EXPECT_EQ(rig.strategy.log.size(), 300u);
}

TEST(BacktestReceiveTime, AClockThatIsWrongOnTheWholeStopsTheRunSoon)
{
  for (const bool isWrong : {true, false})
  {
    Rig rig(recorded());
    Tape tape;
    for (int i = 0; i < 5000; ++i)
    {
      const bool early = i % 2 == 1 || (isWrong && i == 0);
      tape.trade(1, at(10 * i), 100, at(10 * i + (early ? -3 : 3)));
    }
    EXPECT_TRUE(has(rig.refusal(tape), isWrong ? "501 of 1000" : "2500 of 5000"));
    EXPECT_EQ(rig.runner.state().eventCount, isWrong ? 1000u : 5000u);
  }
}

TEST(BacktestReceiveTime, AClockOffsetIsAddedToTheTimesOfReceipt)
{
  Rig rig(Models{{"a", recorded(0, 84)}, {"b", recorded()}});
  Tape tape;
  tape.trade(1, at(0), 100, at(-80)).trade(1, at(10), 101, at(-4)).trade(3, at(11), 300, at(12));
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log, (Log{"start", "4 trade 1 100", "12 trade 3 300", "80 trade 1 101",
                                   "80 stop"}));
  EXPECT_EQ(rig.stats("a").earlyRecords, 0u);
  EXPECT_EQ(rig.stats("a").smallestDelayNs, 4 * kMs);
}

TEST(BacktestReceiveTime, AnOldRecordThatCameLateIsTaken)
{
  Rig rig(recorded());
  Tape tape;
  tape.trade(1, at(0), 100, at(3'600'000)).trade(1, at(5), 101, at(6));
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log,
            (Log{"start", "6 trade 1 101", "3600000 trade 1 100", "3600000 stop"}));
}

TEST(BacktestReceiveTime, TheStatisticsSayHowLongTheRecordsOfEachExchangeTook)
{
  Rig rig(Models{{"a", recorded()}, {"b", ways(7, 0, 0)}});
  Tape tape;
  for (int i = 0; i < 1000; ++i)
  {
    // 10 to 11 ms, and 900 ms for 20 of them.
    tape.trade(1, at(10 * i), 100,
               i % 50 == 0 ? at(10 * i + 900) : at(10 * i + 10) + i * kMs / 1000);
    tape.trade(3, at(10 * i), 100);
  }
  rig.runner.run(tape);
  const std::vector<ReceiveStats> all = rig.runner.receiveStats();
  ASSERT_EQ(all.size(), 2u);
  EXPECT_EQ(all[0].exchange, "a");
  EXPECT_EQ(all[0].records, 1000u);
  EXPECT_NEAR(all[0].typicalDelayNs, 10.5 * kMs, 0.2 * kMs);
  EXPECT_NEAR(all[0].worst1PctDelayNs, 900 * kMs, 8 * kMs);
  EXPECT_EQ(all[0].smallestDelayNs, 10 * kMs + kMs / 1000);
  EXPECT_EQ(all[1].exchange, "b");
  EXPECT_EQ(all[1].records, 1000u);
  EXPECT_EQ(all[1].typicalDelayNs, 7 * kMs);
  EXPECT_EQ(all[1].worst1PctDelayNs, 7 * kMs);
  EXPECT_EQ(all[1].smallestDelayNs, 7 * kMs);
}

// ── The run ─────────────────────────────────────────────────────────

TEST(BacktestReceiveTime, RecordsNobodyGetsMoveTheClock)
{
  Rig rig(ways(10, 0, 0));
  Tape tape;
  tape.trade(1, at(0), 100).optionQuote(2, at(30)).optionQuote(2, at(31));
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log, (Log{"start", "10 trade 1 100", "31 stop"}));
  EXPECT_EQ(rig.stats("a").records, 1u);
  EXPECT_EQ(rig.runner.state().optionQuoteCount, 2u);
}

TEST(BacktestReceiveTime, AnOutageHidesWhatTheExchangeWouldHaveSentThen)
{
  const auto model = std::make_shared<Delays>(std::deque<int64_t>{20 * kMs});
  Rig rig(model);
  VenueAvailability venue;
  venue.scheduleOutage(at(10), 20 * kMs);
  rig.runner.executor().setVenueAvailability(&venue);
  Tape tape;
  // Sent before the outage and received in it; sent in it.
  tape.trade(1, at(5), 100).trade(1, at(15), 101).trade(1, at(40), 102);
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log, (Log{"start", "25 trade 1 100", "60 trade 1 102", "60 stop"}));
  EXPECT_EQ(model->asked, 2);
}

TEST(BacktestReceiveTime, ARunStartsWithNothingOnItsWay)
{
  Rig rig(recorded());
  Tape broken;
  broken.trade(1, at(0), 100, at(500)).trade(1, at(5), 101);
  EXPECT_FALSE(rig.refusal(broken).empty());
  rig.strategy.log.clear();
  Tape tape;
  tape.trade(1, at(0), 200, at(1)).trade(1, at(700), 201, at(702));
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log, (Log{"start", "1 trade 1 200", "702 trade 1 201", "702 stop"}));
  EXPECT_EQ(rig.stats("a").records, 2u);
}

TEST(BacktestReceiveTime, TheRunsWithoutRecordsRefuse)
{
  Rig rig(ways(1, 1, 1));
  Tape tape;
  EXPECT_THROW(rig.runner.runBars({}), std::invalid_argument);
  EXPECT_THROW(rig.runner.runTapeBars("none", std::chrono::seconds(1)), std::invalid_argument);
  EXPECT_THROW(rig.runner.runTapeBarsOnTicks("none", std::chrono::seconds(1)),
               std::invalid_argument);
  EXPECT_THROW(rig.runner.start(tape), std::invalid_argument);
  EXPECT_TRUE(rig.strategy.log.empty());
}

TEST(BacktestReceiveTime, AnExecutorOfOnesOwnIsRefused)
{
  struct Own : IOrderExecutor
  {
    void submitOrder(const Order&) override {}
  } own;
  Rig rig(ways(1, 1, 1));
  rig.runner.setExecutor(&own);
  Tape tape;
  tape.trade(1, at(0), 100);
  EXPECT_TRUE(has(rig.refusal(tape), "an executor of your own"));
  rig.runner.setExecutor(nullptr);
  EXPECT_EQ(rig.refusal(tape), "");

  VenueStack stack = VenueStack::binance_um_futures(7, 10'000.0);
  stack.executor().setLatencyModel(ways(0, 5, 0));
  rig.runner.setVenueStack(&stack);
  EXPECT_TRUE(has(rig.refusal(tape), "a latency model of its own"));
  stack.executor().setLatencyModel(nullptr);
  EXPECT_EQ(rig.refusal(tape), "");
}

TEST(BacktestReceiveTime, TheConfigSaysWhichModelsItCanNotUse)
{
  const auto refusal = [](StrategyTime time, std::shared_ptr<LatencyModel> one, Models each)
  {
    BacktestConfig config;
    config.strategyTime = time;
    config.latency = std::move(one);
    config.latencyByExchange = std::move(each);
    try
    {
      BacktestRunner runner(config);
    }
    catch (const std::invalid_argument& e)
    {
      return std::string(e.what());
    }
    return std::string{};
  };
  const auto model = ways(1, 1, 1);
  using enum StrategyTime;
  EXPECT_TRUE(has(refusal(Exchange, nullptr, {{"a", model}}), "for strategyTime Receive"));
  EXPECT_TRUE(has(refusal(Exchange, recorded(), {}), "RecordedLatency is for strategyTime"));
  EXPECT_TRUE(has(refusal(Receive, nullptr, {}), "needs a latency model"));
  EXPECT_TRUE(has(refusal(Receive, model, {{"a", model}}), "not both"));
  EXPECT_TRUE(has(refusal(Receive, nullptr, {{"a", nullptr}}), "is null"));
  EXPECT_EQ(refusal(Exchange, nullptr, {}), "");
  EXPECT_EQ(refusal(Exchange, model, {}), "");
  EXPECT_EQ(refusal(Receive, recorded(), {}), "");
  EXPECT_EQ(refusal(Receive, nullptr, {{"a", model}}), "");
}

TEST(BacktestReceiveTime, OffTheModelIsAskedForOrderDelaysAlone)
{
  const auto model = std::make_shared<Delays>(std::deque<int64_t>{20 * kMs}, 5 * kMs, 20 * kMs);
  BacktestConfig config;
  config.latency = model;
  Rig rig(config);
  rig.strategy.onPrice = [&](SymbolId symbol, double price)
  {
    if (price == 100)
    {
      rig.strategy.emitMarketBuy(symbol, qty(1));
    }
  };
  Tape tape;
  tape.trade(1, at(0), 100, at(50)).trade(1, at(5), 101, at(-50'000)).trade(1, at(9), 102);
  rig.runner.run(tape);
  EXPECT_EQ(rig.strategy.log.size(), 8u);
  EXPECT_EQ(rig.strategy.fills.size(), 1u);
  EXPECT_EQ(model->asked, 0);
  EXPECT_TRUE(rig.runner.receiveStats().empty());
}

TEST(BacktestReceiveTime, ARecordedLatencyHasNoFeedDelayOfItsOwn)
{
  RecordedLatency model(50, 84);
  EXPECT_EQ(model.orderDelay(), 50);
  EXPECT_EQ(model.clockOffset(), 84);
  EXPECT_THROW(model.feedDelay(), std::logic_error);
  EXPECT_THROW(model.fillDelay(), std::logic_error);
  EXPECT_THROW(RecordedLatency(-1), std::invalid_argument);
}

TEST(BacktestReceiveTime, MergedTapesAreOfTheExchangesTheyName)
{
  const auto root = std::filesystem::temp_directory_path() / "lrvx_receive_time_merged";
  std::filesystem::remove_all(root);
  const auto write = [&](const char* exchange, std::vector<int64_t> ms, double price)
  {
    replay::WriterConfig cfg;
    cfg.output_dir = root / exchange;
    cfg.create_index = false;
    cfg.metadata = replay::RecordingMetadata{};
    cfg.metadata->exchange = exchange;
    cfg.metadata->symbols.push_back({.symbol_id = 1, .name = "BTC"});
    std::filesystem::create_directories(cfg.output_dir);
    replay::BinaryLogWriter writer(cfg);
    for (const int64_t when : ms)
    {
      replay::TradeRecord r{};
      r.exchange_ts_ns = at(when);
      r.price_raw = Price::fromDouble(price++).raw();
      r.qty_raw = Quantity::fromDouble(1).raw();
      r.symbol_id = 1;
      writer.writeTrade(r);
    }
    writer.close();
    return cfg.output_dir;
  };
  const std::vector<std::filesystem::path> dirs{write("x", {0, 4}, 100), write("y", {2}, 200)};
  // The registry here calls both symbols of one exchange; the tapes know better.
  const Symbols symbols{{"z", "ONE"}, {"z", "TWO"}};
  Rig rig(std::make_shared<Delays>(std::deque<int64_t>{50 * kMs, 1 * kMs}), symbols);
  rig.runner.runTapes(dirs);
  EXPECT_EQ(rig.strategy.log, (Log{"start", "3 trade 2 200", "50 trade 1 100", "50 trade 1 101",
                                   "50 stop"}));
  Rig each(Models{{"x", ways(7, 0, 0)}, {"y", ways(3, 0, 0)}}, symbols);
  each.runner.runTapes(dirs);
  EXPECT_EQ(each.strategy.log,
            (Log{"start", "5 trade 2 200", "7 trade 1 100", "11 trade 1 101", "11 stop"}));
  // A run that did not start leaves no exchanges to the next one.
  each.runner.executor().setLatencyModel(ways(0, 5, 0));
  EXPECT_THROW(each.runner.runTapes(dirs), std::invalid_argument);
  each.runner.executor().setLatencyModel(nullptr);
  Tape other;
  other.trade(1, at(0), 100);
  EXPECT_TRUE(has(each.refusal(other), "z"));
  Rig lacking(Models{{"x", ways(7, 0, 0)}}, symbols);
  EXPECT_THROW(lacking.runner.runTapes(dirs), std::invalid_argument);
  EXPECT_TRUE(lacking.strategy.log.empty());
  std::filesystem::remove_all(root);
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/replay_connector.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include "lrvx/book/bus/book_update_bus.h"
#include "lrvx/book/bus/trade_bus.h"
#include "lrvx/common.h"
#include "lrvx/log/abstract_logger.h"
#include "lrvx/log/log_stream.h"
#include "lrvx/strategy/abstract_strategy.h"
#include "lrvx/util/memory/pool.h"

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <string_view>
#include <thread>
#include <vector>

using namespace lrvx;
using namespace lrvx::replay;

class ReplayConnectorTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _test_dir = std::filesystem::temp_directory_path() / "lrvx_replay_test";
    std::filesystem::remove_all(_test_dir);
    std::filesystem::create_directories(_test_dir);
  }

  void TearDown() override { std::filesystem::remove_all(_test_dir); }

  std::filesystem::path _test_dir;
};

class TestStrategy : public IStrategy
{
 public:
  SubscriberId id() const override { return 42; }

  void onTrade(const TradeEvent& event) override
  {
    ++trades_received;
    last_trade_price = event.trade.price;
  }

  void onBookUpdate(const BookUpdateEvent& event) override
  {
    ++book_updates_received;
    if (!event.update.bids.empty())
    {
      last_bid = event.update.bids[0].price;
    }
  }

  std::atomic<int> trades_received{0};
  std::atomic<int> book_updates_received{0};
  Price last_trade_price{};
  Price last_bid{};
};

TEST_F(ReplayConnectorTest, BasicReplay)
{
  // First, write some test data
  {
    WriterConfig config{.output_dir = _test_dir};
    BinaryLogWriter writer(config);

    for (int i = 0; i < 10; ++i)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = 1000000000 + i * 1000000;
      trade.price_raw = (50000LL + i) * 1000000LL;
      trade.qty_raw = 1000000;
      trade.symbol_id = 1;
      trade.side = 1;
      writer.writeTrade(trade);
    }
    writer.close();
  }

  // Create replay connector
  ReplayConnectorConfig config{
      .data_dir = _test_dir,
      .speed = ReplaySpeed::max(),
  };

  auto replay = std::make_unique<ReplayConnector>(config);

  // Track received events
  std::atomic<int> trade_count{0};
  replay->setCallbacks(
      [](const BookUpdateEvent&) {},
      [&](const TradeEvent& event)
      {
        ++trade_count;
        EXPECT_EQ(event.trade.symbol, 1u);
      });

  replay->start();

  // Wait for replay to finish
  while (!replay->isFinished())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  replay->stop();

  EXPECT_EQ(trade_count.load(), 10);
}

TEST_F(ReplayConnectorTest, ReplayWithBuses)
{
  // Write test data
  {
    WriterConfig config{.output_dir = _test_dir};
    BinaryLogWriter writer(config);

    for (int i = 0; i < 5; ++i)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = 1000000000 + i * 1000000;
      trade.price_raw = 50000LL * 1000000LL;
      trade.symbol_id = 1;
      writer.writeTrade(trade);
    }

    for (int i = 0; i < 3; ++i)
    {
      BookRecordHeader header{};
      header.exchange_ts_ns = 2000000000 + i * 1000000;
      header.symbol_id = 1;
      header.bid_count = 1;
      header.ask_count = 1;
      header.type = 0;

      std::vector<replay::BookLevel> bids = {{50000LL * 1000000LL, 1000000LL}};
      std::vector<replay::BookLevel> asks = {{50001LL * 1000000LL, 1000000LL}};
      writer.writeBook(header, bids, asks);
    }
    writer.close();
  }

  // Set up buses and strategy
  BookUpdateBus bookBus;
  TradeBus tradeBus;

  bookBus.enableDrainOnStop();
  tradeBus.enableDrainOnStop();

  TestStrategy strategy;
  bookBus.subscribe(&strategy);
  tradeBus.subscribe(&strategy);

  // Create replay connector
  ReplayConnectorConfig config{
      .data_dir = _test_dir,
      .speed = ReplaySpeed::max(),
  };

  auto replay = std::make_unique<ReplayConnector>(config);

  using BookUpdatePool = pool::Pool<BookUpdateEvent, 7>;
  BookUpdatePool bookPool;

  replay->setCallbacks(
      [&](const BookUpdateEvent& event)
      {
        auto handle = bookPool.acquire();
        if (handle)
        {
          (*handle)->update = event.update;
          (*handle)->seq = event.seq;
          bookBus.publish(std::move(*handle));
        }
      },
      [&](const TradeEvent& event)
      { tradeBus.publish(event); });

  // Start everything
  bookBus.start();
  tradeBus.start();
  replay->start();

  // Wait for replay to finish
  while (!replay->isFinished())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  replay->stop();
  tradeBus.stop();
  bookBus.stop();

  EXPECT_EQ(strategy.trades_received.load(), 5);
  EXPECT_EQ(strategy.book_updates_received.load(), 3);
}

TEST_F(ReplayConnectorTest, DataRange)
{
  // Write test data with known time range
  {
    WriterConfig config{.output_dir = _test_dir};
    BinaryLogWriter writer(config);

    TradeRecord trade{};
    trade.exchange_ts_ns = 1000;
    trade.symbol_id = 1;
    writer.writeTrade(trade);

    trade.exchange_ts_ns = 9000;
    writer.writeTrade(trade);

    writer.close();
  }

  ReplayConnectorConfig config{.data_dir = _test_dir};
  auto replay = std::make_unique<ReplayConnector>(config);

  replay->setCallbacks([](const BookUpdateEvent&) {}, [](const TradeEvent&) {});

  replay->start();

  // Wait a bit for reader to initialize
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  auto range = replay->dataRange();
  ASSERT_TRUE(range.has_value());
  EXPECT_EQ(range->start_ns, 1000);
  EXPECT_EQ(range->end_ns, 9000);

  replay->stop();
}

TEST_F(ReplayConnectorTest, SpeedChange)
{
  // Write some events
  {
    WriterConfig config{.output_dir = _test_dir};
    BinaryLogWriter writer(config);

    for (int i = 0; i < 10; ++i)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = i * 100000000;  // 100ms apart
      trade.symbol_id = 1;
      writer.writeTrade(trade);
    }
    writer.close();
  }

  ReplayConnectorConfig config{
      .data_dir = _test_dir,
      .speed = ReplaySpeed::max(),
  };

  auto replay = std::make_unique<ReplayConnector>(config);

  std::atomic<int> count{0};
  replay->setCallbacks([](const BookUpdateEvent&) {}, [&](const TradeEvent&)
                       { ++count; });

  replay->start();

  // Change speed mid-replay
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  replay->setSpeed(ReplaySpeed::fast(100.0));

  while (!replay->isFinished())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  replay->stop();

  EXPECT_EQ(count.load(), 10);
}

TEST_F(ReplayConnectorTest, ExchangeId)
{
  ReplayConnectorConfig config{.data_dir = _test_dir};
  auto replay = std::make_unique<ReplayConnector>(config);

  EXPECT_EQ(replay->exchangeId(), "replay");
  EXPECT_FALSE(replay->isLive());
}

TEST_F(ReplayConnectorTest, CurrentPosition)
{
  // Write events with increasing timestamps
  {
    WriterConfig config{.output_dir = _test_dir};
    BinaryLogWriter writer(config);

    for (int i = 1; i <= 5; ++i)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = i * 1000000000LL;  // 1s, 2s, 3s, 4s, 5s
      trade.symbol_id = 1;
      writer.writeTrade(trade);
    }
    writer.close();
  }

  ReplayConnectorConfig config{
      .data_dir = _test_dir,
      .speed = ReplaySpeed::max(),
  };

  auto replay = std::make_unique<ReplayConnector>(config);

  int64_t last_pos = 0;
  replay->setCallbacks([](const BookUpdateEvent&) {},
                       [&](const TradeEvent&)
                       { last_pos = replay->currentPosition(); });

  replay->start();

  while (!replay->isFinished())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  replay->stop();

  EXPECT_EQ(last_pos, 5000000000LL);  // Last event timestamp
}

TEST_F(ReplayConnectorTest, SeekTo)
{
  // Write events with index for seeking
  {
    WriterConfig config{
        .output_dir = _test_dir,
        .create_index = true,
        .index_interval = 10,
    };
    BinaryLogWriter writer(config);

    for (int i = 1; i <= 100; ++i)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = i * 1000000000LL;  // 1s, 2s, ..., 100s
      trade.symbol_id = 1;
      trade.price_raw = i * 1000000LL;
      writer.writeTrade(trade);
    }
    writer.close();
  }

  ReplayConnectorConfig config{
      .data_dir = _test_dir,
      .speed = ReplaySpeed::max(),
  };

  auto replay = std::make_unique<ReplayConnector>(config);

  std::atomic<int64_t> first_received_ts{0};
  std::atomic<int> trade_count{0};

  replay->setCallbacks([](const BookUpdateEvent&) {},
                       [&](const TradeEvent& ev)
                       {
                         int64_t expected = 0;
                         first_received_ts.compare_exchange_strong(expected, ev.trade.exchangeTsNs.raw());
                         ++trade_count;
                       });

  // Seek before starting
  EXPECT_TRUE(replay->seekTo(50LL * 1000000000LL));  // Seek to 50s

  replay->start();

  while (!replay->isFinished())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  replay->stop();

  // Should have received events from ~50s onwards
  EXPECT_GE(first_received_ts.load(), 50LL * 1000000000LL);
  EXPECT_LE(trade_count.load(), 60);  // Approx 50 events (50s to 100s) + some tolerance
}

// ── Pace, pauses and the end ──────────────────────────────────────────
//
// The recordings here have pauses of an hour, so a replay thread that does not
// wake up is a test that does not end in time.

namespace
{

constexpr int64_t kStart = 1'700'000'000'000'000'000LL;
constexpr int64_t kSecond = 1'000'000'000LL;
constexpr int64_t kHour = 3600 * kSecond;

class ErrorCounter final : public ILogger
{
 public:
  ErrorCounter() { setGlobalLogger(this); }
  ~ErrorCounter() override { setGlobalLogger(nullptr); }

  void info(std::string_view) override {}
  void warn(std::string_view) override {}
  void error(std::string_view) override { ++errors; }

  std::atomic<int> errors{0};
};

template <typename Condition>
bool waitFor(Condition condition)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!condition())
  {
    if (std::chrono::steady_clock::now() > deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

}  // namespace

class ReplayPaceTest : public ReplayConnectorTest
{
 protected:
  // One trade at each of these times after kStart.
  void record(const std::vector<int64_t>& offsets)
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _test_dir});
    for (int64_t offset : offsets)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = kStart + offset;
      trade.recv_ts_ns = trade.exchange_ts_ns;
      trade.price_raw = 1000000;
      trade.qty_raw = 1000000;
      trade.symbol_id = 1;
      writer.writeTrade(trade);
    }
    writer.close();
  }

  std::unique_ptr<ReplayConnector> replayAt(ReplaySpeed speed)
  {
    auto replay = std::make_unique<ReplayConnector>(
        ReplayConnectorConfig{.data_dir = _test_dir, .speed = speed});
    replay->setCallbacks([](const BookUpdateEvent&) {}, [this](const TradeEvent&)
                         { ++_trades; });
    return replay;
  }

  std::atomic<int> _trades{0};
};

TEST_F(ReplayPaceTest, SeekAfterTheEndPlaysFromThere)
{
  std::vector<int64_t> offsets;
  for (int i = 0; i < 100; ++i)
  {
    offsets.push_back(i * kSecond);
  }
  record(offsets);

  auto replay = replayAt(ReplaySpeed::max());
  replay->start();
  ASSERT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));
  EXPECT_EQ(_trades.load(), 100);

  for (int64_t from : {0, 60})
  {
    _trades = 0;
    EXPECT_TRUE(replay->seekTo(kStart + from * kSecond));
    ASSERT_TRUE(waitFor([&]
                        { return replay->isFinished(); }));
    EXPECT_EQ(_trades.load(), 100 - from);
  }

  replay->stop();
  EXPECT_FALSE(replay->seekTo(kStart));
  EXPECT_TRUE(replay->isFinished());
}

TEST_F(ReplayPaceTest, DataRangeIsRightWhileTheTapeIsSoughtAfterItsEnd)
{
  record({0, kSecond, 2 * kSecond});

  auto replay = replayAt(ReplaySpeed::max());
  replay->start();
  ASSERT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));

  std::atomic<bool> done{false};
  std::atomic<int> seeks{0};
  std::thread seeker([&]
                     {
                       while (!done.load())
                       {
                         replay->seekTo(kStart);
                         ++seeks;
                         waitFor([&]
                                 { return replay->isFinished(); });
                       } });

  int wrong = 0;
  int answers = 0;
  for (; answers < 1000 || seeks.load() < 50; ++answers)
  {
    const auto range = replay->dataRange();
    wrong += !range || range->start_ns != kStart || range->end_ns != kStart + 2 * kSecond;
  }
  done = true;
  seeker.join();
  EXPECT_EQ(wrong, 0) << "of " << answers;

  replay->stop();
}

TEST_F(ReplayPaceTest, SeekDuringAPauseTakesEffectAtOnce)
{
  record({0, kHour});
  auto replay = replayAt(ReplaySpeed::realtime());
  replay->start();
  ASSERT_TRUE(waitFor([&]
                      { return _trades == 1; }));
  EXPECT_FALSE(replay->isFinished());

  EXPECT_TRUE(replay->seekTo(kStart + kHour));
  EXPECT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));
  EXPECT_EQ(_trades.load(), 2);
}

TEST_F(ReplayPaceTest, MaxSpeedDuringAPauseTakesEffectAtOnce)
{
  record({0, kHour, 2 * kHour});
  auto replay = replayAt(ReplaySpeed::realtime());
  replay->start();
  ASSERT_TRUE(waitFor([&]
                      { return _trades == 1; }));

  replay->setSpeed(ReplaySpeed::max());
  EXPECT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));
  EXPECT_EQ(_trades.load(), 3);
}

TEST_F(ReplayPaceTest, StopDuringAPauseReturnsAtOnce)
{
  record({0, kHour});
  auto replay = replayAt(ReplaySpeed::realtime());
  replay->start();
  ASSERT_TRUE(waitFor([&]
                      { return _trades == 1; }));

  const auto before = std::chrono::steady_clock::now();
  replay->stop();
  EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::seconds(30));
  EXPECT_EQ(_trades.load(), 1);
}

TEST_F(ReplayPaceTest, ASlowerSpeedCountsFromTheChange)
{
  // The hour takes 1 s. At the new speed the last 36 s take 1 s. Counted from
  // the start of the recording, they would be due after 100 s.
  record({0, kHour, kHour + 36 * kSecond});
  auto replay = replayAt(ReplaySpeed::fast(3600));
  replay->setCallbacks([](const BookUpdateEvent&) {},
                       [&](const TradeEvent&)
                       {
                         if (++_trades == 2)
                         {
                           replay->setSpeed(ReplaySpeed::fast(36));
                         }
                       });
  replay->start();
  EXPECT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));
  EXPECT_EQ(_trades.load(), 3);
}

TEST_F(ReplayPaceTest, AFasterSpeedDoesNotCatchUp)
{
  // At the new speed an hour takes 0.25 s. Counted from the start of the
  // replay, the 0.5 s before the change would stand for the first two hours.
  record({0, kHour, 2 * kHour, 3 * kHour, 4 * kHour});
  auto replay = replayAt(ReplaySpeed::fast(0.001));
  replay->start();
  ASSERT_TRUE(waitFor([&]
                      { return _trades == 1; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(500));

  const auto before = std::chrono::steady_clock::now();
  replay->setSpeed(ReplaySpeed::fast(4 * 3600));
  ASSERT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));
  EXPECT_GT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds(900));
  EXPECT_EQ(_trades.load(), 5);
}

TEST_F(ReplayPaceTest, ARecordingThatCannotBeReadIsFinished)
{
  ErrorCounter log;
  record({0, kSecond});
  auto replay = replayAt(ReplaySpeed::max());
  replay->start();
  ASSERT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));
  EXPECT_EQ(log.errors.load(), 0);

  // The directory goes away before a seek opens it again.
  std::filesystem::remove_all(_test_dir);
  _trades = 0;
  EXPECT_TRUE(replay->seekTo(kStart));
  EXPECT_TRUE(waitFor([&]
                      { return replay->isFinished(); }));
  EXPECT_EQ(_trades.load(), 0);
  EXPECT_EQ(log.errors.load(), 1);
  replay->stop();

  auto missing = replayAt(ReplaySpeed::max());
  EXPECT_THROW(missing->start(), TapeDirectoryNotFoundError);
  EXPECT_TRUE(missing->isFinished());
  EXPECT_EQ(log.errors.load(), 2);
}

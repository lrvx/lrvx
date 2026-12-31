/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A logger may use the object a line is about, or wait for a thread that does:
// a Python one waits for the GIL. So no line is logged under the lock of the
// object that logs it.

#include "lrvx/execution/order_tracker.h"
#include "lrvx/log/log_stream.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/binary_log_recorder_hook.h"
#include "lrvx/replay/recording_metadata.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "support/file_size_cap.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using namespace lrvx;
using namespace lrvx::replay;

// Runs `question` for every warning and error, before the call that logs it
// goes on. On a thread of its own, which a lock held by the logging one stops:
// that thread is waited for once the lock is free again.
class AskingLog : public ILogger
{
 public:
  explicit AskingLog(std::function<void()> question) : _question(std::move(question))
  {
    setGlobalLogger(this);
  }
  ~AskingLog() override { setGlobalLogger(nullptr); }
  AskingLog(const AskingLog&) = delete;
  AskingLog& operator=(const AskingLog&) = delete;

  void info(std::string_view) override {}
  void warn(std::string_view) override { ask(); }
  void error(std::string_view) override { ask(); }

  // How many lines there were since the last call, and how many of them found
  // the object free.
  std::pair<int, int> linesAndAnswers()
  {
    _asked.clear();
    return {std::exchange(_lines, 0), std::exchange(_answers, 0)};
  }

 private:
  void ask()
  {
    ++_lines;
    _asked.push_back(std::async(std::launch::async, _question));
    // As long as it takes: the limit is for an object that is locked.
    _answers += _asked.back().wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  }

  std::function<void()> _question;
  std::vector<std::future<void>> _asked;
  int _lines{0};
  int _answers{0};
};

constexpr std::pair<int, int> kOneLineAnswered{1, 1};

Order orderOf(OrderId id)
{
  Order order;
  order.id = id;
  order.symbol = 7;
  order.side = Side::BUY;
  order.price = Price::fromDouble(100.0);
  order.quantity = Quantity::fromDouble(1.0);
  return order;
}

TEST(LogOutsideLocks, OrderTracker)
{
  constexpr OrderId kUnknown = 9;
  constexpr TimePoint kBeforeAnyOrder{};
  const Quantity one = Quantity::fromDouble(1.0);
  OrderTracker tracker(2);
  ASSERT_TRUE(tracker.onSubmitted(orderOf(1), "ex-1"));
  ASSERT_TRUE(tracker.onSubmitted(orderOf(2), "ex-2"));
  AskingLog log([&]
                { tracker.activeOrderCount(); });
  const std::vector<std::pair<std::string, std::function<bool()>>> refused{
      {"submitted, no room", [&]
       { return tracker.onSubmitted(orderOf(3), "ex-3"); }},
      {"submitted twice", [&]
       { return tracker.onSubmitted(orderOf(1), "ex-1"); }},
      {"replaced, no room", [&]
       { return tracker.onReplaced(kUnknown, orderOf(3), "ex-3"); }},
      {"replaced by one that is there", [&]
       { return tracker.onReplaced(kUnknown, orderOf(1), "ex-1"); }},
      {"filled", [&]
       { return tracker.onFilled(kUnknown, one); }},
      {"pending cancel", [&]
       { return tracker.onPendingCancel(kUnknown); }},
      {"canceled", [&]
       { return tracker.onCanceled(kUnknown); }},
      {"expired", [&]
       { return tracker.onExpired(kUnknown); }},
      {"rejected", [&]
       { return tracker.onRejected(kUnknown, "no funds"); }},
      {"exchange order id", [&]
       { return tracker.onExchangeOrderId(kUnknown, "ex-9"); }},
      {"rejected, about an earlier order", [&]
       { return tracker.onRejected(1, "no funds", kBeforeAnyOrder); }},
      {"exchange order id, about an earlier order", [&]
       { return tracker.onExchangeOrderId(1, "ex-1", kBeforeAnyOrder); }},
  };

  for (const auto& [name, call] : refused)
  {
    EXPECT_FALSE(call()) << name;
    EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered) << name;
  }
  EXPECT_TRUE(tracker.onRejected(1, "no funds"));
  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered) << "rejected, known";
  EXPECT_FALSE(tracker.onFilled(1, one));
  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered) << "filled after the end";
}

class LogOutsideLocksOfAWriter : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    _dir = std::filesystem::temp_directory_path() /
           (std::string("lrvx_log_outside_locks_") + info->name());
    std::filesystem::remove_all(_dir);
    std::filesystem::create_directories(_dir);
  }
  void TearDown() override { std::filesystem::remove_all(_dir); }

  WriterConfig config() const
  {
    RecordingMetadata metadata;
    metadata.symbols = {{1, "BTCUSDT", "BTC", "USDT", 2, 5}};
    return WriterConfig{.output_dir = _dir, .output_filename = "tape.lrvx", .metadata = metadata};
  }

  // What stops metadata.json from being written again.
  void blockTheMetadata() const
  {
    const auto file = RecordingMetadata::metadataPath(_dir);
    std::filesystem::remove(file);
    std::filesystem::create_directories(file / "in the way");
  }

  std::filesystem::path _dir;
};

TradeRecord aTrade()
{
  TradeRecord trade{};
  trade.exchange_ts_ns = 1;
  trade.price_raw = 100;
  trade.qty_raw = 1;
  trade.symbol_id = 1;
  return trade;
}

TEST_F(LogOutsideLocksOfAWriter, NoSegmentCanBeOpened)
{
  const std::vector<std::pair<std::string, std::function<bool(BinaryLogWriter&)>>> writes{
      {"trade", [](BinaryLogWriter& w)
       { return w.writeTrade(aTrade()); }},
      {"book", [](BinaryLogWriter& w)
       {
         BookRecordHeader header{};
         header.symbol_id = 1;
         return w.writeBook(header, {}, {});
       }},
      {"option quote", [](BinaryLogWriter& w)
       { return w.writeOptionQuote({}); }},
      {"pool state", [](BinaryLogWriter& w)
       {
         const std::byte payload{};
         PoolStateRecordHeader header{};
         header.payload_len = 1;
         return w.writePoolState(header, &payload, 1);
       }},
  };
  std::filesystem::create_directory(_dir / config().output_filename);
  for (const auto& [name, write] : writes)
  {
    BinaryLogWriter writer(config());
    AskingLog log([&]
                  { writer.failed(); });
    EXPECT_FALSE(write(writer)) << name;
    EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered) << name;
  }
}

TEST_F(LogOutsideLocksOfAWriter, TheMetadataCannotBeWrittenAtTheEnd)
{
  BinaryLogWriter writer(config());
  ASSERT_TRUE(writer.writeTrade(aTrade()));
  blockTheMetadata();
  AskingLog log([&]
                { writer.failed(); });

  writer.close();

  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered);
}

// A warning, and nothing failed.
TEST_F(LogOutsideLocksOfAWriter, TheDirectoryHasSegmentsNobodyDescribes)
{
  {
    WriterConfig other = config();
    other.output_filename = "other.lrvx";
    other.metadata.reset();
    BinaryLogWriter writer(other);
    ASSERT_TRUE(writer.writeTrade(aTrade()));
  }
  std::filesystem::remove(RecordingMetadata::metadataPath(_dir));
  BinaryLogWriter writer(config());
  AskingLog log([&]
                { writer.failed(); });

  EXPECT_TRUE(writer.writeTrade(aTrade()));

  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered);
  EXPECT_FALSE(writer.failed()) << writer.failure();
}

#ifndef _WIN32
TEST_F(LogOutsideLocksOfAWriter, TheDiskIsFullOnAFlush)
{
  BinaryLogWriter writer(config());
  ASSERT_TRUE(writer.writeTrade(aTrade()));
  AskingLog log([&]
                { writer.failed(); });
  {
    const test_support::FileSizeCap full(10);
    writer.flush();
  }
  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered);
}
#endif

// It calls its writer under a lock of its own.
class LogOutsideLocksOfARecorder : public LogOutsideLocksOfAWriter
{
 protected:
  void SetUp() override
  {
    LogOutsideLocksOfAWriter::SetUp();
    _recorder.emplace(BinaryLogRecorderHookConfig{.output_dir = _dir, .metadata = config().metadata});
    _recorder->start();
  }
  void TearDown() override
  {
    _recorder.reset();
    LogOutsideLocksOfAWriter::TearDown();
  }

  void record() { _recorder->onTrade(1, 100, 1, true, 1, 1); }

  void putAFileInPlaceOfTheDirectory() const
  {
    std::filesystem::remove_all(_dir);
    std::ofstream(_dir) << "in the way";
  }

  std::optional<BinaryLogRecorderHook> _recorder;
};

TEST_F(LogOutsideLocksOfARecorder, ATradeThatCannotBeWritten)
{
  putAFileInPlaceOfTheDirectory();
  AskingLog log([&]
                { _recorder->stats(); });

  record();

  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered);
  EXPECT_EQ(_recorder->stats().errors, 1u);
}

TEST_F(LogOutsideLocksOfARecorder, ABookUpdateThatCannotBeWritten)
{
  putAFileInPlaceOfTheDirectory();
  AskingLog log([&]
                { _recorder->stats(); });

  _recorder->onBookUpdate(1, 1, nullptr, 0, nullptr, 0, 1, 1);

  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered);
  EXPECT_EQ(_recorder->stats().errors, 1u);
}

TEST_F(LogOutsideLocksOfARecorder, TheMetadataCannotBeWrittenAtTheEnd)
{
  record();
  ASSERT_EQ(_recorder->stats().errors, 0u);
  blockTheMetadata();
  AskingLog log([&]
                { _recorder->stats(); });

  _recorder->stop();

  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered);
  EXPECT_EQ(_recorder->stats().errors, 1u);
}

#ifndef _WIN32
TEST_F(LogOutsideLocksOfARecorder, TheDiskIsFullOnAFlush)
{
  record();
  AskingLog log([&]
                { _recorder->stats(); });
  {
    const test_support::FileSizeCap full(10);
    _recorder->flush();
  }
  EXPECT_EQ(log.linesAndAnswers(), kOneLineAnswered);
}
#endif

}  // namespace

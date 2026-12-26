/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The preagg_bars command line tool, run as a process: what it writes for a
// recorded tape, and which arguments and tapes it refuses.

#include "lrvx/aggregator/bar.h"
#include "lrvx/aggregator/timeframe.h"
#include "lrvx/backtest/mmap_bar_storage.h"
#include "lrvx/engine/engine_config.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

constexpr int64_t kSecondNs = 1'000'000'000;
// 20 seconds into a minute, so the first bar of every timeframe is a partial one.
constexpr int64_t kFirstTradeNs = 1'700'000'000 * kSecondNs;
// One trade a second, more of them than the bar bus has slots.
constexpr int kTrades = 10'000;
static_assert(kTrades > config::DEFAULT_EVENTBUS_CAPACITY);

struct RunResult
{
  int exitCode{-1};
  std::string output;
};

replay::TradeRecord tradeAt(int i, uint32_t symbolId)
{
  replay::TradeRecord trade{};
  trade.exchange_ts_ns = kFirstTradeNs + i * kSecondNs;
  trade.recv_ts_ns = trade.exchange_ts_ns;
  trade.price_raw = Price::fromDouble(100.0 + (i * 7) % 31).raw();
  trade.qty_raw = Quantity::fromDouble(1.0 + i % 3).raw();
  trade.trade_id = static_cast<uint64_t>(i + 1);
  trade.symbol_id = symbolId;
  trade.side = i % 3 == 0 ? 0 : 1;  // 0 is a buy
  return trade;
}

class PreaggBarsTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _root = std::filesystem::temp_directory_path() / ("lrvx_preagg_bars_" + std::to_string(getpid()));
    std::filesystem::remove_all(_root);
    std::filesystem::create_directories(_root);
  }

  void TearDown() override { std::filesystem::remove_all(_root); }

  std::filesystem::path tape() const { return _root / "tape"; }
  std::filesystem::path bars() const { return _root / "bars"; }

  void record(const std::vector<replay::TradeRecord>& trades) const
  {
    replay::WriterConfig config;
    config.output_dir = tape();
    replay::BinaryLogWriter writer(config);
    for (const auto& trade : trades)
    {
      ASSERT_TRUE(writer.writeTrade(trade));
    }
    writer.close();
  }

  std::vector<replay::TradeRecord> recordOneSymbol() const
  {
    std::vector<replay::TradeRecord> trades;
    for (int i = 0; i < kTrades; ++i)
    {
      trades.push_back(tradeAt(i, 1));
    }
    record(trades);
    return trades;
  }

  RunResult run(const std::string& timeframes) const
  {
    const auto log = _root / "output.txt";
    const std::string command = "'" LRVX_PREAGG_BARS_BIN "' '" + tape().string() + "' '" +
                                bars().string() + "' " + timeframes + " > '" + log.string() +
                                "' 2>&1";
    const int status = std::system(command.c_str());
    std::ifstream in(log);
    std::ostringstream text;
    text << in.rdbuf();
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, text.str()};
  }

  std::filesystem::path _root;
};

void expectBars(const std::filesystem::path& dir, int seconds,
                const std::vector<replay::TradeRecord>& trades)
{
  SCOPED_TRACE("timeframe " + std::to_string(seconds) + "s");

  std::vector<Bar> want;
  int64_t bucket = -1;
  for (const auto& trade : trades)
  {
    const Price price = Price::fromRaw(trade.price_raw);
    const Volume volume = price * Quantity::fromRaw(trade.qty_raw);
    const int64_t at = trade.exchange_ts_ns / (seconds * kSecondNs);
    if (at != bucket)
    {
      bucket = at;
      Bar bar;
      bar.open = bar.high = bar.low = price;
      want.push_back(bar);
    }
    Bar& bar = want.back();
    bar.high = std::max(bar.high, price);
    bar.low = std::min(bar.low, price);
    bar.close = price;
    bar.volume += volume;
    if (trade.side == 0)
    {
      bar.buyVolume += volume;
    }
    bar.tradeCount += Quantity::fromRaw(1);
  }

  const MmapBarStorage storage(dir);
  const auto got = storage.getBars(TimeframeId::time(std::chrono::seconds(seconds)));
  ASSERT_EQ(got.size(), want.size());
  for (size_t i = 0; i < want.size(); ++i)
  {
    SCOPED_TRACE("bar " + std::to_string(i));
    ASSERT_EQ(got[i].open.raw(), want[i].open.raw());
    ASSERT_EQ(got[i].high.raw(), want[i].high.raw());
    ASSERT_EQ(got[i].low.raw(), want[i].low.raw());
    ASSERT_EQ(got[i].close.raw(), want[i].close.raw());
    ASSERT_EQ(got[i].volume.raw(), want[i].volume.raw());
    ASSERT_EQ(got[i].buyVolume.raw(), want[i].buyVolume.raw());
    ASSERT_EQ(got[i].tradeCount.raw(), want[i].tradeCount.raw());
  }
}

TEST_F(PreaggBarsTest, WritesEveryBarOfEveryTimeframe)
{
  const auto trades = recordOneSymbol();

  const RunResult result = run("1 60 300");

  EXPECT_EQ(result.exitCode, 0) << result.output;
  expectBars(bars(), 1, trades);
  expectBars(bars(), 60, trades);
  expectBars(bars(), 300, trades);
}

TEST_F(PreaggBarsTest, SecondRunReplacesTheFiles)
{
  const auto trades = recordOneSymbol();

  ASSERT_EQ(run("60").exitCode, 0);
  const RunResult second = run("60");

  EXPECT_EQ(second.exitCode, 0) << second.output;
  expectBars(bars(), 60, trades);
}

TEST_F(PreaggBarsTest, RepeatedTimeframeIsWrittenOnce)
{
  const auto trades = recordOneSymbol();

  const RunResult result = run("60 60");

  EXPECT_EQ(result.exitCode, 0) << result.output;
  expectBars(bars(), 60, trades);
}

TEST_F(PreaggBarsTest, RefusesATimeframeThatIsNotAPositiveWholeNumber)
{
  recordOneSymbol();

  for (const std::string bad : {"0", "-60", "1.5", "60s", "abc", "''", "99999999999"})
  {
    SCOPED_TRACE(bad);
    const RunResult result = run("60 " + bad);
    const std::string shown = bad == "''" ? "" : bad;
    EXPECT_EQ(result.exitCode, 1);
    EXPECT_NE(result.output.find("Invalid timeframe '" + shown + "'"), std::string::npos)
        << result.output;
    EXPECT_FALSE(std::filesystem::exists(bars()));
  }
}

TEST_F(PreaggBarsTest, RefusesATapeWithTwoSymbols)
{
  record({tradeAt(0, 1), tradeAt(1, 1), tradeAt(2, 2)});

  const RunResult result = run("60");

  EXPECT_EQ(result.exitCode, 1);
  EXPECT_NE(result.output.find("more than one symbol (ids 1 and 2)"), std::string::npos)
      << result.output;
  EXPECT_FALSE(std::filesystem::exists(bars() / "bars_60s.bin"));
}

TEST_F(PreaggBarsTest, TapeWithoutTradesIsAnError)
{
  replay::WriterConfig config;
  config.output_dir = tape();
  replay::BinaryLogWriter writer(config);
  replay::BookRecordHeader header{};
  header.exchange_ts_ns = kFirstTradeNs;
  header.recv_ts_ns = kFirstTradeNs;
  header.symbol_id = 1;
  header.bid_count = 1;
  header.ask_count = 1;
  const std::vector<replay::BookLevel> bids{{Price::fromDouble(100.0).raw(), Quantity::fromDouble(1.0).raw()}};
  const std::vector<replay::BookLevel> asks{{Price::fromDouble(101.0).raw(), Quantity::fromDouble(1.0).raw()}};
  ASSERT_TRUE(writer.writeBook(header, bids, asks));
  writer.close();

  const RunResult result = run("60");

  EXPECT_EQ(result.exitCode, 1);
  EXPECT_NE(result.output.find("No trades found"), std::string::npos) << result.output;
}

}  // namespace

// tests/test_recorder_restart.cpp
//
// BinaryLogRecorderHook stopped and started again, or started in a directory
// that holds a recording: one tape comes of it, whose metadata.json names every
// symbol, or the recorder refuses to begin. And what its stats say about events
// that did not reach the disk.

#include "lrvx/replay/binary_log_recorder_hook.h"
#include "support/captured_log.h"
#include "support/recordings.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;
using lrvx::test_support::CapturedLog;

namespace
{

constexpr const char* kLongAgo = "2001-01-01T00:00:00.000Z";

// The update types of the recorder callback.
constexpr uint8_t kDelta = 0;
constexpr uint8_t kSnapshot = 1;
constexpr uint8_t kTop = 2;

void sendTrades(BinaryLogRecorderHook& hook, int first, int count, uint32_t symbol)
{
  for (int i = first; i < first + count; ++i)
  {
    const auto t = trade(i, symbol).trade;
    hook.onTrade(symbol, t.price_raw, t.qty_raw, i % 2 == 0, t.exchange_ts_ns, t.recv_ts_ns);
  }
}

void sendBook(BinaryLogRecorderHook& hook, int i, uint8_t update_type, uint32_t symbol)
{
  const std::array<BookLevel, 2> bids{{{99'000, 5}, {98'999, 6}}};
  const std::array<BookLevel, 1> asks{{{101'000, 7}}};
  const int64_t ts = kBase + i * kStep;
  hook.onBookUpdate(symbol, update_type, bids.data(), static_cast<uint32_t>(bids.size()),
                    asks.data(), static_cast<uint32_t>(asks.size()), ts, ts + 1);
}

class RecorderRestart : public SegmentFilesTest
{
 protected:
  static BinaryLogRecorderHookConfig into(const fs::path& dir,
                                          std::optional<RecordingMetadata> metadata = std::nullopt)
  {
    return BinaryLogRecorderHookConfig{.output_dir = dir, .metadata = std::move(metadata)};
  }

  // A directory with four trades of BTCUSDT; the file says that there are 100
  // trades and no book updates.
  fs::path earlier(const std::string& name) const
  {
    const fs::path dir = fresh(name);
    describe(dir);
    return dir;
  }

  static void describe(const fs::path& dir)
  {
    writeSegment(dir / "earlier.lrvx", {trade(0), trade(1), trade(2), trade(3)});
    auto metadata = bybitPerpetual({kBtc});
    metadata.has_trades = true;
    metadata.total_trades = 100;
    ASSERT_TRUE(metadata.save(metadataOf(dir)));
  }
};

// ---- runs of one recorder --------------------------------------------------

TEST_F(RecorderRestart, SymbolsOfEveryRunAreInTheFile)
{
  const fs::path dir = _dir / "tape";
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({})));
  hook.addSymbol(kBtc);
  hook.start();
  hook.addSymbol(kEth);
  sendTrades(hook, 0, 2, 1);
  sendTrades(hook, 2, 1, 2);
  hook.stop();
  EXPECT_FALSE(hook.isRecording());
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_EQ(fileIn(dir).total_trades, 3u);

  hook.addSymbol(kSol);
  sendTrades(hook, 50, 5, 1);  // nobody records them
  hook.start();
  EXPECT_TRUE(hook.isRecording());
  sendTrades(hook, 3, 2, 3);
  hook.stop();

  const auto file = fileIn(dir);
  EXPECT_EQ(namesOf(file), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}, {3, "SOLUSDT"}}));
  EXPECT_EQ(file.exchange, "bybit");
  EXPECT_EQ(file.total_trades, 5u);
  EXPECT_EQ(segmentsIn(dir).size(), 2u);
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, 2)},
                                   {"ETHUSDT", pricesOf(2, 1)},
                                   {"SOLUSDT", pricesOf(3, 2)}}));
  EXPECT_EQ(hook.stats().trades_written, 5u);
  EXPECT_EQ(hook.stats().errors, 0u);
}

// The symbols of a run are not said again before the next one.
TEST_F(RecorderRestart, ASymbolAddedDuringARunStaysForAllThatFollow)
{
  const fs::path dir = _dir / "tape";
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({})));
  for (int run = 0; run < 3; ++run)
  {
    hook.start();
    if (run == 0)
    {
      hook.addSymbol(kBtc);
    }
    sendTrades(hook, run, 1, 1);
    hook.stop();
    EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}}));
    // Alone in the directory the file is all the next run has to go by.
    if (run == 1)
    {
      fs::remove_all(dir);
    }
  }
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(2, 1)}}));
}

TEST_F(RecorderRestart, StatsGoOnOverAllRuns)
{
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path dir = fresh("tape");
    auto config = into(dir, bybitPerpetual({kBtc}));
    config.compression = compression;
    BinaryLogRecorderHook hook(config);
    const auto run = [&]
    {
      sendTrades(hook, 0, 4, 1);
      sendBook(hook, 4, kSnapshot, 1);
      sendBook(hook, 5, kDelta, 1);
      sendBook(hook, 6, kTop, 1);
      hook.stop();
    };
    hook.start();
    run();
    const auto first = hook.stats();
    EXPECT_EQ(first.trades_written, 4u);
    EXPECT_EQ(first.book_updates_written, 3u);
    EXPECT_EQ(first.segments_created, 1u);
    EXPECT_GT(first.bytes_written, 0u);

    hook.start();
    const auto between = hook.stats();
    EXPECT_EQ(between.trades_written, first.trades_written);
    EXPECT_EQ(between.book_updates_written, first.book_updates_written);
    EXPECT_EQ(between.segments_created, first.segments_created);
    EXPECT_EQ(between.bytes_written, first.bytes_written);

    // The same events again.
    run();
    const auto both = hook.stats();
    EXPECT_EQ(both.trades_written, 8u);
    EXPECT_EQ(both.book_updates_written, 6u);
    EXPECT_EQ(both.segments_created, 2u);
    EXPECT_EQ(both.bytes_written, 2 * first.bytes_written);
    EXPECT_EQ(both.errors, 0u);
    EXPECT_EQ(fileIn(dir).total_trades, 8u);
    EXPECT_EQ(fileIn(dir).total_book_updates, 6u);
  }
}

TEST_F(RecorderRestart, RunsAddToTheCountsOfTheEarlierRecording)
{
  const fs::path dir = earlier("tape");
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kEth})));
  hook.start();
  sendTrades(hook, 10, 3, 2);
  hook.stop();
  EXPECT_EQ(fileIn(dir).total_trades, 103u);
  hook.start();
  sendTrades(hook, 13, 2, 2);
  sendBook(hook, 15, kTop, 2);
  hook.stop();

  const auto file = fileIn(dir);
  EXPECT_EQ(file.total_trades, 105u);
  EXPECT_EQ(file.total_book_updates, 1u);
  EXPECT_TRUE(file.has_trades);
  EXPECT_TRUE(file.has_book_tops);
  EXPECT_FALSE(file.has_book_snapshots || file.has_book_deltas);
  EXPECT_EQ(tradesIn(dir),
            (ByName{{"BTCUSDT", pricesOf(0, 4)}, {"ETHUSDT", pricesOf(10, 5)}}));
  // Stats are the recorder's own.
  EXPECT_EQ(hook.stats().trades_written, 5u);
}

TEST_F(RecorderRestart, TheStartOfTheRecordingIsTheFirst)
{
  const fs::path dir = _dir / "tape";
  auto metadata = bybitPerpetual({kBtc});
  metadata.recording_start = kLongAgo;
  {
    BinaryLogRecorderHook hook(into(dir, metadata));
    hook.start();
    sendTrades(hook, 0, 1, 1);
    hook.stop();
  }
  metadata.recording_start.clear();
  {
    BinaryLogRecorderHook hook(into(dir, metadata));
    hook.start();
    sendTrades(hook, 1, 1, 1);
    hook.stop();
  }
  EXPECT_EQ(fileIn(dir).recording_start, kLongAgo);
  EXPECT_GT(fileIn(dir).recording_end, kLongAgo);

  // Without one given it is the time of the first start.
  const fs::path other = _dir / "other";
  BinaryLogRecorderHook hook(into(other, metadata));
  hook.start();
  sendTrades(hook, 0, 1, 1);
  hook.stop();
  const std::string start = fileIn(other).recording_start;
  EXPECT_GT(start, kLongAgo);
  hook.start();
  sendTrades(hook, 1, 1, 1);
  hook.stop();
  EXPECT_EQ(fileIn(other).recording_start, start);
}

TEST_F(RecorderRestart, StartingOrStoppingTwiceDoesNothing)
{
  const fs::path dir = _dir / "tape";
  std::string text;
  {
    BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc})));
    hook.stop();
    EXPECT_FALSE(fs::exists(dir));
    hook.start();
    sendTrades(hook, 0, 2, 1);
    hook.start();
    EXPECT_TRUE(hook.isRecording());
    sendTrades(hook, 2, 2, 1);
    hook.stop();
    EXPECT_EQ(segmentsIn(dir).size(), 1u);
    EXPECT_EQ(hook.stats().trades_written, 4u);
    EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, 4)}}));

    text = "edited after the recording";
    spit(metadataOf(dir), text);
    hook.stop();
    EXPECT_EQ(slurp(metadataOf(dir)), text);
    EXPECT_EQ(hook.stats().trades_written, 4u);
  }
  EXPECT_EQ(slurp(metadataOf(dir)), text);
}

// ---- nothing recorded ------------------------------------------------------

TEST_F(RecorderRestart, ARecorderNeverStartedLeavesNothing)
{
  const fs::path dir = _dir / "tape";
  {
    BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc})));
    hook.addSymbol(kEth);
    sendTrades(hook, 0, 2, 1);
    sendBook(hook, 2, kSnapshot, 1);
    hook.flush();
    EXPECT_EQ(hook.stats().trades_written, 0u);
    EXPECT_EQ(hook.stats().errors, 0u);
    EXPECT_FALSE(hook.isRecording());
    hook.stop();
  }
  EXPECT_FALSE(fs::exists(dir));

  // Nor does it touch what is there.
  const fs::path other = earlier("other");
  const auto before = listing(other);
  {
    BinaryLogRecorderHook hook(into(other, bybitPerpetual({kEth})));
    hook.addSymbol(kSol);
  }
  EXPECT_TRUE(untouched(before, other));
}

TEST_F(RecorderRestart, ARunWithoutEventsWritesTheFile)
{
  const fs::path dir = _dir / "tape";
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc})));
  hook.start();
  hook.addSymbol(kEth);
  hook.stop();
  EXPECT_TRUE(segmentsIn(dir).empty());
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_EQ(fileIn(dir).total_trades, 0u);
  EXPECT_FALSE(fileIn(dir).has_trades);
  EXPECT_EQ(hook.stats().segments_created, 0u);

  const fs::path other = earlier("other");
  BinaryLogRecorderHook beside(into(other, bybitPerpetual({kEth})));
  beside.start();
  beside.stop();
  EXPECT_EQ(namesOf(fileIn(other)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_EQ(fileIn(other).total_trades, 100u);
}

// ---- what cannot be one tape -----------------------------------------------

TEST_F(RecorderRestart, AConflictWithTheDirectoryIsRefusedByTheConstructor)
{
  const fs::path dir = earlier("tape");
  const auto before = listing(dir);
  const auto names = refusalOf([&]
                               { BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kEthAsOne}))); });
  EXPECT_EQ(names.code, "E_INPUT_004");
  EXPECT_TRUE(contains(names.message, "Symbol 1 is BTCUSDT (bybit perpetual) in " +
                                          metadataOf(dir).string() +
                                          " and ETHUSDT (bybit perpetual) in this recording"))
      << names.message;

  auto elsewhere = bybitPerpetual({kEth});
  elsewhere.exchange = "binance";
  const auto venue = refusalOf([&]
                               { BinaryLogRecorderHook hook(into(dir, elsewhere)); });
  EXPECT_EQ(venue.code, "E_INPUT_004");
  EXPECT_TRUE(mentions(venue.message, metadataOf(dir)));
  EXPECT_TRUE(untouched(before, dir));
}

TEST_F(RecorderRestart, AnUnreadableFileIsRefusedByTheConstructor)
{
  const fs::path dir = earlier("tape");
  spit(metadataOf(dir), "{\"exchange\": ");
  const auto before = listing(dir);
  const auto refusal = refusalOf([&]
                                 { BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc}))); });
  EXPECT_EQ(refusal.code, "E_INPUT_002");
  EXPECT_TRUE(mentions(refusal.message, metadataOf(dir)));
  EXPECT_TRUE(untouched(before, dir));
}

TEST_F(RecorderRestart, AFileSpoiledBetweenTheRunsIsRefusedWithTheNextSymbol)
{
  const fs::path dir = earlier("tape");
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc})));
  hook.start();
  sendTrades(hook, 10, 1, 1);
  hook.stop();
  spit(metadataOf(dir), "{");
  EXPECT_EQ(refusalOf([&]
                      { hook.addSymbol(kEth); })
                .code,
            "E_INPUT_002");
  EXPECT_EQ(slurp(metadataOf(dir)), "{");
}

TEST_F(RecorderRestart, ARefusedRecorderCreatesNoDirectory)
{
  const fs::path dir = _dir / "tape";
  const auto refusal = refusalOf([&]
                                 { BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc, kEthAsOne}))); });
  EXPECT_EQ(refusal.code, "E_INPUT_004");
  EXPECT_TRUE(contains(refusal.message, "BTCUSDT")) << refusal.message;
  EXPECT_TRUE(contains(refusal.message, "ETHUSDT")) << refusal.message;
  EXPECT_FALSE(fs::exists(dir));
}

TEST_F(RecorderRestart, ARefusedSymbolLeavesTheRecordingAsItWas)
{
  for (const bool others : {false, true})
  {
    SCOPED_TRACE(others ? "beside another recording" : "in an empty directory");
    const fs::path dir = others ? earlier("tape") : fresh("tape");
    // One that the file of the directory names, or one that this recording does.
    const SymbolInfo own = others ? kEth : kBtc;
    BinaryLogRecorderHook hook(into(dir, bybitPerpetual({})));
    hook.addSymbol(own);
    const auto refused = [&](const char* when)
    {
      SCOPED_TRACE(when);
      const auto refusal = refusalOf([&]
                                     { hook.addSymbol(kEthAsOne); });
      EXPECT_EQ(refusal.code, "E_INPUT_004");
      EXPECT_TRUE(contains(refusal.message, "Symbol 1 is BTCUSDT")) << refusal.message;
      EXPECT_TRUE(contains(refusal.message, "ETHUSDT")) << refusal.message;
      EXPECT_TRUE(contains(refusal.message, "in this recording")) << refusal.message;
    };
    refused("before the start");
    EXPECT_FALSE(hook.isRecording());
    hook.start();
    refused("before the first event");
    sendTrades(hook, 10, 1, own.symbol_id);
    refused("after an event");
    EXPECT_TRUE(hook.isRecording());
    sendTrades(hook, 11, 1, own.symbol_id);
    hook.stop();
    refused("after the end");
    hook.start();
    sendTrades(hook, 12, 1, own.symbol_id);
    hook.stop();

    EXPECT_EQ(hook.stats().errors, 0u);
    EXPECT_EQ(hook.stats().trades_written, 3u);
    EXPECT_EQ(namesOf(fileIn(dir)),
              others ? (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}) : (Names{{1, "BTCUSDT"}}));
    const auto read = tradesIn(dir);
    ASSERT_EQ(read.count(own.name), 1u);
    EXPECT_EQ(read.at(own.name), pricesOf(10, 3));
  }
}

// ---- a start that fails ----------------------------------------------------

TEST_F(RecorderRestart, AStartThatThrowsLeavesTheRecorderStopped)
{
  const fs::path in_the_way = _dir / "day";
  const fs::path dir = in_the_way / "tape";
  spit(in_the_way, "a file");
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc})));
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    EXPECT_ANY_THROW(hook.start());
    EXPECT_FALSE(hook.isRecording());
    sendTrades(hook, 50, 2, 1);
    EXPECT_NO_THROW(hook.stop());
  }
  EXPECT_EQ(hook.stats().trades_written, 0u);

  hook.addSymbol(kEth);
  fs::remove(in_the_way);
  hook.start();
  EXPECT_TRUE(hook.isRecording());
  sendTrades(hook, 0, 2, 1);
  sendTrades(hook, 2, 1, 2);
  hook.stop();
  EXPECT_EQ(hook.stats().trades_written, 3u);
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, 2)}, {"ETHUSDT", pricesOf(2, 1)}}));
}

// The directory was free when the recorder was made.
TEST_F(RecorderRestart, AConflictFoundAtTheStartLeavesTheRecorderStopped)
{
  const fs::path dir = fresh("tape");
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kEthAsOne})));
  describe(dir);
  const auto before = listing(dir);
  const auto refusal = refusalOf([&]
                                 { hook.start(); });
  EXPECT_EQ(refusal.code, "E_INPUT_004");
  EXPECT_TRUE(mentions(refusal.message, metadataOf(dir)));
  EXPECT_FALSE(hook.isRecording());
  sendTrades(hook, 50, 2, 1);
  hook.stop();
  EXPECT_TRUE(untouched(before, dir));

  fresh("tape");
  hook.start();
  EXPECT_TRUE(hook.isRecording());
  sendTrades(hook, 10, 2, 1);
  hook.stop();
  EXPECT_EQ(tradesIn(dir), (ByName{{"ETHUSDT", pricesOf(10, 2)}}));
}

// ---- events that did not reach the disk ------------------------------------

TEST_F(RecorderRestart, RefusedEventsAreErrors)
{
  const CapturedLog log;
  const fs::path dir = fresh("tape");
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc})));
  hook.start();
  // No segment can be opened while a file has the place of the directory.
  fs::remove_all(dir);
  spit(dir, "in the way");
  sendTrades(hook, 50, 1, 1);
  const uint64_t one = hook.stats().errors;
  EXPECT_GE(one, 1u);
  sendTrades(hook, 51, 1, 1);
  sendBook(hook, 52, kSnapshot, 1);
  EXPECT_EQ(hook.stats().errors, one + 2);
  EXPECT_EQ(hook.stats().trades_written, 0u);
  EXPECT_EQ(hook.stats().book_updates_written, 0u);

  fs::remove(dir);
  fs::create_directory(dir);
  sendTrades(hook, 0, 2, 1);
  hook.stop();
  EXPECT_EQ(hook.stats().errors, one + 2);
  EXPECT_EQ(hook.stats().trades_written, 2u);
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, 2)}}));
  // What was not written is not in the file either.
  EXPECT_EQ(fileIn(dir).total_trades, 2u);
  EXPECT_FALSE(fileIn(dir).has_book_snapshots);

  // A run without a loss does not take back what the one before lost.
  hook.start();
  EXPECT_EQ(hook.stats().errors, one + 2);
  sendTrades(hook, 2, 1, 1);
  hook.stop();
  EXPECT_EQ(hook.stats().errors, one + 2);
  EXPECT_EQ(hook.stats().trades_written, 3u);
}

TEST_F(RecorderRestart, AFileThatCannotBeWrittenIsAnError)
{
  const CapturedLog log;
  const fs::path dir = fresh("tape");
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({kBtc})));
  hook.start();
  fs::create_directory(metadataOf(dir));
  spit(metadataOf(dir) / "note.txt", "mine");
  sendTrades(hook, 0, 2, 1);
  EXPECT_NO_THROW(hook.stop());
  EXPECT_GE(hook.stats().errors, 1u);
  EXPECT_EQ(hook.stats().trades_written, 2u);
  EXPECT_EQ(CapturedLog::mentioning(log.errors(), metadataOf(dir).string()), 1u)
      << joined(log.errors());
}

#ifndef _WIN32
TEST_F(RecorderRestart, ALostBufferIsAnError)
{
  for (const bool at_stop : {false, true})
  {
    for (const auto compression : kCompressions)
    {
      SCOPED_TRACE(std::string(nameOf(compression)) + (at_stop ? ", at stop()" : ", at flush()"));
      const CapturedLog log;
      const fs::path dir = fresh("tape");
      auto config = into(dir, bybitPerpetual({kBtc}));
      config.compression = compression;
      BinaryLogRecorderHook hook(config);
      hook.start();
      sendTrades(hook, 0, 20, 1);
      EXPECT_EQ(hook.stats().errors, 0u);
      bool capped = false;
      {
        const FileSizeCap cap(10);
        capped = cap.set();
        if (at_stop)
        {
          hook.stop();
        }
        else
        {
          hook.flush();
        }
      }
      ASSERT_TRUE(capped);
      hook.stop();
      const uint64_t lost = hook.stats().errors;
      EXPECT_GE(lost, 1u);
      EXPECT_FALSE(log.errors().empty());

      hook.start();
      sendTrades(hook, 20, 1, 1);
      hook.stop();
      EXPECT_EQ(hook.stats().errors, lost);
    }
  }
}
#endif

// ---- a process that is killed ----------------------------------------------

// What it leaves is the directory as it is while the recorder runs.
TEST_F(RecorderRestart, AKilledRecorderLeavesATapeWithNames)
{
  const fs::path dir = earlier("tape");
  BinaryLogRecorderHook hook(into(dir, bybitPerpetual({})));
  hook.start();
  hook.addSymbol(kEth);
  sendTrades(hook, 10, 5, 2);
  hook.flush();
  const fs::path left = fresh("left");
  fs::copy(dir, left, fs::copy_options::recursive);
  EXPECT_EQ(namesOf(fileIn(left)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_EQ(fileIn(left).total_trades, 0u);
  EXPECT_EQ(tradesIn(left), (ByName{{"BTCUSDT", pricesOf(0, 4)}, {"ETHUSDT", pricesOf(10, 5)}}));

  // The next process goes on in it.
  BinaryLogRecorderHook next(into(left, bybitPerpetual({kSol})));
  next.start();
  sendTrades(next, 20, 1, 3);
  next.stop();
  EXPECT_EQ(namesOf(fileIn(left)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}, {3, "SOLUSDT"}}));
  EXPECT_EQ(tradesIn(left), (ByName{{"BTCUSDT", pricesOf(0, 4)},
                                    {"ETHUSDT", pricesOf(10, 5)},
                                    {"SOLUSDT", pricesOf(20, 1)}}));
}

}  // namespace

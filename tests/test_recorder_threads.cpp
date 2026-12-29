// tests/test_recorder_threads.cpp
//
// BinaryLogRecorderHook used from several threads at once: events come from
// some, while others ask for stats, add symbols, flush, stop and start. No
// event is lost, none is written after stop() has returned, and the stats, the
// tape and metadata.json agree in the end.

#include "lrvx/replay/binary_log_recorder_hook.h"
#include "support/recordings.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;

namespace
{

// Close together, so that events that threads wrote in another order than
// their times are still within what a reader puts in order.
constexpr int64_t kMicrosecond = 1000;

void sendTrade(BinaryLogRecorderHook& hook, uint32_t symbol, int64_t number)
{
  const int64_t ts = kBase + number * kMicrosecond;
  hook.onTrade(symbol, number + 1, 1, true, ts, ts);
}

void sendBook(BinaryLogRecorderHook& hook, uint32_t symbol, int64_t number)
{
  const std::array<BookLevel, 1> bids{{{99'000, 5}}};
  const std::array<BookLevel, 1> asks{{{101'000, 7}}};
  const int64_t ts = kBase + number * kMicrosecond;
  hook.onBookUpdate(symbol, 1, bids.data(), 1, asks.data(), 1, ts, ts);
}

SymbolInfo symbolNamed(uint32_t id) { return {id, "S" + std::to_string(id), "", "USDT", 2, 2}; }

// Threads that go on until the test is through with them, also when it leaves
// early.
class Crew
{
 public:
  Crew() = default;
  ~Crew() { dismiss(); }
  Crew(const Crew&) = delete;
  Crew& operator=(const Crew&) = delete;

  // `work` is done again and again.
  template <typename Work>
  void add(Work work)
  {
    _threads.emplace_back(
        [this, work]() mutable
        {
          try
          {
            while (!_done.load())
            {
              work();
              std::this_thread::yield();
            }
          }
          catch (const std::exception&)
          {
            _thrown.fetch_add(1);
          }
        });
  }
  void dismiss()
  {
    _done.store(true);
    for (auto& thread : _threads)
    {
      thread.join();
    }
    _threads.clear();
  }
  int thrown() const { return _thrown.load(); }

 private:
  std::atomic<bool> _done{false};
  std::atomic<int> _thrown{0};
  std::vector<std::thread> _threads;
};

// Asks for the stats and notes whether a count ever went back.
class Watcher
{
 public:
  Watcher(BinaryLogRecorderHook& hook, std::atomic<int>& went_back)
      : _hook(&hook), _went_back(&went_back)
  {
  }
  void operator()()
  {
    const RecorderStats now = _hook->stats();
    if (now.trades_written < _last.trades_written ||
        now.book_updates_written < _last.book_updates_written ||
        now.bytes_written < _last.bytes_written ||
        now.segments_created < _last.segments_created || now.errors < _last.errors)
    {
      _went_back->fetch_add(1);
    }
    _last = now;
    (void)_hook->isRecording();
    (void)_hook->currentSegmentPath();
  }

 private:
  BinaryLogRecorderHook* _hook;
  std::atomic<int>* _went_back;
  RecorderStats _last;
};

std::map<std::string, uint64_t> sizesIn(const fs::path& dir)
{
  std::map<std::string, uint64_t> out;
  for (const auto& entry : fs::directory_iterator(dir))
  {
    out[entry.path().filename().string()] = fs::file_size(entry.path());
  }
  return out;
}

size_t countOf(const ByName& events)
{
  size_t out = 0;
  for (const auto& [name, values] : events)
  {
    out += values.size();
  }
  return out;
}

bool same(const RecorderStats& a, const RecorderStats& b)
{
  return a.trades_written == b.trades_written && a.book_updates_written == b.book_updates_written &&
         a.bytes_written == b.bytes_written && a.segments_created == b.segments_created &&
         a.errors == b.errors;
}

class RecorderThreads : public SegmentFilesTest
{
};

TEST_F(RecorderThreads, NoEventIsLostWhileOthersAskAddAndFlush)
{
  constexpr int kFeeds = 3;
  constexpr int kEvents = 5000;  // of each feed, every tenth a book update
  constexpr uint32_t kAdded = 200;
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path dir = fresh("tape");
    auto metadata = bybitPerpetual({});
    for (uint32_t feed = 0; feed < kFeeds; ++feed)
    {
      metadata.symbols.push_back(symbolNamed(1 + feed));
    }
    BinaryLogRecorderHook hook(BinaryLogRecorderHookConfig{.output_dir = dir,
                                                           .max_segment_bytes = 100'000,
                                                           .compression = compression,
                                                           .metadata = metadata});
    hook.start();
    std::atomic<int> went_back{0};
    std::atomic<int> refused{0};
    {
      Crew crew;
      crew.add(Watcher(hook, went_back));
      crew.add([&]
               { hook.flush(); });
      std::vector<std::thread> threads;
      for (int feed = 0; feed < kFeeds; ++feed)
      {
        threads.emplace_back(
            [&, feed]
            {
              for (int i = 0; i < kEvents; ++i)
              {
                const int64_t number = int64_t{i} * kFeeds + feed;
                if (i % 10 == 9)
                {
                  sendBook(hook, 1 + static_cast<uint32_t>(feed), number);
                }
                else
                {
                  sendTrade(hook, 1 + static_cast<uint32_t>(feed), number);
                }
              }
            });
      }
      threads.emplace_back(
          [&]
          {
            for (uint32_t i = 0; i < kAdded; ++i)
            {
              try
              {
                hook.addSymbol(symbolNamed(100 + i));
              }
              catch (const std::exception&)
              {
                refused.fetch_add(1);
              }
            }
          });
      for (auto& thread : threads)
      {
        thread.join();
      }
      crew.dismiss();
      EXPECT_EQ(crew.thrown(), 0);
    }
    hook.stop();
    EXPECT_EQ(went_back.load(), 0);
    EXPECT_EQ(refused.load(), 0);

    constexpr uint64_t kBooks = kFeeds * (kEvents / 10);
    constexpr uint64_t kTrades = kFeeds * kEvents - kBooks;
    const auto stats = hook.stats();
    EXPECT_EQ(stats.trades_written, kTrades);
    EXPECT_EQ(stats.book_updates_written, kBooks);
    EXPECT_EQ(stats.errors, 0u);
    EXPECT_EQ(stats.segments_created, segmentsIn(dir).size());
    const auto file = fileIn(dir);
    EXPECT_EQ(file.symbols.size(), kFeeds + kAdded);
    EXPECT_EQ(file.total_trades, kTrades);
    EXPECT_EQ(file.total_book_updates, kBooks);

    const auto read = tradesIn(dir);
    for (int feed = 0; feed < kFeeds; ++feed)
    {
      std::vector<int64_t> expected;
      for (int i = 0; i < kEvents; ++i)
      {
        if (i % 10 != 9)
        {
          expected.push_back(int64_t{i} * kFeeds + feed + 1);
        }
      }
      const std::string name = symbolNamed(1 + static_cast<uint32_t>(feed)).name;
      ASSERT_EQ(read.count(name), 1u);
      EXPECT_TRUE(read.at(name) == expected)
          << name << ": " << read.at(name).size() << " trades of " << expected.size();
    }
    EXPECT_EQ(countOf(booksIn(dir)), kBooks);
  }
}

TEST_F(RecorderThreads, NoEventIsWrittenAfterStopHasReturned)
{
  constexpr int kFeeds = 2;
  constexpr int kRounds = 30;
  constexpr int kOwnTrades = 3;
  const fs::path dir = _dir / "tape";
  BinaryLogRecorderHook hook(
      BinaryLogRecorderHookConfig{.output_dir = dir, .metadata = bybitPerpetual({kBtc, kEth})});

  std::atomic<int64_t> number{0};
  std::array<std::atomic<uint64_t>, kFeeds> calls{};
  std::atomic<int> went_back{0};
  Crew crew;
  for (auto& made : calls)
  {
    crew.add(
        [&]
        {
          sendTrade(hook, kBtc.symbol_id, number.fetch_add(1));
          made.fetch_add(1);
        });
  }
  crew.add(Watcher(hook, went_back));

  for (int round = 0; round < kRounds; ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    hook.start();
    EXPECT_TRUE(hook.isRecording());
    for (int i = 0; i < kOwnTrades; ++i)
    {
      sendTrade(hook, kEth.symbol_id, number.fetch_add(1));
    }
    hook.addSymbol(symbolNamed(100 + static_cast<uint32_t>(round)));
    hook.stop();
    EXPECT_FALSE(hook.isRecording());
    const auto stats = hook.stats();
    const auto files = sizesIn(dir);

    // Of two calls that end after this point the second began after it too.
    std::array<uint64_t, kFeeds> before{};
    for (int feed = 0; feed < kFeeds; ++feed)
    {
      before[feed] = calls[feed].load();
    }
    for (int feed = 0; feed < kFeeds; ++feed)
    {
      while (calls[feed].load() < before[feed] + 2)
      {
        std::this_thread::yield();
      }
    }
    EXPECT_TRUE(same(hook.stats(), stats));
    EXPECT_TRUE(sizesIn(dir) == files);
  }
  crew.dismiss();
  EXPECT_EQ(crew.thrown(), 0);
  EXPECT_EQ(went_back.load(), 0);

  const auto stats = hook.stats();
  EXPECT_EQ(stats.errors, 0u);
  EXPECT_EQ(stats.segments_created, segmentsIn(dir).size());
  const auto file = fileIn(dir);
  EXPECT_EQ(file.symbols.size(), 2u + kRounds);
  EXPECT_EQ(file.total_trades, stats.trades_written);
  const auto read = tradesIn(dir);
  EXPECT_EQ(countOf(read), stats.trades_written);
  ASSERT_EQ(read.count("ETHUSDT"), 1u);
  EXPECT_EQ(read.at("ETHUSDT").size(), static_cast<size_t>(kRounds * kOwnTrades));
}

TEST_F(RecorderThreads, SeveralThreadsStartAndStop)
{
  constexpr int kThreads = 4;
  constexpr int kRounds = 40;
  const fs::path dir = _dir / "tape";
  BinaryLogRecorderHook hook(
      BinaryLogRecorderHookConfig{.output_dir = dir, .metadata = bybitPerpetual({kBtc})});
  std::atomic<int64_t> number{0};
  std::atomic<int> thrown{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t)
  {
    threads.emplace_back(
        [&]
        {
          for (int round = 0; round < kRounds; ++round)
          {
            try
            {
              hook.start();
              sendTrade(hook, kBtc.symbol_id, number.fetch_add(1));
              hook.stop();
            }
            catch (const std::exception&)
            {
              thrown.fetch_add(1);
            }
          }
        });
  }
  for (auto& thread : threads)
  {
    thread.join();
  }
  EXPECT_EQ(thrown.load(), 0);
  EXPECT_FALSE(hook.isRecording());

  // Another thread may have stopped the recorder before the trade came; this
  // one comes in any case.
  hook.start();
  sendTrade(hook, kBtc.symbol_id, number.fetch_add(1));
  hook.stop();
  const auto stats = hook.stats();
  EXPECT_GE(stats.trades_written, 1u);
  EXPECT_LE(stats.trades_written, static_cast<uint64_t>(number.load()));
  EXPECT_EQ(stats.errors, 0u);
  EXPECT_EQ(stats.segments_created, segmentsIn(dir).size());
  EXPECT_EQ(fileIn(dir).total_trades, stats.trades_written);
  EXPECT_EQ(countOf(tradesIn(dir)), stats.trades_written);
}

}  // namespace

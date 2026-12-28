/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The memory of the book events that BacktestRunner and ReplayConnector hand
// out: a run does not go to the heap for every event, every event holds the
// levels of its own record, and a copy outlives the event and its maker.
//
// The program replaces the global operator new with a counter, so these cases
// cannot share a binary with others.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/recording_metadata.h"
#include "lrvx/replay/replay_connector.h"

#include "support/segment_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

// The sanitizers bring their own operator new; under them only what goes
// through the default memory resource is counted.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LRVX_TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LRVX_TEST_UNDER_SANITIZER 1
#endif
#endif

namespace
{

std::atomic<int64_t> g_allocations{0};
std::atomic<int64_t> g_bytes{0};

void* counted(void* p, size_t bytes)
{
  if (p == nullptr)
  {
    throw std::bad_alloc();
  }
  g_allocations.fetch_add(1, std::memory_order_relaxed);
  g_bytes.fetch_add(static_cast<int64_t>(bytes), std::memory_order_relaxed);
  return p;
}

#if defined(_MSC_VER)
void* alignedAlloc(size_t bytes, size_t align) { return _aligned_malloc(bytes, align); }
void alignedFree(void* p) noexcept { _aligned_free(p); }
#else
void* alignedAlloc(size_t bytes, size_t align)
{
  return std::aligned_alloc(align, (bytes + align - 1) / align * align);
}
void alignedFree(void* p) noexcept { std::free(p); }
#endif

}  // namespace

#ifndef LRVX_TEST_UNDER_SANITIZER

void* operator new(size_t bytes) { return counted(std::malloc(bytes == 0 ? 1 : bytes), bytes); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

void* operator new(size_t bytes, std::align_val_t align)
{
  return counted(alignedAlloc(bytes, static_cast<size_t>(align)), bytes);
}
void operator delete(void* p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { alignedFree(p); }

#endif  // LRVX_TEST_UNDER_SANITIZER

namespace
{

using namespace lrvx;
using namespace lrvx::test_segments;

// The heap of everything that asks the default memory resource. It counts for
// itself, since a standard library in a DLL does not call the operator new
// above, and it wipes what comes back, so that levels read from memory that
// was given up are never the right ones.
class WipingHeap : public std::pmr::memory_resource
{
  void* do_allocate(size_t bytes, size_t align) override
  {
    return counted(alignedAlloc(bytes, std::max(align, sizeof(void*))), bytes);
  }
  void do_deallocate(void* p, size_t bytes, size_t) override
  {
    std::memset(p, 0xDD, bytes);
    alignedFree(p);
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
  {
    return this == &other;
  }
};

// ---- books -----------------------------------------------------------------

struct Sides
{
  size_t bids;
  size_t asks;
};

// The prices are the same in every book, the quantities belong to record i
// alone: a level left over from another record shows.
ReplayEvent bookAt(int i, EventType type, Sides sides, uint32_t symbol = 1)
{
  ReplayEvent ev;
  ev.type = type;
  ev.timestamp_ns = kBase + i * kStep;
  ev.book_header.exchange_ts_ns = ev.timestamp_ns;
  ev.book_header.recv_ts_ns = ev.timestamp_ns;
  ev.book_header.seq = i;
  ev.book_header.symbol_id = symbol;
  ev.book_header.bid_count = static_cast<uint16_t>(sides.bids);
  ev.book_header.ask_count = static_cast<uint16_t>(sides.asks);
  ev.book_header.type = type == EventType::BookSnapshot ? 0
                        : type == EventType::BookDelta  ? 1
                                                        : 2;
  for (size_t l = 0; l < sides.bids; ++l)
  {
    const auto deep = static_cast<int64_t>(l);
    ev.bids.push_back({99'999 - deep, 1'000 * (i + 1) + deep});
  }
  for (size_t l = 0; l < sides.asks; ++l)
  {
    const auto deep = static_cast<int64_t>(l);
    ev.asks.push_back({100'001 + deep, 1'000 * (i + 1) + 500 + deep});
  }
  return ev;
}

constexpr Sides kLarge{20, 20};

// Large, small, without one side, without both, and large again, as each kind
// of record.
Events changingBooks(uint32_t symbol = 1)
{
  const std::vector<Sides> shapes = {kLarge, {3, 2}, {0, 4}, {0, 0}, {20, 0}, {1, 1}, {0, 20}, {120, 90}, {2, 0}, kLarge};
  Events out;
  int i = 0;
  for (const EventType type : {EventType::BookSnapshot, EventType::BookDelta, EventType::BookSnapshot})
  {
    for (const Sides& sides : shapes)
    {
      out.push_back(bookAt(i++, type, sides, symbol));
    }
    for (const Sides& sides : {Sides{1, 1}, Sides{1, 0}, Sides{0, 1}, Sides{1, 1}})
    {
      out.push_back(bookAt(i++, EventType::BookTop, sides, symbol));
    }
  }
  return out;
}

// Another symbol whose books come between those of changingBooks(), small ones
// next to large ones.
Events booksBetween()
{
  Events out = changingBooks(2);
  std::vector<int64_t> times;
  for (const auto& ev : out)
  {
    times.push_back(ev.timestamp_ns + kStep / 2);
  }
  std::reverse(out.begin(), out.end());
  for (size_t i = 0; i < out.size(); ++i)
  {
    out[i].timestamp_ns = times[i];
    out[i].book_header.exchange_ts_ns = times[i];
    out[i].book_header.recv_ts_ns = times[i];
  }
  return out;
}

std::string line(BookUpdateType type, uint32_t symbol, int64_t ts, const auto& bids,
                 const auto& asks, const auto& raw)
{
  std::string out = type == BookUpdateType::SNAPSHOT ? "snapshot"
                    : type == BookUpdateType::DELTA  ? "delta"
                                                     : "top";
  out += " of " + std::to_string(symbol) + " at " + std::to_string(ts);
  for (const auto* side : {&bids, &asks})
  {
    out += " |";
    for (const auto& level : *side)
    {
      const auto [price, quantity] = raw(level);
      out += " " + std::to_string(price) + "x" + std::to_string(quantity);
    }
  }
  return out;
}

std::string lineOf(const BookUpdate& book)
{
  return line(book.type, book.symbol, book.exchangeTsNs.raw(), book.bids, book.asks,
              [](const lrvx::BookLevel& l)
              { return std::pair(l.price.raw(), l.quantity.raw()); });
}

std::string lineOf(const ReplayEvent& ev)
{
  return line(static_cast<BookUpdateType>(ev.book_header.type),
              ev.book_header.symbol_id, ev.timestamp_ns, ev.bids, ev.asks,
              [](const replay::BookLevel& l)
              { return std::pair(l.price_raw, l.qty_raw); });
}

using Lines = std::vector<std::string>;

Lines linesOf(const auto& books)
{
  Lines out;
  for (const auto& book : books)
  {
    out.push_back(lineOf(book));
  }
  return out;
}

void expectSame(const Lines& seen, const Lines& written)
{
  EXPECT_EQ(seen.size(), written.size());
  for (size_t i = 0; i < std::min(seen.size(), written.size()); ++i)
  {
    ASSERT_EQ(seen[i], written[i]) << "book " << i;
  }
}

// ---- who makes the events --------------------------------------------------

class MemoryReader : public IMultiSegmentReader
{
 public:
  explicit MemoryReader(const Events& tape) : _tape(tape) {}

  uint64_t forEach(EventCallback callback) override
  {
    uint64_t count = 0;
    for (const auto& ev : _tape)
    {
      if (!callback(ev))
      {
        break;
      }
      ++count;
    }
    return count;
  }
  uint64_t forEachFrom(int64_t, EventCallback callback) override { return forEach(std::move(callback)); }
  const std::vector<SegmentInfo>& segments() const override { return _segments; }
  uint64_t totalEvents() const override { return _tape.size(); }

 private:
  const Events& _tape;
  std::vector<SegmentInfo> _segments;
};

using OnBook = std::function<void(const BookUpdateEvent&)>;

class Subscriber : public IMarketDataSubscriber
{
 public:
  explicit Subscriber(OnBook onBook) : _onBook(std::move(onBook)) {}
  SubscriberId id() const override { return 1; }
  void onBookUpdate(const BookUpdateEvent& ev) override { _onBook(ev); }

 private:
  OnBook _onBook;
};

class BookStrategy : public IStrategy
{
 public:
  explicit BookStrategy(OnBook onBook) : _onBook(std::move(onBook)) {}
  SubscriberId id() const override { return 2; }
  void start() override {}
  void stop() override {}
  void onBookUpdate(const BookUpdateEvent& ev) override { _onBook(ev); }

 private:
  OnBook _onBook;
};

// Replays the connector's tape to its end.
constexpr std::chrono::seconds kPatience{30};

void replayAll(ReplayConnector& connector)
{
  connector.start();
  const auto deadline = std::chrono::steady_clock::now() + kPatience;
  while (!connector.isFinished())
  {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the replay does not finish";
    std::this_thread::yield();
  }
  connector.stop();
}

class BookEventMemory : public SegmentFilesTest
{
 protected:
  void SetUp() override
  {
    SegmentFilesTest::SetUp();
    _oldDefault = std::pmr::set_default_resource(&_heap);
  }
  void TearDown() override
  {
    std::pmr::set_default_resource(_oldDefault);
    SegmentFilesTest::TearDown();
  }

  // The tape as one uncompressed segment in a folder of its own.
  fs::path saved(const std::string& name, const Events& events) const
  {
    const fs::path dir = fresh(name);
    writeSegment(dir / "tape.lrvx", events);
    return dir;
  }

  // The same with the metadata that runTapes asks for.
  fs::path savedWithMetadata(const std::string& symbol, const Events& events) const
  {
    const fs::path dir = saved(symbol, events);
    RecordingMetadata meta;
    meta.exchange = "test";
    replay::SymbolInfo info;
    info.symbol_id = events.front().symbolId();
    info.name = symbol;
    meta.symbols.push_back(info);
    EXPECT_TRUE(meta.save(RecordingMetadata::metadataPath(dir)));
    return dir;
  }

 private:
  static inline WipingHeap _heap;
  std::pmr::memory_resource* _oldDefault{nullptr};
};

// ---- the heap --------------------------------------------------------------

constexpr int kShort = 200;
constexpr int kLong = 10'200;

struct Kind
{
  const char* name;
  EventType type;
  std::vector<Sides> shapes;
};

const std::vector<Kind>& kinds()
{
  static const std::vector<Kind> all = {
      {"snapshots", EventType::BookSnapshot, {kLarge, {5, 20}, {0, 12}, {20, 1}}},
      {"deltas", EventType::BookDelta, {kLarge, {5, 20}, {0, 12}, {20, 1}}},
      {"tops", EventType::BookTop, {{1, 1}, {0, 1}, {1, 0}}},
      {"deep books", EventType::BookSnapshot, {{300, 300}, {1, 1}, {1, 1}, {1, 1}}},
  };
  return all;
}

// A snapshot and then records of one kind.
Events recordsOf(const Kind& kind, int records)
{
  Events out = {bookAt(0, EventType::BookSnapshot, kLarge)};
  for (int i = 1; i < records; ++i)
  {
    out.push_back(bookAt(i, kind.type, kind.shapes[static_cast<size_t>(i) % kind.shapes.size()]));
  }
  return out;
}

struct Cost
{
  int64_t allocations;
  int64_t bytes;
};

Cost costOf(const std::function<void()>& run)
{
  const Cost before{g_allocations.load(), g_bytes.load()};
  run();
  return {g_allocations.load() - before.allocations, g_bytes.load() - before.bytes};
}

// Setting up costs both runs the same. A pool may still take a few chunks and
// an index a few entries: the bounds are an allocation for every ten books and
// half a level for every book.
void expectNothingForEveryBook(const Cost& shortRun, const Cost& longRun)
{
  constexpr int64_t kMore = kLong - kShort;
  EXPECT_LT(longRun.allocations - shortRun.allocations, kMore / 10)
      << shortRun.allocations << " for " << kShort << " books, " << longRun.allocations << " for " << kLong;
  EXPECT_LT(longRun.bytes - shortRun.bytes, kMore * 8)
      << shortRun.bytes << " for " << kShort << " books, " << longRun.bytes << " for " << kLong;
}

TEST_F(BookEventMemory, ALongerRunDoesNotGoToTheHeapForEveryBook)
{
  for (const Kind& kind : kinds())
  {
    SCOPED_TRACE(kind.name);
    const auto cost = [&](int records)
    {
      const Events tape = recordsOf(kind, records);
      MemoryReader reader(tape);
      int books = 0;
      Subscriber subscriber([&](const BookUpdateEvent&)
                            { ++books; });
      BacktestRunner runner;
      runner.addMarketDataSubscriber(&subscriber);
      const Cost spent = costOf([&]
                                { runner.run(reader); });
      EXPECT_EQ(books, records);
      return spent;
    };
    const Cost shortRun = cost(kShort);
    expectNothingForEveryBook(shortRun, cost(kLong));
  }
}

TEST_F(BookEventMemory, ALongerReplayDoesNotGoToTheHeapForEveryBook)
{
  for (const Kind& kind : kinds())
  {
    SCOPED_TRACE(kind.name);
    const auto cost = [&](int records)
    {
      int books = 0;
      ReplayConnector connector(
          ReplayConnectorConfig{.data_dir = saved("tape", recordsOf(kind, records))});
      connector.setCallbacks([&](const BookUpdateEvent&)
                             { ++books; },
                             [](const TradeEvent&) {});
      const Cost spent = costOf([&]
                                { replayAll(connector); });
      EXPECT_EQ(books, records);
      return spent;
    };
    const Cost shortRun = cost(kShort);
    expectNothingForEveryBook(shortRun, cost(kLong));
  }
}

// ---- the levels ------------------------------------------------------------

TEST_F(BookEventMemory, EveryRunHandsOutTheLevelsOnItsTape)
{
  const Events first = changingBooks();
  const Events second = booksBetween();
  Events both;
  std::merge(first.begin(), first.end(), second.begin(), second.end(), std::back_inserter(both),
             [](const ReplayEvent& a, const ReplayEvent& b)
             { return a.timestamp_ns < b.timestamp_ns; });
  const fs::path firstDir = savedWithMetadata("FIRST", first);
  const fs::path secondDir = savedWithMetadata("SECOND", second);

  Lines toStrategy;
  Lines toSubscriber;
  BookStrategy strategy([&](const BookUpdateEvent& ev)
                        { toStrategy.push_back(lineOf(ev.update)); });
  Subscriber subscriber([&](const BookUpdateEvent& ev)
                        { toSubscriber.push_back(lineOf(ev.update)); });
  BacktestRunner runner;
  runner.setStrategy(&strategy);
  runner.addMarketDataSubscriber(&subscriber);

  const auto expectRun = [&](const char* name, const Events& tape, const std::function<void()>& run)
  {
    SCOPED_TRACE(name);
    toStrategy.clear();
    toSubscriber.clear();
    run();
    expectSame(toStrategy, linesOf(tape));
    expectSame(toSubscriber, linesOf(tape));
  };
  expectRun("runTape", first, [&]
            { runner.runTape(firstDir); });
  expectRun("runTapes", both, [&]
            { runner.runTapes({firstDir, secondDir}); });
  expectRun("runTape again", first, [&]
            { runner.runTape(firstDir); });
}

TEST_F(BookEventMemory, EveryReplayHandsOutTheLevelsOnItsTape)
{
  const Events tape = changingBooks();
  Lines seen;
  ReplayConnector connector(ReplayConnectorConfig{.data_dir = saved("tape", tape)});
  connector.setCallbacks(
      [&](const BookUpdateEvent& ev)
      { seen.push_back(lineOf(ev.update)); },
      [](const TradeEvent&) {});
  for (const char* name : {"first start", "second start"})
  {
    SCOPED_TRACE(name);
    seen.clear();
    replayAll(connector);
    expectSame(seen, linesOf(tape));
  }
}

// ---- copies ----------------------------------------------------------------

// A subscriber that keeps every book, and the last one in a place of its own.
struct Keeper
{
  void operator()(const BookUpdateEvent& ev)
  {
    all.push_back(ev.update);
    last = ev.update;
  }

  std::vector<BookUpdate> all;
  BookUpdate last{std::pmr::get_default_resource()};
};

TEST_F(BookEventMemory, ACopyOutlivesTheRunner)
{
  const Events tape = changingBooks();
  Keeper kept;
  {
    MemoryReader reader(tape);
    Subscriber subscriber([&](const BookUpdateEvent& ev)
                          { kept(ev); });
    BacktestRunner runner;
    runner.addMarketDataSubscriber(&subscriber);
    runner.run(reader);
  }
  expectSame(linesOf(kept.all), linesOf(tape));
  EXPECT_EQ(lineOf(kept.last), lineOf(tape.back()));
}

TEST_F(BookEventMemory, ACopyOutlivesTheReplayConnector)
{
  const Events tape = changingBooks();
  Keeper kept;
  {
    ReplayConnector connector(ReplayConnectorConfig{.data_dir = saved("tape", tape)});
    connector.setCallbacks([&](const BookUpdateEvent& ev)
                           { kept(ev); },
                           [](const TradeEvent&) {});
    replayAll(connector);
  }
  expectSame(linesOf(kept.all), linesOf(tape));
  EXPECT_EQ(lineOf(kept.last), lineOf(tape.back()));
}

// ---- callbacks that do not simply return -----------------------------------

TEST_F(BookEventMemory, ARunInsideACallbackLeavesTheBookOfTheCallback)
{
  const Events outer = changingBooks(1);
  const Events inner = changingBooks(2);
  const auto large = [](const auto& book)
  { return book.bids.size() == kLarge.bids && book.asks.size() == kLarge.asks; };

  Lines written;
  for (const auto& ev : outer)
  {
    if (large(ev))
    {
      const Lines between = linesOf(inner);
      written.insert(written.end(), between.begin(), between.end());
    }
    written.push_back(lineOf(ev));
  }

  MemoryReader outerReader(outer);
  MemoryReader innerReader(inner);
  BacktestRunner runner;
  bool inside = false;
  Lines seen;
  Subscriber subscriber(
      [&](const BookUpdateEvent& ev)
      {
        if (!inside && large(ev.update))
        {
          inside = true;
          runner.run(innerReader);
          inside = false;
        }
        seen.push_back(lineOf(ev.update));
      });
  runner.addMarketDataSubscriber(&subscriber);
  runner.run(outerReader);
  expectSame(seen, written);
}

struct Refusal
{
};

TEST_F(BookEventMemory, ARunAfterACallbackThatThrewHandsOutItsOwnLevels)
{
  const Events tape = changingBooks();
  MemoryReader reader(tape);
  Lines seen;
  size_t throwAt = 0;
  Subscriber subscriber(
      [&](const BookUpdateEvent& ev)
      {
        seen.push_back(lineOf(ev.update));
        if (seen.size() == throwAt)
        {
          throw Refusal{};
        }
      });
  BacktestRunner runner;
  runner.addMarketDataSubscriber(&subscriber);
  for (throwAt = 1; throwAt <= tape.size(); ++throwAt)
  {
    seen.clear();
    EXPECT_THROW(runner.run(reader), Refusal);
    EXPECT_EQ(seen.size(), throwAt);
  }
  seen.clear();
  runner.run(reader);
  expectSame(seen, linesOf(tape));
}

TEST_F(BookEventMemory, AReplayAfterACallbackThatThrewHandsOutItsOwnLevels)
{
  const Events tape = changingBooks();
  Lines seen;
  std::promise<void> threw;
  bool willThrow = true;
  ReplayConnector connector(ReplayConnectorConfig{.data_dir = saved("tape", tape)});
  connector.setCallbacks(
      [&](const BookUpdateEvent& ev)
      {
        seen.push_back(lineOf(ev.update));
        if (willThrow && seen.size() == 8)
        {
          threw.set_value();
          throw Refusal{};
        }
      },
      [](const TradeEvent&) {});
  connector.start();
  EXPECT_EQ(threw.get_future().wait_for(kPatience), std::future_status::ready);
  connector.stop();

  willThrow = false;
  seen.clear();
  replayAll(connector);
  expectSame(seen, linesOf(tape));
}

// ---- the header, several makers, a callback that threw ----------------------

// Two symbols in turn, for whoever plays one tape.
Events twoSymbols()
{
  Events first = changingBooks(1);
  Events second = booksBetween();
  Events both;
  std::merge(first.begin(), first.end(), second.begin(), second.end(), std::back_inserter(both),
             [](const ReplayEvent& a, const ReplayEvent& b)
             { return a.timestamp_ns < b.timestamp_ns; });
  return both;
}

TEST_F(BookEventMemory, AReplayHandsOutTheHeaderOfEveryRecord)
{
  Events tape = twoSymbols();
  for (size_t i = 0; i < tape.size(); ++i)
  {
    auto& header = tape[i].book_header;
    header.seq = static_cast<int64_t>(i) + 7;
    header.recv_ts_ns = tape[i].timestamp_ns + 3;
    header.instrument = static_cast<uint8_t>(i % 2 == 0 ? InstrumentType::Future : InstrumentType::Spot);
    header.exchange_id = static_cast<decltype(header.exchange_id)>(1 + i % 3);
  }
  size_t books = 0;
  ReplayConnector connector(ReplayConnectorConfig{.data_dir = saved("tape", tape)});
  connector.setCallbacks(
      [&](const BookUpdateEvent& ev)
      {
        SCOPED_TRACE("book " + std::to_string(books));
        ASSERT_LT(books, tape.size());
        const auto& header = tape[books++].book_header;
        EXPECT_EQ(ev.update.symbol, header.symbol_id);
        EXPECT_EQ(ev.update.instrument, static_cast<InstrumentType>(header.instrument));
        EXPECT_EQ(ev.seq, header.seq);
        EXPECT_EQ(ev.recvNs.raw(), header.recv_ts_ns);
        EXPECT_EQ(ev.sourceExchange, header.exchange_id);
      },
      [](const TradeEvent&) {});
  replayAll(connector);
  EXPECT_EQ(books, tape.size());
}

TEST_F(BookEventMemory, ARunHandsOutTheHeaderOfEveryRecord)
{
  Events tape = twoSymbols();
  for (size_t i = 0; i < tape.size(); ++i)
  {
    tape[i].book_header.seq = static_cast<int64_t>(i) + 7;
    tape[i].book_header.instrument =
        static_cast<uint8_t>(i % 2 == 0 ? InstrumentType::Future : InstrumentType::Spot);
  }
  MemoryReader reader(tape);
  size_t books = 0;
  Subscriber subscriber(
      [&](const BookUpdateEvent& ev)
      {
        SCOPED_TRACE("book " + std::to_string(books));
        const auto& header = tape[books++].book_header;
        EXPECT_EQ(ev.update.instrument, static_cast<InstrumentType>(header.instrument));
        EXPECT_EQ(ev.seq, header.seq);
      });
  BacktestRunner runner;
  runner.addMarketDataSubscriber(&subscriber);
  runner.run(reader);
  EXPECT_EQ(books, tape.size());
}

// Every maker has memory of its own: two of them work at once.
void onTwoThreads(const std::function<void(uint32_t symbol)>& work)
{
  std::promise<void> go;
  const std::shared_future<void> gone = go.get_future().share();
  std::vector<std::thread> threads;
  for (const uint32_t symbol : {1u, 2u})
  {
    threads.emplace_back([&work, gone, symbol]
                         { gone.wait(); work(symbol); });
  }
  go.set_value();
  for (auto& thread : threads)
  {
    thread.join();
  }
}

constexpr int kRounds = 300;

TEST_F(BookEventMemory, TwoRunnersAtOnceKeepTheirLevelsApart)
{
  std::atomic<int> wrong{0};
  onTwoThreads(
      [&](uint32_t symbol)
      {
        const Events tape = changingBooks(symbol);
        const Lines written = linesOf(tape);
        MemoryReader reader(tape);
        size_t books = 0;
        Subscriber subscriber([&](const BookUpdateEvent& ev)
                              { wrong += lineOf(ev.update) != written[books++ % written.size()]; });
        BacktestRunner runner;
        runner.addMarketDataSubscriber(&subscriber);
        for (int i = 0; i < kRounds; ++i)
        {
          runner.run(reader);
        }
      });
  EXPECT_EQ(wrong.load(), 0);
}

TEST_F(BookEventMemory, TwoReplaysAtOnceKeepTheirLevelsApart)
{
  std::atomic<int> wrong{0};
  const std::vector<Events> tapes = {recordsOf(kinds()[0], kLong), recordsOf(kinds()[1], kLong)};
  std::vector<std::unique_ptr<ReplayConnector>> connectors;
  for (size_t i = 0; i < tapes.size(); ++i)
  {
    connectors.push_back(std::make_unique<ReplayConnector>(
        ReplayConnectorConfig{.data_dir = saved("tape" + std::to_string(i), tapes[i])}));
    connectors.back()->setCallbacks(
        [&wrong, &tape = tapes[i], book = size_t{0}](const BookUpdateEvent& ev) mutable
        { wrong += lineOf(ev.update) != lineOf(tape[book++]); },
        [](const TradeEvent&) {});
  }
  onTwoThreads([&](uint32_t symbol)
               { replayAll(*connectors[symbol - 1]); });
  EXPECT_EQ(wrong.load(), 0);
}

// A callback that threw does not cost the runs after it their memory.
TEST_F(BookEventMemory, ARunAfterACallbackThatThrewDoesNotGoToTheHeapForEveryBook)
{
  const auto cost = [&](int records)
  {
    const Events tape = recordsOf(kinds()[0], records);
    MemoryReader reader(tape);
    bool willThrow = true;
    Subscriber subscriber(
        [&](const BookUpdateEvent&)
        {
          if (willThrow)
          {
            throw Refusal{};
          }
        });
    BacktestRunner runner;
    runner.addMarketDataSubscriber(&subscriber);
    EXPECT_THROW(runner.run(reader), Refusal);
    willThrow = false;
    return costOf([&]
                  { runner.run(reader); });
  };
  const Cost shortRun = cost(kShort);
  expectNothingForEveryBook(shortRun, cost(kLong));
}

TEST_F(BookEventMemory, AReplayAfterACallbackThatThrewDoesNotGoToTheHeapForEveryBook)
{
  const auto cost = [&](int records)
  {
    std::promise<void> threw;
    bool willThrow = true;
    ReplayConnector connector(
        ReplayConnectorConfig{.data_dir = saved("tape", recordsOf(kinds()[0], records))});
    connector.setCallbacks(
        [&](const BookUpdateEvent&)
        {
          if (willThrow)
          {
            willThrow = false;
            threw.set_value();
            throw Refusal{};
          }
        },
        [](const TradeEvent&) {});
    connector.start();
    EXPECT_EQ(threw.get_future().wait_for(kPatience), std::future_status::ready);
    connector.stop();
    return costOf([&]
                  { replayAll(connector); });
  };
  const Cost shortRun = cost(kShort);
  expectNothingForEveryBook(shortRun, cost(kLong));
}

}  // namespace

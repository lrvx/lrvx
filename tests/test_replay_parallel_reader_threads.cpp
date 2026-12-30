/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The threads of ParallelReader and what a throwing callback does.
//
// forEach, forEachBatch and mapSegments used to start one thread per segment
// whatever num_threads said, and forEach with sort_output = false and
// forEachBatch dropped an exception from the callback. Now at most num_threads
// threads take the segments one after another, and the first exception reaches
// the caller once all of them have finished.
//
// The threads that only read (sort_output = true calls back on the caller's
// thread) and a read that fails are seen through the global operator new, which
// this test binary replaces: each segment gets a buffer for its events.

#include "lrvx/replay/readers/parallel_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace lrvx::replay;

// Replacing the global operator new does not mix with the sanitizers, which
// interpose it themselves.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LRVX_TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LRVX_TEST_UNDER_SANITIZER 1
#endif
#endif

#ifndef LRVX_TEST_UNDER_SANITIZER
#define LRVX_TEST_UNDER_SANITIZER 0
#endif

namespace
{

// The allocation of a segment's event buffer: its size, how many there were,
// which of them fails (0 for none) and how many threads made them.
std::atomic<std::size_t> gBufferSize{0};
std::atomic<std::size_t> gLastSize{0};
std::atomic<int> gBuffers{0};
std::atomic<int> gFailingBuffer{0};
std::atomic<int> gRun{0};
std::atomic<uint32_t> gReadingThreads{0};

}  // namespace

#if LRVX_TEST_UNDER_SANITIZER
#define SKIP_UNDER_SANITIZER() \
  GTEST_SKIP() << "watching reads replaces global operator new, which the sanitizers interpose"
#else
#define SKIP_UNDER_SANITIZER() ((void)0)

void* operator new(std::size_t size)
{
  gLastSize.store(size);
  if (size != 0 && size == gBufferSize.load())
  {
    thread_local int seen_in_run = 0;
    if (seen_in_run != gRun.load())
    {
      seen_in_run = gRun.load();
      gReadingThreads.fetch_add(1);
    }
    if (gBuffers.fetch_add(1) + 1 == gFailingBuffer.load())
    {
      throw std::bad_alloc();
    }
  }
  if (void* p = std::malloc(size == 0 ? 1 : size))
  {
    return p;
  }
  throw std::bad_alloc();
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

#endif  // LRVX_TEST_UNDER_SANITIZER

namespace
{

constexpr int64_t kBase = 1'700'000'000'000'000'000LL;
constexpr int kSegments = 12;
constexpr int kTrades = 50;
constexpr uint64_t kTotal = uint64_t{kSegments} * kTrades;

// Counts the callbacks that run at the same time and the threads they run on.
// The first `expected` calls wait for each other, so the peak is reached
// without relying on how long a callback takes. The timeout only ends a test
// that fails: a reader with fewer threads never gets `expected` calls together.
class Gauge
{
 public:
  explicit Gauge(size_t expected) : _expected(expected) {}

  void enter()
  {
    std::unique_lock lock(_mutex);
    _threads.insert(std::this_thread::get_id());
    _peak = std::max(_peak, ++_running);
    _cv.notify_all();
    _cv.wait_for(lock, std::chrono::seconds(10), [this]
                 { return _peak >= _expected; });
  }

  void leave()
  {
    std::lock_guard lock(_mutex);
    --_running;
  }

  size_t peak() const { return _peak; }
  size_t threads() const { return _threads.size(); }

 private:
  const size_t _expected;
  std::mutex _mutex;
  std::condition_variable _cv;
  std::set<std::thread::id> _threads;
  size_t _running{0};
  size_t _peak{0};
};

// What reserving a segment's events asks operator new for. Measured, because it
// is not always count * sizeof: MSVC's std::allocator pads large blocks.
std::size_t eventBufferSize()
{
  std::vector<ReplayEvent> events;
  events.reserve(kTrades);
  // Publishing the pointer keeps the allocation from being optimized away.
  static std::atomic<const void*> sink{nullptr};
  sink.store(events.data());
  return gLastSize.load();
}

// Watches the event buffers while it lives; failing_buffer = k makes the k-th
// one fail with std::bad_alloc.
class WatchReads
{
 public:
  explicit WatchReads(int failing_buffer = 0)
  {
    gRun.fetch_add(1);
    gBuffers.store(0);
    gReadingThreads.store(0);
    gFailingBuffer.store(failing_buffer);
    gBufferSize.store(eventBufferSize());
  }
  ~WatchReads() { gBufferSize.store(0); }

  int buffers() const { return gBuffers.load(); }
  uint32_t threads() const { return gReadingThreads.load(); }
};

class ParallelReaderThreads : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _dir = std::filesystem::temp_directory_path() /
           (std::string("lrvx_parallel_threads_") +
            ::testing::UnitTest::GetInstance()->current_test_info()->name());
    std::filesystem::remove_all(_dir);
    std::filesystem::create_directories(_dir);
    for (int s = 0; s < kSegments; ++s)
    {
      BinaryLogWriter w(WriterConfig{.output_dir = _dir,
                                     .output_filename = "part" + std::to_string(10 + s) + ".lrvx"});
      for (int k = 0; k < kTrades; ++k)
      {
        TradeRecord t{};
        t.trade_id = static_cast<uint64_t>(s * kTrades + k);
        t.exchange_ts_ns = kBase + static_cast<int64_t>(t.trade_id) * 1'000'000LL;
        t.symbol_id = 1;
        ASSERT_TRUE(w.writeTrade(t));
      }
      w.close();
    }
  }

  void TearDown() override { std::filesystem::remove_all(_dir); }

  std::unique_ptr<ParallelReader> reader(uint32_t num_threads, bool sort_output = false) const
  {
    ParallelReaderConfig config;
    config.data_dir = _dir;
    config.num_threads = num_threads;
    config.sort_output = sort_output;
    return std::make_unique<ParallelReader>(config);
  }

  // The trade in the middle of the first, a middle and the last segment.
  static std::vector<uint64_t> failingTrades()
  {
    std::vector<uint64_t> trades;
    for (const int s : {0, kSegments / 2, kSegments - 1})
    {
      trades.push_back(static_cast<uint64_t>(s * kTrades + kTrades / 2));
    }
    return trades;
  }

  static bool holds(const std::vector<ReplayEvent>& events, uint64_t trade_id)
  {
    return std::any_of(events.begin(), events.end(), [trade_id](const ReplayEvent& e)
                       { return e.trade.trade_id == trade_id; });
  }

  std::filesystem::path _dir;
};

// Runs `call`, which has to throw std::runtime_error, and returns its message.
template <typename Call>
std::string messageOf(Call&& call)
{
  try
  {
    call();
  }
  catch (const std::runtime_error& e)
  {
    return e.what();
  }
  return "no exception";
}

TEST_F(ParallelReaderThreads, ForEachUnsortedStaysWithinNumThreads)
{
  for (const uint32_t n : {2u, 3u})
  {
    // Calls never overlap here, so the threads are counted by id.
    std::set<std::thread::id> threads;
    const uint64_t count = reader(n)->forEach(
        [&](const ReplayEvent&)
        {
          threads.insert(std::this_thread::get_id());
          return true;
        });
    EXPECT_EQ(count, kTotal);
    EXPECT_LE(threads.size(), n);
  }
}

TEST_F(ParallelReaderThreads, ForEachSortedKeepsTheOrderAndTheStats)
{
  for (const uint32_t n : {2u, 3u})
  {
    auto r = reader(n, true);
    std::vector<uint64_t> ids;
    EXPECT_EQ(r->forEach(
                  [&](const ReplayEvent& e)
                  {
                    ids.push_back(e.trade.trade_id);
                    return true;
                  }),
              kTotal);
    ASSERT_EQ(ids.size(), kTotal);
    for (uint64_t i = 0; i < kTotal; ++i)
    {
      ASSERT_EQ(ids[i], i);
    }
    EXPECT_EQ(r->stats().segments_processed, static_cast<uint64_t>(kSegments));
    EXPECT_EQ(r->stats().events_read, kTotal);
    EXPECT_EQ(r->stats().trades_read, kTotal);
  }
}

TEST_F(ParallelReaderThreads, ForEachBatchUsesNumThreads)
{
  for (const uint32_t n : {1u, 2u, 3u})
  {
    Gauge gauge(n);
    const uint64_t count = reader(n)->forEachBatch(
        [&](const std::vector<ReplayEvent>&)
        {
          gauge.enter();
          gauge.leave();
          return true;
        });
    EXPECT_EQ(count, kTotal);
    EXPECT_EQ(gauge.peak(), n);
    EXPECT_EQ(gauge.threads(), n);
  }
}

TEST_F(ParallelReaderThreads, MapSegmentsUsesNumThreadsAndKeepsTheOrder)
{
  for (const uint32_t n : {1u, 2u, 3u})
  {
    Gauge gauge(n);
    const auto first = reader(n)->mapSegments<uint64_t>(
        [&](const std::vector<ReplayEvent>& events, const SegmentInfo&)
        {
          gauge.enter();
          gauge.leave();
          return events.front().trade.trade_id;
        });
    EXPECT_EQ(gauge.peak(), n);
    EXPECT_EQ(gauge.threads(), n);
    ASSERT_EQ(first.size(), static_cast<size_t>(kSegments));
    for (size_t s = 0; s < first.size(); ++s)
    {
      EXPECT_EQ(first[s], s * kTrades);
    }
  }
}

TEST_F(ParallelReaderThreads, ForEachPassesTheExceptionOn)
{
  for (const bool sorted : {false, true})
  {
    for (const uint64_t failing : failingTrades())
    {
      bool thrown = false;
      int calls_after = 0;
      const std::string message = messageOf(
          [&]
          {
            reader(3, sorted)->forEach(
                [&](const ReplayEvent& e)
                {
                  calls_after += thrown ? 1 : 0;
                  if (e.trade.trade_id == failing)
                  {
                    thrown = true;
                    throw std::runtime_error("trade " + std::to_string(failing));
                  }
                  return true;
                });
          });
      EXPECT_EQ(message, "trade " + std::to_string(failing)) << "sorted " << sorted;
      EXPECT_EQ(calls_after, 0) << "sorted " << sorted;
    }
  }
}

TEST_F(ParallelReaderThreads, ForEachBatchPassesTheExceptionOn)
{
  for (const uint64_t failing : failingTrades())
  {
    std::atomic<int> running{0};
    const std::string message = messageOf(
        [&]
        {
          reader(3)->forEachBatch(
              [&](const std::vector<ReplayEvent>& events)
              {
                ++running;
                const bool fail = holds(events, failing);
                --running;
                if (fail)
                {
                  throw std::runtime_error("trade " + std::to_string(failing));
                }
                return true;
              });
        });
    EXPECT_EQ(message, "trade " + std::to_string(failing));
    EXPECT_EQ(running.load(), 0);
  }
}

TEST_F(ParallelReaderThreads, MapSegmentsPassesTheExceptionOn)
{
  for (const uint64_t failing : failingTrades())
  {
    const std::string message = messageOf(
        [&]
        {
          reader(3)->mapSegments<int>(
              [&](const std::vector<ReplayEvent>& events, const SegmentInfo&)
              {
                if (holds(events, failing))
                {
                  throw std::runtime_error("trade " + std::to_string(failing));
                }
                return 1;
              });
        });
    EXPECT_EQ(message, "trade " + std::to_string(failing));
  }
}

TEST_F(ParallelReaderThreads, SegmentsAreReadOnNumThreadsAtMost)
{
  SKIP_UNDER_SANITIZER();
  for (const bool sorted : {false, true})
  {
    for (const uint32_t n : {2u, 3u})
    {
      auto r = reader(n, sorted);
      WatchReads watch;
      r->forEach([](const ReplayEvent&)
                 { return true; });
      EXPECT_EQ(watch.buffers(), kSegments) << "sorted " << sorted;
      EXPECT_GE(watch.threads(), 1u) << "sorted " << sorted;
      EXPECT_LE(watch.threads(), n) << "sorted " << sorted;
    }
  }
}

TEST_F(ParallelReaderThreads, AFailedReadReachesTheCaller)
{
  SKIP_UNDER_SANITIZER();
  for (const int failing : {1, kSegments / 2, kSegments})
  {
    for (const bool sorted : {false, true})
    {
      auto r = reader(3, sorted);
      WatchReads watch(failing);
      EXPECT_THROW(r->forEach([](const ReplayEvent&)
                              { return true; }),
                   std::bad_alloc)
          << "sorted " << sorted << ", read " << failing;
    }
    {
      auto r = reader(3);
      WatchReads watch(failing);
      EXPECT_THROW(r->forEachBatch([](const std::vector<ReplayEvent>&)
                                   { return true; }),
                   std::bad_alloc)
          << "read " << failing;
    }
    {
      auto r = reader(3);
      WatchReads watch(failing);
      EXPECT_THROW(r->mapSegments<int>([](const std::vector<ReplayEvent>&, const SegmentInfo&)
                                       { return 1; }),
                   std::bad_alloc)
          << "read " << failing;
    }
  }
}

// Every call throws, so each thread makes one call at most: a second one would
// be a segment started after an exception.
TEST_F(ParallelReaderThreads, NoSegmentIsStartedAfterAnException)
{
  std::atomic<uint32_t> calls{0};
  EXPECT_THROW(reader(3)->forEachBatch(
                   [&](const std::vector<ReplayEvent>&) -> bool
                   {
                     ++calls;
                     throw std::runtime_error("batch");
                   }),
               std::runtime_error);
  EXPECT_GE(calls.load(), 1u);
  EXPECT_LE(calls.load(), 3u);

  calls = 0;
  EXPECT_THROW(reader(3)->mapSegments<int>(
                   [&](const std::vector<ReplayEvent>&, const SegmentInfo&) -> int
                   {
                     ++calls;
                     throw std::runtime_error("map");
                   }),
               std::runtime_error);
  EXPECT_GE(calls.load(), 1u);
  EXPECT_LE(calls.load(), 3u);
}

// Only the first call throws. The other thread is in its own call by then and
// may finish it, but must not take another segment.
TEST_F(ParallelReaderThreads, TheOtherThreadsStopAfterAnException)
{
  std::atomic<int> calls{0};
  const auto first_call_throws = [&]
  {
    if (++calls == 1)
    {
      throw std::runtime_error("first");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  };

  EXPECT_THROW(reader(2)->forEachBatch(
                   [&](const std::vector<ReplayEvent>&)
                   {
                     first_call_throws();
                     return true;
                   }),
               std::runtime_error);
  EXPECT_LE(calls.load(), 2);

  calls = 0;
  EXPECT_THROW(reader(2)->mapSegments<int>(
                   [&](const std::vector<ReplayEvent>&, const SegmentInfo&)
                   {
                     first_call_throws();
                     return 1;
                   }),
               std::runtime_error);
  EXPECT_LE(calls.load(), 2);
}

// Both threads are in the callback before either throws, and the second one
// waits long enough for the first exception to be the first.
TEST_F(ParallelReaderThreads, TheFirstOfTwoExceptionsIsThrown)
{
  auto r = reader(2);
  std::mutex mutex;
  std::condition_variable cv;
  int entered = 0;
  const std::string message = messageOf(
      [&]
      {
        r->forEachBatch(
            [&](const std::vector<ReplayEvent>&) -> bool
            {
              std::unique_lock lock(mutex);
              const int call = ++entered;
              cv.notify_all();
              cv.wait_for(lock, std::chrono::seconds(10), [&]
                          { return entered >= 2; });
              lock.unlock();
              if (call == 1)
              {
                throw std::runtime_error("first");
              }
              std::this_thread::sleep_for(std::chrono::milliseconds(200));
              throw std::runtime_error("second");
            });
      });
  EXPECT_EQ(message, "first");
  EXPECT_EQ(entered, 2);
}

TEST_F(ParallelReaderThreads, ForEachStopsWhenTheCallbackReturnsFalse)
{
  constexpr uint64_t kTake = 120;
  for (const bool sorted : {false, true})
  {
    uint64_t calls = 0;
    const uint64_t count = reader(3, sorted)->forEach([&](const ReplayEvent&)
                                                      { return ++calls < kTake; });
    EXPECT_EQ(calls, kTake) << "sorted " << sorted;
    // The sorted path counts the event the callback stopped on.
    EXPECT_EQ(count, sorted ? kTake : kTake - 1);
  }
}

TEST_F(ParallelReaderThreads, ForEachBatchStopsWhenTheCallbackReturnsFalse)
{
  std::atomic<uint32_t> calls{0};
  const uint64_t count = reader(3)->forEachBatch(
      [&](const std::vector<ReplayEvent>&)
      {
        ++calls;
        return false;
      });
  EXPECT_GE(calls.load(), 1u);
  EXPECT_LE(calls.load(), 3u);
  EXPECT_EQ(count, uint64_t{calls.load()} * kTrades);
}

TEST_F(ParallelReaderThreads, ZeroMeansTheHardwareThreads)
{
  const uint32_t hardware = std::thread::hardware_concurrency();
  auto r = reader(0);
  EXPECT_EQ(r->numThreads(), hardware == 0 ? 4u : hardware);
  EXPECT_EQ(r->forEachBatch([](const std::vector<ReplayEvent>&)
                            { return true; }),
            kTotal);
}

}  // namespace

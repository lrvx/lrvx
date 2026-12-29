/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// BinaryLogWriter::failed() and failure(): whether everything the writer was
// given reached its files, and what went wrong first when it did not.
//
// An event sits in the stdio buffer, and in the block buffer of a compressed
// segment, after writeTrade has returned true. A full disk may show only on
// the flush or the close, and neither returns anything.

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/recording_metadata.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "support/captured_log.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/resource.h>
#endif

using namespace lrvx::replay;
using lrvx::test_support::CapturedLog;

namespace
{

constexpr int64_t kBase = 1'700'000'000'000'000'000LL;
constexpr std::array<CompressionType, 2> kCompressions{CompressionType::None, CompressionType::LZ4};

const char* nameOf(CompressionType c) { return c == CompressionType::LZ4 ? "lz4" : "uncompressed"; }

TradeRecord trade(int i)
{
  TradeRecord t{};
  t.exchange_ts_ns = kBase + i * 1'000'000LL;
  t.recv_ts_ns = t.exchange_ts_ns;
  t.price_raw = 100'000 + i;
  t.qty_raw = 1 + i % 5;
  t.trade_id = static_cast<uint64_t>(i);
  t.symbol_id = 1;
  return t;
}

class WriterFailedTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    _dir = std::filesystem::temp_directory_path() /
           (std::string("lrvx_writer_failed_") + info->name());
    std::filesystem::remove_all(_dir);
    std::filesystem::create_directories(_dir);
  }
  void TearDown() override { std::filesystem::remove_all(_dir); }

  WriterConfig config(CompressionType compression) const
  {
    return WriterConfig{.output_dir = _dir,
                        .output_filename = std::string(nameOf(compression)) + ".lrvx",
                        .index_interval = 100,
                        .compression = compression};
  }

  std::filesystem::path _dir;
};

bool contains(const std::string& text, const std::string& what)
{
  return text.find(what) != std::string::npos;
}

void put(const std::filesystem::path& path, const std::string& text)
{
  std::ofstream(path, std::ios::binary) << text;
}

RecordingMetadata bitcoin()
{
  RecordingMetadata m;
  m.exchange = "bybit";
  m.symbols = {{1, "BTCUSDT", "BTC", "USDT", 2, 5}};
  return m;
}

TEST_F(WriterFailedTest, StaysFalseOnAGoodFile)
{
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    BinaryLogWriter w(config(compression));
    EXPECT_FALSE(w.failed());
    for (int i = 0; i < 3000; ++i)
    {
      ASSERT_TRUE(w.writeTrade(trade(i)));
    }
    EXPECT_FALSE(w.failed());
    w.flush();
    EXPECT_FALSE(w.failed());
    w.close();
    EXPECT_FALSE(w.failed());
    w.close();
    EXPECT_FALSE(w.failed());
    EXPECT_EQ(w.failure(), "");
  }
}

TEST_F(WriterFailedTest, StaysFalseOnAWriterThatWasGivenNothing)
{
  BinaryLogWriter w(config(CompressionType::None));
  w.flush();
  EXPECT_FALSE(w.failed());
  w.close();
  EXPECT_FALSE(w.failed());
  EXPECT_EQ(w.failure(), "");
}

TEST_F(WriterFailedTest, StaysFalseAcrossRotations)
{
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    auto cfg = config(compression);
    cfg.max_segment_bytes = 10'000;
    BinaryLogWriter w(cfg);
    for (int i = 0; i < 3000; ++i)
    {
      ASSERT_TRUE(w.writeTrade(trade(i)));
    }
    w.close();
    EXPECT_GT(w.stats().segments_created, 1u);
    EXPECT_FALSE(w.failed());
    EXPECT_EQ(w.failure(), "");
  }
}

TEST_F(WriterFailedTest, ASegmentThatCannotBeOpened)
{
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const auto cfg = config(compression);
    std::filesystem::create_directory(_dir / cfg.output_filename);
    BinaryLogWriter w(cfg);
    EXPECT_FALSE(w.failed());
    EXPECT_EQ(w.failure(), "");
    EXPECT_FALSE(w.writeTrade(trade(0)));
    EXPECT_TRUE(w.failed());
    EXPECT_TRUE(contains(w.failure(), (_dir / cfg.output_filename).string())) << w.failure();
    w.close();
    EXPECT_TRUE(w.failed());
  }
}

// The directory is a file by then, so that no segment and no metadata.json can
// be written.
TEST_F(WriterFailedTest, TheFirstFailureStaysAndIsLoggedOnce)
{
  const CapturedLog log;
  const auto dir = _dir / "tape";
  auto cfg = config(CompressionType::None);
  cfg.output_dir = dir;
  cfg.metadata = bitcoin();
  BinaryLogWriter w(cfg);
  std::filesystem::remove_all(dir);
  put(dir, "not a directory");
  EXPECT_FALSE(w.writeTrade(trade(0)));
  const std::string first = w.failure();
  EXPECT_TRUE(contains(first, (dir / cfg.output_filename).string())) << first;
#ifndef _WIN32
  EXPECT_TRUE(contains(first, std::generic_category().message(ENOTDIR))) << first;
#endif

  EXPECT_FALSE(w.writeTrade(trade(1)));
  w.flush();
  EXPECT_NO_THROW(w.close());
  EXPECT_NO_THROW(w.close());
  EXPECT_EQ(w.failure(), first);
  const auto errors = log.errors();
  ASSERT_EQ(errors.size(), 1u);
  EXPECT_TRUE(contains(errors[0], first)) << errors[0];
}

TEST_F(WriterFailedTest, AMetadataFileThatCannotBeWritten)
{
  for (const bool at_close : {false, true})
  {
    SCOPED_TRACE(at_close ? "at close" : "at the first event");
    const auto dir = _dir / (at_close ? "close" : "event");
    const auto file = RecordingMetadata::metadataPath(dir);
    auto cfg = config(CompressionType::None);
    cfg.output_dir = dir;
    cfg.metadata = bitcoin();
    const CapturedLog log;
    std::optional<BinaryLogWriter> w;
    w.emplace(cfg);
    if (at_close)
    {
      EXPECT_TRUE(w->writeTrade(trade(0)));
      EXPECT_FALSE(w->failed());
      std::filesystem::remove(file);
    }
    std::filesystem::create_directory(file);
    put(file / "note.txt", "mine");
    w->writeTrade(trade(1));
    EXPECT_NO_THROW(w->close());
    EXPECT_TRUE(w->failed());
    EXPECT_TRUE(contains(w->failure(), file.string())) << w->failure();
    EXPECT_EQ(log.errors().size(), 1u);
    EXPECT_TRUE(std::filesystem::exists(file / "note.txt"));
    EXPECT_EQ(w->stats().trades_written, at_close ? 2u : 1u);
  }
}

// The destructor closes the recording and must not throw either: an exception
// that leaves it ends the program.
TEST_F(WriterFailedTest, TheDestructorOfAWriterThatCannotWrite)
{
  auto cfg = config(CompressionType::None);
  cfg.metadata = bitcoin();
  const auto file = RecordingMetadata::metadataPath(_dir);
  const CapturedLog log;
  {
    BinaryLogWriter w(cfg);
    EXPECT_TRUE(w.writeTrade(trade(0)));
    std::filesystem::remove(file);
    std::filesystem::create_directory(file);
    put(file / "note.txt", "mine");
  }
  EXPECT_EQ(CapturedLog::mentioning(log.errors(), file.string()), 1u);
}

#ifndef _WIN32
// Makes every write past `bytes` of a file fail while it lives. The limit is
// the whole process's, so nothing is printed, the failure the writer logs
// included, and nothing else is written under it.
class FileSizeCap
{
 public:
  explicit FileSizeCap(uint64_t bytes)
  {
    _oldHandler = std::signal(SIGXFSZ, SIG_IGN);
    getrlimit(RLIMIT_FSIZE, &_old);
    rlimit capped = _old;
    capped.rlim_cur = static_cast<rlim_t>(bytes);
    _set = setrlimit(RLIMIT_FSIZE, &capped) == 0;
  }
  ~FileSizeCap()
  {
    setrlimit(RLIMIT_FSIZE, &_old);
    std::signal(SIGXFSZ, _oldHandler);
  }
  FileSizeCap(const FileSizeCap&) = delete;
  FileSizeCap& operator=(const FileSizeCap&) = delete;
  bool set() const { return _set; }

 private:
  rlimit _old{};
  void (*_oldHandler)(int){SIG_DFL};
  bool _set{false};
};

TEST_F(WriterFailedTest, AWriteThatOverflowsTheBuffers)
{
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const CapturedLog log;
    BinaryLogWriter w(config(compression));
    bool capped = false;
    {
      FileSizeCap limit(1000);
      capped = limit.set();
      for (int i = 0; i < 3000; ++i)
      {
        w.writeTrade(trade(i));
      }
    }
    ASSERT_TRUE(capped);
    EXPECT_TRUE(w.failed());
    const std::string first = w.failure();
    EXPECT_TRUE(contains(first, "Cannot write " + w.currentSegmentPath().string())) << first;
    EXPECT_TRUE(contains(first, std::generic_category().message(EFBIG))) << first;
    // The disk having room again does not bring the lost events back.
    w.writeTrade(trade(3000));
    w.flush();
    EXPECT_TRUE(w.failed());
    w.close();
    EXPECT_TRUE(w.failed());
    EXPECT_EQ(w.failure(), first);
    EXPECT_EQ(log.errors().size(), 1u);
  }
}

TEST_F(WriterFailedTest, AFlushThatFails)
{
  const CapturedLog log;
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    BinaryLogWriter w(config(compression));
    for (int i = 0; i < 20; ++i)
    {
      ASSERT_TRUE(w.writeTrade(trade(i)));
    }
    EXPECT_FALSE(w.failed());
    bool capped = false;
    {
      // Less than the segment header, the one thing a compressed segment has
      // in the stdio buffer before its first block.
      FileSizeCap limit(10);
      capped = limit.set();
      w.flush();
    }
    ASSERT_TRUE(capped);
    EXPECT_TRUE(w.failed());
    EXPECT_TRUE(contains(w.failure(), w.currentSegmentPath().string())) << w.failure();
    EXPECT_TRUE(contains(w.failure(), std::generic_category().message(EFBIG))) << w.failure();
    w.close();
    EXPECT_TRUE(w.failed());
  }
}

TEST_F(WriterFailedTest, ACloseThatFails)
{
  const CapturedLog log;
  for (const auto compression : kCompressions)
  {
    uint64_t whole = 0;
    {
      BinaryLogWriter w(config(compression));
      for (int i = 0; i < 20; ++i)
      {
        ASSERT_TRUE(w.writeTrade(trade(i)));
      }
      const auto path = w.currentSegmentPath();
      w.close();
      ASSERT_FALSE(w.failed());
      whole = std::filesystem::file_size(path);
    }
    // Room for the header only, and for all but the end of the index.
    for (const uint64_t cap : {uint64_t{64}, whole - 8})
    {
      SCOPED_TRACE(std::string(nameOf(compression)) + ", room for " + std::to_string(cap) +
                   " of " + std::to_string(whole) + " bytes");
      auto again = config(compression);
      again.replace_existing = true;
      BinaryLogWriter w(again);
      for (int i = 0; i < 20; ++i)
      {
        ASSERT_TRUE(w.writeTrade(trade(i)));
      }
      EXPECT_FALSE(w.failed());
      bool capped = false;
      {
        FileSizeCap limit(cap);
        capped = limit.set();
        w.close();
      }
      ASSERT_TRUE(capped);
      EXPECT_TRUE(w.failed());
      EXPECT_TRUE(contains(w.failure(), (_dir / again.output_filename).string())) << w.failure();
      EXPECT_TRUE(contains(w.failure(), std::generic_category().message(EFBIG))) << w.failure();
    }
  }
}

TEST_F(WriterFailedTest, ASegmentLostOnRotationIsNotForgottenInTheNext)
{
  const CapturedLog log;
  auto cfg = config(CompressionType::None);
  cfg.max_segment_bytes = 2000;
  BinaryLogWriter w(cfg);
  constexpr int kFits = (2000 - sizeof(SegmentHeader)) / (sizeof(FrameHeader) + sizeof(TradeRecord));
  for (int i = 0; i < kFits; ++i)
  {
    ASSERT_TRUE(w.writeTrade(trade(i)));
  }
  ASSERT_EQ(w.stats().segments_created, 1u);
  EXPECT_FALSE(w.failed());
  const auto lost = w.currentSegmentPath();
  bool capped = false;
  {
    FileSizeCap limit(500);
    capped = limit.set();
    w.writeTrade(trade(kFits));
  }
  ASSERT_TRUE(capped);
  w.writeTrade(trade(kFits + 1));
  w.close();
  EXPECT_TRUE(w.failed());
  ASSERT_NE(w.currentSegmentPath(), lost);
  EXPECT_TRUE(contains(w.failure(), lost.string())) << w.failure();
}

TEST_F(WriterFailedTest, AMovedWriterKeepsTheAnswer)
{
  const CapturedLog log;
  BinaryLogWriter bad(config(CompressionType::None));
  ASSERT_TRUE(bad.writeTrade(trade(0)));
  bool capped = false;
  {
    FileSizeCap limit(10);
    capped = limit.set();
    bad.flush();
  }
  ASSERT_TRUE(capped);
  ASSERT_TRUE(bad.failed());
  const std::string why = bad.failure();
  EXPECT_NE(why, "");

  BinaryLogWriter constructed(std::move(bad));
  EXPECT_TRUE(constructed.failed());
  EXPECT_EQ(constructed.failure(), why);

  auto other = config(CompressionType::None);
  other.output_filename = "other.lrvx";
  BinaryLogWriter assigned(other);
  EXPECT_FALSE(assigned.failed());
  assigned = std::move(constructed);
  EXPECT_TRUE(assigned.failed());
  EXPECT_EQ(assigned.failure(), why);
}
#endif

}  // namespace

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A tape directory that does not exist, and segment files nobody can read.
//
// Both used to look like a tape without events. Now a missing directory is an
// error of every reader, and a segment file that cannot be opened or has no
// valid header is counted in segments_unreadable and logged with its path while
// the other segments are read. A directory without segments is still an empty
// tape for a reader, and an error for a backtest.

#include "lrvx/log/abstract_logger.h"
#include "lrvx/log/log_stream.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/readers/mmap_reader.h"
#include "lrvx/replay/readers/parallel_reader.h"
#include "lrvx/replay/replay_connector.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace lrvx::replay;

namespace
{

constexpr int64_t kBase = 1'700'000'000'000'000'000LL;
constexpr int kTrades = 100;

class WarningSink final : public lrvx::ILogger
{
 public:
  void info(std::string_view) override {}
  void warn(std::string_view msg) override { warnings.emplace_back(msg); }
  void error(std::string_view) override {}

  std::vector<std::string> warnings;
};

class ReplayUnreadableSegments : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _dir = std::filesystem::temp_directory_path() /
           (std::string("lrvx_unreadable_") +
            ::testing::UnitTest::GetInstance()->current_test_info()->name());
    std::filesystem::remove_all(_dir);
    std::filesystem::create_directories(_dir);
    lrvx::setGlobalLogger(&_log);
  }

  void TearDown() override
  {
    lrvx::setGlobalLogger(nullptr);
    std::filesystem::remove_all(_dir);
  }

  std::filesystem::path segment(int i) const { return _dir / ("seg" + std::to_string(i) + ".lrvx"); }

  void writeSegment(int i)
  {
    BinaryLogWriter w(WriterConfig{.output_dir = _dir,
                                   .output_filename = segment(i).filename().string()});
    for (int k = 0; k < kTrades; ++k)
    {
      TradeRecord t{};
      t.exchange_ts_ns = kBase + (i * 1000 + k) * 1'000'000LL;
      t.symbol_id = 1;
      ASSERT_TRUE(w.writeTrade(t));
    }
    w.close();
  }

  void damageHeader(int i)
  {
    std::fstream f(segment(i), std::ios::binary | std::ios::in | std::ios::out);
    f.write("XXXX", 4);
  }

  static uint64_t read(BinaryLogReader& reader)
  {
    uint64_t n = 0;
    EXPECT_TRUE(reader.forEach(
        [&](const ReplayEvent&)
        {
          ++n;
          return true;
        }));
    return n;
  }

  std::filesystem::path _dir;
  WarningSink _log;
};

TEST_F(ReplayUnreadableSegments, MissingDirectoryIsAnErrorOfEveryReader)
{
  const auto missing = _dir / "no_such_tape";
  try
  {
    BinaryLogReader reader(ReaderConfig{.data_dir = missing});
    FAIL() << "a missing directory was accepted";
  }
  catch (const TapeDirectoryNotFoundError& error)
  {
    EXPECT_EQ(error.path(), missing);
    EXPECT_EQ(error.code(), "E_IO_001");
    EXPECT_NE(std::string(error.what()).find(missing.string()), std::string::npos);
  }
  EXPECT_THROW(MmapReader(MmapReader::Config{.data_dir = missing}), TapeDirectoryNotFoundError);
  EXPECT_THROW(ParallelReader(ParallelReaderConfig{.data_dir = missing}),
               TapeDirectoryNotFoundError);
  EXPECT_THROW(createMultiSegmentReader(missing), TapeDirectoryNotFoundError);
}

TEST_F(ReplayUnreadableSegments, InspectOfAMissingDirectoryStaysEmpty)
{
  const auto missing = _dir / "no_such_tape";
  EXPECT_EQ(BinaryLogReader::inspect(missing).segment_count, 0u);
  EXPECT_EQ(BinaryLogReader::inspectWithSymbols(missing).segment_count, 0u);
}

TEST_F(ReplayUnreadableSegments, ReplayConnectorRefusesAMissingDirectoryAndCanStartLater)
{
  lrvx::ReplayConnectorConfig config;
  config.data_dir = _dir / "later";
  lrvx::ReplayConnector connector(config);
  EXPECT_THROW(connector.start(), TapeDirectoryNotFoundError);

  std::filesystem::create_directories(config.data_dir);
  EXPECT_NO_THROW(connector.start());
  connector.stop();
}

TEST_F(ReplayUnreadableSegments, EmptyDirectoryIsAnEmptyTape)
{
  BinaryLogReader reader(ReaderConfig{.data_dir = _dir});
  EXPECT_EQ(read(reader), 0u);
  EXPECT_EQ(reader.stats().segments_unreadable, 0u);
  EXPECT_TRUE(_log.warnings.empty());
}

TEST_F(ReplayUnreadableSegments, AFileOfNoBytesIsUnreadable)
{
  std::ofstream(segment(0)).close();
  BinaryLogReader reader(ReaderConfig{.data_dir = _dir});
  EXPECT_EQ(read(reader), 0u);
  EXPECT_EQ(reader.stats().segments_unreadable, 1u);
  EXPECT_EQ(reader.stats().files_read, 0u);
}

TEST_F(ReplayUnreadableSegments, OneDamagedHeaderOfThreeLeavesTheOtherTwo)
{
  for (int i = 0; i < 3; ++i)
  {
    writeSegment(i);
  }
  damageHeader(1);

  BinaryLogReader reader(ReaderConfig{.data_dir = _dir});
  EXPECT_EQ(read(reader), 2u * kTrades);
  EXPECT_EQ(reader.stats().segments_unreadable, 1u);
  EXPECT_EQ(reader.stats().files_read, 2u);

  // A second read lists the directory no more: one file, one warning.
  EXPECT_EQ(read(reader), 2u * kTrades);
  EXPECT_EQ(reader.stats().segments_unreadable, 1u);
  ASSERT_EQ(_log.warnings.size(), 1u);
  EXPECT_NE(_log.warnings[0].find(segment(1).string()), std::string::npos) << _log.warnings[0];

  EXPECT_EQ(MmapReader(MmapReader::Config{.data_dir = _dir}).stats().segments_unreadable, 1u);
  EXPECT_EQ(ParallelReader(ParallelReaderConfig{.data_dir = _dir}).stats().segments_unreadable, 1u);
}

TEST_F(ReplayUnreadableSegments, AValidHeaderWithoutEventsIsReadable)
{
  SegmentHeader header{};
  header.created_ns = kBase;
  std::ofstream(segment(0), std::ios::binary)
      .write(reinterpret_cast<const char*>(&header), sizeof(header));

  BinaryLogReader reader(ReaderConfig{.data_dir = _dir});
  EXPECT_EQ(read(reader), 0u);
  EXPECT_EQ(reader.stats().segments_unreadable, 0u);
  EXPECT_TRUE(_log.warnings.empty());
}

}  // namespace

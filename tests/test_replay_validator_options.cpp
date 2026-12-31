/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// ValidatorConfig's switches turn a check off without failing the file, and
// SegmentRepairer calls a repair a success only when the file is valid after it.

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/ops/compression.h"
#include "lrvx/replay/ops/index_builder.h"
#include "lrvx/replay/ops/validator.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

using namespace lrvx::replay;

namespace
{

constexpr int64_t kBase = 1'700'000'000'000'000'000LL;
constexpr int64_t kStep = 1'000'000'000LL;
constexpr uint32_t kEvents = 1000;
constexpr long kFrame = sizeof(FrameHeader) + sizeof(TradeRecord);

class ValidatorOptions : public ::testing::TestWithParam<CompressionType>
{
 protected:
  void SetUp() override
  {
#if !LRVX_LZ4_ENABLED
    if (GetParam() == CompressionType::LZ4)
    {
      GTEST_SKIP() << "built without LZ4";
    }
#endif
    _dir = std::filesystem::temp_directory_path() /
           ("lrvx_validator_options_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(_dir);
    _file = _dir / "tape.lrvx";
    // The interval is also the size of a compressed block: there are four.
    BinaryLogWriter writer(WriterConfig{.output_dir = _dir,
                                        .output_filename = "tape.lrvx",
                                        .index_interval = 250,
                                        .compression = GetParam()});
    for (uint32_t i = 0; i < kEvents; ++i)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = trade.recv_ts_ns = kBase + i * kStep;
      trade.trade_id = i + 1;
      trade.symbol_id = 1;
      trade.price_raw = 100;
      trade.qty_raw = 100;
      ASSERT_TRUE(writer.writeTrade(trade));
    }
    writer.close();
  }

  void TearDown() override
  {
    std::error_code ec;
    std::filesystem::remove_all(_dir, ec);
  }

  SegmentHeader header() const
  {
    SegmentHeader h;
    std::FILE* f = std::fopen(_file.string().c_str(), "rb");
    EXPECT_NE(f, nullptr);
    EXPECT_EQ(std::fread(&h, sizeof(h), 1, f), 1u);
    std::fclose(f);
    return h;
  }

  template <typename T>
  void overwrite(long at, const T& value) const
  {
    std::FILE* f = std::fopen(_file.string().c_str(), "r+b");
    ASSERT_NE(f, nullptr);
    std::fseek(f, at, SEEK_SET);
    ASSERT_EQ(std::fwrite(&value, sizeof(value), 1, f), 1u);
    std::fclose(f);
  }

  std::string contents() const
  {
    std::ifstream in(_file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }

  // The third block and the 501st plain frame both follow exactly 500 events.
  uint64_t halfway() const
  {
    if (GetParam() == CompressionType::None)
    {
      return frameAt(500);
    }
    std::ifstream in(_file, std::ios::binary);
    in.seekg(sizeof(SegmentHeader));
    for (int i = 0; i < 2; ++i)
    {
      CompressedBlockHeader block{};
      in.read(reinterpret_cast<char*>(&block), sizeof(block));
      EXPECT_TRUE(block.isValid());
      in.seekg(block.compressed_size, std::ios::cur);
    }
    EXPECT_TRUE(in.good());
    return static_cast<uint64_t>(in.tellg());
  }

  // Makes the reader stop in the middle of the file.
  void damageTheMiddle() const
  {
    if (GetParam() == CompressionType::None)
    {
      overwrite(frameAt(400), uint32_t{50u << 20});
      return;
    }
    // The second block's magic.
    CompressedBlockHeader first;
    std::FILE* f = std::fopen(_file.string().c_str(), "rb");
    ASSERT_NE(f, nullptr);
    std::fseek(f, sizeof(SegmentHeader), SEEK_SET);
    ASSERT_EQ(std::fread(&first, sizeof(first), 1, f), 1u);
    std::fclose(f);
    ASSERT_LT(first.event_count, kEvents) << "the file has one block only";
    overwrite(static_cast<long>(sizeof(SegmentHeader) + sizeof(first) + first.compressed_size),
              uint32_t{0});
  }

  void breakTheIndex() const
  {
    overwrite(static_cast<long>(header().index_offset + sizeof(SegmentIndexHeader)), int64_t{42});
  }

  // Where frame `i` of an uncompressed file starts.
  static long frameAt(long i) { return static_cast<long>(sizeof(SegmentHeader)) + i * kFrame; }

  // A size that covers the next three frames too. The file still parses to the
  // end, with three events fewer and one CRC mismatch.
  void swallowThreeFrames() const
  {
    overwrite(frameAt(400), static_cast<uint32_t>(sizeof(TradeRecord) + 3 * kFrame));
  }

  uint32_t eventsReadByTime() const
  {
    BinaryLogReader reader(ReaderConfig{
        .data_dir = _dir, .from_ns = kBase, .to_ns = kBase + kEvents * kStep});
    uint32_t count = 0;
    reader.forEach(
        [&](const ReplayEvent&)
        {
          ++count;
          return true;
        });
    return count;
  }

  void expectTheOriginalHeader() const
  {
    EXPECT_EQ(header().event_count, kEvents);
    EXPECT_EQ(header().first_event_ns, kBase);
    EXPECT_EQ(header().last_event_ns, kBase + (kEvents - 1) * kStep);
  }

  void expectRebuildToFailWithoutWriting() const
  {
    const auto before = contents();
    const auto repaired = SegmentRepairer({.backup_before_repair = false}).repair(_file);
    EXPECT_FALSE(repaired.success);
    EXPECT_FALSE(repaired.errors.empty());
    EXPECT_TRUE(contents() == before);
    const auto built = IndexBuilder().buildForSegment(_file);
    EXPECT_FALSE(built.success);
    EXPECT_FALSE(built.error.empty());
    EXPECT_TRUE(contents() == before);
  }

  std::filesystem::path _dir;
  std::filesystem::path _file;
};

// Damage that needs the place of a frame in the file, or a compressed block.
class ValidatorOptionsPlain : public ValidatorOptions
{
};
class ValidatorOptionsBlocks : public ValidatorOptions
{
};

const ValidatorConfig kNoScan{.scan_all_events = false};
const ValidatorConfig kNoIndex{.verify_index = false};
const ValidatorConfig kNeither{.verify_index = false, .scan_all_events = false};

}  // namespace

TEST_P(ValidatorOptions, AGoodFileIsValidWithAnyCheckOff)
{
  for (const auto& config : {ValidatorConfig{}, kNoScan, kNoIndex, kNeither})
  {
    const auto r = SegmentValidator(config).validate(_file);
    EXPECT_TRUE(r.valid);
    EXPECT_TRUE(r.issues.empty()) << r.issues.front().message;
    EXPECT_EQ(r.reported_event_count, kEvents);
    EXPECT_EQ(r.events_scanned, config.scan_all_events);
    EXPECT_EQ(r.actual_event_count, config.scan_all_events ? kEvents : 0u);
    EXPECT_EQ(r.index_checked, config.verify_index);
    EXPECT_EQ(r.index_valid, config.verify_index);
  }
  const auto dataset = DatasetValidator(kNeither).validate(_dir);
  EXPECT_TRUE(dataset.valid);
  EXPECT_EQ(dataset.valid_segments, 1u);
}

TEST_P(ValidatorOptions, ABadHeaderIsAnErrorWithAnyCheckOff)
{
  overwrite(0, uint32_t{0});  // the magic
  for (const auto& config : {ValidatorConfig{}, kNoScan, kNoIndex, kNeither})
  {
    const auto r = SegmentValidator(config).validate(_file);
    EXPECT_FALSE(r.valid);
    EXPECT_TRUE(r.hasCritical());
  }
}

TEST_P(ValidatorOptions, TheCheckThatIsOnStillFindsItsFault)
{
  breakTheIndex();
  EXPECT_FALSE(SegmentValidator(kNoScan).validate(_file).valid);
  EXPECT_TRUE(SegmentValidator(kNoIndex).validate(_file).valid);

  overwrite(offsetof(SegmentHeader, event_count), uint32_t{kEvents + 1});
  EXPECT_FALSE(SegmentValidator(kNoIndex).validate(_file).valid);
  EXPECT_TRUE(SegmentValidator(kNeither).validate(_file).valid);
}

TEST_P(ValidatorOptions, RepairOfADamagedFrameIsNotASuccess)
{
  damageTheMiddle();
  const auto before = SegmentValidator().validate(_file);
  ASSERT_LT(before.actual_event_count, kEvents);
  ASSERT_GT(before.actual_event_count, 0u);

  const RepairResult r = SegmentRepairer().repair(_file);
  EXPECT_FALSE(r.success);
  ASSERT_FALSE(r.errors.empty());
  EXPECT_NE(r.errors.front().find(before.issues.front().message), std::string::npos)
      << r.errors.front();

  // The header still tells of the events behind the damage.
  expectTheOriginalHeader();
}

TEST_P(ValidatorOptions, RepairFillsAHeaderThatWasNeverFinalised)
{
  overwrite(offsetof(SegmentHeader, event_count), uint32_t{0});
  overwrite(offsetof(SegmentHeader, first_event_ns), int64_t{0});
  overwrite(offsetof(SegmentHeader, last_event_ns), int64_t{0});

  const RepairResult r = SegmentRepairer().repair(_file);
  EXPECT_TRUE(r.success);
  EXPECT_TRUE(r.errors.empty()) << r.errors.front();
  expectTheOriginalHeader();
  EXPECT_TRUE(SegmentValidator().validate(_file).valid);
}

// A recorder killed in the middle of the file: the header gets the events that
// can be read, and the damage is still reported.
TEST_P(ValidatorOptions, RepairCountsTheEventsBeforeTheDamageWhenTheHeaderHasNone)
{
  damageTheMiddle();
  overwrite(offsetof(SegmentHeader, event_count), uint32_t{0});
  const uint32_t readable = SegmentValidator().validate(_file).actual_event_count;

  const RepairResult r = SegmentRepairer().repair(_file);
  EXPECT_FALSE(r.success);
  EXPECT_FALSE(r.errors.empty());
  EXPECT_EQ(header().event_count, readable);
}

TEST_P(ValidatorOptions, RebuildFindsTheIndexEvenWhenItsOffsetIsWrong)
{
  const auto original = contents();
  const auto end = header().index_offset;
  const uint64_t middle = halfway();
  const uint64_t start = sizeof(SegmentHeader);
  const uint64_t past = original.size() + 1;
  for (uint64_t offset : {middle, middle + 1, start, start - 1, uint64_t{0}, past})
  {
    for (bool direct : {true, false})
    {
      SCOPED_TRACE(::testing::Message() << "offset=" << offset << " direct=" << direct);
      std::ofstream(_file, std::ios::binary) << original;
      overwrite(offsetof(SegmentHeader, index_offset), offset);
      if (direct)
      {
        const auto built = IndexBuilder().buildForSegment(_file);
        EXPECT_TRUE(built.success) << built.error;
      }
      else
      {
        EXPECT_TRUE(SegmentRepairer({.backup_before_repair = false}).repair(_file).success);
      }
      const auto after = SegmentValidator().validate(_file);
      EXPECT_TRUE(after.valid);
      EXPECT_EQ(after.actual_event_count, kEvents);
      EXPECT_EQ(header().index_offset, end);
      EXPECT_EQ(contents().substr(start, end - start), original.substr(start, end - start));
    }
  }
}

TEST_P(ValidatorOptions, DamagedIndexHeaderAtConfirmedOffsetCanBeReplaced)
{
  const auto end = header().index_offset;
  SegmentIndexHeader damaged{};
  damaged.magic = 0;
  damaged.version = 0;
  overwrite(static_cast<long>(end), damaged);
  EXPECT_TRUE(SegmentRepairer().repair(_file).success);
  EXPECT_EQ(header().index_offset, end);
  EXPECT_EQ(eventsReadByTime(), kEvents);
  EXPECT_TRUE(SegmentValidator().validate(_file).valid);
}

TEST_P(ValidatorOptions, RebuildHandlesMissingAndDamagedIndexData)
{
  const auto end = header().index_offset;
  overwrite(static_cast<long>(end), uint32_t{1});
  ASSERT_TRUE(IndexBuilder().buildForSegment(_file).success);
  EXPECT_EQ(header().index_offset, end);
  overwrite(static_cast<long>(end + offsetof(SegmentIndexHeader, entry_count)), uint32_t{10000});
  EXPECT_TRUE(SegmentRepairer().repair(_file).success);
  std::filesystem::resize_file(_file, end);
  overwrite(offsetof(SegmentHeader, index_offset), halfway());
  EXPECT_TRUE(SegmentRepairer().repair(_file).success);
  EXPECT_EQ(header().index_offset, end);
  EXPECT_EQ(eventsReadByTime(), kEvents);
}

TEST_P(ValidatorOptions, UncertainBoundaryLeavesAllBytesUntouched)
{
  // The wrong offset is on a boundary *before* the first damaged frame.
  const uint64_t first = sizeof(SegmentHeader);
  overwrite(offsetof(SegmentHeader, index_offset), first);
  damageTheMiddle();
  expectRebuildToFailWithoutWriting();
}

TEST_P(ValidatorOptionsBlocks, RepairUsesTheWholeSegmentForTimesAfterRebuildingTheIndex)
{
  const auto original = contents();
  const auto end = header().index_offset;
  for (const auto offset : {end, halfway()})
  {
    SCOPED_TRACE(offset);
    std::ofstream(_file, std::ios::binary) << original;
    breakTheIndex();
    overwrite(offsetof(SegmentHeader, index_offset), offset);
    overwrite(offsetof(SegmentHeader, last_event_ns), kBase + 9 * kStep);
    ASSERT_TRUE(SegmentRepairer().repair(_file).success);
    expectTheOriginalHeader();
    EXPECT_EQ(header().index_offset, end);
    EXPECT_EQ(eventsReadByTime(), kEvents);
    EXPECT_TRUE(SegmentValidator().validate(_file).valid);
    const auto start = sizeof(SegmentHeader);
    EXPECT_EQ(contents().substr(start, end - start), original.substr(start, end - start));
  }
}

TEST_P(ValidatorOptionsPlain, AZeroedIndexIsNotEightEmptyEvents)
{
  const auto end = header().index_offset;
  auto damaged = contents();
  std::fill(damaged.begin() + end, damaged.end(), '\0');
  std::ofstream(_file, std::ios::binary) << damaged;
  overwrite(offsetof(SegmentHeader, event_count), kEvents - 1);
  expectRebuildToFailWithoutWriting();

  std::ofstream(_file, std::ios::binary) << damaged;
  overwrite(offsetof(SegmentHeader, index_offset), halfway());
  expectRebuildToFailWithoutWriting();
}

TEST_P(ValidatorOptions, AValidChecksumCannotMakeAShortPayloadATrade)
{
  // Replace the index with a frame containing only the timestamp.
  std::array<std::byte, sizeof(FrameHeader) + sizeof(int64_t)> bytes{};
  FrameHeader frame{.size = sizeof(int64_t), .type = static_cast<uint8_t>(EventType::Trade)};
  frame.crc32 = Crc32::compute(bytes.data() + sizeof(frame), frame.size);
  std::memcpy(bytes.data(), &frame, sizeof(frame));
  const auto packed = Compressor::compress(GetParam(), bytes);
  ASSERT_FALSE(packed.empty());
  std::filesystem::resize_file(_file, header().index_offset);
  std::ofstream out(_file, std::ios::binary | std::ios::app);
  if (GetParam() == CompressionType::LZ4)
  {
    CompressedBlockHeader block{.compressed_size = static_cast<uint32_t>(packed.size()),
                                .original_size = sizeof(bytes),
                                .event_count = 1};
    out.write(reinterpret_cast<const char*>(&block), sizeof(block));
  }
  out.write(reinterpret_cast<const char*>(packed.data()), packed.size());
  out.close();
  ASSERT_TRUE(out.good());
  overwrite(offsetof(SegmentHeader, index_offset), halfway());
  expectRebuildToFailWithoutWriting();
}

TEST_P(ValidatorOptions, DamagedDataIsNotAnIndexEvenWithStaleCounters)
{
  const auto middle = halfway();
  overwrite(offsetof(SegmentHeader, index_offset), middle);
  overwrite(offsetof(SegmentHeader, event_count), kEvents / 2);
  if (GetParam() == CompressionType::None)
  {
    overwrite(static_cast<long>(middle + offsetof(FrameHeader, crc32)), uint32_t{0});
  }
  else
  {
    overwrite(static_cast<long>(middle), uint32_t{0});
  }
  const auto before = contents();
  EXPECT_FALSE(SegmentRepairer().repair(_file).success);
  EXPECT_EQ(contents(), before);
}

TEST_P(ValidatorOptionsBlocks, AShortBlockCountMustNotHideAFrame)
{
  overwrite(offsetof(SegmentHeader, index_offset), halfway());
  overwrite(sizeof(SegmentHeader) + offsetof(CompressedBlockHeader, event_count), uint16_t{249});
  const auto before = contents();
  EXPECT_FALSE(IndexBuilder().buildForSegment(_file).success);
  EXPECT_EQ(contents(), before);
}

TEST_P(ValidatorOptions, RepairRebuildsABrokenIndex)
{
  breakTheIndex();
  const RepairResult r = SegmentRepairer().repair(_file);
  EXPECT_TRUE(r.success);
  EXPECT_TRUE(r.errors.empty()) << r.errors.front();
  EXPECT_TRUE(SegmentValidator().validate(_file).index_valid);
}

TEST_P(ValidatorOptions, RepairOfAFileWithAForeignHeaderIsNotASuccess)
{
  overwrite(0, uint32_t{0});
  const RepairResult r = SegmentRepairer().repair(_file);
  EXPECT_FALSE(r.success);
  EXPECT_FALSE(r.errors.empty());
}

// A result with nothing counted must not end up in the header, and an index
// nobody looked at must not pass for a good one.
TEST_P(ValidatorOptions, RepairDoesNotTrustAValidationThatSkippedAPart)
{
  const auto unscanned = SegmentValidator(kNoScan).validate(_file);
  EXPECT_TRUE(SegmentRepairer().repair(_file, unscanned).success);
  EXPECT_EQ(header().event_count, kEvents);

  breakTheIndex();
  const auto unchecked = SegmentValidator(kNoIndex).validate(_file);
  ASSERT_TRUE(unchecked.valid);
  EXPECT_TRUE(SegmentRepairer().repair(_file, unchecked).success);
  EXPECT_TRUE(SegmentValidator().validate(_file).index_valid);
}

// The validator without the CRC check never saw the damage: its count is three
// short and it has no issue to say why.
TEST_P(ValidatorOptionsPlain, RepairDoesNotTrustAValidationThatMissedTheDamage)
{
  swallowThreeFrames();
  const auto blind = SegmentValidator({.verify_crc = false}).validate(_file);
  ASSERT_EQ(blind.actual_event_count, kEvents - 3);

  EXPECT_FALSE(SegmentRepairer().repair(_file, blind).success);
  expectTheOriginalHeader();
}

TEST_P(ValidatorOptions, RepairFillsTheTimeRangeWhenTheValidationSkippedTheTimes)
{
  overwrite(offsetof(SegmentHeader, event_count), uint32_t{0});
  overwrite(offsetof(SegmentHeader, first_event_ns), int64_t{0});
  overwrite(offsetof(SegmentHeader, last_event_ns), int64_t{0});
  const auto untimed = SegmentValidator({.verify_timestamps = false}).validate(_file);

  EXPECT_TRUE(SegmentRepairer().repair(_file, untimed).success);
  expectTheOriginalHeader();
}

// The counts are equal here. The time in the damaged frame must not become the
// end of the range: a read by time would skip the whole file.
TEST_P(ValidatorOptionsPlain, RepairKeepsTheTimeRangeWhenTheLastEventIsDamaged)
{
  overwrite(frameAt(kEvents - 1) + static_cast<long>(sizeof(FrameHeader) +
                                                     offsetof(TradeRecord, exchange_ts_ns)),
            int64_t{5});
  ASSERT_EQ(SegmentValidator().validate(_file).actual_event_count, kEvents);
  ASSERT_EQ(eventsReadByTime(), kEvents - 1);

  EXPECT_FALSE(SegmentRepairer().repair(_file).success);
  expectTheOriginalHeader();
  EXPECT_EQ(eventsReadByTime(), kEvents - 1);
}

TEST_P(ValidatorOptionsPlain, RepairKeepsTheHeaderWhenAWrongSizeSkipsFrames)
{
  swallowThreeFrames();
  const auto before = SegmentValidator().validate(_file);
  ASSERT_EQ(before.actual_event_count, kEvents - 3);
  ASSERT_EQ(before.issues.front().type, IssueType::FrameCrcMismatch);

  EXPECT_FALSE(SegmentRepairer().repair(_file).success);
  expectTheOriginalHeader();
}

TEST_P(ValidatorOptionsPlain, RepairKeepsTheHeaderWhenAFrameReachesPastTheEnd)
{
  overwrite(frameAt(400), uint32_t{5u << 20});  // under the size limit, over the file
  const auto before = SegmentValidator().validate(_file);
  ASSERT_EQ(before.actual_event_count, 400u);
  ASSERT_EQ(before.issues.front().type, IssueType::FrameTruncated);

  EXPECT_FALSE(SegmentRepairer().repair(_file).success);
  expectTheOriginalHeader();
}

TEST_P(ValidatorOptionsBlocks, RepairKeepsTheHeaderWhenABlockDoesNotDecompress)
{
  // The first block's data: a literal run longer than the block.
  overwrite(static_cast<long>(sizeof(SegmentHeader) + sizeof(CompressedBlockHeader)),
            uint64_t{0xFFFFFFFFFFFFFFFFull});
  const auto before = SegmentValidator().validate(_file);
  ASSERT_EQ(before.actual_event_count, kEvents - 250);
  ASSERT_EQ(before.issues.front().type, IssueType::BlockDecompressionFailed);

  EXPECT_FALSE(SegmentRepairer().repair(_file).success);
  expectTheOriginalHeader();
}

INSTANTIATE_TEST_SUITE_P(Plain, ValidatorOptionsPlain, ::testing::Values(CompressionType::None));
INSTANTIATE_TEST_SUITE_P(Blocks, ValidatorOptionsBlocks, ::testing::Values(CompressionType::LZ4));
INSTANTIATE_TEST_SUITE_P(Compression, ValidatorOptions,
                         ::testing::Values(CompressionType::None, CompressionType::LZ4),
                         [](const auto& info)
                         { return info.param == CompressionType::None ? "None" : "LZ4"; });

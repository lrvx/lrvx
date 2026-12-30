/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What the validators say when they cannot read their input: the issue names
// the file or the directory.

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/ops/validator.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx::replay;

namespace
{

std::filesystem::path scratchDir(const std::string& tag)
{
  auto dir = std::filesystem::temp_directory_path() /
             ("lrvx_validator_messages_" + tag + "_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);
  return dir;
}

const ValidationIssue* find(const std::vector<ValidationIssue>& issues, IssueType type)
{
  for (const auto& issue : issues)
  {
    if (issue.type == type)
    {
      return &issue;
    }
  }
  return nullptr;
}

}  // namespace

TEST(ValidatorMessages, AFileThatCannotBeOpenedIsNamed)
{
  const auto dir = scratchDir("locked");
  const auto path = dir / "locked.lrvx";
  std::ofstream(path, std::ios::binary) << std::string(256, 'x');
  std::filesystem::permissions(path, std::filesystem::perms::none);
  if (std::FILE* f = std::fopen(path.string().c_str(), "rb"))
  {
    std::fclose(f);
    std::filesystem::remove_all(dir);
    GTEST_SKIP() << "this user can read a file with no permission bits";
  }

  const auto result = SegmentValidator().validate(path);
  std::filesystem::permissions(path, std::filesystem::perms::owner_all);
  std::filesystem::remove_all(dir);

  EXPECT_FALSE(result.valid);
  const ValidationIssue* issue = find(result.issues, IssueType::FileReadError);
  ASSERT_NE(issue, nullptr);
  EXPECT_EQ(issue->message, "Cannot open file for reading: " + path.string());
}

TEST(ValidatorMessages, AFileShorterThanItsHeaderIsCritical)
{
  const auto dir = scratchDir("short");
  const auto path = dir / "short.lrvx";
  std::ofstream(path, std::ios::binary) << std::string(sizeof(SegmentHeader) - 1, 'x');
  const auto result = SegmentValidator().validate(path);
  std::filesystem::remove_all(dir);

  EXPECT_FALSE(result.valid);
  const ValidationIssue* issue = find(result.issues, IssueType::HeaderCorrupted);
  ASSERT_NE(issue, nullptr);
  EXPECT_EQ(issue->severity, IssueSeverity::Critical);
  EXPECT_EQ(issue->message, "Cannot read segment header");
}

// Two of the five frames have a flipped payload byte.
TEST(ValidatorMessages, EveryFrameWithAWrongCrcIsNamed)
{
  const auto dir = scratchDir("crc");
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = dir, .output_filename = "crc.lrvx"});
    for (int i = 0; i < 5; ++i)
    {
      TradeRecord trade{};
      trade.exchange_ts_ns = 1'700'000'000'000'000'000LL + i;
      trade.recv_ts_ns = trade.exchange_ts_ns;
      trade.price_raw = 100;
      trade.qty_raw = 100;
      trade.symbol_id = 1;
      ASSERT_TRUE(writer.writeTrade(trade));
    }
    writer.close();
  }
  const auto path = dir / "crc.lrvx";
  constexpr size_t kFrame = sizeof(FrameHeader) + sizeof(TradeRecord);
  const auto frameAt = [](size_t event)
  { return sizeof(SegmentHeader) + event * kFrame; };
  {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    for (const size_t event : {1u, 3u})
    {
      const auto at = static_cast<std::streamoff>(frameAt(event) + sizeof(FrameHeader) +
                                                  offsetof(TradeRecord, qty_raw));
      file.seekp(at);
      file.put('\x7f');
    }
  }

  const auto all = SegmentValidator().validate(path);
  const auto first = SegmentValidator(ValidatorConfig{.stop_on_first_error = true}).validate(path);
  const auto unchecked = SegmentValidator(ValidatorConfig{.verify_crc = false}).validate(path);
  std::filesystem::remove_all(dir);

  EXPECT_FALSE(all.valid);
  EXPECT_EQ(all.crc_errors, 2u);
  EXPECT_EQ(all.actual_event_count, 5u) << "the frames after a wrong one are still read";
  std::vector<std::pair<uint64_t, uint64_t>> places;
  for (const auto& issue : all.issues)
  {
    if (issue.type == IssueType::FrameCrcMismatch)
    {
      EXPECT_EQ(issue.severity, IssueSeverity::Error);
      places.emplace_back(issue.event_index, issue.file_offset);
    }
  }
  const std::vector<std::pair<uint64_t, uint64_t>> expected = {{1, frameAt(1)}, {3, frameAt(3)}};
  EXPECT_EQ(places, expected);

  EXPECT_FALSE(first.valid);
  EXPECT_EQ(first.crc_errors, 1u);

  EXPECT_TRUE(unchecked.valid);
  EXPECT_EQ(unchecked.crc_errors, 0u);
}

TEST(ValidatorMessages, AMissingDatasetDirectoryIsAnIssueThatNamesIt)
{
  const auto dir = scratchDir("missing");
  const auto missing = dir / "no_such_directory";

  const auto result = DatasetValidator().validate(missing);
  EXPECT_FALSE(result.valid);
  EXPECT_EQ(result.total_segments, 0u);
  EXPECT_GE(result.total_errors, 1u);
  const ValidationIssue* issue = find(result.issues, IssueType::FileNotFound);
  ASSERT_NE(issue, nullptr);
  EXPECT_EQ(issue->severity, IssueSeverity::Critical);
  EXPECT_EQ(issue->message, "Directory not found: " + missing.string());
  std::filesystem::remove_all(dir);
}

// A path that is a file used to throw std::filesystem::filesystem_error out
// of validate(), which is documented to return a result.
TEST(ValidatorMessages, ADatasetPathThatIsNotADirectoryIsAnIssueNotAnException)
{
  const auto dir = scratchDir("file");
  const auto file = dir / "a_file";
  std::ofstream(file) << "not a directory";

  DatasetValidationResult result;
  ASSERT_NO_THROW(result = DatasetValidator().validate(file));
  EXPECT_FALSE(result.valid);
  const ValidationIssue* issue = find(result.issues, IssueType::FileReadError);
  ASSERT_NE(issue, nullptr);
  EXPECT_NE(issue->message.find("Cannot read directory: " + file.string()), std::string::npos)
      << issue->message;
  std::filesystem::remove_all(dir);
}

// repair() said "File not found" and nothing else; validate() names the file
// in the same words.
TEST(ValidatorMessages, RepairNamesTheFileItCannotFind)
{
  const auto dir = scratchDir("repair");
  const auto missing = dir / "no_such_segment.lrvx";

  const RepairResult direct = SegmentRepairer().repair(missing);
  EXPECT_FALSE(direct.success);
  ASSERT_EQ(direct.errors.size(), 1u);
  EXPECT_EQ(direct.errors.front(), "File not found: " + missing.string());

  SegmentValidationResult validation;
  const RepairResult given = SegmentRepairer().repair(missing, validation);
  ASSERT_EQ(given.errors.size(), 1u);
  EXPECT_EQ(given.errors.front(), "File not found: " + missing.string());
  std::filesystem::remove_all(dir);
}

// The repair's other errors named nothing: "Cannot read header" for one
// segment of a directory left the caller to guess which.
TEST(ValidatorMessages, RepairNamesTheFileInEveryError)
{
  const auto dir = std::filesystem::temp_directory_path() / "lrvx_repair_names_the_file";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  const auto expectOneErrorNaming =
      [](const RepairResult& r, const std::string& what, const std::filesystem::path& file)
  {
    ASSERT_EQ(r.errors.size(), 1u);
    EXPECT_EQ(r.errors.front().rfind(what, 0), 0u) << r.errors.front();
    EXPECT_NE(r.errors.front().find(file.string()), std::string::npos) << r.errors.front();
  };

  RepairConfig inPlace;
  inPlace.backup_before_repair = false;

  // Too short to hold a header.
  const auto empty = dir / "empty.lrvx";
  std::ofstream(empty, std::ios::binary).close();
  expectOneErrorNaming(SegmentRepairer(inPlace).repair(empty),
                       "Still wrong after the repair: Cannot read segment header", empty);

  // Not a file at all. Linux opens a directory and fails to read it, Windows
  // does not open it, so only the start of the message is the same.
  const auto notAFile = dir / "directory.lrvx";
  std::filesystem::create_directories(notAFile);
  expectOneErrorNaming(SegmentRepairer(inPlace).repair(notAFile),
                       "Still wrong after the repair: Cannot ", notAFile);

  // The backup's name is taken by a directory.
  const auto segment = dir / "segment.lrvx";
  std::ofstream(segment, std::ios::binary) << "not a segment";
  std::filesystem::create_directories(dir / "segment.lrvx.backup");
  const RepairResult backedUp = SegmentRepairer().repair(segment);
  expectOneErrorNaming(backedUp, "Failed to create backup", segment);
  EXPECT_NE(backedUp.errors.front().find("segment.lrvx.backup"), std::string::npos)
      << backedUp.errors.front();

  std::filesystem::remove_all(dir);
}

// The count in the header is wrong and the file is read-only.
TEST(ValidatorMessages, RepairNamesTheFileItCannotWrite)
{
  const auto dir = scratchDir("read_only");
  const auto path = dir / "read_only.lrvx";
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = dir, .output_filename = "read_only.lrvx"});
    TradeRecord trade{};
    trade.exchange_ts_ns = trade.recv_ts_ns = 1'700'000'000'000'000'000LL;
    trade.price_raw = trade.qty_raw = 100;
    trade.symbol_id = 1;
    ASSERT_TRUE(writer.writeTrade(trade));
    writer.close();
  }
  std::FILE* f = std::fopen(path.string().c_str(), "r+b");
  ASSERT_NE(f, nullptr);
  const uint32_t wrongCount = 2;
  std::fseek(f, offsetof(SegmentHeader, event_count), SEEK_SET);
  ASSERT_EQ(std::fwrite(&wrongCount, sizeof(wrongCount), 1, f), 1u);
  std::fclose(f);

  std::filesystem::permissions(path, std::filesystem::perms::owner_read);
  if (std::FILE* writable = std::fopen(path.string().c_str(), "r+b"))
  {
    std::fclose(writable);
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    std::filesystem::remove_all(dir);
    GTEST_SKIP() << "this user can write to a read-only file";
  }

  RepairConfig inPlace;
  inPlace.backup_before_repair = false;
  const RepairResult r = SegmentRepairer(inPlace).repair(path);
  std::filesystem::permissions(path, std::filesystem::perms::owner_all);
  std::filesystem::remove_all(dir);

  EXPECT_FALSE(r.success);
  ASSERT_EQ(r.errors.size(), 1u);
  EXPECT_EQ(r.errors.front(), "Cannot open file for writing: " + path.string());
}

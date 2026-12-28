/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace lrvx::replay
{

namespace detail
{
class OutputMetadata;
}

struct MergeResult
{
  bool success{false};
  std::filesystem::path output_path;  // empty when no file was written
  uint32_t segments_merged{0};        // inputs that were read whole
  uint64_t events_written{0};
  uint64_t bytes_written{0};
  std::vector<std::string> errors;
};

struct SplitResult
{
  bool success{false};
  std::vector<std::filesystem::path> output_paths;
  uint32_t segments_created{0};
  uint64_t events_written{0};
  std::vector<std::string> errors;
};

struct ExportResult
{
  bool success{false};
  std::filesystem::path output_path;
  uint64_t events_exported{0};
  uint64_t bytes_written{0};
  std::vector<std::string> errors;
};

struct MergeConfig
{
  std::filesystem::path output_dir;
  // ".lrvx" is added when it has no extension of a segment. Empty: a name from
  // the current time.
  std::string output_name;
  bool create_index{true};
  uint16_t index_interval{kDefaultIndexInterval};
  CompressionType compression{CompressionType::None};
  bool preserve_timestamps{true};
  bool sort_by_timestamp{true};
  uint64_t max_output_size{0};
};

enum class SplitMode
{
  ByTime,
  ByEventCount,
  BySize,
  BySymbol,
};

struct SplitConfig
{
  std::filesystem::path output_dir;
  SplitMode mode{SplitMode::ByTime};

  // 0 in any of the three is its default.
  int64_t time_interval_ns{3600LL * 1000000000LL};
  uint64_t events_per_file{1000000};
  uint64_t bytes_per_file{256ull << 20};

  bool create_index{true};
  uint16_t index_interval{kDefaultIndexInterval};
  CompressionType compression{CompressionType::None};
};

enum class ExportFormat
{
  CSV,
  JSON,
  JSONLines,
  Binary,
};

struct ExportConfig
{
  std::filesystem::path output_path;
  ExportFormat format{ExportFormat::CSV};

  std::optional<int64_t> from_ts;
  std::optional<int64_t> to_ts;
  std::set<uint32_t> symbols;
  bool trades_only{false};
  bool books_only{false};

  char delimiter{','};
  bool include_header{true};

  bool pretty_print{false};
  int indent{2};

  CompressionType compression{CompressionType::None};
  bool create_index{true};
  uint16_t index_interval{kDefaultIndexInterval};
};

// What a range extraction actually covered. `extractTimeRange` fills it when
// the caller passes one: a requested window that reaches outside the input is
// not an error, but it is something the caller almost always wants to know.
struct RangeExtractStats
{
  uint64_t events_written{0};
  // Earliest and latest non-zero event of the input: exact for a Sorted
  // segment (read off its header, or its index and last block) and for one
  // without the Sorted flag (taken from the extraction's walk, which visits
  // every event of such a segment). A Sorted segment without a usable index
  // reports the first and last event it wrote.
  int64_t input_first_ns{0};
  int64_t input_last_ns{0};
  bool requested_from_before_data{false};
  bool requested_to_after_data{false};
  bool used_index{false};
};

// Operations on recorded segments.
//
// The result is written to a temporary file beside the output and renamed
// over it when it is complete. So the output of an operation that writes a
// segment may be its input, under any name for the same file, and after a
// failure (or an exception from a callback) a file that was at the output is
// as it was. A symbolic link stays one and its target is replaced; a replaced
// file keeps its permission bits. An output that is no regular file, a pipe
// or a device, is written directly.
//
// An input is read whole when every record and block of it could be decoded
// and matched its checksum, and, where the events go to another segment, was
// of a type this build knows. The cut off tail of a segment still being
// written is a normal end. An input not read whole is an error that names it.
//
// A segment written to another directory than that of its inputs takes their
// metadata.json with it: the names of the symbols it holds, the exchange, the
// scales, and the counts and the time range of the events in the directory. A
// metadata.json that is there already is extended. None is written, and one
// that is there stays as it is, when an input directory has none, when the
// inputs are of different exchanges, kinds of instrument or scales, or when the
// output directory holds other segments and no metadata.json; the log says so,
// except when no input directory has one.
// When the files give one symbol id to two instruments, writing an event of it
// is an error.
class SegmentOps
{
 public:
  using ProgressCallback = std::function<void(uint64_t, uint64_t)>;

  // An input that cannot be opened is skipped, and one that is not read whole
  // gives the events that could be read. `errors` names each and `success` is
  // false. A result of only a part of the inputs is written when there is no
  // file at the output, and never replaces one: that is an error more, and no
  // event is counted.
  static MergeResult merge(const std::vector<std::filesystem::path>& input_paths,
                           const MergeConfig& config);
  static MergeResult mergeDirectory(const std::filesystem::path& input_dir,
                                    const MergeConfig& config);
  static MergeResult merge(const std::vector<std::filesystem::path>& input_paths,
                           const MergeConfig& config, ProgressCallback progress);

  // The parts are put in place together, when the input was read whole and all
  // of them are written. A part whose name an earlier part of the same call
  // has gets "_2", "_3", ... before the extension. A file that is there under
  // the name of a part is replaced when it is an input or the same part from an
  // earlier call; any other is an error and nothing is written.
  // splitDirectory reads every segment before it puts any part
  // in place. A segment it cannot read whole gives no part and an error, and
  // the others are still split, unless one of their parts has the name of
  // that segment: then nothing is written.
  static SplitResult split(const std::filesystem::path& input_path, const SplitConfig& config);
  static SplitResult splitDirectory(const std::filesystem::path& input_dir,
                                    const SplitConfig& config);
  static SplitResult split(const std::filesystem::path& input_path, const SplitConfig& config,
                           ProgressCallback progress);

  // A text format does not take the input itself as the output. A Binary
  // export writes a segment, as filter() and merge() do. exportDirectory
  // treats segments that cannot be opened or read whole as merge() does.
  static ExportResult exportData(const std::filesystem::path& input_path,
                                 const ExportConfig& config);
  static ExportResult exportDirectory(const std::filesystem::path& input_dir,
                                      const ExportConfig& config);
  static ExportResult exportData(const std::filesystem::path& input_path,
                                 const ExportConfig& config, ProgressCallback progress);

  // The four below take an optional `error`: left empty when the operation
  // ran, set to the reason when the input could not be read whole or the
  // output could not be written. A count of 0 with no error is a filter that
  // matched nothing: no file is written and one at the output stays.
  //
  // filter and the two extracts write to output_dir / output_filename of the
  // config; `output_path` does not choose the file. Without an
  // output_filename the writer names its files in output_dir and rotates them
  // as it goes, and those it has closed stay after a failure. With a metadata
  // in the config that is what metadata.json is written from.
  //
  // extractTimeRange reads a Sorted segment only as far as the window needs,
  // and damage outside of what it reads is not an error.
  static bool recompress(const std::filesystem::path& input_path,
                         const std::filesystem::path& output_path, CompressionType new_compression,
                         std::string* error = nullptr);

  static uint64_t filter(const std::filesystem::path& input_path,
                         const std::filesystem::path& output_path,
                         const std::function<bool(const ReplayEvent&)>& predicate,
                         const WriterConfig& output_config, std::string* error = nullptr);

  static uint64_t extractSymbols(const std::filesystem::path& input_path,
                                 const std::filesystem::path& output_path,
                                 const std::set<uint32_t>& symbols, const WriterConfig& config,
                                 std::string* error = nullptr);

  static uint64_t extractTimeRange(const std::filesystem::path& input_path,
                                   const std::filesystem::path& output_path, int64_t from_ns,
                                   int64_t to_ns, const WriterConfig& config,
                                   RangeExtractStats* stats = nullptr,
                                   std::string* error = nullptr);

 private:
  static std::string formatCSVEvent(const ReplayEvent& event, char delimiter);
  static std::string formatJSONEvent(const ReplayEvent& event, bool pretty, int indent);
  static std::filesystem::path generateSplitPath(const std::filesystem::path& output_dir,
                                                 uint32_t index, SplitMode mode,
                                                 int64_t boundary_value);

  static MergeResult mergeSelected(const std::vector<std::filesystem::path>& input_paths,
                                   const MergeConfig& config, const ExportConfig* selection,
                                   const ProgressCallback& progress);

  struct SplitRun;
  static SplitResult splitAll(const std::vector<std::filesystem::path>& input_paths,
                              const SplitConfig& given_config, const ProgressCallback& progress);
  static SplitRun readParts(const std::filesystem::path& input_path, const SplitConfig& config,
                            const detail::OutputMetadata& metadata,
                            const ProgressCallback& progress,
                            std::map<std::string, uint32_t>& given);
  static SplitResult placeParts(const std::vector<SplitRun>& runs);
  static ExportResult exportText(const std::vector<std::filesystem::path>& input_paths,
                                 const ExportConfig& config, bool several,
                                 const ProgressCallback& progress);
};

inline MergeResult quickMerge(const std::filesystem::path& input_dir,
                              const std::filesystem::path& output_dir)
{
  MergeConfig config{.output_dir = output_dir};
  return SegmentOps::mergeDirectory(input_dir, config);
}

inline ExportResult quickExportCSV(const std::filesystem::path& input_path,
                                   const std::filesystem::path& output_path)
{
  ExportConfig config{.output_path = output_path, .format = ExportFormat::CSV};
  return SegmentOps::exportData(input_path, config);
}

inline SplitResult quickSplitByHour(const std::filesystem::path& input_path,
                                    const std::filesystem::path& output_dir)
{
  SplitConfig config{.output_dir = output_dir,
                     .mode = SplitMode::ByTime,
                     .time_interval_ns = 3600LL * 1000000000LL};
  return SegmentOps::split(input_path, config);
}

}  // namespace lrvx::replay

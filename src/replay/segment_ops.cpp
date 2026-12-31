/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/ops/segment_ops.h"

#include "closing_metadata.h"
#include "lrvx/log/log.h"
#include "output_metadata.h"
#include "segment_bounds.h"
#include "segment_files.h"
#include "staged_file.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace lrvx::replay
{

static std::vector<std::filesystem::path> collectSegmentPaths(const std::filesystem::path& dir)
{
  std::vector<std::filesystem::path> paths;

  if (!std::filesystem::exists(dir))
  {
    return paths;
  }

  for (const auto& entry : std::filesystem::directory_iterator(dir))
  {
    if (entry.is_regular_file() && detail::isSegmentFile(entry.path()))
    {
      paths.push_back(entry.path());
    }
  }

  std::sort(paths.begin(), paths.end());
  return paths;
}

// Payload bytes a record occupies on the tape, frame header excluded. Used by
// the size-based split to decide when a segment is full.
static size_t replayEventPayloadBytes(const ReplayEvent& event)
{
  switch (event.type)
  {
    case EventType::Trade:
      return sizeof(TradeRecord);
    case EventType::OptionQuote:
      return sizeof(OptionQuoteRecord);
    case EventType::PoolState:
      return sizeof(PoolStateRecordHeader) + event.pool_state_payload.size();
    case EventType::BookSnapshot:
    case EventType::BookDelta:
    case EventType::BookTop:
      return sizeof(BookRecordHeader) +
             (event.bids.size() + event.asks.size()) * sizeof(BookLevel);
  }
  return 0;
}

// One dispatcher for every record type the format carries. The ops layer used
// to know only "trade or book", so an option quote or a pool-state record went
// out through writeBook with whatever level counts the previous book left in
// the reused ReplayEvent. The result was a frame announcing levels it did not
// contain, which the reader rejects and treats as end of file -- the rest of
// the tape became unreachable while the op reported success.
static bool writeReplayEvent(BinaryLogWriter& writer, const ReplayEvent& event)
{
  switch (event.type)
  {
    case EventType::Trade:
      return writer.writeTrade(event.trade);
    case EventType::OptionQuote:
      return writer.writeOptionQuote(event.option_quote);
    case EventType::PoolState:
      return writer.writePoolState(event.pool_state_header, event.pool_state_payload.data(),
                                   event.pool_state_payload.size());
    case EventType::BookSnapshot:
    case EventType::BookDelta:
    case EventType::BookTop:
      return writer.writeBook(event.book_header, event.bids, event.asks);
  }
  return false;
}

namespace
{

constexpr const char* kNoSegmentsInDirectory = "No segment files found in directory";

std::string cannotOpenInput(const std::filesystem::path& p)
{
  return "Cannot open input file: " + p.string();
}

std::string cannotWriteOutput(const std::filesystem::path& p)
{
  return "Cannot write output file: " + p.string();
}

// What a merge or an export of several inputs says when it has only a part of
// them and a file is at the output.
std::string outputLeftAsItWas(const std::filesystem::path& p)
{
  return "Output file left as it was, the inputs were not all read: " + p.string();
}

// Of a file in place, with its header and index.
uint64_t fileSize(const std::filesystem::path& p)
{
  std::error_code ec;
  const auto size = std::filesystem::file_size(p, ec);
  return ec ? 0 : size;
}

// Whether two segments are the same but for the time they were created at.
bool sameSegment(const std::filesystem::path& a, const std::filesystem::path& b)
{
  const detail::FilePtr files[] = {detail::FilePtr(std::fopen(a.string().c_str(), "rb")),
                                   detail::FilePtr(std::fopen(b.string().c_str(), "rb"))};
  if (!files[0] || !files[1] || fileSize(a) != fileSize(b))
  {
    return false;
  }
  std::vector<char> blocks[2] = {std::vector<char>(1u << 16), std::vector<char>(1u << 16)};
  for (bool first = true;; first = false)
  {
    size_t read[2];
    for (int i = 0; i < 2; ++i)
    {
      read[i] = std::fread(blocks[i].data(), 1, blocks[i].size(), files[i].get());
      if (first && read[i] >= sizeof(SegmentHeader))
      {
        std::memset(blocks[i].data() + offsetof(SegmentHeader, created_ns), 0,
                    sizeof(SegmentHeader::created_ns));
      }
    }
    if (read[0] != read[1] || std::memcmp(blocks[0].data(), blocks[1].data(), read[0]) != 0)
    {
      return false;
    }
    if (read[0] < blocks[0].size())
    {
      return std::ferror(files[0].get()) == 0 && std::ferror(files[1].get()) == 0;
    }
  }
}

// Why `iter`, whose next() has returned false, did not give all of `input`.
// Empty when it did. `copying`: the events go to another segment, which would
// lack the records this build does not know.
std::string notReadWhole(const BinaryLogIterator& iter, const std::filesystem::path& input,
                         bool copying)
{
  std::string why;
  if (iter.truncated())
  {
    why = "it stops at data that cannot be decoded";
  }
  else if (iter.crcErrors() > 0)
  {
    why = std::to_string(iter.crcErrors()) + " record(s) do not match their checksum";
  }
  else if (copying && iter.unknownFramesSkipped() > 0)
  {
    why = std::to_string(iter.unknownFramesSkipped()) + " record(s) of an unknown type";
  }
  else
  {
    return {};
  }
  return "Input file not read whole: " + input.string() + ": " + why;
}

// The segment an operation writes. The first event opens it, so an operation
// that selects none leaves the output alone. commit() puts it in place;
// without that nothing of it stays.
//
// A config without a file name leaves the names and the rotation to the
// writer, which then writes to output_dir as it goes.
class SegmentOutput
{
 public:
  // `metadata` describes the outputs of the operation, for a config that has
  // no metadata of its own.
  SegmentOutput(const WriterConfig& config, const detail::OutputMetadata& metadata)
      : _path(config.output_dir / config.output_filename), _config(config), _metadata(metadata)
  {
    // An output path without a directory names a file in the current one.
    if (_config.output_dir.empty())
    {
      _config.output_dir = ".";
    }
    std::error_code ec;
    std::filesystem::create_directories(_config.output_dir, ec);
    _has_dir = std::filesystem::is_directory(_config.output_dir, ec);
  }

  // The output as the caller gave it.
  const std::filesystem::path& path() const { return _path; }

  // Whether commit() would replace a file that is there now.
  bool replaces() const
  {
    std::error_code ec;
    return _file ? _file->replaces() : std::filesystem::is_regular_file(_path, ec);
  }

  // Whether that file is another segment than this one.
  bool replacesAnother() const
  {
    std::error_code ec;
    return _file && _file->replaces() && std::filesystem::exists(_file->path(), ec) &&
           !sameSegment(_file->path(), _path);
  }

  bool write(const ReplayEvent& event)
  {
    if (!_writer && !open())
    {
      return false;
    }
    if (_written.add(event))
    {
      if (const std::string* conflict = _metadata.conflict(event.symbolId()))
      {
        _conflict = *conflict;
        return false;
      }
    }
    return writeReplayEvent(*_writer, event);
  }

  // False when some of what was written did not reach the file.
  bool close()
  {
    if (_writer)
    {
      _writer->close();
      _stats = _writer->stats();
      _failed = _writer->failed();
      _writer.reset();
    }
    return !_failed;
  }

  // Why write() or close() returned false.
  std::string failure() const
  {
    return cannotWriteOutput(_path) + (_conflict.empty() ? "" : ": " + _conflict);
  }

  // Closed outputs of one operation put in place together, with the
  // metadata.json that describes them: all of them or none. Returns why they
  // could not be, empty when they are.
  static std::string commit(std::span<SegmentOutput* const> outputs)
  {
    std::vector<detail::StagedFile*> files;
    for (SegmentOutput* output : outputs)
    {
      if (output->_file)
      {
        files.push_back(&*output->_file);
      }
    }
    std::optional<detail::StagedFile> metadata_file;
    std::string error;
    if (const auto metadata = describe(outputs, error))
    {
      metadata_file.emplace(metadata->first);
      if (metadata_file->path().empty() || !metadata->second.save(metadata_file->path()))
      {
        return cannotWriteOutput(metadata->first);
      }
      files.push_back(&*metadata_file);
    }
    if (!error.empty())
    {
      return error;
    }
    const detail::StagedFile* const failed = detail::placeAll(files);
    return failed != nullptr ? cannotWriteOutput(failed->output()) : std::string();
  }

  std::string commit()
  {
    SegmentOutput* const self = this;
    return close() ? commit({&self, 1}) : failure();
  }

 private:
  bool open()
  {
    if (!_has_dir || _path.empty())
    {
      return false;
    }
    WriterConfig config = _config;
    config.metadata.reset();  // metadata.json waits for commit()
    if (!config.output_filename.empty())
    {
      _file.emplace(_path);
      if (_file->path().empty())
      {
        return false;
      }
      const auto dir = _file->path().parent_path();
      config.output_dir = dir.empty() ? "." : dir;
      config.output_filename = _file->path().filename().string();
      config.replace_existing = true;  // the temporary file is there
      // The caller asked for one file at one path; a rotation would silently
      // put part of the result somewhere else.
      config.max_segment_bytes = std::numeric_limits<uint64_t>::max();
    }
    _writer.emplace(std::move(config));
    return true;
  }

  // The metadata.json that goes with the outputs, and its path.
  static std::optional<std::pair<std::filesystem::path, RecordingMetadata>> describe(
      std::span<SegmentOutput* const> outputs, std::string& error)
  {
    detail::WrittenEvents written;
    std::vector<std::filesystem::path> paths;
    for (const SegmentOutput* output : outputs)
    {
      written.add(output->_written);
      if (output->_file)
      {
        if (!output->_file->isStaged())
        {
          return std::nullopt;  // a device has no directory of segments
        }
        paths.push_back(output->_path);
      }
    }
    if (written.symbols().empty())
    {
      return std::nullopt;
    }
    const SegmentOutput& first = *outputs.front();
    if (first._config.metadata)
    {
      RecordingMetadata metadata = *first._config.metadata;
      metadata.has_book_tops = metadata.has_book_tops || written.has(EventType::BookTop);
      detail::completeMetadata(metadata, first._stats);
      return std::pair(RecordingMetadata::metadataPath(first._config.output_dir),
                       std::move(metadata));
    }
    detail::OutputMetadata::Conflict conflict;
    auto metadata = first._metadata.describe(written, paths, conflict);
    if (!metadata)
    {
      const auto holder = std::ranges::find_if(
          outputs, [&](const SegmentOutput* output)
          { return output->_written.symbols().contains(conflict.symbol); });
      if (!conflict.why.empty() && holder != outputs.end())
      {
        error = cannotWriteOutput((*holder)->_path) + ": " + conflict.why;
      }
      return std::nullopt;
    }
    return std::pair(first._metadata.path(), *std::move(metadata));
  }

  std::filesystem::path _path;
  WriterConfig _config;
  const detail::OutputMetadata& _metadata;
  detail::WrittenEvents _written;
  WriterStats _stats;
  bool _has_dir{false};
  bool _failed{false};
  std::string _conflict;
  std::optional<detail::StagedFile> _file;
  std::optional<BinaryLogWriter> _writer;  // after _file: closed before the file is removed
};

enum class Pick
{
  Take,
  Skip,
  Stop,
};

// Copies the events of `input` that `pick` takes to the segment `config`
// names, up to the one it stops at, and returns how many. On a failure
// `error` says why, the count is 0 and the output is as it was.
template <typename PickEvent>
uint64_t copySegment(std::optional<BinaryLogIterator>& input,
                     const std::filesystem::path& input_path, const WriterConfig& config,
                     PickEvent&& pick, std::string& error)
{
  const detail::OutputMetadata metadata({&input_path, 1}, config.output_dir);
  SegmentOutput output(config, metadata);
  uint64_t count = 0;

  ReplayEvent event;
  while (input->next(event))
  {
    const Pick verdict = pick(event);
    if (verdict == Pick::Stop)
    {
      break;
    }
    if (verdict == Pick::Skip)
    {
      continue;
    }
    if (!output.write(event))
    {
      error = output.failure();
      return 0;
    }
    ++count;
  }

  error = notReadWhole(*input, input_path, true);
  if (!error.empty())
  {
    return 0;
  }
  input.reset();  // Windows does not rename over an open file
  error = output.commit();
  return error.empty() ? count : 0;
}

// Whether an export with this config takes the event.
bool selects(const ExportConfig& config, const ReplayEvent& event)
{
  if (config.from_ts && event.timestamp_ns < *config.from_ts)
  {
    return false;
  }
  if (config.to_ts && event.timestamp_ns > *config.to_ts)
  {
    return false;
  }
  if (!config.symbols.empty() && !config.symbols.contains(event.symbolId()))
  {
    return false;
  }
  if (config.trades_only && event.type != EventType::Trade)
  {
    return false;
  }
  return !(config.books_only && event.type == EventType::Trade);
}

// The bindings pass on any number.
bool refusesFormat(const ExportConfig& config, ExportResult& result)
{
  if (config.format >= ExportFormat::CSV && config.format <= ExportFormat::Binary)
  {
    return false;
  }
  result.errors.push_back("Unknown export format: " +
                          std::to_string(static_cast<int>(config.format)));
  return true;
}

// The file of a text export, staged like a segment.
class TextOutput
{
 public:
  explicit TextOutput(const std::filesystem::path& path) : _file(path)
  {
    if (!_file.path().empty())
    {
      _out.reset(std::fopen(_file.path().string().c_str(), "w"));
    }
  }

  bool isOpen() const { return _out != nullptr; }
  bool replaces() const { return _file.replaces(); }
  uint64_t bytesWritten() const { return _bytes; }

  bool put(std::string_view text)
  {
    _bytes += text.size();
    _ok = std::fwrite(text.data(), 1, text.size(), _out.get()) == text.size() && _ok;
    return _ok;
  }

  bool close()
  {
    _ok = std::fclose(_out.release()) == 0 && _ok;
    if (_file.isStaged())
    {
      // Text mode writes two bytes for a line end on Windows.
      std::error_code ec;
      const auto size = std::filesystem::file_size(_file.path(), ec);
      _bytes = ec ? _bytes : size;
    }
    return _ok;
  }

  bool commit()
  {
    detail::StagedFile* const file = &_file;
    return detail::placeAll({&file, 1}) == nullptr;
  }

 private:
  detail::StagedFile _file;
  detail::FilePtr _out;  // after _file: closed before the file is removed
  uint64_t _bytes{0};
  bool _ok{true};
};

}  // namespace

static uint64_t estimateTotalEvents(const std::vector<std::filesystem::path>& paths)
{
  uint64_t total = 0;
  for (const auto& path : paths)
  {
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f)
    {
      continue;
    }

    SegmentHeader header;
    if (std::fread(&header, sizeof(header), 1, f) == 1 && header.isValid())
    {
      total += header.event_count;
    }
    std::fclose(f);
  }
  return total;
}

// No more than the files have room for, whatever their headers say.
static uint64_t roomForEvents(const std::vector<std::filesystem::path>& paths)
{
  constexpr uint64_t kSmallestFrame = sizeof(FrameHeader) + sizeof(PoolStateRecordHeader);
  constexpr uint64_t kCompressedTo = 16;
  uint64_t bytes = 0;
  for (const auto& path : paths)
  {
    bytes += fileSize(path);
  }
  return std::min(estimateTotalEvents(paths), bytes * kCompressedTo / kSmallestFrame);
}

MergeResult SegmentOps::merge(const std::vector<std::filesystem::path>& input_paths,
                              const MergeConfig& config)
{
  ProgressCallback no_progress = nullptr;
  return merge(input_paths, config, no_progress);
}

MergeResult SegmentOps::mergeDirectory(const std::filesystem::path& input_dir,
                                       const MergeConfig& config)
{
  auto paths = collectSegmentPaths(input_dir);
  return merge(paths, config);
}

MergeResult SegmentOps::merge(const std::vector<std::filesystem::path>& input_paths,
                              const MergeConfig& config, ProgressCallback progress)
{
  MergeConfig named = config;
  if (named.output_name.empty())
  {
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    named.output_name = std::to_string(now_ns) + "_merged";
  }
  // A reader of the directory finds a segment by its extension. What is there
  // and is no regular file, such as a pipe, is named as it is.
  std::error_code ec;
  const auto there = std::filesystem::status(named.output_dir / named.output_name, ec);
  const bool special = std::filesystem::exists(there) && !std::filesystem::is_regular_file(there);
  if (!special &&
      !isSegmentExtension(std::filesystem::path(named.output_name).extension().string()))
  {
    named.output_name += kSegmentExtension;
  }
  return mergeSelected(input_paths, named, nullptr, progress);
}

MergeResult SegmentOps::mergeSelected(const std::vector<std::filesystem::path>& input_paths,
                                      const MergeConfig& config, const ExportConfig* selection,
                                      const ProgressCallback& progress)
{
  MergeResult result;

  if (input_paths.empty())
  {
    result.errors.push_back("No input files specified");
    return result;
  }

  const detail::OutputMetadata metadata(
      input_paths, (config.output_dir / config.output_name).parent_path());
  SegmentOutput output(WriterConfig{.output_dir = config.output_dir,
                                    .output_filename = config.output_name,
                                    .create_index = config.create_index,
                                    .index_interval = config.index_interval,
                                    .compression = config.compression},
                       metadata);

  uint64_t total_events = estimateTotalEvents(input_paths);
  uint64_t events_processed = 0;
  bool written = true;

  // If sorting by timestamp, we need to collect all events first
  const bool sorting = config.sort_by_timestamp && input_paths.size() > 1;
  std::vector<ReplayEvent> all_events;
  if (sorting && selection == nullptr)
  {
    all_events.reserve(roomForEvents(input_paths));
  }

  for (const auto& path : input_paths)
  {
    BinaryLogIterator iter(path);
    if (!iter.isValid())
    {
      result.errors.push_back("Cannot open: " + path.string());
      continue;
    }

    ReplayEvent event;
    while (written && iter.next(event))
    {
      if (selection != nullptr && !selects(*selection, event))
      {
        continue;
      }
      if (sorting)
      {
        all_events.push_back(event);
      }
      else
      {
        written = output.write(event);
        ++result.events_written;
      }
      ++events_processed;

      if (progress && events_processed % 10000 == 0)
      {
        progress(events_processed, total_events);
      }
    }
    if (!written)
    {
      break;
    }

    if (auto why = notReadWhole(iter, path, true); !why.empty())
    {
      result.errors.push_back(std::move(why));
    }
    else
    {
      ++result.segments_merged;
    }
  }

  if (sorting)
  {
    // Sort by timestamp, stably: the events were collected one input file at a
    // time in read order, so stability is what makes a tie resolve as
    // (timestamp, input file, recorded order) -- the merged segment is a file a
    // later replay reads, and an unstable sort would bake a different order
    // into it on every run. Unlike MergedTapeReader::readBooks this stream is
    // mixed-type, and only book records carry seq, so there is no total order
    // to sort a tie on beyond the one it was recorded in.
    std::stable_sort(all_events.begin(), all_events.end(),
                     [](const ReplayEvent& a, const ReplayEvent& b)
                     {
                       return a.timestamp_ns < b.timestamp_ns;
                     });

    // Write sorted events
    for (const auto& event : all_events)
    {
      written = output.write(event);
      if (!written)
      {
        break;
      }
      ++result.events_written;
    }
  }

  written = output.close() && written;
  // Events of some of the inputs are better than no file, not than the one
  // that is there.
  const bool withheld = written && !result.errors.empty() && output.replaces();
  if (withheld)
  {
    result.errors.push_back(outputLeftAsItWas(output.path()));
  }
  else if (auto error = written ? output.commit() : output.failure(); !error.empty())
  {
    result.errors.push_back(std::move(error));
    result.segments_merged = 0;
  }
  else if (result.events_written > 0)
  {
    result.output_path = output.path();
    result.bytes_written = fileSize(output.path());
    result.success = result.errors.empty();
    return result;
  }
  result.events_written = 0;
  return result;
}

SplitResult SegmentOps::split(const std::filesystem::path& input_path, const SplitConfig& config)
{
  ProgressCallback no_progress = nullptr;
  return split(input_path, config, no_progress);
}

// One input of a split, read into parts that are not in place yet. With an
// error it has no parts, and when that error is about writing them no other
// input's are placed either.
struct SegmentOps::SplitRun
{
  std::filesystem::path input;
  std::vector<std::unique_ptr<SegmentOutput>> parts;
  uint64_t events{0};
  std::string error;
  bool unwritable{false};
};

SplitResult SegmentOps::splitDirectory(const std::filesystem::path& input_dir,
                                       const SplitConfig& config)
{
  return splitAll(collectSegmentPaths(input_dir), config, nullptr);
}

SplitResult SegmentOps::split(const std::filesystem::path& input_path, const SplitConfig& config,
                              ProgressCallback progress)
{
  return splitAll({input_path}, config, progress);
}

SplitResult SegmentOps::splitAll(const std::vector<std::filesystem::path>& input_paths,
                                 const SplitConfig& given_config, const ProgressCallback& progress)
{
  // The bindings give 0 for a limit that was not set.
  SplitConfig config = given_config;
  const SplitConfig defaults;
  if (config.time_interval_ns == 0)
  {
    config.time_interval_ns = defaults.time_interval_ns;
  }
  if (config.events_per_file == 0)
  {
    config.events_per_file = defaults.events_per_file;
  }
  if (config.bytes_per_file == 0)
  {
    config.bytes_per_file = defaults.bytes_per_file;
  }
  SplitResult refused;
  if (config.mode < SplitMode::ByTime || config.mode > SplitMode::BySymbol)
  {
    refused.errors.push_back("Unknown split mode: " +
                             std::to_string(static_cast<int>(config.mode)));
    return refused;
  }
  if (config.mode == SplitMode::ByTime && config.time_interval_ns < 0)
  {
    refused.errors.push_back("Split interval is negative: " +
                             std::to_string(config.time_interval_ns) + " ns");
    return refused;
  }
  if (input_paths.empty())
  {
    refused.errors.push_back(kNoSegmentsInDirectory);
    return refused;
  }

  // All inputs are read before any part is in place: a part may carry the name
  // of an input that comes later.
  const detail::OutputMetadata metadata(input_paths, config.output_dir);
  std::map<std::string, uint32_t> given;
  std::vector<SplitRun> runs;
  for (const auto& path : input_paths)
  {
    runs.push_back(readParts(path, config, metadata, progress, given));
    if (runs.back().unwritable)
    {
      break;
    }
  }
  return placeParts(runs);
}

// `given`: how often the call has given out each file name so far.
SegmentOps::SplitRun SegmentOps::readParts(const std::filesystem::path& input_path,
                                           const SplitConfig& config,
                                           const detail::OutputMetadata& metadata,
                                           const ProgressCallback& progress,
                                           std::map<std::string, uint32_t>& given)
{
  SplitRun run;
  run.input = input_path;
  const auto failed = [&run](std::string error)
  {
    run.parts.clear();
    run.events = 0;
    run.error = std::move(error);
    return std::move(run);
  };
  const auto cannotWrite = [&](const SegmentOutput& part)
  {
    run.unwritable = true;
    return failed(part.failure());
  };

  BinaryLogIterator iter(input_path);
  if (!iter.isValid())
  {
    return failed(cannotOpenInput(input_path));
  }

  std::error_code ec;
  std::filesystem::create_directories(config.output_dir, ec);

  const uint64_t total_events = iter.header().event_count;
  std::map<std::string, uint32_t> names;  // given out by this run

  const auto startPart = [&](uint32_t index, int64_t boundary_value)
  {
    auto path = generateSplitPath(config.output_dir, index, config.mode, boundary_value);
    const std::string name = path.filename().string();
    const auto before = given.find(name);
    const uint32_t nth = ++names[name] + (before == given.end() ? 0 : before->second);
    if (nth > 1)
    {
      path.replace_filename(path.stem().string() + "_" + std::to_string(nth) +
                            path.extension().string());
    }
    run.parts.push_back(std::make_unique<SegmentOutput>(
        WriterConfig{.output_dir = path.parent_path(),
                     .output_filename = path.filename().string(),
                     .create_index = config.create_index,
                     .index_interval = config.index_interval,
                     .compression = config.compression},
        metadata));
    return run.parts.back().get();
  };

  std::map<uint32_t, SegmentOutput*> by_symbol;
  SegmentOutput* part = nullptr;
  uint32_t segment_index = 0;
  int64_t current_boundary = 0;
  uint64_t current_events = 0;
  uint64_t current_bytes = 0;

  ReplayEvent event;
  while (iter.next(event))
  {
    if (config.mode == SplitMode::BySymbol)
    {
      SegmentOutput*& of_symbol = by_symbol[event.symbolId()];
      if (of_symbol == nullptr)
      {
        of_symbol = startPart(0, event.symbolId());
      }
      part = of_symbol;
    }
    else
    {
      bool need_new_segment = part == nullptr;
      int64_t boundary_value = segment_index;
      if (config.mode == SplitMode::ByTime)
      {
        boundary_value = (event.timestamp_ns / config.time_interval_ns) * config.time_interval_ns;
        need_new_segment = need_new_segment || boundary_value != current_boundary;
      }
      else if (config.mode == SplitMode::ByEventCount)
      {
        need_new_segment = need_new_segment || current_events >= config.events_per_file;
      }
      else
      {
        need_new_segment = need_new_segment || current_bytes >= config.bytes_per_file;
      }

      if (need_new_segment)
      {
        if (part != nullptr && !part->close())
        {
          return cannotWrite(*part);
        }
        part = startPart(segment_index++, boundary_value);
        current_boundary = boundary_value;
        current_events = 0;
        current_bytes = 0;
      }
    }

    if (!part->write(event))
    {
      return cannotWrite(*part);
    }
    current_bytes += sizeof(FrameHeader) + replayEventPayloadBytes(event);
    ++current_events;
    ++run.events;

    if (progress && run.events % 10000 == 0)
    {
      progress(run.events, total_events);
    }
  }

  if (auto why = notReadWhole(iter, input_path, true); !why.empty())
  {
    return failed(std::move(why));
  }
  for (const auto& finished : run.parts)
  {
    if (!finished->close())
    {
      return cannotWrite(*finished);
    }
  }

  for (const auto& [name, count] : names)
  {
    given[name] += count;
  }
  return run;
}

SplitResult SegmentOps::placeParts(const std::vector<SplitRun>& runs)
{
  SplitResult result;
  std::vector<SegmentOutput*> parts;
  uint64_t events = 0;
  for (const SplitRun& run : runs)
  {
    if (!run.error.empty())
    {
      result.errors.push_back(run.error);
    }
    if (run.unwritable)
    {
      return result;
    }
    for (const auto& part : run.parts)
    {
      parts.push_back(part.get());
    }
    events += run.events;
  }

  const size_t unread = result.errors.size();

  // Splitting a directory into itself, the parts of one segment can carry the
  // name of another. That one may go only when its own parts are here.
  for (const SplitRun& run : runs)
  {
    for (const SegmentOutput* part : parts)
    {
      std::error_code ec;
      if (!run.error.empty() && std::filesystem::equivalent(run.input, part->path(), ec))
      {
        result.errors.push_back(cannotWriteOutput(part->path()) + ": it is an input not split");
        return result;
      }
    }
  }
  // The parts get their names from this operation and not from the caller, so
  // a file that is there may be of another recording.
  for (const SegmentOutput* part : parts)
  {
    const bool ours = !part->replacesAnother() ||
                      std::any_of(runs.begin(), runs.end(),
                                  [part](const SplitRun& run)
                                  {
                                    std::error_code ec;
                                    return std::filesystem::equivalent(run.input, part->path(), ec);
                                  });
    if (!ours)
    {
      result.errors.push_back(cannotWriteOutput(part->path()) +
                              ": there is another file of this name");
    }
  }
  if (result.errors.size() > unread)
  {
    return result;
  }
  if (auto error = SegmentOutput::commit(parts); !error.empty())
  {
    result.errors.push_back(std::move(error));
    return result;
  }

  for (const SegmentOutput* part : parts)
  {
    result.output_paths.push_back(part->path());
  }
  result.segments_created = static_cast<uint32_t>(parts.size());
  result.events_written = events;
  result.success = result.errors.empty();
  return result;
}

std::filesystem::path SegmentOps::generateSplitPath(const std::filesystem::path& output_dir,
                                                    uint32_t index, SplitMode mode,
                                                    int64_t boundary_value)
{
  std::ostringstream oss;

  switch (mode)
  {
    case SplitMode::ByTime:
    {
      // Format as timestamp
      const std::tm utc = detail::utcTime(time_utils::fromNanos(boundary_value));
      oss << std::put_time(&utc, "%Y%m%d_%H%M%S");
      break;
    }
    case SplitMode::ByEventCount:
    case SplitMode::BySize:
      oss << "segment_" << std::setw(6) << std::setfill('0') << index;
      break;

    case SplitMode::BySymbol:
      oss << "symbol_" << boundary_value;
      break;
  }

  oss << ".lrvx";
  return output_dir / oss.str();
}

ExportResult SegmentOps::exportData(const std::filesystem::path& input_path,
                                    const ExportConfig& config)
{
  ProgressCallback no_progress = nullptr;
  return exportData(input_path, config, no_progress);
}

ExportResult SegmentOps::exportDirectory(const std::filesystem::path& input_dir,
                                         const ExportConfig& config)
{
  ExportResult result;
  result.output_path = config.output_path;
  if (refusesFormat(config, result))
  {
    return result;
  }

  auto paths = collectSegmentPaths(input_dir);
  if (paths.empty())
  {
    result.errors.push_back(kNoSegmentsInDirectory);
    return result;
  }

  // For binary export, merge then export
  if (config.format == ExportFormat::Binary)
  {
    MergeConfig merge_config{.output_dir = config.output_path.parent_path(),
                             .output_name = config.output_path.filename().string(),
                             .create_index = config.create_index,
                             .index_interval = config.index_interval,
                             .compression = config.compression};
    auto merge_result = mergeSelected(paths, merge_config, &config, nullptr);
    result.success = merge_result.errors.empty();
    result.events_exported = merge_result.events_written;
    result.bytes_written = merge_result.bytes_written;
    result.errors = std::move(merge_result.errors);
    return result;
  }

  // For text formats, stream through all files
  return exportText(paths, config, true, nullptr);
}

ExportResult SegmentOps::exportData(const std::filesystem::path& input_path,
                                    const ExportConfig& config, ProgressCallback progress)
{
  ExportResult result;
  result.output_path = config.output_path;
  if (refusesFormat(config, result))
  {
    return result;
  }

  // For binary export, just copy/filter
  if (config.format == ExportFormat::Binary)
  {
    WriterConfig wconfig{.output_dir = config.output_path.parent_path(),
                         .output_filename = config.output_path.filename().string(),
                         .create_index = config.create_index,
                         .index_interval = config.index_interval,
                         .compression = config.compression};

    std::string error;
    result.events_exported = filter(
        input_path, config.output_path,
        [&config](const ReplayEvent& event)
        { return selects(config, event); },
        wconfig, &error);
    if (!error.empty())
    {
      result.errors.push_back(std::move(error));
    }
    else if (result.events_exported > 0)
    {
      result.bytes_written = fileSize(config.output_path);
    }
    result.success = result.errors.empty();
    return result;
  }

  return exportText({input_path}, config, false, progress);
}

// `several`: the export of a directory, which lists an input it cannot read
// and goes on. The export of one segment fails with it.
ExportResult SegmentOps::exportText(const std::vector<std::filesystem::path>& input_paths,
                                    const ExportConfig& config, bool several,
                                    const ProgressCallback& progress)
{
  ExportResult result;
  result.output_path = config.output_path;

  for (const auto& path : input_paths)
  {
    std::error_code ec;
    if (std::filesystem::equivalent(path, config.output_path, ec))
    {
      result.errors.push_back(cannotWriteOutput(config.output_path) + ": it is the input file " +
                              path.string());
      return result;
    }
  }

  std::optional<TextOutput> out;
  bool written = true;
  bool first_json = true;
  std::string line;

  for (const auto& path : input_paths)
  {
    BinaryLogIterator iter(path);
    if (!iter.isValid())
    {
      result.errors.push_back(several ? "Cannot open: " + path.string() : cannotOpenInput(path));
      continue;
    }

    if (!out)
    {
      out.emplace(config.output_path);
      if (!out->isOpen())
      {
        result.errors.push_back("Cannot open output file: " + config.output_path.string());
        return result;
      }
      if (config.format == ExportFormat::CSV && config.include_header)
      {
        line = "type,timestamp_ns,symbol_id,price,qty,side,trade_id,bid_count,ask_count\n";
        std::replace(line.begin(), line.end(), ',', config.delimiter);
        written = out->put(line);
      }
      if (config.format == ExportFormat::JSON)
      {
        written = out->put("[\n");
      }
    }

    const uint64_t total_events = iter.header().event_count;
    ReplayEvent event;
    while (written && iter.next(event))
    {
      if (!selects(config, event))
      {
        continue;
      }

      switch (config.format)
      {
        case ExportFormat::CSV:
          line = formatCSVEvent(event, config.delimiter) + "\n";
          break;

        case ExportFormat::JSON:
          line = first_json ? "" : ",\n";
          line += formatJSONEvent(event, config.pretty_print, config.indent);
          first_json = false;
          break;

        case ExportFormat::JSONLines:
          line = formatJSONEvent(event, false, 0) + "\n";
          break;

        default:
          line.clear();
          break;
      }
      written = out->put(line);
      ++result.events_exported;

      if (progress && result.events_exported % 10000 == 0)
      {
        progress(result.events_exported, total_events);
      }
    }
    if (!written)
    {
      break;
    }
    if (auto why = notReadWhole(iter, path, false); !why.empty())
    {
      result.errors.push_back(std::move(why));
    }
  }

  if (!out)
  {
    std::error_code ec;
    if (several && std::filesystem::is_regular_file(config.output_path, ec))
    {
      result.errors.push_back(outputLeftAsItWas(config.output_path));
    }
    return result;
  }
  if (config.format == ExportFormat::JSON)
  {
    written = written && out->put("\n]\n");
  }
  written = out->close() && written;

  // As in merge(): a part of the inputs does not replace a file.
  const bool withheld = written && !result.errors.empty() && (!several || out->replaces());
  if (withheld)
  {
    if (several)
    {
      result.errors.push_back(outputLeftAsItWas(config.output_path));
    }
  }
  else if (!written || !out->commit())
  {
    result.errors.push_back(cannotWriteOutput(config.output_path));
  }
  else
  {
    result.bytes_written = out->bytesWritten();
    result.success = result.errors.empty();
    return result;
  }
  result.events_exported = 0;
  return result;
}

std::string SegmentOps::formatCSVEvent(const ReplayEvent& event, char delimiter)
{
  std::ostringstream oss;

  if (event.type == EventType::Trade)
  {
    oss << "trade" << delimiter << event.trade.exchange_ts_ns << delimiter
        << event.trade.symbol_id << delimiter << event.trade.price_raw << delimiter
        << event.trade.qty_raw << delimiter << static_cast<int>(event.trade.side) << delimiter
        << event.trade.trade_id << delimiter << 0 << delimiter << 0;
  }
  else if (event.type == EventType::OptionQuote)
  {
    const auto& q = event.option_quote;
    oss << "option_quote" << delimiter << q.exchange_ts_ns << delimiter << q.symbol_id << delimiter
        << q.mark_price_raw << delimiter << 0 << delimiter << 0 << delimiter << 0 << delimiter
        << 0 << delimiter << 0;
  }
  else if (event.type == EventType::PoolState)
  {
    const auto& h = event.pool_state_header;
    oss << "pool_state" << delimiter << h.exchange_ts_ns << delimiter << h.symbol_id << delimiter
        << 0 << delimiter << 0 << delimiter << static_cast<int>(h.sub_type) << delimiter
        << h.payload_len << delimiter << 0 << delimiter << 0;
  }
  else
  {
    const char* type_str =
        (event.type == EventType::BookSnapshot) ? "book_snapshot"
        : (event.type == EventType::BookTop)    ? "book_top"
                                                : "book_delta";
    oss << type_str << delimiter << event.book_header.exchange_ts_ns << delimiter
        << event.book_header.symbol_id << delimiter << 0 << delimiter << 0 << delimiter << 0
        << delimiter << 0 << delimiter << event.book_header.bid_count << delimiter
        << event.book_header.ask_count;
  }

  return oss.str();
}

std::string SegmentOps::formatJSONEvent(const ReplayEvent& event, bool pretty, int indent)
{
  std::ostringstream oss;
  std::string ind = pretty ? std::string(indent, ' ') : "";
  std::string nl = pretty ? "\n" : "";
  std::string sp = pretty ? " " : "";

  if (event.type == EventType::Trade)
  {
    oss << "{" << nl << ind << "\"type\":" << sp << "\"trade\"," << nl << ind << "\"timestamp_ns\":"
        << sp << event.trade.exchange_ts_ns << "," << nl << ind << "\"symbol_id\":" << sp
        << event.trade.symbol_id << "," << nl << ind << "\"price_raw\":" << sp
        << event.trade.price_raw << "," << nl << ind << "\"qty_raw\":" << sp << event.trade.qty_raw
        << "," << nl << ind << "\"side\":" << sp << static_cast<int>(event.trade.side) << "," << nl
        << ind << "\"trade_id\":" << sp << event.trade.trade_id << nl << "}";
  }
  else if (event.type == EventType::OptionQuote)
  {
    const auto& q = event.option_quote;
    oss << "{" << nl << ind << "\"type\":" << sp << "\"option_quote\"," << nl << ind
        << "\"timestamp_ns\":" << sp << q.exchange_ts_ns << "," << nl << ind
        << "\"symbol_id\":" << sp << q.symbol_id << "," << nl << ind << "\"mark_price_raw\":" << sp
        << q.mark_price_raw << "," << nl << ind << "\"iv_raw\":" << sp << q.iv_raw << nl << "}";
  }
  else if (event.type == EventType::PoolState)
  {
    const auto& h = event.pool_state_header;
    oss << "{" << nl << ind << "\"type\":" << sp << "\"pool_state\"," << nl << ind
        << "\"timestamp_ns\":" << sp << h.exchange_ts_ns << "," << nl << ind
        << "\"symbol_id\":" << sp << h.symbol_id << "," << nl << ind << "\"sub_type\":" << sp
        << static_cast<int>(h.sub_type) << "," << nl << ind << "\"payload_len\":" << sp
        << h.payload_len << nl << "}";
  }
  else
  {
    const char* type_str =
        (event.type == EventType::BookSnapshot) ? "book_snapshot"
        : (event.type == EventType::BookTop)    ? "book_top"
                                                : "book_delta";
    oss << "{" << nl << ind << "\"type\":" << sp << "\"" << type_str << "\"," << nl << ind
        << "\"timestamp_ns\":" << sp << event.book_header.exchange_ts_ns << "," << nl << ind
        << "\"symbol_id\":" << sp << event.book_header.symbol_id << "," << nl << ind
        << "\"bid_count\":" << sp << event.book_header.bid_count << "," << nl << ind
        << "\"ask_count\":" << sp << event.book_header.ask_count << nl << "}";
  }

  return oss.str();
}

bool SegmentOps::recompress(const std::filesystem::path& input_path,
                            const std::filesystem::path& output_path,
                            CompressionType new_compression, std::string* error)
{
  WriterConfig config{.output_dir = output_path.parent_path(),
                      .output_filename = output_path.filename().string(),
                      .create_index = true,
                      .compression = new_compression};

  std::string failure;
  filter(
      input_path, output_path, [](const ReplayEvent&)
      { return true; },
      config, &failure);
  const bool ok = failure.empty();
  if (error != nullptr)
  {
    *error = std::move(failure);
  }
  return ok;
}

uint64_t SegmentOps::filter(const std::filesystem::path& input_path,
                            const std::filesystem::path& /*output_path*/,
                            const std::function<bool(const ReplayEvent&)>& predicate,
                            const WriterConfig& output_config, std::string* error)
{
  std::string unread;
  std::string& failure = error != nullptr ? *error : unread;
  failure.clear();

  std::optional<BinaryLogIterator> iter(std::in_place, input_path);
  if (!iter->isValid())
  {
    failure = cannotOpenInput(input_path);
    return 0;
  }
  return copySegment(
      iter, input_path, output_config,
      [&predicate](const ReplayEvent& event)
      { return predicate(event) ? Pick::Take : Pick::Skip; },
      failure);
}

uint64_t SegmentOps::extractSymbols(const std::filesystem::path& input_path,
                                    const std::filesystem::path& output_path,
                                    const std::set<uint32_t>& symbols, const WriterConfig& config,
                                    std::string* error)
{
  auto predicate = [&symbols](const ReplayEvent& event)
  {
    uint32_t sym =
        event.symbolId();
    return symbols.find(sym) != symbols.end();
  };

  return filter(input_path, output_path, predicate, config, error);
}

uint64_t SegmentOps::extractTimeRange(const std::filesystem::path& input_path,
                                      const std::filesystem::path& output_path, int64_t from_ns,
                                      int64_t to_ns, const WriterConfig& config,
                                      RangeExtractStats* stats, std::string* error)
{
  std::string unread;
  std::string& failure = error != nullptr ? *error : unread;
  failure.clear();
  RangeExtractStats local;
  RangeExtractStats& out = stats ? *stats : local;
  out = RangeExtractStats{};

  // What the input actually spans. Segment filenames are stamped by whatever
  // wrote them and routinely disagree with the contents, so a caller asking
  // for a window this file cannot cover deserves to hear about it instead of
  // getting a quietly short result. The header's first/last_event_ns are the
  // first and last events written, which on a compressed or unsorted segment
  // need not be the earliest and latest: a Sorted segment's real extremes are
  // read off its header or index here, an unsorted one's are taken from the
  // walk below, which visits every event of such a segment anyway.
  bool span_exact = false;
  {
    BinaryLogIterator probe(input_path);
    if (probe.isValid())
    {
      const SegmentHeader& h = probe.header();
      SegmentInfo info;
      info.path = input_path;
      info.first_event_ns = h.first_event_ns;
      info.last_event_ns = h.last_event_ns;
      info.event_count = h.event_count;
      info.sorted = h.isSorted();
      info.compressed = h.isCompressed();
      const auto span = detail::segmentSpan(info);
      out.input_first_ns = span.first_ns;
      out.input_last_ns = span.last_ns;
      span_exact = span.exact;
    }
  }

  std::optional<BinaryLogIterator> iter(std::in_place, input_path);
  if (!iter->isValid())
  {
    failure = cannotOpenInput(input_path);
    return 0;
  }

  // Skip straight to the first block that can hold `from_ns` when the segment
  // carries an index. The old linear walk read the whole file to find the
  // window, whatever the index said.
  if (iter->hasIndex() && iter->seekToTimestamp(from_ns))
  {
    out.used_index = true;
  }

  // Without the Sorted flag nothing below ends the walk early, so it sees
  // every event and gives the segment's real extremes.
  const bool sorted = iter->header().isSorted();
  int64_t walk_first = 0;
  int64_t walk_last = 0;
  const auto pick = [&](const ReplayEvent& event)
  {
    if (!span_exact && event.timestamp_ns > 0)
    {
      walk_first = walk_first == 0 ? event.timestamp_ns : std::min(walk_first, event.timestamp_ns);
      walk_last = std::max(walk_last, event.timestamp_ns);
    }
    if (event.timestamp_ns < from_ns)
    {
      return Pick::Skip;
    }
    if (event.timestamp_ns > to_ns)
    {
      // An unsorted segment can still hold earlier events further on.
      return sorted ? Pick::Stop : Pick::Skip;
    }
    return Pick::Take;
  };
  const uint64_t count = copySegment(iter, input_path, config, pick, failure);
  out.events_written = count;

  if (!span_exact && !sorted && walk_last > 0)
  {
    out.input_first_ns = walk_first;
    out.input_last_ns = walk_last;
  }
  if (out.input_first_ns > 0 && from_ns < out.input_first_ns)
  {
    out.requested_from_before_data = true;
  }
  if (out.input_last_ns > 0 && to_ns > out.input_last_ns)
  {
    out.requested_to_after_data = true;
  }
  if (failure.empty() && (out.requested_from_before_data || out.requested_to_after_data))
  {
    LRVX_LOG_WARN("extractTimeRange: requested ["
                  << from_ns << ", " << to_ns << "] reaches outside " << input_path.string()
                  << ", which holds [" << out.input_first_ns << ", " << out.input_last_ns
                  << "]. The result covers the overlap only.");
  }
  return count;
}

}  // namespace lrvx::replay

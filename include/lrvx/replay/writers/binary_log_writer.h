/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/log/abstract_logger.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/recording_metadata.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::replay
{

namespace detail
{
class DirectoryMetadata;
}

using RotationCallback = std::filesystem::path (*)(void* user_data,
                                                   const std::filesystem::path& output_dir,
                                                   uint32_t segment_number);

inline constexpr uint64_t kDefaultMaxSegmentBytes = 256ull << 20;

// The largest segment size, in MiB, whose byte count fits in 64 bits.
inline constexpr uint64_t kMaxSegmentMb = ~0ull >> 20;

// A segment size given in MiB, as bytes. Throws std::invalid_argument above
// kMaxSegmentMb: the product would wrap to a small number, some unrelated
// segment size.
inline uint64_t segmentBytesFromMb(uint64_t mb)
{
  if (mb > kMaxSegmentMb)
  {
    throw std::invalid_argument("max_segment_mb " + std::to_string(mb) +
                                " is too large: the size in bytes does not fit in 64 bits "
                                "(the largest accepted is " +
                                std::to_string(kMaxSegmentMb) + ")");
  }
  return mb << 20;
}

struct WriterConfig
{
  std::filesystem::path output_dir;
  std::string output_filename;  // If set, use this filename for first segment
  // Whether output_filename, and the names a rotation makes from it, may take
  // the place of files that are there. Otherwise a file with that name is
  // refused: it is an earlier recording.
  bool replace_existing{false};
  // 0 is read as kDefaultMaxSegmentBytes: a bound of zero bytes would give
  // every event a segment of its own.
  uint64_t max_segment_bytes{kDefaultMaxSegmentBytes};
  uint64_t buffer_size{64ull << 10};
  uint8_t exchange_id{0};
  bool sync_on_rotate{true};
  bool create_index{true};
  uint16_t index_interval{kDefaultIndexInterval};
  CompressionType compression{CompressionType::None};
  uint64_t stdio_buffer_size{64ull << 10};  // setvbuf size (default 64KB, 0 = system default 8KB)

  /// Optional callback for custom segment naming on rotation. A file that has
  /// the name it returns is written over.
  /// If not set, rotated segments use timestamp-based names.
  RotationCallback rotation_callback{nullptr};
  void* rotation_user_data{nullptr};

  /// Optional metadata to write alongside the log files.
  /// If set, a metadata.json file will be created in output_dir. When other
  /// segments are there, it is added to the file that describes them.
  std::optional<RecordingMetadata> metadata;
};

struct WriterStats
{
  uint64_t bytes_written{0};
  uint64_t events_written{0};
  uint64_t segments_created{0};
  uint64_t trades_written{0};
  uint64_t book_updates_written{0};
  uint64_t option_quotes_written{0};
  uint64_t blocks_written{0};
  uint64_t uncompressed_bytes{0};
  uint64_t compressed_bytes{0};
};

class BinaryLogWriter
{
 public:
  // Throws LrvxError: E_IO_002 when a file named output_filename is there and
  // may not be replaced, E_INPUT_004 when the metadata and the metadata.json
  // of the segments in output_dir cannot be one file, E_INPUT_002 when that
  // file cannot be read.
  explicit BinaryLogWriter(WriterConfig config);
  ~BinaryLogWriter();

  BinaryLogWriter(const BinaryLogWriter&) = delete;
  BinaryLogWriter& operator=(const BinaryLogWriter&) = delete;
  // The new writer goes on with the recording where the old one was. The old
  // one can then only be destroyed or assigned to.
  BinaryLogWriter(BinaryLogWriter&& other) noexcept;
  BinaryLogWriter& operator=(BinaryLogWriter&& other) noexcept;

  bool writeTrade(const TradeRecord& trade);
  bool writeOptionQuote(const OptionQuoteRecord& quote);
  // A DEX pool-state record: the fixed header (its payload_len must equal
  // payload_size) followed by payload_size bytes of the u256-native pool payload.
  bool writePoolState(const PoolStateRecordHeader& header, const void* payload, size_t payload_size);
  bool writeBook(const BookRecordHeader& header, std::span<const BookLevel> bids,
                 std::span<const BookLevel> asks);

  void flush();
  // Ends the segment and completes metadata.json. More events begin another
  // segment.
  void close();

  // True once any write, flush or close of a segment failed, or a segment
  // could not be opened: some of what the writer was given is not on disk.
  // True also when metadata.json could not be written. An event can wait in a
  // buffer after its write call returned true, so the whole answer is there
  // after close(). Never goes back to false.
  bool failed() const;

  // What went wrong first, with the path and the reason; empty while nothing
  // did.
  std::string failure() const;

  WriterStats stats() const;
  std::filesystem::path currentSegmentPath() const;

  /// Update metadata (can be called during recording to add symbols, etc.)
  /// Throws what the constructor does, and then the metadata is as it was.
  void setMetadata(const RecordingMetadata& meta);
  RecordingMetadata* metadata() { return _metadata ? &*_metadata : nullptr; }

  /// Add a symbol to metadata. Throws LrvxError E_INPUT_004, and leaves the
  /// metadata as it was, when the id is that of another symbol, in this
  /// recording or in the metadata.json of the segments in output_dir.
  void addSymbol(const SymbolInfo& symbol);

  /// Set content flags in metadata
  void setHasTrades(bool v);
  void setHasBookSnapshots(bool v);
  void setHasBookDeltas(bool v);
  void setHasBookTops(bool v);

 private:
  friend class BinaryLogRecorderHook;

  void takeFrom(BinaryLogWriter& other) noexcept;
  bool ensureOpen();
  bool openSegment();
  bool maybeRotate(size_t needed_bytes);
  // Appends to the segment file; a short write is remembered in _failed.
  bool writeBytes(const void* data, size_t size);
  void noteResult(bool ok);
  void noteFailure(const std::string& why) noexcept;
  // After an event was written: metadata.json says which kinds are there and
  // names their symbols while the recording runs, or a process that is killed
  // leaves events nobody can read.
  void noteKind(EventType type);
  void saveMetadata(bool closed) noexcept;
  detail::DirectoryMetadata& directory();
  void setFlag(bool RecordingMetadata::*flag, bool v);
  bool writeFrame(EventType type, const void* payload, size_t size);
  bool writeFrameToBlock(EventType type, const void* payload, size_t size, int64_t timestamp);
  bool flushBlock();
  struct BlockSpan
  {
    int64_t min_ts{0};
    int64_t max_ts{0};
  };
  BlockSpan sortBlockBuffer();  // first and last timestamp in the block after sorting
  // Records an uncompressed frame's timestamp against the segment's ordering
  // promise. Uncompressed frames reach the file in arrival order, so the
  // promise is decided one frame at a time; the compressed path decides it in
  // flushBlock from each block's post-sort span instead.
  void noteUncompressedEventOrder(int64_t event_ts_ns);
  void updateSegmentHeader();
  void writeIndex();
  void closeInternal();
  std::filesystem::path generateSegmentPath();

  bool isCompressed() const { return _config.compression != CompressionType::None; }

  WriterConfig _config;
  WriterStats _stats;

  std::FILE* _file{nullptr};
  std::filesystem::path _current_path;
  std::vector<std::byte> _buffer;

  SegmentHeader _segment_header{};
  uint64_t _segment_bytes{0};
  uint32_t _segment_number{0};  // current segment number (1-based after first open)
  bool _header_written{false};

  std::vector<IndexEntry> _index_entries;
  uint32_t _events_since_last_index{0};

  std::vector<std::byte> _block_buffer;
  std::vector<std::byte> _compress_buffer;
  std::vector<std::byte> _sort_buffer;
  uint16_t _block_event_count{0};
  int64_t _block_first_timestamp{0};
  // Maximum of the last block flushed in this segment; meaningful once
  // _have_last_block is set. A flag rather than a sentinel value, since every
  // int64_t, zero and negative included, is a timestamp a block can end on.
  int64_t _last_block_max_ts{0};
  bool _have_last_block{false};
  int64_t _last_event_ts{0};
  bool _have_last_event_ts{false};
  // True once this segment has seen a timestamp go backwards, whichever path
  // wrote it. Cleared per segment in ensureOpen; read in closeInternal, where
  // it decides SegmentFlags::Sorted.
  bool _segment_has_inversion{false};

  mutable std::mutex _mutex;

  std::vector<std::byte> _payload_buffer;  // reusable scratch for writeBook/writeTrade

  bool _failed{false};
  std::string _failure;
  // What the call in progress has to log once it has let go of _mutex.
  std::vector<std::pair<LogLevel, std::string>> _unlogged;
  // Where that goes when an owner logs it, one that calls under its own mutex.
  std::vector<std::pair<LogLevel, std::string>>* _owner_unlogged{nullptr};

  std::optional<RecordingMetadata> _metadata;
  bool _metadata_pending{true};                   // the next event has to write metadata.json
  std::optional<RecordingMetadata> _closed_with;  // what close() wrote, until more is recorded
  uint32_t _kinds{0};                             // of the events written, as bits
  std::set<std::filesystem::path> _own_segments;  // names in output_dir
  std::unique_ptr<detail::DirectoryMetadata> _directory;
};

}  // namespace lrvx::replay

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
#include "lrvx/replay/recording_metadata.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::replay
{

// Over all the runs of a recorder.
struct RecorderStats
{
  uint64_t trades_written{0};
  uint64_t book_updates_written{0};
  uint64_t bytes_written{0};
  uint64_t segments_created{0};
  // Events that were refused, and at least 1 when anything else did not reach
  // the disk. An event can wait in a buffer: the whole answer is there after
  // stop().
  uint64_t errors{0};
};

struct BinaryLogRecorderHookConfig
{
  std::filesystem::path output_dir;
  uint64_t max_segment_bytes{256ull << 20};
  uint8_t exchange_id{0};
  CompressionType compression{CompressionType::None};
  std::optional<RecordingMetadata> metadata;
};

/// Recorder hook backed by BinaryLogWriter. Owns the writer; routes
/// trade and book-update events from a runner or live engine into the
/// binary log without crossing a managed-language boundary.
///
/// Its methods may be called from several threads.
///
/// In Python, attach it with `Runner.set_market_data_recorder()`.
class BinaryLogRecorderHook
{
 public:
  // Nothing is written before start(). Throws LrvxError when output_dir holds
  // segments whose metadata.json cannot be joined with this recording:
  // E_INPUT_004, or E_INPUT_002 when it cannot be read.
  explicit BinaryLogRecorderHook(BinaryLogRecorderHookConfig config);
  ~BinaryLogRecorderHook();

  BinaryLogRecorderHook(const BinaryLogRecorderHook&) = delete;
  BinaryLogRecorderHook& operator=(const BinaryLogRecorderHook&) = delete;
  BinaryLogRecorderHook(BinaryLogRecorderHook&&) noexcept = delete;
  BinaryLogRecorderHook& operator=(BinaryLogRecorderHook&&) noexcept = delete;

  // Lifecycle. Idempotent: start() on an already-started hook is a
  // no-op, same for stop(). A start() after a stop() goes on in the same
  // directory, in a new segment. One that throws, for the reasons the
  // constructor does, leaves the recorder stopped. No event is written once
  // stop() has returned.
  void start();
  void stop();
  bool isRecording() const noexcept
  {
    return _recording.load(std::memory_order_relaxed);
  }

  // Event ingest. Raw int64 prices/qty match the on-disk format, so
  // there's no double conversion in the hot path.
  void onTrade(uint32_t symbol_id, int64_t price_raw, int64_t qty_raw,
               bool is_buy, int64_t exchange_ts_ns, int64_t recv_ts_ns) noexcept;
  // update_type is the recorder-callback byte: 1 snapshot, 0 delta,
  // 2 top-of-book. It used to be a bool, which recorded a top as a
  // snapshot and wiped depth on replay.
  void onBookUpdate(uint32_t symbol_id, uint8_t update_type,
                    const BookLevel* bids, uint32_t n_bids,
                    const BookLevel* asks, uint32_t n_asks,
                    int64_t exchange_ts_ns, int64_t recv_ts_ns) noexcept;

  // Symbol metadata + maintenance. addSymbol throws LrvxError E_INPUT_004 when
  // the id is that of another symbol, in this recording or in the
  // metadata.json of output_dir; the recording goes on without it.
  void addSymbol(const SymbolInfo& info);
  void flush();
  RecorderStats stats() const noexcept;
  std::filesystem::path currentSegmentPath() const;

 private:
  RecorderStats statsLocked() const;

  mutable std::mutex _mutex;  // everything below, but for _recording
  BinaryLogRecorderHookConfig _config;
  std::unique_ptr<BinaryLogWriter> _writer;               // while recording
  std::unique_ptr<detail::DirectoryMetadata> _directory;  // while not recording
  std::atomic<bool> _recording{false};
  RecorderStats _stats;  // of the runs that are over
  // What the call in progress has to log once it has let go of _mutex.
  std::vector<std::pair<LogLevel, std::string>> _unlogged;
};

}  // namespace lrvx::replay

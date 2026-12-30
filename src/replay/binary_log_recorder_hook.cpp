/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/binary_log_recorder_hook.h"

#include "closing_metadata.h"
#include "directory_metadata.h"
#include "log_after_unlock.h"
#include "lrvx/replay/binary_format_v1.h"
#include "metadata_join.h"

#include <algorithm>
#include <chrono>
#include <span>
#include <utility>

namespace lrvx::replay
{

BinaryLogRecorderHook::BinaryLogRecorderHook(BinaryLogRecorderHookConfig config)
    : _config(std::move(config)),
      _directory(std::make_unique<detail::DirectoryMetadata>(_config.output_dir))
{
  if (!_config.metadata)
  {
    _config.metadata.emplace();
  }
  _directory->check(*_config.metadata);
}

BinaryLogRecorderHook::~BinaryLogRecorderHook() { stop(); }

void BinaryLogRecorderHook::start()
{
  const std::lock_guard lock(_mutex);
  if (_writer)
  {
    return;
  }

  RecordingMetadata meta = *_config.metadata;
  if (meta.recording_start.empty())
  {
    meta.recording_start = detail::isoTime(std::chrono::system_clock::now());
  }

  WriterConfig wcfg{
      .output_dir = _config.output_dir,
      .max_segment_bytes = _config.max_segment_bytes,
      .exchange_id = _config.exchange_id,
      .compression = _config.compression,
      .metadata = std::move(meta),
  };

  _writer = std::make_unique<BinaryLogWriter>(std::move(wcfg));
  _writer->_owner_unlogged = &_unlogged;
  _directory.reset();
  _recording.store(true, std::memory_order_release);
}

void BinaryLogRecorderHook::stop()
{
  const detail::LogAfterUnlock lock(_mutex, _unlogged);
  if (!_writer)
  {
    return;
  }
  _recording.store(false, std::memory_order_release);
  _writer->close();
  _stats = statsLocked();
  _writer.reset();
}

void BinaryLogRecorderHook::onTrade(uint32_t symbol_id, int64_t price_raw,
                                    int64_t qty_raw, bool is_buy,
                                    int64_t exchange_ts_ns,
                                    int64_t recv_ts_ns) noexcept
{
  if (!isRecording())
  {
    return;
  }

  TradeRecord rec{};
  rec.exchange_ts_ns = exchange_ts_ns;
  rec.recv_ts_ns = recv_ts_ns;
  rec.price_raw = price_raw;
  rec.qty_raw = qty_raw;
  rec.symbol_id = symbol_id;
  // Side convention: 0 = buy, 1 = sell, matching lrvx::Side, the TradeRecord
  // row of docs/spec/lrvx.md and every other writer of the format.
  rec.side = is_buy ? 0 : 1;
  rec.exchange_id = _config.exchange_id;

  const detail::LogAfterUnlock lock(_mutex, _unlogged);
  if (_writer && !_writer->writeTrade(rec))
  {
    ++_stats.errors;
  }
}

void BinaryLogRecorderHook::onBookUpdate(uint32_t symbol_id, uint8_t update_type,
                                         const BookLevel* bids, uint32_t n_bids,
                                         const BookLevel* asks, uint32_t n_asks,
                                         int64_t exchange_ts_ns,
                                         int64_t recv_ts_ns) noexcept
{
  if (!isRecording())
  {
    return;
  }

  BookRecordHeader header{};
  header.exchange_ts_ns = exchange_ts_ns;
  header.recv_ts_ns = recv_ts_ns;
  header.symbol_id = symbol_id;
  header.bid_count = static_cast<uint16_t>(n_bids);
  header.ask_count = static_cast<uint16_t>(n_asks);
  header.type = (update_type == 1) ? 0 : (update_type == 2) ? 2
                                                            : 1;
  header.exchange_id = _config.exchange_id;

  std::span<const BookLevel> bid_span(bids, n_bids);
  std::span<const BookLevel> ask_span(asks, n_asks);

  const detail::LogAfterUnlock lock(_mutex, _unlogged);
  if (_writer && !_writer->writeBook(header, bid_span, ask_span))
  {
    ++_stats.errors;
  }
}

void BinaryLogRecorderHook::addSymbol(const SymbolInfo& info)
{
  const std::lock_guard lock(_mutex);
  if (_writer)
  {
    _writer->addSymbol(info);
    SymbolInfo* known = detail::findSymbol(_config.metadata->symbols, info.symbol_id);
    if (known == nullptr)
    {
      _config.metadata->symbols.push_back(info);
    }
    else
    {
      detail::joinSymbol(*known, info);
    }
    return;
  }
  if (!_directory)
  {
    _directory = std::make_unique<detail::DirectoryMetadata>(_config.output_dir);
  }
  _directory->addSymbol(*_config.metadata, info);
}

void BinaryLogRecorderHook::flush()
{
  const detail::LogAfterUnlock lock(_mutex, _unlogged);
  if (_writer)
  {
    _writer->flush();
  }
}

RecorderStats BinaryLogRecorderHook::statsLocked() const
{
  RecorderStats stats = _stats;
  if (_writer)
  {
    const WriterStats run = _writer->stats();
    stats.bytes_written += run.bytes_written;
    stats.segments_created += run.segments_created;
    stats.trades_written += run.trades_written;
    stats.book_updates_written += run.book_updates_written;
    if (_writer->failed())
    {
      stats.errors = std::max<uint64_t>(stats.errors, 1);
    }
  }
  return stats;
}

RecorderStats BinaryLogRecorderHook::stats() const noexcept
{
  const std::lock_guard lock(_mutex);
  return statsLocked();
}

std::filesystem::path BinaryLogRecorderHook::currentSegmentPath() const
{
  const std::lock_guard lock(_mutex);
  return _writer ? _writer->currentSegmentPath() : std::filesystem::path{};
}

}  // namespace lrvx::replay

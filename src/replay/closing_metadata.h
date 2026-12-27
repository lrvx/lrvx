/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What metadata.json gains when a recording is closed, shared by the writer
// and the segment operations. Not installed.

#pragma once

#include "lrvx/replay/recording_metadata.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <chrono>
#include <cstdio>
#include <ctime>

namespace lrvx::replay::detail
{

inline void completeMetadata(RecordingMetadata& metadata, const WriterStats& stats)
{
  auto now = std::chrono::system_clock::now();
  auto time_t_now = std::chrono::system_clock::to_time_t(now);
  std::tm tm_utc{};
#ifdef _WIN32
  gmtime_s(&tm_utc, &time_t_now);
#else
  gmtime_r(&time_t_now, &tm_utc);
#endif
  char buf[64];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm_utc);
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch())
                .count() %
            1000;
  char iso_buf[80];
  std::snprintf(iso_buf, sizeof(iso_buf), "%s.%03dZ", buf, static_cast<int>(ms));
  metadata.recording_end = iso_buf;
  metadata.total_trades = stats.trades_written;
  metadata.total_book_updates = stats.book_updates_written;
}

}  // namespace lrvx::replay::detail

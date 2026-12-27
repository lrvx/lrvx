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
#include <string>

namespace lrvx::replay::detail
{

inline std::tm utcTime(std::chrono::system_clock::time_point time)
{
  const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  return utc;
}

// 2025-01-15T10:30:00.000Z
inline std::string isoTime(std::chrono::system_clock::time_point time)
{
  const std::tm utc = utcTime(time);
  char buf[64];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &utc);
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count() % 1000;
  char iso_buf[80];
  std::snprintf(iso_buf, sizeof(iso_buf), "%s.%03dZ", buf, static_cast<int>(ms));
  return iso_buf;
}

inline void completeMetadata(RecordingMetadata& metadata, const WriterStats& stats)
{
  metadata.recording_end = isoTime(std::chrono::system_clock::now());
  metadata.total_trades = stats.trades_written;
  metadata.total_book_updates = stats.book_updates_written;
}

}  // namespace lrvx::replay::detail

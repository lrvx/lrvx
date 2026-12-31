/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/log/abstract_logger.h"

#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::replay::detail
{

/// Holds the mutex of an object for the length of one call. What the call puts
/// in `lines`, which that mutex guards, is logged when the mutex is free again:
/// a logger may ask the object what failed, or wait for a thread that does.
/// With an `owner` the lines go there instead: the owner has a mutex of its own
/// that is still held, and logs them after that one.
class LogAfterUnlock
{
 public:
  using Lines = std::vector<std::pair<LogLevel, std::string>>;

  LogAfterUnlock(std::mutex& mutex, Lines& lines, Lines* owner = nullptr)
      : _mutex(mutex), _lines(lines), _owner(owner)
  {
    _mutex.lock();
  }
  ~LogAfterUnlock()
  {
    if (_lines.empty()) [[likely]]
    {
      _mutex.unlock();
      return;
    }
    unlockAndLog();
  }
  LogAfterUnlock(const LogAfterUnlock&) = delete;
  LogAfterUnlock& operator=(const LogAfterUnlock&) = delete;

 private:
  // Out of line: every recorded event passes the destructor, and next to none
  // has anything to log.
  void unlockAndLog() noexcept;

  std::mutex& _mutex;
  Lines& _lines;
  Lines* _owner;
};

}  // namespace lrvx::replay::detail

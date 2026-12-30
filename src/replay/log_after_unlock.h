/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/log/log.h"

#include <iterator>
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
      : _lock(mutex), _lines(lines), _owner(owner)
  {
  }
  ~LogAfterUnlock()
  {
    auto lines = std::exchange(_lines, {});
    try
    {
      if (_owner != nullptr)
      {
        std::move(lines.begin(), lines.end(), std::back_inserter(*_owner));
        return;
      }
      _lock.unlock();
      for ([[maybe_unused]] const auto& [level, text] : lines)
      {
        LRVX_LOG_LEVEL(level, text);
      }
    }
    catch (...)
    {
    }
  }
  LogAfterUnlock(const LogAfterUnlock&) = delete;
  LogAfterUnlock& operator=(const LogAfterUnlock&) = delete;

 private:
  std::unique_lock<std::mutex> _lock;
  Lines& _lines;
  Lines* _owner;
};

}  // namespace lrvx::replay::detail

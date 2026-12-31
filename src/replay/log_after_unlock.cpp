/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "log_after_unlock.h"

#include "lrvx/log/log.h"

#include <algorithm>
#include <iterator>

namespace lrvx::replay::detail
{

void LogAfterUnlock::unlockAndLog() noexcept
{
  std::unique_lock lock(_mutex, std::adopt_lock);
  try
  {
    auto lines = std::exchange(_lines, {});
    if (_owner != nullptr)
    {
      std::move(lines.begin(), lines.end(), std::back_inserter(*_owner));
      return;
    }
    lock.unlock();
    for ([[maybe_unused]] const auto& [level, text] : lines)
    {
      LRVX_LOG_LEVEL(level, text);
    }
  }
  catch (...)
  {
  }
}

}  // namespace lrvx::replay::detail

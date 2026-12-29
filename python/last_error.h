// python/last_error.h
//
// What lrvx.last_error() returns: the reason the last call on this thread was
// refused or came to nothing. An emit clears it first, so what is there after
// one belongs to that emit.

#pragma once

#include "lrvx/log/log.h"
#include "lrvx/strategy/signal_refusal.h"

#include <string>
#include <string_view>
#include <utility>

namespace lrvx
{

inline std::string& lastErrorText()
{
  static thread_local std::string text;
  return text;
}

inline void clearLastError() { lastErrorText().clear(); }
inline void noteLastError(std::string reason) { lastErrorText() = std::move(reason); }

// Why a signal went nowhere. An executor without the method for it is a mistake
// in the setup and not an answer to this one order, so the log says it as well.
inline void noteDroppedSignal(std::string_view token, std::string reason)
{
  if (token == kUnsupportedByExecutor)
  {
    LRVX_LOG_WARN(reason);
  }
  noteLastError(std::move(reason));
}

}  // namespace lrvx

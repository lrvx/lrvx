// python/last_error.h
//
// What lrvx.last_error() returns: the reason the last call on this thread was
// refused or came to nothing. An emit clears it first, so what is there after
// one belongs to that emit.

#pragma once

#include <string>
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

}  // namespace lrvx

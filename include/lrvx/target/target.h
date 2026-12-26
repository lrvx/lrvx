#pragma once

#include "lrvx/error/lrvx_error.h"

#include <concepts>
#include <cstddef>
#include <span>
#include <string>
#include <vector>

// Targets are forward-looking labels (e.g. future return, future volatility).
// They are batch-only and intentionally have no streaming `update()` overload —
// feeding them into a live update loop is a look-ahead-bias bug.
//
// Targets live in `lrvx::target`, distinct from `lrvx::indicator`, so the
// lookahead is visible at the call site. The `BatchTarget` concept below is
// the type-level guard: anything that looks like a streaming indicator does
// not satisfy it.

namespace lrvx::target
{

template <typename T>
concept BatchTarget = requires(const T& t, std::span<const double> input) {
  { t.compute(input) } -> std::same_as<std::vector<double>>;
  { t.horizon() } noexcept -> std::convertible_to<size_t>;
  { T::is_target } -> std::convertible_to<bool>;
} && (T::is_target == true);

// Returns the horizon, or throws LrvxError E_IND_001 when it is below the
// smallest one the target has a value for.
inline size_t requireHorizon(const char* target, size_t horizon, size_t min)
{
  if (horizon < min)
  {
    throw LrvxError("E_IND_001", std::string(target) + ": horizon must be at least " +
                                     std::to_string(min) + ", got " + std::to_string(horizon) +
                                     ".");
  }
  return horizon;
}

}  // namespace lrvx::target

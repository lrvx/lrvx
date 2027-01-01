/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <cstdint>
#include <limits>

#include "lrvx/util/base/scale_check.h"

// Checks that an int64 sum, difference or scaled product is within range, for
// callers that have an answer for one that is not.

namespace lrvx
{

// Whether the magnitude of a * b / d is below 2^63. The product is compared with
// 2^63 * d, both at full width.
constexpr bool mulDivFitsI64(int64_t a, int64_t b, int64_t d) noexcept
{
  const uint64_t divisor = detail::absToU64(d);
  uint64_t hi = 0;
  uint64_t lo = 0;
  detail::umul64(detail::absToU64(a), detail::absToU64(b), hi, lo);
  const uint64_t limitHi = divisor >> 1;
  const uint64_t limitLo = divisor << 63;
  return hi < limitHi || (hi == limitHi && lo < limitLo);
}

// mulDivI64 and the check above in one multiplication. False, with the result
// left alone, when the quotient does not fit.
constexpr bool mulDivIfFitsI64(int64_t a, int64_t b, int64_t d, int64_t& result) noexcept
{
#if LRVX_HAS_NATIVE_INT128
  if (d == static_cast<int64_t>(detail::kDecimalScale))
  {
    const __uint128_t magnitude =
        static_cast<__uint128_t>(detail::absToU64(a)) * detail::absToU64(b);
    if (!detail::quotientByScaleFits(magnitude)) [[unlikely]]
    {
      return false;
    }
    const auto quotient = static_cast<int64_t>(detail::divideByScale(magnitude));
    result = (a ^ b) < 0 ? -quotient : quotient;
    return true;
  }
#endif
  if (!mulDivFitsI64(a, b, d))
  {
    return false;
  }
  result = mulDivI64(a, b, d);
  return true;
}

// Whether a + b and a - b are within int64.
constexpr bool addFitsI64(int64_t a, int64_t b) noexcept
{
  return b > 0 ? a <= (std::numeric_limits<int64_t>::max)() - b
               : a >= (std::numeric_limits<int64_t>::min)() - b;
}

constexpr bool subFitsI64(int64_t a, int64_t b) noexcept
{
  return b < 0 ? a <= (std::numeric_limits<int64_t>::max)() + b
               : a >= (std::numeric_limits<int64_t>::min)() + b;
}

// mulDivI64 for a quotient that may be past the range without anything being
// wrong, such as the average price of a hedge that is almost closed. What does
// not fit becomes the nearest number that does, in checked builds too.
constexpr int64_t mulDivSaturatedI64(int64_t a, int64_t b, int64_t d) noexcept
{
  if (d == 0 || mulDivFitsI64(a, b, d)) [[likely]]
  {
    return mulDivI64(a, b, d);
  }
  const bool negative = ((a < 0) != (b < 0)) != (d < 0);
  return negative ? (std::numeric_limits<int64_t>::min)() : (std::numeric_limits<int64_t>::max)();
}

}  // namespace lrvx

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <bit>
#include <cassert>
#include <cstdint>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace lrvx::math
{
inline constexpr double EPS_DOUBLE = 1e-12;

inline constexpr double EPS_PRICE = 1e-9;
inline constexpr double EPS_QTY = 1e-12;

struct FastDiv64
{
  uint64_t d;     // divisor; must be > 0, see make_fastdiv64
  uint64_t m;     // ceil(2^(64+k) / d); unused when pow2Shift >= 0
  unsigned k;     // floor(log2(d)): the largest shift for which m fits 64 bits
  int pow2Shift;  // log2(d) when d is a power of two, otherwise -1
};

// A power-of-two divisor is a plain right shift. Its m would need 65 bits. A
// raw tick size of 1 or 2 is ordinary for sub-cent pairs, so this is a live
// path, not a corner.
// A zero divisor lands here too and is treated as a shift of 0, which keeps the
// result defined (it answers n) instead of dividing by zero while building the
// reciprocal. That is a fallback, not a guard: callers still have to reject a
// zero divisor themselves, which is what NLevelOrderBook's constructor does.
static inline int fastdiv_pow2_shift(uint64_t d)
{
  if (d <= 1)
  {
    return 0;
  }
  if ((d & (d - 1)) != 0)
  {
    return -1;
  }
  return std::countr_zero(d);
}

static inline FastDiv64 make_fastdiv64(uint64_t d)
{
  // Debug-only: the assert compiles out under NDEBUG, which is how this
  // library ships. A caller that can receive a zero divisor has to check it.
  assert(d > 0 && "make_fastdiv64: divisor must be positive");

  FastDiv64 fd{d, 0, 0, fastdiv_pow2_shift(d)};
  if (fd.pow2Shift >= 0)
  {
    return fd;
  }
  fd.k = static_cast<unsigned>(std::bit_width(d)) - 1;

  // Long division of 2^(64+k), rounded up. d is not a power of two, so it does
  // not divide 2^64 and the remainder is never zero.
  uint64_t q = ~0ULL / d;
  uint64_t r = ~0ULL % d + 1;
  for (unsigned i = 0; i < fd.k; ++i)
  {
    const bool carry = r >= d - r;
    q = (q << 1) | (carry ? 1u : 0u);
    r = carry ? r - (d - r) : r << 1;
  }
  fd.m = q + 1;
  return fd;
}

// The high half of a 128-bit product.
static inline uint64_t mul_high(uint64_t a, uint64_t b)
{
#if defined(__SIZEOF_INT128__)
  return static_cast<uint64_t>((static_cast<__uint128_t>(a) * b) >> 64);
#else
  return __umulh(a, b);
#endif
}

// floor(n / d).
//
// m is above 2^(64+k) / d by less than one, so n * m / 2^(64+k) is above n / d
// by less than n / 2^(64+k). Below n = 2^63 that is less than 1 / d, too little
// to reach the next integer, and the quotient needs no correction.
static inline uint64_t udiv_fast(uint64_t n, const FastDiv64& fd)
{
  if (fd.pow2Shift >= 0)
  {
    return n >> fd.pow2Shift;
  }
  if (static_cast<int64_t>(n) < 0)
  {
    return n / fd.d;
  }
  return mul_high(n, fd.m) >> fd.k;
}

// Signed division with rounding to nearest, ties away from zero: q = round(n / d).
// The magnitude is divided unsigned and the sign reapplied afterwards. Feeding
// a negative numerator straight into udiv_fast reinterprets it as a huge
// unsigned value and hands back a large positive quotient instead.
// The sign goes back on in unsigned arithmetic: INT64_MIN over 1 is INT64_MIN,
// whose magnitude is not an int64_t.
static inline int64_t sdiv_round_nearest(int64_t n, const FastDiv64& fd)
{
  const uint64_t half = fd.d >> 1;
  const bool negative = n < 0;
  // -(n + 1) + 1 keeps INT64_MIN out of undefined territory.
  const uint64_t magnitude = negative ? (uint64_t)(-(n + 1)) + 1u : (uint64_t)n;
  const uint64_t q = udiv_fast(magnitude + half, fd);

  return (int64_t)(negative ? 0 - q : q);
}

// Signed division rounding toward negative infinity, and its mirror rounding
// toward positive infinity. An order book snaps an off-tick quote with these:
// the tick a bid is stored at must never price above what the venue quoted,
// and the tick an ask is stored at must never price below it. Rounding to the
// nearest tick moves the quote by up to half a tick in whichever direction is
// closer, which for half the inputs is the direction that invents liquidity.
//
// The magnitude is divided unsigned, as in sdiv_round_nearest, and the
// remainder decides whether the truncated quotient has to be walked one step.
// `q * fd.d` cannot overflow: the true product is at most the magnitude.
static inline int64_t sdiv_floor(int64_t n, const FastDiv64& fd)
{
  if (n >= 0)
  {
    return (int64_t)udiv_fast((uint64_t)n, fd);
  }
  // -(n + 1) + 1 keeps INT64_MIN out of undefined territory.
  const uint64_t magnitude = (uint64_t)(-(n + 1)) + 1u;
  const uint64_t q = udiv_fast(magnitude, fd);
  const bool exact = (q * fd.d) == magnitude;
  return exact ? (int64_t)(0 - q) : (int64_t)(0 - q) - 1;
}

static inline int64_t sdiv_ceil(int64_t n, const FastDiv64& fd)
{
  if (n < 0)
  {
    const uint64_t magnitude = (uint64_t)(-(n + 1)) + 1u;
    return (int64_t)(0 - udiv_fast(magnitude, fd));
  }
  const uint64_t q = udiv_fast((uint64_t)n, fd);
  const bool exact = (q * fd.d) == (uint64_t)n;
  return exact ? (int64_t)q : (int64_t)q + 1;
}

}  // namespace lrvx::math

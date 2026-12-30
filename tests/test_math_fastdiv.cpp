/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/util/base/math.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <vector>

using lrvx::math::make_fastdiv64;
using lrvx::math::sdiv_ceil;
using lrvx::math::sdiv_floor;
using lrvx::math::sdiv_round_nearest;
using lrvx::math::udiv_fast;

namespace
{

const std::vector<uint64_t> kProbes = {0,
                                       1,
                                       2,
                                       3,
                                       4,
                                       5,
                                       7,
                                       9,
                                       15,
                                       16,
                                       17,
                                       63,
                                       64,
                                       100,
                                       999,
                                       1000,
                                       100000,
                                       1000000,
                                       999999999,
                                       1ull << 32,
                                       (1ull << 32) + 1,
                                       1ull << 62,
                                       (1ull << 63) - 1};

// Every small divisor, the neighbours of every power of two, the largest
// divisors, and raw tick sizes: 1, 2, 5, 25 and 125 on every decimal place and
// the binary fractions that bonds and grains are quoted in.
std::vector<uint64_t> edgeDivisors()
{
  std::vector<uint64_t> out;
  for (uint64_t d = 1; d <= 1100; ++d)
  {
    out.push_back(d);
  }
  for (unsigned s = 11; s < 64; ++s)
  {
    const uint64_t power = 1ull << s;
    out.insert(out.end(), {power - 1, power, power + 1});
  }
  for (uint64_t place = 1000; place <= 10000000000000000ull; place *= 10)
  {
    out.insert(out.end(), {place, 2 * place, 5 * place, 25 * place, 125 * place});
  }
  out.insert(out.end(), {50000000ull, 3125000ull, 1562500ull, 781250ull, 390625ull});
  out.insert(out.end(), {UINT64_MAX, UINT64_MAX - 1, UINT64_MAX - 2, UINT64_MAX / 3,
                         UINT64_MAX / 3 + 1, UINT64_MAX / 5 * 4, 3ull << 62});
  return out;
}

// Numerators around a multiple of the divisor, where a quotient one off shows
// first. A sum that wraps past 2^64 is still a valid numerator.
void addAroundMultiple(std::vector<uint64_t>& out, uint64_t quotient, uint64_t d)
{
  const uint64_t n = quotient * d;
  out.insert(out.end(), {n - 1, n, n + 1});
}

std::vector<uint64_t> edgeNumerators(uint64_t d, std::mt19937_64& rng)
{
  std::vector<uint64_t> out;
  for (uint64_t top : {uint64_t{1} << 32, uint64_t{1} << 53, uint64_t{1} << 62,
                       (uint64_t{1} << 63) - 1, uint64_t{1} << 63, UINT64_MAX})
  {
    out.insert(out.end(), {top - 1, top, top + 1});
    for (uint64_t back = 0; back < 3; ++back)
    {
      addAroundMultiple(out, top / d - back, d);
    }
  }
  for (uint64_t quotient = 0; quotient < 4; ++quotient)
  {
    addAroundMultiple(out, quotient, d);
  }
  for (int i = 0; i < 4; ++i)
  {
    addAroundMultiple(out, (rng() >> 1) / d, d);
    addAroundMultiple(out, rng() / d, d);
  }
  return out;
}

struct Rounded
{
  int64_t floor;
  int64_t ceil;
  int64_t nearest;
};

Rounded referenceDivision(int64_t n, uint64_t d)
{
  const uint64_t magnitude = n < 0 ? 0 - static_cast<uint64_t>(n) : static_cast<uint64_t>(n);
  const uint64_t rem = magnitude % d;
  const int64_t toZero = static_cast<int64_t>(magnitude / d);
  const int64_t fromZero = toZero + (rem != 0 ? 1 : 0);
  const int64_t nearest = rem >= d - rem ? fromZero : toZero;
  return n < 0 ? Rounded{-fromZero, -toZero, -nearest} : Rounded{toZero, fromZero, nearest};
}

void expectSignedMatches(int64_t n, uint64_t d)
{
  const auto fd = make_fastdiv64(d);
  const Rounded want = referenceDivision(n, d);
  ASSERT_EQ(sdiv_floor(n, fd), want.floor) << "d=" << d << " n=" << n;
  ASSERT_EQ(sdiv_ceil(n, fd), want.ceil) << "d=" << d << " n=" << n;
  ASSERT_EQ(sdiv_round_nearest(n, fd), want.nearest) << "d=" << d << " n=" << n;
}

}  // namespace

// A divisor of 1 or 2 pushes ceil(2^65 / d) to 2^65 and 2^64, neither of which
// fits a 64-bit magic. Both truncated to zero, and the single correction step
// then answered 1 for every numerator.
TEST(FastDiv64, SmallDivisorsMatchNativeDivision)
{
  for (uint64_t d = 1; d <= 130; ++d)
  {
    const auto fd = make_fastdiv64(d);
    for (uint64_t n : kProbes)
    {
      EXPECT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
    }
  }
}

TEST(FastDiv64, PowerOfTwoDivisorsMatchNativeDivision)
{
  for (unsigned s = 0; s < 63; ++s)
  {
    const uint64_t d = 1ull << s;
    const auto fd = make_fastdiv64(d);
    for (uint64_t n : kProbes)
    {
      EXPECT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
    }
  }
}

TEST(FastDiv64, LargeDivisorsMatchNativeDivision)
{
  for (uint64_t d : {1000000ull, 100000000ull, (1ull << 40), (1ull << 62), (1ull << 63) - 1})
  {
    const auto fd = make_fastdiv64(d);
    for (uint64_t n : kProbes)
    {
      EXPECT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
    }
  }
}

// The magic is a ceiling, so the estimate can also land one above the true
// quotient. The remainder was computed as an unsigned n - q*d, which wrapped in
// that case and pushed the answer two too high.
TEST(FastDiv64, RandomNumeratorsMatchNativeDivision)
{
  std::mt19937_64 rng(0xB05C0DEull);
  std::uniform_int_distribution<uint64_t> num(0, (1ull << 62));

  for (uint64_t d = 1; d <= 24; ++d)
  {
    const auto fd = make_fastdiv64(d);
    for (int i = 0; i < 2000; ++i)
    {
      const uint64_t n = num(rng);
      ASSERT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
    }
  }
}

TEST(FastDiv64, RandomDivisorsAndNumeratorsMatchNativeDivision)
{
  std::mt19937_64 rng(0xFA57D1Full);
  std::uniform_int_distribution<uint64_t> num(0, UINT64_MAX);
  std::uniform_int_distribution<uint64_t> den(1, UINT64_MAX >> 1);

  for (int i = 0; i < 200000; ++i)
  {
    const uint64_t d = den(rng);
    const uint64_t n = num(rng);
    const auto fd = make_fastdiv64(d);
    ASSERT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
  }
}

// A price scale of 1e8 makes these the divisors the order book actually builds
// from a tick size.
TEST(FastDiv64, PriceScaleDivisorsMatchNativeDivision)
{
  std::mt19937_64 rng(0x71CC5175ull);
  std::uniform_int_distribution<uint64_t> price(0, 1000000ull * 100000000ull);

  for (uint64_t d : {uint64_t{1}, uint64_t{2}, uint64_t{3}, uint64_t{5}, uint64_t{10},
                     uint64_t{100}, uint64_t{1000}, uint64_t{1000000}, uint64_t{25000000},
                     uint64_t{100000000}})
  {
    const auto fd = make_fastdiv64(d);
    for (int i = 0; i < 20000; ++i)
    {
      const uint64_t n = price(rng);
      ASSERT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
    }
  }
}

// Tick indexing runs through sdiv_round_nearest, so a unit tick size has to
// round-trip every raw price unchanged.
TEST(FastDiv64, RoundNearestWithUnitDivisorIsIdentity)
{
  const auto fd = make_fastdiv64(1);
  for (int64_t n : {int64_t{0}, int64_t{1}, int64_t{1000}, int64_t{100000},
                    int64_t{999999999999}})
  {
    EXPECT_EQ(sdiv_round_nearest(n, fd), n) << "n=" << n;
  }
}

TEST(FastDiv64, RoundNearestRoundsHalfAwayFromZero)
{
  const auto fd = make_fastdiv64(10);
  EXPECT_EQ(sdiv_round_nearest(24, fd), 2);
  EXPECT_EQ(sdiv_round_nearest(25, fd), 3);
  EXPECT_EQ(sdiv_round_nearest(26, fd), 3);

  const auto fd2 = make_fastdiv64(2);
  EXPECT_EQ(sdiv_round_nearest(4, fd2), 2);
  EXPECT_EQ(sdiv_round_nearest(5, fd2), 3);
  EXPECT_EQ(sdiv_round_nearest(100000, fd2), 50000);
}

// Negative numerators came back as a huge positive number: the magnitude was
// reinterpreted as unsigned before the divide and never given its sign back.
TEST(FastDiv64, RoundNearestHandlesNegativeNumerators)
{
  for (uint64_t d : {uint64_t{1}, uint64_t{2}, uint64_t{3}, uint64_t{5}, uint64_t{10},
                     uint64_t{1000000}})
  {
    const auto fd = make_fastdiv64(d);
    for (int64_t n : {int64_t{-1}, int64_t{-4}, int64_t{-25}, int64_t{-1000},
                      int64_t{-999999999}})
    {
      EXPECT_EQ(sdiv_round_nearest(n, fd), -sdiv_round_nearest(-n, fd))
          << "d=" << d << " n=" << n;
    }
  }
}

// The conservative tick snapping an order book stores quotes with. Checked
// against the language's own truncating division, corrected to floor and to
// ceiling, over every probe divisor: a power of two takes the shift path and
// everything else the reciprocal path, and both have to agree.
TEST(FastDiv64, FloorAndCeilMatchReferenceDivision)
{
  for (uint64_t d : kProbes)
  {
    if (d == 0)
    {
      continue;
    }
    const auto fd = make_fastdiv64(d);
    const int64_t sd = static_cast<int64_t>(d);
    if (sd <= 0)
    {
      continue;  // a divisor past int64 has no signed reference to compare to
    }
    for (int64_t n : {int64_t{0}, int64_t{1}, int64_t{2}, int64_t{7}, int64_t{999},
                      int64_t{1000000}, int64_t{999999999999}, int64_t{-1}, int64_t{-2},
                      int64_t{-7}, int64_t{-999}, int64_t{-1000000},
                      int64_t{-999999999999}})
    {
      const int64_t trunc = n / sd;
      const int64_t rem = n % sd;
      const int64_t expectedFloor = (rem != 0 && ((n < 0) != (sd < 0))) ? trunc - 1 : trunc;
      const int64_t expectedCeil = (rem != 0 && ((n < 0) == (sd < 0))) ? trunc + 1 : trunc;
      EXPECT_EQ(sdiv_floor(n, fd), expectedFloor) << "d=" << d << " n=" << n;
      EXPECT_EQ(sdiv_ceil(n, fd), expectedCeil) << "d=" << d << " n=" << n;
    }
  }
}

// The property the order book depends on, stated directly: the floor never
// prices above the quote and the ceiling never below it, and a value already
// on a multiple of the divisor is left alone by both.
TEST(FastDiv64, FloorAndCeilBracketTheQuote)
{
  for (uint64_t d : {uint64_t{1}, uint64_t{2}, uint64_t{1000000}, uint64_t{100000000}})
  {
    const auto fd = make_fastdiv64(d);
    const int64_t sd = static_cast<int64_t>(d);
    for (int64_t base : {int64_t{0}, int64_t{5}, int64_t{-5}})
    {
      for (int64_t offset = 0; offset < sd && offset < 16; ++offset)
      {
        const int64_t n = base * sd + offset;
        EXPECT_LE(sdiv_floor(n, fd) * sd, n) << "d=" << d << " n=" << n;
        EXPECT_GE(sdiv_ceil(n, fd) * sd, n) << "d=" << d << " n=" << n;
        if (offset == 0)
        {
          EXPECT_EQ(sdiv_floor(n, fd), base);
          EXPECT_EQ(sdiv_ceil(n, fd), base);
        }
      }
    }
  }
}

// The reciprocal has no correction step: a quotient one off has to show at a
// numerator just below, at or just above a multiple of the divisor, and the
// error grows with the numerator.
TEST(FastDiv64, NumeratorsAroundMultiplesMatchNativeDivision)
{
  std::mt19937_64 rng(0xED6E5ull);
  for (uint64_t d : edgeDivisors())
  {
    const auto fd = make_fastdiv64(d);
    for (uint64_t n : edgeNumerators(d, rng))
    {
      ASSERT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
    }
  }
}

// The shift of the reciprocal depends on the width of the divisor. A uniform
// 64-bit divisor is almost never narrow, so every width gets its own share.
TEST(FastDiv64, DivisorsOfEveryWidthMatchNativeDivision)
{
  std::mt19937_64 rng(0x31D7Full);
  for (unsigned width = 2; width <= 64; ++width)
  {
    for (int i = 0; i < 200; ++i)
    {
      const uint64_t d = (rng() >> (64 - width)) | (1ull << (width - 1));
      const auto fd = make_fastdiv64(d);
      for (uint64_t n : edgeNumerators(d, rng))
      {
        ASSERT_EQ(udiv_fast(n, fd), n / d) << "d=" << d << " n=" << n;
      }
    }
  }
}

TEST(FastDiv64, SignedDivisionAroundMultiplesMatchesReference)
{
  std::mt19937_64 rng(0x519ED1Full);
  for (uint64_t d : edgeDivisors())
  {
    for (uint64_t n : edgeNumerators(d, rng))
    {
      const uint64_t half = (n >> 1) / d * d + d / 2;
      for (uint64_t magnitude : {n, n >> 1, half - 1, half, half + 1})
      {
        if (magnitude <= INT64_MAX)
        {
          ASSERT_NO_FATAL_FAILURE(expectSignedMatches(static_cast<int64_t>(magnitude), d));
          ASSERT_NO_FATAL_FAILURE(expectSignedMatches(-static_cast<int64_t>(magnitude), d));
        }
      }
    }
  }
}

// INT64_MIN over 1 is left out: the functions negate the quotient, and 2^63
// does not fit an int64_t.
TEST(FastDiv64, SignedDivisionAtTheEndsOfInt64)
{
  for (uint64_t d : edgeDivisors())
  {
    for (int64_t step = 0; step < 4; ++step)
    {
      ASSERT_NO_FATAL_FAILURE(expectSignedMatches(INT64_MAX - step, d));
      if (d != 1 || step != 0)
      {
        ASSERT_NO_FATAL_FAILURE(expectSignedMatches(INT64_MIN + step, d));
      }
    }
  }

  const auto two = make_fastdiv64(2);
  EXPECT_EQ(sdiv_floor(INT64_MIN, two), INT64_MIN / 2);
  EXPECT_EQ(sdiv_ceil(INT64_MIN, two), INT64_MIN / 2);
  EXPECT_EQ(sdiv_floor(INT64_MIN + 1, two), INT64_MIN / 2);
  EXPECT_EQ(sdiv_ceil(INT64_MIN + 1, two), INT64_MIN / 2 + 1);
  EXPECT_EQ(sdiv_floor(INT64_MAX, two), INT64_MAX / 2);
  EXPECT_EQ(sdiv_ceil(INT64_MAX, two), INT64_MAX / 2 + 1);
}

// Past 2^63 the reciprocal alone is wrong for the first time at numerators like
// these, each one below a multiple of its divisor, so the limit cannot move up.
TEST(FastDiv64, NumeratorsJustPastTheReciprocalMatchNativeDivision)
{
  struct Case
  {
    uint64_t past;
    uint64_t d;
  };
  for (const Case& c : {Case{15032385526ull, (1ull << 31) - 1}, Case{78383153070ull, (1ull << 30) - 1},
                        Case{567472552894ull, (1ull << 29) - 1}, Case{4432674668286ull, (1ull << 28) - 1}})
  {
    const uint64_t n = (1ull << 63) + c.past;
    ASSERT_EQ(n % c.d, c.d - 1);
    EXPECT_EQ(udiv_fast(n, make_fastdiv64(c.d)), n / c.d) << "d=" << c.d << " n=" << n;
  }
}

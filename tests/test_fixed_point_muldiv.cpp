/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The portable multiply-and-divide, exercised on a platform that does not need
 * it.
 *
 * Every fixed-point operator that turns a price and a quantity into money goes
 * through mulDivI64. On a compiler with a 128-bit integer it uses one; without
 * one it uses the software path. That software path used to live behind #else,
 * so it was never compiled anywhere this project builds -- and the hand-rolled
 * fallback it sat next to in common.h was wrong: its remainder term overflows
 * int64 at a price of 60000 and a quantity of 0.5. clang-cl landed on that
 * branch and a backtest came back with -534 where 5000 was expected.
 *
 * So the software path is compiled everywhere now, reachable by name, and
 * checked here against the hardware one on the values that matter: large
 * products, negatives on each side, and the boundaries.
 *
 * mulDivI64 itself divides in one of three ways, by the divisor and the size of
 * the product. The tests at the end hold it against a plain 128-bit division on
 * both sides of every place where the way changes.
 */
#include "lrvx/common.h"
#include "lrvx/util/base/int64_fits.h"
#include "lrvx/util/base/scale_check.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
constexpr int64_t kMax = (std::numeric_limits<int64_t>::max)();
constexpr int64_t kMin = (std::numeric_limits<int64_t>::min)();

// A value the optimizer cannot see through, so a clamp is decided at runtime
// by the code under test rather than folded away by the compiler. Same reason
// as the identical helper in tests/test_decimal_portable.cpp.
double opaque(double v)
{
  volatile double sink = v;
  return sink;
}
}  // namespace

// ---------------------------------------------------------------------------
// The narrowing clamps, at the exact values they compare against.
// ---------------------------------------------------------------------------
//
// Both clamps in scale_check.h are written against a boundary the tests above
// only ever approach: narrowDoubleToI64 against 2^63 (the power of two, since
// INT64_MAX itself is not a double), and checkedNarrowI64 against INT64_MIN
// and INT64_MAX. A comparison that is one notch too loose or too tight is
// invisible anywhere but on the boundary value itself, so each is decided
// here at the threshold and at the representable value next to it.

TEST(FixedPointNarrowing, TheDoubleClampIsExactAtBothBounds)
{
  constexpr double kUpper = 9223372036854775808.0;   // 2^63, exactly
  constexpr double kLower = -9223372036854775808.0;  // -2^63, exactly

  // 2^63 is one past INT64_MAX and must clamp; the double just below it is
  // INT64_MAX - 1023 and must survive the cast untouched.
  EXPECT_EQ(narrowDoubleToI64(opaque(kUpper)), kMax);
  EXPECT_EQ(narrowDoubleToI64(opaque(std::nextafter(kUpper, 0.0))), 9223372036854774784LL);

  // -2^63 IS INT64_MIN, so the lower bound is inclusive: it must not clamp
  // away, and the double just above it must survive as well.
  EXPECT_EQ(narrowDoubleToI64(opaque(kLower)), kMin);
  EXPECT_EQ(narrowDoubleToI64(opaque(std::nextafter(kLower, 0.0))), -9223372036854774784LL);

  // And a step past each bound, which is the side the clamp exists for.
  EXPECT_EQ(narrowDoubleToI64(opaque(std::nextafter(kUpper, 1e300))), kMax);
  EXPECT_EQ(narrowDoubleToI64(opaque(std::nextafter(kLower, -1e300))), kMin);
}

#if defined(__SIZEOF_INT128__)
TEST(FixedPointNarrowing, TheI128ClampIsExactAtBothBounds)
{
  // On the bounds themselves nothing is out of range: neither the check nor
  // the saturation may fire, and the value has to come back unchanged.
  EXPECT_EQ(checkedNarrowI64(static_cast<__int128_t>(kMax)), kMax);
  EXPECT_EQ(checkedNarrowI64(static_cast<__int128_t>(kMin)), kMin);
  EXPECT_EQ(checkedNarrowI64(static_cast<__int128_t>(kMax) - 1), kMax - 1);
  EXPECT_EQ(checkedNarrowI64(static_cast<__int128_t>(kMin) + 1), kMin + 1);
}
#endif

// The case that was actually wrong in production code: 60000 at 0.5, whose
// intermediate product is 3e20 and does not fit an int64.
TEST(FixedPointMulDiv, TheProductThatDoesNotFitAnInt64IsExact)
{
  const int64_t price = 60000LL * 100'000'000LL;  // 6e12 raw
  const int64_t qty = 50'000'000LL;               // 0.5 raw
  const int64_t scale = 100'000'000LL;

  EXPECT_EQ(mulDivI64(qty, price, scale), 30000LL * 100'000'000LL);
  EXPECT_EQ(mulDivI64Portable(qty, price, scale), mulDivI64(qty, price, scale));

  // And through the operator a caller actually writes.
  const Volume v = Quantity::fromRaw(qty) * Price::fromRaw(price);
  EXPECT_EQ(v.raw(), 30000LL * 100'000'000LL);
}

// Signs, on every side. The MSVC intrinsic path used to cast a signed value
// straight to uint64_t, so a negative volume became 1.8e19 -- which is the
// kind of wrong that shows up as a PnL nobody can explain.
TEST(FixedPointMulDiv, EverySignCombinationAgreesWithTheHardwarePath)
{
  // Values whose products fit: what is under test here is the SIGN, and
  // overflow is covered by build above. Leaving 6e12 in made a checked build
  // abort on the pair whose quotient exceeds int64 -- correctly, and not on
  // the question this test is asking.
  const int64_t values[] = {1, -1, 7, -7, 100'000'000, -100'000'000};
  for (int64_t a : values)
  {
    for (int64_t b : values)
    {
      for (int64_t d : values)
      {
        EXPECT_EQ(mulDivI64Portable(a, b, d), mulDivI64(a, b, d))
            << "a=" << a << " b=" << b << " d=" << d;
      }
    }
  }
}

TEST(FixedPointMulDiv, RandomValuesAgreeWithTheHardwarePath)
{
  std::mt19937_64 rng(20260919);
  // Deliberately inside the range whose product fits: overflow is covered
  // above, by build, and mixing it in here would abort a checked build on a
  // random draw rather than on purpose.
  std::uniform_int_distribution<int64_t> wide(-4'000'000'000LL, 4'000'000'000LL);
  std::uniform_int_distribution<int64_t> small(-1'000'000'000LL, 1'000'000'000LL);

  for (int i = 0; i < 20000; ++i)
  {
    const int64_t a = (i % 2) ? wide(rng) : small(rng);
    const int64_t b = small(rng);
    int64_t d = small(rng);
    if (d == 0)
    {
      d = 1;
    }
    EXPECT_EQ(mulDivI64Portable(a, b, d), mulDivI64(a, b, d))
        << "a=" << a << " b=" << b << " d=" << d;
  }
}

// Overflow behaves differently by build, and both halves are the contract.
//
// With scale checks on (debug, and CI's sanitizer jobs) the assert fires
// before saturation gets a chance: a quotient past int64 is a programming
// error and the build says so. With them off it saturates -- defined, at the
// edge, and obviously at the edge rather than wrapped into a plausible
// number. The first version of this test asserted only the second half, and
// aborted every checked build it met.
#if LRVX_SCALE_CHECKS
TEST(FixedPointMulDivDeathTest, AQuotientPastTheEdgeTrapsWhenChecksAreOn)
{
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  // The two paths word it differently, and truthfully so: the hardware one
  // forms a 128-bit intermediate and trips while narrowing it, the portable
  // one never forms one and trips on the quotient. Matching the word they
  // share keeps the test about the trap rather than about the phrasing.
  EXPECT_DEATH({ (void)mulDivI64(kMax, kMax, 1); }, "overflow");
  EXPECT_DEATH({ (void)mulDivI64Portable(kMax, kMax, 1); }, "overflow");
}
#else
TEST(FixedPointMulDiv, AQuotientPastTheEdgeSaturatesTheSameWayInBothPaths)
{
  EXPECT_EQ(mulDivI64Portable(kMax, kMax, 1), mulDivI64(kMax, kMax, 1));
  EXPECT_EQ(mulDivI64Portable(kMax, 2, 1), mulDivI64(kMax, 2, 1));
  EXPECT_EQ(mulDivI64Portable(kMin, 2, 1), mulDivI64(kMin, 2, 1));
  EXPECT_EQ(mulDivI64Portable(kMin, -1, 1), mulDivI64(kMin, -1, 1));
  EXPECT_EQ(mulDivI64(kMax, kMax, 1), kMax) << "it wrapped instead of stopping at the edge";
}
#endif

// The quotient bounds, at the exact values the guards compare against.
//
// A quotient of INT64_MAX is not an overflow, and on the negative side
// neither is 2^63 -- INT64_MIN has no positive twin, so the negative branch
// allows one more than the positive one. Both guards are written `>`, and a
// `>=` in either place turns the largest legal answer into a reported
// overflow: same number in a release build, an abort in a checked one. These
// run in both builds and must not die in either.
TEST(FixedPointMulDiv, TheLargestQuotientsThatAreNotOverflowsAreAccepted)
{
  EXPECT_EQ(mulDivI64Portable(kMax, 1, 1), kMax);
  EXPECT_EQ(mulDivI64Portable(kMin, 1, 1), kMin);
  EXPECT_EQ(mulDivI64Portable(1, kMax, 1), kMax);
  EXPECT_EQ(mulDivI64Portable(-1, kMax, 1), kMin + 1);
  EXPECT_EQ(mulDivI64Portable(kMax, 1, 1), mulDivI64(kMax, 1, 1));
  EXPECT_EQ(mulDivI64Portable(kMin, 1, 1), mulDivI64(kMin, 1, 1));
}

// A zero divisor has no representable answer, and the two builds answer
// differently on purpose: checked says so and stops, release hands back the
// saturated value both paths agree on. Either way the two paths must not
// improvise separately.
#if LRVX_SCALE_CHECKS
TEST(FixedPointMulDivDeathTest, AZeroDivisorTrapsInBothPathsWhenChecksAreOn)
{
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  EXPECT_DEATH({ (void)mulDivI64(5, 7, 0); }, "division by zero");
  EXPECT_DEATH({ (void)mulDivI64Portable(5, 7, 0); }, "division by zero");
}
#else
TEST(FixedPointMulDiv, AZeroDivisorIsHandledIdenticallyByBothPaths)
{
  EXPECT_EQ(mulDivI64Portable(0, 0, 0), mulDivI64(0, 0, 0));
  EXPECT_EQ(mulDivI64Portable(5, 7, 0), mulDivI64(5, 7, 0));
  EXPECT_EQ(mulDivI64Portable(-5, 7, 0), mulDivI64(-5, 7, 0));
}

// The two paths agreeing says nothing about WHAT they agree on: both read the
// sign of the product they never formed, and a saturated value pointing the
// wrong way (or a zero where the boundary belongs) is exactly as consistent.
// The saturated answer carries the product's sign, and a zero operand is not
// a sign at all -- it is a zero, and has no boundary to point at.
TEST(FixedPointMulDiv, AZeroDivisorSaturatesWithTheProductsOwnSign)
{
  EXPECT_EQ(mulDivI64(5, 7, 0), kMax);
  EXPECT_EQ(mulDivI64Portable(5, 7, 0), kMax);
  EXPECT_EQ(mulDivI64(-5, -7, 0), kMax);
  EXPECT_EQ(mulDivI64Portable(-5, -7, 0), kMax);

  EXPECT_EQ(mulDivI64(-5, 7, 0), kMin);
  EXPECT_EQ(mulDivI64Portable(-5, 7, 0), kMin);
  EXPECT_EQ(mulDivI64(5, -7, 0), kMin);
  EXPECT_EQ(mulDivI64Portable(5, -7, 0), kMin);

  EXPECT_EQ(mulDivI64(0, 7, 0), 0);
  EXPECT_EQ(mulDivI64Portable(0, 7, 0), 0);
  EXPECT_EQ(mulDivI64(5, 0, 0), 0);
  EXPECT_EQ(mulDivI64Portable(5, 0, 0), 0);
  EXPECT_EQ(mulDivI64(0, 0, 0), 0);
  EXPECT_EQ(mulDivI64Portable(0, 0, 0), 0);
}

// The software path's overflow guard, at the exact high word it trips on.
//
// The shift-subtract below the guard only ever records quotient bits under
// 64, so it silently answers 0 for a quotient that needs bit 64 -- the guard
// is what keeps that from being returned as a price. It reads `hi >= ud`, and
// hi == ud is precisely a quotient of 2^64: loosen it to `hi > ud` and a
// saturated INT64_MAX becomes a plausible-looking zero. Nothing above reaches
// this threshold; the products there are either far under it or far past it.
TEST(FixedPointMulDiv, TheHighWordGuardTripsWhenItReachesTheDivisor)
{
  // 6 * 2^32 * 2^32 = 6 * 2^64, divided by 6: hi == ud exactly.
  EXPECT_EQ(mulDivI64Portable(6LL << 32, 1LL << 32, 6), kMax);
  EXPECT_EQ(mulDivI64Portable(-(6LL << 32), 1LL << 32, 6), kMin);
  EXPECT_EQ(mulDivI64Portable(6LL << 32, 1LL << 32, 6), mulDivI64(6LL << 32, 1LL << 32, 6));

  // And under the guard, where the shift-subtract is the one that answers:
  // 60000.12345678 * 60000 carries a high word of ~1.95e6 against a divisor
  // of 1e8, so it goes through the divide rather than the saturation.
  EXPECT_EQ(mulDivI64Portable(6'000'012'345'678LL, 6'000'000'000'000LL, 100'000'000LL),
            360'000'740'740'680'000LL);
}
#endif

// Numbers that may be past the range without anything being wrong. These stop at
// the end of it in checked builds too.

TEST(FixedPointSaturation, AQuotientFitsBelowTwoToThe63)
{
  constexpr int64_t k2To62 = int64_t{1} << 62;

  EXPECT_TRUE(mulDivFitsI64(kMax, 1, 1));
  EXPECT_TRUE(mulDivFitsI64(kMax, -1, 1));
  EXPECT_TRUE(mulDivFitsI64(kMax, 1, -1));
  EXPECT_TRUE(mulDivFitsI64(kMax, kMax, kMax));
  EXPECT_FALSE(mulDivFitsI64(k2To62, 2, 1));
  EXPECT_FALSE(mulDivFitsI64(k2To62, -2, 1));
  EXPECT_FALSE(mulDivFitsI64(k2To62, 2, -1));
  EXPECT_FALSE(mulDivFitsI64(kMax, kMax, 1));

  EXPECT_TRUE(mulDivFitsI64(kMax, 7, 7));
  EXPECT_FALSE(mulDivFitsI64(k2To62, 14, 7));
  // With n for 2^63 - 1, n x n / (n - 1) is a little over n + 1.
  EXPECT_FALSE(mulDivFitsI64(kMax, kMax, kMax - 1));

  // (2^32 - 1)(2^32 + 1) is 2^64 - 1, half of which is 0.5 below 2^63.
  EXPECT_TRUE(mulDivFitsI64((int64_t{1} << 32) - 1, (int64_t{1} << 32) + 1, 2));
  EXPECT_FALSE(mulDivFitsI64(int64_t{1} << 32, int64_t{1} << 32, 2));
}

TEST(FixedPointSaturation, AQuotientFitsWithTheLowestNumberOrZero)
{
  EXPECT_FALSE(mulDivFitsI64(kMin, -1, 1));
  EXPECT_FALSE(mulDivFitsI64(kMin, 1, -1));
  EXPECT_FALSE(mulDivFitsI64(kMin, kMin, 1));
  EXPECT_FALSE(mulDivFitsI64(kMin, kMin, kMin));
  EXPECT_TRUE(mulDivFitsI64(kMin, 1, 2));
  EXPECT_TRUE(mulDivFitsI64(kMin, kMax, kMin));
  EXPECT_TRUE(mulDivFitsI64(kMax, kMax, kMin));
  EXPECT_TRUE(mulDivFitsI64(1, 1, kMin));

  for (const int64_t d : {int64_t{1}, int64_t{-1}, kMax, kMin})
  {
    EXPECT_TRUE(mulDivFitsI64(0, kMin, d));
    EXPECT_TRUE(mulDivFitsI64(kMax, 0, d));
    EXPECT_EQ(mulDivSaturatedI64(0, kMin, d), 0);
    EXPECT_EQ(mulDivSaturatedI64(kMax, 0, d), 0);
  }
}

TEST(FixedPointSaturation, AQuotientStopsAtTheEndOfItsSign)
{
  constexpr int64_t k2To62 = int64_t{1} << 62;

  EXPECT_EQ(mulDivSaturatedI64(kMax, 1, 1), kMax);
  EXPECT_EQ(mulDivSaturatedI64(kMax, -1, 1), kMin + 1);
  EXPECT_EQ(mulDivSaturatedI64(kMax, 1, -1), kMin + 1);
  EXPECT_EQ(mulDivSaturatedI64(k2To62, 2, 1), kMax);
  EXPECT_EQ(mulDivSaturatedI64(-k2To62, -2, 1), kMax);
  EXPECT_EQ(mulDivSaturatedI64(-k2To62, 2, -1), kMax);
  EXPECT_EQ(mulDivSaturatedI64(k2To62, -2, -1), kMax);
  // -2^63 is a number of its own, and what is below it becomes it.
  EXPECT_EQ(mulDivSaturatedI64(k2To62, -2, 1), kMin);
  EXPECT_EQ(mulDivSaturatedI64(k2To62, 2, -1), kMin);
  EXPECT_EQ(mulDivSaturatedI64(-k2To62, -2, -1), kMin);
  EXPECT_EQ(mulDivSaturatedI64(k2To62, -3, 1), kMin);

  EXPECT_EQ(mulDivSaturatedI64(kMin, 1, 1), kMin);
  EXPECT_EQ(mulDivSaturatedI64(kMin, -1, 1), kMax);
  EXPECT_EQ(mulDivSaturatedI64(kMin, 1, -1), kMax);
  EXPECT_EQ(mulDivSaturatedI64(kMin, kMin, 1), kMax);
  EXPECT_EQ(mulDivSaturatedI64(kMin, kMin, -1), kMin);
  EXPECT_EQ(mulDivSaturatedI64(kMin, kMin, kMin), kMin);
  EXPECT_EQ(mulDivSaturatedI64(kMin, kMax, kMin), kMax);
  EXPECT_EQ(mulDivSaturatedI64(kMin, 1, 2), -k2To62);
}

// The first divisor is the scale, which has a way of its own.
TEST(FixedPointSaturation, AQuotientIsGivenOnlyWhenItFits)
{
  constexpr int64_t k2To62 = int64_t{1} << 62;
  constexpr int64_t untouched = 4242;

  for (const int64_t size : {int64_t{100'000'000}, int64_t{100'000'001}, int64_t{7}})
  {
    for (const int64_t d : {size, -size})
    {
      const auto gives = [&](int64_t a, int64_t b, int64_t expected)
      {
        SCOPED_TRACE(::testing::Message() << a << " * " << b << " / " << d);
        int64_t result = untouched;
        EXPECT_TRUE(mulDivFitsI64(a, b, d));
        EXPECT_TRUE(mulDivIfFitsI64(a, b, d, result));
        EXPECT_EQ(result, expected);
        EXPECT_EQ(result, mulDivI64(a, b, d));
      };
      const auto refuses = [&](int64_t a, int64_t b)
      {
        SCOPED_TRACE(::testing::Message() << a << " * " << b << " / " << d);
        int64_t result = untouched;
        EXPECT_FALSE(mulDivFitsI64(a, b, d));
        EXPECT_FALSE(mulDivIfFitsI64(a, b, d, result));
        EXPECT_EQ(result, untouched);
      };

      for (const int64_t signOfA : {1, -1})
      {
        for (const int64_t signOfB : {1, -1})
        {
          const int64_t sign = signOfA * signOfB * (d > 0 ? 1 : -1);
          gives(signOfA * kMax, signOfB * size, sign * kMax);
          gives(signOfA * (k2To62 - 1), signOfB * 2 * size, sign * (kMax - 1));
          refuses(signOfA * k2To62, signOfB * 2 * size);  // 2^63
          refuses(signOfA * kMax, signOfB * (size + 1));
          refuses(signOfA * kMax, signOfB * kMax);
        }
      }

      gives(kMin, 0, 0);
      gives(0, kMin, 0);
      gives(kMax, 0, 0);
      gives(0, kMax, 0);
      gives(0, 0, 0);
      gives(kMin, 1, kMin / d);
      gives(1, kMin, kMin / d);
      refuses(kMin, size);
      refuses(size, kMin);
      refuses(kMin, -size);
      refuses(kMin, kMin);
      refuses(kMin, kMax);
    }
  }
}

TEST(FixedPointSaturation, AQuotientMayReplaceItsFirstFactor)
{
  for (const int64_t d : {int64_t{100'000'000}, int64_t{7}})
  {
    SCOPED_TRACE(d);
    int64_t number = -6'000'000'000'021;
    const int64_t factor = d + d / 2;
    const int64_t expected = mulDivI64(number, factor, d);
    EXPECT_TRUE(mulDivIfFitsI64(number, factor, d, number));
    EXPECT_EQ(number, expected);

    number = kMax;
    EXPECT_FALSE(mulDivIfFitsI64(number, d + 1, d, number));
    EXPECT_EQ(number, kMax);
  }
}

TEST(FixedPointSaturation, ASumFitsUpToBothEnds)
{
  EXPECT_TRUE(addFitsI64(kMax - 1, 1));
  EXPECT_TRUE(addFitsI64(1, kMax - 1));
  EXPECT_FALSE(addFitsI64(kMax, 1));
  EXPECT_FALSE(addFitsI64(1, kMax));
  EXPECT_FALSE(addFitsI64(kMax - 1, 2));
  EXPECT_FALSE(addFitsI64(kMax, kMax));

  EXPECT_TRUE(addFitsI64(kMin + 1, -1));
  EXPECT_TRUE(addFitsI64(-1, kMin + 1));
  EXPECT_FALSE(addFitsI64(kMin, -1));
  EXPECT_FALSE(addFitsI64(-1, kMin));
  EXPECT_FALSE(addFitsI64(kMin + 1, -2));
  EXPECT_FALSE(addFitsI64(kMin, kMin));

  for (const int64_t end : {kMax, kMin})
  {
    EXPECT_TRUE(addFitsI64(end, 0));
    EXPECT_TRUE(addFitsI64(0, end));
  }
  EXPECT_TRUE(addFitsI64(0, 0));
  EXPECT_TRUE(addFitsI64(kMax, -1));
  EXPECT_TRUE(addFitsI64(kMin, 1));
  EXPECT_TRUE(addFitsI64(kMax, kMin));
  EXPECT_TRUE(addFitsI64(kMin, kMax));
}

TEST(FixedPointSaturation, ADifferenceFitsUpToBothEnds)
{
  EXPECT_TRUE(subFitsI64(kMax - 1, -1));
  EXPECT_TRUE(subFitsI64(0, -kMax));
  EXPECT_FALSE(subFitsI64(kMax, -1));
  EXPECT_FALSE(subFitsI64(1, -kMax));
  EXPECT_FALSE(subFitsI64(kMax - 1, -2));

  EXPECT_TRUE(subFitsI64(kMin + 1, 1));
  EXPECT_TRUE(subFitsI64(-1, kMax));
  EXPECT_FALSE(subFitsI64(kMin, 1));
  EXPECT_FALSE(subFitsI64(-2, kMax));
  EXPECT_FALSE(subFitsI64(kMin + 1, 2));
  EXPECT_FALSE(subFitsI64(kMin, kMax));

  // The lowest number has no opposite: -1 is the largest one it can be taken from.
  EXPECT_TRUE(subFitsI64(-1, kMin));
  EXPECT_FALSE(subFitsI64(0, kMin));
  EXPECT_FALSE(subFitsI64(kMax, kMin));

  for (const int64_t end : {kMax, kMin})
  {
    EXPECT_TRUE(subFitsI64(end, 0));
    EXPECT_TRUE(subFitsI64(end, end));
  }
  EXPECT_TRUE(subFitsI64(0, 0));
  EXPECT_TRUE(subFitsI64(0, kMax));
  EXPECT_TRUE(subFitsI64(kMax, 1));
  EXPECT_TRUE(subFitsI64(kMin, -1));
}

TEST(FixedPointSaturation, TheLastSumAndDifferenceThatFitAreNextToTheFirstThatDoNot)
{
  std::mt19937_64 rng(1);
  for (int step = 0; step < 10'000; ++step)
  {
    const auto b = static_cast<int64_t>((rng() >> (1 + rng() % 63)) | 1);
    ASSERT_TRUE(addFitsI64(kMax - b, b)) << b;
    ASSERT_FALSE(addFitsI64(kMax - b + 1, b)) << b;
    ASSERT_TRUE(addFitsI64(kMin + b, -b)) << b;
    ASSERT_FALSE(addFitsI64(kMin + b - 1, -b)) << b;
    ASSERT_TRUE(subFitsI64(kMax - b, -b)) << b;
    ASSERT_FALSE(subFitsI64(kMax - b + 1, -b)) << b;
    ASSERT_TRUE(subFitsI64(kMin + b, b)) << b;
    ASSERT_FALSE(subFitsI64(kMin + b - 1, b)) << b;
  }
}

// A zero divisor is a mistake here as well, and is answered as mulDivI64 does.
#if LRVX_SCALE_CHECKS
TEST(FixedPointSaturationDeathTest, AZeroDivisorTrapsWhenChecksAreOn)
{
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  EXPECT_DEATH({ (void)mulDivSaturatedI64(5, 7, 0); }, "division by zero");
  EXPECT_DEATH({ (void)mulDivSaturatedI64(-5, 7, 0); }, "division by zero");
  EXPECT_DEATH({ (void)mulDivSaturatedI64(0, 7, 0); }, "division by zero");
}
#else
TEST(FixedPointSaturation, AZeroDivisorIsCountedAndAnsweredWithTheSignOfTheProduct)
{
  struct Case
  {
    int64_t a;
    int64_t b;
    int64_t answer;
  };
  const Case cases[] = {{5, 7, kMax}, {-5, -7, kMax}, {-5, 7, kMin}, {5, -7, kMin}, {0, 7, 0}, {5, 0, 0}, {0, -7, 0}, {0, 0, 0}};
  for (const Case& c : cases)
  {
    SCOPED_TRACE(::testing::Message() << c.a << " * " << c.b);
    resetFixedPointDivisionsByZero();
    EXPECT_EQ(mulDivSaturatedI64(c.a, c.b, 0), c.answer);
    EXPECT_EQ(fixedPointDivisionsByZero(), 1u);
    EXPECT_EQ(mulDivI64(c.a, c.b, 0), c.answer);
  }
  resetFixedPointDivisionsByZero();
}
#endif

static_assert(mulDivI64(50'000'000, 6'000'000'000'000, 100'000'000) == 3'000'000'000'000);
static_assert(mulDivI64(-199'999'999, 1, 100'000'000) == -1);
static_assert(mulDivI64(-7, 1, 2) == -3);
static_assert(mulDivI64(kMin, 100'000'000, 100'000'000) == kMin);
static_assert(mulDivI64(kMax, kMax, kMax) == kMax);

#if defined(__SIZEOF_INT128__)

namespace
{
constexpr int64_t kScale = 100'000'000;

// Whether mulDivI64 answers what a 128-bit division does, held at the int64
// boundary. A checked build stops at a quotient past the boundary, so there such
// a triple is left out.
::testing::AssertionResult dividesPlainly(int64_t a, int64_t b, int64_t d)
{
  const __int128_t quotient = static_cast<__int128_t>(a) * b / d;
  const bool fits = quotient >= kMin && quotient <= kMax;
  if (!fits && LRVX_SCALE_CHECKS)
  {
    return ::testing::AssertionSuccess();
  }
  const int64_t expected = fits ? static_cast<int64_t>(quotient) : (quotient < 0 ? kMin : kMax);
  const int64_t answer = mulDivI64(a, b, d);
  if (answer == expected)
  {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << a << " * " << b << " / " << d << " is " << expected << ", not " << answer;
}

// The same for the four signs of the product.
::testing::AssertionResult dividesPlainlyWithAnySigns(int64_t a, int64_t b, int64_t d)
{
  for (const auto& [x, y] : {std::pair{a, b}, {-a, b}, {a, -b}, {-a, -b}})
  {
    if (auto result = dividesPlainly(x, y, d); !result)
    {
      return result;
    }
  }
  return ::testing::AssertionSuccess();
}

// Any number of bits is as likely as any other, and so is either sign.
int64_t ofAnyMagnitude(std::mt19937_64& rng)
{
  const uint64_t magnitude = rng() >> (rng() % 64);
  return static_cast<int64_t>(rng() % 2 == 0 ? magnitude : uint64_t{0} - magnitude);
}

// The x below `modulus` with a * x = 1 modulo it, for an `a` that has one.
int64_t inverseModulo(int64_t a, int64_t modulus)
{
  int64_t r = modulus;
  int64_t rNext = a % modulus;
  int64_t x = 0;
  int64_t xNext = 1;
  while (rNext != 0)
  {
    const int64_t times = r / rNext;
    r = std::exchange(rNext, r - times * rNext);
    x = std::exchange(xNext, x - times * xNext);
  }
  return x < 0 ? x + modulus : x;
}
}  // namespace

TEST(FixedPointMulDivQuickWays, RandomTriplesOfEveryMagnitude)
{
  for (uint64_t seed = 1; seed <= 4; ++seed)
  {
    std::mt19937_64 rng(seed);
    for (int step = 0; step < 200'000; ++step)
    {
      const int64_t a = ofAnyMagnitude(rng);
      const int64_t b = ofAnyMagnitude(rng);
      const int64_t d = step % 2 == 0 ? kScale : ofAnyMagnitude(rng);
      if (d != 0)
      {
        ASSERT_TRUE(dividesPlainly(a, b, d)) << "seed " << seed << ", step " << step;
      }
    }
  }
}

TEST(FixedPointMulDivQuickWays, ProductsNextToAMultipleOfTheScale)
{
  for (uint64_t seed = 1; seed <= 4; ++seed)
  {
    std::mt19937_64 rng(seed);
    for (int step = 0; step < 50'000; ++step)
    {
      // A number that shares no factor with the scale, so that some multiplier
      // below the scale gives the product any remainder that is asked for.
      int64_t a = static_cast<int64_t>(rng() >> (1 + rng() % 63)) | 1;
      a -= a % 5 == 0 ? 2 : 0;
      const int64_t remainder = std::array<int64_t, 3>{kScale - 1, 0, 1}[rng() % 3];
      const int64_t least = static_cast<int64_t>(static_cast<__int128_t>(inverseModulo(a, kScale)) *
                                                 remainder % kScale);
      const int64_t more = static_cast<int64_t>(rng() >> (28 + rng() % 36));
      const int64_t b = least + more * kScale;
      ASSERT_TRUE(static_cast<__int128_t>(a) * b % kScale == remainder);
      ASSERT_TRUE(dividesPlainlyWithAnySigns(a, b, kScale))
          << "seed " << seed << ", step " << step << ", remainder " << remainder;
    }
  }
}

TEST(FixedPointMulDivQuickWays, ProductsNextToAMultipleOfAnotherDivisor)
{
  for (const int64_t d : {int64_t{1}, int64_t{2}, int64_t{3}, int64_t{10'000}, kScale - 1, kScale + 1,
                          int64_t{1} << 32, int64_t{1'000'000'007}, kMax})
  {
    for (const int64_t times : {int64_t{0}, int64_t{1}, int64_t{2}, kMax / d - 1, kMax / d})
    {
      for (const int64_t beside : {-1, 0, 1})
      {
        const __int128_t product = static_cast<__int128_t>(times) * d + beside;
        if (product < 0 || product > kMax)
        {
          continue;
        }
        EXPECT_TRUE(dividesPlainlyWithAnySigns(static_cast<int64_t>(product), 1, d));
        EXPECT_TRUE(dividesPlainlyWithAnySigns(static_cast<int64_t>(product), 1, -d));
      }
    }
    // The same beside a multiple that is far past 64 bits for the larger ones.
    EXPECT_TRUE(dividesPlainlyWithAnySigns(d - 1, d < kMax ? d + 1 : d, d));
    EXPECT_TRUE(dividesPlainlyWithAnySigns(d, d, d));
    EXPECT_TRUE(dividesPlainlyWithAnySigns(d - 1, d - 1, d));
  }
}

// 2^63 times the scale is the first product whose quotient has no place on the
// positive side, and the last one that has on the negative side.
TEST(FixedPointMulDivQuickWays, ProductsNextToTheLargestTheScaleCanDivide)
{
  const __int128_t limit = static_cast<__int128_t>(kScale) << 63;
  for (int power = 28; power < 63; ++power)
  {
    const int64_t a = int64_t{1} << power;
    const int64_t b = static_cast<int64_t>(limit >> power);
    ASSERT_TRUE(static_cast<__int128_t>(a) * b == limit);
    for (const int64_t beside : {-1, 0, 1})
    {
      EXPECT_TRUE(dividesPlainlyWithAnySigns(a, b + beside, kScale));
      EXPECT_TRUE(dividesPlainlyWithAnySigns(a + beside, b, kScale));
    }
  }

  std::mt19937_64 rng(1);
  for (int step = 0; step < 100'000; ++step)
  {
    const int64_t a = static_cast<int64_t>((rng() >> (1 + rng() % 35)) | (uint64_t{1} << 28));
    const auto b = static_cast<int64_t>(limit / a);
    ASSERT_TRUE(dividesPlainlyWithAnySigns(a, b, kScale)) << "seed 1, step " << step;
    ASSERT_TRUE(dividesPlainlyWithAnySigns(a, b + 1, kScale)) << "seed 1, step " << step;
  }
}

TEST(FixedPointMulDivQuickWays, ProductsNextToThePowersOfTwoOfAWord)
{
  const __int128_t one = 1;
  const std::pair<int64_t, __int128_t> productsByAFactor[] = {
      {337, (one << 63) - 1},
      {int64_t{1} << 31, one << 63},
      {5419, (one << 63) + 1},
      {65537, (one << 64) - 1},
      {int64_t{1} << 40, one << 64},
      {274'177, (one << 64) + 1},
      {641, (one << 64) * 5 - 5},
  };
  for (const auto& [a, product] : productsByAFactor)
  {
    ASSERT_TRUE(product % a == 0);
    const auto b = static_cast<int64_t>(product / a);
    for (const int64_t d : {int64_t{1}, int64_t{2}, int64_t{3}, int64_t{7}, kScale - 1, kScale,
                            kScale + 1, kMax})
    {
      EXPECT_TRUE(dividesPlainlyWithAnySigns(a, b, d));
      EXPECT_TRUE(dividesPlainlyWithAnySigns(a, b, -d));
    }
    EXPECT_TRUE(dividesPlainlyWithAnySigns(a, b, kMin));
  }
}

TEST(FixedPointMulDivQuickWays, EveryTripleOfTheOutermostValues)
{
  std::vector<int64_t> values{0, kMin, kMin + 1, kMax};
  for (const int64_t v : {int64_t{1}, int64_t{2}, kScale - 1, kScale, kScale + 1, int64_t{1} << 31,
                          int64_t{1} << 32, int64_t{1} << 62, kMax - 1})
  {
    values.push_back(v);
    values.push_back(-v);
  }
  for (const int64_t a : values)
  {
    for (const int64_t b : values)
    {
      for (const int64_t d : values)
      {
        if (d != 0)
        {
          EXPECT_TRUE(dividesPlainly(a, b, d));
        }
      }
    }
  }
}

#endif  // __SIZEOF_INT128__

#if LRVX_HAS_NATIVE_INT128

TEST(FixedPointSaturation, RandomNumbersOfEveryMagnitudeAgreeWithAWideDivision)
{
  int past = 0;
  for (uint64_t seed = 1; seed <= 4; ++seed)
  {
    std::mt19937_64 rng(seed);
    for (int step = 0; step < 200'000; ++step)
    {
      const int64_t a = ofAnyMagnitude(rng);
      const int64_t b = ofAnyMagnitude(rng);
      const int64_t d = step % 2 == 0 ? kScale : ofAnyMagnitude(rng);
      const __int128_t sum = static_cast<__int128_t>(a) + b;
      ASSERT_EQ(addFitsI64(a, b), sum >= kMin && sum <= kMax) << a << " + " << b;
      const __int128_t difference = static_cast<__int128_t>(a) - b;
      ASSERT_EQ(subFitsI64(a, b), difference >= kMin && difference <= kMax) << a << " - " << b;
      if (d == 0)
      {
        continue;
      }
      const __int128_t quotient = static_cast<__int128_t>(a) * b / d;
      // -2^63 counts as past the end, which it is saturated to anyway.
      const bool fits = quotient > kMin && quotient <= kMax;
      past += fits ? 0 : 1;
      ASSERT_EQ(mulDivFitsI64(a, b, d), fits) << a << " * " << b << " / " << d;
      ASSERT_EQ(mulDivSaturatedI64(a, b, d),
                static_cast<int64_t>(std::clamp<__int128_t>(quotient, kMin, kMax)))
          << a << " * " << b << " / " << d;
      if (fits)
      {
        ASSERT_EQ(mulDivSaturatedI64(a, b, d), mulDivI64(a, b, d))
            << a << " * " << b << " / " << d;
      }
    }
  }
  EXPECT_GT(past, 100'000);
}

// The two products on either side of 2^63 x d, which a random one never hits.
TEST(FixedPointSaturation, ProductsNextToTheEndOfTheRangeAgreeWithAWideDivision)
{
  std::mt19937_64 rng(1);
  for (int step = 0; step < 100'000; ++step)
  {
    const auto d = static_cast<int64_t>((rng() >> (1 + rng() % 62)) | 1);
    const __int128_t limit = static_cast<__int128_t>(d) << 63;
    // At least d + 1, so that the other factor is an int64.
    const int64_t a = d + 1 + static_cast<int64_t>(rng() % static_cast<uint64_t>(kMax - d));
    const auto below = static_cast<int64_t>((limit - 1) / a);
    for (const int64_t sign : {1, -1})
    {
      ASSERT_TRUE(mulDivFitsI64(a, sign * below, d)) << a << " * " << below << " / " << d;
      ASSERT_EQ(mulDivSaturatedI64(a, sign * below, d),
                static_cast<int64_t>(static_cast<__int128_t>(a) * sign * below / d));
      ASSERT_FALSE(mulDivFitsI64(a, sign * (below + 1), d))
          << a << " * " << below + 1 << " / " << d;
      ASSERT_EQ(mulDivSaturatedI64(a, sign * (below + 1), d), sign > 0 ? kMax : kMin);
      ASSERT_EQ(mulDivSaturatedI64(a, sign * (below + 1), -d), sign > 0 ? kMin : kMax);
    }
  }
}

TEST(FixedPointSaturation, AQuotientThatIsGivenAgreesWithAWideDivision)
{
  constexpr int64_t untouched = 4242;
  const auto agrees = [](int64_t a, int64_t b, int64_t d)
  {
    const __int128_t quotient = static_cast<__int128_t>(a) * b / d;
    // -2^63 counts as past the end.
    const bool fits = quotient > kMin && quotient <= kMax;
    int64_t result = untouched;
    return mulDivIfFitsI64(a, b, d, result) == fits && mulDivFitsI64(a, b, d) == fits &&
           result == (fits ? static_cast<int64_t>(quotient) : untouched) &&
           (!fits || result == mulDivI64(a, b, d));
  };
  for (const int64_t d : {kScale, int64_t{1'000'000'007}, int64_t{-10'000}})
  {
    const __int128_t limit = static_cast<__int128_t>(d < 0 ? -d : d) << 63;
    std::mt19937_64 rng(1);
    for (int step = 0; step < 200'000; ++step)
    {
      const int64_t a = ofAnyMagnitude(rng);
      const int64_t b = ofAnyMagnitude(rng);
      ASSERT_TRUE(agrees(a, b, d)) << a << " * " << b << " / " << d;

      // The two products on either side of 2^63 x d.
      const auto large = static_cast<int64_t>((rng() >> (1 + rng() % 30)) | (uint64_t{1} << 32));
      const auto below = static_cast<int64_t>((limit - 1) / large);
      for (const int64_t other : {below, below + 1, -below, -below - 1})
      {
        ASSERT_TRUE(agrees(large, other, d)) << large << " * " << other << " / " << d;
        ASSERT_TRUE(agrees(-large, other, d)) << -large << " * " << other << " / " << d;
      }
    }
  }
}

#endif  // LRVX_HAS_NATIVE_INT128

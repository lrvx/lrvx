/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// lrvx/util/c_locale_number.h reads and writes a double with a dot whatever
// the locale of the process. Under a comma locale std::stod read "101.75" as
// 101 and snprintf wrote 0.5 as "0,5"; every reader of CSVs, tapes, the symbol
// file and the venue requests now goes through these. They accept what strtod
// accepts in the "C" locale (white space, a sign, an exponent) and refuse what
// it refuses.

#include "lrvx/testing/comma_locale.h"
#include "lrvx/util/c_locale_number.h"

#include <gtest/gtest.h>

#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <locale>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using lrvx::testing::ScopedCommaLocale;
using lrvx::util::formatDouble;
using lrvx::util::formatDoubleG;
using lrvx::util::stodC;
using lrvx::util::strtodC;

namespace
{

// The cases every test below runs, under the default and the comma locale.
void expectReadsLikeTheCLocale()
{
  EXPECT_EQ(stodC("101.75"), 101.75);
  EXPECT_EQ(stodC("0.0001"), 0.0001);
  EXPECT_EQ(stodC("-1.5"), -1.5);
  EXPECT_EQ(stodC(" 100.5"), 100.5);
  EXPECT_EQ(stodC("\t100.5"), 100.5);
  EXPECT_EQ(stodC("+100.5"), 100.5);
  EXPECT_EQ(stodC("1.005e2"), 100.5);
  EXPECT_EQ(stodC("1E-3"), 0.001);
  EXPECT_EQ(stodC("42"), 42.0);
  EXPECT_EQ(stodC(".5"), 0.5);
  EXPECT_TRUE(std::isinf(stodC("inf")));
  EXPECT_TRUE(std::isnan(stodC("nan")));

  // Like std::stod, a number followed by other text reads the number.
  std::size_t idx = 0;
  EXPECT_EQ(stodC("100.5\r", &idx), 100.5);
  EXPECT_EQ(idx, 5u);
  EXPECT_EQ(stodC("2.5,3", &idx), 2.5);
  EXPECT_EQ(idx, 3u);

  EXPECT_THROW(stodC(""), std::invalid_argument);
  EXPECT_THROW(stodC("abc"), std::invalid_argument);
  EXPECT_THROW(stodC("+"), std::invalid_argument);
  EXPECT_THROW(stodC("  "), std::invalid_argument);
  EXPECT_THROW(stodC("1e999"), std::out_of_range);

  char* end = nullptr;
  const char* text = "101.75 rest";
  EXPECT_EQ(strtodC(text, &end), 101.75);
  EXPECT_EQ(end, text + 6);
  const char* bad = "x1";
  EXPECT_EQ(strtodC(bad, &end), 0.0);
  EXPECT_EQ(end, bad);
}

}  // namespace

TEST(CLocaleNumber, ReadsUnderTheDefaultLocale) { expectReadsLikeTheCLocale(); }

TEST(CLocaleNumber, ReadsTheSameUnderACommaLocale)
{
  ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  // The locale is really in effect: plain strtod stops at the dot.
  EXPECT_EQ(std::strtod("101.75", nullptr), 101.0);
  expectReadsLikeTheCLocale();
  // A comma is not a decimal separator here either.
  std::size_t idx = 0;
  EXPECT_EQ(stodC("101,75", &idx), 101.0);
  EXPECT_EQ(idx, 3u);
}

TEST(CLocaleNumber, StodCLeavesErrnoAsItWas)
{
  // ERANGE, so a stodC that read the caller's errno instead of clearing it
  // first would take this good number for one out of range.
  errno = ERANGE;
  EXPECT_EQ(stodC("1.5"), 1.5);
  EXPECT_EQ(errno, ERANGE);
  EXPECT_THROW(stodC("1e999"), std::out_of_range);
  EXPECT_EQ(errno, ERANGE);
  errno = 0;
}

TEST(CLocaleNumber, StrtodCSetsErangeLikeStrtod)
{
  errno = 0;
  EXPECT_TRUE(std::isinf(strtodC("1e999", nullptr)));
  EXPECT_EQ(errno, ERANGE);
  errno = 0;
}

TEST(CLocaleNumber, WritesLikeSnprintfInTheCLocale)
{
  const std::vector<double> values = {0.5, 1.0, -2.25, 0.0001, 1e-7, 123456789.0,
                                      1e21, 0.1, 3.0e-300, 100.0, 0.30000000000000004,
                                      -0.0, 12.5e6, 1.0 / 3.0};
  for (double v : values)
  {
    for (int precision : {10, 17})
    {
      char buf[64];
      std::snprintf(buf, sizeof buf, "%.*g", precision, v);
      EXPECT_EQ(formatDoubleG(v, precision), std::string(buf)) << v << " at " << precision;
    }
  }
}

TEST(CLocaleNumber, WritesADotUnderACommaLocale)
{
  ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.10g", 0.5);
  EXPECT_EQ(std::string(buf), "0,5");  // what the symbol file used to get
  EXPECT_EQ(formatDoubleG(0.5, 10), "0.5");
  EXPECT_EQ(formatDoubleG(0.0001, 10), "0.0001");
  EXPECT_EQ(formatDoubleG(1.0 / 3.0, 17), "0.33333333333333331");
  EXPECT_EQ(stodC(formatDoubleG(1.0 / 3.0, 17)), 1.0 / 3.0);
}

namespace
{

// The bits, not the value: 0.0 == -0.0.
void expectReadsBack(double v)
{
  const std::string text = formatDouble(v);
  ASSERT_EQ(text.find_first_not_of("-.0123456789"), std::string::npos) << text;
  ASSERT_EQ(std::bit_cast<uint64_t>(strtodC(text.c_str(), nullptr)), std::bit_cast<uint64_t>(v))
      << text;
}

// "%.*f" with the fewest decimals that still read back as `v`.
std::string shortestFixed(double v)
{
  char buf[400];
  for (int decimals = 0; decimals < 340; ++decimals)
  {
    std::snprintf(buf, sizeof buf, "%.*f", decimals, v);
    if (strtodC(buf, nullptr) == v)
    {
      break;
    }
  }
  return buf;
}

}  // namespace

TEST(CLocaleNumber, FormatDoubleWritesTheShortestPlainDecimal)
{
  EXPECT_EQ(formatDouble(0.0), "0");
  EXPECT_EQ(formatDouble(-0.0), "-0");
  EXPECT_EQ(formatDouble(1.0), "1");
  EXPECT_EQ(formatDouble(100000.0), "100000");
  EXPECT_EQ(formatDouble(100000.37), "100000.37");
  EXPECT_EQ(formatDouble(-1234567.125), "-1234567.125");
  EXPECT_EQ(formatDouble(0.1), "0.1");
  EXPECT_EQ(formatDouble(0.1 + 0.2), "0.30000000000000004");
  EXPECT_EQ(formatDouble(1.0 / 3.0), "0.3333333333333333");
  EXPECT_EQ(formatDouble(1e-7), "0.0000001");
  EXPECT_EQ(formatDouble(-2.5e-10), "-0.00000000025");
  EXPECT_EQ(formatDouble(9007199254740993.0), "9007199254740992");
  EXPECT_EQ(formatDouble(1e22), "10000000000000000000000");

  std::mt19937_64 rng(11);
  std::uniform_real_distribution<double> mantissa(-10.0, 10.0);
  for (int i = 0; i < 20000; ++i)
  {
    const double v = mantissa(rng) * std::pow(10.0, static_cast<int>(rng() % 32) - 12);
    ASSERT_EQ(formatDouble(v), shortestFixed(v));
  }
}

TEST(CLocaleNumber, FormatDoubleReadsBackExactly)
{
  using Limits = std::numeric_limits<double>;
  for (double v : {0.0, -0.0, 0.1 + 0.2, 1e22, 1e23, 1e-7, 9007199254740992.0, Limits::max(),
                   Limits::lowest(), Limits::min(), Limits::denorm_min(), -Limits::denorm_min(),
                   Limits::epsilon(), std::nextafter(1.0, 2.0), std::nextafter(100000.0, 0.0)})
  {
    expectReadsBack(v);
  }

  std::mt19937_64 rng(13);
  int finite = 0;
  for (int i = 0; i < 200000; ++i)
  {
    const double v = std::bit_cast<double>(rng());
    if (std::isfinite(v))
    {
      ++finite;
      ASSERT_NO_FATAL_FAILURE(expectReadsBack(v));
    }
  }
  EXPECT_GT(finite, 190000);
}

// The longest text a double has: a sign, "0." and 324 decimals.
TEST(CLocaleNumber, FormatDoubleHasRoomForTheLongestNumber)
{
  const double v = -std::numeric_limits<double>::min();
  EXPECT_EQ(formatDouble(v).size(), 327u);
  expectReadsBack(v);
  EXPECT_EQ(formatDouble(std::numeric_limits<double>::lowest()).size(), 310u);
}

TEST(CLocaleNumber, FormatDoubleOfInfinityAndNanReadsBackAsSuch)
{
  const double inf = std::numeric_limits<double>::infinity();
  EXPECT_EQ(strtodC(formatDouble(inf).c_str(), nullptr), inf);
  EXPECT_EQ(strtodC(formatDouble(-inf).c_str(), nullptr), -inf);
  EXPECT_TRUE(std::isnan(
      strtodC(formatDouble(std::numeric_limits<double>::quiet_NaN()).c_str(), nullptr)));
}

TEST(CLocaleNumber, FormatDoubleIgnoresTheCLocaleAndTheGlobalLocale)
{
  struct CommaDecimal : std::numpunct<char>
  {
    char do_decimal_point() const override { return ','; }
    char do_thousands_sep() const override { return '.'; }
    std::string do_grouping() const override { return "\3"; }
  };
  const std::locale prev =
      std::locale::global(std::locale(std::locale::classic(), new CommaDecimal));
  const std::string underFacet = formatDouble(1234567.25);
  std::locale::global(prev);
  EXPECT_EQ(underFacet, "1234567.25");

  ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  EXPECT_EQ(formatDouble(1234567.25), "1234567.25");
}

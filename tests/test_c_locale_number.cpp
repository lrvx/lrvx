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

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using lrvx::testing::ScopedCommaLocale;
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

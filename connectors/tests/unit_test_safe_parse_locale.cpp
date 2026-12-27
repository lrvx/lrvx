/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// safeParseDouble under a comma locale. Its branch for macOS and libc++ used
// strtod, which under setlocale(LC_ALL, "") for a German or French user stops
// at the dot, so the whole-text check refused "101.75". Both branches now
// read a dot whatever the locale and refuse what they refused before.

#include <lrvx-connectors/util/safe_parse.h>
#include <lrvx/testing/comma_locale.h>

#include <gtest/gtest.h>

using lrvx::util::safeParseDouble;

namespace
{

void expectSafeParse()
{
  EXPECT_EQ(safeParseDouble("101.75"), 101.75);
  EXPECT_EQ(safeParseDouble("-0.0001"), -0.0001);
  EXPECT_EQ(safeParseDouble("1.005e2"), 100.5);
  EXPECT_EQ(safeParseDouble("42"), 42.0);
  EXPECT_FALSE(safeParseDouble(""));
  EXPECT_FALSE(safeParseDouble("abc"));
  EXPECT_FALSE(safeParseDouble("101,75"));
  EXPECT_FALSE(safeParseDouble("101.75x"));
}

}  // namespace

TEST(SafeParseDouble, ReadsUnderTheDefaultLocale) { expectSafeParse(); }

TEST(SafeParseDouble, ReadsTheSameUnderACommaLocale)
{
  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  expectSafeParse();
}

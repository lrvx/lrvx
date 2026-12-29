/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// requireParams() on a call that does not match the table of floors. The
// floors themselves are checked in python/tests/test_indicator_param_floors.py.

#include "lrvx/error/lrvx_error.h"
#include "lrvx/indicator/params.h"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>

using namespace lrvx::indicator;

TEST(IndicatorParams, ARowWithoutFloorsIsACallersError)
{
  try
  {
    requireParams("no_such_row", {1, 2});
    FAIL() << "no exception";
  }
  catch (const std::logic_error& e)
  {
    EXPECT_NE(std::string(e.what()).find("'no_such_row' with 2 argument(s)"), std::string::npos)
        << e.what();
  }
}

TEST(IndicatorParams, TheNumberOfArgumentsMustMatchTheRow)
{
  EXPECT_THROW(requireParams("macd", {12, 26}), std::logic_error);
  EXPECT_THROW(requireParams("macd", {12, 26, 9, 1}), std::logic_error);
  EXPECT_NO_THROW(requireParams("macd", {12, 26, 9}));
  EXPECT_THROW(requireParams("macd", {12, 26, 0}), lrvx::LrvxError);
}

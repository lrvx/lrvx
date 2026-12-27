/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The control API's number fields under a comma locale. A venue started from
// a program that called setlocale(LC_ALL, "") for a German or French operator
// read "101.75" with strtod, stopped at the dot, and answered bad_field to any
// request with a fraction. The request is read with a dot whatever the locale.

#include "lrvx-venue/control_api.h"
#include "lrvx-venue/control_plane.h"
#include "lrvx/testing/comma_locale.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

TEST(VenueControlDecimalLocale, SetBandReadsFractionsUnderACommaLocale)
{
  InstrumentRegistry reg;
  SymbolConfig c;
  c.id = 1;
  c.tickSize = Price::fromDouble(0.01);
  c.minPrice = Price::fromDouble(50.0);
  c.maxPrice = Price::fromDouble(150.0);
  ASSERT_TRUE(reg.listInstrument(c));
  std::vector<InboundCommand> forwarded;
  ControlApi api(reg, [&](const InboundCommand& cmd)
                 { forwarded.push_back(cmd); });

  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  const std::string reply =
      api.handle(R"({"method":"setBand","symbol":1,"minPrice":99.25,"maxPrice":101.75})");
  EXPECT_NE(reply.find("\"ok\":true"), std::string::npos) << reply;
  const SymbolConfig* got = reg.get(1);
  ASSERT_NE(got, nullptr);
  EXPECT_EQ(got->minPrice.raw(), Price::fromDouble(99.25).raw());
  EXPECT_EQ(got->maxPrice.raw(), Price::fromDouble(101.75).raw());
  EXPECT_EQ(forwarded.size(), 1u);

  // Text that was refused before is still refused.
  EXPECT_NE(api.handle(R"({"method":"setBand","symbol":1,"minPrice":"99,25","maxPrice":101})")
                .find("bad_field"),
            std::string::npos);
}

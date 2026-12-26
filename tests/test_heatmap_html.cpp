/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/report/heatmap_html.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <limits>
#include <regex>
#include <string>
#include <vector>

using lrvx::report::HeatmapData;
using lrvx::report::renderHeatmapHtml;

namespace
{

// The fill colour of every cell, in the order the cells are drawn. Cells are
// the only <rect> elements with a stroke.
std::vector<std::string> cellColours(const std::string& html)
{
  static const std::regex fill(R"re(<rect [^>]*fill="(#[0-9a-f]{6})" stroke=)re");
  std::vector<std::string>
      colours;
  for (auto it = std::sregex_iterator(html.begin(), html.end(), fill); it != std::sregex_iterator(); ++it)
  {
    colours.push_back((*it)[1].str());
  }
  return colours;
}

HeatmapData grid(std::size_t rows, std::size_t cols, std::vector<double> z)
{
  HeatmapData d;
  d.rows = rows;
  d.cols = cols;
  d.z = std::move(z);
  return d;
}

constexpr const char* kRed = "#f85149";     // the lowest value
constexpr const char* kGreen = "#3fb950";   // the highest value
constexpr const char* kMiddle = "#282832";  // the middle of the scale

}  // namespace

// When every value is the same, no cell is the worst one. Each cell used to
// get the red of the lowest value, so a grid where every run gave the same
// good result looked like a failure (#796).
TEST(HeatmapHtml, AFlatGridTakesTheMiddleColour)
{
  const auto colours = cellColours(renderHeatmapHtml(grid(2, 2, {5.0, 5.0, 5.0, 5.0})));
  ASSERT_EQ(colours.size(), 4u);
  for (const auto& c : colours)
  {
    EXPECT_EQ(c, kMiddle);
  }
}

TEST(HeatmapHtml, AOneCellGridTakesTheMiddleColour)
{
  const auto colours = cellColours(renderHeatmapHtml(grid(1, 1, {-3.0})));
  ASSERT_EQ(colours.size(), 1u);
  EXPECT_EQ(colours[0], kMiddle);
}

TEST(HeatmapHtml, AFlatGridWithANaNKeepsTheMiddleColour)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const auto colours = cellColours(renderHeatmapHtml(grid(2, 2, {5.0, nan, 5.0, 5.0})));
  ASSERT_EQ(colours.size(), 4u);
  for (const auto& c : colours)
  {
    EXPECT_EQ(c, kMiddle);
  }
}

// A normal grid is coloured as before: red at the lowest value, the middle
// colour halfway and green at the highest.
TEST(HeatmapHtml, ANormalGridStillSpansTheScale)
{
  const auto colours = cellColours(renderHeatmapHtml(grid(1, 3, {1.0, 2.0, 3.0})));
  ASSERT_EQ(colours.size(), 3u);
  EXPECT_EQ(colours[0], kRed);
  EXPECT_EQ(colours[1], kMiddle);
  EXPECT_EQ(colours[2], kGreen);
}

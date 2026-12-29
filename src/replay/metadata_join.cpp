/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "metadata_join.h"

#include "lrvx/error/lrvx_error.h"
#include "segment_files.h"

#include <algorithm>
#include <system_error>

namespace lrvx::replay::detail
{

namespace fs = std::filesystem;

bool agree(std::string& into, const std::string& other)
{
  if (into.empty())
  {
    into = other;
  }
  return other.empty() || into == other;
}

bool sameTerms(RecordingMetadata& into, const RecordingMetadata& other)
{
  const bool venue = agree(into.exchange, other.exchange);
  const bool venue_type = agree(into.exchange_type, other.exchange_type);
  const bool instrument = agree(into.instrument_type, other.instrument_type);
  return venue && venue_type && instrument && into.price_scale == other.price_scale &&
         into.qty_scale == other.qty_scale;
}

std::string describeSymbol(const RecordingMetadata& metadata, const SymbolInfo& symbol,
                           const std::string& place)
{
  std::string text = symbol.name.empty() ? "a symbol without a name" : symbol.name;
  const RecordingMetadata usual;
  std::string terms = metadata.exchange;
  if (!metadata.instrument_type.empty())
  {
    terms += (terms.empty() ? "" : " ") + metadata.instrument_type;
  }
  if (metadata.price_scale != usual.price_scale || metadata.qty_scale != usual.qty_scale)
  {
    terms += (terms.empty() ? "scales " : ", scales ") + std::to_string(metadata.price_scale) +
             " and " + std::to_string(metadata.qty_scale);
  }
  if (!terms.empty())
  {
    text += " (" + terms + ")";
  }
  return text + " in " + place;
}

bool joinSymbol(SymbolInfo& into, const SymbolInfo& other)
{
  if (!agree(into.name, other.name))
  {
    return false;
  }
  agree(into.base_asset, other.base_asset);
  agree(into.quote_asset, other.quote_asset);
  into.price_precision = std::max(into.price_precision, other.price_precision);
  into.qty_precision = std::max(into.qty_precision, other.qty_precision);
  return true;
}

std::optional<RecordingMetadata> loadMetadata(const fs::path& path, std::string& why)
{
  try
  {
    auto metadata = RecordingMetadata::load(path);
    std::error_code ec;
    if (!metadata && fs::status(path, ec).type() != fs::file_type::not_found)
    {
      why = "Cannot read " + path.string() + ": it cannot be opened.";
    }
    return metadata;
  }
  catch (const LrvxError& e)
  {
    why = e.message();
    return std::nullopt;
  }
}

std::vector<fs::path> segmentsIn(const fs::path& dir)
{
  std::vector<fs::path> found;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code gone;
    if (it->is_regular_file(gone) && isSegmentFile(it->path()))
    {
      found.push_back(it->path());
    }
  }
  return found;
}

}  // namespace lrvx::replay::detail

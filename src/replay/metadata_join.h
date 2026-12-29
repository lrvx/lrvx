/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// How what several recordings say becomes one metadata.json. Shared by the
// writer and the segment operations. Not installed.

#pragma once

#include "lrvx/replay/recording_metadata.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::replay::detail
{

// Fills `into` from `other` where it is empty. False when they differ.
bool agree(std::string& into, const std::string& other);

// A metadata.json has one venue, one kind of instrument and one scale for all
// of its symbols.
bool sameTerms(RecordingMetadata& into, const RecordingMetadata& other);

// "BTCUSDT (bybit perpetual) in /tapes/a/metadata.json"
std::string describeSymbol(const RecordingMetadata& metadata, const SymbolInfo& symbol,
                           const std::string& place);

// nullptr when there is none.
inline const SymbolInfo* findSymbol(const std::vector<SymbolInfo>& symbols, uint32_t id)
{
  const auto it = std::find_if(symbols.begin(), symbols.end(),
                               [id](const SymbolInfo& symbol)
                               { return symbol.symbol_id == id; });
  return it == symbols.end() ? nullptr : &*it;
}

inline SymbolInfo* findSymbol(std::vector<SymbolInfo>& symbols, uint32_t id)
{
  return const_cast<SymbolInfo*>(findSymbol(std::as_const(symbols), id));
}

// False when they are two instruments.
bool joinSymbol(SymbolInfo& into, const SymbolInfo& other);

// nullopt when there is none; `why` is set when it cannot be read.
std::optional<RecordingMetadata> loadMetadata(const std::filesystem::path& path, std::string& why);

std::vector<std::filesystem::path> segmentsIn(const std::filesystem::path& dir);

}  // namespace lrvx::replay::detail

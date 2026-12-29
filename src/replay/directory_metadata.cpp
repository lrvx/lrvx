/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "directory_metadata.h"

#include "lrvx/error/lrvx_error.h"
#include "lrvx/log/log.h"
#include "metadata_join.h"
#include "staged_file.h"

#include <algorithm>
#include <cerrno>
#include <mutex>
#include <system_error>
#include <utility>

namespace lrvx::replay::detail
{

namespace
{

namespace fs = std::filesystem;

constexpr const char* kHere = "this recording";
constexpr const char* kTwoInOneRecording = " Give one of them another id.";
constexpr const char* kTwoInOneDirectory =
    " Record into another directory, or give the symbol another id.";

// Why a symbol of `recording` cannot be in `metadata`, which `place` names:
// its id stands for another instrument there. Empty when it can.
std::string taken(const RecordingMetadata& metadata, const std::string& place,
                  const RecordingMetadata& recording, const SymbolInfo& symbol)
{
  const SymbolInfo* const known = findSymbol(metadata.symbols, symbol.symbol_id);
  if (known == nullptr || known->name.empty() || symbol.name.empty() ||
      known->name == symbol.name)
  {
    return {};
  }
  return "Symbol " + std::to_string(symbol.symbol_id) + " is " +
         describeSymbol(metadata, *known, place) + " and " +
         describeSymbol(recording, symbol, kHere) + ".";
}

void add(RecordingMetadata& metadata, const SymbolInfo& symbol)
{
  if (SymbolInfo* const known = findSymbol(metadata.symbols, symbol.symbol_id))
  {
    joinSymbol(*known, symbol);
  }
  else
  {
    metadata.symbols.push_back(symbol);
  }
}

// `recording` with one entry for each symbol. Sets `why` when it cannot be.
RecordingMetadata oneEntryEach(const RecordingMetadata& recording, std::string& why)
{
  RecordingMetadata result = recording;
  result.symbols.clear();
  for (const SymbolInfo& symbol : recording.symbols)
  {
    if (why = taken(result, kHere, recording, symbol); !why.empty())
    {
      break;
    }
    add(result, symbol);
  }
  return result;
}

// Why the two cannot share a file apart from their symbols.
std::string differentTerms(const RecordingMetadata& others, const fs::path& path,
                           const RecordingMetadata& recording)
{
  const auto differ = [&](const char* what, const std::string& there, const std::string& here)
  {
    return std::string(what) + " is " + there + " in " + path.string() + " and " + here + " in " +
           kHere + ".";
  };
  for (const auto& [what, term] :
       {std::pair("exchange", &RecordingMetadata::exchange),
        std::pair("exchange_type", &RecordingMetadata::exchange_type),
        std::pair("instrument_type", &RecordingMetadata::instrument_type)})
  {
    const std::string& there = others.*term;
    const std::string& here = recording.*term;
    if (!there.empty() && !here.empty() && there != here)
    {
      return differ(what, there, here);
    }
  }
  for (const auto& [what, scale] : {std::pair("price_scale", &RecordingMetadata::price_scale),
                                    std::pair("qty_scale", &RecordingMetadata::qty_scale)})
  {
    if (others.*scale != recording.*scale)
    {
      return differ(what, std::to_string(others.*scale), std::to_string(recording.*scale));
    }
  }
  return {};
}

// Why `recording` cannot be added to the file, with what to do about it.
std::string refusal(const RecordingMetadata& others, const fs::path& path,
                    const RecordingMetadata& recording)
{
  const std::string place = path.string();
  for (const SymbolInfo& symbol : recording.symbols)
  {
    if (std::string why = taken(others, place, recording, symbol); !why.empty())
    {
      return why + kTwoInOneDirectory;
    }
  }
  std::string why = differentTerms(others, path, recording);
  return why.empty() ? why
                     : why +
                           " One metadata.json has one for all symbols: record into another "
                           "directory.";
}

// `into` describes the other segments.
void join(RecordingMetadata& into, const RecordingMetadata& recording)
{
  for (const SymbolInfo& symbol : recording.symbols)
  {
    add(into, symbol);
  }
  for (const auto word :
       {&RecordingMetadata::recording_id, &RecordingMetadata::description,
        &RecordingMetadata::exchange, &RecordingMetadata::exchange_type,
        &RecordingMetadata::instrument_type, &RecordingMetadata::connector_version,
        &RecordingMetadata::hostname, &RecordingMetadata::timezone,
        &RecordingMetadata::lrvx_version})
  {
    if (!(recording.*word).empty())
    {
      into.*word = recording.*word;
    }
  }
  for (const auto& [key, value] : recording.custom)
  {
    std::string& there = into.custom[key];
    if (!value.empty())
    {
      there = value;
    }
  }
  for (const auto flag : {&RecordingMetadata::has_trades, &RecordingMetadata::has_book_snapshots,
                          &RecordingMetadata::has_book_deltas, &RecordingMetadata::has_book_tops})
  {
    into.*flag = into.*flag || recording.*flag;
  }
  into.book_depth = std::max(into.book_depth, recording.book_depth);
  if (into.recording_start.empty() || (!recording.recording_start.empty() &&
                                       recording.recording_start < into.recording_start))
  {
    into.recording_start = recording.recording_start;
  }
  into.recording_end = std::max(into.recording_end, recording.recording_end);
}

// A 0 in the file means "unknown", unless the rest of it says there are none.
std::optional<uint64_t> known(uint64_t count, bool has_any, uint64_t other_count)
{
  const bool none = !has_any && other_count != 0;
  return count != 0 || none ? std::optional(count) : std::nullopt;
}

}  // namespace

std::string cannotWrite(const fs::path& path, int error)
{
  const std::string text = "Cannot write " + path.string();
  return error == 0 ? text : text + ": " + std::generic_category().message(error);
}

DirectoryMetadata::DirectoryMetadata(fs::path dir, const Names& own, const fs::path& to_replace)
    : _dir(dir.empty() ? fs::path(".") : std::move(dir)),
      _path(RecordingMetadata::metadataPath(_dir)),
      _segments_before(otherSegments(own))
{
  if (_segments_before.size() == _segments_before.count(to_replace))
  {
    return;  // the file there now describes nothing that stays
  }
  _others = loadMetadata(_path, _unreadable);
  if (_others)
  {
    const bool books =
        _others->has_book_snapshots || _others->has_book_deltas || _others->has_book_tops;
    _trades_before = known(_others->total_trades, _others->has_trades, _others->total_book_updates);
    _books_before = known(_others->total_book_updates, books, _others->total_trades);
  }
}

DirectoryMetadata::Names DirectoryMetadata::otherSegments(const Names& own) const
{
  Names others;
  for (const fs::path& path : segmentsIn(_dir))
  {
    if (!own.contains(path.filename()))
    {
      others.insert(path.filename());
    }
  }
  return others;
}

void DirectoryMetadata::checkReadable() const
{
  if (!_unreadable.empty())
  {
    throw LrvxError("E_INPUT_002", _unreadable +
                                       " It is about the segments that are there: repair it, or "
                                       "record into another directory.");
  }
}

void DirectoryMetadata::check(const RecordingMetadata& recording) const
{
  checkReadable();
  std::string why;
  const RecordingMetadata single = oneEntryEach(recording, why);
  if (!why.empty())
  {
    throw LrvxError("E_INPUT_004", why + kTwoInOneRecording);
  }
  if (_others)
  {
    if (why = refusal(*_others, _path, single); !why.empty())
    {
      throw LrvxError("E_INPUT_004", why);
    }
  }
}

void DirectoryMetadata::addSymbol(RecordingMetadata& recording, const SymbolInfo& symbol) const
{
  checkReadable();
  if (std::string why = taken(recording, kHere, recording, symbol); !why.empty())
  {
    throw LrvxError("E_INPUT_004", why + kTwoInOneRecording);
  }
  if (_others)
  {
    if (std::string why = taken(*_others, _path.string(), recording, symbol); !why.empty())
    {
      throw LrvxError("E_INPUT_004", why + kTwoInOneDirectory);
    }
  }
  add(recording, symbol);
}

std::string DirectoryMetadata::save(const RecordingMetadata& recording, const Names& own,
                                    bool closed)
{
  const bool known = _others_unnamed;
  std::string why;
  {
    // Two writers of one program can share a directory: each reads what the
    // other has put there.
    static std::mutex one_at_a_time;
    const std::lock_guard lock(one_at_a_time);
    why = write(recording, own, closed);
  }
  // Not under the lock of the whole process: a logger can have one of its own.
  if (_others_unnamed && !known)
  {
    LRVX_LOG_WARN("There are segments of other recordings in "
                  << _dir.string() << " and no metadata.json: the one written now names the "
                                      "symbols of this recording only");
  }
  return why;
}

std::string DirectoryMetadata::write(const RecordingMetadata& recording, const Names& own,
                                     bool closed)
{
  std::string why;
  RecordingMetadata result = oneEntryEach(recording, why);
  if (!why.empty())
  {
    return why;
  }
  if (!closed)
  {
    result.total_trades = 0;
    result.total_book_updates = 0;
    result.recording_end.clear();
  }

  const Names others = otherSegments(own);
  if (!others.empty())
  {
    auto there = loadMetadata(_path, why);
    if (!why.empty())
    {
      return why;
    }
    if (there && there != _saved)
    {
      _others = std::move(there);
    }
    if (_others)
    {
      if (why = refusal(*_others, _path, result); !why.empty())
      {
        return why;
      }
      RecordingMetadata joined = *_others;
      join(joined, result);
      const bool counted = closed && others == _segments_before;
      joined.total_trades = counted && _trades_before ? *_trades_before + result.total_trades : 0;
      joined.total_book_updates =
          counted && _books_before ? *_books_before + result.total_book_updates : 0;
      result = std::move(joined);
    }
    else
    {
      result.total_trades = 0;
      result.total_book_updates = 0;
      _others_unnamed = true;
    }
  }

  errno = 0;
  StagedFile file(_path);
  StagedFile* const files[] = {&file};
  if (file.path().empty() || !result.save(file.path()) || placeAll(files) != nullptr)
  {
    return cannotWrite(_path, errno);
  }
  _saved = std::move(result);
  return {};
}

}  // namespace lrvx::replay::detail

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "output_metadata.h"

#include "closing_metadata.h"
#include "lrvx/error/lrvx_error.h"
#include "lrvx/log/log.h"
#include "lrvx/util/base/time.h"
#include "metadata_join.h"

#include <algorithm>
#include <system_error>
#include <utility>

namespace lrvx::replay::detail
{

namespace
{

namespace fs = std::filesystem;

// Of the sources only what all of them say.
void joinWords(RecordingMetadata& into, const RecordingMetadata& other)
{
  for (const auto word :
       {&RecordingMetadata::recording_id, &RecordingMetadata::description,
        &RecordingMetadata::connector_version, &RecordingMetadata::hostname,
        &RecordingMetadata::timezone, &RecordingMetadata::lrvx_version})
  {
    if (into.*word != other.*word)
    {
      (into.*word).clear();
    }
  }
  std::erase_if(into.custom,
                [&other](const auto& item)
                {
                  const auto same = other.custom.find(item.first);
                  return same == other.custom.end() || same->second != item.second;
                });
}

fs::path directoryOf(const fs::path& file)
{
  return file.has_parent_path() ? file.parent_path() : fs::path(".");
}

}  // namespace

bool WrittenEvents::add(const ReplayEvent& event)
{
  _types |= 1u << static_cast<unsigned>(event.type);
  switch (event.type)
  {
    case EventType::Trade:
      ++_trades;
      break;
    case EventType::BookSnapshot:
    case EventType::BookDelta:
    case EventType::BookTop:
      ++_book_updates;
      break;
    default:
      break;
  }
  if (event.timestamp_ns > 0)
  {
    _first_ns = _first_ns == 0 ? event.timestamp_ns : std::min(_first_ns, event.timestamp_ns);
    _last_ns = std::max(_last_ns, event.timestamp_ns);
  }
  const uint32_t symbol = event.symbolId();
  uint64_t& seen = _seen[symbol % _seen.size()];
  if (seen == uint64_t{symbol} + 1)
  {
    return false;
  }
  seen = uint64_t{symbol} + 1;
  return _symbols.insert(symbol).second;
}

void WrittenEvents::add(const WrittenEvents& other)
{
  _types |= other._types;
  _symbols.insert(other._symbols.begin(), other._symbols.end());
  _trades += other._trades;
  _book_updates += other._book_updates;
  if (other._first_ns > 0)
  {
    _first_ns = _first_ns == 0 ? other._first_ns : std::min(_first_ns, other._first_ns);
    _last_ns = std::max(_last_ns, other._last_ns);
  }
}

OutputMetadata::OutputMetadata(std::span<const fs::path> inputs, const fs::path& output)
{
  const fs::path output_dir = output.empty() ? fs::path(".") : output;
  _path = RecordingMetadata::metadataPath(output_dir);
  _segments_before = segmentsIn(output_dir);
  std::vector<fs::path> dirs;
  std::set<fs::path> spelled;
  for (const fs::path& input : inputs)
  {
    const fs::path dir = directoryOf(input);
    std::error_code ec;
    if (spelled.insert(dir).second &&
        std::none_of(dirs.begin(), dirs.end(), [&](const fs::path& known)
                     { return fs::equivalent(known, dir, ec); }))
    {
      dirs.push_back(dir);
    }
  }
  std::error_code ec;
  if (dirs.size() == 1 && fs::equivalent(dirs[0], output_dir, ec))
  {
    return;  // the file there describes the result already
  }

  for (const fs::path& dir : dirs)
  {
    const fs::path path = RecordingMetadata::metadataPath(dir);
    std::string unreadable;
    if (auto metadata = loadMetadata(path, unreadable))
    {
      join({path, *std::move(metadata)});
    }
    else
    {
      _why_not = "there is no " + path.string();
      if (!unreadable.empty())
      {
        LRVX_LOG_WARN(unreadable);
        _why_not = "cannot read " + path.string();
      }
    }
  }
}

void OutputMetadata::join(const Source& next)
{
  if (!_joined)
  {
    _joined = next.metadata;
    for (const SymbolInfo& symbol : next.metadata.symbols)
    {
      _named_by.emplace(symbol.symbol_id, describeSymbol(next.metadata, symbol, next.path.string()));
    }
    return;
  }

  const bool one_file = sameTerms(*_joined, next.metadata);
  if (!one_file)
  {
    _why_not = "the inputs are of different exchanges, kinds of instrument or scales (" +
               next.path.string() + ")";
  }
  for (const SymbolInfo& symbol : next.metadata.symbols)
  {
    SymbolInfo* const known = findSymbol(_joined->symbols, symbol.symbol_id);
    std::string here = describeSymbol(next.metadata, symbol, next.path.string());
    if (known == nullptr)
    {
      _joined->symbols.push_back(symbol);
      _named_by.emplace(symbol.symbol_id, std::move(here));
    }
    else if (!joinSymbol(*known, symbol) || !one_file)
    {
      _conflicts.emplace(symbol.symbol_id, "Symbol " + std::to_string(symbol.symbol_id) + " is " +
                                               _named_by[symbol.symbol_id] + " and " + here);
    }
  }
  _joined->book_depth = std::max(_joined->book_depth, next.metadata.book_depth);
  joinWords(*_joined, next.metadata);
}

const std::string* OutputMetadata::conflict(uint32_t symbol) const
{
  const auto it = _conflicts.find(symbol);
  return it == _conflicts.end() ? nullptr : &it->second;
}

std::optional<RecordingMetadata> OutputMetadata::describe(const WrittenEvents& written,
                                                          std::span<const fs::path> outputs,
                                                          Conflict& conflict) const
{
  if (!_joined)
  {
    return std::nullopt;
  }
  const auto notWritten = [this](const std::string& why)
  {
    LRVX_LOG_WARN(_path.string() << " does not describe the segments written beside it: " << why);
    return std::nullopt;
  };

  const auto complete = [&](RecordingMetadata&& metadata)
  {
    for (const uint32_t symbol : written.symbols())
    {
      if (findSymbol(metadata.symbols, symbol) == nullptr)
      {
        LRVX_LOG_WARN("No metadata.json names symbol " << symbol << " of the events beside "
                                                       << _path.string()
                                                       << ": MergedTapeReader leaves them out");
      }
    }
    return std::optional(std::move(metadata));
  };

  RecordingMetadata result = *_joined;
  std::erase_if(result.symbols, [&](const SymbolInfo& symbol)
                { return !written.symbols().contains(symbol.symbol_id); });
  result.has_trades = written.has(EventType::Trade);
  result.has_book_snapshots = written.has(EventType::BookSnapshot);
  result.has_book_deltas = written.has(EventType::BookDelta);
  result.has_book_tops = written.has(EventType::BookTop);
  result.total_trades = written.trades();
  result.total_book_updates = written.bookUpdates();
  result.recording_start.clear();
  result.recording_end.clear();
  if (written.firstNs() > 0)
  {
    result.recording_start = isoTime(time_utils::fromNanos(written.firstNs()));
    result.recording_end = isoTime(time_utils::fromNanos(written.lastNs()));
  }

  std::string unreadable;
  auto own = loadMetadata(_path, unreadable);
  if (!unreadable.empty())
  {
    return notWritten(unreadable);
  }
  // Those the outputs do not take the place of.
  const bool others = std::any_of(
      _segments_before.begin(), _segments_before.end(),
      [&](const fs::path& segment)
      {
        return std::none_of(outputs.begin(), outputs.end(), [&](const fs::path& output)
                            { return output.filename() == segment.filename(); });
      });
  if (others && !own)
  {
    return notWritten("other segments are there without one");
  }
  if (!own)
  {
    return _why_not.empty() ? complete(std::move(result)) : notWritten(_why_not);
  }

  const RecordingMetadata before = *own;
  const bool one_file = sameTerms(*own, result);
  if (!others)
  {
    if (!one_file && _why_not.empty())
    {
      return result;  // all that the file there was about is replaced
    }
    std::erase_if(own->symbols, [&](const SymbolInfo& symbol)
                  { return !written.symbols().contains(symbol.symbol_id); });
    own->has_trades = own->has_book_snapshots = own->has_book_deltas = own->has_book_tops = false;
    own->recording_start.clear();
    own->recording_end.clear();
  }
  for (const SymbolInfo& symbol : result.symbols)
  {
    SymbolInfo* const known = findSymbol(own->symbols, symbol.symbol_id);
    if (known == nullptr)
    {
      own->symbols.push_back(symbol);
      continue;
    }
    const SymbolInfo old = *known;
    if (joinSymbol(*known, symbol) && one_file)
    {
      continue;
    }
    if (others)
    {
      conflict = {symbol.symbol_id, "Symbol " + std::to_string(symbol.symbol_id) + " is " +
                                        describeSymbol(before, old, _path.string()) + " and " +
                                        _named_by.find(symbol.symbol_id)->second};
      return std::nullopt;
    }
    *known = symbol;
  }
  if (!_why_not.empty() || !one_file)
  {
    return notWritten(!_why_not.empty() ? _why_not
                                        : "it is of another exchange, kind of instrument or scale");
  }
  // The segments that stay are not counted again: 0 is "unknown".
  own->total_trades = others ? 0 : result.total_trades;
  own->total_book_updates = others ? 0 : result.total_book_updates;
  own->has_trades = own->has_trades || result.has_trades;
  own->has_book_snapshots = own->has_book_snapshots || result.has_book_snapshots;
  own->has_book_deltas = own->has_book_deltas || result.has_book_deltas;
  own->has_book_tops = own->has_book_tops || result.has_book_tops;
  own->book_depth = std::max(own->book_depth, result.book_depth);
  if (!result.recording_start.empty() &&
      (own->recording_start.empty() || result.recording_start < own->recording_start))
  {
    own->recording_start = result.recording_start;
  }
  own->recording_end = std::max(own->recording_end, result.recording_end);
  return complete(*std::move(own));
}

}  // namespace lrvx::replay::detail

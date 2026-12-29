/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/recording_metadata.h"

#include "lrvx/error/lrvx_error.h"

#include "../util/json_text.h"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string_view>

namespace lrvx::replay
{

namespace
{

std::string escapeJson(const std::string& s)
{
  std::string result;
  result.reserve(s.size() + 10);
  for (char c : s)
  {
    switch (c)
    {
      case '"':
        result += "\\\"";
        break;
      case '\\':
        result += "\\\\";
        break;
      case '\n':
        result += "\\n";
        break;
      case '\r':
        result += "\\r";
        break;
      case '\t':
        result += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20)
        {
          constexpr char kHex[] = "0123456789abcdef";
          result += "\\u00";
          result += kHex[c >> 4];
          result += kHex[c & 0xF];
        }
        else
        {
          result += c;
        }
    }
  }
  return result;
}

// Whether `s` is a number by the JSON grammar. Not strtod: it takes the decimal
// separator from the locale.
bool isJsonNumber(std::string_view s)
{
  size_t i = 0;
  const auto digits = [&]
  {
    const size_t start = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9')
    {
      ++i;
    }
    return i - start;
  };
  if (i < s.size() && s[i] == '-')
  {
    ++i;
  }
  const size_t start = i;
  const size_t whole = digits();
  if (whole == 0 || (whole > 1 && s[start] == '0'))
  {
    return false;
  }
  if (i < s.size() && s[i] == '.')
  {
    ++i;
    if (digits() == 0)
    {
      return false;
    }
  }
  if (i < s.size() && (s[i] == 'e' || s[i] == 'E'))
  {
    ++i;
    if (i < s.size() && (s[i] == '+' || s[i] == '-'))
    {
      ++i;
    }
    if (digits() == 0)
    {
      return false;
    }
  }
  return i == s.size();
}

// Reads the document that save() writes. A member this version does not know,
// or one with a value of another type, is skipped.
class MetadataReader : private util::JsonText
{
 public:
  explicit MetadataReader(std::string_view text) : JsonText(text, Escapes::kJsonOnly) {}

  // False, with the reason in `why`, for a text that is not one JSON object, or
  // whose "symbols" is not an array of objects.
  bool document(RecordingMetadata& meta, std::string& why)
  {
    if (_t.starts_with("\xEF\xBB\xBF"))
    {
      _p = 3;  // the byte order mark an editor can put there
    }
    ws();
    const bool ok = peek() != '{' ? wrongType("the document must be a JSON object")
                                  : members([&](const std::string& key)
                                            { return key == "symbols" ? symbols(meta.symbols) : field(meta, key); });
    if (ok)
    {
      ws();
      if (_p == _t.size())
      {
        return true;
      }
    }
    why = (_reason.empty() ? "not valid JSON" : _reason) + " at byte " + std::to_string(_p);
    return false;
  }

 private:
  // Refuses the value the cursor is at. `reason` is for a value that is valid
  // JSON, only of another type.
  bool wrongType(const char* reason)
  {
    const size_t start = _p;
    if (skip())
    {
      _p = start;
      _reason = reason;
    }
    return false;
  }

  // The object the cursor is at. value(key) reads each value.
  template <typename Value>
  bool members(Value value)
  {
    if (!eat('{'))
    {
      return false;
    }
    for (bool first = true;; first = false)
    {
      ws();
      if (eat('}'))
      {
        return true;
      }
      if (!first && !eat(','))
      {
        return false;
      }
      ws();
      std::string key;
      if (!string(key))
      {
        return false;
      }
      ws();
      if (!eat(':'))
      {
        return false;
      }
      ws();
      if (!value(key))
      {
        return false;
      }
    }
  }

  // The array the cursor is at. value() reads each value.
  template <typename Value>
  bool elements(Value value)
  {
    if (!eat('['))
    {
      return false;
    }
    for (bool first = true;; first = false)
    {
      ws();
      if (eat(']'))
      {
        return true;
      }
      if (!first && !eat(','))
      {
        return false;
      }
      ws();
      if (!value())
      {
        return false;
      }
    }
  }

  // A number, true, false or null, as its text.
  bool literal(std::string& text)
  {
    if (!scalar(text))
    {
      return false;
    }
    return text == "true" || text == "false" || text == "null" || isJsonNumber(text);
  }

  // Any value. The depth is limited, so a hostile file cannot use up the stack.
  bool skip(int depth = 0)
  {
    if (depth > 64)
    {
      _reason = "values nested too deeply";
      return false;
    }
    std::string ignored;
    switch (peek())
    {
      case '{':
        return members([&](const std::string&)
                       { return skip(depth + 1); });
      case '[':
        return elements([&]
                        { return skip(depth + 1); });
      case '"':
        return string(ignored);
      default:
        return literal(ignored);
    }
  }

  bool read(std::string& out)
  {
    if (peek() != '"')
    {
      return skip();
    }
    out.clear();
    return string(out);
  }

  bool read(bool& out)
  {
    std::string text;
    if (peek() != 't' && peek() != 'f')
    {
      return skip();
    }
    if (!literal(text))
    {
      return false;
    }
    out = text == "true";
    return true;
  }

  template <typename Int>
  bool readInt(Int& out)
  {
    std::string text;
    if (peek() != '-' && (peek() < '0' || peek() > '9'))
    {
      return skip();
    }
    if (!literal(text))
    {
      return false;
    }
    out = static_cast<Int>(std::strtoll(text.c_str(), nullptr, 10));
    return true;
  }

  bool symbols(std::vector<SymbolInfo>& out)
  {
    constexpr const char* kReason = "\"symbols\" must be an array of objects";
    if (peek() != '[')
    {
      return wrongType(kReason);
    }
    return elements(
        [&]
        {
          if (peek() != '{')
          {
            return wrongType(kReason);
          }
          SymbolInfo info;
          // An entry without a precision has always been read as 0.
          info.price_precision = 0;
          info.qty_precision = 0;
          const bool ok = members([&](const std::string& key)
                                  { return field(info, key); });
          out.push_back(std::move(info));
          return ok;
        });
  }

  bool field(SymbolInfo& info, const std::string& key)
  {
    if (key == "symbol_id")
    {
      return readInt(info.symbol_id);
    }
    if (key == "name")
    {
      return read(info.name);
    }
    if (key == "base_asset")
    {
      return read(info.base_asset);
    }
    if (key == "quote_asset")
    {
      return read(info.quote_asset);
    }
    if (key == "price_precision")
    {
      return readInt(info.price_precision);
    }
    if (key == "qty_precision")
    {
      return readInt(info.qty_precision);
    }
    return skip();
  }

  bool field(RecordingMetadata& meta, const std::string& key)
  {
    if (key == "recording_id")
    {
      return read(meta.recording_id);
    }
    if (key == "description")
    {
      return read(meta.description);
    }
    if (key == "exchange")
    {
      return read(meta.exchange);
    }
    if (key == "exchange_type")
    {
      return read(meta.exchange_type);
    }
    if (key == "instrument_type")
    {
      return read(meta.instrument_type);
    }
    if (key == "connector_version")
    {
      return read(meta.connector_version);
    }
    if (key == "has_trades")
    {
      return read(meta.has_trades);
    }
    if (key == "has_book_snapshots")
    {
      return read(meta.has_book_snapshots);
    }
    if (key == "has_book_deltas")
    {
      return read(meta.has_book_deltas);
    }
    if (key == "has_book_tops")
    {
      return read(meta.has_book_tops);
    }
    if (key == "total_trades")
    {
      return readInt(meta.total_trades);
    }
    if (key == "total_book_updates")
    {
      return readInt(meta.total_book_updates);
    }
    if (key == "book_depth")
    {
      return readInt(meta.book_depth);
    }
    if (key == "recording_start")
    {
      return read(meta.recording_start);
    }
    if (key == "recording_end")
    {
      return read(meta.recording_end);
    }
    if (key == "price_scale")
    {
      return readInt(meta.price_scale);
    }
    if (key == "qty_scale")
    {
      return readInt(meta.qty_scale);
    }
    if (key == "hostname")
    {
      return read(meta.hostname);
    }
    if (key == "timezone")
    {
      return read(meta.timezone);
    }
    if (key == "lrvx_version")
    {
      return read(meta.lrvx_version);
    }
    if (key == "custom")
    {
      return custom(meta.custom);
    }
    return skip();
  }

  bool custom(std::map<std::string, std::string>& out)
  {
    if (peek() != '{')
    {
      return skip();
    }
    return members(
        [&](const std::string& key)
        {
          const char first = peek();
          if (first == '{' || first == '[' || first == 'n')
          {
            return skip();
          }
          std::string text;
          if (!(first == '"' ? string(text) : literal(text)))
          {
            return false;
          }
          out[key] = std::move(text);
          return true;
        });
  }

  // Why a text was refused, when it is not simply malformed.
  std::string _reason;
};

}  // namespace

bool RecordingMetadata::save(const std::filesystem::path& path) const
{
  std::ofstream file(path, std::ios::binary);
  if (!file)
  {
    return false;
  }
  // A global locale can group digits: 100.000.000 is not a JSON number.
  file.imbue(std::locale::classic());

  file << "{\n";
  file << "  \"recording_id\": \"" << escapeJson(recording_id) << "\",\n";
  file << "  \"description\": \"" << escapeJson(description) << "\",\n";
  file << "\n";
  file << "  \"exchange\": \"" << escapeJson(exchange) << "\",\n";
  file << "  \"exchange_type\": \"" << escapeJson(exchange_type) << "\",\n";
  file << "  \"instrument_type\": \"" << escapeJson(instrument_type) << "\",\n";
  file << "  \"connector_version\": \"" << escapeJson(connector_version) << "\",\n";
  file << "\n";

  // Symbols array
  file << "  \"symbols\": [\n";
  for (size_t i = 0; i < symbols.size(); ++i)
  {
    const auto& sym = symbols[i];
    file << "    {\n";
    file << "      \"symbol_id\": " << sym.symbol_id << ",\n";
    file << "      \"name\": \"" << escapeJson(sym.name) << "\",\n";
    file << "      \"base_asset\": \"" << escapeJson(sym.base_asset) << "\",\n";
    file << "      \"quote_asset\": \"" << escapeJson(sym.quote_asset) << "\",\n";
    file << "      \"price_precision\": " << static_cast<int>(sym.price_precision) << ",\n";
    file << "      \"qty_precision\": " << static_cast<int>(sym.qty_precision) << "\n";
    file << "    }";
    if (i + 1 < symbols.size())
    {
      file << ",";
    }
    file << "\n";
  }
  file << "  ],\n";
  file << "\n";

  file << "  \"has_trades\": " << (has_trades ? "true" : "false") << ",\n";
  file << "  \"has_book_snapshots\": " << (has_book_snapshots ? "true" : "false") << ",\n";
  file << "  \"has_book_deltas\": " << (has_book_deltas ? "true" : "false") << ",\n";
  file << "  \"has_book_tops\": " << (has_book_tops ? "true" : "false") << ",\n";
  file << "  \"total_trades\": " << total_trades << ",\n";
  file << "  \"total_book_updates\": " << total_book_updates << ",\n";
  file << "  \"book_depth\": " << book_depth << ",\n";
  file << "\n";

  file << "  \"recording_start\": \"" << escapeJson(recording_start) << "\",\n";
  file << "  \"recording_end\": \"" << escapeJson(recording_end) << "\",\n";
  file << "\n";

  file << "  \"price_scale\": " << price_scale << ",\n";
  file << "  \"qty_scale\": " << qty_scale << ",\n";
  file << "\n";

  file << "  \"hostname\": \"" << escapeJson(hostname) << "\",\n";
  file << "  \"timezone\": \"" << escapeJson(timezone) << "\",\n";
  file << "  \"lrvx_version\": \"" << escapeJson(lrvx_version) << "\",\n";
  file << "\n";

  // Custom fields
  file << "  \"custom\": {\n";
  size_t idx = 0;
  for (const auto& [key, value] : custom)
  {
    file << "    \"" << escapeJson(key) << "\": \"" << escapeJson(value) << "\"";
    if (++idx < custom.size())
    {
      file << ",";
    }
    file << "\n";
  }
  file << "  }\n";

  file << "}\n";

  file.close();  // a full disk shows when the buffer is written out
  return file.good();
}

std::optional<RecordingMetadata> RecordingMetadata::load(const std::filesystem::path& path)
{
  // As text, Windows would end the file at the first 0x1A in it.
  std::ifstream file(path, std::ios::binary);
  if (!file)
  {
    return std::nullopt;
  }

  // Read entire file
  std::stringstream buffer;
  buffer << file.rdbuf();
  std::string content = buffer.str();

  RecordingMetadata meta;

  std::string why;
  if (!MetadataReader(content).document(meta, why))
  {
    throw LrvxError("E_INPUT_002", "Cannot read " + path.string() + ": " + why + ".");
  }

  if (meta.price_scale == 0)
  {
    meta.price_scale = 100000000;
  }
  if (meta.qty_scale == 0)
  {
    meta.qty_scale = 100000000;
  }

  return meta;
}

}  // namespace lrvx::replay

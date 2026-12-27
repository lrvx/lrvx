/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <lrvx/util/c_locale_number.h>

#include <cstdio>
#include <cstdlib>

namespace lrvx::hl
{

namespace
{

bool isDigit(char c) noexcept { return c >= '0' && c <= '9'; }

struct DecimalParts
{
  bool negative{false};
  std::string_view integer;
  std::string_view fraction;
};

bool splitDecimal(std::string_view text, DecimalParts& parts) noexcept
{
  size_t i = 0;
  if (i < text.size() && (text[i] == '+' || text[i] == '-'))
  {
    parts.negative = text[i] == '-';
    ++i;
  }
  const size_t intStart = i;
  while (i < text.size() && isDigit(text[i]))
  {
    ++i;
  }
  parts.integer = text.substr(intStart, i - intStart);
  if (i < text.size() && text[i] == '.')
  {
    ++i;
    const size_t fracStart = i;
    while (i < text.size() && isDigit(text[i]))
    {
      ++i;
    }
    parts.fraction = text.substr(fracStart, i - fracStart);
  }
  return i == text.size() && (!parts.integer.empty() || !parts.fraction.empty());
}

// The value as a raw fixed point at `scale`, exactly. The magnitude is built
// unsigned so the most negative raw value, whose magnitude is one past the
// largest positive one, is reachable.
bool exactFixedPoint(std::string_view text, int64_t scale, int64_t& raw) noexcept
{
  DecimalParts parts;
  if (!splitDecimal(text, parts))
  {
    return false;
  }
  size_t scaleDigits = 0;
  for (int64_t s = scale; s > 1; s /= 10)
  {
    ++scaleDigits;
  }
  for (size_t i = scaleDigits; i < parts.fraction.size(); ++i)
  {
    if (parts.fraction[i] != '0')
    {
      return false;
    }
  }

  const uint64_t limit =
      parts.negative ? (static_cast<uint64_t>(INT64_MAX) + 1u) : static_cast<uint64_t>(INT64_MAX);
  uint64_t magnitude = 0;
  auto push = [&](char c) -> bool
  {
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (magnitude > (limit - digit) / 10)
    {
      return false;
    }
    magnitude = magnitude * 10 + digit;
    return true;
  };
  for (const char c : parts.integer)
  {
    if (!push(c))
    {
      return false;
    }
  }
  for (size_t i = 0; i < scaleDigits; ++i)
  {
    if (!push(i < parts.fraction.size() ? parts.fraction[i] : '0'))
    {
      return false;
    }
  }
  raw = parts.negative ? static_cast<int64_t>(0u - magnitude) : static_cast<int64_t>(magnitude);
  return true;
}

// Length of the UTF-8 sequence starting at s[i], or 0 when the bytes there
// are not a well-formed one (overlong forms, surrogates and values past
// U+10FFFF included).
size_t utf8SequenceLength(std::string_view s, size_t i) noexcept
{
  const auto b = [&](size_t k)
  {
    return static_cast<unsigned char>(s[k]);
  };
  const auto cont = [&](size_t k)
  {
    return k < s.size() && (b(k) & 0xC0) == 0x80;
  };
  const unsigned char c = b(i);
  if (c < 0x80)
  {
    return 1;
  }
  if (c >= 0xC2 && c <= 0xDF)
  {
    return cont(i + 1) ? 2 : 0;
  }
  if (c >= 0xE0 && c <= 0xEF)
  {
    if (!cont(i + 1) || !cont(i + 2))
    {
      return 0;
    }
    if (c == 0xE0 && b(i + 1) < 0xA0)
    {
      return 0;
    }
    if (c == 0xED && b(i + 1) > 0x9F)
    {
      return 0;
    }
    return 3;
  }
  if (c >= 0xF0 && c <= 0xF4)
  {
    if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3))
    {
      return 0;
    }
    if (c == 0xF0 && b(i + 1) < 0x90)
    {
      return 0;
    }
    if (c == 0xF4 && b(i + 1) > 0x8F)
    {
      return 0;
    }
    return 4;
  }
  return 0;
}

// The first `limit` bytes of text, shortened so no UTF-8 sequence is cut.
std::string_view excerpt(std::string_view text, size_t limit) noexcept
{
  if (text.size() <= limit)
  {
    return text;
  }
  size_t end = limit;
  while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
  {
    --end;
  }
  return text.substr(0, end);
}

bool keyNeedsQuoting(std::string_view key) noexcept
{
  if (key.empty() || key.back() == ':')
  {
    return true;
  }
  for (const char c : key)
  {
    if (c == ' ' || c == '.' || c == '[' || c == ']' || c == '"')
    {
      return true;
    }
  }
  return false;
}

// Whether err starts with a path (see prefixKey) followed by ": ".
bool startsWithPath(std::string_view err) noexcept
{
  size_t i = 0;
  bool first = true;
  while (i < err.size())
  {
    if (err[i] == '[')
    {
      ++i;
      if (i < err.size() && err[i] == '"')
      {
        ++i;
        while (i < err.size() && err[i] != '"')
        {
          i += (err[i] == '\\') ? 2 : 1;
        }
        if (i >= err.size())
        {
          return false;
        }
        ++i;
      }
      else
      {
        const size_t digits = i;
        while (i < err.size() && isDigit(err[i]))
        {
          ++i;
        }
        if (i == digits)
        {
          return false;
        }
      }
      if (i >= err.size() || err[i] != ']')
      {
        return false;
      }
      ++i;
    }
    else
    {
      if (!first)
      {
        if (err[i] != '.')
        {
          return false;
        }
        ++i;
      }
      const size_t start = i;
      while (i < err.size() && err[i] != ' ' && err[i] != '.' && err[i] != '[' && err[i] != ']' &&
             err[i] != '"' && !(err[i] == ':' && i + 1 < err.size() && err[i + 1] == ' '))
      {
        ++i;
      }
      if (i == start)
      {
        return false;
      }
    }
    first = false;
    if (err.substr(i, 2) == ": ")
    {
      return true;
    }
    if (i < err.size() && err[i] != '.' && err[i] != '[')
    {
      return false;
    }
  }
  return false;
}

void prependSegment(std::string& err, std::string segment)
{
  if (!startsWithPath(err))
  {
    segment.append(": ");
  }
  else if (err.front() != '[')
  {
    segment.push_back('.');
  }
  segment.append(err);
  err = std::move(segment);
}

}  // namespace

bool Decimal::isDecimal(std::string_view text) noexcept
{
  DecimalParts parts;
  return splitDecimal(text, parts);
}

double Decimal::number() const noexcept
{
  if (!isDecimal(_text))
  {
    return 0.0;
  }
  return lrvx::util::strtodC(_text.c_str(), nullptr);
}

std::optional<Price> Decimal::price() const noexcept
{
  int64_t raw = 0;
  if (!exactFixedPoint(_text, Price::Scale, raw))
  {
    return std::nullopt;
  }
  return Price::fromRaw(raw);
}

std::optional<Quantity> Decimal::quantity() const noexcept
{
  int64_t raw = 0;
  if (!exactFixedPoint(_text, Quantity::Scale, raw))
  {
    return std::nullopt;
  }
  return Quantity::fromRaw(raw);
}

std::optional<Volume> Decimal::volume() const noexcept
{
  int64_t raw = 0;
  if (!exactFixedPoint(_text, Volume::Scale, raw))
  {
    return std::nullopt;
  }
  return Volume::fromRaw(raw);
}

namespace detail
{

const char* typeName(simdjson::dom::element_type t) noexcept
{
  switch (t)
  {
    case simdjson::dom::element_type::ARRAY:
      return "array";
    case simdjson::dom::element_type::OBJECT:
      return "object";
    case simdjson::dom::element_type::INT64:
    case simdjson::dom::element_type::UINT64:
    case simdjson::dom::element_type::DOUBLE:
      return "number";
    case simdjson::dom::element_type::STRING:
      return "string";
    case simdjson::dom::element_type::BOOL:
      return "bool";
    case simdjson::dom::element_type::NULL_VALUE:
      return "null";
  }
  return "value";
}

std::string expected(std::string_view what, simdjson::dom::element e)
{
  std::string s{"expected "};
  s.append(what);
  s.append(", got ");
  s.append(typeName(e.type()));
  return s;
}

std::string notDecimal(std::string_view text)
{
  std::string s{"expected decimal, got \""};
  appendEscaped(s, excerpt(text, 40));
  s.push_back('"');
  return s;
}

void prefixKey(std::string& err, std::string_view key)
{
  std::string segment;
  if (keyNeedsQuoting(key))
  {
    segment = "[\"";
    appendEscaped(segment, key);
    segment.append("\"]");
  }
  else
  {
    segment.assign(key);
  }
  prependSegment(err, std::move(segment));
}

void prefixIndex(std::string& err, size_t index)
{
  std::string segment{"["};
  segment.append(std::to_string(index));
  segment.push_back(']');
  prependSegment(err, std::move(segment));
}

std::string parseFailure(std::string_view json, simdjson::error_code code)
{
  std::string s;
  switch (code)
  {
    case simdjson::NUMBER_ERROR:
    case simdjson::BIGINT_ERROR:
    case simdjson::NUMBER_OUT_OF_RANGE:
      s = "unsupported number in JSON: ";
      break;
    default:
      s = "not JSON: ";
      break;
  }
  s.append(excerpt(json, 200));
  return s;
}

bool decodeInt64(simdjson::dom::element e, int64_t& out, std::string& err)
{
  if (e.get(out) != simdjson::SUCCESS)
  {
    err = expected("integer", e);
    return false;
  }
  return true;
}

bool decodeUint64(simdjson::dom::element e, uint64_t& out, std::string& err)
{
  if (e.get(out) != simdjson::SUCCESS)
  {
    // A negative integer is an integer, just not one this type holds.
    if (e.is_int64())
    {
      err = "integer out of range";
      return false;
    }
    err = expected("unsigned integer", e);
    return false;
  }
  return true;
}

}  // namespace detail

void appendEscaped(std::string& out, std::string_view s)
{
  size_t i = 0;
  while (i < s.size())
  {
    const char c = s[i];
    const char* named = nullptr;
    switch (c)
    {
      case '"':
        named = "\\\"";
        break;
      case '\\':
        named = "\\\\";
        break;
      case '\b':
        named = "\\b";
        break;
      case '\f':
        named = "\\f";
        break;
      case '\n':
        named = "\\n";
        break;
      case '\r':
        named = "\\r";
        break;
      case '\t':
        named = "\\t";
        break;
      default:
        break;
    }
    if (named != nullptr)
    {
      out += named;
      ++i;
      continue;
    }
    if (static_cast<unsigned char>(c) < 0x20)
    {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x",
                    static_cast<unsigned>(static_cast<unsigned char>(c)));
      out += buf;
      ++i;
      continue;
    }
    const size_t len = utf8SequenceLength(s, i);
    if (len == 0)
    {
      out += "\\ufffd";
      ++i;
      continue;
    }
    out.append(s.substr(i, len));
    i += len;
  }
}

void JsonObject::key(std::string_view k)
{
  if (_body.size() > 1)
  {
    _body.push_back(',');
  }
  _body.push_back('"');
  appendEscaped(_body, k);
  _body += "\":";
}

JsonObject& JsonObject::add(std::string_view k, std::string_view value)
{
  key(k);
  _body.push_back('"');
  appendEscaped(_body, value);
  _body.push_back('"');
  return *this;
}

JsonObject& JsonObject::add(std::string_view k, bool value)
{
  key(k);
  _body += value ? "true" : "false";
  return *this;
}

JsonObject& JsonObject::addSigned(std::string_view k, int64_t value)
{
  key(k);
  _body += std::to_string(value);
  return *this;
}

JsonObject& JsonObject::addUnsigned(std::string_view k, uint64_t value)
{
  key(k);
  _body += std::to_string(value);
  return *this;
}

JsonObject& JsonObject::addNull(std::string_view k)
{
  key(k);
  _body += "null";
  return *this;
}

JsonObject& JsonObject::addRaw(std::string_view k, std::string_view json)
{
  key(k);
  _body.append(json.empty() ? std::string_view{"null"} : json);
  return *this;
}

void JsonArray::sep()
{
  if (_body.size() > 1)
  {
    _body.push_back(',');
  }
}

JsonArray& JsonArray::addRaw(std::string_view json)
{
  sep();
  _body.append(json.empty() ? std::string_view{"null"} : json);
  return *this;
}

JsonArray& JsonArray::add(std::string_view value)
{
  sep();
  _body.push_back('"');
  appendEscaped(_body, value);
  _body.push_back('"');
  return *this;
}

JsonArray& JsonArray::add(bool value)
{
  sep();
  _body += value ? "true" : "false";
  return *this;
}

JsonArray& JsonArray::addSigned(int64_t value)
{
  sep();
  _body += std::to_string(value);
  return *this;
}

JsonArray& JsonArray::addUnsigned(uint64_t value)
{
  sep();
  _body += std::to_string(value);
  return *this;
}

JsonArray& JsonArray::addNull()
{
  sep();
  _body += "null";
  return *this;
}

}  // namespace lrvx::hl

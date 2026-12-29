/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace lrvx::util
{

inline void appendUtf8(std::string& out, uint32_t cp)
{
  if (cp < 0x80)
  {
    out += static_cast<char>(cp);
  }
  else if (cp < 0x800)
  {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
  else if (cp < 0x10000)
  {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
  else
  {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

// The tokens of a JSON text, read one after another. The readers of the
// library's own JSON files are built on it.
class JsonText
{
 public:
  // What to do with an escape JSON does not define. Some of the files the
  // library reads were once written without escapes: a backslash in a name of
  // theirs reads back as the backslash it was.
  enum class Escapes
  {
    kKeepUnknown,
    kJsonOnly
  };

  explicit JsonText(std::string_view text, Escapes escapes = Escapes::kKeepUnknown)
      : _t(text), _escapes(escapes)
  {
  }

 protected:
  // A string, or the text of a number or literal.
  bool scalar(std::string& v)
  {
    if (peek() == '"')
    {
      return string(v);
    }
    const size_t start = _p;
    while (_p < _t.size() && _t[_p] != ',' && _t[_p] != '}' && _t[_p] != ']' && _t[_p] != '{' &&
           _t[_p] != '[' && !isSpace(_t[_p]))
    {
      ++_p;
    }
    v = std::string(_t.substr(start, _p - start));
    return !v.empty();
  }

  bool string(std::string& out)
  {
    if (!eat('"'))
    {
      return false;
    }
    while (_p < _t.size())
    {
      const char c = _t[_p++];
      if (c == '"')
      {
        return true;
      }
      if (c != '\\' || _p >= _t.size())
      {
        out += c;
        continue;
      }
      const char e = _t[_p++];
      switch (e)
      {
        case '"':
        case '\\':
        case '/':
          out += e;
          break;
        case 'n':
          out += '\n';
          break;
        case 'r':
          out += '\r';
          break;
        case 't':
          out += '\t';
          break;
        case 'b':
          out += '\b';
          break;
        case 'f':
          out += '\f';
          break;
        case 'u':
        {
          uint32_t cp = 0;
          if (!hex4(cp))
          {
            if (_escapes == Escapes::kJsonOnly)
            {
              return false;
            }
            out += "\\u";
            break;
          }
          if (cp >= 0xD800 && cp < 0xDC00 && _p + 1 < _t.size() && _t[_p] == '\\' &&
              _t[_p + 1] == 'u')
          {
            const size_t save = _p;
            _p += 2;
            uint32_t lo = 0;
            if (hex4(lo) && lo >= 0xDC00 && lo < 0xE000)
            {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
            else
            {
              _p = save;
            }
          }
          appendUtf8(out, cp);
          break;
        }
        default:
          if (_escapes == Escapes::kJsonOnly)
          {
            return false;
          }
          out += '\\';
          out += e;
      }
    }
    return false;
  }

  bool hex4(uint32_t& cp)
  {
    if (_p + 4 > _t.size())
    {
      return false;
    }
    uint32_t v = 0;
    for (size_t i = 0; i < 4; ++i)
    {
      const char h = _t[_p + i];
      v <<= 4;
      if (h >= '0' && h <= '9')
      {
        v |= static_cast<uint32_t>(h - '0');
      }
      else if (h >= 'a' && h <= 'f')
      {
        v |= static_cast<uint32_t>(h - 'a' + 10);
      }
      else if (h >= 'A' && h <= 'F')
      {
        v |= static_cast<uint32_t>(h - 'A' + 10);
      }
      else
      {
        return false;
      }
    }
    _p += 4;
    cp = v;
    return true;
  }

  static bool isSpace(char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; }
  void ws()
  {
    while (_p < _t.size() && isSpace(_t[_p]))
    {
      ++_p;
    }
  }
  char peek() const { return _p < _t.size() ? _t[_p] : '\0'; }
  bool eat(char c)
  {
    if (peek() != c)
    {
      return false;
    }
    ++_p;
    return true;
  }

  std::string_view _t;
  size_t _p{0};

 private:
  Escapes _escapes;
};

}  // namespace lrvx::util

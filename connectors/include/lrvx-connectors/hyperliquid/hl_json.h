/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <lrvx/common.h>

#include <simdjson.h>

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// The JSON layer of the Hyperliquid connector: a decoder driven by a per-type
// field table, and writers that keep keys in insertion order. Info responses,
// websocket payloads and action bodies all go through them.

namespace lrvx::hl
{

// A decimal exactly as the venue sent it.
//
// The venue sends prices, sizes, rates and balances as decimal strings whose
// range does not fit one fixed-point type (a funding premium has ten
// fractional digits; a token supply can exceed 9.2e10). price(), quantity()
// and volume() are exact and refuse a value that does not fit; number() is a
// double.
//
// A decimal is an optional sign, then digits with an optional fraction, or a
// fraction alone: "12", "-0.5", "+1.50", ".5", "5.". No exponent, no blanks,
// no "nan" or "inf". A decoded Decimal is always valid; one built by hand can
// be checked with valid().
class Decimal
{
 public:
  Decimal() = default;
  explicit Decimal(std::string text) : _text(std::move(text)) {}

  static bool isDecimal(std::string_view text) noexcept;

  const std::string& text() const noexcept { return _text; }
  bool empty() const noexcept { return _text.empty(); }
  bool valid() const noexcept { return isDecimal(_text); }

  // The value as a double, rounded to the nearest one. 0 when the text is not
  // a decimal; a decimal too large for a double gives an infinity.
  double number() const noexcept;

  // Exact conversions at the type's scale (eight fractional digits). nullopt
  // when the text is not a decimal, has a nonzero digit past the scale, or is
  // outside the type's range. Zero digits past the scale are accepted.
  std::optional<Price> price() const noexcept;
  std::optional<Quantity> quantity() const noexcept;
  std::optional<Volume> volume() const noexcept;

  friend bool operator==(const Decimal& a, const Decimal& b) noexcept { return a._text == b._text; }
  friend bool operator==(const Decimal& a, std::string_view b) noexcept { return a._text == b; }

 private:
  std::string _text;
};

template <typename T>
struct Result
{
  T value{};
  std::string error;  // empty on success

  bool ok() const noexcept { return error.empty(); }
  explicit operator bool() const noexcept { return ok(); }
};

// A subtree kept as minified JSON text, for parts with no fixed shape.
struct Json
{
  std::string text;

  friend bool operator==(const Json& a, const Json& b) noexcept { return a.text == b.text; }
};

template <typename C, typename M>
struct Field
{
  std::string_view key;
  M C::*member;
};

template <typename C, typename M>
Field(const char*, M C::*) -> Field<C, M>;

// The field table of a type: specialise it with a `fields` tuple of Field rows
// and decode() reads the type from a JSON object. A std::optional member may
// be absent or null; any other member must be present. Unlisted keys are
// ignored, since the venue adds fields without notice. A duplicated key reads
// the first occurrence.
//
// Member types that need no table:
//  - Decimal: a decimal string. std::string: any string.
//  - bool, double: the JSON type. Integers: a JSON integer in the member's
//    range; a fraction or an exponent is refused.
//  - std::optional<T>: null or T. std::vector<T>: an array.
//  - std::map<std::string, T, ...>: an object.
//  - std::pair, std::tuple: an array with at least as many elements; extra
//    elements are ignored.
//  - Json: any value, re-serialised minified, so "1.50" may come out as 1.5.
//
// Specialisations live in lrvx::hl, so qualify a type from another namespace
// inside LRVX_HL_FIELD.
//
//   template <>
//   struct Schema<MarginSummary>
//   {
//     static constexpr auto fields = std::tuple{
//         LRVX_HL_FIELD(MarginSummary, accountValue),
//         LRVX_HL_FIELD(MarginSummary, totalNtlPos)};
//   };
template <typename T>
struct Schema;

// A Field whose key is the member's own name.
#define LRVX_HL_FIELD(Type, member) \
  ::lrvx::hl::Field<Type, decltype(Type::member)> { #member, &Type::member }

namespace detail
{

template <typename T>
concept HasSchema = requires { Schema<T>::fields; };

// A type that reads itself: bool hlDecode(simdjson::dom::element, T&,
// std::string& err), found by ADL, for shapes a field table cannot describe.
// Its err must not contain ": " unless it is a path from a nested decode():
// that separator is how a path is told from a message.
template <typename T>
concept HasCustomDecode = requires(simdjson::dom::element e, T& out, std::string& err) {
  { hlDecode(e, out, err) } -> std::same_as<bool>;
};

template <typename T>
struct IsOptional : std::false_type
{
};
template <typename T>
struct IsOptional<std::optional<T>> : std::true_type
{
};

template <typename T>
struct IsVector : std::false_type
{
};
template <typename T>
struct IsVector<std::vector<T>> : std::true_type
{
};

template <typename T>
struct IsStringMap : std::false_type
{
};
template <typename T, typename C>
struct IsStringMap<std::map<std::string, T, C>> : std::true_type
{
};

template <typename T>
struct IsTupleLike : std::false_type
{
};
template <typename A, typename B>
struct IsTupleLike<std::pair<A, B>> : std::true_type
{
};
template <typename... Ts>
struct IsTupleLike<std::tuple<Ts...>> : std::true_type
{
};

const char* typeName(simdjson::dom::element_type t) noexcept;

// "expected <what>, got <type>"
std::string expected(std::string_view what, simdjson::dom::element e);

// An error is "<path>: <message>". The path joins keys with '.' and writes
// indexes as "[i]". A key that is empty, holds a space, '.', '[', ']' or '"',
// or ends in ':' is written as ["key"], JSON-escaped. err is a bare message
// unless it already starts with such a path followed by ": ".
void prefixKey(std::string& err, std::string_view key);
void prefixIndex(std::string& err, size_t index);

// Includes the first bytes of the text, cut at a character boundary.
std::string parseFailure(std::string_view json, simdjson::error_code code);

// "expected decimal, got "<text>"", a long text cut short.
std::string notDecimal(std::string_view text);

bool decodeInt64(simdjson::dom::element e, int64_t& out, std::string& err);
bool decodeUint64(simdjson::dom::element e, uint64_t& out, std::string& err);

template <typename T>
bool decodeValue(simdjson::dom::element e, T& out, std::string& err);

template <typename T, size_t... I>
bool decodeTuple(simdjson::dom::array arr, T& out, std::string& err, std::index_sequence<I...>)
{
  bool ok = true;
  auto one = [&](size_t i, auto& slot)
  {
    if (!ok)
    {
      return;
    }
    if (!decodeValue(arr.at(i).value_unsafe(), slot, err))
    {
      prefixIndex(err, i);
      ok = false;
    }
  };
  (one(I, std::get<I>(out)), ...);
  return ok;
}

template <typename T>
bool decodeObject(simdjson::dom::element e, T& out, std::string& err)
{
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = expected("object", e);
    return false;
  }
  bool ok = true;
  auto one = [&](const auto& field)
  {
    if (!ok)
    {
      return;
    }
    using Member = std::remove_cvref_t<decltype(out.*(field.member))>;
    simdjson::dom::element child;
    if (obj.at_key(field.key).get(child) != simdjson::SUCCESS)
    {
      if constexpr (IsOptional<Member>::value)
      {
        (out.*(field.member)) = std::nullopt;
      }
      else
      {
        err = "missing";
        prefixKey(err, field.key);
        ok = false;
      }
      return;
    }
    if (!decodeValue(child, out.*(field.member), err))
    {
      prefixKey(err, field.key);
      ok = false;
    }
  };
  std::apply(
      [&](const auto&... f)
      {
        (one(f), ...);
      },
      Schema<T>::fields);
  return ok;
}

template <typename T>
bool decodeValue(simdjson::dom::element e, T& out, std::string& err)
{
  if constexpr (HasCustomDecode<T>)
  {
    return hlDecode(e, out, err);
  }
  else if constexpr (std::is_same_v<T, Decimal>)
  {
    std::string_view sv;
    if (e.get(sv) != simdjson::SUCCESS)
    {
      err = expected("decimal string", e);
      return false;
    }
    if (!Decimal::isDecimal(sv))
    {
      err = notDecimal(sv);
      return false;
    }
    out = Decimal{std::string{sv}};
    return true;
  }
  else if constexpr (std::is_same_v<T, std::string>)
  {
    std::string_view sv;
    if (e.get(sv) != simdjson::SUCCESS)
    {
      err = expected("string", e);
      return false;
    }
    out.assign(sv);
    return true;
  }
  else if constexpr (std::is_same_v<T, Json>)
  {
    out.text = simdjson::minify(e);
    return true;
  }
  else if constexpr (std::is_same_v<T, bool>)
  {
    if (e.get(out) != simdjson::SUCCESS)
    {
      err = expected("bool", e);
      return false;
    }
    return true;
  }
  else if constexpr (std::is_same_v<T, double>)
  {
    if (e.get(out) != simdjson::SUCCESS)
    {
      err = expected("number", e);
      return false;
    }
    return true;
  }
  else if constexpr (std::is_integral_v<T> && std::is_unsigned_v<T>)
  {
    uint64_t wide = 0;
    if (!decodeUint64(e, wide, err))
    {
      return false;
    }
    if (wide > static_cast<uint64_t>(std::numeric_limits<T>::max()))
    {
      err = "integer out of range";
      return false;
    }
    out = static_cast<T>(wide);
    return true;
  }
  else if constexpr (std::is_integral_v<T>)
  {
    int64_t wide = 0;
    if (!decodeInt64(e, wide, err))
    {
      return false;
    }
    if (wide < static_cast<int64_t>(std::numeric_limits<T>::min()) ||
        wide > static_cast<int64_t>(std::numeric_limits<T>::max()))
    {
      err = "integer out of range";
      return false;
    }
    out = static_cast<T>(wide);
    return true;
  }
  else if constexpr (IsOptional<T>::value)
  {
    if (e.is_null())
    {
      out = std::nullopt;
      return true;
    }
    out.emplace();
    return decodeValue(e, *out, err);
  }
  else if constexpr (IsVector<T>::value)
  {
    simdjson::dom::array arr;
    if (e.get(arr) != simdjson::SUCCESS)
    {
      err = expected("array", e);
      return false;
    }
    out.clear();
    out.reserve(arr.size());
    size_t i = 0;
    for (simdjson::dom::element item : arr)
    {
      // std::vector<bool> hands out a proxy, not a reference to an element.
      if constexpr (std::is_same_v<typename T::value_type, bool>)
      {
        bool value = false;
        if (!decodeValue(item, value, err))
        {
          prefixIndex(err, i);
          return false;
        }
        out.push_back(value);
      }
      else if (!decodeValue(item, out.emplace_back(), err))
      {
        prefixIndex(err, i);
        return false;
      }
      ++i;
    }
    return true;
  }
  else if constexpr (IsStringMap<T>::value)
  {
    simdjson::dom::object obj;
    if (e.get(obj) != simdjson::SUCCESS)
    {
      err = expected("object", e);
      return false;
    }
    out.clear();
    for (auto kv : obj)
    {
      typename T::mapped_type value{};
      if (!decodeValue(kv.value, value, err))
      {
        prefixKey(err, kv.key);
        return false;
      }
      out.emplace(std::string{kv.key}, std::move(value));
    }
    return true;
  }
  else if constexpr (IsTupleLike<T>::value)
  {
    simdjson::dom::array arr;
    if (e.get(arr) != simdjson::SUCCESS)
    {
      err = expected("array", e);
      return false;
    }
    if (arr.size() < std::tuple_size_v<T>)
    {
      err = "expected array of at least " + std::to_string(std::tuple_size_v<T>) + ", got " +
            std::to_string(arr.size());
      return false;
    }
    return decodeTuple(arr, out, err, std::make_index_sequence<std::tuple_size_v<T>>{});
  }
  else if constexpr (HasSchema<T>)
  {
    return decodeObject(e, out, err);
  }
  else
  {
    static_assert(sizeof(T) == 0, "no hl::Schema, hlDecode or built-in rule for this type");
    return false;
  }
}

}  // namespace detail

// On failure returns false with err set to the path and the reason, e.g.
// "marginSummary.accountValue: expected decimal string, got number"; out is
// then partly filled and must not be used.
template <typename T>
bool decode(simdjson::dom::element e, T& out, std::string& err)
{
  return detail::decodeValue(e, out, err);
}

// On failure the value is a default T. Text that is not JSON (the venue
// answers some failures with a plain sentence) is reported as "not JSON: "
// with its first bytes. An integer wider than 64 bits anywhere in the
// document, even under an unlisted key, fails the whole document as
// "unsupported number in JSON: ".
template <typename T>
Result<T> parse(std::string_view json)
{
  Result<T> r;
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  if (const auto code = parser.parse(json.data(), json.size()).get(root); code != simdjson::SUCCESS)
  {
    r.error = detail::parseFailure(json, code);
    return r;
  }
  if (!decode(root, r.value, r.error))
  {
    r.value = T{};
    if (r.error.empty())
    {
      r.error = "decode failed";
    }
  }
  return r;
}

// Escapes s as the inside of a JSON string, without quotes. Invalid UTF-8
// bytes become U+FFFD, so the output is always valid JSON.
void appendEscaped(std::string& out, std::string_view s);

namespace detail
{
// Integral types except bool and the character types.
template <typename T>
concept JsonInteger =
    std::is_integral_v<T> && !std::is_same_v<T, bool> && !std::is_same_v<T, char> &&
    !std::is_same_v<T, signed char> && !std::is_same_v<T, unsigned char> &&
    !std::is_same_v<T, wchar_t> && !std::is_same_v<T, char8_t> && !std::is_same_v<T, char16_t> &&
    !std::is_same_v<T, char32_t>;
}  // namespace detail

// Builds a compact JSON object with keys in insertion order. The order matters:
// an action is signed over its msgpack encoding, which keeps key order.
//
// A key added twice is written twice. Floating point, char and nullptr are
// deleted on purpose: pass a decimal as a Decimal or a string, null via addNull.
class JsonObject
{
 public:
  JsonObject& add(std::string_view key, std::string_view value);
  JsonObject& add(std::string_view key, const char* value)
  {
    return add(key, std::string_view{value});
  }
  JsonObject& add(std::string_view key, const std::string& value)
  {
    return add(key, std::string_view{value});
  }
  JsonObject& add(std::string_view key, bool value);
  template <detail::JsonInteger T>
  JsonObject& add(std::string_view key, T value)
  {
    if constexpr (std::is_unsigned_v<T>)
    {
      return addUnsigned(key, static_cast<uint64_t>(value));
    }
    else
    {
      return addSigned(key, static_cast<int64_t>(value));
    }
  }
  JsonObject& add(std::string_view key, const Decimal& value) { return add(key, value.text()); }
  JsonObject& add(std::string_view, double) = delete;
  JsonObject& add(std::string_view, float) = delete;
  JsonObject& add(std::string_view, char) = delete;
  JsonObject& add(std::string_view, std::nullptr_t) = delete;
  JsonObject& addNull(std::string_view key);
  // json is written as is; an empty one is written as null.
  JsonObject& addRaw(std::string_view key, std::string_view json);

  template <typename T>
  JsonObject& addIf(bool cond, std::string_view key, const T& value)
  {
    if (cond)
    {
      add(key, value);
    }
    return *this;
  }

  template <typename T>
  JsonObject& addOpt(std::string_view key, const std::optional<T>& value)
  {
    if (value)
    {
      add(key, *value);
    }
    return *this;
  }

  std::string str() const { return _body + "}"; }

 private:
  void key(std::string_view k);
  JsonObject& addSigned(std::string_view key, int64_t value);
  JsonObject& addUnsigned(std::string_view key, uint64_t value);

  std::string _body{"{"};
};

// Same value rules as JsonObject.
class JsonArray
{
 public:
  // An empty value is written as null.
  JsonArray& addRaw(std::string_view json);
  JsonArray& add(std::string_view value);
  JsonArray& add(const char* value) { return add(std::string_view{value}); }
  JsonArray& add(const std::string& value) { return add(std::string_view{value}); }
  JsonArray& add(bool value);
  template <detail::JsonInteger T>
  JsonArray& add(T value)
  {
    if constexpr (std::is_unsigned_v<T>)
    {
      return addUnsigned(static_cast<uint64_t>(value));
    }
    else
    {
      return addSigned(static_cast<int64_t>(value));
    }
  }
  JsonArray& add(const Decimal& value) { return add(std::string_view{value.text()}); }
  JsonArray& add(double) = delete;
  JsonArray& add(float) = delete;
  JsonArray& add(char) = delete;
  JsonArray& add(std::nullptr_t) = delete;
  JsonArray& addNull();

  std::string str() const { return _body + "]"; }

 private:
  void sep();
  JsonArray& addSigned(int64_t value);
  JsonArray& addUnsigned(uint64_t value);

  std::string _body{"["};
};

}  // namespace lrvx::hl

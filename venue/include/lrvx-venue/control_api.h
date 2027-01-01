/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/control_plane.h"
#include "lrvx-venue/decimal_wire.h"
#include "lrvx-venue/fixed_point_text.h"
#include "lrvx-venue/symbol_scales.h"
#include "lrvx/util/c_locale_number.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace lrvx::venue
{

// One parsed control request: the fields the caller named, the registry a verb
// validates against, and the journaled path a mutation travels. Both the
// built-in verbs and the methods a deployment registers read a request through
// this, so an added verb inherits the rule the built-ins follow rather than
// re-deriving it -- a field nobody named stays absent instead of becoming a
// zero.
class ControlRequest
{
 public:
  using Fields = std::unordered_map<std::string, std::string>;
  using CommandSink = std::function<void(const InboundCommand&)>;

  ControlRequest(const Fields& fields, InstrumentRegistry& reg, const CommandSink& sink)
      : fields_(fields), reg_(reg), sink_(sink)
  {
  }

  InstrumentRegistry& registry() const noexcept { return reg_; }

  // The journaling rule, in one call. A verb that changes engine state forwards
  // the record that reproduces the change on replay; a verb that only reads
  // never calls this. A deployment that wired no sink is the read-only case.
  void forward(const InboundCommand& cmd) const
  {
    if (sink_)
    {
      sink_(cmd);
    }
  }

  std::string text(const char* k) const
  {
    auto it = fields_.find(k);
    return it == fields_.end() ? std::string{} : it->second;
  }

  bool present(const char* k) const
  {
    return fields_.count(k) != 0;
  }

  // Numeric accessors that fail instead of guessing.
  //
  // The old accessors read a missing key as an empty string and handed it to
  // strtod, which answers zero. A request that mentioned a symbol and nothing
  // else therefore came back ok having written zeros over a live price band --
  // the collar an operator believed was in place, removed by a request that
  // never named a price. The REST codec next door states the rule these follow:
  // a field is what the caller wrote, never a guessed default.
  //
  // The same accessors also bound the value. A number past the fixed-point
  // range has no representable answer, so it is rejected at the perimeter
  // rather than saturated into a limit nobody asked for. So is one finer than
  // the last digit: the smallest would round to zero, and a zero limit means no
  // limit, a zero size the whole position.

  bool doubleField(const char* k,
                   double& out) const
  {
    auto it = fields_.find(k);
    if (it == fields_.end() || it->second.empty())
    {
      return false;
    }
    const std::string& s = it->second;
    char* end = nullptr;
    errno = 0;
    const double v = lrvx::util::strtodC(s.c_str(), &end);
    if (end != s.c_str() + s.size())
    {
      return false;  // trailing text, or not a number at all
    }
    if (!std::isfinite(v) || errno == ERANGE)
    {
      return false;  // inf / nan, however they were spelled, or 1e-400 read as 0
    }
    out = v;
    return true;
  }

  // At `scale`, which for a price or a quantity is the one of its instrument. A
  // number with more digits than the instrument carries fails: rounding it would
  // set a limit nobody wrote.
  template <class D>
  bool decimalField(const char* k, D& out, int64_t scale) const
  {
    const auto it = fields_.find(k);
    if (it == fields_.end())
    {
      return false;
    }
    const bool negative = it->second.starts_with('-');
    const bool sign = negative || it->second.starts_with('+');
    int64_t raw = 0;
    if (!exactRaw(std::string_view(it->second).substr(sign ? 1 : 0), raw, scale))
    {
      return false;
    }
    out = D::fromRaw(negative ? -raw : raw);
    return true;
  }

  // A size or a limit: a decimal that is not below zero.
  template <class D>
  bool nonNegativeField(const char* k, D& out, int64_t scale) const
  {
    D value{};
    if (!decimalField(k, value, scale) || value.raw() < 0)
    {
      return false;
    }
    out = value;
    return true;
  }

  // Present-and-valid, or absent. Only a present-but-unparseable value fails,
  // which keeps the documented "omitted means unset" fields working.
  template <class D>
  bool optionalDecimalField(const char* k, D& out, int64_t scale) const
  {
    return !present(k) || decimalField(k, out, scale);
  }

  // The scales of a listed instrument; of one nobody listed, which the command
  // is then refused for, the usual ones.
  SymbolScale scaleOf(SymbolId symbol) const
  {
    const SymbolConfig* c = reg_.get(symbol);
    return c == nullptr ? SymbolScale{} : SymbolScale{c->priceScale, c->qtyScale};
  }

  bool i64Field(const char* k,
                int64_t& out) const
  {
    auto it = fields_.find(k);
    if (it == fields_.end() || it->second.empty())
    {
      return false;
    }
    const std::string& s = it->second;
    char* end = nullptr;
    errno = 0;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (end != s.c_str() + s.size() || errno == ERANGE)
    {
      return false;
    }
    out = static_cast<int64_t>(v);
    return true;
  }

  bool u64Field(const char* k,
                uint64_t& out) const
  {
    auto it = fields_.find(k);
    // strtoull skips spaces and wraps a minus sign: " -11" was account 2^64-11.
    if (it == fields_.end() || it->second.empty() || it->second.find('-') != std::string::npos)
    {
      return false;
    }
    const std::string& s = it->second;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end != s.c_str() + s.size() || errno == ERANGE)
    {
      return false;
    }
    out = static_cast<uint64_t>(v);
    return true;
  }

  // Same rule for the flags. "halt" defaulted a missing key to resume and
  // "delist" defaulted it to delist, so the two opposite guesses lived one
  // handler apart.
  bool boolField(const char* k,
                 bool& out) const
  {
    auto it = fields_.find(k);
    if (it == fields_.end())
    {
      return false;
    }
    if (it->second == "true")
    {
      out = true;
      return true;
    }
    if (it->second == "false")
    {
      out = false;
      return true;
    }
    return false;
  }

  bool symbolField(const char* k,
                   SymbolId& out) const
  {
    uint64_t v = 0;
    if (!u64Field(k, v) || v > (std::numeric_limits<SymbolId>::max)())
    {
      return false;
    }
    out = static_cast<SymbolId>(v);
    return true;
  }

 private:
  // An unsigned number at `scale`, digit by digit: a double in between would
  // round the last ones. Reads what decwire reads, and the other ways to write a
  // number: an exponent, and a point with nothing on one side of it.
  static bool exactRaw(std::string_view t, int64_t& raw, int64_t scale)
  {
    std::string digits;
    int64_t power = decwire::fracDigitsOf(scale);  // the raw is digits * 10^power
    bool number = false;
    bool point = false;
    size_t i = 0;
    for (; i < t.size(); ++i)
    {
      if (t[i] == '.' && !point)
      {
        point = true;
        continue;
      }
      if (t[i] < '0' || t[i] > '9')
      {
        break;
      }
      number = true;
      power -= point ? 1 : 0;
      if (t[i] != '0' || !digits.empty())
      {
        digits += t[i];
      }
    }
    if (!number)
    {
      return false;
    }
    if (i < t.size())
    {
      if (t[i] != 'e' && t[i] != 'E')
      {
        return false;
      }
      std::string_view e = t.substr(i + 1);
      if (e.starts_with('+') && !e.starts_with("+-"))
      {
        e.remove_prefix(1);
      }
      int32_t exponent = 0;
      const auto [end, ec] = std::from_chars(e.data(), e.data() + e.size(), exponent);
      if (ec == std::errc::invalid_argument || end != e.data() + e.size())
      {
        return false;
      }
      if (ec == std::errc::result_out_of_range && !digits.empty())
      {
        return false;  // only a zero is the same number under any exponent
      }
      power += exponent;
    }
    for (; power < 0 && digits.ends_with('0'); ++power)
    {
      digits.pop_back();
    }
    if (digits.empty())
    {
      raw = 0;
      return true;
    }
    if (power < 0 || static_cast<int64_t>(digits.size()) + power > decwire::kMaxFracDigits + 1)
    {
      return false;  // digits the scale does not carry, or past the range
    }
    digits.append(static_cast<size_t>(power), '0');
    return std::from_chars(digits.data(), digits.data() + digits.size(), raw).ec == std::errc{};
  }

  const Fields& fields_;
  InstrumentRegistry& reg_;
  const CommandSink& sink_;
};

// The verbs ControlApi answers itself, each with the fields it reads. A field
// outside its list is refused, so one added to a handler has to be added here.
struct ControlVerb
{
  std::string_view name;
  std::array<std::string_view, 10> fields;
};

inline constexpr ControlVerb kControlVerbs[] = {
    {"listInstrument", {"symbol", "tick", "minPrice", "maxPrice"}},
    {"halt", {"symbol", "halted"}},
    {"session", {"symbol", "open"}},
    {"setFundingSchedule", {"symbol", "intervalNs", "nextFundingNs"}},
    {"setBand", {"symbol", "minPrice", "maxPrice"}},
    {"setTriggerRef", {"symbol", "ref"}},
    {"setStpGroup", {"symbol", "account", "group"}},
    {"setRiskLimits",
     {"symbol", "luldBps", "luldHaltNs", "maxOrderQty", "maxOrderNotional", "maxOpenOrders",
      "maxIcebergPeaks", "maxPositionQty", "initialMarginBps", "maintenanceMarginBps"}},
    {"delist", {"symbol", "delisted"}},
    {"setAdmissionProfile",
     {"symbol", "account", "allowedTypes", "allowedTif", "denyResting", "denyAmend", "denyCancel",
      "denyQuote", "denyNewOrder"}},
    {"snapshotNow", {"symbol"}},
    {"get", {"symbol"}},
    {"list", {}},
    {"setAccountRiskLimits",
     {"symbol", "account", "maxOrderQty", "maxOrderNotional", "maxOpenOrders", "maxPositionQty"}},
    {"adjustPosition", {"symbol", "account", "qtyDelta", "entry", "reason", "note"}},
    {"forceClosePosition", {"symbol", "account", "qty"}}};

class ControlApi
{
 public:
  // Configuration mutations must survive a restart, so every successful
  // mutation is also forwarded as an InboundCommand to `sink` -- the caller
  // wires it into the sequenced/journaled path (and to the live engines). On
  // replay, InstrumentRegistry::apply consumes the same records. A read-only
  // deployment may omit the sink.
  using CommandSink = ControlRequest::CommandSink;

  explicit ControlApi(InstrumentRegistry& reg, CommandSink sink = {})
      : reg_(reg), sink_(std::move(sink))
  {
  }

  // SnapshotNow support: the hook triggers SequencedShard::checkpointNow for
  // the symbol's shard. Deliberately NOT forwarded to the command sink -- a
  // snapshot must never become a journaled, replay-visible record.
  using SnapshotHook = std::function<bool(SymbolId)>;
  void setSnapshotHook(SnapshotHook hook) { snapshotHook_ = std::move(hook); }

  // A verb the deployment adds to this surface. The handler answers the way a
  // built-in does -- ok(), err("..."), or a JSON object of its own -- and
  // reaches the venue through the request: registry() to validate against,
  // forward() for a change that must journal. Nothing in ControlServer or
  // TcpControlServer knows the difference, so a registered verb is served by
  // the existing accept loop and line framing.
  using Method = std::function<std::string(const ControlRequest&)>;

  // Wiring time only. handle() reads the table without a lock, so every
  // registration belongs before a server starts accepting on this api.
  //
  // Refused: an empty name, an empty handler, a name a built-in verb already
  // answers, and a second registration of a name already taken. A registration
  // that silently replaced another -- or that was silently shadowed by a
  // built-in -- routes operator traffic to a handler other than the one whose
  // name was typed.
  bool registerMethod(std::string name, Method handler)
  {
    if (name.empty() || !handler || isBuiltinMethod(name))
    {
      return false;
    }
    return methods_.emplace(std::move(name), std::move(handler)).second;
  }

  // Every verb handle() answers itself. This list is what registerMethod
  // refuses; test_venue_control_methods walks it and fails on a name handle()
  // does not know.
  static constexpr auto kBuiltinMethods = []
  {
    std::array<std::string_view, std::size(kControlVerbs)> names{};
    std::transform(std::begin(kControlVerbs), std::end(kControlVerbs), names.begin(),
                   [](const ControlVerb& verb)
                   {
                     return verb.name;
                   });
    return names;
  }();

  static bool isBuiltinMethod(std::string_view name) { return builtinVerb(name) != nullptr; }

  // The response shapes, so a registered method answers in the same one.
  static std::string ok() { return "{\"ok\":true}"; }
  static std::string err(const char* e) { return std::string("{\"ok\":false,\"error\":\"") + e + "\"}"; }

  std::string handle(const std::string& request)
  {
    std::unordered_map<std::string, std::string> f;
    if (!parse(request, f))
    {
      return err("bad_json");
    }
    const ControlRequest req(f, reg_, sink_);
    const std::string method = req.text("method");
    if (const ControlVerb* verb = builtinVerb(method))
    {
      // A misspelt name is a protection the caller believes was set.
      if (const std::string* name = unknownField(*verb, f))
      {
        return errNaming("unknown_field", "field", *name);
      }
    }

    if (method == "listInstrument")
    {
      SymbolConfig c;
      if (!req.symbolField("symbol", c.id))
      {
        return err("bad_field");
      }
      // The engine of the instrument and every codec were started with its
      // scales, so a request has no field for them.
      const SymbolScale scale = reg_.scales().of(c.id);
      c.priceScale = scale.price;
      c.qtyScale = scale.qty;
      if (!req.optionalDecimalField("tick", c.tickSize, scale.price) ||
          !req.optionalDecimalField("minPrice", c.minPrice, scale.price) ||
          !req.optionalDecimalField("maxPrice", c.maxPrice, scale.price))
      {
        return err("bad_field");
      }
      if (c.minPrice > c.maxPrice && !c.maxPrice.isZero())
      {
        return err("bad_band");
      }
      if (!reg_.listInstrument(c))
      {
        return err("exists");
      }
      forward(InboundCommand{ListInstrument{c.id, {}, c.tickSize, c.lotSize, c.minPrice, c.maxPrice}});
      return ok();
    }
    if (method == "halt")
    {
      SymbolId sym{};
      bool halted = false;
      if (!req.symbolField("symbol", sym) || !req.boolField("halted", halted))
      {
        return err("bad_field");
      }
      if (!reg_.halt(sym, halted))
      {
        return err("unknown_symbol");
      }
      forward(InboundCommand{AdminCmd{sym, halted ? AdminAction::Halt : AdminAction::Resume}});
      return ok();
    }
    if (method == "session")
    {
      // Session boundary. The engine holds the STATE; the CALENDAR that decides
      // when to call this is the operator's -- a scheduler here, not in the
      // matching path. Registry-invisible (a closed session is not instrument
      // configuration), so only the sequenced AdminCmd is forwarded.
      SymbolId sym{};
      bool open = false;
      if (!req.symbolField("symbol", sym) || !req.boolField("open", open))
      {
        return err("bad_field");
      }
      if (reg_.get(sym) == nullptr)
      {
        return err("unknown_symbol");
      }
      forward(InboundCommand{
          AdminCmd{sym, open ? AdminAction::OpenSession : AdminAction::CloseSession}});
      return ok();
    }
    if (method == "setFundingSchedule")
    {
      SymbolId sym{};
      int64_t intervalNs = 0;
      int64_t nextNs = 0;
      if (!req.symbolField("symbol", sym) || !req.i64Field("intervalNs", intervalNs) ||
          !req.i64Field("nextFundingNs", nextNs))
      {
        return err("bad_field");
      }
      if (reg_.get(sym) == nullptr)
      {
        return err("unknown_symbol");
      }
      forward(InboundCommand{
          SetFundingSchedule{sym, {}, DurationNs{intervalNs}, SeqNanos::fromRaw(nextNs)}});
      return ok();
    }
    if (method == "setBand")
    {
      // Both bounds are required. A band is a pair, and half a pair is a
      // request to remove the half that was not named.
      SymbolId sym{};
      Price lo{};
      Price hi{};
      if (!req.symbolField("symbol", sym))
      {
        return err("bad_field");
      }
      const int64_t scale = req.scaleOf(sym).price;
      if (!req.decimalField("minPrice", lo, scale) || !req.decimalField("maxPrice", hi, scale))
      {
        return err("bad_field");
      }
      if (lo > hi)
      {
        return err("bad_band");
      }
      if (!reg_.setPriceBand(sym, lo, hi))
      {
        return err("unknown_symbol");
      }
      forward(InboundCommand{SetBands{sym, {}, lo, hi}});
      return ok();
    }
    if (method == "setTriggerRef")
    {
      SymbolId sym{};
      const std::string refText = req.text("ref");
      if (!req.symbolField("symbol", sym) || (refText != "mark" && refText != "last"))
      {
        return err("bad_field");
      }
      const TriggerRef ref = refText == "mark" ? TriggerRef::Mark : TriggerRef::Last;
      if (!reg_.setTriggerRef(sym, ref))
      {
        return err("unknown_symbol");
      }
      forward(InboundCommand{SetTriggerRef{sym, ref}});
      return ok();
    }
    if (method == "setStpGroup")
    {
      // Firm-group STP membership (group 0 removes it). Engine state, not
      // registry state: the forwarded SetStpGroup rides the sequenced /
      // journaled stream and is re-emitted by checkpoints, so it survives
      // replay and recovery like every other matching-relevant mutation.
      SymbolId sym{};
      uint64_t account = 0;
      uint64_t group = 0;
      if (!req.symbolField("symbol", sym) || !req.u64Field("account", account) ||
          !req.u64Field("group", group))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      forward(InboundCommand{SetStpGroup{sym, {}, account, group}});
      return ok();
    }
    if (method == "setRiskLimits")
    {
      // Only the limits named in the request are touched. Replace-all
      // semantics would let an operator raising a position cap silently zero
      // the fat-finger cap by not mentioning it.
      SymbolId sym{};
      if (!req.symbolField("symbol", sym))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      // Knobs that travel as a pair are named as a pair. Accepting one half
      // writes a zero into the other, which is the silent-cap-removal this
      // mask was introduced to prevent.
      SetRiskLimits r;
      r.symbol = sym;
      int64_t luldBps = 0;
      int64_t luldHaltNs = 0;
      uint64_t maxOpenOrders = 0;
      uint64_t maxIcebergPeaks = 0;
      uint64_t imBps = 0;
      uint64_t mmBps = 0;
      if (req.present("luldBps") || req.present("luldHaltNs"))
      {
        if (!req.i64Field("luldBps", luldBps) || !req.i64Field("luldHaltNs", luldHaltNs) ||
            luldBps < 0 || luldBps > (std::numeric_limits<int32_t>::max)() || luldHaltNs < 0)
        {
          return err("bad_field");
        }
        r.fields |= RiskLimitField::RiskLuld;
        r.luldBps = static_cast<int32_t>(luldBps);
        r.luldHaltNs = DurationNs{luldHaltNs};
      }
      if (req.present("maxOrderQty") || req.present("maxOrderNotional"))
      {
        if (!req.nonNegativeField("maxOrderQty", r.maxOrderQty, req.scaleOf(sym).qty) ||
            !req.nonNegativeField("maxOrderNotional", r.maxOrderNotional, kMoneyScale))
        {
          return err("bad_field");
        }
        r.fields |= RiskLimitField::RiskFatFinger;
      }
      if (req.present("maxOpenOrders"))
      {
        if (!req.u64Field("maxOpenOrders", maxOpenOrders) ||
            maxOpenOrders > (std::numeric_limits<uint32_t>::max)())
        {
          return err("bad_field");
        }
        r.fields |= RiskLimitField::RiskMaxOpenOrders;
        r.maxOpenOrders = static_cast<uint32_t>(maxOpenOrders);
      }
      if (req.present("maxIcebergPeaks"))
      {
        if (!req.u64Field("maxIcebergPeaks", maxIcebergPeaks) ||
            maxIcebergPeaks > (std::numeric_limits<uint32_t>::max)())
        {
          return err("bad_field");
        }
        r.fields |= RiskLimitField::RiskIcebergPeaks;
        r.maxIcebergPeaks = static_cast<uint32_t>(maxIcebergPeaks);
      }
      if (req.present("maxPositionQty"))
      {
        if (!req.nonNegativeField("maxPositionQty", r.maxPositionQty, req.scaleOf(sym).qty))
        {
          return err("bad_field");
        }
        r.fields |= RiskLimitField::RiskMaxPosition;
      }
      if (req.present("initialMarginBps") || req.present("maintenanceMarginBps"))
      {
        if (!req.u64Field("initialMarginBps", imBps) ||
            !req.u64Field("maintenanceMarginBps", mmBps) ||
            imBps > (std::numeric_limits<int32_t>::max)() ||
            mmBps > (std::numeric_limits<int32_t>::max)())
        {
          return err("bad_field");
        }
        r.fields |= RiskLimitField::RiskMargin;
        r.initialMarginBps = static_cast<int32_t>(imBps);
        r.maintenanceMarginBps = static_cast<int32_t>(mmBps);
      }
      if (r.fields == 0)
      {
        return err("no_limits_named");
      }
      forward(InboundCommand{r});
      return ok();
    }
    if (method == "setAccountRiskLimits")
    {
      // The same limits as setRiskLimits, bound to ONE account instead of to
      // the instrument -- what a risk owner above the venue (a prime broker's
      // limit desk, a margin engine) tightens. Sequenced for the reason the
      // record exists: a limit that lived outside the journal is a limit the
      // replay never saw, so an order the live engine refused would be
      // accepted on replay.
      //
      // Masked and paired like its symbol-wide sibling: a request that raises
      // the position cap must not zero the fat-finger cap by not mentioning
      // it, and half a pair is a request to remove the other half.
      SymbolId sym{};
      uint64_t account = 0;
      if (!req.symbolField("symbol", sym) || !req.u64Field("account", account))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      SetAccountRiskLimits r;
      r.symbol = sym;
      r.account = account;
      uint64_t maxOpenOrders = 0;
      if (req.present("maxOrderQty") || req.present("maxOrderNotional"))
      {
        if (!req.nonNegativeField("maxOrderQty", r.maxOrderQty, req.scaleOf(sym).qty) ||
            !req.nonNegativeField("maxOrderNotional", r.maxOrderNotional, kMoneyScale))
        {
          return err("bad_field");
        }
        r.fields |= AccountRiskLimitField::AccountRiskFatFinger;
      }
      if (req.present("maxOpenOrders"))
      {
        if (!req.u64Field("maxOpenOrders", maxOpenOrders) ||
            maxOpenOrders > (std::numeric_limits<uint32_t>::max)())
        {
          return err("bad_field");
        }
        r.fields |= AccountRiskLimitField::AccountRiskMaxOpenOrders;
        r.maxOpenOrders = static_cast<uint32_t>(maxOpenOrders);
      }
      if (req.present("maxPositionQty"))
      {
        if (!req.nonNegativeField("maxPositionQty", r.maxPositionQty, req.scaleOf(sym).qty))
        {
          return err("bad_field");
        }
        r.fields |= AccountRiskLimitField::AccountRiskMaxPosition;
      }
      if (r.fields == 0)
      {
        return err("no_limits_named");
      }
      forward(InboundCommand{r});
      return ok();
    }
    if (method == "delist")
    {
      // Withdraw from trading with no scheduled return: the resting book is
      // pulled, unlike a halt or a session close. Reversible by delist=false.
      SymbolId sym{};
      bool off = false;
      if (!req.symbolField("symbol", sym) || !req.boolField("delisted", off))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      forward(InboundCommand{
          AdminCmd{sym, off ? AdminAction::Delist : AdminAction::Relist}});
      return ok();
    }
    if (method == "setAdmissionProfile")
    {
      // What a counterparty may send. Engine state on the same footing as the
      // STP groups above: the forwarded command is sequenced and journaled, so
      // an entitlement survives replay and recovery rather than living only in
      // whatever process happened to set it.
      //
      // Omitted type/tif lists mean "no restriction on that axis", which is
      // how an operator narrows one dimension without having to enumerate
      // every value of the other.
      SymbolId sym{};
      if (!req.symbolField("symbol", sym))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      uint64_t account = 0;
      if (!req.u64Field("account", account))
      {
        return err("bad_field");
      }
      AdmissionProfile p;
      uint64_t allowedTypes = 0;
      uint64_t allowedTif = 0;
      if ((req.present("allowedTypes") && !req.u64Field("allowedTypes", allowedTypes)) ||
          (req.present("allowedTif") && !req.u64Field("allowedTif", allowedTif)) ||
          allowedTypes > (std::numeric_limits<uint32_t>::max)() ||
          allowedTif > (std::numeric_limits<uint32_t>::max)())
      {
        return err("bad_field");
      }
      p.allowedTypes = static_cast<uint32_t>(allowedTypes);
      p.allowedTif = static_cast<uint32_t>(allowedTif);
      static constexpr std::pair<const char*, uint8_t> kDenyFlags[] = {
          {"denyResting", AdmissionDeny::DenyResting},
          {"denyAmend", AdmissionDeny::DenyAmend},
          {"denyCancel", AdmissionDeny::DenyCancel},
          {"denyQuote", AdmissionDeny::DenyQuote},
          {"denyNewOrder", AdmissionDeny::DenyNewOrder}};
      uint8_t deny = 0;
      for (const auto& [name, bit] : kDenyFlags)
      {
        bool denied = false;
        if (req.present(name) && !req.boolField(name, denied))
        {
          return err("bad_field");
        }
        if (denied)
        {
          deny |= bit;
        }
      }
      p.deny = deny;
      forward(InboundCommand{SetAdmissionProfile{sym, {}, account, p}});
      return ok();
    }
    if (method == "adjustPosition")
    {
      // A position corrected by hand, as a command rather than as a setter --
      // which is the whole reason AdjustPosition is journaled, and until now
      // the only way to send one was to call submit() inside the process.
      //
      // The reason is required. An adjustment carries no fill behind it, so
      // the record IS the explanation: without one, a later reader cannot
      // tell a routine reconciliation from a mistake, and a default would
      // put a plausible-looking word on a correction nobody characterized.
      SymbolId sym{};
      uint64_t account = 0;
      if (!req.symbolField("symbol", sym) || !req.u64Field("account", account))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      AdjustPosition a;
      a.symbol = sym;
      a.accountId = account;
      if (req.present("qtyDelta"))
      {
        Quantity delta{};
        if (!req.decimalField("qtyDelta", delta, req.scaleOf(sym).qty))
        {
          return err("bad_field");
        }
        a.qtyDeltaRaw = delta.raw();  // signed: the correction has a direction
      }
      if (req.present("entry"))
      {
        Price entry{};
        if (!req.nonNegativeField("entry", entry, req.scaleOf(sym).price))
        {
          return err("bad_field");
        }
        a.entryRaw = entry.raw();
      }
      // An entry nobody named stays unset rather than becoming a zero entry,
      // which would make every later PnL on the account wrong; the engine
      // refuses the empty correction too, and answering here keeps a request
      // that says nothing off the journal.
      if (a.qtyDeltaRaw == 0 && a.entryRaw == 0)
      {
        return err("no_adjustment_named");
      }
      if (!adjustReasonOf(req.text("reason"), a.reason))
      {
        return err("bad_reason");
      }
      const std::string note = req.text("note");
      // Truncated rather than refused: the note is commentary on a correction
      // the operator has already decided to make, and the body's length is
      // fixed because it is memcpy'd into the journal like every other.
      const size_t n = note.size() < kAdjustNoteLen - 1 ? note.size() : kAdjustNoteLen - 1;
      for (size_t i = 0; i < n; ++i)
      {
        a.note[i] = note[i];
      }
      forward(InboundCommand{a});
      return ok();
    }
    if (method == "forceClosePosition")
    {
      // Closing a position on someone else's decision: a portfolio-margin
      // model above the per-symbol engines sees the whole basket and this
      // engine sees one symbol, so the engine is not allowed to judge. An
      // unnamed size closes the whole position, which is what the record's
      // qtyRaw == 0 already means.
      SymbolId sym{};
      uint64_t account = 0;
      if (!req.symbolField("symbol", sym) || !req.u64Field("account", account))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      ForceClosePosition fc;
      fc.symbol = sym;
      fc.accountId = account;
      if (req.present("qty"))
      {
        Quantity q{};
        if (!req.nonNegativeField("qty", q, req.scaleOf(sym).qty))
        {
          return err("bad_field");
        }
        // A size, not a direction: which way the close goes is decided by the
        // position, and a signed request here would let an operator name one
        // that contradicts it.
        fc.qtyRaw = q.raw();
      }
      forward(InboundCommand{fc});
      return ok();
    }
    if (method == "snapshotNow")
    {
      SymbolId sym{};
      if (!req.symbolField("symbol", sym))
      {
        return err("bad_field");
      }
      if (!reg_.get(sym))
      {
        return err("unknown_symbol");
      }
      if (!snapshotHook_)
      {
        return err("unsupported");
      }
      return snapshotHook_(sym) ? ok() : err("snapshot_failed");
    }
    if (method == "get")
    {
      SymbolId sym{};
      if (!req.symbolField("symbol", sym))
      {
        return err("bad_field");
      }
      const SymbolConfig* c = reg_.get(sym);
      return c ? instrumentJson(*c) : err("unknown_symbol");
    }
    if (method == "list")
    {
      std::string a = "{\"ok\":true,\"instruments\":[";
      bool first = true;
      for (SymbolId id : reg_.list())
      {
        if (!first)
        {
          a += ",";
        }
        a += std::to_string(id);
        first = false;
      }
      a += "]}";
      return a;
    }
    if (const auto it = methods_.find(method); it != methods_.end())
    {
      return it->second(req);
    }
    // An unknown verb answers with the name it did not know. A bare
    // "unknown_method" reads the same for a typo, a registration that never ran
    // and a request that reached the wrong process, which leaves the caller
    // guessing which of the three it is.
    return errNaming("unknown_method", "method", method);
  }

 private:
  static const ControlVerb* builtinVerb(std::string_view name)
  {
    const auto* const it = std::find_if(std::begin(kControlVerbs), std::end(kControlVerbs),
                                        [name](const ControlVerb& verb)
                                        {
                                          return verb.name == name;
                                        });
    return it == std::end(kControlVerbs) ? nullptr : it;
  }

  // The first name in alphabetical order that the verb does not read, null when
  // it reads them all. A JSON-RPC client adds "jsonrpc" and "id".
  static const std::string* unknownField(const ControlVerb& verb,
                                         const ControlRequest::Fields& fields)
  {
    const std::string* first = nullptr;
    // order: the smallest name wins whatever the order of the map
    for (const auto& [name, value] : fields)
    {
      const bool known = name == "method" || name == "jsonrpc" || name == "id" ||
                         (!name.empty() && std::find(verb.fields.begin(), verb.fields.end(), name) !=
                                               verb.fields.end());
      if (!known && (first == nullptr || name < *first))
      {
        first = &name;
      }
    }
    return first;
  }

  // The five reasons a position is corrected by hand, spelled the way the
  // enum names them. Unknown text is refused rather than mapped to Manual: an
  // operator who typed a reason this venue does not know said something the
  // record cannot carry.
  static bool adjustReasonOf(const std::string& text, AdjustReason& out)
  {
    if (text == "reconciliation")
    {
      out = AdjustReason::Reconciliation;
      return true;
    }
    if (text == "counterpartyReport")
    {
      out = AdjustReason::CounterpartyReport;
      return true;
    }
    if (text == "settlementCorrection")
    {
      out = AdjustReason::SettlementCorrection;
      return true;
    }
    if (text == "migration")
    {
      out = AdjustReason::Migration;
      return true;
    }
    if (text == "manual")
    {
      out = AdjustReason::Manual;
      return true;
    }
    return false;
  }

  void forward(const InboundCommand& cmd)
  {
    if (sink_)
    {
      sink_(cmd);
    }
  }

  static std::string errNaming(const char* error, const char* key, const std::string& name)
  {
    return std::string("{\"ok\":false,\"error\":\"") + error + "\",\"" + key + "\":\"" + echo(name) +
           "\"}";
  }

  // The name is caller input on its way back out, so it is cut and escaped: a
  // response is JSON before it is a diagnostic. Anything outside printable
  // ASCII travels as a \uXXXX escape, which also keeps the cut from splitting
  // an escape in half.
  static std::string echo(const std::string& name)
  {
    static constexpr size_t kMaxEcho = 64;
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    const size_t n = name.size() < kMaxEcho ? name.size() : kMaxEcho;
    for (size_t i = 0; i < n; ++i)
    {
      const auto c = static_cast<unsigned char>(name[i]);
      if (c == '"' || c == '\\')
      {
        out += '\\';
        out += static_cast<char>(c);
      }
      else if (c < 0x20 || c > 0x7e)
      {
        out += "\\u00";
        out += kHex[c >> 4];
        out += kHex[c & 0x0f];
      }
      else
      {
        out += static_cast<char>(c);
      }
    }
    return out;
  }

  // The instrument's prices are raws at the instrument's own price scale, and
  // they are rendered as raws: a double here truncated a one-raw tick to
  // 0.000000 and, under a comma locale, ended the JSON number in the middle.
  static std::string instrumentJson(const SymbolConfig& c)
  {
    return std::string("{\"ok\":true,\"symbol\":") + std::to_string(c.id) +
           ",\"tick\":" + fixedPointToStr(c.tickSize.raw(), c.priceScale) +
           ",\"minPrice\":" + fixedPointToStr(c.minPrice.raw(), c.priceScale) +
           ",\"maxPrice\":" + fixedPointToStr(c.maxPrice.raw(), c.priceScale) +
           ",\"halted\":" + (c.halted ? "true" : "false") +
           ",\"triggerRef\":\"" + (c.triggerRef == TriggerRef::Mark ? "mark" : "last") + "\"}";
  }

  static std::string parseString(const std::string& s, size_t& i)
  {
    std::string out;
    ++i;
    while (i < s.size() && s[i] != '"')
    {
      if (s[i] == '\\' && i + 1 < s.size())
      {
        ++i;
      }
      out += s[i++];
    }
    if (i < s.size())
    {
      ++i;
    }
    return out;
  }

  // The text of an object or an array, up to the bracket that closes it. Cut at
  // its first comma, {"symbol":1,"id":{"a":1,"symbol":2}} was a request for
  // symbol 2.
  static bool parseNested(const std::string& s, size_t& i, std::string& out)
  {
    const size_t st = i;
    std::string closers;
    do
    {
      const char c = s[i];
      if (c == '"')
      {
        parseString(s, i);
        continue;
      }
      if (c == '{' || c == '[')
      {
        closers += c == '{' ? '}' : ']';
      }
      else if (c == '}' || c == ']')
      {
        if (c != closers.back())
        {
          return false;
        }
        closers.pop_back();
      }
      ++i;
    } while (!closers.empty() && i < s.size());
    out = s.substr(st, i - st);
    return closers.empty();
  }

  // One flat object and nothing after it. A name given twice is refused: one of
  // the two values would be dropped, and the answer would still be ok.
  static bool parse(const std::string& s, std::unordered_map<std::string, std::string>& out)
  {
    size_t i = 0;
    const auto isSpace = [](char c)
    { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    auto ws = [&]
    {
      while (i < s.size() && isSpace(s[i]))
      {
        ++i;
      }
    };
    auto closesTheRequest = [&]
    {
      ++i;
      ws();
      return i == s.size();
    };
    ws();
    if (i >= s.size() || s[i] != '{')
    {
      return false;
    }
    ++i;
    ws();
    if (i < s.size() && s[i] == '}')
    {
      return closesTheRequest();
    }
    while (i < s.size())
    {
      ws();
      if (i >= s.size() || s[i] != '"')
      {
        return false;
      }
      const std::string key = parseString(s, i);
      ws();
      if (i >= s.size() || s[i] != ':')
      {
        return false;
      }
      ++i;
      ws();
      std::string val;
      if (i < s.size() && s[i] == '"')
      {
        val = parseString(s, i);
      }
      else if (i < s.size() && (s[i] == '{' || s[i] == '['))
      {
        if (!parseNested(s, i, val))
        {
          return false;
        }
      }
      else
      {
        // A quote ends it too: in "id":7"qty":2 the size was part of the id.
        const size_t st = i;
        i = std::min(s.find_first_of(",\"{}[] \t\r\n", i), s.size());
        val = s.substr(st, i - st);
      }
      if (!out.emplace(key, val).second)
      {
        return false;
      }
      ws();
      if (i < s.size() && s[i] == ',')
      {
        ++i;
        continue;
      }
      if (i < s.size() && s[i] == '}')
      {
        return closesTheRequest();
      }
      return false;
    }
    return false;
  }

  InstrumentRegistry& reg_;
  CommandSink sink_;
  SnapshotHook snapshotHook_;
  std::unordered_map<std::string, Method> methods_;
};

}  // namespace lrvx::venue

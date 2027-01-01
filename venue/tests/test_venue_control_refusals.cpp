/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An operator request the venue does not understand is refused.
//
// An "ok" is read as "the protection is on". A misspelled field, a flag that is
// neither true nor false, a limit outside its range and a number that rounds to
// zero each used to answer ok and leave the protection off.

#include "lrvx-venue/control_api.h"
#include "lrvx-venue/control_plane.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

using VenueConfig = lrvx::venue::SymbolConfig;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

constexpr int32_t kInt32Max = (std::numeric_limits<int32_t>::max)();
constexpr int64_t kInt64Max = (std::numeric_limits<int64_t>::max)();

const std::string kBadField = R"({"ok":false,"error":"bad_field"})";

VenueConfig listed(SymbolId id)
{
  VenueConfig c;
  c.id = id;
  c.tickSize = px(0.01);
  c.minPrice = px(50.0);
  c.maxPrice = px(150.0);
  return c;
}

std::string dump(const InstrumentRegistry& reg)
{
  std::string out;
  for (const SymbolId id : reg.list())
  {
    const VenueConfig& c = *reg.get(id);
    out += std::to_string(id) + ":" + std::to_string(c.tickSize.raw()) + "," +
           std::to_string(c.lotSize.raw()) + "," + std::to_string(c.minPrice.raw()) + "," +
           std::to_string(c.maxPrice.raw()) + "," + (c.halted ? "halted" : "live") + "," +
           (c.triggerRef == TriggerRef::Mark ? "mark" : "last") + ";";
  }
  return out;
}

// Instrument 1 is listed; 2 is free, 9 is never listed.
struct Console
{
  InstrumentRegistry reg{SymbolScales{}};
  std::vector<InboundCommand> forwarded;
  std::vector<SymbolId> snapshots;
  ControlApi api;

  Console() : api(reg, [this](const InboundCommand& c)
                  { forwarded.push_back(c); })
  {
    reg.listInstrument(listed(1));
    api.setSnapshotHook([this](SymbolId s)
                        {
                          snapshots.push_back(s);
                          return true; });
  }

  void expectRefused(const std::string& request, const std::string& answer)
  {
    SCOPED_TRACE(request);
    const std::string before = dump(reg);
    const size_t commands = forwarded.size();
    const size_t hooks = snapshots.size();
    EXPECT_EQ(api.handle(request), answer);
    EXPECT_EQ(forwarded.size(), commands) << "a refused request reached the sink";
    EXPECT_EQ(snapshots.size(), hooks) << "a refused request took a snapshot";
    EXPECT_EQ(dump(reg), before) << "a refused request changed the registry";
  }

  // The one command an accepted request forwards, or nullptr.
  template <class Cmd>
  const Cmd* accept(const std::string& request)
  {
    forwarded.clear();
    EXPECT_EQ(api.handle(request), ControlApi::ok()) << request;
    EXPECT_EQ(forwarded.size(), 1u) << request;
    return forwarded.size() == 1 ? std::get_if<Cmd>(&forwarded.front()) : nullptr;
  }
};

enum class Kind
{
  Plain,
  Decimal
};

struct Field
{
  std::string name;
  std::string value;  // as it is written in the request
  Kind kind{Kind::Plain};
};

using Fields = std::vector<Field>;

std::string quoted(const std::string& raw)
{
  std::string out = "\"";
  for (const char c : raw)
  {
    if (c == '"' || c == '\\')
    {
      out += '\\';
    }
    out += c;
  }
  return out + "\"";
}

std::string request(std::string_view method, const Fields& fields)
{
  std::string out = "{\"method\":" + quoted(std::string(method));
  for (const Field& f : fields)
  {
    out += "," + quoted(f.name) + ":" + f.value;
  }
  return out + "}";
}

std::string unknownField(const std::string& echoed)
{
  return R"({"ok":false,"error":"unknown_field","field":")" + echoed + "\"}";
}

// A built-in command: all of its fields with values it takes together, and what
// that request has to do.
struct Verb
{
  std::string method;
  Fields fields;
  void (*verify)(const Console&, const std::string& answer);
};

template <class Cmd>
const Cmd* only(const Console& c, const std::string& answer)
{
  EXPECT_EQ(answer, ControlApi::ok());
  EXPECT_EQ(c.forwarded.size(), 1u);
  const Cmd* cmd = c.forwarded.size() == 1 ? std::get_if<Cmd>(&c.forwarded.front()) : nullptr;
  EXPECT_NE(cmd, nullptr) << "the wrong command reached the sink";
  return cmd;
}

const std::vector<Verb>& verbs()
{
  static const std::vector<Verb> table = {
      {"listInstrument",
       {{"symbol", "2"},
        {"tick", "0.05", Kind::Decimal},
        {"minPrice", "60", Kind::Decimal},
        {"maxPrice", "140", Kind::Decimal}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<ListInstrument>(c, answer))
         {
           EXPECT_EQ(m->symbol, 2u);
           EXPECT_EQ(m->tickSize, px(0.05));
           EXPECT_EQ(m->minPrice, px(60));
           EXPECT_EQ(m->maxPrice, px(140));
         }
         ASSERT_NE(c.reg.get(2), nullptr);
         EXPECT_EQ(c.reg.get(2)->tickSize, px(0.05));
         EXPECT_EQ(c.reg.get(2)->minPrice, px(60));
         EXPECT_EQ(c.reg.get(2)->maxPrice, px(140));
       }},
      {"halt",
       {{"symbol", "1"}, {"halted", "true"}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<AdminCmd>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->action, AdminAction::Halt);
         }
         EXPECT_TRUE(c.reg.get(1)->halted);
       }},
      {"session",
       {{"symbol", "1"}, {"open", "false"}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<AdminCmd>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->action, AdminAction::CloseSession);
         }
       }},
      {"setFundingSchedule",
       {{"symbol", "1"}, {"intervalNs", "28800000000000"}, {"nextFundingNs", "100"}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<SetFundingSchedule>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->intervalNs.count(), 28'800'000'000'000LL);
           EXPECT_EQ(m->nextFundingNs.raw(), 100);
         }
       }},
      {"setBand",
       {{"symbol", "1"}, {"minPrice", "90", Kind::Decimal}, {"maxPrice", "110", Kind::Decimal}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<SetBands>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->minPrice, px(90));
           EXPECT_EQ(m->maxPrice, px(110));
         }
         EXPECT_EQ(c.reg.get(1)->minPrice, px(90));
         EXPECT_EQ(c.reg.get(1)->maxPrice, px(110));
       }},
      {"setTriggerRef",
       {{"symbol", "1"}, {"ref", "\"mark\""}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<SetTriggerRef>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->ref, TriggerRef::Mark);
         }
         EXPECT_EQ(c.reg.get(1)->triggerRef, TriggerRef::Mark);
       }},
      {"setStpGroup",
       {{"symbol", "1"}, {"account", "11"}, {"group", "77"}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<SetStpGroup>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->account, 11u);
           EXPECT_EQ(m->group, 77u);
         }
       }},
      {"setRiskLimits",
       {{"symbol", "1"},
        {"luldBps", "500"},
        {"luldHaltNs", "1000"},
        {"maxOrderQty", "3", Kind::Decimal},
        {"maxOrderNotional", "400", Kind::Decimal},
        {"maxOpenOrders", "25"},
        {"maxPositionQty", "7.5", Kind::Decimal},
        {"initialMarginBps", "1000"},
        {"maintenanceMarginBps", "600"},
        {"maxIcebergPeaks", "40"}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<SetRiskLimits>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->fields, RiskLimitField::RiskLuld | RiskLimitField::RiskFatFinger |
                                    RiskLimitField::RiskMaxOpenOrders |
                                    RiskLimitField::RiskMaxPosition | RiskLimitField::RiskMargin |
                                    RiskLimitField::RiskIcebergPeaks);
           EXPECT_EQ(m->luldBps, 500);
           EXPECT_EQ(m->luldHaltNs.count(), 1000);
           EXPECT_EQ(m->maxOrderQty, qty(3));
           EXPECT_EQ(m->maxOrderNotional, Volume::fromDouble(400));
           EXPECT_EQ(m->maxOpenOrders, 25u);
           EXPECT_EQ(m->maxPositionQty, qty(7.5));
           EXPECT_EQ(m->initialMarginBps, 1000);
           EXPECT_EQ(m->maintenanceMarginBps, 600);
           EXPECT_EQ(m->maxIcebergPeaks, 40u);
         }
       }},
      {"setAccountRiskLimits",
       {{"symbol", "1"},
        {"account", "11"},
        {"maxOrderQty", "3", Kind::Decimal},
        {"maxOrderNotional", "400", Kind::Decimal},
        {"maxOpenOrders", "25"},
        {"maxPositionQty", "7.5", Kind::Decimal}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<SetAccountRiskLimits>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->account, 11u);
           EXPECT_EQ(m->fields, AccountRiskLimitField::AccountRiskFatFinger |
                                    AccountRiskLimitField::AccountRiskMaxOpenOrders |
                                    AccountRiskLimitField::AccountRiskMaxPosition);
           EXPECT_EQ(m->maxOrderQty, qty(3));
           EXPECT_EQ(m->maxOrderNotional, Volume::fromDouble(400));
           EXPECT_EQ(m->maxOpenOrders, 25u);
           EXPECT_EQ(m->maxPositionQty, qty(7.5));
         }
       }},
      {"delist",
       {{"symbol", "1"}, {"delisted", "true"}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<AdminCmd>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->action, AdminAction::Delist);
         }
       }},
      {"setAdmissionProfile",
       {{"symbol", "1"},
        {"account", "11"},
        {"allowedTypes", "3"},
        {"allowedTif", "6"},
        {"denyResting", "true"},
        {"denyAmend", "false"},
        {"denyCancel", "true"},
        {"denyQuote", "false"},
        {"denyNewOrder", "true"}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<SetAdmissionProfile>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->account, 11u);
           EXPECT_EQ(m->profile.allowedTypes, 3u);
           EXPECT_EQ(m->profile.allowedTif, 6u);
           EXPECT_EQ(m->profile.deny, AdmissionDeny::DenyResting | AdmissionDeny::DenyCancel |
                                          AdmissionDeny::DenyNewOrder);
         }
       }},
      {"adjustPosition",
       {{"symbol", "1"},
        {"account", "11"},
        {"qtyDelta", "-2", Kind::Decimal},
        {"entry", "101.5", Kind::Decimal},
        {"reason", "\"migration\""},
        {"note", "\"ticket 88213\""}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<AdjustPosition>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->accountId, 11u);
           EXPECT_EQ(m->qtyDeltaRaw, -qty(2).raw());
           EXPECT_EQ(m->entryRaw, px(101.5).raw());
           EXPECT_EQ(m->reason, AdjustReason::Migration);
           EXPECT_STREQ(m->note, "ticket 88213");
         }
       }},
      {"forceClosePosition",
       {{"symbol", "1"}, {"account", "11"}, {"qty", "2.5", Kind::Decimal}},
       [](const Console& c, const std::string& answer)
       {
         if (const auto* m = only<ForceClosePosition>(c, answer))
         {
           EXPECT_EQ(m->symbol, 1u);
           EXPECT_EQ(m->accountId, 11u);
           EXPECT_EQ(m->qtyRaw, qty(2.5).raw());
         }
       }},
      {"snapshotNow",
       {{"symbol", "1"}},
       [](const Console& c, const std::string& answer)
       {
         EXPECT_EQ(answer, ControlApi::ok());
         EXPECT_TRUE(c.forwarded.empty());
         EXPECT_EQ(c.snapshots, std::vector<SymbolId>{1});
       }},
      {"get",
       {{"symbol", "1"}},
       [](const Console& c, const std::string& answer)
       {
         EXPECT_EQ(answer.rfind(R"({"ok":true,"symbol":1,"tick":)", 0), 0u) << answer;
         EXPECT_TRUE(c.forwarded.empty());
       }},
      {"list",
       {},
       [](const Console& c, const std::string& answer)
       {
         EXPECT_EQ(answer, R"({"ok":true,"instruments":[1]})");
         EXPECT_TRUE(c.forwarded.empty());
       }},
  };
  return table;
}

const Verb& verb(std::string_view method)
{
  const auto& all = verbs();
  return *std::find_if(all.begin(), all.end(), [&](const Verb& v)
                       { return v.method == method; });
}

bool has(const Fields& fields, const std::string& name)
{
  return std::any_of(fields.begin(), fields.end(), [&](const Field& f)
                     { return f.name == name; });
}

Fields with(Fields fields, const std::string& name, const std::string& value)
{
  for (Field& f : fields)
  {
    if (f.name == name)
    {
      f.value = value;
      return fields;
    }
  }
  fields.push_back({name, value});
  return fields;
}

std::string otherCase(std::string name)
{
  const char c = name[0];
  name[0] = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c - 'A' + 'a');
  return name;
}

// The raw a forwarded command carries for a decimal field of the request.
int64_t rawOf(const InboundCommand& cmd, const std::string& field)
{
  if (const auto* m = std::get_if<ListInstrument>(&cmd))
  {
    return field == "tick"       ? m->tickSize.raw()
           : field == "minPrice" ? m->minPrice.raw()
                                 : m->maxPrice.raw();
  }
  if (const auto* m = std::get_if<SetBands>(&cmd))
  {
    return field == "minPrice" ? m->minPrice.raw() : m->maxPrice.raw();
  }
  if (const auto* m = std::get_if<SetRiskLimits>(&cmd))
  {
    return field == "maxOrderQty"        ? m->maxOrderQty.raw()
           : field == "maxOrderNotional" ? m->maxOrderNotional.raw()
                                         : m->maxPositionQty.raw();
  }
  if (const auto* m = std::get_if<SetAccountRiskLimits>(&cmd))
  {
    return field == "maxOrderQty"        ? m->maxOrderQty.raw()
           : field == "maxOrderNotional" ? m->maxOrderNotional.raw()
                                         : m->maxPositionQty.raw();
  }
  if (const auto* m = std::get_if<AdjustPosition>(&cmd))
  {
    return field == "qtyDelta" ? m->qtyDeltaRaw : m->entryRaw;
  }
  if (const auto* m = std::get_if<ForceClosePosition>(&cmd))
  {
    return m->qtyRaw;
  }
  ADD_FAILURE() << "no decimal field " << field << " in command " << cmd.index();
  return -1;
}

// Calls visit(verb, field name, fields of a request that a small value of this
// field does not break) for every decimal field of every built-in command.
template <class Visit>
void eachDecimalField(Visit visit)
{
  int seen = 0;
  for (const Verb& v : verbs())
  {
    for (const Field& f : v.fields)
    {
      if (f.kind == Kind::Decimal)
      {
        ++seen;
        // An upper bound near zero needs a lower bound that is not above it.
        visit(v, f.name, f.name == "maxPrice" ? with(v.fields, "minPrice", "0") : v.fields);
      }
    }
  }
  EXPECT_EQ(seen, 14);
}

const std::vector<std::string> kRoundsToZero = {
    "4e-9", "0.000000004", "4.9e-9", "-4e-9", "-0.000000004", "1e-300", "-1e-300", "\"4e-9\""};

const std::vector<std::string> kWrittenZero = {"0", "0.0", "-0", "-0.0", "0e5",
                                               "0e-5", "+0", ".0", "0.000000000000"};

const std::vector<std::string> kDenyFlags = {"denyResting", "denyAmend", "denyCancel",
                                             "denyQuote", "denyNewOrder"};

}  // namespace

// ---------------------------------------------------------------------------
// The fields of each command

TEST(VenueControlRefusals, EveryBuiltinCommandHasARowInTheTable)
{
  std::set<std::string> rows;
  for (const Verb& v : verbs())
  {
    EXPECT_TRUE(rows.insert(v.method).second) << v.method << " has two rows";
    EXPECT_TRUE(ControlApi::isBuiltinMethod(v.method)) << v.method << " is not a built-in command";
  }
  for (const std::string_view name : ControlApi::kBuiltinMethods)
  {
    EXPECT_EQ(rows.count(std::string(name)), 1u)
        << name << " has no row: add its fields to verbs()";
  }
}

TEST(VenueControlRefusals, ACommandTakesAllOfItsFieldsTogether)
{
  for (const Verb& v : verbs())
  {
    const std::string req = request(v.method, v.fields);
    SCOPED_TRACE(req);
    Console c;
    v.verify(c, c.api.handle(req));
  }
}

TEST(VenueControlRefusals, JsonRpcAndIdAreAllowedInEveryCommand)
{
  for (const Verb& v : verbs())
  {
    for (const char* id : {"7", "\"req-7\"", "null"})
    {
      Fields fields = v.fields;
      fields.insert(fields.begin(), {"jsonrpc", "\"2.0\""});
      fields.push_back({"id", id});
      const std::string req = request(v.method, fields);
      SCOPED_TRACE(req);
      Console c;
      v.verify(c, c.api.handle(req));
    }
  }
}

TEST(VenueControlRefusals, ACommandRefusesAFieldItDoesNotHave)
{
  for (const Verb& v : verbs())
  {
    for (size_t at = 0; at <= v.fields.size(); ++at)
    {
      Fields fields = v.fields;
      fields.insert(fields.begin() + static_cast<std::ptrdiff_t>(at), {"comment", "\"x\""});
      Console c;
      c.expectRefused(request(v.method, fields), unknownField("comment"));
    }
  }
}

TEST(VenueControlRefusals, AFieldOfAnotherCommandIsUnknown)
{
  Fields all;
  for (const Verb& v : verbs())
  {
    for (const Field& f : v.fields)
    {
      if (!has(all, f.name))
      {
        all.push_back(f);
      }
    }
  }
  for (const Verb& v : verbs())
  {
    for (const Field& f : all)
    {
      if (!has(v.fields, f.name))
      {
        Console c;
        c.expectRefused(request(v.method, with(v.fields, f.name, f.value)), unknownField(f.name));
      }
    }
  }
}

TEST(VenueControlRefusals, FieldNamesAreCaseSensitive)
{
  for (const Verb& v : verbs())
  {
    for (const Field& f : v.fields)
    {
      Fields renamed = v.fields;
      std::find_if(renamed.begin(), renamed.end(), [&](const Field& x)
                   { return x.name == f.name; })
          ->name = otherCase(f.name);
      Console c;
      c.expectRefused(request(v.method, renamed), unknownField(otherCase(f.name)));
      c.expectRefused(request(v.method, with(v.fields, otherCase(f.name), f.value)),
                      unknownField(otherCase(f.name)));
    }
    for (const char* name : {"Id", "ID", "JSONRPC", "jsonRpc", "Method"})
    {
      Console c;
      c.expectRefused(request(v.method, with(v.fields, name, "1")), unknownField(name));
    }
  }
}

TEST(VenueControlRefusals, AMisspelledFieldIsNamedInTheAnswer)
{
  const std::vector<std::pair<std::string, std::string>> cases = {
      {R"({"method":"setAccountRiskLimits","symbol":1,"account":11,"maxOpenOrders":5,"maxPosition":10})",
       "maxPosition"},
      {R"({"method":"setAccountRiskLimits","symbol":1,"account":11,"maxPosition":10})", "maxPosition"},
      {R"({"method":"setRiskLimits","symbol":1,"maxOpenOrders":5,"maxPosition":10})", "maxPosition"},
      {R"({"method":"setRiskLimits","symbol":1,"luldBps":500,"luldHaltNs":1000,"account":11})",
       "account"},
      {R"({"method":"forceClosePosition","symbol":1,"account":11,"quantity":2})", "quantity"},
      {R"({"method":"adjustPosition","symbol":1,"account":11,"qtyDelta":-2,"price":100,"reason":"manual"})",
       "price"},
      {R"({"method":"setAdmissionProfile","symbol":1,"account":11,"denyNewOrders":true})",
       "denyNewOrders"},
      {R"({"method":"setAdmissionProfile","symbol":1,"account":11,"allowedTifs":6})", "allowedTifs"},
      {R"({"method":"listInstrument","symbol":2,"tick":0.01,"lot":0.001})", "lot"},
      {R"({"method":"listInstrument","symbol":2,"tickSize":0.01})", "tickSize"},
      {R"({"method":"setBand","symbol":1,"minPrice":90,"maxPrice":110,"tick":0.05})", "tick"},
      {R"({"method":"list","symbol":1})", "symbol"},
      // A JSON-RPC client that puts the fields of the command under "params".
      {R"({"jsonrpc":"2.0","id":1,"method":"halt","params":{"symbol":1,"halted":true}})", "params"},
  };
  for (const auto& [req, field] : cases)
  {
    Console c;
    c.expectRefused(req, unknownField(field));
  }
}

TEST(VenueControlRefusals, TheFirstUnknownNameInAlphabeticalOrderIsNamed)
{
  // Two are prefixes of others, one sorts before every field of the command.
  std::vector<std::string> names = {"aaa", "maxPos", "maxPosition", "quantity", "zone"};
  do
  {
    Fields fields = verb("setAccountRiskLimits").fields;
    for (size_t i = 0; i < names.size(); ++i)
    {
      fields.insert(fields.begin() + static_cast<std::ptrdiff_t>(i), {names[i], "1"});
    }
    Console c;
    c.expectRefused(request("setAccountRiskLimits", fields), unknownField("aaa"));
  } while (std::next_permutation(names.begin(), names.end()));

  Console c;
  c.expectRefused(R"({"method":"list","zone":1,"maxPosition":1,"maxPos":1,"quantity":1})",
                  unknownField("maxPos"));
  c.expectRefused(R"({"method":"list","zone":1,"quantity":1})", unknownField("quantity"));
}

TEST(VenueControlRefusals, TheNameIsCutAndEscapedLikeTheNameOfAnUnknownMethod)
{
  const std::vector<std::string> names = {
      "say \"hi\"",
      "back\\slash",
      std::string("line\nbreak\r\t"),
      std::string("\x01\x1f\x7f\x80\xff", 5),
      std::string(63, 'x'),
      std::string(64, 'x'),
      std::string(65, 'x'),
      std::string(400, 'x'),
      std::string(100, '"'),
      std::string(63, 'x') + "\n\n",
      "\"}{\"ok\":true",
  };
  for (const std::string& name : names)
  {
    Console c;
    const std::string method = c.api.handle("{\"method\":" + quoted(name) + "}");
    const std::string head = R"({"ok":false,"error":"unknown_method","method":")";
    ASSERT_EQ(method.rfind(head, 0), 0u) << method;
    const std::string echoed = method.substr(head.size(), method.size() - head.size() - 2);
    c.expectRefused(request("halt", with(verb("halt").fields, name, "1")), unknownField(echoed));
  }

  Console c;
  c.expectRefused(R"({"method":"list","say \"hi\"":1})", unknownField("say \\\"hi\\\""));
  c.expectRefused("{\"method\":\"list\",\"a\nb\xff\":1}", unknownField("a\\u000ab\\u00ff"));
  c.expectRefused(request("list", {{std::string(65, 'x'), "1"}}), unknownField(std::string(64, 'x')));
}

// Neither may read as "nothing unknown here" or as the known name it starts with.
TEST(VenueControlRefusals, AnEmptyNameAndANameWithAZeroByteAreUnknown)
{
  Console c;
  c.expectRefused(request("list", {{"", "1"}}), unknownField(""));
  c.expectRefused(request("halt", with(verb("halt").fields, "", "1")), unknownField(""));

  const std::string name("halted\0x", 8);
  c.expectRefused(request("halt", with(verb("halt").fields, name, "1")),
                  unknownField("halted\\u0000x"));
  c.expectRefused(request("halt", with(verb("halt").fields, std::string("id\0", 3), "1")),
                  unknownField("id\\u0000"));
}

TEST(VenueControlRefusals, TheUnknownFieldIsReportedBeforeAnyOtherRefusal)
{
  struct Case
  {
    std::string method;
    Fields fields;
    std::string error;
  };
  const std::vector<Case> cases = {
      {"halt", {{"symbol", "9"}, {"halted", "true"}}, "unknown_symbol"},
      {"halt", {{"symbol", "1"}, {"halted", "1"}}, "bad_field"},
      {"halt", {}, "bad_field"},
      {"get", {{"symbol", "9"}}, "unknown_symbol"},
      {"listInstrument", {{"symbol", "1"}}, "exists"},
      {"listInstrument", {{"symbol", "2"}, {"minPrice", "9"}, {"maxPrice", "8"}}, "bad_band"},
      {"setBand", {{"symbol", "1"}, {"minPrice", "9"}, {"maxPrice", "8"}}, "bad_band"},
      {"setBand", {{"symbol", "1"}, {"minPrice", "1e300"}, {"maxPrice", "8"}}, "bad_field"},
      {"setRiskLimits", {{"symbol", "1"}}, "no_limits_named"},
      {"setRiskLimits", {{"symbol", "9"}, {"maxOpenOrders", "x"}}, "unknown_symbol"},
      {"setAccountRiskLimits", {{"symbol", "1"}, {"account", "1"}}, "no_limits_named"},
      {"setAdmissionProfile", {{"symbol", "9"}, {"account", "1"}}, "unknown_symbol"},
      {"adjustPosition", {{"symbol", "1"}, {"account", "1"}}, "no_adjustment_named"},
      {"adjustPosition", {{"symbol", "1"}, {"account", "1"}, {"qtyDelta", "1"}}, "bad_reason"},
      {"forceClosePosition", {{"symbol", "9"}, {"account", "1"}}, "unknown_symbol"},
      {"snapshotNow", {{"symbol", "9"}}, "unknown_symbol"},
  };
  for (const Case& k : cases)
  {
    Console c;
    c.expectRefused(request(k.method, k.fields), ControlApi::err(k.error.c_str()));
    c.expectRefused(request(k.method, with(k.fields, "comment", "1")), unknownField("comment"));
  }

  InstrumentRegistry reg{SymbolScales{}};
  reg.listInstrument(listed(1));
  ControlApi noHook(reg);
  EXPECT_EQ(noHook.handle(R"({"method":"snapshotNow","symbol":1})"), ControlApi::err("unsupported"));
  EXPECT_EQ(noHook.handle(R"({"method":"snapshotNow","symbol":1,"comment":1})"),
            unknownField("comment"));
}

TEST(VenueControlRefusals, ARequestThatIsNotAnObjectIsStillBadJson)
{
  Console c;
  for (const char* req : {R"({"method":"list","comment":1)", R"({"method":"list","comment"})",
                          R"({"method":"list","comment":1,})", "comment", ""})
  {
    c.expectRefused(req, ControlApi::err("bad_json"));
  }
}

TEST(VenueControlRefusals, AnUnknownCommandIsNamedWhateverFieldsItHas)
{
  Console c;
  const auto unknownMethod = [](const std::string& name)
  { return R"({"ok":false,"error":"unknown_method","method":")" + name + "\"}"; };
  c.expectRefused(R"({"method":"parkInstrument","symbol":1,"comment":1})",
                  unknownMethod("parkInstrument"));
  c.expectRefused(R"({"method":"Halt","symbol":1,"halted":true,"comment":1})", unknownMethod("Halt"));
  c.expectRefused(R"({"symbol":1,"halted":true,"comment":1})", unknownMethod(""));
  c.expectRefused(R"({"Method":"halt","symbol":1,"halted":true})", unknownMethod(""));
}

TEST(VenueControlRefusals, ARegisteredMethodReceivesEveryField)
{
  Console c;
  std::string seen;
  ASSERT_TRUE(c.api.registerMethod(
      "parkInstrument", [&seen](const ControlRequest& req)
      {
        for (const char* name : {"method", "jsonrpc", "id", "symbol", "comment", "maxPosition", ""})
        {
          seen += req.present(name) ? req.text(name) + "|" : "absent|";
        }
        req.forward(InboundCommand{AdminCmd{1, AdminAction::Halt}});
        return ControlApi::ok(); }));

  EXPECT_EQ(c.api.handle(R"({"jsonrpc":"2.0","id":7,"method":"parkInstrument","symbol":1,)"
                         R"("comment":"two weeks","maxPosition":10,"":"blank"})"),
            ControlApi::ok());
  EXPECT_EQ(seen, "parkInstrument|2.0|7|1|two weeks|10|blank|");
  EXPECT_EQ(c.forwarded.size(), 1u);
}

// ---------------------------------------------------------------------------
// Flags of setAdmissionProfile

TEST(VenueControlRefusals, EachDenyFlagSetsItsOwnRight)
{
  const std::vector<uint8_t> bits = {AdmissionDeny::DenyResting, AdmissionDeny::DenyAmend,
                                     AdmissionDeny::DenyCancel, AdmissionDeny::DenyQuote,
                                     AdmissionDeny::DenyNewOrder};
  const Fields account = {{"symbol", "1"}, {"account", "11"}};
  Console c;
  for (size_t i = 0; i < kDenyFlags.size(); ++i)
  {
    // The parser does not keep the quotes, so "true" is the same request as true.
    for (const auto& [value, deny] : std::vector<std::pair<std::string, uint8_t>>{
             {"true", bits[i]}, {"\"true\"", bits[i]}, {"false", 0}, {"\"false\"", 0}})
    {
      const std::string req = request("setAdmissionProfile", with(account, kDenyFlags[i], value));
      const auto* m = c.accept<SetAdmissionProfile>(req);
      ASSERT_NE(m, nullptr) << req;
      EXPECT_EQ(m->profile.deny, deny) << req;
    }
  }
  const auto* none = c.accept<SetAdmissionProfile>(request("setAdmissionProfile", account));
  ASSERT_NE(none, nullptr);
  EXPECT_EQ(none->profile.deny, 0) << "an absent flag is not denied";
}

TEST(VenueControlRefusals, ADenyFlagThatIsNeitherTrueNorFalseIsRefused)
{
  for (const std::string& flag : kDenyFlags)
  {
    for (const char* value : {"1", "0", "\"True\"", "True", "TRUE", "\"False\"", "null", "\"\"", "",
                              "\"yes\"", "\"true \"", "\" true\"", "truefalse", "tru"})
    {
      Console c;
      c.expectRefused(request("setAdmissionProfile",
                              {{"symbol", "1"}, {"account", "11"}, {flag, value}}),
                      kBadField);
      c.expectRefused(request("setAdmissionProfile",
                              with(verb("setAdmissionProfile").fields, flag, value)),
                      kBadField);
    }
  }
}

// ---------------------------------------------------------------------------
// Limits out of range

TEST(VenueControlRefusals, ThePriceBandTakesItsWholeRange)
{
  Console c;
  for (const auto& [text, value] : std::vector<std::pair<std::string, int32_t>>{
           {"0", 0}, {"-0", 0}, {"1", 1}, {"2147483646", kInt32Max - 1}, {"2147483647", kInt32Max}})
  {
    const auto* m = c.accept<SetRiskLimits>(
        R"({"method":"setRiskLimits","symbol":1,"luldHaltNs":1000,"luldBps":)" + text + "}");
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->fields, RiskLimitField::RiskLuld);
    EXPECT_EQ(m->luldBps, value);
    EXPECT_EQ(m->luldHaltNs.count(), 1000);
  }
  for (const auto& [text, value] : std::vector<std::pair<std::string, int64_t>>{
           {"0", 0}, {"-0", 0}, {"1", 1}, {"4294967296", 4294967296}, {"9223372036854775807", kInt64Max}})
  {
    const auto* m = c.accept<SetRiskLimits>(
        R"({"method":"setRiskLimits","symbol":1,"luldBps":500,"luldHaltNs":)" + text + "}");
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->fields, RiskLimitField::RiskLuld);
    EXPECT_EQ(m->luldBps, 500);
    EXPECT_EQ(m->luldHaltNs.count(), value);
  }
}

TEST(VenueControlRefusals, ABandWidthOutOfRangeIsRefused)
{
  // Cut to 32 bits these are -2147483648, 0, 1, 500, -1, and 0.
  for (const char* value : {"2147483648", "4294967296", "4294967297", "4294967796",
                            "9223372036854775807", "-4294967296", "-1", "-500", "-2147483648",
                            "-9223372036854775808", "9223372036854775808", "500.5", ""})
  {
    Console c;
    c.expectRefused(request("setRiskLimits", {{"symbol", "1"}, {"luldBps", value}, {"luldHaltNs", "1000"}}),
                    kBadField);
    c.expectRefused(request("setRiskLimits", with(verb("setRiskLimits").fields, "luldBps", value)),
                    kBadField);
  }
}

TEST(VenueControlRefusals, ANegativePauseIsRefused)
{
  for (const char* value : {"-1", "-1000", "-9223372036854775808", "9223372036854775808"})
  {
    Console c;
    c.expectRefused(request("setRiskLimits", {{"symbol", "1"}, {"luldBps", "500"}, {"luldHaltNs", value}}),
                    kBadField);
    c.expectRefused(request("setRiskLimits", with(verb("setRiskLimits").fields, "luldHaltNs", value)),
                    kBadField);
  }
}

TEST(VenueControlRefusals, ALimitBelowZeroIsRefused)
{
  for (const char* method : {"setRiskLimits", "setAccountRiskLimits"})
  {
    for (const char* limit : {"maxOrderQty", "maxOrderNotional", "maxPositionQty"})
    {
      for (const char* value : {"-1", "-0.00000001", "-5e-9", "-250.5", "\"-1\""})
      {
        Console c;
        c.expectRefused(request(method, with(verb(method).fields, limit, value)), kBadField);
      }
    }
    // The other half of the pair is "no limit" and does not excuse this one.
    const Fields target = {{"symbol", "1"}};
    const Fields named = std::string(method) == "setRiskLimits" ? target : with(target, "account", "11");
    Console c;
    c.expectRefused(request(method, with(with(named, "maxOrderQty", "0"), "maxOrderNotional", "-1")),
                    kBadField);
    c.expectRefused(request(method, with(with(named, "maxOrderQty", "-1"), "maxOrderNotional", "0")),
                    kBadField);
    c.expectRefused(request(method, with(named, "maxPositionQty", "-1")), kBadField);
  }
}

// ---------------------------------------------------------------------------
// A value that rounds to zero

TEST(VenueControlRefusals, ADecimalThatRoundsToZeroIsRefusedInEveryField)
{
  eachDecimalField([](const Verb& v, const std::string& field, const Fields& fields)
                   {
                     for (const std::string& value : kRoundsToZero)
                     {
                       Console c;
                       c.expectRefused(request(v.method, with(fields, field, value)), kBadField);
                     } });
}

// strtod answers 0 for these, the same as for a written zero.
TEST(VenueControlRefusals, ANumberTooSmallForADoubleIsNotAZero)
{
  const std::string longText = "0." + std::string(400, '0') + "1";
  eachDecimalField([&](const Verb& v, const std::string& field, const Fields& fields)
                   {
                     for (const std::string& value : {std::string("1e-400"), std::string("-1e-400"), longText})
                     {
                       Console c;
                       c.expectRefused(request(v.method, with(fields, field, value)), kBadField);
                     } });
}

TEST(VenueControlRefusals, AWrittenZeroStaysZeroInEveryField)
{
  eachDecimalField([](const Verb& v, const std::string& field, const Fields& fields)
                   {
                     for (const std::string& value : kWrittenZero)
                     {
                       const std::string req = request(v.method, with(fields, field, value));
                       SCOPED_TRACE(req);
                       Console c;
                       EXPECT_EQ(c.api.handle(req), ControlApi::ok());
                       ASSERT_EQ(c.forwarded.size(), 1u);
                       EXPECT_EQ(rawOf(c.forwarded.front(), field), 0);
                     } });
}

TEST(VenueControlRefusals, DigitsPastTheLastDecimalAreRefusedInEveryField)
{
  eachDecimalField([](const Verb& v, const std::string& field, const Fields& fields)
                   {
                     for (const char* value : {"5e-9", "0.000000005", "6e-9", "1.4e-8", "0.000000014",
                                               "1.000000005", "1000000005e-9", "1.00000001e-1"})
                     {
                       Console c;
                       c.expectRefused(request(v.method, with(fields, field, value)), kBadField);
                     } });
}

TEST(VenueControlRefusals, AnExponentIsReadAsTheSameNumberWrittenOut)
{
  const std::pair<const char*, int64_t> cases[] = {
      {"1e-8", 1}, {"0.00000001", 1}, {"0.1e0", 10'000'000}, {"12.34567891E0", 1'234'567'891}, {"1.15e2", 11'500'000'000}, {"100000000000e-3", 10'000'000'000'000'000}, {"1.0000000000000000000e-8", 1}};
  for (const auto& [value, raw] : cases)
  {
    SCOPED_TRACE(value);
    Console c;
    const auto* r = c.accept<SetRiskLimits>(
        request("setRiskLimits", {{"symbol", "1"}, {"maxPositionQty", value}}));
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r->maxPositionQty.raw(), raw);
  }
}

TEST(VenueControlRefusals, ACorrectionThatRoundsToZeroIsNotAMissingOne)
{
  Console c;
  const Fields base = {{"symbol", "1"}, {"account", "11"}, {"reason", "\"manual\""}};
  c.expectRefused(request("adjustPosition", with(base, "qtyDelta", "4e-9")), kBadField);
  c.expectRefused(request("adjustPosition", with(base, "entry", "4e-9")), kBadField);
  c.expectRefused(request("adjustPosition", with(base, "qtyDelta", "0")),
                  ControlApi::err("no_adjustment_named"));
}

TEST(VenueControlRefusals, ARegisteredMethodReadsDecimalsByTheSameRule)
{
  Console c;
  std::string seen;
  ASSERT_TRUE(c.api.registerMethod(
      "readDecimal", [&seen](const ControlRequest& req)
      {
        Price p{};
        Quantity q{};
        Volume v{};
        Price op{};
        Quantity oq{};
        Volume ov{};
        // `value` by reference: arguments are evaluated in no fixed order, and the
        // read fills it.
        const auto show = [&seen](bool read, const auto& value)
        { seen += read ? std::to_string(value.raw()) + "|" : "refused|"; };
        show(req.decimalField("x", p, SymbolScale{}.price), p);
        show(req.decimalField("x", q, SymbolScale{}.qty), q);
        show(req.decimalField("x", v, kMoneyScale), v);
        show(req.optionalDecimalField("x", op, SymbolScale{}.price), op);
        show(req.optionalDecimalField("x", oq, SymbolScale{}.qty), oq);
        show(req.optionalDecimalField("x", ov, kMoneyScale), ov);
        return ControlApi::ok(); }));

  const auto read = [&](const std::string& value)
  {
    seen.clear();
    EXPECT_EQ(c.api.handle(request("readDecimal", {{"x", value}})), ControlApi::ok());
    return seen;
  };
  const auto sixTimes = [](const std::string& s)
  { return s + s + s + s + s + s; };

  for (const std::string& value : kRoundsToZero)
  {
    EXPECT_EQ(read(value), sixTimes("refused|")) << value;
  }
  for (const char* value : {"1e-400", "-1e-400"})
  {
    EXPECT_EQ(read(value), sixTimes("refused|")) << value;
  }
  for (const std::string& value : kWrittenZero)
  {
    EXPECT_EQ(read(value), sixTimes("0|")) << value;
  }
  EXPECT_EQ(read("5e-9"), sixTimes("refused|"));
  EXPECT_EQ(read("1e-8"), sixTimes("1|"));
  // Only the limits of the built-in commands refuse a sign.
  EXPECT_EQ(read("-1e-8"), sixTimes("-1|"));
  EXPECT_EQ(read("-1"), sixTimes("-100000000|"));

  seen.clear();
  EXPECT_EQ(c.api.handle(R"({"method":"readDecimal"})"), ControlApi::ok());
  EXPECT_EQ(seen, "refused|refused|refused|0|0|0|") << "an absent optional field is not an error";
}

// ---------------------------------------------------------------------------
// Requests that were valid before

TEST(VenueControlRefusals, OptionalFieldsMayStillBeLeftOut)
{
  Console c;
  const auto* li = c.accept<ListInstrument>(R"({"method":"listInstrument","symbol":2})");
  ASSERT_NE(li, nullptr);
  EXPECT_EQ(li->symbol, 2u);
  EXPECT_EQ(li->tickSize, VenueConfig{}.tickSize);
  EXPECT_EQ(li->minPrice, VenueConfig{}.minPrice);
  EXPECT_EQ(li->maxPrice, VenueConfig{}.maxPrice);

  const auto* fc = c.accept<ForceClosePosition>(R"({"method":"forceClosePosition","symbol":1,"account":11})");
  ASSERT_NE(fc, nullptr);
  EXPECT_EQ(fc->qtyRaw, 0);

  const auto* a = c.accept<AdjustPosition>(
      R"({"method":"adjustPosition","symbol":1,"account":11,"entry":100,"reason":"manual"})");
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(a->qtyDeltaRaw, 0);
  EXPECT_EQ(a->entryRaw, px(100).raw());
  EXPECT_STREQ(a->note, "");

  const auto* r = c.accept<SetRiskLimits>(R"({"method":"setRiskLimits","symbol":1,"maxPositionQty":0})");
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->fields, RiskLimitField::RiskMaxPosition);
  EXPECT_TRUE(r->maxPositionQty.isZero());

  const auto* ar = c.accept<SetAccountRiskLimits>(
      R"({"method":"setAccountRiskLimits","symbol":1,"account":11,"maxOrderQty":0,"maxOrderNotional":0})");
  ASSERT_NE(ar, nullptr);
  EXPECT_EQ(ar->fields, AccountRiskLimitField::AccountRiskFatFinger);
  EXPECT_TRUE(ar->maxOrderQty.isZero());
  EXPECT_TRUE(ar->maxOrderNotional.isZero());
}

// The sign is refused for the limits only.
TEST(VenueControlRefusals, NegativeValuesOutsideTheLimitsAreTakenAsBefore)
{
  Console c;
  const auto* f = c.accept<SetFundingSchedule>(
      R"({"method":"setFundingSchedule","symbol":1,"intervalNs":-1,"nextFundingNs":-5})");
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(f->intervalNs.count(), -1);
  EXPECT_EQ(f->nextFundingNs.raw(), -5);

  const auto* b = c.accept<SetBands>(
      R"({"method":"setBand","symbol":1,"minPrice":-40.5,"maxPrice":-1e-8})");
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->minPrice, px(-40.5));
  EXPECT_EQ(b->maxPrice.raw(), -1);
  EXPECT_EQ(c.reg.get(1)->minPrice, px(-40.5));

  const auto* a = c.accept<AdjustPosition>(
      R"({"method":"adjustPosition","symbol":1,"account":11,"qtyDelta":-1e-8,"reason":"manual"})");
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(a->qtyDeltaRaw, -1);
}

// ---------------------------------------------------------------------------
// The protection itself, in an engine behind the control plane

namespace
{

constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr uint64_t OWNER = 1;
constexpr uint64_t OTHER = 2;

struct Venue
{
  Ledger ledger;
  std::vector<OutboundEvent> events;
  InstrumentRegistry reg{SymbolScales{}};
  MatchingEngine<MatchingBook> engine;
  ControlApi api;
  int64_t now{0};
  OrderId lastId{0};

  static VenueConfig config()
  {
    VenueConfig c = listed(1);
    c.minPrice = px(1.0);
    c.maxPrice = px(1000.0);
    c.quoteAsset = QUOTE;
    c.linearPerp = true;
    c.initialMarginBps = 1000;
    return c;
  }

  Venue()
      : engine(config(), [this](const OutboundEvent& e)
               { events.push_back(e); }),
        api(reg, [this](const InboundCommand& c)
            { engine.submit(c, ++now); })
  {
    reg.listInstrument(config());
    ledger.deposit(OWNER, QUOTE, static_cast<Amount>(1000000) * 100000000);
    ledger.deposit(OTHER, QUOTE, static_cast<Amount>(1000000) * 100000000);
    engine.setLedger(&ledger, VENUE_ACCT);
  }

  // The reason this order was refused, or None.
  RejectReason order(uint64_t account, Side side, double price, double quantity)
  {
    return orderAt(now + 1, account, side, price, quantity);
  }

  RejectReason orderAt(int64_t ts, uint64_t account, Side side, double price, double quantity,
                       OrderType type = OrderType::LIMIT)
  {
    NewOrder o;
    o.id = ++lastId;
    o.symbol = 1;
    o.side = side;
    o.type = type;
    o.price = px(price);
    o.quantity = qty(quantity);
    o.accountId = account;
    return submitAt(ts, InboundCommand{o}, o.id);
  }

  RejectReason submitAt(int64_t ts, const InboundCommand& cmd, OrderId id)
  {
    now = ts;
    engine.submit(cmd, now);
    for (const OutboundEvent& e : events)
    {
      if (const auto* r = std::get_if<OrderRejected>(&e); r != nullptr && r->id == id)
      {
        return r->reason;
      }
    }
    return RejectReason::None;
  }

  void ask(const std::string& req, const std::string& answer)
  {
    EXPECT_EQ(api.handle(req), answer) << req;
  }
};

}  // namespace

TEST(VenueControlRefusals, ADeniedAccountStaysDeniedAfterARefusedRequest)
{
  Venue v;
  ASSERT_EQ(v.order(OWNER, Side::BUY, 90, 1), RejectReason::None);
  v.ask(R"({"method":"setAdmissionProfile","symbol":1,"account":1,"denyNewOrder":true})", ControlApi::ok());
  ASSERT_EQ(v.order(OWNER, Side::BUY, 90, 1), RejectReason::NewOrderNotPermitted);

  const std::vector<std::pair<std::string, std::string>> refused = {
      {R"({"method":"setAdmissionProfile","symbol":1,"account":1,"denyNewOrder":1})", kBadField},
      {R"({"method":"setAdmissionProfile","symbol":1,"account":1,"denyNewOrder":"True"})", kBadField},
      {R"({"method":"setAdmissionProfile","symbol":1,"account":1,"denyNewOrders":true})",
       unknownField("denyNewOrders")},
      {R"({"method":"setAdmissionProfile","symbol":1,"account":1,"denynewOrder":true})",
       unknownField("denynewOrder")},
  };
  for (const auto& [req, answer] : refused)
  {
    v.ask(req, answer);
    EXPECT_EQ(v.order(OWNER, Side::BUY, 90, 1), RejectReason::NewOrderNotPermitted) << req;
  }

  // The command replaces the whole profile, so one without the flag lifts the ban.
  v.ask(R"({"method":"setAdmissionProfile","symbol":1,"account":1})", ControlApi::ok());
  EXPECT_EQ(v.order(OWNER, Side::BUY, 90, 1), RejectReason::None);
}

TEST(VenueControlRefusals, ThePriceBandStaysOnAfterARefusedWidth)
{
  for (const auto& [fields, answer] : std::vector<std::pair<std::string, std::string>>{
           {R"("luldBps":4294967296,"luldHaltNs":1000)", kBadField},
           {R"("luldBps":-1,"luldHaltNs":1000)", kBadField},
           {R"("luldBps":2147483648,"luldHaltNs":1000)", kBadField},
           {R"("luldBps":0,"luldHaltNs":-1)", kBadField},
           {R"("luldBps":0,"luldHaltNs":1000,"luld":500)", unknownField("luld")}})
  {
    SCOPED_TRACE(fields);
    Venue v;
    v.ask(R"({"method":"setRiskLimits","symbol":1,"luldBps":500,"luldHaltNs":1000})", ControlApi::ok());
    ASSERT_EQ(v.order(OTHER, Side::SELL, 100, 1), RejectReason::None);
    ASSERT_EQ(v.order(OWNER, Side::BUY, 100, 1), RejectReason::None);  // last = 100, band 95 to 105

    v.ask(R"({"method":"setRiskLimits","symbol":1,)" + fields + "}", answer);
    EXPECT_EQ(v.order(OWNER, Side::BUY, 110, 1), RejectReason::LuldBreach);
    EXPECT_EQ(v.order(OWNER, Side::BUY, 100, 1), RejectReason::Halted) << "the pause has no length";

    // A written zero is how the band is switched off.
    v.now += 5000;
    v.ask(R"({"method":"setRiskLimits","symbol":1,"luldBps":0,"luldHaltNs":0})", ControlApi::ok());
    EXPECT_EQ(v.order(OWNER, Side::BUY, 110, 1), RejectReason::None);
  }
}

TEST(VenueControlRefusals, AnAccountKeepsItsLimitsAfterARefusedRequest)
{
  Venue v;
  v.ask(R"({"method":"setAccountRiskLimits","symbol":1,"account":1,"maxOrderQty":2,)"
        R"("maxOrderNotional":500,"maxOpenOrders":4,"maxPositionQty":3})",
        ControlApi::ok());

  const std::string head = R"({"method":"setAccountRiskLimits","symbol":1,"account":1,)";
  for (const auto& [fields, answer] : std::vector<std::pair<std::string, std::string>>{
           {R"("maxPositionQty":0.000000004)", kBadField},
           {R"("maxPositionQty":-1)", kBadField},
           {R"("maxOrderQty":4e-9,"maxOrderNotional":500)", kBadField},
           {R"("maxOrderQty":2,"maxOrderNotional":-500)", kBadField},
           {R"("maxOpenOrders":0,"maxPosition":3)", unknownField("maxPosition")}})
  {
    v.ask(head + fields + "}", answer);
    const auto* live = v.engine.accountRiskLimits(OWNER);
    ASSERT_NE(live, nullptr);
    EXPECT_EQ(live->maxOrderQty, qty(2)) << fields;
    EXPECT_EQ(live->maxOrderNotional, Volume::fromDouble(500)) << fields;
    EXPECT_EQ(live->maxOpenOrders, 4u) << fields;
    EXPECT_EQ(live->maxPositionQty, qty(3)) << fields;
  }
}

TEST(VenueControlRefusals, APositionStaysOpenAfterARefusedClose)
{
  Venue v;
  ASSERT_EQ(v.order(OTHER, Side::SELL, 100, 5), RejectReason::None);
  ASSERT_EQ(v.order(OWNER, Side::BUY, 100, 5), RejectReason::None);
  ASSERT_EQ(v.engine.positionQty(OWNER), qty(5).raw());
  // Without a mark the engine closes nothing, whatever it is asked.
  v.engine.submit(InboundCommand{SetMark{1, {}, px(100)}}, ++v.now);

  const std::string head = R"({"method":"forceClosePosition","symbol":1,"account":1,)";
  v.ask(head + R"("quantity":2})", unknownField("quantity"));
  EXPECT_EQ(v.engine.positionQty(OWNER), qty(5).raw());
  v.ask(head + R"("qty":0.000000004})", kBadField);
  EXPECT_EQ(v.engine.positionQty(OWNER), qty(5).raw());

  v.ask(head + R"("qty":0})", ControlApi::ok());
  EXPECT_EQ(v.engine.positionQty(OWNER), 0) << "a written zero is the whole position";
}

// ---------------------------------------------------------------------------
// A pause of the price band ends at its own moment, and one that would end past
// the last moment of the clock lasts until that moment

namespace
{

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kYear = 365 * 24 * 3600 * kSecond;
constexpr int64_t kToday = 1'798'675'200 * kSecond;  // the clock of a live venue

// A band of 95 to 105 around a last price of 100, with this pause length. The
// next command goes in at `at`.
void openBand(Venue& v, int64_t at, int64_t pauseNs)
{
  v.now = at - 4;
  v.ask(R"({"method":"setRiskLimits","symbol":1,"luldBps":500,"luldHaltNs":)" + std::to_string(pauseNs) + "}",
        ControlApi::ok());
  ASSERT_EQ(v.order(OTHER, Side::SELL, 100, 1), RejectReason::None);
  ASSERT_EQ(v.order(OWNER, Side::BUY, 100, 1), RejectReason::None);
  ASSERT_EQ(v.now, at - 1);
}

void breachAt(Venue& v, int64_t at, int64_t pauseNs)
{
  ASSERT_NO_FATAL_FAILURE(openBand(v, at, pauseNs));
  ASSERT_EQ(v.orderAt(at, OWNER, Side::BUY, 110, 1), RejectReason::LuldBreach);
}

RejectReason bidInBandAt(Venue& v, int64_t ts) { return v.orderAt(ts, OWNER, Side::BUY, 99, 1); }

// The last trading state the venue published.
TradingStatusChanged published(const Venue& v)
{
  TradingStatusChanged last;
  for (const OutboundEvent& e : v.events)
  {
    if (const auto* s = std::get_if<TradingStatusChanged>(&e))
    {
      last = *s;
    }
  }
  return last;
}

void expectPausedUntil(const Venue& v, int64_t until)
{
  EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::LuldPause);
  EXPECT_EQ(published(v).status, TradingStatus::LuldPause);
  EXPECT_EQ(published(v).reason, TradingStatusReason::LuldBreach);
  EXPECT_EQ(published(v).untilNs, until);
}

void expectTradingAfter(const Venue& v, TradingStatusReason reason)
{
  EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::Trading);
  EXPECT_EQ(published(v).status, TradingStatus::Trading);
  EXPECT_EQ(published(v).reason, reason);
  EXPECT_EQ(published(v).untilNs, 0);
}

}  // namespace

TEST(VenueControlRefusals, TheLongestPauseHoldsForAsLongAsTheClockRuns)
{
  for (const int64_t at : {int64_t{100}, kToday})
  {
    SCOPED_TRACE(at);
    Venue v;
    ASSERT_NO_FATAL_FAILURE(breachAt(v, at, kInt64Max));
    expectPausedUntil(v, kInt64Max);

    for (const int64_t ts : {at, at + 1, at + kSecond, at + kYear, kInt64Max - 1})
    {
      EXPECT_EQ(bidInBandAt(v, ts), RejectReason::Halted) << ts;
    }
    expectPausedUntil(v, kInt64Max);
  }
}

TEST(VenueControlRefusals, EveryWayOutOfTheBandStartsTheLongestPause)
{
  {
    SCOPED_TRACE("a market order that prints outside the band");
    Venue v;
    v.now = kToday - 10;
    ASSERT_EQ(v.order(OTHER, Side::SELL, 110, 1), RejectReason::None);  // rests before the band is on
    ASSERT_NO_FATAL_FAILURE(openBand(v, kToday, kInt64Max));
    ASSERT_EQ(v.orderAt(kToday, OWNER, Side::BUY, 0, 1, OrderType::MARKET), RejectReason::None);
    ASSERT_EQ(v.engine.positionQty(OWNER), qty(2).raw());
    expectPausedUntil(v, kInt64Max);
    EXPECT_EQ(v.orderAt(kToday + kYear, OWNER, Side::BUY, 110, 1), RejectReason::Halted);
  }
  {
    SCOPED_TRACE("a quote outside the band");
    Venue v;
    ASSERT_NO_FATAL_FAILURE(openBand(v, kToday, kInt64Max));
    Quote q;
    q.bidId = 1001;
    q.askId = 1002;
    q.symbol = 1;
    q.bidPrice = px(110);
    q.bidQty = qty(1);
    q.askPrice = px(111);
    q.askQty = qty(1);
    q.accountId = OWNER;
    ASSERT_EQ(v.submitAt(kToday, InboundCommand{q}, q.bidId), RejectReason::LuldBreach);
    expectPausedUntil(v, kInt64Max);
    EXPECT_EQ(bidInBandAt(v, kToday + kYear), RejectReason::Halted);
  }
}

TEST(VenueControlRefusals, AResumeLiftsTheLongestPauseAsItLiftsAnyOther)
{
  for (const int64_t pauseNs : {60 * kSecond, kInt64Max})
  {
    SCOPED_TRACE(pauseNs);
    Venue v;
    ASSERT_NO_FATAL_FAILURE(breachAt(v, kToday, pauseNs));
    ASSERT_EQ(bidInBandAt(v, kToday + kSecond), RejectReason::Halted);

    v.ask(R"({"method":"halt","symbol":1,"halted":false})", ControlApi::ok());
    expectTradingAfter(v, TradingStatusReason::Administrative);
    EXPECT_EQ(bidInBandAt(v, kToday + 2 * kSecond), RejectReason::None);

    // The band is still on, and the next breach pauses again.
    EXPECT_EQ(v.orderAt(kToday + 3 * kSecond, OWNER, Side::BUY, 110, 1), RejectReason::LuldBreach);
    EXPECT_EQ(bidInBandAt(v, kToday + 4 * kSecond), RejectReason::Halted);
  }
}

// The moment a pause ends at is the first one that trades again.
TEST(VenueControlRefusals, APauseEndsNoLaterThanTheLastMomentOfTheClock)
{
  const int64_t toTheEnd = kInt64Max - kToday;
  for (const auto& [pauseNs, end] : std::vector<std::pair<int64_t, int64_t>>{
           {toTheEnd - 1, kInt64Max - 1}, {toTheEnd, kInt64Max}, {toTheEnd + 1, kInt64Max}})
  {
    SCOPED_TRACE(pauseNs);
    Venue v;
    ASSERT_NO_FATAL_FAILURE(breachAt(v, kToday, pauseNs));
    expectPausedUntil(v, end);
    EXPECT_EQ(bidInBandAt(v, kToday + kYear), RejectReason::Halted);
    EXPECT_EQ(bidInBandAt(v, end - 1), RejectReason::Halted);
    EXPECT_EQ(bidInBandAt(v, end), RejectReason::None);
    expectTradingAfter(v, TradingStatusReason::LuldPauseElapsed);
  }
}

TEST(VenueControlRefusals, AnOrdinaryPauseEndsAfterItsLength)
{
  for (const int64_t pauseNs : {int64_t{1}, int64_t{1000}, 300 * kSecond, kYear})
  {
    SCOPED_TRACE(pauseNs);
    Venue v;
    ASSERT_NO_FATAL_FAILURE(breachAt(v, kToday, pauseNs));
    expectPausedUntil(v, kToday + pauseNs);
    EXPECT_EQ(bidInBandAt(v, kToday + pauseNs - 1), RejectReason::Halted);
    EXPECT_EQ(bidInBandAt(v, kToday + pauseNs), RejectReason::None);
    expectTradingAfter(v, TradingStatusReason::LuldPauseElapsed);
  }
}

TEST(VenueControlRefusals, ASnapshotKeepsThePauseAndItsEnd)
{
  for (const auto& [pauseNs, end] : std::vector<std::pair<int64_t, int64_t>>{
           {2 * kYear, kToday + 2 * kYear}, {kInt64Max, kInt64Max}})
  {
    SCOPED_TRACE(pauseNs);
    Venue src;
    ASSERT_NO_FATAL_FAILURE(breachAt(src, kToday, pauseNs));

    const std::string path = lrvx::venue::test::tmpPath("venue_control_pause", ".snap");
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      src.engine.writeSnapshot(out);
      out.flush();
    }
    Venue dst;
    for (const auto& [ts, cmd] : Journal::loadTimed(path))
    {
      EXPECT_TRUE(dst.engine.applySnapshotRecord(cmd, ts));
    }
    std::remove(path.c_str());
    dst.lastId = src.lastId;

    EXPECT_EQ(dst.engine.stateHash(), src.engine.stateHash());
    EXPECT_EQ(dst.engine.tradingStatus(), TradingStatus::LuldPause);
    EXPECT_EQ(bidInBandAt(dst, kToday + kYear), RejectReason::Halted);
    EXPECT_EQ(bidInBandAt(dst, end - 1), RejectReason::Halted);
    EXPECT_EQ(bidInBandAt(dst, end), RejectReason::None);
  }
}

TEST(VenueControlRefusals, TheFieldsOfACommandAreExactlyTheseOnes)
{
  std::map<std::string, std::set<std::string>> taken;
  for (const ControlVerb& row : kControlVerbs)
  {
    for (const std::string_view field : row.fields)
    {
      if (!field.empty())
      {
        taken[std::string(row.name)].emplace(field);
      }
    }
  }
  for (const Verb& v : verbs())
  {
    std::set<std::string> expected;
    for (const Field& f : v.fields)
    {
      expected.insert(f.name);
    }
    EXPECT_EQ(taken[v.method], expected) << v.method;
  }
}

TEST(VenueControlRefusals, TheOrderOfNamesIsTheOrderOfTheirBytes)
{
  const std::vector<std::pair<std::string, std::string>> names = {
      {"", ""}, {"Zone", "Zone"}, {"maxA", "maxA"}, {"maxB", "maxB"}, {"maxC", "maxC"}, {"maxD", "maxD"}, {"maxE", "maxE"}, {"maxF", "maxF"}, {"zone", "zone"}, {"\x80", "\\u0080"}};
  for (size_t first = 0; first < names.size(); ++first)
  {
    Fields fields;
    for (size_t i = names.size(); i > first; --i)
    {
      fields.push_back({names[i - 1].first, "1"});
    }
    Console c;
    c.expectRefused(request("list", fields), unknownField(names[first].second));
  }
}

TEST(VenueControlRefusals, AnUnknownFieldWithoutAValueIsUnknown)
{
  for (const char* value : {"\"\"", "", "null", "false", "0"})
  {
    Console c;
    c.expectRefused(request("list", {{"comment", value}}), unknownField("comment"));
    c.expectRefused(request("halt", with(verb("halt").fields, "comment", value)), unknownField("comment"));
  }
}

TEST(VenueControlRefusals, TheValueOfJsonRpcIsNotRead)
{
  for (const char* value : {"\"1.0\"", "2", "null", "\"\""})
  {
    Console c;
    EXPECT_EQ(c.api.handle(request("list", {{"jsonrpc", value}, {"id", value}})),
              R"({"ok":true,"instruments":[1]})")
        << value;
  }
}

TEST(VenueControlRefusals, ANameThatStartsLikeABuiltinIsFree)
{
  for (const std::string_view builtin : ControlApi::kBuiltinMethods)
  {
    const std::string name = std::string(builtin) + "Everywhere";
    SCOPED_TRACE(name);
    Console c;
    c.expectRefused(request(name, {{"comment", "1"}}),
                    R"({"ok":false,"error":"unknown_method","method":")" + name + "\"}");
    EXPECT_FALSE(ControlApi::isBuiltinMethod(name));
    ASSERT_TRUE(c.api.registerMethod(name, [](const ControlRequest& req)
                                     { return req.text("comment"); }));
    EXPECT_EQ(c.api.handle(request(name, {{"comment", "\"mine\""}})), "mine");
  }
}

TEST(VenueControlRefusals, ARefusedNumberLeavesTheVariableAsItWas)
{
  Console c;
  Quantity decimal{};
  Quantity optional{};
  Quantity limit{};
  double number = 0;
  ASSERT_TRUE(c.api.registerMethod(
      "readOverDefaults", [&](const ControlRequest& req)
      {
        decimal = optional = limit = qty(7);
        number = 7;
        EXPECT_FALSE(req.decimalField("x", decimal, SymbolScale{}.qty));
        EXPECT_FALSE(req.optionalDecimalField("x", optional, SymbolScale{}.qty));
        EXPECT_FALSE(req.nonNegativeField("x", limit, SymbolScale{}.qty));
        EXPECT_FALSE(req.doubleField("nan", number));
        EXPECT_FALSE(req.doubleField("inf", number));
        EXPECT_FALSE(req.doubleField("tiny", number));
        return ControlApi::ok(); }));
  for (const char* x : {"4e-9", "-4e-9", "1e-400", "1e300", "nan", "two"})
  {
    SCOPED_TRACE(x);
    EXPECT_EQ(c.api.handle(request("readOverDefaults",
                                   {{"x", x}, {"nan", "nan"}, {"inf", "-inf"}, {"tiny", "1e-400"}})),
              ControlApi::ok());
    EXPECT_EQ(decimal, qty(7));
    EXPECT_EQ(optional, qty(7));
    EXPECT_EQ(limit, qty(7));
    EXPECT_EQ(number, 7);
  }
  // Below zero is refused by nonNegativeField alone.
  ASSERT_TRUE(c.api.registerMethod("readLimit", [&](const ControlRequest& req)
                                   {
                                     limit = qty(7);
                                     EXPECT_FALSE(req.nonNegativeField("x", limit, SymbolScale{}.qty));
                                     return ControlApi::ok(); }));
  EXPECT_EQ(c.api.handle(request("readLimit", {{"x", "-1"}})), ControlApi::ok());
  EXPECT_EQ(limit, qty(7));
}

TEST(VenueControlRefusals, APauseOnAClockBelowZeroKeepsItsLength)
{
  constexpr int64_t at = -5000;
  for (const int64_t pauseNs : {int64_t{1000}, kInt64Max})
  {
    SCOPED_TRACE(pauseNs);
    Venue v;
    ASSERT_NO_FATAL_FAILURE(breachAt(v, at, pauseNs));
    expectPausedUntil(v, at + pauseNs);
    EXPECT_EQ(bidInBandAt(v, at + pauseNs - 1), RejectReason::Halted);
    EXPECT_EQ(bidInBandAt(v, at + pauseNs), RejectReason::None);
  }
}

// ---------------------------------------------------------------------------
// A value that is an object or an array

namespace
{

const std::string kBadJson = ControlApi::err("bad_json");

std::string unknownMethod(const std::string& echoed)
{
  return R"({"ok":false,"error":"unknown_method","method":")" + echoed + "\"}";
}

}  // namespace

TEST(VenueControlRefusals, EveryCommandTakesANestedValueAsItsId)
{
  const std::vector<std::string> values = {
      R"({"a":1,"b":2})",
      "[1,2]",
      "{}",
      "[]",
      R"([ {"a" : [1, {"b":2}]} , [[], {}] ])",
      R"({"a":"}","b":"]"})",
      R"(["{","[",",","\"","\"}"])",
      R"({"a\"}":"\\","b":1})",
  };
  for (const Verb& v : verbs())
  {
    std::vector<std::string> ids = values;
    // This very command for another instrument: every name is inside and outside.
    ids.push_back(request(v.method, with(v.fields, "symbol", "9")));
    for (const std::string& id : ids)
    {
      for (const size_t at : {size_t{0}, v.fields.size()})
      {
        Fields fields = v.fields;
        fields.insert(fields.begin() + static_cast<std::ptrdiff_t>(at), {"id", id});
        const std::string req = request(v.method, fields);
        SCOPED_TRACE(req);
        Console c;
        v.verify(c, c.api.handle(req));
      }
    }
  }

  for (const char* req : {R"({"method":"halt","symbol":1,"halted":true,"id":{"a":1,"symbol":2}})",
                          R"({"id":{"a":1,"symbol":2},"method":"halt","symbol":1,"halted":true})",
                          R"({"method":"halt","symbol":1,"halted":true,"id":[{"a":1,"symbol":2},2]})"})
  {
    SCOPED_TRACE(req);
    Console c;
    ASSERT_TRUE(c.reg.listInstrument(listed(2)));
    const auto* m = c.accept<AdminCmd>(req);
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->symbol, 1u);
    EXPECT_EQ(m->action, AdminAction::Halt);
    EXPECT_TRUE(c.reg.get(1)->halted);
    EXPECT_FALSE(c.reg.get(2)->halted);
  }
}

TEST(VenueControlRefusals, NestedParamsAreOneUnknownField)
{
  for (const Verb& v : verbs())
  {
    // The fields of the command, as a JSON-RPC client sends them.
    const std::string own = request(v.method, v.fields);
    for (const std::string& params : {own, "[" + own + "," + own + "]", std::string(R"({"a":1,"b":2})"),
                                      std::string("[1,true]"), std::string("{}"), std::string("[]")})
    {
      Console c;
      c.expectRefused(request(v.method, {{"params", params}}), unknownField("params"));
      c.expectRefused(request(v.method, with(v.fields, "params", params)), unknownField("params"));
      c.expectRefused("{\"params\":" + params + "," + own.substr(1), unknownField("params"));
    }
  }
}

TEST(VenueControlRefusals, ANestedValueIsNeitherANumberNorAFlag)
{
  for (const Verb& v : verbs())
  {
    for (const Field& f : v.fields)
    {
      if (f.name == "ref" || f.name == "reason" || f.name == "note")
      {
        continue;  // text
      }
      for (const std::string& value :
           {std::string(R"({"a":1,"b":2})"), std::string("[1,2]"), std::string("{}"), std::string("[]"),
            "[" + f.value + "]", "{" + quoted(f.name) + ":" + f.value + "}"})
      {
        Console c;
        c.expectRefused(request(v.method, with(v.fields, f.name, value)), kBadField);
      }
    }
  }
}

TEST(VenueControlRefusals, TheTextOfANestedValueIsKeptAsItIsWritten)
{
  Console c;
  std::string seen;
  ASSERT_TRUE(c.api.registerMethod(
      "readNested", [&seen](const ControlRequest& req)
      {
        seen = req.text("before") + "|" + req.text("x") + "|" + req.text("after");
        EXPECT_FALSE(req.present("a")) << "a nested name became a field of the request";
        return ControlApi::ok(); }));
  for (const std::string value : {
           R"({"a":1,"b":2})",
           R"([1,2,3])",
           "{}",
           "[]",
           "{ \"a\" : [ 1 ,\t2 ],\r\n  \"b\" : { } }",
           R"({"a":"x\"}y","b":"\\","c":"]"})",
           R"({"a":1,"a":2})",
           R"({"x":1,"after":2,"method":"halt"})",
       })
  {
    SCOPED_TRACE(value);
    seen.clear();
    EXPECT_EQ(c.api.handle(R"({"method":"readNested","before":"b","x": )" + value + R"( ,"after":7})"),
              ControlApi::ok());
    EXPECT_EQ(seen, "b|" + value + "|7");
  }

  const auto* a = c.accept<AdjustPosition>(
      R"({"method":"adjustPosition","symbol":1,"account":11,"qtyDelta":-2,"reason":"manual",)"
      R"("note":{"ticket":7, "by":"ops"}})");
  ASSERT_NE(a, nullptr);
  EXPECT_STREQ(a->note, R"({"ticket":7, "by":"ops"})");
}

TEST(VenueControlRefusals, ANestedValueWhoseBracketsDoNotMatchIsBadJson)
{
  const std::vector<std::string> values = {
      "[1}", R"({"a":1])", R"([{"a":1]})", R"({"a":[1}])",       // closed by the other bracket
      "[", "{", "[1,2", R"({"a":1)", "[[1]", R"({"a":{"b":1})",  // not closed
      R"(["a])", R"({"a":"b})", R"(["a\"])",                     // a string inside is not closed
      "[1]]", R"({"a":1}})", "[1]2", "{}{}", R"({}"x")",         // something after the bracket
  };
  for (const std::string& value : values)
  {
    Console c;
    c.expectRefused(request("halt", with(verb("halt").fields, "id", value)), kBadJson);
    c.expectRefused(request("halt", {{"id", value}, {"symbol", "1"}, {"halted", "true"}}), kBadJson);
    c.expectRefused("{\"id\":" + value + R"(,"method":"halt","symbol":1,"halted":true})", kBadJson);
  }

  // Cut anywhere, a request is not closed.
  const std::string whole =
      R"({"method":"halt","symbol":1,"halted":true,"id":{"a":[1,"}\"]\\"],"b":{"c":2}}})";
  for (size_t n = 0; n < whole.size(); ++n)
  {
    Console c;
    c.expectRefused(whole.substr(0, n), kBadJson);
  }
  Console c;
  EXPECT_NE(c.accept<AdminCmd>(whole), nullptr);
}

TEST(VenueControlRefusals, ANestedValueMayBeHundredsOfThousandsOfLevelsDeep)
{
  constexpr size_t kPairs = 200000;
  std::string open;
  std::string close;
  for (size_t i = 0; i < kPairs; ++i)
  {
    open += R"({"a":[)";
    close += "]}";
  }
  const std::string tail = R"(,"method":"halt","symbol":1,"halted":true})";

  // The requests are megabytes long, so they stay out of the messages.
  Console broken;
  EXPECT_EQ(broken.api.handle("{\"id\":" + open + close.substr(0, close.size() - 1) + "]" + tail), kBadJson);
  EXPECT_EQ(broken.api.handle("{\"id\":" + open + close.substr(1) + tail), kBadJson);
  EXPECT_EQ(broken.api.handle("{\"id\":" + open), kBadJson);
  EXPECT_TRUE(broken.forwarded.empty());
  EXPECT_FALSE(broken.reg.get(1)->halted);

  Console c;
  verb("halt").verify(c, c.api.handle("{\"id\":" + open + close + tail));
}

// ---------------------------------------------------------------------------
// A field named twice

TEST(VenueControlRefusals, AFieldNamedTwiceIsBadJson)
{
  for (const Verb& v : verbs())
  {
    Fields once = v.fields;
    once.push_back({"jsonrpc", "\"2.0\""});
    once.push_back({"id", "7"});
    Fields names = once;
    names.push_back({"method", quoted(v.method)});
    for (const Field& f : names)
    {
      for (const std::string& value : {f.value, std::string("0"), std::string("false"), std::string("\"\""),
                                       std::string("null"), std::string("[1]")})
      {
        for (const size_t at : {size_t{0}, once.size()})
        {
          Fields twice = once;
          twice.insert(twice.begin() + static_cast<std::ptrdiff_t>(at), {f.name, value});
          Console c;
          c.expectRefused(request(v.method, twice), kBadJson);
        }
      }
    }
  }

  Console c;
  int calls = 0;
  ASSERT_TRUE(c.api.registerMethod("parkInstrument", [&calls](const ControlRequest& req)
                                   {
                                     ++calls;
                                     req.forward(InboundCommand{AdminCmd{1, AdminAction::Halt}});
                                     return ControlApi::ok(); }));
  for (const char* fields : {R"("comment":1,"comment":1)", R"("comment":1,"symbol":1,"comment":2)",
                             R"("":1,"":2)", R"("a/b":1,"a\/b":2)", R"("method":"parkInstrument")"})
  {
    c.expectRefused(R"({"method":"parkInstrument",)" + std::string(fields) + "}", kBadJson);
  }
  EXPECT_EQ(calls, 0);
  EXPECT_NE(c.accept<AdminCmd>(R"({"method":"parkInstrument","comment":1,"Comment":1,"comment ":1})"),
            nullptr);
  EXPECT_EQ(calls, 1);
}

// ---------------------------------------------------------------------------
// Text around the request

TEST(VenueControlRefusals, AnythingButSpaceAfterTheClosingBraceIsBadJson)
{
  const std::vector<std::string> tails = {
      "}", "{}", "]", ",", "0", "x", "\"", "\"\"", "null", R"(,"maxPosition":5})", " }", "\r\n}",
      R"( {"method":"list"})", "\n{\"method\":\"list\"}", "\v", "\f", std::string(1, '\0'), "\xa0"};
  for (const std::string& tail : tails)
  {
    Console c;
    for (const Verb& v : verbs())
    {
      c.expectRefused(request(v.method, v.fields) + tail, kBadJson);
    }
    c.expectRefused("{}" + tail, kBadJson);
    c.expectRefused("{ }" + tail, kBadJson);
  }
}

TEST(VenueControlRefusals, SpaceAroundEveryPartOfARequestIsAllowed)
{
  for (const std::string s : {" ", "\t", "\r", "\n", " \t\r\n "})
  {
    for (const Verb& v : verbs())
    {
      for (const char* id : {"7", "\"req-7\""})
      {
        std::string req = s + "{" + s + "\"method\"" + s + ":" + s + quoted(v.method);
        for (const Field& f : with(v.fields, "id", id))
        {
          req += s + "," + s + quoted(f.name) + s + ":" + s + f.value;
        }
        req += s + "}" + s;
        SCOPED_TRACE(req);
        Console c;
        v.verify(c, c.api.handle(req));
      }
    }
    Console c;
    c.expectRefused(s + "{" + s + "}" + s, unknownMethod(""));
    c.expectRefused("{}" + s, unknownMethod(""));
  }
  Console c;
  c.expectRefused("{}", unknownMethod(""));
}

TEST(VenueControlRefusals, ABracketInsideAStringOpensNothing)
{
  for (const Verb& v : verbs())
  {
    for (const char* id : {"{", "[", "}", "]", "}{", "[1,2", "{\"a\":1", "{\"symbol\":9}"})
    {
      Fields fields = v.fields;
      fields.insert(fields.begin(), {"id", quoted(id)});
      const std::string req = request(v.method, fields);
      SCOPED_TRACE(req);
      Console c;
      v.verify(c, c.api.handle(req));
    }
  }
  for (const char* note : {"{ticket [88213, night", "]}", "{\"ticket\":88213}"})
  {
    Console c;
    const auto* m = c.accept<AdjustPosition>(
        request("adjustPosition", with(verb("adjustPosition").fields, "note", quoted(note))));
    ASSERT_NE(m, nullptr);
    EXPECT_STREQ(m->note, note);
  }
}

// ---------------------------------------------------------------------------
// A sign in a field that has none

namespace
{

const std::set<std::string> kUnsignedFields = {
    "symbol", "account", "group", "maxOpenOrders",
    "initialMarginBps", "maintenanceMarginBps", "allowedTypes", "allowedTif"};

template <class Visit>
void eachUnsignedField(Visit visit)
{
  int seen = 0;
  for (const Verb& v : verbs())
  {
    for (const Field& f : v.fields)
    {
      if (kUnsignedFields.count(f.name) != 0)
      {
        ++seen;
        visit(v, f);
      }
    }
  }
  EXPECT_EQ(seen, 27);
}

}  // namespace

TEST(VenueControlRefusals, AMinusInAnUnsignedFieldIsRefusedWhereverItStands)
{
  eachUnsignedField([](const Verb& v, const Field& f)
                    {
                      // strtoull reads this negative number as the value of the table.
                      const std::string wrapped = "-" + std::to_string(uint64_t{0} - std::stoull(f.value));
                      for (const std::string& text :
                           {" " + wrapped, "\t" + wrapped, " \r\n " + wrapped, wrapped, std::string(" -11"),
                            std::string(" -0"), std::string("-0"), std::string("-1"), std::string("+-1"),
                            std::string(" - 1"), std::string("1-")})
                      {
                        Console c;
                        c.expectRefused(request(v.method, with(v.fields, f.name, quoted(text))), kBadField);
                      } });

  Console c;
  ASSERT_TRUE(c.api.registerMethod("readUnsigned", [](const ControlRequest& req)
                                   {
                                     uint64_t number = 7;
                                     SymbolId symbol = 7;
                                     EXPECT_FALSE(req.u64Field("x", number));
                                     EXPECT_FALSE(req.symbolField("x", symbol));
                                     EXPECT_EQ(number, 7u);
                                     EXPECT_EQ(symbol, 7u);
                                     return ControlApi::ok(); }));
  for (const char* x : {"\" -11\"", "\" -18446744073709551615\"", "\" -0\"", "-1"})
  {
    SCOPED_TRACE(x);
    EXPECT_EQ(c.api.handle(request("readUnsigned", {{"x", x}})), ControlApi::ok());
  }
}

TEST(VenueControlRefusals, ASpaceOrAPlusBeforeAnUnsignedNumberIsTaken)
{
  eachUnsignedField([](const Verb& v, const Field& f)
                    {
                      for (const std::string& value :
                           {quoted(f.value), quoted(" " + f.value), quoted("\t\r\n " + f.value), "+" + f.value,
                            quoted("+" + f.value), quoted("  +" + f.value)})
                      {
                        const std::string req = request(v.method, with(v.fields, f.name, value));
                        SCOPED_TRACE(req);
                        Console c;
                        v.verify(c, c.api.handle(req));
                      } });

  // A field that has a sign takes a minus after a space as well.
  Console c;
  const auto* m = c.accept<SetFundingSchedule>(
      R"({"method":"setFundingSchedule","symbol":1,"intervalNs":" -11","nextFundingNs":" 5"})");
  ASSERT_NE(m, nullptr);
  EXPECT_EQ(m->intervalNs.count(), -11);
  EXPECT_EQ(m->nextFundingNs.raw(), 5);
}

// ---------------------------------------------------------------------------
// The four rules together

TEST(VenueControlRefusals, BadJsonIsAnsweredBeforeAnyOtherRefusal)
{
  const std::vector<std::pair<std::string, std::string>> cases = {
      {R"({"method":"halt","symbol":1,"halted":true,"comment":1})", unknownField("comment")},
      {R"({"method":"halt","symbol":1,"halted":1})", kBadField},
      {R"({"method":"halt","symbol":9,"halted":true})", ControlApi::err("unknown_symbol")},
      {R"({"method":"listInstrument","symbol":1})", ControlApi::err("exists")},
      {R"({"method":"setBand","symbol":1,"minPrice":9,"maxPrice":8})", ControlApi::err("bad_band")},
      {R"({"method":"setRiskLimits","symbol":1})", ControlApi::err("no_limits_named")},
      {R"({"method":"adjustPosition","symbol":1,"account":1})", ControlApi::err("no_adjustment_named")},
      {R"({"method":"adjustPosition","symbol":1,"account":1,"entry":1})", ControlApi::err("bad_reason")},
      {R"({"method":"parkInstrument","symbol":1})", unknownMethod("parkInstrument")},
      {R"({"symbol":1})", unknownMethod("")},
  };
  for (const auto& [req, answer] : cases)
  {
    const std::string open = req.substr(0, req.size() - 1);
    Console c;
    c.expectRefused(req, answer);
    c.expectRefused(open + R"(,"id":[1}})", kBadJson);
    c.expectRefused(open + R"(,"id":7,"id":7})", kBadJson);
    c.expectRefused(open + R"(,"note":7,"note":8})", kBadJson);
    c.expectRefused(req + "}", kBadJson);
  }
}

TEST(VenueControlRefusals, AProtectionStaysOnWhenARequestSaysTwoThings)
{
  const std::string limits = R"({"method":"setAccountRiskLimits","symbol":1,"account":1,)";
  const std::string profile = R"({"method":"setAdmissionProfile","symbol":1,"account":1,)";
  for (const auto& [req, answer] : std::vector<std::pair<std::string, std::string>>{
           {limits + R"("maxPositionQty":3,"maxPositionQty":0})", kBadJson},
           {limits + R"("maxPositionQty":0},"maxPosition":5})", kBadJson},
           {limits + R"("maxOpenOrders":" -0"})", kBadField},
           {limits + R"("maxPositionQty":3,"id":{"a":1,"maxPositionQty":0}})", ControlApi::ok()},
           {profile + R"("denyNewOrder":true,"denyNewOrder":false})", kBadJson},
           {profile + R"("denyNewOrder":false},"denyNewOrder":true})", kBadJson},
           {profile + R"("denyNewOrder":true,"id":{"a":1,"denyNewOrder":false}})", ControlApi::ok()}})
  {
    SCOPED_TRACE(req);
    Venue v;
    v.ask(limits + R"("maxOpenOrders":4,"maxPositionQty":3})", ControlApi::ok());
    v.ask(profile + R"("denyNewOrder":true})", ControlApi::ok());

    v.ask(req, answer);
    const auto* live = v.engine.accountRiskLimits(OWNER);
    ASSERT_NE(live, nullptr);
    EXPECT_EQ(live->maxPositionQty, qty(3));
    EXPECT_EQ(live->maxOpenOrders, 4u);
    EXPECT_EQ(v.order(OWNER, Side::BUY, 90, 1), RejectReason::NewOrderNotPermitted);
  }
}

// One wrong bracket and every other one right, so nothing else in the request
// can answer bad_json for it.
TEST(VenueControlRefusals, OneWrongBracketInANestedValueIsBadJson)
{
  for (const std::string value : {
           "[1}]", R"({"a":1]})",                          // one too many, of the other kind
           R"([{"a":1])", R"({"a":[1})", "[{]", "{[}",     // the inner one is not closed
           "[[1}]", R"({"a":{"b":1]})", R"([{"a":[1}}])",  // the inner one is closed by the other kind
       })
  {
    Console c;
    c.expectRefused(request("halt", with(verb("halt").fields, "id", value)), kBadJson);
    c.expectRefused(request("halt", {{"id", value}, {"symbol", "1"}, {"halted", "true"}}), kBadJson);
    c.expectRefused("{\"id\":" + value + R"(,"method":"halt","symbol":1,"halted":true})", kBadJson);
  }
}

// strtoull skips six characters, JSON has four of them.
TEST(VenueControlRefusals, AMinusAfterAnySpaceStrtoullSkipsIsRefused)
{
  eachUnsignedField([](const Verb& v, const Field& f)
                    {
                      const std::string wrapped = "-" + std::to_string(uint64_t{0} - std::stoull(f.value));
                      for (const char* space : {"\v", "\f", "\n", "\r", " \v", "\f\t"})
                      {
                        Console c;
                        c.expectRefused(request(v.method, with(v.fields, f.name, quoted(space + wrapped))), kBadField);
                      } });
}

TEST(VenueControlRefusals, FieldsAreSeparatedByOneComma)
{
  for (const char* req : {R"({"method":"halt" "symbol":1,"halted":true})", R"({"method":"halt""symbol":1,"halted":true})",
                          R"({"method":"halt","symbol":1 "halted":true})", R"({"id":[1]"method":"halt","symbol":1,"halted":true})",
                          R"({"method":"halt";"symbol":1,"halted":true})", R"({"method":"halt",,"symbol":1,"halted":true})",
                          R"({,"method":"halt","symbol":1,"halted":true})", R"({"method":"halt","symbol"=1,"halted":true})",
                          R"({"method":"halt","symbol" 1,"halted":true})"})
  {
    Console c;
    c.expectRefused(req, kBadJson);
  }
}

// A missing comma does not hide the field after it, nor does a bracket let the
// fields inside it out.
TEST(VenueControlRefusals, AValueWithoutQuotesEndsAtAQuoteOrABracket)
{
  const std::string close = R"({"method":"forceClosePosition","symbol":1,"account":11)";
  const std::string profile = R"({"method":"setAdmissionProfile","symbol":1,"account":11)";
  const std::string limits = R"({"method":"setAccountRiskLimits","symbol":1,"account":11,"maxOpenOrders":5)";
  for (const std::string name : {"id", "jsonrpc"})
  {
    for (const std::string value : {"7", "-1.5e3", "null", "true"})
    {
      const std::string field = ",\"" + name + "\":" + value;
      Console c;
      c.expectRefused(close + field + R"("qty":2})", kBadJson);
      c.expectRefused(profile + field + R"("denyNewOrder":true})", kBadJson);
      c.expectRefused(limits + field + R"("maxPositionQty":3})", kBadJson);
      c.expectRefused(limits + field + R"({"a":1,"maxPositionQty":3})", kBadJson);
      c.expectRefused(limits + field + R"(["a","maxPositionQty":3})", kBadJson);
      c.expectRefused(limits + field + "]}", kBadJson);
      c.expectRefused(limits + field + "[}", kBadJson);
      c.expectRefused(limits + field + "{}", kBadJson);
      EXPECT_NE(c.accept<ForceClosePosition>(close + field + R"(,"qty":2})"), nullptr);
    }
  }
  Console c;
  c.expectRefused(R"({"method":"adjustPosition","symbol":1,"account":11,"entry":5,"reason":"manual","note":x"qtyDelta":-2})",
                  kBadJson);
  c.expectRefused(R"({"method":"halt","halted":true,"id":x{"a":1,"symbol":1})", kBadJson);
  c.expectRefused(R"({"method":"halt","symbol":1"halted":true})", kBadJson);
}

// ---------------------------------------------------------------------------
// The ways to write a number

namespace
{

// Reads one decimal at any scale; nullopt is a refusal.
struct DecimalReader
{
  Console c;
  int64_t scale{1};
  std::optional<int64_t> raw;

  DecimalReader()
  {
    EXPECT_TRUE(c.api.registerMethod("readAt", [this](const ControlRequest& req)
                                     {
                                       Price p{};
                                       raw.reset();
                                       if (!req.decimalField("x", p, scale))
                                       {
                                         return ControlApi::err("bad_field");
                                       }
                                       raw = p.raw();
                                       return ControlApi::ok(); }));
  }

  std::optional<int64_t> operator()(const std::string& value, int64_t at)
  {
    scale = at;
    const std::string answer = c.api.handle(request("readAt", {{"x", value}}));
    EXPECT_EQ(answer, raw ? ControlApi::ok() : kBadField);
    return raw;
  }
};

constexpr int64_t kScales[] = {1, 10'000, 100'000'000, 1'000'000'000'000};

// An unsigned number: its digits, and how many of them stand before the point.
// Below zero there are zeros between the point and the first digit.
struct Number
{
  std::string digits;
  int whole{0};
};

std::string writtenOut(const Number& n)
{
  const int size = static_cast<int>(n.digits.size());
  if (n.whole <= 0)
  {
    return "0." + std::string(static_cast<size_t>(-n.whole), '0') + n.digits;
  }
  if (n.whole >= size)
  {
    return n.digits + std::string(static_cast<size_t>(n.whole - size), '0');
  }
  return n.digits.substr(0, static_cast<size_t>(n.whole)) + "." + n.digits.substr(static_cast<size_t>(n.whole));
}

// The raw of a number that is written out, by long arithmetic.
std::optional<int64_t> rawOfWrittenOut(const std::string& text, int64_t scale)
{
  const size_t point = std::min(text.find('.'), text.size());
  std::string fraction = point < text.size() ? text.substr(point + 1) : "";
  __int128 raw = 0;
  const auto take = [&raw](char digit)
  {
    raw = raw * 10 + (digit - '0');
    return raw <= kInt64Max;
  };
  for (const char digit : text.substr(0, point))
  {
    if (!take(digit))
    {
      return std::nullopt;
    }
  }
  size_t used = 0;
  for (int64_t unit = scale; unit > 1; unit /= 10)
  {
    if (!take(used < fraction.size() ? fraction[used] : '0'))
    {
      return std::nullopt;
    }
    ++used;
  }
  if (used < fraction.size() && fraction.find_first_not_of('0', used) != std::string::npos)
  {
    return std::nullopt;
  }
  return static_cast<int64_t>(raw);
}

struct Dice
{
  std::mt19937_64 rng{20'270'101};

  int roll(int low, int high)
  {
    return low + static_cast<int>(rng() % static_cast<uint64_t>(high - low + 1));
  }
  bool coin() { return roll(0, 1) == 1; }

  // Around the edges of what a scale carries: up to 20 digits, the last of them
  // from three places above the last one of the scale to two places below it.
  Number number(int64_t scale)
  {
    Number n;
    n.digits = std::string(static_cast<size_t>(roll(0, 2)), '0');
    const int size = roll(1, 20);
    for (int i = 0; i < size; ++i)
    {
      n.digits += static_cast<char>('0' + roll(0, 9));
    }
    n.digits += std::string(static_cast<size_t>(coin() ? 0 : roll(0, 4)), '0');
    int places = 0;
    for (; scale > 1; scale /= 10)
    {
      ++places;
    }
    n.whole = static_cast<int>(n.digits.size()) - roll(-3, places + 2);
    return n;
  }

  // The same number with the point anywhere and the exponent that puts it back.
  std::string withExponent(const Number& n)
  {
    const int size = static_cast<int>(n.digits.size());
    const int point = roll(0, size);
    std::string out = n.digits.substr(0, static_cast<size_t>(point));
    if (point == 0 && coin())
    {
      out += "0";
    }
    if (point < size || coin())
    {
      out += "." + n.digits.substr(static_cast<size_t>(point));
    }
    const int exponent = n.whole - point;
    if (exponent == 0 && coin())
    {
      return out;
    }
    out += coin() ? "e" : "E";
    out += exponent < 0 ? "-" : coin() ? "+"
                                       : "";
    return out + std::string(static_cast<size_t>(roll(0, 2)), '0') + std::to_string(std::abs(exponent));
  }
};

}  // namespace

TEST(VenueControlRefusals, EverySpellingOfANumberIsReadAsTheNumberWrittenOut)
{
  DecimalReader read;
  Dice dice;
  for (const int64_t scale : kScales)
  {
    int taken = 0;
    int refused = 0;
    for (int i = 0; i < 20'000; ++i)
    {
      const Number n = dice.number(scale);
      const std::string plain = writtenOut(n);
      std::optional<int64_t> expected = rawOfWrittenOut(plain, scale);
      const std::string sign = dice.coin() ? "-" : dice.coin() ? "+"
                                                               : "";
      if (expected && sign == "-")
      {
        *expected = -*expected;
      }
      ++(expected ? taken : refused);
      SCOPED_TRACE(sign + plain + " at " + std::to_string(scale));
      EXPECT_EQ(read(sign + plain, scale), expected);
      for (int spelling = 0; spelling < 3; ++spelling)
      {
        const std::string text = sign + dice.withExponent(n);
        EXPECT_EQ(read(text, scale), expected) << text;
      }
      ASSERT_FALSE(HasFailure());
    }
    EXPECT_GT(taken, 4'000) << scale;
    EXPECT_GT(refused, 4'000) << scale;
  }
}

TEST(VenueControlRefusals, TheLastDigitOfALongNumberIsKept)
{
  struct Case
  {
    const char* text;
    int64_t scale;
    std::optional<int64_t> raw;
  };
  const std::optional<int64_t> refused;
  const Case cases[] = {
      {"9.007199254740993e7", 100'000'000, 9'007'199'254'740'993},
      {"1234567.1234567891e1", 100'000'000, refused},
      {"1234567.123456789e1", 100'000'000, 1'234'567'123'456'789},
      {"1234567.1234567890e1", 100'000'000, 1'234'567'123'456'789},
      {"92233720368.54775807", 100'000'000, kInt64Max},
      {"9223372036854775807e-8", 100'000'000, kInt64Max},
      {"9.223372036854775807E+10", 100'000'000, kInt64Max},
      {".00092233720368547758070000e14", 100'000'000, kInt64Max},
      {"-9.223372036854775807e10", 100'000'000, -kInt64Max},
      {"9223372036854775806e-8", 100'000'000, kInt64Max - 1},
      {"92233720368.54775808", 100'000'000, refused},
      {"9223372036854775808e-8", 100'000'000, refused},
      {"9.223372036854775808e10", 100'000'000, refused},
      {"9.3e10", 100'000'000, refused},
      {"9.2e10", 100'000'000, 9'200'000'000'000'000'000},
      {"1e11", 100'000'000, refused},
      {"1e10", 100'000'000, 1'000'000'000'000'000'000},
      {"18446744073709551617e-8", 100'000'000, refused},
      {"9.223372036854775807e18", 1, kInt64Max},
      {"9.223372036854775808e18", 1, refused},
      {"1e18", 1, 1'000'000'000'000'000'000},
      {"1e19", 1, refused},
      {"15e-1", 1, refused},
      {"150e-1", 1, 15},
      {"1.5e1", 1, 15},
      {"9223372.036854775807", 1'000'000'000'000, kInt64Max},
      {"9.223372036854775807e6", 1'000'000'000'000, kInt64Max},
      {"9.223372036854775808e6", 1'000'000'000'000, refused},
      {"1e-12", 1'000'000'000'000, 1},
      {"1e-13", 1'000'000'000'000, refused},
      {"10e-13", 1'000'000'000'000, 1},
  };
  DecimalReader read;
  for (const Case& c : cases)
  {
    SCOPED_TRACE(std::string(c.text) + " at " + std::to_string(c.scale));
    EXPECT_EQ(read(c.text, c.scale), c.raw);
  }
}

TEST(VenueControlRefusals, AHugeExponentOrALongNumberIsAnsweredAtOnce)
{
  const std::string nines(5'000, '9');
  const std::string zeros(5'000, '0');
  const std::string refused[] = {
      "1e2147483647",
      "-1e2147483647",
      "1e-2147483648",
      "1e2147483648",
      "1e-2147483649",
      "1e99999999999",
      "1e-99999999999",
      "1e9223372036854775808",
      "1e" + nines,
      "1e-" + nines,
      "1." + zeros + "1e2147483647",
      "0." + zeros + "1e-2147483648",
      nines,
      nines + "e-4990",
      "0." + nines,
      "0." + nines + "e2147483647",
      "1" + zeros + "e-5013",
      "1" + zeros,
  };
  const std::string zero[] = {
      "0e5",
      "0.000e-400",
      "0e2147483647",
      "-0e-2147483648",
      "0." + zeros,
      zeros + "." + zeros + "e-2147483648",
      zeros + "e2147483647",
  };
  const std::string one[] = {
      "1" + zeros + "e-5000",
      "1" + zeros + "." + zeros + "e-5000",
      "0." + zeros + "1e5001",
      zeros + "1",
      zeros + "1." + zeros,
      "1e" + zeros,
      "1e-" + zeros,
      "0." + zeros + "1e" + zeros + "5001",
  };
  DecimalReader read;
  const auto start = std::chrono::steady_clock::now();
  for (int round = 0; round < 50; ++round)
  {
    for (const int64_t scale : kScales)
    {
      for (const std::string& text : refused)
      {
        ASSERT_EQ(read(text, scale), std::nullopt) << text.substr(0, 40) << " at " << scale;
      }
      for (const std::string& text : zero)
      {
        ASSERT_EQ(read(text, scale), 0) << text.substr(0, 40) << " at " << scale;
      }
      for (const std::string& text : one)
      {
        ASSERT_EQ(read(text, scale), scale) << text.substr(0, 40) << " at " << scale;
      }
    }
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
}

// Nought is nought, also with an exponent that no number of 32 bits holds.
TEST(VenueControlRefusals, AZeroIsZeroWhateverItsExponent)
{
  DecimalReader read;
  for (const char* text : {"0e2147483648", "0e99999999999", "0.00e-99999999999", "-0e99999999999999999999"})
  {
    EXPECT_EQ(read(text, 100'000'000), 0) << text;
  }
}

TEST(VenueControlRefusals, WhatIsNotANumberIsRefusedInEveryField)
{
  const std::vector<std::string> notNumbers = {
      "e5", ".", "1e", "1e+", "1e-", "1e+-2", "1e-+2", "1e--2", "1e++2", "1e2.5", "1e2e3", "1.2.3", "..5", "--1",
      "+-1", "-+1", "++1", "-", "+", "-.", ".e5", "1e5x", "x1", "1x", "1_000", "0x10", "0x1p4", "nan", "-nan", "inf",
      "+inf", "infinity", "true", "null"};
  eachDecimalField([&](const Verb& v, const std::string& field, const Fields& fields)
                   {
                     for (const std::string& text : notNumbers)
                     {
                       Console c;
                       c.expectRefused(request(v.method, with(fields, field, text)), kBadField);
                       c.expectRefused(request(v.method, with(fields, field, quoted(text))), kBadField);
                     }
                     Console c;
                     c.expectRefused(request(v.method, with(fields, field, "\"\"")), kBadField); });

  DecimalReader read;
  for (const int64_t scale : kScales)
  {
    for (const std::string& text : notNumbers)
    {
      EXPECT_EQ(read(text, scale), std::nullopt) << text;
    }
  }
}

TEST(VenueControlRefusals, APointWithNothingOnOneSideAndASignedExponentAreNumbers)
{
  const std::pair<const char*, int64_t> tenths[] = {
      {".5", 5}, {"5.", 50}, {"+1.5", 15}, {"1E2", 1'000}, {"1e+2", 1'000}, {"-.5", -5}, {"-5.", -50}, {"+.5", 5}, {"5.e1", 500}, {".5E+1", 50}, {"50e-2", 5}, {"1e0", 10}, {"1e-0", 10}, {"1e+02", 1'000}, {"007", 70}};
  DecimalReader read;
  for (const int64_t scale : {int64_t{10}, int64_t{10'000}, int64_t{100'000'000}, int64_t{1'000'000'000'000}})
  {
    for (const auto& [text, value] : tenths)
    {
      SCOPED_TRACE(std::string(text) + " at " + std::to_string(scale));
      EXPECT_EQ(read(text, scale), value * (scale / 10));
      EXPECT_EQ(read(quoted(text), scale), value * (scale / 10));
    }
  }
}

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_info_requests_misc.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_misc.h"

namespace lrvx::hl
{

namespace
{

// The single key of an object-shaped union and the value under it.
bool singleKey(simdjson::dom::object obj, std::string_view& key, simdjson::dom::element& value,
               std::string& err)
{
  const size_t n = obj.size();
  if (n != 1)
  {
    err = "expected one key, got " + std::to_string(n);
    return false;
  }
  for (auto kv : obj)
  {
    key = kv.key;
    value = kv.value;
  }
  return true;
}

// Reads `value` into `slot`, its errors prefixed with `key`.
template <typename T>
bool decodeVariant(simdjson::dom::element value, std::string_view key, std::optional<T>& slot,
                   std::string& err)
{
  slot.emplace();
  if (!decode(value, *slot, err))
  {
    detail::prefixKey(err, key);
    return false;
  }
  return true;
}

}  // namespace

bool hlDecode(simdjson::dom::element e, VaultRelationship& out, std::string& err)
{
  out = VaultRelationship{};
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("object", e);
    return false;
  }
  simdjson::dom::element typeElement;
  if (obj.at_key("type").get(typeElement) != simdjson::SUCCESS)
  {
    err = "missing";
    detail::prefixKey(err, "type");
    return false;
  }
  if (!decode(typeElement, out.type, err))
  {
    detail::prefixKey(err, "type");
    return false;
  }
  if (out.type == "normal" || out.type == "child")
  {
    return true;
  }
  if (out.type == "parent")
  {
    simdjson::dom::element data;
    if (obj.at_key("data").get(data) != simdjson::SUCCESS)
    {
      err = "missing";
      detail::prefixKey(err, "data");
      return false;
    }
    return decodeVariant(data, "data", out.data, err);
  }
  out.raw.text = simdjson::minify(e);
  return true;
}

bool hlDecode(simdjson::dom::element e, DelegatorDelta& out, std::string& err)
{
  out = DelegatorDelta{};
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("object", e);
    return false;
  }
  std::string_view key;
  simdjson::dom::element value;
  if (!singleKey(obj, key, value, err))
  {
    return false;
  }
  out.kind.assign(key);
  if (key == "delegate")
  {
    return decodeVariant(value, key, out.delegate, err);
  }
  if (key == "cDeposit")
  {
    return decodeVariant(value, key, out.cDeposit, err);
  }
  if (key == "withdrawal")
  {
    return decodeVariant(value, key, out.withdrawal, err);
  }
  out.raw.text = simdjson::minify(e);
  return true;
}

bool hlDecode(simdjson::dom::element e, OutcomeTemplateRole& out, std::string& err)
{
  out = OutcomeTemplateRole{};
  std::string_view text;
  if (e.get(text) == simdjson::SUCCESS)
  {
    out.kind.assign(text);
    if (text != "question")
    {
      out.raw.text = simdjson::minify(e);
    }
    return true;
  }
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("string or object", e);
    return false;
  }
  std::string_view key;
  simdjson::dom::element value;
  if (!singleKey(obj, key, value, err))
  {
    return false;
  }
  out.kind.assign(key);
  if (key == "standaloneOutcome")
  {
    return decodeVariant(value, key, out.standaloneOutcome, err);
  }
  if (key == "questionOutcome")
  {
    return decodeVariant(value, key, out.questionOutcome, err);
  }
  out.raw.text = simdjson::minify(e);
  return true;
}

bool hlDecode(simdjson::dom::element e, OutcomeQuestionId& out, std::string& err)
{
  out = OutcomeQuestionId{};
  simdjson::dom::object obj;
  if (e.get(obj) != simdjson::SUCCESS)
  {
    err = detail::expected("object", e);
    return false;
  }
  std::string_view key;
  simdjson::dom::element value;
  if (!singleKey(obj, key, value, err))
  {
    return false;
  }
  out.kind.assign(key);
  if (key == "active")
  {
    return decodeVariant(value, key, out.active, err);
  }
  if (key == "settled")
  {
    return decodeVariant(value, key, out.settled, err);
  }
  out.raw.text = simdjson::minify(e);
  return true;
}

std::map<std::string, std::string, std::less<>> parseOutcomeDescription(std::string_view text)
{
  std::map<std::string, std::string, std::less<>> out;
  while (!text.empty())
  {
    const size_t bar = text.find('|');
    const std::string_view part = text.substr(0, bar);
    text = bar == std::string_view::npos ? std::string_view{} : text.substr(bar + 1);
    if (part.empty())
    {
      continue;
    }
    const size_t colon = part.find(':');
    const std::string_view key = part.substr(0, colon);
    const std::string_view value =
        colon == std::string_view::npos ? std::string_view{} : part.substr(colon + 1);
    if (out.find(key) == out.end())
    {
      out.emplace(std::string{key}, std::string{value});
    }
  }
  return out;
}

namespace info
{

namespace
{

template <typename R>
JsonObject start()
{
  JsonObject o;
  o.add("type", R::type);
  return o;
}

template <typename R>
std::string userBody(const std::string& user)
{
  return start<R>().add("user", user).str();
}

}  // namespace

std::string Portfolio::body() const { return userBody<Portfolio>(user); }

std::string VaultDetails::body() const
{
  return start<VaultDetails>().add("vaultAddress", vaultAddress).addOpt("user", user).str();
}

std::string UserVaultEquities::body() const { return userBody<UserVaultEquities>(user); }

std::string VaultSummaries::body() const { return start<VaultSummaries>().str(); }

std::string LeadingVaults::body() const { return userBody<LeadingVaults>(user); }

std::string Delegations::body() const { return userBody<Delegations>(user); }

std::string DelegatorSummary::body() const { return userBody<DelegatorSummary>(user); }

std::string DelegatorHistory::body() const { return userBody<DelegatorHistory>(user); }

std::string DelegatorRewards::body() const { return userBody<DelegatorRewards>(user); }

std::string ValidatorSummaries::body() const { return start<ValidatorSummaries>().str(); }

std::string BorrowLendUserState::body() const { return userBody<BorrowLendUserState>(user); }

std::string BorrowLendReserveState::body() const
{
  return start<BorrowLendReserveState>().add("token", token).str();
}

std::string AllBorrowLendReserveStates::body() const
{
  return start<AllBorrowLendReserveStates>().str();
}

std::string OutcomeMeta::body() const { return start<OutcomeMeta>().str(); }

std::string OutcomeTemplates::body() const { return start<OutcomeTemplates>().str(); }

std::string SettledOutcome::body() const
{
  return start<SettledOutcome>().add("outcome", outcome).str();
}

std::string OutcomeDeployerLimits::body() const
{
  return start<OutcomeDeployerLimits>().add("venue", venue).str();
}

}  // namespace info

}  // namespace lrvx::hl

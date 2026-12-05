/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Live check of the Hyperliquid client layer against the venue's testnet.
//
// Runs only when LRVX_HL_TESTNET_ENV names a file holding
//   HL_TESTNET_PRIVATE_KEY=0x...   (the account's own key, not an API wallet)
//   HL_TESTNET_ADDRESS=0x...
// The key is never printed or logged. The transport refuses any URL outside
// the testnet API, so nothing signed can reach mainnet.
//
// Every action prints its JSON (never the signature) and the venue's answer.
// Refusals and decode failures are printed as FINDING lines and summarised by
// the last test, which also leaves the account flat.

#include "lrvx-connectors/hyperliquid/hl_actions.h"
#include "lrvx-connectors/hyperliquid/hl_crypto.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_account.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_market.h"
#include "lrvx-connectors/hyperliquid/hl_info_requests_misc.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hl_ws_client.h"
#include "lrvx-connectors/hyperliquid/hl_ws_subscriptions.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_user_stream.h"
#include "lrvx-connectors/net/curl_transport.h"
#include "lrvx-connectors/net/ix_websocket_client.h"

#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_execution_listener.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order_tracker.h>

#include <gtest/gtest.h>
#include <simdjson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
namespace act = lrvx::hl::action;
namespace info = lrvx::hl::info;

namespace
{

constexpr std::string_view kApiUrl = "https://api.hyperliquid-testnet.xyz";
constexpr std::string_view kWsUrl = "wss://api.hyperliquid-testnet.xyz/ws";
static_assert(hl::kTestnetApiUrl == kApiUrl);
static_assert(hl::kTestnetWsUrl == kWsUrl);

constexpr std::chrono::milliseconds kCallTimeout{20000};

int64_t nowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string lower(std::string s)
{
  for (char& c : s)
  {
    if (c >= 'A' && c <= 'Z')
    {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return s;
}

std::string_view trim(std::string_view v)
{
  while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r'))
  {
    v.remove_prefix(1);
  }
  while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r'))
  {
    v.remove_suffix(1);
  }
  return v;
}

bool isHex(char c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// The test account's address, lowercase; set once the credentials are read.
std::string& selfAddress()
{
  static std::string a;
  return a;
}

// Replaces every 20-byte address but the test account's, so nothing printed
// names another user.
std::string redact(std::string_view text)
{
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size())
  {
    if (i + 2 <= text.size() && text[i] == '0' && (text[i + 1] == 'x' || text[i + 1] == 'X'))
    {
      size_t j = i + 2;
      while (j < text.size() && isHex(text[j]))
      {
        ++j;
      }
      if (j - (i + 2) == 40)
      {
        const std::string addr = lower(std::string{text.substr(i, j - i)});
        out += addr == selfAddress() ? addr : std::string{"0x<other>"};
        i = j;
        continue;
      }
      out.append(text.substr(i, j - i));
      i = j;
      continue;
    }
    out.push_back(text[i]);
    ++i;
  }
  return out;
}

std::string cut(std::string_view text, size_t n = 600)
{
  if (text.size() <= n)
  {
    return std::string{text};
  }
  return std::string{text.substr(0, n)} + "...(" + std::to_string(text.size()) + " bytes)";
}

std::string show(std::string_view text, size_t n = 600) { return cut(redact(text), n); }

// Walks an error path ("a.b[3].c", ["key"] for odd keys) as far as the
// document goes and shows the element reached, so a "missing" key shows the
// object that lacks it.
std::string snippetAt(std::string_view json, std::string_view error)
{
  thread_local simdjson::dom::parser parser;
  simdjson::dom::element el;
  if (parser.parse(json.data(), json.size()).get(el))
  {
    return "(not JSON) " + show(json, 300);
  }
  const size_t colon = error.find(": ");
  std::string_view path =
      colon == std::string_view::npos ? std::string_view{} : error.substr(0, colon);
  std::string walked;
  simdjson::dom::element parent = el;
  size_t i = 0;
  while (i < path.size())
  {
    if (path[i] == '.')
    {
      ++i;
      continue;
    }
    simdjson::dom::element next;
    std::string segment;
    if (path[i] == '[' && i + 1 < path.size() && path[i + 1] == '"')
    {
      const size_t end = path.find("\"]", i + 2);
      if (end == std::string_view::npos)
      {
        break;
      }
      segment = std::string{path.substr(i + 2, end - i - 2)};
      i = end + 2;
      if (!el.is_object() || el.get_object().value()[segment].get(next))
      {
        break;
      }
      walked += "[\"" + segment + "\"]";
    }
    else if (path[i] == '[')
    {
      const size_t end = path.find(']', i);
      if (end == std::string_view::npos)
      {
        break;
      }
      const size_t index =
          std::strtoull(std::string{path.substr(i + 1, end - i - 1)}.c_str(), nullptr, 10);
      i = end + 1;
      if (!el.is_array() || el.get_array().value().at(index).get(next))
      {
        break;
      }
      walked += "[" + std::to_string(index) + "]";
    }
    else
    {
      size_t end = i;
      while (end < path.size() && path[end] != '.' && path[end] != '[')
      {
        ++end;
      }
      segment = std::string{path.substr(i, end - i)};
      i = end;
      if (!el.is_object() || el.get_object().value()[segment].get(next))
      {
        break;
      }
      walked += (walked.empty() ? "" : ".") + segment;
    }
    parent = el;
    el = next;
  }
  std::string out = "at " + (walked.empty() ? std::string{"<root>"} : walked) + ": " +
                    show(simdjson::minify(el), 500);
  if (!walked.empty())
  {
    out += "\n    in " + show(simdjson::minify(parent), 500);
  }
  return out;
}

// Everything the venue refused or that did not decode, for the final summary.

std::vector<std::string>& findings()
{
  static std::vector<std::string> f;
  return f;
}

void finding(const std::string& text)
{
  const std::string r = redact(text);
  std::cout << "FINDING: " << r << "\n";
  findings().push_back(r);
}

void note(const std::string& text) { std::cout << "  " << redact(text) << "\n"; }

bool isTestnetApi(std::string_view url)
{
  return url.starts_with(kApiUrl) && url.size() > kApiUrl.size() && url[kApiUrl.size()] == '/';
}

class TestnetOnlyTransport final : public ITransport
{
 public:
  explicit TestnetOnlyTransport(std::shared_ptr<ITransport> inner) : _inner(std::move(inner)) {}

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    if (!isTestnetApi(url))
    {
      onError("refused by the test: not a testnet URL");
      return;
    }
    _inner->post(url, body, headers, std::move(onSuccess), std::move(onError));
  }

  void stop() override { _inner->stop(); }

 private:
  std::shared_ptr<ITransport> _inner;
};

// The venue allows 1200 weight per minute per IP; stay well below it.
class WeightBudget
{
 public:
  void spend(int weight)
  {
    using Clock = std::chrono::steady_clock;
    for (;;)
    {
      const auto now = Clock::now();
      while (!_spent.empty() && now - _spent.front().first > std::chrono::seconds(61))
      {
        _spent.pop_front();
      }
      int sum = 0;
      for (const auto& [t, w] : _spent)
      {
        sum += w;
      }
      if (sum + weight <= kLimit || _spent.empty())
      {
        _spent.emplace_back(now, weight);
        return;
      }
      const auto wait = _spent.front().first + std::chrono::seconds(62) - now;
      std::this_thread::sleep_for(wait);
    }
  }

 private:
  static constexpr int kLimit = 900;
  std::deque<std::pair<std::chrono::steady_clock::time_point, int>> _spent;
};

WeightBudget& budget()
{
  static WeightBudget b;
  return b;
}

struct Testnet
{
  std::shared_ptr<ITransport> transport;
  // Shared so the order executor can be handed the same clients.
  std::shared_ptr<hl::InfoClient> info;
  std::shared_ptr<hl::ExchangeClient> exchange;
  // For further exchange clients of the same account.
  std::shared_ptr<hl::ISigner> signer;
  std::string address;
  std::string error;
};

std::string unquote(std::string_view v)
{
  v = trim(v);
  if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front())
  {
    v = v.substr(1, v.size() - 2);
  }
  return std::string{v};
}

// Only the signer and the address leave this function; every buffer that
// held the key is wiped.
Testnet makeTestnet(const char* path)
{
  Testnet t;
  std::shared_ptr<hl::ISigner> signer;
  bool sawKey = false;
  std::string address;
  {
    std::ifstream in(path);
    if (!in)
    {
      t.error = "cannot open the file named by LRVX_HL_TESTNET_ENV";
      return t;
    }
    std::string line;
    while (std::getline(in, line))
    {
      std::string_view v = trim(line);
      if (v.starts_with("export "))
      {
        v = trim(v.substr(7));
      }
      const size_t eq = v.find('=');
      if (eq != std::string_view::npos && !v.starts_with("#"))
      {
        const std::string_view name = trim(v.substr(0, eq));
        if (name == "HL_TESTNET_PRIVATE_KEY")
        {
          std::string value = unquote(v.substr(eq + 1));
          signer = hl::makeLocalSigner(value);
          hl::detail::cleanse(value.data(), value.size());
          sawKey = true;
        }
        else if (name == "HL_TESTNET_ADDRESS")
        {
          address = lower(unquote(v.substr(eq + 1)));
        }
      }
      hl::detail::cleanse(line.data(), line.size());
    }
  }
  if (!sawKey)
  {
    t.error = "HL_TESTNET_PRIVATE_KEY is not in the credentials file";
    return t;
  }
  if (!signer)
  {
    t.error = "HL_TESTNET_PRIVATE_KEY is not a usable secp256k1 key";
    return t;
  }
  if (address.empty())
  {
    t.error = "HL_TESTNET_ADDRESS is not in the credentials file";
    return t;
  }
  if (signer->address() != address)
  {
    t.error = "the key's address " + signer->address() + " is not HL_TESTNET_ADDRESS " + address;
    return t;
  }
  t.address = address;
  selfAddress() = address;

  auto curl = std::make_shared<CurlTransport>();
  t.transport = std::make_shared<TestnetOnlyTransport>(curl);
  t.info = std::make_shared<hl::InfoClient>(t.transport, kApiUrl);
  t.exchange = std::make_shared<hl::ExchangeClient>(t.transport, kApiUrl, signer, false);
  t.signer = signer;
  if (t.info->url() != std::string{kApiUrl} + "/info" ||
      t.exchange->url() != std::string{kApiUrl} + "/exchange" || t.exchange->isMainnet())
  {
    t.error = "refusing to run: the clients are not pointed at testnet";
  }
  return t;
}

Testnet& testnet()
{
  static Testnet t = makeTestnet(std::getenv("LRVX_HL_TESTNET_ENV"));
  return t;
}

const std::string& self() { return testnet().address; }

struct RawAnswer
{
  bool ok{false};
  std::string text;  // the body, or the transport's error with the venue's text
};

RawAnswer infoRaw(const std::string& body, int weight)
{
  budget().spend(weight);
  auto r = testnet().info->callRaw(body, kCallTimeout);
  if (!r)
  {
    return {false, r.error};
  }
  return {true, std::move(r.value)};
}

template <hl::InfoRequest R>
std::optional<typename R::Response> query(const R& request)
{
  const RawAnswer raw = infoRaw(request.body(), R::weight);
  if (!raw.ok)
  {
    ADD_FAILURE() << R::type << " failed: " << show(raw.text) << "\n  request "
                  << show(request.body());
    return std::nullopt;
  }
  auto parsed = hl::parse<typename R::Response>(raw.text);
  if (!parsed)
  {
    ADD_FAILURE() << R::type << " does not decode: " << parsed.error << "\n  "
                  << snippetAt(raw.text, parsed.error);
    return std::nullopt;
  }
  return std::move(parsed.value);
}

// Prints the venue's raw answer to a request, for checks that need to show
// what the venue holds rather than what decoded.
template <hl::InfoRequest R>
void dumpRaw(const std::string& label, const R& request, size_t n = 1500)
{
  const RawAnswer raw = infoRaw(request.body(), R::weight);
  note(label + ": " + show(raw.text, n));
}

// Polls until pred holds or the timeout passes.
template <typename F>
bool eventually(F&& pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(8000))
{
  const auto end = std::chrono::steady_clock::now() + timeout;
  for (;;)
  {
    if (pred())
    {
      return true;
    }
    if (std::chrono::steady_clock::now() >= end)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
  }
}

struct PerpInfo
{
  int asset{0};
  int szDecimals{0};
};

const std::map<std::string, PerpInfo>& perps()
{
  static std::map<std::string, PerpInfo> m;
  static bool loaded = false;
  if (!loaded)
  {
    if (auto meta = query(info::Meta{}))
    {
      for (size_t i = 0; i < meta->universe.size(); ++i)
      {
        m[meta->universe[i].name] = {static_cast<int>(i), meta->universe[i].szDecimals};
      }
      loaded = true;
    }
  }
  return m;
}

struct Market
{
  std::string coin;
  int asset{0};
  int szDecimals{0};
  double mid{0};
  double bid{0};
  double ask{0};
  // The venue's MAX_DECIMALS for the asset's prices: 6 for perps, 8 for spot.
  int maxDecimals{6};
};

bool isSpotCoin(const std::string& coin)
{
  return coin.starts_with("@") || coin.find('/') != std::string::npos;
}

bool isBuilderCoin(const std::string& coin) { return coin.find(':') != std::string::npos; }

// For a first-dex perp ("BTC"), a spot pair ("PURR/USDC", "@1035"), or a
// builder-deployed perp ("xyz:XYZ100").
std::optional<Market> assetOf(const std::string& coin)
{
  if (isSpotCoin(coin))
  {
    auto meta = query(info::SpotMeta{});
    if (!meta)
    {
      return std::nullopt;
    }
    for (const auto& pair : meta->universe)
    {
      if (pair.name != coin)
      {
        continue;
      }
      for (const auto& token : meta->tokens)
      {
        if (token.index == pair.tokens.first)
        {
          Market m{coin, hl::spotAssetId(pair.index), token.szDecimals};
          m.maxDecimals = 8;
          return m;
        }
      }
    }
    return std::nullopt;
  }
  if (isBuilderCoin(coin))
  {
    const std::string dex = coin.substr(0, coin.find(':'));
    auto dexs = query(info::PerpDexs{});
    auto meta = query(info::Meta{.dex = dex});
    if (!dexs || !meta)
    {
      return std::nullopt;
    }
    for (size_t i = 0; i < dexs->size(); ++i)
    {
      if (!(*dexs)[i] || (*dexs)[i]->name != dex)
      {
        continue;
      }
      for (size_t j = 0; j < meta->universe.size(); ++j)
      {
        if (meta->universe[j].name == coin)
        {
          return Market{coin, hl::builderPerpAssetId(static_cast<int>(i), static_cast<int>(j)),
                        meta->universe[j].szDecimals};
        }
      }
    }
    return std::nullopt;
  }
  const auto& p = perps();
  auto it = p.find(coin);
  if (it == p.end())
  {
    return std::nullopt;
  }
  return Market{coin, it->second.asset, it->second.szDecimals};
}

std::optional<Market> marketOf(const std::string& coin)
{
  auto m = assetOf(coin);
  if (!m)
  {
    return std::nullopt;
  }
  auto book = query(info::L2Book{.coin = coin});
  if (!book || !*book || (*book)->bids().empty() || (*book)->asks().empty())
  {
    return std::nullopt;
  }
  m->bid = (*book)->bids().front().px.number();
  m->ask = (*book)->asks().front().px.number();
  m->mid = (m->bid + m->ask) / 2;
  return m;
}

// BTC when its testnet book is two-sided and tight, else ETH.
std::optional<Market> market()
{
  for (const char* coin : {"BTC", "ETH"})
  {
    auto m = marketOf(coin);
    if (m && (m->ask - m->bid) / m->mid < 0.01)
    {
      return m;
    }
    if (m)
    {
      note(std::string{coin} + " book is wide: bid " + std::to_string(m->bid) + " ask " +
           std::to_string(m->ask));
    }
  }
  return marketOf("BTC");
}

std::string trimZeros(std::string s)
{
  if (s.find('.') != std::string::npos)
  {
    while (!s.empty() && s.back() == '0')
    {
      s.pop_back();
    }
    if (!s.empty() && s.back() == '.')
    {
      s.pop_back();
    }
  }
  return s;
}

// A price the venue accepts: at most 5 significant figures and
// maxDecimals - szDecimals decimals (6 for perps, 8 for spot); above 5
// integer digits an integer, which the venue always accepts.
std::string pxText(double px, int szDecimals, int maxDecimals = 6)
{
  const int intDigits = static_cast<int>(std::floor(std::log10(px))) + 1;
  const int decimals = std::clamp(5 - intDigits, 0, std::max(0, maxDecimals - szDecimals));
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.*f", decimals, px);
  return trimZeros(buf);
}

// The smallest size at szDecimals whose notional at px reaches usd.
std::string szText(double usd, double px, int szDecimals)
{
  const double scale = std::pow(10.0, szDecimals);
  const double sz = std::ceil(usd / px * scale - 1e-9) / scale;
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.*f", szDecimals, sz);
  return trimZeros(buf);
}

std::string newCloid()
{
  std::random_device rd;
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string s = "0x";
  for (int i = 0; i < 32; ++i)
  {
    s.push_back(kDigits[rd() & 15]);
  }
  return s;
}

bool samePrice(const hl::Decimal& a, std::string_view b)
{
  auto x = a.price();
  auto y = hl::Decimal{std::string{b}}.price();
  return x && y && *x == *y;
}

bool sameQty(const hl::Decimal& a, std::string_view b)
{
  auto x = a.quantity();
  auto y = hl::Decimal{std::string{b}}.quantity();
  return x && y && *x == *y;
}

std::string actionOf(const std::string& signedBody)
{
  simdjson::dom::parser parser;
  simdjson::dom::element el;
  if (parser.parse(signedBody).get(el) || el["action"].get(el))
  {
    return "(action not found)";
  }
  return simdjson::minify(el);
}

template <hl::ExchangeAction A>
struct Sent
{
  std::string actionJson;
  std::string answer;  // the venue's body, or the transport's error
  bool reachedVenue{false};
  hl::Result<typename A::Response> result;

  bool ok() const { return reachedVenue && result.ok(); }
  // The venue accepted the action but the answer did not decode.
  bool decodeFailed() const
  {
    return reachedVenue && !result.ok() && answer.find("\"status\":\"ok\"") != std::string::npos;
  }
  std::string describe() const
  {
    return "action " + show(actionJson, 2000) + "\n  venue: " + show(answer, 1500) +
           (result.ok() ? std::string{} : "\n  client error: " + show(result.error));
  }
};

template <hl::ExchangeAction A>
Sent<A> send(const A& action, const hl::SendOptions& options = {})
{
  Sent<A> s;
  auto& t = testnet();
  auto body = t.exchange->signedBody(action, options);
  if (!body)
  {
    s.answer = "not signed: " + body.error;
    s.result.error = s.answer;
    return s;
  }
  s.actionJson = actionOf(body.value);
  budget().spend(1);
  auto raw = t.exchange->postAndWait(std::move(body.value), kCallTimeout);
  if (!raw)
  {
    s.answer = raw.error;
    s.result.error = raw.error;
  }
  else
  {
    s.reachedVenue = true;
    s.answer = raw.value;
    s.result = hl::decodeExchangeResponse<typename A::Response>(raw.value);
  }
  std::cout << "  -> " << A::type << " " << show(s.actionJson, 2000) << "\n  <- "
            << show(s.answer, 1500) << "\n";
  return s;
}

template <typename A>
bool expectOk(const Sent<A>& s, const std::string& what)
{
  if (s.ok())
  {
    return true;
  }
  if (s.decodeFailed())
  {
    finding("answer to " + what + " does not decode: " + s.result.error + "\n  " +
            snippetAt(s.answer, s.result.error) + "\n  " + s.describe());
  }
  else
  {
    finding(what + " refused\n  " + s.describe());
  }
  ADD_FAILURE() << what << " failed\n  " << s.describe();
  return false;
}

// For actions the venue may refuse on account grounds (volume, mode): a
// refusal is recorded, not a failure. A decode failure or a transport error
// (HTTP status: the venue could not read the action) still fails.
template <typename A>
bool okOrRecord(const Sent<A>& s, const std::string& what)
{
  if (s.ok())
  {
    return true;
  }
  if (!s.reachedVenue || s.decodeFailed())
  {
    return expectOk(s, what);
  }
  finding(what + " refused by the venue (recorded, not a failure)\n  " + s.describe());
  return false;
}

act::OrderWire limitWire(const Market& m, bool isBuy, const std::string& px, const std::string& sz,
                         act::Tif tif, bool reduceOnly, std::optional<std::string> cloid)
{
  return act::OrderWire{.asset = m.asset,
                        .isBuy = isBuy,
                        .price = hl::Decimal{px},
                        .size = hl::Decimal{sz},
                        .reduceOnly = reduceOnly,
                        .type = act::LimitOrderType{tif},
                        .cloid = std::move(cloid)};
}

// dex "" lists the first perp dex and spot; a builder-deployed dex by name.
std::optional<hl::OpenOrder> openOrder(uint64_t oid, const std::string& dex = "")
{
  auto orders = query(info::OpenOrders{.user = self(), .dex = dex});
  if (!orders)
  {
    return std::nullopt;
  }
  for (const auto& o : *orders)
  {
    if (o.oid == oid)
    {
      return o;
    }
  }
  return std::nullopt;
}

std::optional<hl::OrderStatusResponse> orderStatus(std::variant<uint64_t, std::string> id)
{
  return query(info::OrderStatus{.user = self(), .oid = std::move(id)});
}

std::string idText(const std::variant<uint64_t, std::string>& id)
{
  return std::holds_alternative<uint64_t>(id) ? "oid " + std::to_string(std::get<uint64_t>(id))
                                              : "cloid " + std::get<std::string>(id);
}

// orderStatus by oid or cloid reaches `status` (polling, the venue's view may
// lag the action's answer); checks the order found is expectOid.
void expectOrderStatus(const std::variant<uint64_t, std::string>& id, const std::string& status,
                       std::optional<uint64_t> expectOid)
{
  std::optional<hl::OrderStatusResponse> last;
  const bool reached = eventually(
      [&]
      {
        last = orderStatus(id);
        return last && last->order && last->order->status == status;
      });
  if (!reached)
  {
    ADD_FAILURE() << "orderStatus by " << idText(id) << " did not reach \"" << status
                  << "\": " << (last ? show(last->raw.text) : std::string{"no answer"});
    return;
  }
  note("orderStatus by " + idText(id) + ": " + status + " (oid " +
       std::to_string(last->order->order.oid) + ")");
  if (expectOid)
  {
    EXPECT_EQ(last->order->order.oid, *expectOid) << "orderStatus by " << idText(id);
  }
}

// Checks that openOrders shows the order as the client sent it.
void expectResting(uint64_t oid, const std::string& coin, const std::string& side,
                   const std::string& px, const std::string& sz,
                   const std::optional<std::string>& cloid, const std::string& dex = "")
{
  std::optional<hl::OpenOrder> o;
  if (!eventually(
          [&]
          {
            o = openOrder(oid, dex);
            return o.has_value();
          }))
  {
    ADD_FAILURE() << "oid " << oid << " is not in openOrders";
    return;
  }
  EXPECT_EQ(o->coin, coin);
  EXPECT_EQ(o->side, side);
  EXPECT_TRUE(samePrice(o->limitPx, px)) << "limitPx " << o->limitPx.text() << " sent " << px;
  EXPECT_TRUE(sameQty(o->sz, sz)) << "sz " << o->sz.text() << " sent " << sz;
  if (cloid)
  {
    EXPECT_EQ(o->cloid.value_or("<none>"), *cloid);
  }
}

void expectGone(uint64_t oid, const std::string& dex = "")
{
  EXPECT_TRUE(eventually(
      [&]
      {
        return !openOrder(oid, dex).has_value();
      }))
      << "oid " << oid << " is still in openOrders";
}

std::optional<hl::PerpPosition> position(const std::string& coin)
{
  auto ch = query(info::ClearinghouseState{.user = self()});
  if (!ch)
  {
    return std::nullopt;
  }
  for (const auto& p : ch->assetPositions)
  {
    if (p.position.coin == coin && p.position.szi.number() != 0)
    {
      return p.position;
    }
  }
  return std::nullopt;
}

// The fills of one order since a time, once they add up to totalSz.
std::vector<hl::UserFill> fillsOf(uint64_t oid, int64_t since, const hl::Decimal& totalSz)
{
  std::vector<hl::UserFill> mine;
  const double want = totalSz.number();
  eventually(
      [&]
      {
        mine.clear();
        auto fills = query(
            info::UserFillsByTime{.user = self(), .startTime = since, .aggregateByTime = false});
        if (!fills)
        {
          return false;
        }
        double sum = 0;
        for (const auto& f : *fills)
        {
          if (f.oid == oid)
          {
            mine.push_back(f);
            sum += f.sz.number();
          }
        }
        return std::abs(sum - want) < 1e-12;
      });
  return mine;
}

// userFillsByTime and orderStatus agree with what the order's answer said.
void expectFilledAsReported(uint64_t oid, const hl::FilledOrder& filled, int64_t since,
                            const std::optional<std::string>& cloid)
{
  auto fills = fillsOf(oid, since, filled.totalSz);
  double sz = 0;
  double ntl = 0;
  for (const auto& f : fills)
  {
    sz += f.sz.number();
    ntl += f.sz.number() * f.px.number();
    if (cloid)
    {
      EXPECT_EQ(f.cloid.value_or("<none>"), *cloid) << "fill tid " << f.tid;
    }
  }
  ASSERT_FALSE(fills.empty()) << "no fill of oid " << oid << " in userFillsByTime";
  EXPECT_NEAR(sz, filled.totalSz.number(), 1e-12) << "fills of oid " << oid;
  const double vwap = ntl / sz;
  EXPECT_NEAR(vwap, filled.avgPx.number(), filled.avgPx.number() * 1e-6)
      << "avgPx " << filled.avgPx.text() << " vs fills' vwap";
  note("oid " + std::to_string(oid) + ": " + std::to_string(fills.size()) + " fill(s), totalSz " +
       filled.totalSz.text() + " avgPx " + filled.avgPx.text());
  expectOrderStatus(oid, "filled", oid);
}

void flattenDex(const std::string& dex);

// The builder-deployed dexes a test traded on, so the cleanup looks there too.
std::set<std::string>& touchedDexes()
{
  static std::set<std::string> d;
  return d;
}

// Cancels every open order (first dex and spot, and every builder dex a test
// touched) and closes every perp position with reduce-only IOC.
void flatten()
{
  std::vector<std::string> dexes{""};
  dexes.insert(dexes.end(), touchedDexes().begin(), touchedDexes().end());
  for (const auto& dex : dexes)
  {
    flattenDex(dex);
  }
  EXPECT_TRUE(eventually(
      [&]
      {
        for (const auto& dex : dexes)
        {
          auto c = query(info::ClearinghouseState{.user = self(), .dex = dex});
          auto o = query(info::FrontendOpenOrders{.user = self(), .dex = dex});
          if (!c || !o || !o->empty())
          {
            return false;
          }
          for (const auto& ap : c->assetPositions)
          {
            if (ap.position.szi.number() != 0)
            {
              return false;
            }
          }
        }
        return true;
      }))
      << "account not flat after cleanup";
}

void flattenDex(const std::string& dex)
{
  if (auto orders = query(info::FrontendOpenOrders{.user = self(), .dex = dex});
      orders && !orders->empty())
  {
    act::Cancel cancel;
    for (const auto& o : *orders)
    {
      auto a = assetOf(o.coin);
      if (!a)
      {
        ADD_FAILURE() << "open order on " << o.coin << " (no asset index found) left alone";
        continue;
      }
      cancel.cancels.push_back({a->asset, o.oid});
    }
    if (!cancel.cancels.empty())
    {
      auto s = send(cancel);
      expectOk(s, "cleanup cancel");
    }
  }
  auto ch = query(info::ClearinghouseState{.user = self(), .dex = dex});
  if (ch)
  {
    for (const auto& ap : ch->assetPositions)
    {
      const auto& pos = ap.position;
      const double szi = pos.szi.number();
      if (szi == 0)
      {
        continue;
      }
      auto m = marketOf(pos.coin);
      if (!m)
      {
        ADD_FAILURE() << "cannot price " << pos.coin << " to close its position";
        continue;
      }
      std::string size = pos.szi.text();
      if (!size.empty() && size.front() == '-')
      {
        size.erase(0, 1);
      }
      const bool isBuy = szi < 0;
      const std::string px = pxText(isBuy ? m->ask * 1.05 : m->bid * 0.95, m->szDecimals);
      auto s = send(act::Order{
          .orders = {limitWire(*m, isBuy, px, size, act::Tif::Ioc, true, std::nullopt)}});
      expectOk(s, "cleanup close of " + pos.coin);
    }
  }
}

struct FlattenAtEnd
{
  ~FlattenAtEnd() { flatten(); }
};

class HlTestnet : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    if (!std::getenv("LRVX_HL_TESTNET_ENV"))
    {
      GTEST_SKIP() << "LRVX_HL_TESTNET_ENV is not set";
    }
    auto& t = testnet();
    ASSERT_TRUE(t.error.empty()) << t.error;
    ASSERT_TRUE(isTestnetApi(t.info->url()));
    ASSERT_TRUE(isTestnetApi(t.exchange->url()));
    ASSERT_FALSE(t.exchange->isMainnet());
  }
};

template <typename Tuple, typename F>
void forEachType(F&& f)
{
  [&]<size_t... I>(std::index_sequence<I...>)
  {
    (f.template operator()<std::tuple_element_t<I, Tuple>>(), ...);
  }(std::make_index_sequence<std::tuple_size_v<Tuple>>{});
}

struct InfoParams
{
  std::string user;
  std::string coin{"BTC"};
  int64_t now{0};
  std::string builderDex;
  std::string tokenId;
  int marginTableId{0};
  std::string vault;
  std::string outcomeVenue;
  int64_t outcome{0};
};

template <typename R>
R makeRequest(const InfoParams& p)
{
  constexpr int64_t kDay = 24 * 3600 * 1000LL;
  if constexpr (std::is_same_v<R, info::UserFills>)
  {
    return {.user = p.user, .aggregateByTime = false};
  }
  else if constexpr (std::is_same_v<R, info::UserFillsByTime>)
  {
    return {.user = p.user, .startTime = p.now - 7 * kDay, .aggregateByTime = false};
  }
  else if constexpr (std::is_same_v<R, info::OrderStatus>)
  {
    return {.user = p.user, .oid = uint64_t{1}};
  }
  else if constexpr (std::is_same_v<R, info::UserTwapSliceFillsByTime> ||
                     std::is_same_v<R, info::UserFunding>)
  {
    return {.user = p.user, .startTime = p.now - 7 * kDay};
  }
  else if constexpr (std::is_same_v<R, info::UserNonFundingLedgerUpdates>)
  {
    return {.user = p.user, .startTime = p.now - 30 * kDay};
  }
  else if constexpr (std::is_same_v<R, info::ActiveAssetData>)
  {
    return {.user = p.user, .coin = p.coin};
  }
  else if constexpr (std::is_same_v<R, info::MaxBuilderFee>)
  {
    return {.user = p.user, .builder = p.user};
  }
  else if constexpr (std::is_same_v<R, info::L2Book> || std::is_same_v<R, info::RecentTrades> ||
                     std::is_same_v<R, info::PerpAnnotation>)
  {
    return {.coin = p.coin};
  }
  else if constexpr (std::is_same_v<R, info::CandleSnapshot>)
  {
    return {.coin = p.coin, .interval = "1h", .startTime = p.now - kDay};
  }
  else if constexpr (std::is_same_v<R, info::FundingHistory>)
  {
    return {.coin = p.coin, .startTime = p.now - kDay};
  }
  else if constexpr (std::is_same_v<R, info::PerpDexLimits>)
  {
    return {.dex = p.builderDex};
  }
  else if constexpr (std::is_same_v<R, info::TokenDetails>)
  {
    return {.tokenId = p.tokenId};
  }
  else if constexpr (std::is_same_v<R, info::MarginTable>)
  {
    return {.id = p.marginTableId};
  }
  else if constexpr (std::is_same_v<R, info::VaultDetails>)
  {
    return {.vaultAddress = p.vault, .user = p.user};
  }
  else if constexpr (std::is_same_v<R, info::BorrowLendReserveState>)
  {
    return {.token = 0};
  }
  else if constexpr (std::is_same_v<R, info::SettledOutcome>)
  {
    return {.outcome = p.outcome};
  }
  else if constexpr (std::is_same_v<R, info::OutcomeDeployerLimits>)
  {
    return {.venue = p.outcomeVenue};
  }
  else if constexpr (requires { R{.user = std::string{}}; })
  {
    return R{.user = p.user};
  }
  else if constexpr (std::is_empty_v<R>)
  {
    return R{};
  }
  else if constexpr (requires { R{.dex = std::string{}}; })
  {
    return R{};  // the first perp dex
  }
  else
  {
    static_assert(sizeof(R) == 0, "no parameters chosen for this request");
  }
}

// The venue may refuse these; a refusal is recorded, not a failure.
const std::set<std::string_view> kRefusedOnMainnet = {"userDexAbstraction",
                                                      "outcomeDeployerLimits"};

InfoParams infoParams()
{
  InfoParams p;
  p.user = self();
  p.now = nowMs();
  if (auto meta = query(info::Meta{}))
  {
    for (const auto& a : meta->universe)
    {
      if (a.name == p.coin && a.marginTableId)
      {
        p.marginTableId = *a.marginTableId;
      }
    }
  }
  // Read untyped: whether perpDexs decodes is the market test's question, not
  // a precondition of every test.
  if (const RawAnswer dexs = infoRaw(info::PerpDexs{}.body(), info::PerpDexs::weight); dexs.ok)
  {
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    simdjson::dom::array arr;
    if (!parser.parse(dexs.text).get(root) && !root.get(arr))
    {
      for (simdjson::dom::element d : arr)
      {
        std::string_view name;
        if (d.is_object() && !d["name"].get(name) && !name.empty())
        {
          p.builderDex = std::string{name};
          break;
        }
      }
    }
  }
  if (auto spot = query(info::SpotMeta{}))
  {
    for (const auto& t : spot->tokens)
    {
      if (t.name != "USDC")
      {
        p.tokenId = t.tokenId;
        break;
      }
    }
  }
  if (auto vaults = query(info::VaultSummaries{}); vaults && !vaults->empty())
  {
    p.vault = vaults->front().vaultAddress;
  }
  else
  {
    // An address that is not a vault on testnet answers null, which still decodes.
    p.vault = "0xdfc24b077bc1425ad1dea75bcb6f8158e10df303";
  }
  p.outcome = 1;
  if (auto om = query(info::OutcomeMeta{}))
  {
    for (const auto& o : om->outcomes)
    {
      if (o.venue && !o.venue->empty())
      {
        p.outcomeVenue = *o.venue;
        break;
      }
    }
  }
  note("params: coin " + p.coin + ", builder dex \"" + p.builderDex + "\", tokenId " + p.tokenId +
       ", marginTable " + std::to_string(p.marginTableId) + ", outcome venue \"" + p.outcomeVenue +
       "\"");
  return p;
}

template <typename Tuple>
void runInfoRequests()
{
  static const InfoParams p = infoParams();
  forEachType<Tuple>(
      [&]<typename R>()
      {
        const R request = makeRequest<R>(p);
        const RawAnswer raw = infoRaw(request.body(), R::weight);
        if (!raw.ok)
        {
          if (kRefusedOnMainnet.contains(R::type))
          {
            finding(std::string{R::type} + " refused on testnet too (as on mainnet): " +
                    show(raw.text) + "\n  request " + show(request.body()));
          }
          else
          {
            finding(std::string{R::type} + " refused: " + show(raw.text) + "\n  request " +
                    show(request.body()));
            ADD_FAILURE() << R::type << " refused: " << show(raw.text) << "\n  request "
                          << show(request.body());
          }
          return;
        }
        auto parsed = hl::parse<typename R::Response>(raw.text);
        if (!parsed)
        {
          finding(std::string{R::type} + " does not decode: " + parsed.error + "\n  " +
                  snippetAt(raw.text, parsed.error) + "\n  request " + show(request.body()));
          ADD_FAILURE() << R::type << " does not decode: " << parsed.error << "\n  "
                        << snippetAt(raw.text, parsed.error);
          return;
        }
        std::cout << "  " << R::type << ": decoded (" << raw.text.size() << " bytes) "
                  << show(raw.text, 160) << "\n";
      });
}

TEST_F(HlTestnet, InfoAccountRequestsDecode) { runInfoRequests<info::AccountRequests>(); }

TEST_F(HlTestnet, InfoMarketRequestsDecode) { runInfoRequests<info::MarketRequests>(); }

TEST_F(HlTestnet, InfoMiscRequestsDecode) { runInfoRequests<info::MiscRequests>(); }

class StdoutLogger final : public ILogger
{
 public:
  void info(std::string_view) override {}
  void warn(std::string_view msg) override { std::cout << "  [ws warn] " << show(msg) << "\n"; }
  void error(std::string_view msg) override { std::cout << "  [ws error] " << show(msg) << "\n"; }
};

// Counts every frame per channel before the client sees it, so a channel
// that delivered frames the typed subscription never got is visible.
struct ChannelTap
{
  std::mutex mu;
  std::map<std::string, int> frames;
  std::map<std::string, std::string> first;

  void record(std::string_view frame)
  {
    thread_local simdjson::dom::parser parser;
    simdjson::dom::element el;
    std::string_view channel = "<unparsed>";
    if (!parser.parse(frame.data(), frame.size()).get(el))
    {
      std::string_view c;
      if (!el["channel"].get(c))
      {
        channel = c;
      }
    }
    std::lock_guard lk(mu);
    const std::string key{channel};
    if (frames[key]++ == 0)
    {
      first[key] = std::string{frame};
    }
  }
};

class TapSocket final : public IWebSocketClient
{
 public:
  TapSocket(std::unique_ptr<IWebSocketClient> inner, std::shared_ptr<ChannelTap> tap)
      : _inner(std::move(inner)), _tap(std::move(tap))
  {
  }

  void onOpen(MoveOnlyFunction<void()> cb) override { _inner->onOpen(std::move(cb)); }
  void onMessage(MoveOnlyFunction<void(std::string_view)> cb) override
  {
    _inner->onMessage(
        [tap = _tap, cb = std::move(cb)](std::string_view frame) mutable
        {
          tap->record(frame);
          cb(frame);
        });
  }
  void onClose(MoveOnlyFunction<void(int, std::string_view)> cb) override
  {
    _inner->onClose(std::move(cb));
  }
  bool send(const std::string& data) override { return _inner->send(data); }
  void start() override { _inner->start(); }
  void stop() override { _inner->stop(); }

 private:
  std::unique_ptr<IWebSocketClient> _inner;
  std::shared_ptr<ChannelTap> _tap;
};

struct SubRecord
{
  std::string channel;
  std::string json;
  std::atomic<int> messages{0};
  std::mutex mu;
  std::vector<std::string> errors;
  std::vector<std::string> notes;
};

struct WsParams
{
  std::string user;
  std::string coin;
  std::string spotCoin;
};

template <typename S>
S makeSub(const WsParams& p)
{
  namespace sub = hl::sub;
  if constexpr (std::is_same_v<S, sub::Candle>)
  {
    return {.coin = p.coin, .interval = "1m"};
  }
  else if constexpr (std::is_same_v<S, sub::ActiveSpotAssetCtx>)
  {
    return {.coin = p.spotCoin};
  }
  else if constexpr (std::is_same_v<S, sub::ActiveAssetData>)
  {
    return {.user = p.user, .coin = p.coin};
  }
  else if constexpr (std::is_same_v<S, sub::UserFills>)
  {
    return {.user = p.user, .aggregateByTime = false};
  }
  else if constexpr (requires { S{.coin = std::string{}}; })
  {
    return S{.coin = p.coin};
  }
  else if constexpr (requires { S{.user = std::string{}}; })
  {
    return S{.user = p.user};
  }
  else
  {
    return S{};
  }
}

// Places and cancels a resting order, then opens and closes a small position,
// so the user feeds have something to say.
void tradeForTheFeeds(const Market& m)
{
  const std::string px = pxText(m.mid * 0.5, m.szDecimals);
  const std::string sz = szText(12, std::stod(px), m.szDecimals);
  auto placed =
      send(act::Order{.orders = {limitWire(m, true, px, sz, act::Tif::Gtc, false, newCloid())}});
  if (expectOk(placed, "ws: resting order") && !placed.result.value.statuses.empty())
  {
    if (auto oid = placed.result.value.statuses[0].oid())
    {
      auto c = send(act::Cancel{.cancels = {{m.asset, *oid}}});
      expectOk(c, "ws: cancel");
    }
  }
  const std::string buyPx = pxText(m.ask * 1.03, m.szDecimals);
  const std::string buySz = szText(11, m.mid, m.szDecimals);
  auto opened = send(
      act::Order{.orders = {limitWire(m, true, buyPx, buySz, act::Tif::Ioc, false, newCloid())}});
  expectOk(opened, "ws: IOC buy");
  std::this_thread::sleep_for(std::chrono::seconds(2));
  if (auto pos = position(m.coin))
  {
    const std::string sellPx = pxText(m.bid * 0.97, m.szDecimals);
    auto closed = send(act::Order{
        .orders = {limitWire(m, false, sellPx, pos->szi.text(), act::Tif::Ioc, true, newCloid())}});
    expectOk(closed, "ws: reduce-only IOC sell");
  }
}

TEST_F(HlTestnet, WebsocketSubscriptionsDecode)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m) << "no testnet market";

  WsParams params{self(), m->coin, "PURR/USDC"};
  if (auto spot = query(info::SpotMeta{}))
  {
    bool havePurr = false;
    for (const auto& pair : spot->universe)
    {
      havePurr |= pair.name == "PURR/USDC";
    }
    if (!havePurr && !spot->universe.empty())
    {
      params.spotCoin = spot->universe.front().name;
    }
  }

  auto logger = std::make_shared<StdoutLogger>();
  auto tap = std::make_shared<ChannelTap>();
  auto socket = std::make_unique<IxWebSocketClient>(
      std::string{kWsUrl}, "https://app.hyperliquid-testnet.xyz", 2000, logger.get(), 0);
  hl::WsClient client(std::make_unique<TapSocket>(std::move(socket), tap), logger);

  std::vector<std::unique_ptr<SubRecord>> records;
  forEachType<hl::sub::AllSubscriptions>(
      [&]<typename S>()
      {
        const S s = makeSub<S>(params);
        auto rec = std::make_unique<SubRecord>();
        rec->channel = std::string{S::channel};
        rec->json = s.json();
        SubRecord* r = rec.get();
        const auto id = client.subscribe(
            s,
            [r](const typename S::Data& data)
            {
              r->messages.fetch_add(1);
              if constexpr (std::is_same_v<S, hl::sub::UserEvents>)
              {
                if (!data.raw.text.empty())
                {
                  std::lock_guard lk(r->mu);
                  r->notes.push_back("event of unknown kind \"" + data.kind +
                                     "\": " + show(data.raw.text, 300));
                }
              }
            },
            [r](std::string_view error, std::string_view data)
            {
              std::lock_guard lk(r->mu);
              r->errors.push_back(std::string{error} + "\n    " + snippetAt(data, error));
            });
        EXPECT_NE(id, 0u) << "subscribe refused locally: " << rec->json;
        records.push_back(std::move(rec));
      });

  std::atomic<bool> connected{false};
  client.onConnected(
      [&]
      {
        connected = true;
      });
  client.start();
  ASSERT_TRUE(eventually(
      [&]
      {
        return connected.load();
      },
      std::chrono::seconds(15)))
      << "websocket did not connect";
  const auto started = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(std::chrono::seconds(4));
  tradeForTheFeeds(*m);
  std::this_thread::sleep_until(started + std::chrono::seconds(32));
  client.stop();

  std::map<std::string, int> frames;
  std::map<std::string, std::string> first;
  {
    std::lock_guard lk(tap->mu);
    frames = tap->frames;
    first = tap->first;
  }
  std::set<std::string> subscribedChannels;
  std::vector<std::string> silent;
  for (const auto& r : records)
  {
    subscribedChannels.insert(r->channel);
    const int n = r->messages.load();
    const int f = frames.count(r->channel) ? frames[r->channel] : 0;
    std::cout << "  " << r->channel << ": " << n << " delivered, " << f << " frames  "
              << show(r->json, 200) << "\n";
    if (f == 0)
    {
      silent.push_back(r->channel + " " + r->json);
    }
    else if (n == 0)
    {
      std::lock_guard lk(r->mu);
      if (r->errors.empty())
      {
        finding("ws " + r->channel + ": " + std::to_string(f) +
                " frames arrived but none reached the subscription (routing key?)\n  first: " +
                show(first[r->channel], 500));
        ADD_FAILURE() << "ws " << r->channel << " frames not delivered";
      }
    }
    std::lock_guard lk(r->mu);
    for (const auto& e : r->errors)
    {
      finding("ws " + r->channel + " message does not decode: " + e);
      ADD_FAILURE() << "ws " << r->channel << " decode: " << show(e);
    }
    for (const auto& nt : r->notes)
    {
      finding("ws " + r->channel + ": " + nt);
    }
  }
  for (const auto& [channel, count] : frames)
  {
    if (!subscribedChannels.contains(channel))
    {
      std::cout << "  (other channel) " << channel << ": " << count << " frames, first "
                << show(first[channel], 300) << "\n";
    }
  }
  if (frames.count("error"))
  {
    finding("ws error channel: " + show(first["error"], 800));
  }
  for (const auto& s : silent)
  {
    finding("ws channel delivered nothing in 30 s: " + show(s, 300));
  }
}

TEST_F(HlTestnet, L1UpdateLeverageCross5)
{
  auto m = market();
  ASSERT_TRUE(m);
  auto s = send(act::UpdateLeverage{.asset = m->asset, .isCross = true, .leverage = 5});
  ASSERT_TRUE(expectOk(s, "updateLeverage cross 5"));
  auto aad = query(info::ActiveAssetData{.user = self(), .coin = m->coin});
  ASSERT_TRUE(aad);
  EXPECT_EQ(aad->leverage.type, "cross");
  EXPECT_EQ(aad->leverage.value, 5);
}

TEST_F(HlTestnet, L1RestingOrderModifyCancel)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  const std::string px = pxText(m->mid * 0.5, m->szDecimals);
  const std::string sz = szText(12, std::stod(px), m->szDecimals);
  const std::string cloid = newCloid();
  auto placed =
      send(act::Order{.orders = {limitWire(*m, true, px, sz, act::Tif::Gtc, false, cloid)}});
  ASSERT_TRUE(expectOk(placed, "order Gtc buy at 50% of mid"));
  ASSERT_EQ(placed.result.value.statuses.size(), 1u);
  const auto& st = placed.result.value.statuses[0];
  ASSERT_TRUE(st.isResting()) << placed.describe();
  const uint64_t oid = *st.oid();
  EXPECT_EQ(std::string{st.cloid().value_or("<none>")}, cloid);
  expectResting(oid, m->coin, "B", px, sz, cloid);
  expectOrderStatus(oid, "open", oid);
  expectOrderStatus(cloid, "open", oid);

  const std::string px2 = pxText(m->mid * 0.48, m->szDecimals);
  const std::string sz2 = szText(12, std::stod(px2), m->szDecimals);
  const std::string cloid2 = newCloid();
  auto modified = send(act::Modify{
      .oid = oid, .order = limitWire(*m, true, px2, sz2, act::Tif::Alo, false, cloid2)});
  ASSERT_TRUE(expectOk(modified, "modify to Alo at 48% of mid"));

  std::optional<hl::OrderStatusResponse> st2;
  ASSERT_TRUE(eventually(
      [&]
      {
        st2 = orderStatus(cloid2);
        return st2 && st2->order && st2->order->status == "open";
      }))
      << "modified order (cloid " << cloid2
      << ") not open: " << (st2 ? show(st2->raw.text) : std::string{});
  const uint64_t oid2 = st2->order->order.oid;
  note("modify: old oid " + std::to_string(oid) + ", new oid " + std::to_string(oid2));
  expectResting(oid2, m->coin, "B", px2, sz2, cloid2);
  if (oid2 != oid)
  {
    expectGone(oid);
    if (auto old = orderStatus(oid); old && old->order)
    {
      note("old oid after modify: status \"" + old->order->status + "\"");
    }
  }

  auto cancelled = send(act::Cancel{.cancels = {{m->asset, oid2}}});
  ASSERT_TRUE(expectOk(cancelled, "cancel by oid"));
  ASSERT_EQ(cancelled.result.value.statuses.size(), 1u);
  EXPECT_TRUE(cancelled.result.value.statuses[0].isSuccess())
      << cancelled.result.value.statuses[0].error;
  expectGone(oid2);
  expectOrderStatus(oid2, "canceled", oid2);
}

TEST_F(HlTestnet, L1CancelByCloid)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  const std::string px = pxText(m->mid * 0.5, m->szDecimals);
  const std::string sz = szText(12, std::stod(px), m->szDecimals);
  const std::string cloid = newCloid();
  auto placed =
      send(act::Order{.orders = {limitWire(*m, true, px, sz, act::Tif::Gtc, false, cloid)}});
  ASSERT_TRUE(expectOk(placed, "order for cancelByCloid"));
  ASSERT_EQ(placed.result.value.statuses.size(), 1u);
  ASSERT_TRUE(placed.result.value.statuses[0].isResting()) << placed.describe();
  const uint64_t oid = *placed.result.value.statuses[0].oid();
  expectResting(oid, m->coin, "B", px, sz, cloid);

  auto cancelled = send(act::CancelByCloid{.cancels = {{m->asset, cloid}}});
  ASSERT_TRUE(expectOk(cancelled, "cancelByCloid"));
  ASSERT_EQ(cancelled.result.value.statuses.size(), 1u);
  EXPECT_TRUE(cancelled.result.value.statuses[0].isSuccess())
      << cancelled.result.value.statuses[0].error;
  expectGone(oid);
  expectOrderStatus(cloid, "canceled", oid);
}

TEST_F(HlTestnet, L1BatchOfTwoThenCancelBoth)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  const std::string px1 = pxText(m->mid * 0.5, m->szDecimals);
  const std::string px2 = pxText(m->mid * 0.45, m->szDecimals);
  const std::string sz1 = szText(12, std::stod(px1), m->szDecimals);
  const std::string sz2 = szText(12, std::stod(px2), m->szDecimals);
  const std::string c1 = newCloid();
  const std::string c2 = newCloid();
  auto placed =
      send(act::Order{.orders = {limitWire(*m, true, px1, sz1, act::Tif::Gtc, false, c1),
                                 limitWire(*m, true, px2, sz2, act::Tif::Gtc, false, c2)}});
  ASSERT_TRUE(expectOk(placed, "batch of two orders"));
  ASSERT_EQ(placed.result.value.statuses.size(), 2u);
  ASSERT_TRUE(placed.result.value.statuses[0].isResting()) << placed.describe();
  ASSERT_TRUE(placed.result.value.statuses[1].isResting()) << placed.describe();
  const uint64_t o1 = *placed.result.value.statuses[0].oid();
  const uint64_t o2 = *placed.result.value.statuses[1].oid();
  expectResting(o1, m->coin, "B", px1, sz1, c1);
  expectResting(o2, m->coin, "B", px2, sz2, c2);
  expectOrderStatus(c1, "open", o1);
  expectOrderStatus(c2, "open", o2);

  auto cancelled = send(act::Cancel{.cancels = {{m->asset, o1}, {m->asset, o2}}});
  ASSERT_TRUE(expectOk(cancelled, "cancel of both"));
  ASSERT_EQ(cancelled.result.value.statuses.size(), 2u);
  for (const auto& c : cancelled.result.value.statuses)
  {
    EXPECT_TRUE(c.isSuccess()) << c.error;
  }
  expectGone(o1);
  expectGone(o2);
  expectOrderStatus(o1, "canceled", o1);
  expectOrderStatus(o2, "canceled", o2);
}

TEST_F(HlTestnet, L1IocFillThenReduceOnlyClose)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  ASSERT_FALSE(position(m->coin)) << "a position is already open on " << m->coin;
  const int64_t since = nowMs() - 2000;
  const std::string px = pxText(m->ask * 1.03, m->szDecimals);
  const std::string sz = szText(11, m->mid, m->szDecimals);
  const std::string cloid = newCloid();
  auto opened =
      send(act::Order{.orders = {limitWire(*m, true, px, sz, act::Tif::Ioc, false, cloid)}});
  ASSERT_TRUE(expectOk(opened, "IOC buy crossing"));
  ASSERT_EQ(opened.result.value.statuses.size(), 1u);
  const auto& st = opened.result.value.statuses[0];
  ASSERT_TRUE(st.isFilled()) << opened.describe();
  const hl::FilledOrder filled = *st.filled;
  EXPECT_TRUE(filled.totalSz.number() > 0 && filled.totalSz.number() <= std::stod(sz) + 1e-12);
  EXPECT_EQ(filled.cloid.value_or("<none>"), cloid);
  expectFilledAsReported(filled.oid, filled, since, cloid);
  expectOrderStatus(cloid, "filled", filled.oid);

  std::optional<hl::PerpPosition> pos;
  ASSERT_TRUE(eventually(
      [&]
      {
        pos = position(m->coin);
        return pos.has_value();
      }));
  EXPECT_TRUE(sameQty(pos->szi, filled.totalSz.text()))
      << "position " << pos->szi.text() << " after a fill of " << filled.totalSz.text();

  const std::string closePx = pxText(m->bid * 0.97, m->szDecimals);
  const std::string closeCloid = newCloid();
  auto closed = send(act::Order{
      .orders = {limitWire(*m, false, closePx, pos->szi.text(), act::Tif::Ioc, true, closeCloid)}});
  ASSERT_TRUE(expectOk(closed, "reduce-only IOC sell"));
  ASSERT_EQ(closed.result.value.statuses.size(), 1u);
  ASSERT_TRUE(closed.result.value.statuses[0].isFilled()) << closed.describe();
  const hl::FilledOrder closeFill = *closed.result.value.statuses[0].filled;
  EXPECT_TRUE(sameQty(closeFill.totalSz, pos->szi.text()));
  expectFilledAsReported(closeFill.oid, closeFill, since, closeCloid);
  EXPECT_TRUE(eventually(
      [&]
      {
        return !position(m->coin).has_value();
      }))
      << "position still open after the reduce-only close";
}

TEST_F(HlTestnet, L1StopMarketTriggerThenCancel)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  const std::string trigger = pxText(m->mid * 0.5, m->szDecimals);
  const std::string limit = pxText(m->mid * 0.45, m->szDecimals);
  const std::string sz = szText(12, std::stod(limit), m->szDecimals);
  const std::string cloid = newCloid();
  act::OrderWire w{.asset = m->asset,
                   .isBuy = false,
                   .price = hl::Decimal{limit},
                   .size = hl::Decimal{sz},
                   .reduceOnly = false,
                   .type = act::TriggerOrderType{.isMarket = true,
                                                 .triggerPx = hl::Decimal{trigger},
                                                 .tpsl = act::Tpsl::Sl},
                   .cloid = cloid};
  auto placed = send(act::Order{.orders = {w}});
  ASSERT_TRUE(expectOk(placed, "stop-market sell trigger"));
  ASSERT_EQ(placed.result.value.statuses.size(), 1u);
  const auto& st = placed.result.value.statuses[0];
  ASSERT_TRUE(st.oid().has_value()) << "trigger order status without oid: " << placed.describe();
  const uint64_t oid = *st.oid();
  note(std::string{"trigger order answered as "} + (st.isResting()  ? "resting"
                                                    : st.isFilled() ? "filled"
                                                                    : st.state.value_or("?")));

  std::optional<hl::FrontendOrder> fo;
  ASSERT_TRUE(eventually(
      [&]
      {
        auto orders = query(info::FrontendOpenOrders{.user = self()});
        if (!orders)
        {
          return false;
        }
        for (const auto& o : *orders)
        {
          if (o.oid == oid)
          {
            fo = o;
          }
        }
        return fo.has_value();
      }))
      << "trigger oid " << oid << " not in frontendOpenOrders";
  EXPECT_TRUE(fo->isTrigger);
  EXPECT_TRUE(samePrice(fo->triggerPx, trigger)) << fo->triggerPx.text();
  EXPECT_TRUE(sameQty(fo->sz, sz) || sameQty(fo->origSz, sz)) << fo->sz.text();
  EXPECT_EQ(fo->side, "A");
  EXPECT_EQ(fo->cloid.value_or("<none>"), cloid);
  note("frontendOpenOrders: orderType \"" + fo->orderType + "\", triggerCondition \"" +
       fo->triggerCondition + "\"");
  if (auto s = orderStatus(oid); s && s->order)
  {
    note("orderStatus of the trigger order: \"" + s->order->status + "\"");
  }

  auto cancelled = send(act::Cancel{.cancels = {{m->asset, oid}}});
  ASSERT_TRUE(expectOk(cancelled, "cancel of the trigger order"));
  EXPECT_TRUE(cancelled.result.value.statuses.size() == 1 &&
              cancelled.result.value.statuses[0].isSuccess());
  expectGone(oid);
  expectOrderStatus(oid, "canceled", oid);
}

TEST_F(HlTestnet, L1TrailingStop)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  const std::string sz = szText(12, m->mid, m->szDecimals);
  auto placed = send(act::TrailingStop{.asset = m->asset,
                                       .isBuy = false,
                                       .sz = hl::Decimal{sz},
                                       .reduceOnly = false,
                                       .retracement = act::RetracementPct{"5%"},
                                       .activationPx = std::nullopt});
  if (!placed.ok())
  {
    finding("trailingStop not accepted\n  " + placed.describe());
    return;
  }
  const uint64_t oid = placed.result.value.oid;
  note("trailingStop oid " + std::to_string(oid));
  dumpRaw("orderStatus of the trailing stop", info::OrderStatus{.user = self(), .oid = oid});
  dumpRaw("frontendOpenOrders with the trailing stop", info::FrontendOpenOrders{.user = self()});
  auto cancelled = send(act::Cancel{.cancels = {{m->asset, oid}}});
  expectOk(cancelled, "cancel of the trailing stop");
  expectGone(oid);
}

// Opens a small long, attaches a TP and an SL with grouping positionTpsl
// (legSize "" means the position's size), checks the legs on the book, closes
// the position and checks the legs are gone.
void positionTpslRound(const Market& m, const std::string& legSize)
{
  ASSERT_FALSE(position(m.coin));
  const std::string px = pxText(m.ask * 1.03, m.szDecimals);
  const std::string sz = szText(11, m.mid, m.szDecimals);
  auto opened =
      send(act::Order{.orders = {limitWire(m, true, px, sz, act::Tif::Ioc, false, newCloid())}});
  ASSERT_TRUE(expectOk(opened, "IOC buy to open for TP/SL"));
  ASSERT_TRUE(opened.result.value.statuses.size() == 1 &&
              opened.result.value.statuses[0].isFilled())
      << opened.describe();
  std::optional<hl::PerpPosition> pos;
  ASSERT_TRUE(eventually(
      [&]
      {
        pos = position(m.coin);
        return pos.has_value();
      }));

  const std::string size = legSize.empty() ? pos->szi.text() : legSize;
  const std::string tpTrigger = pxText(m.mid * 1.5, m.szDecimals);
  const std::string tpLimit = pxText(m.mid * 1.35, m.szDecimals);
  const std::string slTrigger = pxText(m.mid * 0.5, m.szDecimals);
  const std::string slLimit = pxText(m.mid * 0.45, m.szDecimals);
  act::OrderWire tp{
      .asset = m.asset,
      .isBuy = false,
      .price = hl::Decimal{tpLimit},
      .size = hl::Decimal{size},
      .reduceOnly = true,
      .type = act::TriggerOrderType{
          .isMarket = true, .triggerPx = hl::Decimal{tpTrigger}, .tpsl = act::Tpsl::Tp}};
  act::OrderWire sl{
      .asset = m.asset,
      .isBuy = false,
      .price = hl::Decimal{slLimit},
      .size = hl::Decimal{size},
      .reduceOnly = true,
      .type = act::TriggerOrderType{
          .isMarket = true, .triggerPx = hl::Decimal{slTrigger}, .tpsl = act::Tpsl::Sl}};
  auto attached = send(act::Order{.orders = {tp, sl}, .grouping = act::Grouping::PositionTpsl});
  if (!okOrRecord(attached, "positionTpsl TP + SL with leg size \"" + size + "\""))
  {
    return;
  }
  ASSERT_EQ(attached.result.value.statuses.size(), 2u);
  for (const auto& st : attached.result.value.statuses)
  {
    EXPECT_FALSE(st.isError()) << st.error.value_or("");
    note(std::string{"positionTpsl leg answered as "} +
         (st.isResting()  ? "resting oid " + std::to_string(*st.oid())
          : st.isFilled() ? std::string{"filled"}
          : st.isError()  ? "error " + *st.error
                          : st.state.value_or("?")));
  }

  auto legsOnBook = [&]
  {
    std::vector<hl::FrontendOrder> legs;
    if (auto orders = query(info::FrontendOpenOrders{.user = self()}))
    {
      for (const auto& o : *orders)
      {
        if (o.coin == m.coin && o.isTrigger && o.reduceOnly)
        {
          legs.push_back(o);
        }
      }
    }
    return legs;
  };
  std::vector<hl::FrontendOrder> legs;
  EXPECT_TRUE(eventually(
      [&]
      {
        legs = legsOnBook();
        return legs.size() == 2;
      }))
      << "frontendOpenOrders shows " << legs.size() << " TP/SL legs, expected 2";
  for (const auto& o : legs)
  {
    EXPECT_TRUE(samePrice(o.triggerPx, o.orderType.starts_with("Take") ? tpTrigger : slTrigger))
        << o.orderType << " trigger " << o.triggerPx.text();
    note("leg oid " + std::to_string(o.oid) + " \"" + o.orderType + "\" trigger " +
         o.triggerPx.text() + " sz " + o.sz.text() + " isPositionTpsl " +
         (o.isPositionTpsl ? "true" : "false"));
    if (!o.isPositionTpsl)
    {
      finding("positionTpsl leg with size \"" + size + "\" is listed with isPositionTpsl false: " +
              o.orderType + " oid " + std::to_string(o.oid));
    }
  }

  const std::string closePx = pxText(m.bid * 0.97, m.szDecimals);
  auto closed = send(act::Order{
      .orders = {limitWire(m, false, closePx, pos->szi.text(), act::Tif::Ioc, true, newCloid())}});
  ASSERT_TRUE(expectOk(closed, "reduce-only close under TP/SL"));
  EXPECT_TRUE(eventually(
      [&]
      {
        return !position(m.coin).has_value();
      }));
  EXPECT_TRUE(eventually(
      [&]
      {
        return legsOnBook().empty();
      },
      std::chrono::seconds(15)))
      << "TP/SL legs still open after the position closed";
}

TEST_F(HlTestnet, L1PositionTpslAttachedThenGoneOnClose)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  positionTpslRound(*m, "");
  flatten();
  positionTpslRound(*m, "0");
}

TEST_F(HlTestnet, L1ScheduleCancelSetThenRemoved)
{
  auto set = send(act::ScheduleCancel{.time = static_cast<uint64_t>(nowMs() + 10000)});
  okOrRecord(set, "scheduleCancel at now+10 s");
  auto removed = send(act::ScheduleCancel{});
  okOrRecord(removed, "scheduleCancel removed (no time)");
}

TEST_F(HlTestnet, L1IsolatedMarginAddAndRemove)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  ASSERT_FALSE(position(m->coin));
  auto iso = send(act::UpdateLeverage{.asset = m->asset, .isCross = false, .leverage = 5});
  ASSERT_TRUE(expectOk(iso, "updateLeverage isolated 5"));
  struct RestoreCross
  {
    int asset;
    ~RestoreCross()
    {
      flatten();
      auto s = send(act::UpdateLeverage{.asset = asset, .isCross = true, .leverage = 5});
      expectOk(s, "updateLeverage back to cross 5");
    }
  } restore{m->asset};

  const std::string px = pxText(m->ask * 1.03, m->szDecimals);
  const std::string sz = szText(11, m->mid, m->szDecimals);
  auto opened =
      send(act::Order{.orders = {limitWire(*m, true, px, sz, act::Tif::Ioc, false, newCloid())}});
  ASSERT_TRUE(expectOk(opened, "IOC buy isolated"));
  std::optional<hl::PerpPosition> pos;
  ASSERT_TRUE(eventually(
      [&]
      {
        pos = position(m->coin);
        return pos.has_value();
      }));
  EXPECT_EQ(pos->leverage.type, "isolated");
  const double margin0 = pos->marginUsed.number();
  note("isolated position " + pos->szi.text() + ", marginUsed " + pos->marginUsed.text() +
       ", rawUsd " + (pos->leverage.rawUsd ? pos->leverage.rawUsd->text() : std::string{"-"}));

  // The venue refuses to remove margin down to the initial margin while the
  // position is at a loss, as one opened across the spread is: add 2, remove 1.
  auto add = send(act::UpdateIsolatedMargin{.asset = m->asset, .isBuy = true, .ntli = 2000000});
  ASSERT_TRUE(expectOk(add, "updateIsolatedMargin +2 USDC"));
  double margin1 = 0;
  EXPECT_TRUE(eventually(
      [&]
      {
        auto p = position(m->coin);
        margin1 = p ? p->marginUsed.number() : 0;
        return std::abs(margin1 - margin0 - 2.0) < 0.05;
      }))
      << "marginUsed " << margin0 << " -> " << margin1 << " after adding 2 USDC";

  auto remove = send(act::UpdateIsolatedMargin{.asset = m->asset, .isBuy = true, .ntli = -1000000});
  ASSERT_TRUE(expectOk(remove, "updateIsolatedMargin -1 USDC"));
  double margin2 = 0;
  EXPECT_TRUE(eventually(
      [&]
      {
        auto p = position(m->coin);
        margin2 = p ? p->marginUsed.number() : 0;
        return std::abs(margin2 - margin0 - 1.0) < 0.05;
      }))
      << "marginUsed " << margin1 << " -> " << margin2 << " after removing 1 USDC";
}

TEST_F(HlTestnet, L1TwapOrderThenCancel)
{
  FlattenAtEnd flat;
  auto m = market();
  ASSERT_TRUE(m);
  auto twap = [&](double usd)
  {
    return send(act::TwapOrder{.asset = m->asset,
                               .isBuy = true,
                               .size = hl::Decimal{szText(usd, m->mid, m->szDecimals)},
                               .reduceOnly = false,
                               .minutes = 5,
                               .randomize = false});
  };
  auto placed = twap(12);
  if (placed.ok() && placed.result.value.status.isError())
  {
    finding("twapOrder of ~12 USD refused: " + *placed.result.value.status.error +
            "; retrying with ~110 USD\n  " + placed.describe());
    placed = twap(110);
  }
  ASSERT_TRUE(expectOk(placed, "twapOrder 5 minutes"));
  ASSERT_TRUE(placed.result.value.status.isRunning())
      << placed.result.value.status.error.value_or("") << "\n  " << placed.describe();
  const uint64_t twapId = *placed.result.value.status.twapId();

  auto cancelled = send(act::TwapCancel{.asset = m->asset, .twapId = twapId});
  ASSERT_TRUE(expectOk(cancelled, "twapCancel"));
  EXPECT_TRUE(cancelled.result.value.status.isSuccess()) << cancelled.result.value.status.error;

  std::optional<hl::TwapHistoryEntry> last;
  EXPECT_TRUE(eventually(
      [&]
      {
        auto h = query(info::TwapHistory{.user = self()});
        if (!h)
        {
          return false;
        }
        for (const auto& e : *h)
        {
          if (e.twapId && *e.twapId == twapId && e.status.status != "activated")
          {
            last = e;
            return true;
          }
        }
        return false;
      }))
      << "twapHistory has no terminal entry for twapId " << twapId;
  if (last)
  {
    note("twapHistory for " + std::to_string(twapId) + ": \"" + last->status.status + "\"");
  }
}

TEST_F(HlTestnet, L1Noop)
{
  auto s = send(act::Noop{});
  expectOk(s, "noop");
}

TEST_F(HlTestnet, L1ReserveRequestWeight)
{
  auto before = query(info::UserRateLimit{.user = self()});
  auto s = send(act::ReserveRequestWeight{.weight = 1});
  ASSERT_TRUE(expectOk(s, "reserveRequestWeight 1"));
  auto after = query(info::UserRateLimit{.user = self()});
  if (before && after)
  {
    note("nRequestsCap " + std::to_string(before->nRequestsCap) + " -> " +
         std::to_string(after->nRequestsCap) + ", surplus " +
         std::to_string(before->nRequestsSurplus) + " -> " +
         std::to_string(after->nRequestsSurplus));
  }
}

double spotUsdc()
{
  auto s = query(info::SpotClearinghouseState{.user = self()});
  if (!s)
  {
    return -1;
  }
  for (const auto& b : s->balances)
  {
    if (b.coin == "USDC")
    {
      return b.total.number();
    }
  }
  return 0;
}

TEST_F(HlTestnet, UserSignedUsdClassTransferRoundTrip)
{
  if (auto mode = query(info::UserAbstraction{.user = self()}))
  {
    note("userAbstraction: \"" + *mode + "\"");
  }
  const double spot0 = spotUsdc();
  auto out = send(act::UsdClassTransfer{.amount = hl::Decimal{"1"}, .toPerp = false});
  if (!okOrRecord(out, "usdClassTransfer perp->spot 1 USDC"))
  {
    return;
  }
  double spot1 = 0;
  EXPECT_TRUE(eventually(
      [&]
      {
        spot1 = spotUsdc();
        return std::abs(spot1 - spot0 - 1) < 1e-6;
      }))
      << "spot USDC " << spot0 << " -> " << spot1;
  auto back = send(act::UsdClassTransfer{.amount = hl::Decimal{"1"}, .toPerp = true});
  ASSERT_TRUE(expectOk(back, "usdClassTransfer spot->perp 1 USDC"));
  double spot2 = 0;
  EXPECT_TRUE(eventually(
      [&]
      {
        spot2 = spotUsdc();
        return std::abs(spot2 - spot0) < 1e-6;
      }))
      << "spot USDC " << spot1 << " -> " << spot2;
}

TEST_F(HlTestnet, UserSignedApproveAgent)
{
  hl::Bytes32 key{};
  std::random_device rd;
  for (auto& b : key)
  {
    b = static_cast<uint8_t>(rd());
  }
  auto agent = hl::addressOf(key);
  hl::detail::cleanse(key.data(), key.size());
  ASSERT_TRUE(agent);
  const std::string name = "lrvx-test";
  const std::string validUntil = std::to_string(nowMs() + 24 * 3600 * 1000LL);
  auto s = send(
      act::ApproveAgent{.agentAddress = *agent, .agentName = name + " valid_until " + validUntil});
  ASSERT_TRUE(expectOk(s, "approveAgent"));
  std::vector<hl::ExtraAgent> agents;
  EXPECT_TRUE(eventually(
      [&]
      {
        auto a = query(info::ExtraAgents{.user = self()});
        if (!a)
        {
          return false;
        }
        agents = *a;
        for (const auto& x : agents)
        {
          if (lower(x.address) == *agent)
          {
            note("extraAgents: name \"" + x.name + "\", validUntil " +
                 (x.validUntil ? std::to_string(*x.validUntil) : std::string{"null"}));
            return true;
          }
        }
        return false;
      }))
      << "the new agent is not in extraAgents (" << agents.size() << " agents listed)";
}

TEST_F(HlTestnet, SubAccountCreateAndTransfer)
{
  std::string sub;
  auto created = send(act::CreateSubAccount{.name = "lrvx-test"});
  if (created.ok())
  {
    sub = created.result.value.subAccountUser;
    note("created subaccount " + sub);
  }
  else
  {
    okOrRecord(created, "createSubAccount \"lrvx-test\"");
    if (auto subs = query(info::SubAccounts{.user = self()}); subs && *subs)
    {
      for (const auto& a : **subs)
      {
        if (a.name == "lrvx-test")
        {
          sub = a.subAccountUser;
          note("subaccount \"lrvx-test\" already exists");
        }
      }
    }
  }
  if (sub.empty())
  {
    return;
  }
  auto in = send(act::SubAccountTransfer{.subAccountUser = sub, .isDeposit = true, .usd = 1000000});
  ASSERT_TRUE(expectOk(in, "subAccountTransfer 1 USDC in"));
  auto out =
      send(act::SubAccountTransfer{.subAccountUser = sub, .isDeposit = false, .usd = 1000000});
  ASSERT_TRUE(expectOk(out, "subAccountTransfer 1 USDC out"));
}

TEST_F(HlTestnet, UserSignedSendAssetPerpToSpotToSelf)
{
  auto spot = query(info::SpotMeta{});
  ASSERT_TRUE(spot);
  std::string token;
  for (const auto& t : spot->tokens)
  {
    if (t.name == "USDC")
    {
      token = "USDC:" + t.tokenId;
    }
  }
  ASSERT_FALSE(token.empty()) << "no USDC in testnet spotMeta";
  const double spot0 = spotUsdc();
  auto out = send(act::SendAsset{.destination = self(),
                                 .sourceDex = "",
                                 .destinationDex = "spot",
                                 .token = token,
                                 .amount = hl::Decimal{"1"},
                                 .fromSubAccount = ""});
  if (!okOrRecord(out, "sendAsset perp->spot 1 USDC to self"))
  {
    return;
  }
  double spot1 = 0;
  EXPECT_TRUE(eventually(
      [&]
      {
        spot1 = spotUsdc();
        return std::abs(spot1 - spot0 - 1) < 1e-6;
      }))
      << "spot USDC " << spot0 << " -> " << spot1;
  auto back = send(act::SendAsset{.destination = self(),
                                  .sourceDex = "spot",
                                  .destinationDex = "",
                                  .token = token,
                                  .amount = hl::Decimal{"1"},
                                  .fromSubAccount = ""});
  ASSERT_TRUE(expectOk(back, "sendAsset spot->perp 1 USDC to self"));
}

// Moves `usd` USDC from the perp balance to spot for the life of the object,
// and back when it ends.
struct SpotFunding
{
  std::string amount;
  bool funded{false};

  explicit SpotFunding(std::string usd) : amount(std::move(usd))
  {
    auto out = send(act::UsdClassTransfer{.amount = hl::Decimal{amount}, .toPerp = false});
    funded = okOrRecord(out, "usdClassTransfer perp->spot " + amount + " USDC");
  }

  ~SpotFunding()
  {
    if (funded)
    {
      auto back = send(act::UsdClassTransfer{.amount = hl::Decimal{amount}, .toPerp = true});
      expectOk(back, "usdClassTransfer spot->perp " + amount + " USDC");
    }
  }
};

double spotBalance(const std::string& coin)
{
  auto s = query(info::SpotClearinghouseState{.user = self()});
  if (!s)
  {
    return -1;
  }
  for (const auto& b : s->balances)
  {
    if (b.coin == coin)
    {
      return b.total.number();
    }
  }
  return 0;
}

// Sells back, with an IOC far through the bid, whatever of the pair's base
// token the account holds beyond `before`.
void sellBackBase(const Market& m, const std::string& base, double before)
{
  const double extra = spotBalance(base) - before;
  if (extra <= 0)
  {
    return;
  }
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.*f", m.szDecimals, extra);
  const std::string px = pxText(m.bid * 0.8, m.szDecimals, m.maxDecimals);
  auto s = send(act::Order{
      .orders = {limitWire(m, false, px, trimZeros(buf), act::Tif::Ioc, false, std::nullopt)}});
  expectOk(s, "sell back " + std::string{buf} + " " + base);
}

// Actions the order executor refuses on a spot pair, sent straight to the
// venue. Anything it takes is undone and reported as a finding: the executor
// would then be stricter than the venue.
TEST_F(HlTestnet, SpotActionsTheExecutorRefuses)
{
  auto m = marketOf("PURR/USDC");
  ASSERT_TRUE(m) << "no two-sided PURR/USDC book on testnet";
  note("PURR/USDC asset " + std::to_string(m->asset) + " szDecimals " +
       std::to_string(m->szDecimals) + " bid " + std::to_string(m->bid) + " ask " +
       std::to_string(m->ask));
  const double purr0 = spotBalance("PURR");
  SpotFunding funds("15");
  if (!funds.funded)
  {
    return;
  }
  FlattenAtEnd flat;

  auto refusedOrTaken = [&](const auto& s, const std::string& what)
  {
    if (!s.reachedVenue)
    {
      ADD_FAILURE() << what << " did not reach the venue\n  " << s.describe();
      return;
    }
    if (!s.result.ok())
    {
      note("VENUE REFUSES " + what + ": " + s.answer);
      return;
    }
    finding("venue accepts " + what + " on spot\n  " + s.describe());
  };
  auto orderOutcome = [&](const Sent<act::Order>& s, const std::string& what)
  {
    if (!s.ok())
    {
      refusedOrTaken(s, what);
      return;
    }
    for (const auto& st : s.result.value.statuses)
    {
      if (st.error)
      {
        note("VENUE REFUSES " + what + ": " + *st.error);
        continue;
      }
      finding("venue accepts " + what + " on spot\n  " + s.describe());
      if (auto oid = st.oid())
      {
        auto c = send(act::Cancel{.cancels = {{m->asset, *oid}}});
        expectOk(c, "cancel of the accepted " + what);
      }
    }
  };

  refusedOrTaken(send(act::UpdateLeverage{.asset = m->asset, .isCross = true, .leverage = 1}),
                 "updateLeverage cross 1");
  refusedOrTaken(send(act::UpdateLeverage{.asset = m->asset, .isCross = false, .leverage = 1}),
                 "updateLeverage isolated 1");
  refusedOrTaken(send(act::UpdateIsolatedMargin{.asset = m->asset, .isBuy = true, .ntli = 1000000}),
                 "updateIsolatedMargin +1 USDC");

  const std::string restPx = pxText(m->mid * 0.5, m->szDecimals, m->maxDecimals);
  const std::string restSz = szText(11, std::stod(restPx), m->szDecimals);
  orderOutcome(send(act::Order{.orders = {limitWire(*m, true, restPx, restSz, act::Tif::Gtc, true,
                                                    newCloid())}}),
               "a reduce-only Gtc buy");

  const std::string trigger = pxText(m->mid * 1.5, m->szDecimals, m->maxDecimals);
  const std::string limit = pxText(m->mid * 1.65, m->szDecimals, m->maxDecimals);
  const std::string trigSz = szText(11, std::stod(trigger), m->szDecimals);
  auto triggerWire = [&](bool isMarket)
  {
    return act::OrderWire{
        .asset = m->asset,
        .isBuy = true,
        .price = hl::Decimal{limit},
        .size = hl::Decimal{trigSz},
        .reduceOnly = false,
        .type = act::TriggerOrderType{isMarket, hl::Decimal{trigger}, act::Tpsl::Sl},
        .cloid = newCloid()};
  };
  orderOutcome(send(act::Order{.orders = {triggerWire(true)}}), "a stop-market buy");
  orderOutcome(send(act::Order{.orders = {triggerWire(false)}}), "a stop-limit buy");
  orderOutcome(
      send(act::Order{.orders = {triggerWire(true)}, .grouping = act::Grouping::PositionTpsl}),
      "a stop-market buy grouped positionTpsl");

  auto trailing = send(act::TrailingStop{.asset = m->asset,
                                         .isBuy = true,
                                         .sz = hl::Decimal{restSz},
                                         .reduceOnly = false,
                                         .retracement = act::RetracementPct{"5%"},
                                         .activationPx = hl::Decimal{restPx}});
  if (trailing.ok())
  {
    finding("venue accepts a trailing stop on spot\n  " + trailing.describe());
    auto c = send(act::Cancel{.cancels = {{m->asset, trailing.result.value.oid}}});
    expectOk(c, "cancel of the accepted trailing stop");
  }
  else
  {
    refusedOrTaken(trailing, "a trailing stop buy");
  }

  auto twap = send(act::TwapOrder{.asset = m->asset,
                                  .isBuy = true,
                                  .size = hl::Decimal{szText(12, m->mid, m->szDecimals)},
                                  .reduceOnly = false,
                                  .minutes = 5,
                                  .randomize = false});
  if (twap.ok() && twap.result.value.status.isRunning())
  {
    finding("venue runs a ~12 USD TWAP on spot\n  " + twap.describe());
    auto c = send(act::TwapCancel{.asset = m->asset, .twapId = *twap.result.value.status.twapId()});
    expectOk(c, "twapCancel of the spot TWAP");
  }
  else if (twap.ok())
  {
    note("VENUE REFUSES a ~12 USD TWAP buy: " + twap.result.value.status.error.value_or(""));
  }
  else
  {
    refusedOrTaken(twap, "a ~12 USD TWAP buy");
  }
  auto twapRo = send(act::TwapOrder{.asset = m->asset,
                                    .isBuy = false,
                                    .size = hl::Decimal{szText(120, m->mid, m->szDecimals)},
                                    .reduceOnly = true,
                                    .minutes = 5,
                                    .randomize = false});
  if (twapRo.ok() && twapRo.result.value.status.isRunning())
  {
    finding("venue runs a reduce-only TWAP sell on spot\n  " + twapRo.describe());
    auto c =
        send(act::TwapCancel{.asset = m->asset, .twapId = *twapRo.result.value.status.twapId()});
    expectOk(c, "twapCancel of the reduce-only spot TWAP");
  }
  else if (twapRo.ok())
  {
    note("VENUE REFUSES a ~120 USD reduce-only TWAP sell: " +
         twapRo.result.value.status.error.value_or(""));
  }
  else
  {
    refusedOrTaken(twapRo, "a ~120 USD reduce-only TWAP sell");
  }

  sellBackBase(*m, "PURR", purr0);
}

class ExecutorLogger final : public ILogger
{
 public:
  void info(std::string_view msg) override { std::cout << "  [executor] " << show(msg) << "\n"; }
  void warn(std::string_view msg) override
  {
    std::cout << "  [executor warn] " << show(msg) << "\n";
  }
  void error(std::string_view msg) override
  {
    std::cout << "  [executor error] " << show(msg) << "\n";
  }
};

class ExecEvents final : public IOrderExecutionListener
{
 public:
  ExecEvents() : IOrderExecutionListener(41) {}

  void onOrderEvent(const OrderEvent& ev) override
  {
    std::lock_guard lk(_m);
    _events.push_back(ev);
  }

  std::vector<OrderEvent> all()
  {
    std::lock_guard lk(_m);
    return _events;
  }

  std::vector<OrderEvent> of(OrderId id)
  {
    std::lock_guard lk(_m);
    std::vector<OrderEvent> out;
    for (const auto& e : _events)
    {
      if (e.order.id == id)
      {
        out.push_back(e);
      }
    }
    return out;
  }

 private:
  std::mutex _m;
  std::vector<OrderEvent> _events;
};

// The order executor on the test's own clients (the local signer and the
// testnet-only transport), trading every asset class.
struct ExecutorRig
{
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  ExecEvents events;
  std::unique_ptr<HyperliquidOrderExecutor> executor;

  ExecutorRig()
  {
    // meta, perpDexs, allPerpMetas and spotMeta.
    budget().spend(80);
    HyperliquidExecutorOptions options;
    options.assetClasses = HyperliquidAssetClasses::all();
    options.accountAddress = self();
    executor = std::make_unique<HyperliquidOrderExecutor>(
        testnet().exchange, testnet().info, &registry, &tracker, std::make_shared<ExecutorLogger>(),
        std::move(options));
    bus.subscribe(&events);
    bus.start();
    executor->setOrderBus(&bus);
  }

  ~ExecutorRig()
  {
    executor.reset();
    bus.stop();
  }

  SymbolId symbol(const std::string& name)
  {
    SymbolInfo info;
    info.exchange = "hyperliquid";
    info.symbol = name;
    info.type = isSpotCoin(name) ? InstrumentType::Spot : InstrumentType::Future;
    return registry.registerSymbol(info);
  }

  // The order's first SUBMITTED or REJECTED event, once there is one.
  std::optional<OrderEvent> settled(OrderId id)
  {
    std::optional<OrderEvent> found;
    eventually(
        [&]
        {
          bus.flush();
          for (const auto& e : events.of(id))
          {
            if (e.status == OrderEventStatus::SUBMITTED || e.status == OrderEventStatus::REJECTED)
            {
              found = e;
              return true;
            }
          }
          return false;
        },
        std::chrono::milliseconds(20000));
    return found;
  }
};

// Places a resting buy at half the mid through the executor under the engine
// symbol `symbol`, checks the venue holds it as sent under the coin m.coin,
// cancels it through the executor and checks it is gone.
void executorRestingRound(ExecutorRig& rig, const std::string& symbol, const Market& m,
                          const std::string& dex, OrderId id)
{
  const std::string px = pxText(m.mid * 0.5, m.szDecimals, m.maxDecimals);
  const std::string sz = szText(11, std::stod(px), m.szDecimals);
  Order o;
  o.id = id;
  o.symbol = rig.symbol(symbol);
  o.side = Side::BUY;
  o.type = OrderType::LIMIT;
  o.timeInForce = TimeInForce::GTC;
  o.price = *hl::Decimal{px}.price();
  o.quantity = *hl::Decimal{sz}.quantity();
  note("executor: " + symbol + " buy " + sz + " at " + px + " (venue coin " + m.coin + ", asset " +
       std::to_string(m.asset) + ")");
  rig.executor->submitOrder(o);
  auto ev = rig.settled(id);
  ASSERT_TRUE(ev) << "no answer to the executor's order on " << symbol;
  ASSERT_EQ(ev->status, OrderEventStatus::SUBMITTED) << symbol << ": " << ev->rejectReason;
  auto state = rig.tracker.get(id);
  ASSERT_TRUE(state);
  const uint64_t oid = std::stoull(state->exchangeOrderId);
  expectResting(oid, m.coin, "B", px, sz, state->clientOrderId, dex);

  rig.executor->cancelOrder(id);
  EXPECT_TRUE(eventually(
      [&]
      {
        return !rig.tracker.isActive(id);
      }))
      << "the executor's cancel of " << symbol << " oid " << oid << " did not complete";
  expectGone(oid, dex);
  expectOrderStatus(oid, "canceled", oid);
}

// The spot pair whose base and quote tokens have these names, by its coin.
std::optional<std::string> spotCoinOf(const std::string& base, const std::string& quote)
{
  auto meta = query(info::SpotMeta{});
  if (!meta)
  {
    return std::nullopt;
  }
  auto tokenName = [&](int index) -> std::string
  {
    for (const auto& t : meta->tokens)
    {
      if (t.index == index)
      {
        return t.name;
      }
    }
    return {};
  };
  for (const auto& pair : meta->universe)
  {
    if (tokenName(pair.tokens.first) == base && tokenName(pair.tokens.second) == quote)
    {
      return pair.name;
    }
  }
  return std::nullopt;
}

TEST_F(HlTestnet, ExecutorSpotRestingOrderPlacedAndCancelled)
{
  auto purr = marketOf("PURR/USDC");
  ASSERT_TRUE(purr) << "no two-sided PURR/USDC book on testnet";
  const auto hypeCoin = spotCoinOf("HYPE", "USDC");
  std::optional<Market> hype = hypeCoin ? marketOf(*hypeCoin) : std::nullopt;
  if (!hype)
  {
    finding("no two-sided HYPE/USDC book on testnet; the BASE/QUOTE spelling is not tried");
  }
  SpotFunding funds("25");
  if (!funds.funded)
  {
    return;
  }
  FlattenAtEnd flat;
  ExecutorRig rig;
  ASSERT_TRUE(rig.executor->assetsLoaded(HyperliquidAssetClass::Spot))
      << rig.executor->assetLoadError(HyperliquidAssetClass::Spot);
  note("executor asset classes: perp \"" +
       rig.executor->assetLoadError(HyperliquidAssetClass::Perp) + "\", builder \"" +
       rig.executor->assetLoadError(HyperliquidAssetClass::BuilderPerp) + "\", spot \"" +
       rig.executor->assetLoadError(HyperliquidAssetClass::Spot) + "\" (empty: loaded)");

  executorRestingRound(rig, "PURR/USDC", *purr, "", 1);
  if (hype)
  {
    executorRestingRound(rig, "HYPE/USDC", *hype, "", 2);
  }
}

// Moves `usd` USDC from the first perp dex to a builder-deployed dex for the
// life of the object, and back when it ends.
struct DexFunding
{
  std::string dex;
  std::string token;
  std::string amount;
  bool funded{false};

  DexFunding(std::string d, std::string usd) : dex(std::move(d)), amount(std::move(usd))
  {
    auto spot = query(info::SpotMeta{});
    if (!spot)
    {
      return;
    }
    for (const auto& t : spot->tokens)
    {
      if (t.name == "USDC")
      {
        token = "USDC:" + t.tokenId;
      }
    }
    if (token.empty())
    {
      finding("no USDC token in testnet spotMeta");
      return;
    }
    auto out = send(act::SendAsset{.destination = self(),
                                   .sourceDex = "",
                                   .destinationDex = dex,
                                   .token = token,
                                   .amount = hl::Decimal{amount},
                                   .fromSubAccount = ""});
    funded = okOrRecord(out, "sendAsset " + amount + " USDC to dex " + dex);
  }

  ~DexFunding()
  {
    if (!funded)
    {
      return;
    }
    auto back = send(act::SendAsset{.destination = self(),
                                    .sourceDex = dex,
                                    .destinationDex = "",
                                    .token = token,
                                    .amount = hl::Decimal{amount},
                                    .fromSubAccount = ""});
    expectOk(back, "sendAsset " + amount + " USDC back from dex " + dex);
  }
};

TEST_F(HlTestnet, ExecutorBuilderDexRestingOrderPlacedAndCancelled)
{
  std::optional<Market> m;
  for (const char* coin : {"xyz:XYZ100", "xyz:TSLA", "test:ABC"})
  {
    m = marketOf(coin);
    if (m)
    {
      break;
    }
  }
  if (!m)
  {
    finding("no builder-deployed perp with a two-sided book on testnet; executor round not run");
    return;
  }
  const std::string dex = m->coin.substr(0, m->coin.find(':'));
  note(m->coin + " bid " + std::to_string(m->bid) + " ask " + std::to_string(m->ask) + " asset " +
       std::to_string(m->asset));
  touchedDexes().insert(dex);
  DexFunding funds(dex, "15");
  if (!funds.funded)
  {
    return;
  }
  FlattenAtEnd flat;
  ExecutorRig rig;
  ASSERT_TRUE(rig.executor->assetsLoaded(HyperliquidAssetClass::BuilderPerp))
      << rig.executor->assetLoadError(HyperliquidAssetClass::BuilderPerp);
  executorRestingRound(rig, m->coin, *m, dex, 1);
}

int64_t monoNs() { return static_cast<int64_t>(nowMonoNanos().raw()); }

double msBetween(int64_t fromNs, int64_t toNs) { return static_cast<double>(toNs - fromNs) / 1e6; }

std::string msText(double ms)
{
  char buf[32];
  std::snprintf(buf, sizeof buf, "%+.1f ms", ms);
  return buf;
}

const char* statusName(OrderEventStatus s)
{
  switch (s)
  {
    case OrderEventStatus::SUBMITTED:
      return "SUBMITTED";
    case OrderEventStatus::ACCEPTED:
      return "ACCEPTED";
    case OrderEventStatus::PARTIALLY_FILLED:
      return "PARTIALLY_FILLED";
    case OrderEventStatus::FILLED:
      return "FILLED";
    case OrderEventStatus::CANCELED:
      return "CANCELED";
    case OrderEventStatus::REJECTED:
      return "REJECTED";
    case OrderEventStatus::PENDING_TRIGGER:
      return "PENDING_TRIGGER";
    case OrderEventStatus::TRIGGERED:
      return "TRIGGERED";
    case OrderEventStatus::REPLACE_REJECTED:
      return "REPLACE_REJECTED";
    case OrderEventStatus::REJECTED_RATE_LIMIT:
      return "REJECTED_RATE_LIMIT";
    case OrderEventStatus::EXPIRED:
      return "EXPIRED";
    case OrderEventStatus::REPLACED:
      return "REPLACED";
    default:
      return "OTHER";
  }
}

bool isFillStatus(OrderEventStatus s)
{
  return s == OrderEventStatus::PARTIALLY_FILLED || s == OrderEventStatus::FILLED;
}

bool isTerminalStatus(OrderEventStatus s)
{
  return s == OrderEventStatus::FILLED || s == OrderEventStatus::CANCELED ||
         s == OrderEventStatus::REJECTED || s == OrderEventStatus::EXPIRED ||
         s == OrderEventStatus::REPLACED;
}

// A fill or status event of the stream carries the venue's time of the report;
// the executor's event from the order request's answer carries none.
bool fromStream(const OrderEvent& ev) { return ev.exchangeTsNs.raw() != 0; }

template <typename F>
bool waitFor(F&& pred, std::chrono::milliseconds timeout)
{
  const auto end = std::chrono::steady_clock::now() + timeout;
  for (;;)
  {
    if (pred())
    {
      return true;
    }
    if (std::chrono::steady_clock::now() >= end)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

class PrefixLogger final : public ILogger
{
 public:
  explicit PrefixLogger(std::string prefix) : _prefix(std::move(prefix)) {}
  void info(std::string_view msg) override { print("", msg); }
  void warn(std::string_view msg) override { print(" warn", msg); }
  void error(std::string_view msg) override { print(" error", msg); }

 private:
  void print(std::string_view level, std::string_view msg)
  {
    std::lock_guard lk(_mu);
    std::cout << "  [" << _prefix << level << "] " << show(msg, 800) << "\n";
  }

  std::string _prefix;
  std::mutex _mu;
};

// The frames of the account's own channels, with the time each arrived.
struct FrameTap
{
  struct Frame
  {
    int64_t atNs{0};
    std::string channel;
    std::string text;
  };

  std::mutex mu;
  std::vector<Frame> frames;

  void record(std::string_view frame)
  {
    const int64_t at = monoNs();
    thread_local simdjson::dom::parser parser;
    simdjson::dom::element el;
    std::string_view channel;
    if (parser.parse(frame.data(), frame.size()).get(el) || el["channel"].get(channel))
    {
      return;
    }
    if (channel != "orderUpdates" && channel != "userFills" && channel != "user" &&
        channel != "error")
    {
      return;
    }
    std::lock_guard lk(mu);
    frames.push_back({at, std::string{channel}, std::string{frame}});
  }

  std::vector<Frame> since(int64_t fromNs)
  {
    std::lock_guard lk(mu);
    std::vector<Frame> out;
    for (const auto& f : frames)
    {
      if (f.atNs >= fromNs)
      {
        out.push_back(f);
      }
    }
    return out;
  }

  // The first frame of the channel at or after fromNs whose text holds needle.
  std::optional<Frame> find(std::string_view channel, std::string_view needle, int64_t fromNs)
  {
    std::lock_guard lk(mu);
    for (const auto& f : frames)
    {
      if (f.atNs >= fromNs && f.channel == channel && f.text.find(needle) != std::string::npos)
      {
        return f;
      }
    }
    return std::nullopt;
  }
};

class TimedSocket final : public IWebSocketClient
{
 public:
  TimedSocket(std::unique_ptr<IWebSocketClient> inner, std::shared_ptr<FrameTap> tap)
      : _inner(std::move(inner)), _tap(std::move(tap))
  {
  }

  void onOpen(MoveOnlyFunction<void()> cb) override { _inner->onOpen(std::move(cb)); }
  void onMessage(MoveOnlyFunction<void(std::string_view)> cb) override
  {
    _inner->onMessage(
        [tap = _tap, cb = std::move(cb)](std::string_view frame) mutable
        {
          tap->record(frame);
          cb(frame);
        });
  }
  void onClose(MoveOnlyFunction<void(int, std::string_view)> cb) override
  {
    _inner->onClose(std::move(cb));
  }
  bool send(const std::string& data) override { return _inner->send(data); }
  void start() override { _inner->start(); }
  void stop() override { _inner->stop(); }

 private:
  std::unique_ptr<IWebSocketClient> _inner;
  std::shared_ptr<FrameTap> _tap;
};

class EventLog final : public IOrderExecutionListener
{
 public:
  EventLog() : IOrderExecutionListener(42) {}

  void onOrderEvent(const OrderEvent& ev) override
  {
    std::lock_guard lk(_m);
    _events.push_back(ev);
  }

  std::vector<OrderEvent> all()
  {
    std::lock_guard lk(_m);
    return _events;
  }

  std::vector<OrderEvent> of(OrderId id)
  {
    std::lock_guard lk(_m);
    std::vector<OrderEvent> out;
    for (const auto& e : _events)
    {
      if (e.order.id == id)
      {
        out.push_back(e);
      }
    }
    return out;
  }

 private:
  std::mutex _m;
  std::vector<OrderEvent> _events;
};

size_t countOf(const std::vector<OrderEvent>& evs, OrderEventStatus s)
{
  return static_cast<size_t>(std::ranges::count_if(evs,
                                                   [s](const OrderEvent& e)
                                                   {
                                                     return e.status == s;
                                                   }));
}

size_t terminalCount(const std::vector<OrderEvent>& evs)
{
  return static_cast<size_t>(std::ranges::count_if(evs,
                                                   [](const OrderEvent& e)
                                                   {
                                                     return isTerminalStatus(e.status);
                                                   }));
}

std::optional<OrderEvent> firstOf(const std::vector<OrderEvent>& evs, OrderEventStatus s)
{
  for (const auto& e : evs)
  {
    if (e.status == s)
    {
      return e;
    }
  }
  return std::nullopt;
}

int64_t publishedAt(const OrderEvent& e) { return static_cast<int64_t>(e.publishNs.raw()); }

// The order's sequence on the bus begins with its one SUBMITTED, from
// whichever door spoke first, an order the answer fills on arrival included.
void expectOneSubmittedFirst(const std::vector<OrderEvent>& evs, const std::string& label)
{
  ASSERT_FALSE(evs.empty()) << label << ": no events";
  const size_t submitted = countOf(evs, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(submitted, 1u) << label << ": SUBMITTED events";
  EXPECT_EQ(evs.front().status, OrderEventStatus::SUBMITTED)
      << label << ": the first event is " << statusName(evs.front().status);
  if (const auto sub = firstOf(evs, OrderEventStatus::SUBMITTED))
  {
    note(label + ": SUBMITTED from the " + (fromStream(*sub) ? "stream" : "answer"));
  }
}

// A modify the venue carried out ends the old order with exactly one
// REPLACED, which names the replacement (onOrderReplaced(old, new)) and
// reaches the bus ahead of every event of the replacement. `all` is the bus
// in order.
void expectOneReplacedAhead(const std::vector<OrderEvent>& all, OrderId oldId, OrderId newId,
                            const std::string& label)
{
  size_t replaced = 0;
  std::optional<size_t> replacedAt;
  std::optional<size_t> replacementFirst;
  for (size_t i = 0; i < all.size(); ++i)
  {
    const OrderEvent& e = all[i];
    if (e.order.id == oldId && e.status == OrderEventStatus::REPLACED)
    {
      ++replaced;
      if (!replacedAt)
      {
        replacedAt = i;
        note(label + ": REPLACED from the " + (fromStream(e) ? "stream" : "answer"));
      }
      EXPECT_EQ(e.newOrder.id, newId) << label << ": the REPLACED names another replacement";
    }
    if (e.order.id == newId && !replacementFirst)
    {
      replacementFirst = i;
    }
  }
  EXPECT_EQ(replaced, 1u) << label << ": REPLACED events of the old order";
  if (replacedAt && replacementFirst)
  {
    EXPECT_LT(*replacedAt, *replacementFirst)
        << label << ": the replacement's " << statusName(all[*replacementFirst].status)
        << " reached the bus before the old order's REPLACED";
  }
}

bool covers(const HyperliquidFillWatermark& wm, const hl::UserFill& f)
{
  return wm.timeMs > f.time ||
         (wm.timeMs == f.time && std::ranges::find(wm.tidsAtTime, f.tid) != wm.tidsAtTime.end());
}

std::string wmText(const HyperliquidFillWatermark& wm)
{
  std::string s = "time " + std::to_string(wm.timeMs) + " tids [";
  for (size_t i = 0; i < wm.tidsAtTime.size(); ++i)
  {
    s += (i ? "," : "") + std::to_string(wm.tidsAtTime[i]);
  }
  return s + "]";
}

// The executor and the user stream on their own connections: a websocket to
// the testnet socket, an exchange client of its own over the testnet-only
// transport, one ledger shared by both, perps of the first dex only.
struct StreamRig
{
  std::shared_ptr<PrefixLogger> wsLogger = std::make_shared<PrefixLogger>("ws");
  std::shared_ptr<PrefixLogger> streamLogger = std::make_shared<PrefixLogger>("stream");
  std::shared_ptr<FrameTap> tap = std::make_shared<FrameTap>();
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  EventLog events;
  std::shared_ptr<HyperliquidOrderLedger> ledger = std::make_shared<HyperliquidOrderLedger>();
  std::shared_ptr<hl::ExchangeClient> exchange;
  std::shared_ptr<hl::WsClient> ws;
  std::unique_ptr<HyperliquidOrderExecutor> executor;
  std::unique_ptr<HyperliquidUserStream> stream;
  SymbolId btc{};

  std::mutex mu;
  std::vector<hl::UserFill> foreign;
  std::vector<std::string> lost;
  size_t overflowed{0};
  std::atomic<int> opened{0};
  std::atomic<int> closed{0};

  explicit StreamRig(std::optional<HyperliquidFillWatermark> resumeFrom = std::nullopt)
  {
    auto& t = testnet();
    exchange = std::make_shared<hl::ExchangeClient>(t.transport, kApiUrl, t.signer, false);
    // meta
    budget().spend(20);
    HyperliquidExecutorOptions options;
    options.ledger = ledger;
    options.assetClasses =
        HyperliquidAssetClasses{.perp = true, .builderPerp = false, .spot = false};
    executor = std::make_unique<HyperliquidOrderExecutor>(exchange, t.info, &registry, &tracker,
                                                          std::make_shared<ExecutorLogger>(),
                                                          std::move(options));
    bus.subscribe(&events);
    bus.start();
    executor->setOrderBus(&bus);

    auto socket = std::make_unique<IxWebSocketClient>(
        std::string{kWsUrl}, "https://app.hyperliquid-testnet.xyz", 2000, wsLogger.get(), 0);
    ws = std::make_shared<hl::WsClient>(std::make_unique<TimedSocket>(std::move(socket), tap),
                                        wsLogger);
    ws->onConnected(
        [this]
        {
          opened.fetch_add(1);
        });
    ws->onDisconnected(
        [this](int code, std::string_view reason)
        {
          closed.fetch_add(1);
          note("ws closed: " + std::to_string(code) + " " + std::string{reason});
        });

    HyperliquidUserStreamConfig config;
    config.user = self();
    config.resumeFrom = std::move(resumeFrom);
    HyperliquidUserStreamHandlers handlers;
    handlers.onForeignFill = [this](const hl::UserFill& f)
    {
      std::lock_guard lk(mu);
      foreign.push_back(f);
    };
    handlers.onFillsLost = [this](int64_t fromMs, int64_t toMs, std::string_view reason)
    {
      std::lock_guard lk(mu);
      lost.push_back(std::to_string(fromMs) + ".." + std::to_string(toMs) + " " +
                     std::string{reason});
      std::cout << "  [stream] onFillsLost " << lost.back() << "\n";
    };
    handlers.onOverflow = [this](size_t dropped)
    {
      std::lock_guard lk(mu);
      overflowed += dropped;
    };
    stream = std::make_unique<HyperliquidUserStream>(
        ws, t.info, ledger, &tracker, &bus, streamLogger, std::move(config), std::move(handlers));

    SymbolInfo info;
    info.exchange = "hyperliquid";
    info.symbol = "BTC";
    info.type = InstrumentType::Future;
    btc = registry.registerSymbol(info);
  }

  ~StreamRig()
  {
    stop();
    stream.reset();
    executor.reset();
    bus.stop();
  }

  // Starts the stream and its socket; true once the socket is open and the
  // stream has its watermark.
  bool start()
  {
    // userFills, or userFillsByTime from a watermark
    budget().spend(20);
    const int before = opened.load();
    if (!stream->start())
    {
      ADD_FAILURE() << "the user stream's subscriptions were refused";
      return false;
    }
    ws->start();
    if (!waitFor(
            [&]
            {
              return opened.load() > before;
            },
            std::chrono::seconds(15)))
    {
      ADD_FAILURE() << "websocket did not connect";
      return false;
    }
    if (!waitFor(
            [&]
            {
              return !stream->catchingUp();
            },
            std::chrono::seconds(20)))
    {
      ADD_FAILURE() << "stream still catching up 20 s after connecting";
      return false;
    }
    return true;
  }

  void stop()
  {
    if (stream)
    {
      stream->stop();
    }
    if (ws)
    {
      ws->stop();
    }
  }

  Order order(OrderId id, Side side, OrderType type, TimeInForce tif, const std::string& px,
              const std::string& sz, bool reduceOnly = false)
  {
    Order o;
    o.id = id;
    o.symbol = btc;
    o.side = side;
    o.type = type;
    o.timeInForce = tif;
    o.price = *hl::Decimal{px}.price();
    o.quantity = *hl::Decimal{sz}.quantity();
    o.flags.reduceOnly = reduceOnly ? 1 : 0;
    return o;
  }

  bool waitStatus(OrderId id, OrderEventStatus s,
                  std::chrono::milliseconds timeout = std::chrono::seconds(15))
  {
    return waitFor(
        [&]
        {
          return countOf(events.of(id), s) > 0;
        },
        timeout);
  }

  std::optional<uint64_t> oidOf(OrderId id)
  {
    auto st = tracker.get(id);
    if (!st || st->exchangeOrderId.empty())
    {
      return std::nullopt;
    }
    return std::stoull(st->exchangeOrderId);
  }

  std::vector<hl::UserFill> foreignOf(uint64_t oid)
  {
    std::lock_guard lk(mu);
    std::vector<hl::UserFill> out;
    for (const auto& f : foreign)
    {
      if (f.oid == oid)
      {
        out.push_back(f);
      }
    }
    return out;
  }

  std::vector<hl::UserFill> allForeign()
  {
    std::lock_guard lk(mu);
    return foreign;
  }

  std::vector<std::string> allLost()
  {
    std::lock_guard lk(mu);
    return lost;
  }

  // Waits until the watermark has passed every one of these fills.
  bool waitCovered(const std::vector<hl::UserFill>& fills,
                   std::chrono::milliseconds timeout = std::chrono::seconds(20))
  {
    return waitFor(
        [&]
        {
          const auto wm = stream->watermark();
          return std::ranges::all_of(fills,
                                     [&](const hl::UserFill& f)
                                     {
                                       return covers(wm, f);
                                     });
        },
        timeout);
  }

  // Lets the bus deliver what was published.
  void settle(std::chrono::milliseconds quiet = std::chrono::seconds(2))
  {
    std::this_thread::sleep_for(quiet);
    bus.flush();
  }

  // Every event and every frame of the account's channels since t0, in the
  // order they happened.
  void dump(int64_t t0, const std::string& label)
  {
    struct Line
    {
      int64_t at;
      std::string text;
    };
    std::vector<Line> lines;
    for (const auto& e : events.all())
    {
      const int64_t at = publishedAt(e);
      if (at < t0)
      {
        continue;
      }
      std::string t = "event order " + std::to_string(e.order.id) + " " + statusName(e.status);
      if (e.status == OrderEventStatus::SUBMITTED)
      {
        t += fromStream(e) ? " (stream)" : " (answer)";
      }
      if (isFillStatus(e.status))
      {
        t += std::string{" ("} + (fromStream(e) ? "stream" : "answer") + ") fillQty " +
             std::to_string(e.fillQty.toDouble()) + " @ " + std::to_string(e.fillPrice.toDouble()) +
             " cum " + std::to_string(e.order.filledQuantity.toDouble());
      }
      if (!e.rejectReason.empty())
      {
        t += " reason \"" + e.rejectReason + "\"";
      }
      lines.push_back({at, t});
    }
    for (const auto& f : tap->since(t0))
    {
      lines.push_back({f.atNs, "frame " + show(f.text, 700)});
    }
    std::ranges::stable_sort(lines, {}, &Line::at);
    std::cout << "  -- " << label << " timeline\n";
    for (const auto& l : lines)
    {
      std::cout << "    " << msText(msBetween(t0, l.at)) << "  " << l.text << "\n";
    }
  }
};

// The oid the executor's answer gave the tracker. The stream can publish an
// order's SUBMITTED and ACCEPTED before that answer arrives.
std::optional<uint64_t> waitOid(StreamRig& rig, OrderId id)
{
  std::optional<uint64_t> oid;
  waitFor(
      [&]
      {
        oid = rig.oidOf(id);
        return oid.has_value();
      },
      std::chrono::seconds(15));
  return oid;
}

// The fills of one order once the venue has finished it: what its orderStatus
// says it filled (origSz - sz), as userFillsByTime lists them, in time order.
std::vector<hl::UserFill> venueFills(uint64_t oid, int64_t since)
{
  std::optional<hl::OrderStatusResponse> st;
  eventually(
      [&]
      {
        st = orderStatus(oid);
        return st && st->order && st->order->status != "open";
      },
      std::chrono::seconds(15));
  if (!st || !st->order)
  {
    ADD_FAILURE() << "orderStatus of oid " << oid
                  << " never left \"open\": " << (st ? show(st->raw.text) : std::string{});
    return {};
  }
  const auto orig = st->order->order.origSz.quantity();
  const auto left = st->order->order.sz.quantity();
  const int64_t want = orig && left ? orig->raw() - left->raw() : -1;
  note("oid " + std::to_string(oid) + " orderStatus \"" + st->order->status + "\" origSz " +
       st->order->order.origSz.text() + " sz " + st->order->order.sz.text());
  std::vector<hl::UserFill> mine;
  const bool complete = eventually(
      [&]
      {
        mine.clear();
        auto fills = query(
            info::UserFillsByTime{.user = self(), .startTime = since, .aggregateByTime = false});
        if (!fills)
        {
          return false;
        }
        int64_t sum = 0;
        for (const auto& f : *fills)
        {
          if (f.oid == oid)
          {
            mine.push_back(f);
            sum += f.sz.quantity().value_or(Quantity{}).raw();
          }
        }
        return want > 0 && sum == want;
      },
      std::chrono::seconds(15));
  EXPECT_TRUE(complete) << "userFillsByTime of oid " << oid << " never added up to origSz - sz";
  std::ranges::stable_sort(mine, {}, &hl::UserFill::time);
  for (const auto& f : mine)
  {
    note("  venue fill tid " + std::to_string(f.tid) + " time " + std::to_string(f.time) + " " +
         f.sz.text() + " @ " + f.px.text() + (f.crossed ? " taker" : " maker"));
  }
  return mine;
}

// Every fill of the order reached the bus exactly once in total quantity,
// across the order request's answer and the stream's userFills, by the
// ledger's rule: stream fills that arrived before the answer publish
// themselves, the answer publishes what they left (nothing when they covered
// the order), and nothing from the stream after the answer adds more.
void expectPublishedOnce(StreamRig& rig, OrderId id, uint64_t oid,
                         const std::vector<hl::UserFill>& venue, int64_t sentNs,
                         const std::string& label)
{
  ASSERT_FALSE(venue.empty()) << label << ": no venue fills";
  EXPECT_TRUE(rig.waitCovered(venue))
      << label << ": the watermark " << wmText(rig.stream->watermark())
      << " did not pass the order's fills";
  rig.settle();

  const auto evs = rig.events.of(id);
  int64_t venueQty = 0;
  double venueNtl = 0;
  for (const auto& f : venue)
  {
    venueQty += f.sz.quantity()->raw();
    venueNtl += f.sz.number() * f.px.number();
  }
  int64_t qty = 0;
  double ntl = 0;
  size_t stream = 0;
  size_t answer = 0;
  bool streamAfterAnswer = false;
  std::optional<OrderEvent> answerEvent;
  std::optional<OrderEvent> lastFill;
  for (const auto& e : evs)
  {
    if (!isFillStatus(e.status))
    {
      continue;
    }
    EXPECT_GT(e.fillQty.raw(), 0) << label << ": fill event without quantity";
    qty += e.fillQty.raw();
    ntl += e.fillQty.toDouble() * e.fillPrice.toDouble();
    if (fromStream(e))
    {
      ++stream;
      streamAfterAnswer |= answer > 0;
    }
    else
    {
      ++answer;
      answerEvent = e;
    }
    lastFill = e;
  }
  const size_t n = venue.size();
  note(label + ": venue " + std::to_string(n) + " fill(s) totalSz " +
       std::to_string(Quantity::fromRaw(venueQty).toDouble()) + "; bus " + std::to_string(stream) +
       " from the stream + " + std::to_string(answer) + " from the answer, total " +
       std::to_string(Quantity::fromRaw(qty).toDouble()));
  EXPECT_EQ(qty, venueQty) << label << ": published quantity differs from the venue's totalSz";
  EXPECT_LE(answer, 1u) << label;
  EXPECT_FALSE(streamAfterAnswer) << label << ": a stream fill published after the answer's total";
  EXPECT_TRUE((answer == 0 && stream == n) || (answer == 1 && stream < n))
      << label << ": " << stream << " stream + " << answer << " answer events for " << n
      << " venue fills";
  if (qty > 0)
  {
    const double vwap = ntl / Quantity::fromRaw(qty).toDouble();
    const double venueVwap = venueNtl / Quantity::fromRaw(venueQty).toDouble();
    EXPECT_NEAR(vwap, venueVwap, venueVwap * 1e-6) << label << ": average price of the events";
    note(label + ": vwap of events " + std::to_string(vwap) + ", of venue fills " +
         std::to_string(venueVwap));
  }
  if (lastFill)
  {
    const bool whole = lastFill->order.quantity.raw() <= venueQty;
    EXPECT_EQ(lastFill->status,
              whole ? OrderEventStatus::FILLED : OrderEventStatus::PARTIALLY_FILLED)
        << label;
    EXPECT_EQ(lastFill->order.filledQuantity.raw(), venueQty) << label << ": cumulative";
  }
  EXPECT_LE(terminalCount(evs), 1u) << label << ": more than one terminal event";
  bool ended = false;
  for (const auto& e : evs)
  {
    EXPECT_FALSE(ended) << label << ": " << statusName(e.status)
                        << " published after the order's terminal event";
    ended |= isTerminalStatus(e.status);
  }
  if (auto st = rig.tracker.get(id))
  {
    EXPECT_EQ(st->filled.raw(), venueQty)
        << label << ": the tracker holds " << st->filled.toDouble() << " filled";
  }
  else
  {
    ADD_FAILURE() << label << ": the tracker does not know the order";
  }
  EXPECT_TRUE(rig.foreignOf(oid).empty()) << label << ": the order's fills reached onForeignFill";

  // Latency: the answer's fill event against the stream's first frame
  // carrying one of the order's fills.
  const auto frame =
      rig.tap->find("userFills", "\"tid\":" + std::to_string(venue.front().tid), sentNs);
  std::string line = "LATENCY " + label + ":";
  if (answerEvent)
  {
    line += " answer fill " + msText(msBetween(sentNs, publishedAt(*answerEvent))) + " after send;";
  }
  if (frame)
  {
    line += " userFills frame " + msText(msBetween(sentNs, frame->atNs)) + " after send;";
    if (answerEvent)
    {
      line += " frame - answer " + msText(msBetween(publishedAt(*answerEvent), frame->atNs));
    }
  }
  else
  {
    line += " no live userFills frame carried the fill";
  }
  note(line);
}

// A fill of an order this process did not send reached onForeignFill exactly
// once per trade id, and the bus not at all.
void expectForeignOnce(StreamRig& rig, uint64_t oid, const std::vector<hl::UserFill>& venue,
                       const std::string& label)
{
  ASSERT_FALSE(venue.empty()) << label << ": no venue fills";
  EXPECT_TRUE(rig.waitCovered(venue))
      << label << ": the watermark " << wmText(rig.stream->watermark())
      << " did not pass the fills";
  rig.settle();
  const auto got = rig.foreignOf(oid);
  std::map<uint64_t, int> byTid;
  int64_t qty = 0;
  for (const auto& f : got)
  {
    ++byTid[f.tid];
    qty += f.sz.quantity()->raw();
  }
  int64_t venueQty = 0;
  for (const auto& f : venue)
  {
    venueQty += f.sz.quantity()->raw();
    EXPECT_EQ(byTid[f.tid], 1) << label << ": tid " << f.tid << " reached onForeignFill "
                               << byTid[f.tid] << " times";
  }
  EXPECT_EQ(got.size(), venue.size()) << label;
  EXPECT_EQ(qty, venueQty) << label << ": foreign quantity differs from the venue's";
  note(label + ": onForeignFill got " + std::to_string(got.size()) + " fill(s) of oid " +
       std::to_string(oid) + ", venue " + std::to_string(venue.size()));
}

TEST_F(HlTestnet, StreamRestingOrderAcceptedThenCanceled)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";
  StreamRig rig;
  ASSERT_TRUE(rig.executor->assetsLoaded(HyperliquidAssetClass::Perp))
      << rig.executor->assetLoadError(HyperliquidAssetClass::Perp);
  ASSERT_TRUE(rig.start());
  note("watermark at start: " + wmText(rig.stream->watermark()));

  const std::string px = pxText(m->mid * 0.5, m->szDecimals);
  const std::string sz = szText(12, std::stod(px), m->szDecimals);
  const OrderId id = 1;
  const int64_t sentNs = monoNs();
  rig.executor->submitOrder(rig.order(id, Side::BUY, OrderType::LIMIT, TimeInForce::GTC, px, sz));
  EXPECT_TRUE(rig.waitStatus(id, OrderEventStatus::SUBMITTED)) << "no SUBMITTED";
  EXPECT_TRUE(rig.waitStatus(id, OrderEventStatus::ACCEPTED)) << "no ACCEPTED from the stream";
  const auto oid = waitOid(rig, id);
  ASSERT_TRUE(oid) << "the tracker has no oid";
  expectResting(*oid, m->coin, "B", px, sz, rig.tracker.get(id)->clientOrderId);

  const int64_t cancelNs = monoNs();
  rig.executor->cancelOrder(id);
  EXPECT_TRUE(rig.waitStatus(id, OrderEventStatus::CANCELED)) << "no CANCELED from the stream";
  rig.settle(std::chrono::seconds(3));

  const auto evs = rig.events.of(id);
  rig.dump(sentNs, "resting order");
  expectOneSubmittedFirst(evs, "resting order");
  EXPECT_EQ(countOf(evs, OrderEventStatus::ACCEPTED), 1u);
  EXPECT_EQ(countOf(evs, OrderEventStatus::CANCELED), 1u);
  EXPECT_EQ(terminalCount(evs), 1u) << "exactly one terminal event";
  if (auto c = firstOf(evs, OrderEventStatus::CANCELED))
  {
    EXPECT_EQ(c->rejectReason, "canceled");
  }
  EXPECT_FALSE(rig.tracker.isActive(id));
  expectGone(*oid);

  const auto sub = firstOf(evs, OrderEventStatus::SUBMITTED);
  const auto acc = firstOf(evs, OrderEventStatus::ACCEPTED);
  const auto can = firstOf(evs, OrderEventStatus::CANCELED);
  if (sub && acc)
  {
    note("LATENCY resting: SUBMITTED " + msText(msBetween(sentNs, publishedAt(*sub))) +
         " after send, ACCEPTED " + msText(msBetween(sentNs, publishedAt(*acc))) +
         " after send, ACCEPTED - SUBMITTED " +
         msText(msBetween(publishedAt(*sub), publishedAt(*acc))));
  }
  if (can)
  {
    note("LATENCY cancel: CANCELED " + msText(msBetween(cancelNs, publishedAt(*can))) +
         " after cancelOrder()");
  }
}

TEST_F(HlTestnet, StreamIocFillOnceThenReduceOnlyClose)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";
  ASSERT_FALSE(position(m->coin)) << "a BTC position is already open";
  StreamRig rig;
  ASSERT_TRUE(rig.executor->assetsLoaded(HyperliquidAssetClass::Perp));
  ASSERT_TRUE(rig.start());
  const HyperliquidFillWatermark w0 = rig.stream->watermark();
  note("watermark at start: " + wmText(w0));

  const int64_t since = nowMs() - 2000;
  const std::string px = pxText(m->ask * 1.03, m->szDecimals);
  const std::string sz = szText(11, m->mid, m->szDecimals);
  const OrderId buyId = 1;
  const int64_t buyNs = monoNs();
  rig.executor->submitOrder(
      rig.order(buyId, Side::BUY, OrderType::LIMIT, TimeInForce::IOC, px, sz));
  std::optional<uint64_t> oid;
  ASSERT_TRUE(waitFor(
      [&]
      {
        oid = rig.oidOf(buyId);
        return oid.has_value();
      },
      std::chrono::seconds(15)))
      << "the executor's IOC got no oid";
  const auto buyFills = venueFills(*oid, since);
  expectPublishedOnce(rig, buyId, *oid, buyFills, buyNs, "IOC buy");
  expectOneSubmittedFirst(rig.events.of(buyId), "IOC buy");
  rig.dump(buyNs, "IOC buy");
  const HyperliquidFillWatermark w1 = rig.stream->watermark();
  note("watermark after the buy: " + wmText(w1));

  std::optional<hl::PerpPosition> pos;
  ASSERT_TRUE(eventually(
      [&]
      {
        pos = position(m->coin);
        return pos.has_value();
      }))
      << "no position after the IOC buy";
  const std::string closePx = pxText(m->bid * 0.97, m->szDecimals);
  const OrderId sellId = 2;
  const int64_t sellNs = monoNs();
  rig.executor->submitOrder(rig.order(sellId, Side::SELL, OrderType::LIMIT, TimeInForce::IOC,
                                      closePx, pos->szi.text(), true));
  std::optional<uint64_t> sellOid;
  ASSERT_TRUE(waitFor(
      [&]
      {
        sellOid = rig.oidOf(sellId);
        return sellOid.has_value();
      },
      std::chrono::seconds(15)))
      << "the executor's reduce-only IOC got no oid";
  const auto sellFills = venueFills(*sellOid, since);
  expectPublishedOnce(rig, sellId, *sellOid, sellFills, sellNs, "reduce-only IOC sell");
  expectOneSubmittedFirst(rig.events.of(sellId), "reduce-only IOC sell");
  rig.dump(sellNs, "reduce-only IOC sell");
  const HyperliquidFillWatermark w2 = rig.stream->watermark();
  note("watermark after the close: " + wmText(w2));

  EXPECT_GT(w1.timeMs, w0.timeMs);
  EXPECT_GE(w2.timeMs, w1.timeMs);
  for (const auto& f : buyFills)
  {
    EXPECT_TRUE(covers(w2, f)) << "watermark not past buy fill " << f.tid;
  }
  for (const auto& f : sellFills)
  {
    EXPECT_TRUE(covers(w2, f)) << "watermark not past sell fill " << f.tid;
  }
  EXPECT_TRUE(rig.allLost().empty());
  EXPECT_TRUE(eventually(
      [&]
      {
        return !position(m->coin).has_value();
      }))
      << "position still open after the reduce-only close";
}

TEST_F(HlTestnet, StreamModifyAcceptedUnderNewId)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";
  StreamRig rig;
  ASSERT_TRUE(rig.executor->assetsLoaded(HyperliquidAssetClass::Perp));
  ASSERT_TRUE(rig.start());

  const std::string px = pxText(m->mid * 0.5, m->szDecimals);
  const std::string sz = szText(12, std::stod(px), m->szDecimals);
  const OrderId oldId = 1;
  const OrderId newId = 2;
  const int64_t sentNs = monoNs();
  rig.executor->submitOrder(
      rig.order(oldId, Side::BUY, OrderType::LIMIT, TimeInForce::GTC, px, sz));
  ASSERT_TRUE(rig.waitStatus(oldId, OrderEventStatus::SUBMITTED));
  ASSERT_TRUE(rig.waitStatus(oldId, OrderEventStatus::ACCEPTED));
  const auto oldOid = waitOid(rig, oldId);
  ASSERT_TRUE(oldOid) << "the tracker has no oid";
  const std::string cloid = rig.tracker.get(oldId)->clientOrderId;
  rig.settle(std::chrono::milliseconds(500));
  const size_t oldEventsBefore = rig.events.of(oldId).size();

  const std::string px2 = pxText(m->mid * 0.48, m->szDecimals);
  const std::string sz2 = szText(12, std::stod(px2), m->szDecimals);
  Order n = rig.order(newId, Side::BUY, OrderType::LIMIT, TimeInForce::GTC, px2, sz2);
  n.flags.postOnly = 1;
  const int64_t replaceNs = monoNs();
  rig.executor->replaceOrder(oldId, n);
  int64_t answeredNs = 0;
  if (waitFor(
          [&]
          {
            return rig.tracker.get(newId).has_value();
          },
          std::chrono::seconds(15)))
  {
    answeredNs = monoNs();
  }
  const bool accepted = rig.waitStatus(newId, OrderEventStatus::ACCEPTED);
  EXPECT_TRUE(accepted) << "the replacement got no ACCEPTED";
  dumpRaw("orderStatus by the shared cloid after the modify",
          info::OrderStatus{.user = self(), .oid = cloid});

  std::optional<uint64_t> newOid;
  EXPECT_TRUE(eventually(
      [&]
      {
        auto orders = query(info::OpenOrders{.user = self()});
        if (!orders)
        {
          return false;
        }
        for (const auto& o : *orders)
        {
          if (o.cloid.value_or("") == cloid && o.oid != *oldOid)
          {
            newOid = o.oid;
          }
        }
        return newOid.has_value();
      }))
      << "openOrders holds no replacement under cloid " << cloid;
  if (newOid)
  {
    note("modify: old oid " + std::to_string(*oldOid) + ", new oid " + std::to_string(*newOid));
    if (const auto frame =
            rig.tap->find("orderUpdates", "\"oid\":" + std::to_string(*newOid), replaceNs))
    {
      note("modify: the replacement's first orderUpdates frame " +
           msText(msBetween(replaceNs, frame->atNs)) +
           " after replaceOrder(), the tracker learnt "
           "of the modify's answer by " +
           (answeredNs ? msText(msBetween(replaceNs, answeredNs)) : std::string{"never"}));
    }
    const auto byNew = rig.ledger->findByOid(*newOid);
    EXPECT_TRUE(byNew && byNew->id == newId)
        << "the ledger resolves the new oid " << *newOid << " to order "
        << (byNew ? std::to_string(byNew->id) : std::string{"<none>"});
    const auto byCloid = rig.ledger->findByCloid(cloid);
    EXPECT_TRUE(byCloid && byCloid->id == newId)
        << "the ledger resolves the cloid to order "
        << (byCloid ? std::to_string(byCloid->id) : std::string{"<none>"});
  }

  const int64_t cancelNs = monoNs();
  rig.executor->cancelOrder(newId);
  EXPECT_TRUE(rig.waitStatus(newId, OrderEventStatus::CANCELED))
      << "the replacement got no CANCELED";
  rig.settle(std::chrono::seconds(3));
  rig.dump(sentNs, "modify");

  const auto oldEvs = rig.events.of(oldId);
  const auto newEvs = rig.events.of(newId);
  // The modify adds exactly one event to the old order: its REPLACED.
  EXPECT_EQ(oldEvs.size(), oldEventsBefore + 1) << "the old order's events after the modify";
  for (size_t i = oldEventsBefore; i < oldEvs.size(); ++i)
  {
    if (oldEvs[i].status != OrderEventStatus::REPLACED)
    {
      finding(std::string{"old order event after modify: "} + statusName(oldEvs[i].status) +
              " reason \"" + oldEvs[i].rejectReason + "\"");
    }
  }
  expectOneSubmittedFirst(oldEvs, "modified order");
  expectOneReplacedAhead(rig.events.all(), oldId, newId, "modified order");
  EXPECT_EQ(terminalCount(oldEvs), 1u);
  if (!oldEvs.empty())
  {
    EXPECT_EQ(oldEvs.back().status, OrderEventStatus::REPLACED);
  }
  // The replace is reported on the old order: the replacement's sequence
  // starts with its ACCEPTED (or a fill), and no door publishes a SUBMITTED
  // of it.
  EXPECT_EQ(countOf(newEvs, OrderEventStatus::SUBMITTED), 0u)
      << "the replacement was published SUBMITTED";
  if (!newEvs.empty())
  {
    EXPECT_TRUE(newEvs.front().status == OrderEventStatus::ACCEPTED ||
                isFillStatus(newEvs.front().status))
        << "the replacement's first event is " << statusName(newEvs.front().status);
  }
  EXPECT_EQ(countOf(newEvs, OrderEventStatus::ACCEPTED), 1u);
  EXPECT_EQ(countOf(newEvs, OrderEventStatus::CANCELED), 1u);
  EXPECT_EQ(terminalCount(newEvs), 1u);
  EXPECT_EQ(countOf(newEvs, OrderEventStatus::REPLACE_REJECTED) +
                countOf(oldEvs, OrderEventStatus::REPLACE_REJECTED),
            0u);
  EXPECT_FALSE(rig.tracker.isActive(newId)) << "the tracker still holds the replacement as live";
  if (auto st = rig.tracker.get(oldId))
  {
    note(std::string{"tracker: old order "} + statusName(st->status));
  }
  if (newOid)
  {
    expectGone(*newOid);
    expectOrderStatus(*newOid, "canceled", *newOid);
  }
  expectGone(*oldOid);
  if (auto acc = firstOf(newEvs, OrderEventStatus::ACCEPTED))
  {
    note("LATENCY modify: replacement ACCEPTED " + msText(msBetween(replaceNs, publishedAt(*acc))) +
         " after replaceOrder()");
  }
  if (auto can = firstOf(newEvs, OrderEventStatus::CANCELED))
  {
    note("LATENCY modify: replacement CANCELED " + msText(msBetween(cancelNs, publishedAt(*can))) +
         " after cancelOrder()");
  }
}

TEST_F(HlTestnet, StreamTriggerOrderPendingThenCanceled)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";
  StreamRig rig;
  ASSERT_TRUE(rig.executor->assetsLoaded(HyperliquidAssetClass::Perp));
  ASSERT_TRUE(rig.start());

  const std::string trigger = pxText(m->mid * 0.5, m->szDecimals);
  const std::string sz = szText(12, m->mid * 0.45, m->szDecimals);
  const OrderId id = 1;
  Order o = rig.order(id, Side::SELL, OrderType::STOP_MARKET, TimeInForce::GTC, trigger, sz);
  o.triggerPrice = *hl::Decimal{trigger}.price();
  const int64_t sentNs = monoNs();
  rig.executor->submitOrder(o);
  EXPECT_TRUE(rig.waitStatus(id, OrderEventStatus::SUBMITTED));
  EXPECT_TRUE(rig.waitStatus(id, OrderEventStatus::PENDING_TRIGGER));
  const auto oid = rig.oidOf(id);
  ASSERT_TRUE(oid) << "the tracker has no oid for the trigger order";
  rig.settle(std::chrono::seconds(3));

  const int64_t cancelNs = monoNs();
  rig.executor->cancelOrder(id);
  EXPECT_TRUE(rig.waitStatus(id, OrderEventStatus::CANCELED)) << "no CANCELED from the stream";
  rig.settle(std::chrono::seconds(3));
  rig.dump(sentNs, "trigger order");

  const auto evs = rig.events.of(id);
  expectOneSubmittedFirst(evs, "trigger order");
  EXPECT_EQ(countOf(evs, OrderEventStatus::PENDING_TRIGGER), 1u);
  EXPECT_EQ(countOf(evs, OrderEventStatus::ACCEPTED), 0u);
  EXPECT_EQ(countOf(evs, OrderEventStatus::TRIGGERED), 0u);
  EXPECT_EQ(terminalCount(evs), 1u);
  if (auto c = firstOf(evs, OrderEventStatus::CANCELED))
  {
    EXPECT_EQ(c->rejectReason, "canceled");
    note("LATENCY trigger cancel: CANCELED " + msText(msBetween(cancelNs, publishedAt(*c))) +
         " after cancelOrder()");
  }
  expectGone(*oid);
  expectOrderStatus(*oid, "canceled", *oid);
}

// An IOC buy through the test's own exchange client, not the executor's.
std::optional<uint64_t> foreignIocBuy(const Market& m)
{
  const std::string px = pxText(m.ask * 1.03, m.szDecimals);
  const std::string sz = szText(11, m.mid, m.szDecimals);
  auto s =
      send(act::Order{.orders = {limitWire(m, true, px, sz, act::Tif::Ioc, false, newCloid())}});
  if (!expectOk(s, "IOC buy outside the executor") || s.result.value.statuses.empty() ||
      !s.result.value.statuses[0].isFilled())
  {
    ADD_FAILURE() << "IOC buy outside the executor did not fill: " << s.describe();
    return std::nullopt;
  }
  return s.result.value.statuses[0].filled->oid;
}

TEST_F(HlTestnet, StreamReconnectClosesGapFromWatermark)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";
  ASSERT_FALSE(position(m->coin)) << "a BTC position is already open";
  StreamRig rig;
  ASSERT_TRUE(rig.start());
  const HyperliquidFillWatermark w0 = rig.stream->watermark();
  note("watermark before the disconnect: " + wmText(w0));

  rig.ws->stop();
  const int64_t since = nowMs() - 2000;
  const auto oid = foreignIocBuy(*m);
  ASSERT_TRUE(oid);
  const auto fills = venueFills(*oid, since);
  ASSERT_FALSE(fills.empty());
  // The gap opens only once the fill is in the venue's history.
  std::this_thread::sleep_for(std::chrono::seconds(1));

  const int opensBefore = rig.opened.load();
  const int64_t restartNs = monoNs();
  rig.ws->start();
  bool sawCatchingUp = false;
  int64_t catchUpEndNs = 0;
  const bool reconnected = waitFor(
      [&]
      {
        const bool c = rig.stream->catchingUp();
        sawCatchingUp |= c;
        if (rig.opened.load() > opensBefore && sawCatchingUp && !c)
        {
          catchUpEndNs = monoNs();
          return true;
        }
        return false;
      },
      std::chrono::seconds(20));
  EXPECT_TRUE(rig.opened.load() > opensBefore) << "websocket did not reconnect";
  EXPECT_TRUE(sawCatchingUp) << "catchingUp() never became true after the reconnect";
  EXPECT_TRUE(reconnected) << "catchingUp() did not return to false";
  EXPECT_TRUE(waitFor(
      [&]
      {
        return !rig.stream->catchingUp();
      },
      std::chrono::seconds(20)));
  expectForeignOnce(rig, *oid, fills, "fill while disconnected");
  rig.dump(restartNs, "reconnect");
  if (catchUpEndNs)
  {
    note("LATENCY reconnect: catchingUp() false " + msText(msBetween(restartNs, catchUpEndNs)) +
         " after ws start()");
  }

  for (const auto& f : rig.allForeign())
  {
    EXPECT_FALSE(covers(w0, f)) << "a fill at or before the watermark was passed on again: tid "
                                << f.tid << " time " << f.time;
  }
  EXPECT_TRUE(rig.events.all().empty())
      << "the bus got events for an order the executor never sent";
  EXPECT_TRUE(rig.allLost().empty());
  note("watermark after the reconnect: " + wmText(rig.stream->watermark()));
}

TEST_F(HlTestnet, StreamResumesFromPersistedWatermark)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";
  ASSERT_FALSE(position(m->coin)) << "a BTC position is already open";
  HyperliquidFillWatermark persisted;
  {
    StreamRig first;
    ASSERT_TRUE(first.start());
    persisted = first.stream->watermark();
    first.stop();
  }
  note("persisted watermark: " + wmText(persisted));

  const int64_t since = nowMs() - 2000;
  const auto oid = foreignIocBuy(*m);
  ASSERT_TRUE(oid);
  const auto fills = venueFills(*oid, since);
  ASSERT_FALSE(fills.empty());

  StreamRig rig(persisted);
  const int64_t startNs = monoNs();
  ASSERT_TRUE(rig.start());
  expectForeignOnce(rig, *oid, fills, "fill while no stream ran");
  rig.dump(startNs, "resume");

  std::set<uint64_t> missed;
  for (const auto& f : fills)
  {
    missed.insert(f.tid);
  }
  for (const auto& f : rig.allForeign())
  {
    EXPECT_FALSE(covers(persisted, f))
        << "a fill at or before the persisted watermark was passed on: tid " << f.tid << " time "
        << f.time;
    EXPECT_TRUE(missed.contains(f.tid)) << "a fill other than the missed one was passed on: tid "
                                        << f.tid << " oid " << f.oid << " time " << f.time;
  }
  EXPECT_TRUE(rig.events.all().empty());
  EXPECT_TRUE(rig.allLost().empty());
  note("watermark after the resume: " + wmText(rig.stream->watermark()));
}

TEST_F(HlTestnet, StreamForeignFillReachesHandlerNotBus)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";
  ASSERT_FALSE(position(m->coin)) << "a BTC position is already open";
  StreamRig rig;
  ASSERT_TRUE(rig.start());

  const int64_t since = nowMs() - 2000;
  const int64_t buyNs = monoNs();
  const auto oid = foreignIocBuy(*m);
  ASSERT_TRUE(oid);
  const auto fills = venueFills(*oid, since);
  expectForeignOnce(rig, *oid, fills, "foreign IOC buy");
  if (!fills.empty())
  {
    if (auto frame =
            rig.tap->find("userFills", "\"tid\":" + std::to_string(fills.front().tid), buyNs))
    {
      note("LATENCY foreign: userFills frame " + msText(msBetween(buyNs, frame->atNs)) +
           " after the order was sent");
    }
  }

  std::optional<hl::PerpPosition> pos;
  ASSERT_TRUE(eventually(
      [&]
      {
        pos = position(m->coin);
        return pos.has_value();
      }));
  const std::string closePx = pxText(m->bid * 0.97, m->szDecimals);
  auto closed = send(act::Order{
      .orders = {limitWire(*m, false, closePx, pos->szi.text(), act::Tif::Ioc, true, newCloid())}});
  ASSERT_TRUE(expectOk(closed, "reduce-only IOC sell outside the executor"));
  ASSERT_TRUE(closed.result.value.statuses.size() == 1 &&
              closed.result.value.statuses[0].isFilled())
      << closed.describe();
  const uint64_t closeOid = closed.result.value.statuses[0].filled->oid;
  const auto closeFills = venueFills(closeOid, since);
  expectForeignOnce(rig, closeOid, closeFills, "foreign reduce-only IOC sell");
  rig.dump(buyNs, "foreign fills");
  EXPECT_TRUE(rig.events.all().empty()) << "the bus got events for orders the executor never sent";
  EXPECT_EQ(rig.allForeign().size(), fills.size() + closeFills.size())
      << "onForeignFill got fills besides the two orders'";
}

// The order openOrders lists under cloid that is not oldOid, once there is one.
std::optional<uint64_t> replacementUnderCloid(const std::string& cloid, uint64_t oldOid)
{
  std::optional<uint64_t> found;
  eventually(
      [&]
      {
        auto orders = query(info::OpenOrders{.user = self()});
        if (!orders)
        {
          return false;
        }
        for (const auto& o : *orders)
        {
          if (o.cloid.value_or("") == cloid && o.oid != oldOid)
          {
            found = o.oid;
          }
        }
        return found.has_value();
      });
  return found;
}

// A modify that keeps the cloid, then the replacement addressed by that cloid.
// The modify answers with no oid, so the replacement is found in openOrders.
TEST_F(HlTestnet, ModifyKeepingCloidThenCancelReplacement)
{
  FlattenAtEnd flat;
  auto m = marketOf("BTC");
  ASSERT_TRUE(m) << "no BTC book on testnet";

  // (a) Directly through an ExchangeClient.
  {
    const std::string px = pxText(m->mid * 0.5, m->szDecimals);
    const std::string sz = szText(12, std::stod(px), m->szDecimals);
    const std::string cloid = newCloid();
    auto placed =
        send(act::Order{.orders = {limitWire(*m, true, px, sz, act::Tif::Gtc, false, cloid)}});
    ASSERT_TRUE(expectOk(placed, "order Gtc buy at 50% of mid"));
    ASSERT_EQ(placed.result.value.statuses.size(), 1u);
    ASSERT_TRUE(placed.result.value.statuses[0].isResting()) << placed.describe();
    const uint64_t oid = *placed.result.value.statuses[0].oid();
    expectResting(oid, m->coin, "B", px, sz, cloid);

    const std::string px2 = pxText(m->mid * 0.48, m->szDecimals);
    const std::string sz2 = szText(12, std::stod(px2), m->szDecimals);
    auto modified = send(act::Modify{
        .oid = oid, .order = limitWire(*m, true, px2, sz2, act::Tif::Alo, false, cloid)});
    ASSERT_TRUE(expectOk(modified, "modify keeping the cloid"));
    const auto newOid = replacementUnderCloid(cloid, oid);
    ASSERT_TRUE(newOid) << "openOrders holds no replacement under cloid " << cloid;
    note("modify keeping the cloid: old oid " + std::to_string(oid) + ", new oid " +
         std::to_string(*newOid));
    dumpRaw("orderStatus by the cloid before the cancel",
            info::OrderStatus{.user = self(), .oid = cloid});

    auto byCloid = send(act::CancelByCloid{.cancels = {{m->asset, cloid}}});
    ASSERT_TRUE(byCloid.reachedVenue) << byCloid.describe();
    std::string answer = "(no status)";
    bool cancelled = false;
    if (byCloid.result.ok() && !byCloid.result.value.statuses.empty())
    {
      const auto& st = byCloid.result.value.statuses[0];
      cancelled = st.isSuccess();
      answer = cancelled ? std::string{"success"} : "error \"" + st.error + "\"";
    }
    note("cancelByCloid of the replacement: " + answer);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto open = openOrder(*newOid);
    note(std::string{"openOrders after cancelByCloid: the replacement "} +
         (open ? "is still listed" : "is gone"));
    dumpRaw("orderStatus by the new oid after cancelByCloid",
            info::OrderStatus{.user = self(), .oid = *newOid});
    dumpRaw("orderStatus by the cloid after cancelByCloid",
            info::OrderStatus{.user = self(), .oid = cloid});
    if (open)
    {
      finding("cancelByCloid did not reach the replacement of a modify that kept the cloid");
      auto byOid = send(act::Cancel{.cancels = {{m->asset, *newOid}}});
      EXPECT_TRUE(expectOk(byOid, "cancel of the replacement by oid"));
    }
    EXPECT_TRUE(cancelled) << "cancelByCloid answered " << answer;
    expectGone(*newOid);
  }

  // (b) Through the executor, with no user stream running.
  {
    ExecutorRig rig;
    // The executor's openOrders reads, at most one per backoff step.
    budget().spend(100);
    const OrderId oldId = 101;
    const OrderId newId = 102;
    const std::string px = pxText(m->mid * 0.5, m->szDecimals);
    const std::string sz = szText(12, std::stod(px), m->szDecimals);
    Order o;
    o.id = oldId;
    o.symbol = rig.symbol("BTC");
    o.side = Side::BUY;
    o.type = OrderType::LIMIT;
    o.timeInForce = TimeInForce::GTC;
    o.price = *hl::Decimal{px}.price();
    o.quantity = *hl::Decimal{sz}.quantity();
    rig.executor->submitOrder(o);
    auto ev = rig.settled(oldId);
    ASSERT_TRUE(ev) << "no answer to the executor's order";
    ASSERT_EQ(ev->status, OrderEventStatus::SUBMITTED) << ev->rejectReason;
    const auto oldState = rig.tracker.get(oldId);
    ASSERT_TRUE(oldState);
    const uint64_t oldOid = std::stoull(oldState->exchangeOrderId);
    const std::string cloid = oldState->clientOrderId;

    const std::string px2 = pxText(m->mid * 0.48, m->szDecimals);
    const std::string sz2 = szText(12, std::stod(px2), m->szDecimals);
    Order n = o;
    n.id = newId;
    n.price = *hl::Decimal{px2}.price();
    n.quantity = *hl::Decimal{sz2}.quantity();
    n.flags.postOnly = 1;
    const auto replaceAt = std::chrono::steady_clock::now();
    rig.executor->replaceOrder(oldId, n);
    ASSERT_TRUE(eventually(
        [&]
        {
          const auto st = rig.tracker.get(newId);
          return st && !st->exchangeOrderId.empty();
        },
        std::chrono::milliseconds(20000)))
        << "the executor did not learn the replacement's oid";
    const auto learnedAfter = std::chrono::steady_clock::now() - replaceAt;
    const auto newState = rig.tracker.get(newId);
    const uint64_t learned = std::stoull(newState->exchangeOrderId);
    EXPECT_NE(learned, oldOid) << "the replacement was given the old order's oid";
    EXPECT_EQ(newState->clientOrderId, cloid);
    EXPECT_EQ(rig.tracker.getStatus(oldId), OrderEventStatus::REPLACED);
    const auto venueOid = replacementUnderCloid(cloid, oldOid);
    ASSERT_TRUE(venueOid);
    EXPECT_EQ(learned, *venueOid);
    note("executor: old oid " + std::to_string(oldOid) + ", replacement oid " +
         std::to_string(learned) + " learnt from openOrders within " +
         std::to_string(
             std::chrono::duration_cast<std::chrono::milliseconds>(learnedAfter).count()) +
         " ms of replaceOrder()");

    rig.executor->cancelOrder(newId);
    EXPECT_TRUE(eventually(
        [&]
        {
          return !rig.tracker.isActive(newId);
        }))
        << "the executor's cancel of the replacement did not complete";
    expectGone(learned);
    expectOrderStatus(learned, "canceled", learned);
    rig.bus.flush();
    for (const auto& e : rig.events.of(newId))
    {
      EXPECT_NE(e.status, OrderEventStatus::REPLACE_REJECTED) << e.rejectReason;
      EXPECT_NE(e.status, OrderEventStatus::REJECTED) << e.rejectReason;
      EXPECT_NE(e.status, OrderEventStatus::SUBMITTED) << "the replacement was published SUBMITTED";
    }
    // With no user stream the modify's answer commits the replace, and the
    // executor publishes the old order's one REPLACED.
    const auto oldEvs = rig.events.of(oldId);
    EXPECT_EQ(countOf(oldEvs, OrderEventStatus::SUBMITTED), 1u);
    EXPECT_EQ(terminalCount(oldEvs), 1u);
    ASSERT_FALSE(oldEvs.empty());
    EXPECT_EQ(oldEvs.back().status, OrderEventStatus::REPLACED);
    expectOneReplacedAhead(rig.events.all(), oldId, newId, "executor modify");
  }
}

TEST_F(HlTestnet, ZzCleanupLeavesAccountFlat)
{
  flatten();
  auto ch = query(info::ClearinghouseState{.user = self()});
  auto orders = query(info::FrontendOpenOrders{.user = self()});
  auto spotState = query(info::SpotClearinghouseState{.user = self()});
  std::cout << "\nFinal state of " << self() << "\n";
  if (ch)
  {
    std::cout << "  perp accountValue " << ch->marginSummary.accountValue.text()
              << ", withdrawable " << ch->withdrawable.text() << ", positions "
              << ch->assetPositions.size() << "\n";
    for (const auto& p : ch->assetPositions)
    {
      std::cout << "    " << p.position.coin << " " << p.position.szi.text() << "\n";
    }
  }
  if (orders)
  {
    std::cout << "  open orders " << orders->size() << "\n";
  }
  if (spotState)
  {
    for (const auto& b : spotState->balances)
    {
      std::cout << "  spot " << b.coin << " total " << b.total.text() << " hold " << b.hold.text()
                << "\n";
    }
  }
  std::cout << "\n" << findings().size() << " finding(s):\n";
  for (const auto& f : findings())
  {
    std::cout << "- " << f << "\n";
  }
}

}  // namespace

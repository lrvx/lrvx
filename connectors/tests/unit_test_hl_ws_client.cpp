/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Offline tests of hl::WsClient: the subscription protocol (subscribe,
 * resubscribe after a reconnect, unsubscribe), routing of messages by channel
 * and content key, the compressed feeds, the heartbeat, requests posted
 * through the socket and the transport built on them, and the lifecycle.
 *
 * The socket is a fake that records every frame handed to send() and lets a
 * test report open, message and close as the socket's worker thread would.
 * The subscription types are local to this file: the client is tested against
 * the Subscription concept, not against the venue's feed list.
 */

#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_ws_client.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace lrvx::hl::wstest
{

struct Trade
{
  std::string coin;
  Decimal px;
  Decimal sz;
  uint64_t tid{0};
};

// The trades channel carries a bare array. It is wrapped so that the type has
// a decoder of its own, which is where the tests count decodes.
struct TradeBatch
{
  std::vector<Trade> trades;
};

inline std::atomic<int> tradeDecodes{0};

bool hlDecode(simdjson::dom::element e, TradeBatch& out, std::string& err);

struct Candle
{
  int64_t t{0};
  std::string s;
  std::string i;
  Decimal o;
  Decimal c;
};

struct UserEvent
{
  std::optional<Json> fills;
  std::optional<Json> funding;
};

struct AssetCtx
{
  std::optional<Decimal> markPx;
  std::optional<Decimal> midPx;
};

using AssetCtxs = std::map<std::string, AssetCtx, std::less<>>;

struct PerpCtx
{
  Decimal markPx;
  Decimal funding;
};

struct PerpCtxMessage
{
  std::string coin;
  PerpCtx ctx;
};

struct SpotCtx
{
  Decimal markPx;
  Decimal circulatingSupply;
};

struct SpotCtxMessage
{
  std::string coin;
  SpotCtx ctx;
};

}  // namespace lrvx::hl::wstest

namespace lrvx::hl
{

template <>
struct Schema<wstest::Trade>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(wstest::Trade, coin), LRVX_HL_FIELD(wstest::Trade, px),
                 LRVX_HL_FIELD(wstest::Trade, sz), LRVX_HL_FIELD(wstest::Trade, tid)};
};

template <>
struct Schema<wstest::Candle>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(wstest::Candle, t), LRVX_HL_FIELD(wstest::Candle, s),
                 LRVX_HL_FIELD(wstest::Candle, i), LRVX_HL_FIELD(wstest::Candle, o),
                 LRVX_HL_FIELD(wstest::Candle, c)};
};

template <>
struct Schema<wstest::UserEvent>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(wstest::UserEvent, fills),
                                            LRVX_HL_FIELD(wstest::UserEvent, funding)};
};

template <>
struct Schema<wstest::AssetCtx>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(wstest::AssetCtx, markPx), LRVX_HL_FIELD(wstest::AssetCtx, midPx)};
};

template <>
struct Schema<wstest::PerpCtx>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(wstest::PerpCtx, markPx), LRVX_HL_FIELD(wstest::PerpCtx, funding)};
};

template <>
struct Schema<wstest::PerpCtxMessage>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(wstest::PerpCtxMessage, coin),
                                            LRVX_HL_FIELD(wstest::PerpCtxMessage, ctx)};
};

template <>
struct Schema<wstest::SpotCtx>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(wstest::SpotCtx, markPx),
                                            LRVX_HL_FIELD(wstest::SpotCtx, circulatingSupply)};
};

template <>
struct Schema<wstest::SpotCtxMessage>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(wstest::SpotCtxMessage, coin),
                                            LRVX_HL_FIELD(wstest::SpotCtxMessage, ctx)};
};

}  // namespace lrvx::hl

namespace lrvx::hl::wstest
{

inline bool hlDecode(simdjson::dom::element e, TradeBatch& out, std::string& err)
{
  tradeDecodes.fetch_add(1);
  return lrvx::hl::decode(e, out.trades, err);
}

// Keyed by coin. An empty coin is the subscription that takes the whole
// channel.
struct TradesSub
{
  std::string coin;

  using Data = TradeBatch;
  static constexpr std::string_view channel = "trades";
  static constexpr bool compressed = false;

  std::string json() const { return JsonObject{}.add("type", "trades").add("coin", coin).str(); }
  std::string key() const { return coin; }
  static std::string keyOf(const Data& data)
  {
    return data.trades.empty() ? std::string{} : data.trades.front().coin;
  }
};

// Keyed by coin and interval.
struct CandleSub
{
  std::string coin;
  std::string interval;

  using Data = Candle;
  static constexpr std::string_view channel = "candle";
  static constexpr bool compressed = false;

  std::string json() const
  {
    return JsonObject{}.add("type", "candle").add("coin", coin).add("interval", interval).str();
  }
  std::string key() const { return coin + "," + interval; }
  static std::string keyOf(const Data& data) { return data.s + "," + data.i; }
};

// Keyless, and its messages arrive on a channel that is not its type.
struct UserEventsSub
{
  std::string user;

  using Data = UserEvent;
  static constexpr std::string_view channel = "user";
  static constexpr bool compressed = false;

  std::string json() const
  {
    return JsonObject{}.add("type", "userEvents").add("user", user).str();
  }
  std::string key() const { return {}; }
  static std::string keyOf(const Data&) { return {}; }
};

// Keyless and compressed.
struct FastCtxsSub
{
  using Data = AssetCtxs;
  static constexpr std::string_view channel = "fastAssetCtxs";
  static constexpr bool compressed = true;

  std::string json() const { return R"({"type":"fastAssetCtxs"})"; }
  std::string key() const { return {}; }
  static std::string keyOf(const Data&) { return {}; }
};

// A second type on the trades channel: same channel, another Data.
struct TradesAsJsonSub
{
  std::string coin;

  using Data = Json;
  static constexpr std::string_view channel = "trades";
  static constexpr bool compressed = false;

  std::string json() const { return JsonObject{}.add("type", "trades").add("coin", coin).str(); }
  std::string key() const { return {}; }
  static std::string keyOf(const Data&) { return {}; }
};

// One subscription type of the venue whose messages arrive on two channels:
// a perp coin's on activeAssetCtx, a spot coin's on activeSpotAssetCtx, with
// different shapes. Two structs with one subscription object format, each on
// its own channel.
struct PerpCtxSub
{
  std::string coin;

  using Data = PerpCtxMessage;
  static constexpr std::string_view channel = "activeAssetCtx";
  static constexpr bool compressed = false;

  std::string json() const
  {
    return JsonObject{}.add("type", "activeAssetCtx").add("coin", coin).str();
  }
  std::string key() const { return coin; }
  static std::string keyOf(const Data& data) { return data.coin; }
};

struct SpotCtxSub
{
  std::string coin;

  using Data = SpotCtxMessage;
  static constexpr std::string_view channel = "activeSpotAssetCtx";
  static constexpr bool compressed = false;

  std::string json() const
  {
    return JsonObject{}.add("type", "activeAssetCtx").add("coin", coin).str();
  }
  std::string key() const { return coin; }
  static std::string keyOf(const Data& data) { return data.coin; }
};

// The trades channel and type with a subscription object spelled with
// blanks: the venue echoes the object as it was sent, not as it was minified.
struct SpacedTradesSub
{
  using Data = TradeBatch;
  static constexpr std::string_view channel = "trades";
  static constexpr bool compressed = false;

  std::string json() const { return R"({ "type": "trades", "coin": "BTC" })"; }
  std::string key() const { return "BTC"; }
  static std::string keyOf(const Data& data)
  {
    return data.trades.empty() ? std::string{} : data.trades.front().coin;
  }
};

// A type whose decoder refuses everything without saying why.
struct Mute
{
};

inline bool hlDecode(simdjson::dom::element, Mute&, std::string&) { return false; }

struct MuteSub
{
  using Data = Mute;
  static constexpr std::string_view channel = "mute";
  static constexpr bool compressed = false;

  std::string json() const { return R"({"type":"mute"})"; }
  std::string key() const { return {}; }
  static std::string keyOf(const Data&) { return {}; }
};

static_assert(Subscription<TradesSub>);
static_assert(Subscription<PerpCtxSub>);
static_assert(Subscription<SpotCtxSub>);
static_assert(Subscription<CandleSub>);
static_assert(Subscription<UserEventsSub>);
static_assert(Subscription<FastCtxsSub>);
static_assert(Subscription<TradesAsJsonSub>);

}  // namespace lrvx::hl::wstest

using namespace lrvx;
using namespace lrvx::hl;
using namespace lrvx::hl::wstest;
using namespace std::chrono_literals;

namespace
{

using Clock = std::chrono::steady_clock;
using Frames = std::vector<std::string>;

// A known payload of a compressed feed.
constexpr std::string_view kDocPayload =
    "q1ZyCnFWsqpWyk0syg6oULJSsjQ3NTDQM1Wq1VFyDfFAkTI2MzXQMwJLVVRWWfmFuTiiyBuamOoZKdXWAgA=";
constexpr std::string_view kDocDecoded =
    R"({ "BTC": { "markPx": "97500.5" }, "ETH": { "markPx": "3650.25" }, "xyz:NVDA": { "markPx": "145.2" }})";

// Raw DEFLATE of {"ETH":{"markPx":"3651.0","midPx":null}}.
constexpr std::string_view kUpdatePayload =
    "q1ZyDfFQsqpWyk0syg6oULJSMjYzNdQzUNJRys1MAQnklebk1NYCAA==";
// Raw DEFLATE of {"BTC":{"markPx":97500.5}}: JSON, but markPx is not a string.
constexpr std::string_view kWrongShapePayload = "q1ZyCnFWsqpWyk0syg6oULKyNDc1MNAzra0FAA==";
// Raw DEFLATE of the text "this is not json".
constexpr std::string_view kNotJsonPayload = "K8nILFYAorz8EoWs4vw8AA==";
// Raw DEFLATE of "0123456789".
constexpr std::string_view kTenDigitsPayload = "MzA0MjYxNTO3sAQA";
// Raw DEFLATE of 100000 times the letter a: 115 bytes that ask for 100 kB.
constexpr std::string_view kHundredKPayload =
    "7cExAQAAAMKgrOtfwhoeQAEAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACvBg==";
// kDocPayload's JSON with a zlib (RFC 1950) wrapper and with a gzip
// (RFC 1952) wrapper: neither is a raw DEFLATE stream.
constexpr std::string_view kZlibWrappedPayload =
    "eNqrVnIKcVayqlbKTSzKDqhQslKyNDc1MNAzVarVUXIN8UCRMjYzNdAzAktVVFZZ+YW5OKLIG5qY6hkp1dYCAPItF58=";
constexpr std::string_view kGzipWrappedPayload =
    "H4sIAAAAAAAC/"
    "6tWcgpxVrKqVspNLMoOqFCyUrI0NzUw0DNVqtVRcg3xQJEyNjM10DMCS1VUVln5hbk4osgbmpjqGSnV1gIA"
    "t+7TVVUAAAA=";
// kDocPayload's stream with its last three bytes cut off.
constexpr std::string_view kTruncatedPayload =
    "q1ZyCnFWsqpWyk0syg6oULJSsjQ3NTDQM1Wq1VFyDfFAkTI2MzXQMwJLVVRWWfmFuTiiyBuamOoZKdU=";
// Bytes ff ff ff ff: a block of the reserved type.
constexpr std::string_view kReservedBlockPayload = "/////w==";
// Raw DEFLATE (one dynamic Huffman block, 532 bytes) of a 2761 byte object
// {"COIN00":{"markPx":"1000.0","midPx":"1000.5"},...,"COIN59":{...}}.
constexpr std::string_view kSixtyCoinsPayload =
    "XdQ7al1BEIThvZxYXKZf81DqyImlLRicGKPEkUFo754e4fLpmvCnkuaDeb++vHz91tr1/H69ff/96/"
    "XP9XxJa+3Rrqfr7eeP"
    "/yGuj6fPtdDaxkPKeoeOtdJ6+EPLeoeBtdX1fg+7rzNMrJ3WPh9e1jssrIPWM/ZR9/"
    "UODete16q6j7qtMwjWg9ax9lH39Q6K"
    "9aT16vuo+"
    "3oHw3rVtZnto27rDP5vLWRpgywzwFLI0htZZoClkKU7WWaApZClT7LMAEshyxCyzABLIcsIsswASyHLWGSZAZZC"
    "ll3JMgMshSx7J8sMsBSyHI0sM8BSyXI4WWaApZLlGGSZAZZKllPIMgMslSxnkGUGWCpZzkmWGWCpZLmULDPAUslydbLMAE"
    "sl"
    "y7XIMgMstVpqs2p5Aix10XpUyxNgadVSRarlCbA0obVXyxNgaUrrWS1PgKVVy/"
    "2PVcsTYGlO66iWJ8DSgtarWp4AS6uWalYt"
    "T4ClDVr3ankCLI0svZFlBlgaWbqTZQZYOln6JMsMsHSyDCHLDLB0sowgywywdLKMRZYZYOlk2ZUsM8DSybJ3sswASyfL0c"
    "gy"
    "AyydLIeRZQZYOlmOQZYZYOlkOYUsM8AyyHIGWWaAZZDlnGSZAZZBlkvJMgMsgyxXJ8sMsAyyXIssM8AyqqU1q5YnwDI6rU"
    "e1"
    "PAGWUS1NWrU8AZYxae3V8gRYxqL1rJYnbMuPvw==";

constexpr std::string_view kUser = "0x00000000000000000000000000000000000000aa";

constexpr std::string_view kSubscribeTradesBtc =
    R"({"method":"subscribe","subscription":{"type":"trades","coin":"BTC"}})";
constexpr std::string_view kSubscribeTradesEth =
    R"({"method":"subscribe","subscription":{"type":"trades","coin":"ETH"}})";
constexpr std::string_view kSubscribeCandleEth1m =
    R"({"method":"subscribe","subscription":{"type":"candle","coin":"ETH","interval":"1m"}})";
constexpr std::string_view kSubscribeUserEvents =
    R"({"method":"subscribe","subscription":{"type":"userEvents","user":"0x00000000000000000000000000000000000000aa"}})";
constexpr std::string_view kUnsubscribeTradesBtc =
    R"({"method":"unsubscribe","subscription":{"type":"trades","coin":"BTC"}})";
constexpr std::string_view kPing = R"({"method":"ping"})";

Frames frames(std::initializer_list<std::string_view> list)
{
  Frames out;
  for (std::string_view f : list)
  {
    out.emplace_back(f);
  }
  return out;
}

std::string subscribeFrame(std::string_view subscription)
{
  std::string s = R"({"method":"subscribe","subscription":)";
  s += subscription;
  s += "}";
  return s;
}

std::string unsubscribeFrame(std::string_view subscription)
{
  std::string s = R"({"method":"unsubscribe","subscription":)";
  s += subscription;
  s += "}";
  return s;
}

std::string tradesData(std::string_view coin, uint64_t tid)
{
  std::string s = R"([{"coin":")";
  s += coin;
  s += R"(","side":"B","px":"97500.5","sz":"0.01","time":1741886630493,"hash":"0xabc","tid":)";
  s += std::to_string(tid);
  s += "}]";
  return s;
}

std::string tradesFrame(std::string_view coin, uint64_t tid)
{
  return R"({"channel":"trades","data":)" + tradesData(coin, tid) + "}";
}

std::string candleFrame(std::string_view coin, std::string_view interval, int64_t t)
{
  std::string s = R"({"channel":"candle","data":{"t":)";
  s += std::to_string(t);
  s += R"(,"T":)";
  s += std::to_string(t + 59999);
  s += R"(,"s":")";
  s += coin;
  s += R"(","i":")";
  s += interval;
  s += R"(","o":"97000.0","c":"97500.5","h":"97600.0","l":"96900.0","v":"12.5","n":42}})";
  return s;
}

std::string compressedFrame(std::string_view channel, std::string_view base64)
{
  std::string s = R"({"channel":")";
  s += channel;
  s += R"(","data":")";
  s += base64;
  s += R"("})";
  return s;
}

std::string infoAnswer(uint64_t id, std::string_view type, std::string_view data)
{
  std::string s = R"({"channel":"post","data":{"id":)";
  s += std::to_string(id);
  s += R"(,"response":{"type":"info","payload":{"type":")";
  s += type;
  s += R"(","data":)";
  s += data;
  s += "}}}}";
  return s;
}

std::string actionAnswer(uint64_t id, std::string_view payload)
{
  std::string s = R"({"channel":"post","data":{"id":)";
  s += std::to_string(id);
  s += R"(,"response":{"type":"action","payload":)";
  s += payload;
  s += "}}}";
  return s;
}

std::string errorAnswer(uint64_t id, std::string_view message)
{
  std::string s = R"({"channel":"post","data":{"id":)";
  s += std::to_string(id);
  s += R"(,"response":{"type":"error","payload":")";
  s += message;
  s += R"("}}})";
  return s;
}

constexpr std::string_view kRefusalPrefix = "Error parsing JSON into valid websocket request: ";

// How the venue answers a request it cannot read, a post included: on the
// error channel, with the request text echoed, never on the post channel.
std::string venueRefusal(std::string_view request)
{
  std::string s = R"({"channel":"error","data":")";
  appendEscaped(s, kRefusalPrefix);
  appendEscaped(s, request);
  s += R"("})";
  return s;
}

// Canonical form of a JSON text, so two texts are compared as values.
std::string minified(std::string_view json)
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  if (parser.parse(json.data(), json.size()).get(root) != simdjson::SUCCESS)
  {
    return "<not JSON: " + std::string{json} + ">";
  }
  std::string out = simdjson::minify(root);
  return out;
}

struct PostFrame
{
  bool ok{false};
  uint64_t id{0};
  std::string type;
  std::string payload;
};

// Reads {"method":"post","id":N,"request":{"type":T,"payload":P}}.
PostFrame parsePost(const std::string& frame)
{
  PostFrame out;
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  if (parser.parse(frame).get(root) != simdjson::SUCCESS)
  {
    return out;
  }
  std::string_view method;
  std::string_view type;
  simdjson::dom::element payload;
  if (root.at_key("method").get(method) != simdjson::SUCCESS || method != "post" ||
      root.at_key("id").get(out.id) != simdjson::SUCCESS ||
      root.at_pointer("/request/type").get(type) != simdjson::SUCCESS ||
      root.at_pointer("/request/payload").get(payload) != simdjson::SUCCESS)
  {
    return out;
  }
  out.type.assign(type);
  out.payload = simdjson::minify(payload);
  out.ok = true;
  return out;
}

std::string postFrame(uint64_t id, std::string_view type, std::string_view payload)
{
  std::string s = R"({"method":"post","id":)";
  s += std::to_string(id);
  s += R"(,"request":{"type":")";
  s += type;
  s += R"(","payload":)";
  s += payload;
  s += "}}";
  return s;
}

bool saysTimedOut(std::string_view error)
{
  std::string lower{error};
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c)
                 {
                   return static_cast<char>(std::tolower(c));
                 });
  return lower.find("timed out") != std::string::npos || lower.find("timeout") != std::string::npos;
}

// A deadlock must fail the run with a message instead of hanging it.
class Watchdog
{
 public:
  explicit Watchdog(std::chrono::seconds limit)
      : _thread(
            [this, limit]
            {
              std::unique_lock<std::mutex> lock(_mutex);
              if (!_cv.wait_for(lock, limit,
                                [this]
                                {
                                  return _done;
                                }))
              {
                std::fprintf(stderr, "watchdog: the test did not finish in %lld s (deadlock?)\n",
                             static_cast<long long>(limit.count()));
                std::fflush(stderr);
                std::abort();
              }
            })
  {
  }

  ~Watchdog()
  {
    {
      std::lock_guard<std::mutex> lock(_mutex);
      _done = true;
    }
    _cv.notify_all();
    _thread.join();
  }

 private:
  std::mutex _mutex;
  std::condition_variable _cv;
  bool _done{false};
  std::thread _thread;
};

class Gate
{
 public:
  void open()
  {
    {
      std::lock_guard<std::mutex> lock(_mutex);
      _open = true;
    }
    _cv.notify_all();
  }

  void wait()
  {
    std::unique_lock<std::mutex> lock(_mutex);
    _cv.wait(lock,
             [this]
             {
               return _open;
             });
  }

 private:
  std::mutex _mutex;
  std::condition_variable _cv;
  bool _open{false};
};

// What the fake socket saw and what a test tells it to do. Shared, because
// the socket itself is owned by the client and dies with it.
class SocketState
{
 public:
  // Frames send() accepted, in order.
  Frames sent() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _sent;
  }

  // Frames handed to send() while it was failing.
  Frames refused() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _refused;
  }

  // Every call of send(), accepted or not.
  size_t attempts() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _sent.size() + _refused.size();
  }

  void clear()
  {
    std::lock_guard<std::mutex> lock(_mutex);
    _sent.clear();
    _refused.clear();
  }

  void failSend(bool fail) { _failSend.store(fail); }

  // A real socket reports the close on its worker thread while stop() waits
  // for that thread.
  void closeOnStop(bool enabled) { _closeOnStop.store(enabled); }

  int startCalls() const { return _startCalls.load(); }
  int stopCalls() const { return _stopCalls.load(); }

  // Each returns false when the socket is not running or the client gave it
  // no callback: nothing was delivered.
  bool fireOpen()
  {
    return deliver(
        [this]
        {
          if (!_onOpen)
          {
            return false;
          }
          _onOpen();
          return true;
        });
  }

  bool fireMessage(std::string_view frame)
  {
    return deliver(
        [this, frame]
        {
          if (!_onMessage)
          {
            return false;
          }
          _onMessage(frame);
          return true;
        });
  }

  bool fireClose(int code, std::string_view reason)
  {
    return deliver(
        [this, code, reason]
        {
          if (!_onClose)
          {
            return false;
          }
          _onClose(code, reason);
          return true;
        });
  }

 private:
  friend class FakeSocket;

  template <typename F>
  bool deliver(F&& call)
  {
    if (!_running.load())
    {
      return false;
    }
    // One callback at a time, like a socket's single worker thread.
    std::lock_guard<std::mutex> lock(_delivery);
    if (!_running.load())
    {
      return false;
    }
    _deliverer.store(std::this_thread::get_id());
    const bool delivered = call();
    _deliverer.store(std::thread::id{});
    return delivered;
  }

  bool send(const std::string& data)
  {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_failSend.load())
    {
      _refused.push_back(data);
      return false;
    }
    _sent.push_back(data);
    return true;
  }

  void start()
  {
    _startCalls.fetch_add(1);
    _running.store(true);
  }

  // Like the real socket: from another thread it returns once no callback is
  // running, from inside a callback it only requests the stop.
  void stop()
  {
    _stopCalls.fetch_add(1);
    const bool wasRunning = _running.exchange(false);
    if (_deliverer.load() == std::this_thread::get_id())
    {
      return;
    }
    std::lock_guard<std::mutex> lock(_delivery);
    if (wasRunning && _closeOnStop.load() && _onClose)
    {
      std::thread worker(
          [this]
          {
            _onClose(1000, "stopped");
          });
      worker.join();
    }
  }

  void detach()
  {
    _running.store(false);
    if (_deliverer.load() == std::this_thread::get_id())
    {
      return;
    }
    std::lock_guard<std::mutex> lock(_delivery);
    _onOpen = nullptr;
    _onMessage = nullptr;
    _onClose = nullptr;
  }

  mutable std::mutex _mutex;
  Frames _sent;
  Frames _refused;
  std::atomic<bool> _failSend{false};
  std::atomic<bool> _closeOnStop{false};
  std::atomic<bool> _running{false};
  std::atomic<int> _startCalls{0};
  std::atomic<int> _stopCalls{0};

  std::mutex _delivery;
  std::atomic<std::thread::id> _deliverer{};
  MoveOnlyFunction<void()> _onOpen;
  MoveOnlyFunction<void(std::string_view)> _onMessage;
  MoveOnlyFunction<void(int, std::string_view)> _onClose;
};

class FakeSocket : public IWebSocketClient
{
 public:
  explicit FakeSocket(std::shared_ptr<SocketState> state) : _state(std::move(state)) {}
  ~FakeSocket() override { _state->detach(); }

  void onOpen(MoveOnlyFunction<void()> cb) override { _state->_onOpen = std::move(cb); }
  void onMessage(MoveOnlyFunction<void(std::string_view)> cb) override
  {
    _state->_onMessage = std::move(cb);
  }
  void onClose(MoveOnlyFunction<void(int, std::string_view)> cb) override
  {
    _state->_onClose = std::move(cb);
  }

  bool send(const std::string& data) override { return _state->send(data); }
  void start() override { _state->start(); }
  void stop() override { _state->stop(); }

 private:
  std::shared_ptr<SocketState> _state;
};

struct QuietLogger : ILogger
{
  void info(std::string_view) override {}
  void warn(std::string_view) override {}
  void error(std::string_view) override {}
};

// What one subscription's handlers received.
template <typename D>
struct Inbox
{
  std::vector<D> data;
  // (error, data as JSON text)
  std::vector<std::pair<std::string, std::string>> errors;

  std::function<void(const D&)> onData()
  {
    return [this](const D& d)
    {
      data.push_back(d);
    };
  }

  WsClient::ErrorHandler onError()
  {
    return [this](std::string_view error, std::string_view text)
    {
      errors.emplace_back(std::string{error}, std::string{text});
    };
  }
};

// What a post's callback received. A stop requested from inside a handler may
// complete on another thread, hence the lock.
class PostProbe
{
 public:
  WsClient::Callback<std::string> callback()
  {
    return [this](Result<std::string> r)
    {
      {
        std::lock_guard<std::mutex> lock(_mutex);
        ++_calls;
        _last = std::move(r);
      }
      _cv.notify_all();
    };
  }

  int calls() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _calls;
  }

  Result<std::string> last() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _last;
  }

  bool waitForCalls(int n, std::chrono::milliseconds timeout)
  {
    std::unique_lock<std::mutex> lock(_mutex);
    return _cv.wait_for(lock, timeout,
                        [this, n]
                        {
                          return _calls >= n;
                        });
  }

 private:
  mutable std::mutex _mutex;
  std::condition_variable _cv;
  int _calls{0};
  Result<std::string> _last;
};

struct TransportProbe
{
  std::vector<std::string> bodies;
  std::vector<std::string> errors;

  MoveOnlyFunction<void(std::string_view)> onSuccess()
  {
    return [this](std::string_view body)
    {
      bodies.emplace_back(body);
    };
  }

  MoveOnlyFunction<void(std::string_view)> onError()
  {
    return [this](std::string_view error)
    {
      errors.emplace_back(error);
    };
  }
};

template <typename D>
std::function<void(const D&)> ignore()
{
  return [](const D&)
  {
  };
}

class HlWsClient : public ::testing::Test
{
 protected:
  void SetUp() override { tradeDecodes.store(0); }

  WsClient& make(WsClientConfig config = {})
  {
    _client = std::make_unique<WsClient>(std::make_unique<FakeSocket>(_socket), _logger,
                                         std::move(config));
    return *_client;
  }

  // start() and the socket reporting the connection open.
  void connect()
  {
    _client->start();
    EXPECT_TRUE(_socket->fireOpen())
        << "start() must start the socket and give it an open callback";
  }

  void reconnect(int code = 1006, std::string_view reason = "abnormal closure")
  {
    EXPECT_TRUE(_socket->fireClose(code, reason));
    EXPECT_TRUE(_socket->fireOpen());
  }

  void destroyClient() { _client.reset(); }

  // An object that outlives the client. Handlers capture test state by
  // reference, and the client may still hold (or call) them while it is
  // being destroyed, after the test body's locals are gone.
  template <typename T, typename... Args>
  T& keep(Args&&... args)
  {
    auto object = std::make_shared<T>(std::forward<Args>(args)...);
    _kept.push_back(object);
    return *object;
  }

  // The id of the only post frame in flight in a test's last send.
  uint64_t lastPostId()
  {
    const Frames sent = _socket->sent();
    if (sent.empty())
    {
      ADD_FAILURE() << "no frame was sent";
      return 0;
    }
    const PostFrame post = parsePost(sent.back());
    EXPECT_TRUE(post.ok) << "not a post frame: " << sent.back();
    return post.id;
  }

  Watchdog _watchdog{60s};
  std::shared_ptr<SocketState> _socket{std::make_shared<SocketState>()};
  std::shared_ptr<QuietLogger> _logger{std::make_shared<QuietLogger>()};
  std::vector<std::shared_ptr<void>> _kept;
  std::unique_ptr<WsClient> _client;
};

TEST_F(HlWsClient, NothingIsSentBeforeTheConnectionOpens)
{
  WsClient& client = make();
  const SubscriptionId a = client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  const SubscriptionId b = client.subscribe(CandleSub{"ETH", "1m"}, ignore<Candle>());

  EXPECT_NE(a, 0u);
  EXPECT_NE(b, 0u);
  EXPECT_EQ(client.subscriptionCount(), 2u);
  EXPECT_FALSE(client.connected());
  EXPECT_EQ(_socket->attempts(), 0u);
  EXPECT_EQ(_socket->startCalls(), 0);

  client.start();
  EXPECT_EQ(_socket->startCalls(), 1);
  EXPECT_FALSE(client.connected());
  EXPECT_EQ(_socket->attempts(), 0u) << "a started socket is not an open one";
}

TEST_F(HlWsClient, OpenSendsEverySubscriptionAsASubscribeFrame)
{
  WsClient& client = make();
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  client.subscribe(CandleSub{"ETH", "1m"}, ignore<Candle>());
  client.subscribe(UserEventsSub{std::string{kUser}}, ignore<UserEvent>());

  connect();

  EXPECT_EQ(_socket->sent(),
            frames({kSubscribeTradesBtc, kSubscribeCandleEth1m, kSubscribeUserEvents}));
  EXPECT_TRUE(_socket->refused().empty());
}

TEST_F(HlWsClient, SubscribingWhileConnectedSendsAtOnce)
{
  WsClient& client = make();
  connect();
  EXPECT_EQ(_socket->attempts(), 0u);

  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));

  client.subscribe(CandleSub{"ETH", "1m"}, ignore<Candle>());
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc, kSubscribeCandleEth1m}));
}

TEST_F(HlWsClient, SameSubscriptionTwiceIsSentOnceAndFeedsBothHandlers)
{
  WsClient& client = make();
  auto& first = keep<Inbox<TradeBatch>>();
  auto& second = keep<Inbox<TradeBatch>>();

  const SubscriptionId a = client.subscribe(TradesSub{"BTC"}, first.onData());
  connect();
  const SubscriptionId b = client.subscribe(TradesSub{"BTC"}, second.onData());

  EXPECT_NE(a, 0u);
  EXPECT_NE(b, 0u);
  EXPECT_NE(a, b);
  EXPECT_EQ(client.subscriptionCount(), 1u);
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));

  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 7)));
  ASSERT_EQ(first.data.size(), 1u);
  ASSERT_EQ(second.data.size(), 1u);
  EXPECT_EQ(first.data[0].trades.at(0).tid, 7u);
  EXPECT_EQ(second.data[0].trades.at(0).tid, 7u);
}

TEST_F(HlWsClient, SameSubscriptionTwiceBeforeStartIsSentOnceOnOpen)
{
  WsClient& client = make();
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  connect();
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));
}

TEST_F(HlWsClient, SubscriptionCountCountsDistinctSubscriptionObjects)
{
  WsClient& client = make();
  EXPECT_EQ(client.subscriptionCount(), 0u);

  const SubscriptionId btc1 = client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  const SubscriptionId btc2 = client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  const SubscriptionId eth = client.subscribe(TradesSub{"ETH"}, ignore<TradeBatch>());
  client.subscribe(CandleSub{"BTC", "1m"}, ignore<Candle>());
  client.subscribe(CandleSub{"BTC", "1h"}, ignore<Candle>());
  EXPECT_EQ(client.subscriptionCount(), 4u);

  client.unsubscribe(btc1);
  EXPECT_EQ(client.subscriptionCount(), 4u) << "the other holder keeps the subscription alive";
  client.unsubscribe(btc2);
  EXPECT_EQ(client.subscriptionCount(), 3u);
  client.unsubscribe(eth);
  EXPECT_EQ(client.subscriptionCount(), 2u);
}

TEST_F(HlWsClient, SubscriptionIdsAreNonZeroAndDistinct)
{
  WsClient& client = make();
  std::vector<SubscriptionId> ids;
  ids.push_back(client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>()));
  ids.push_back(client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>()));
  ids.push_back(client.subscribe(TradesSub{"ETH"}, ignore<TradeBatch>()));
  ids.push_back(client.subscribe(CandleSub{"BTC", "1m"}, ignore<Candle>()));
  ids.push_back(client.subscribe(UserEventsSub{std::string{kUser}}, ignore<UserEvent>()));
  // An id is not handed out again while its first owner may still hold it.
  client.unsubscribe(ids[2]);
  ids.push_back(client.subscribe(TradesSub{"SOL"}, ignore<TradeBatch>()));

  for (size_t i = 0; i < ids.size(); ++i)
  {
    EXPECT_NE(ids[i], 0u);
    for (size_t j = i + 1; j < ids.size(); ++j)
    {
      EXPECT_NE(ids[i], ids[j]) << "ids " << i << " and " << j;
    }
  }
}

TEST_F(HlWsClient, SeamsBehaveLikeTheSocketCallbacks)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData());
  client.start();

  client.handleOpen();
  EXPECT_TRUE(client.connected());
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 2)));
  ASSERT_EQ(btc.data.size(), 2u);
  EXPECT_EQ(btc.data[0].trades.at(0).tid, 1u);
  EXPECT_EQ(btc.data[1].trades.at(0).tid, 2u);

  client.handleClose(1001, "going away");
  EXPECT_FALSE(client.connected());

  client.handleOpen();
  EXPECT_TRUE(client.connected());
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc, kSubscribeTradesBtc}));
}

TEST_F(HlWsClient, SubscriptionWhoseSendFailedIsSentOnTheNextOpen)
{
  WsClient& client = make();
  connect();

  _socket->failSend(true);
  const SubscriptionId id = client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  EXPECT_NE(id, 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);
  EXPECT_TRUE(_socket->sent().empty());

  _socket->failSend(false);
  _socket->clear();
  reconnect();
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));
}

TEST_F(HlWsClient, ReconnectResendsLiveSubscriptionsInTheOrderTheyWereMade)
{
  WsClient& client = make();
  // Neither sorted by text nor grouped by channel, so only the order the
  // subscriptions were made in reproduces it.
  client.subscribe(TradesSub{"SOL"}, ignore<TradeBatch>());
  client.subscribe(CandleSub{"BTC", "1h"}, ignore<Candle>());
  client.subscribe(UserEventsSub{std::string{kUser}}, ignore<UserEvent>());
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  const SubscriptionId dropped = client.subscribe(CandleSub{"ETH", "1m"}, ignore<Candle>());
  client.subscribe(TradesSub{"SOL"}, ignore<TradeBatch>());

  const std::string sol = subscribeFrame(R"({"type":"trades","coin":"SOL"})");
  const std::string btc1h = subscribeFrame(R"({"type":"candle","coin":"BTC","interval":"1h"})");
  const std::string aave = subscribeFrame(R"({"type":"trades","coin":"AAVE"})");

  connect();
  EXPECT_EQ(_socket->sent(),
            (Frames{sol, btc1h, std::string{kSubscribeUserEvents}, std::string{kSubscribeTradesBtc},
                    std::string{kSubscribeCandleEth1m}}));

  client.unsubscribe(dropped);
  client.subscribe(TradesSub{"AAVE"}, ignore<TradeBatch>());
  _socket->clear();

  const Frames live{sol, btc1h, std::string{kSubscribeUserEvents}, std::string{kSubscribeTradesBtc},
                    aave};

  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  EXPECT_EQ(_socket->attempts(), 0u) << "a closed connection is not written to";
  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_EQ(_socket->sent(), live);

  _socket->clear();
  reconnect();
  EXPECT_EQ(_socket->sent(), live);
}

TEST_F(HlWsClient, ChangesMadeWhileDisconnectedTakeEffectOnTheNextOpen)
{
  WsClient& client = make();
  const SubscriptionId btc = client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  client.subscribe(TradesSub{"ETH"}, ignore<TradeBatch>());
  connect();
  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  _socket->clear();

  client.unsubscribe(btc);
  client.subscribe(CandleSub{"ETH", "1m"}, ignore<Candle>());
  EXPECT_EQ(_socket->attempts(), 0u) << "nothing can be told to the venue while disconnected";
  EXPECT_EQ(client.subscriptionCount(), 2u);

  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesEth, kSubscribeCandleEth1m}));
}

TEST_F(HlWsClient, SharedSubscriptionIsResentOnceAfterAReconnect)
{
  WsClient& client = make();
  auto& first = keep<Inbox<TradeBatch>>();
  auto& second = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, first.onData());
  const SubscriptionId b = client.subscribe(TradesSub{"BTC"}, second.onData());
  connect();

  _socket->clear();
  reconnect();
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));

  client.unsubscribe(b);
  _socket->clear();
  reconnect();
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));

  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 1)));
  EXPECT_EQ(first.data.size(), 1u);
  EXPECT_TRUE(second.data.empty());
}

TEST_F(HlWsClient, MessageGoesOnlyToTheSubscriptionWithItsKey)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& eth = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{"ETH"}, eth.onData(), eth.onError());
  connect();

  client.handleMessage(tradesFrame("BTC", 11));
  client.handleMessage(tradesFrame("ETH", 22));
  client.handleMessage(tradesFrame("BTC", 33));

  ASSERT_EQ(btc.data.size(), 2u);
  ASSERT_EQ(eth.data.size(), 1u);
  ASSERT_EQ(btc.data[0].trades.size(), 1u);
  EXPECT_EQ(btc.data[0].trades[0].coin, "BTC");
  EXPECT_EQ(btc.data[0].trades[0].px, "97500.5");
  EXPECT_EQ(btc.data[0].trades[0].sz, "0.01");
  EXPECT_EQ(btc.data[0].trades[0].tid, 11u);
  EXPECT_EQ(btc.data[1].trades.at(0).tid, 33u);
  EXPECT_EQ(eth.data[0].trades.at(0).coin, "ETH");
  EXPECT_EQ(eth.data[0].trades.at(0).tid, 22u);
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_TRUE(eth.errors.empty());
}

TEST_F(HlWsClient, CompositeKeyTellsCoinAndIntervalApart)
{
  WsClient& client = make();
  auto& btc1m = keep<Inbox<Candle>>();
  auto& btc1h = keep<Inbox<Candle>>();
  auto& eth1m = keep<Inbox<Candle>>();
  client.subscribe(CandleSub{"BTC", "1m"}, btc1m.onData());
  client.subscribe(CandleSub{"BTC", "1h"}, btc1h.onData());
  client.subscribe(CandleSub{"ETH", "1m"}, eth1m.onData());
  connect();

  client.handleMessage(candleFrame("BTC", "1h", 1000));
  client.handleMessage(candleFrame("ETH", "1m", 2000));
  client.handleMessage(candleFrame("BTC", "1m", 3000));
  client.handleMessage(candleFrame("ETH", "1h", 4000));

  ASSERT_EQ(btc1m.data.size(), 1u);
  ASSERT_EQ(btc1h.data.size(), 1u);
  ASSERT_EQ(eth1m.data.size(), 1u);
  EXPECT_EQ(btc1m.data[0].t, 3000);
  EXPECT_EQ(btc1h.data[0].t, 1000);
  EXPECT_EQ(eth1m.data[0].t, 2000);
  EXPECT_EQ(btc1m.data[0].s, "BTC");
  EXPECT_EQ(btc1m.data[0].i, "1m");
  EXPECT_EQ(btc1m.data[0].c, "97500.5");
}

TEST_F(HlWsClient, EmptyKeyReceivesEveryMessageOfTheChannel)
{
  WsClient& client = make();
  auto& all = keep<Inbox<TradeBatch>>();
  auto& btc = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{""}, all.onData());
  client.subscribe(TradesSub{"BTC"}, btc.onData());
  connect();

  client.handleMessage(tradesFrame("BTC", 1));
  client.handleMessage(tradesFrame("ETH", 2));
  client.handleMessage(tradesFrame("SOL", 3));
  // Another channel is still another channel.
  client.handleMessage(candleFrame("BTC", "1m", 4));

  ASSERT_EQ(all.data.size(), 3u);
  EXPECT_EQ(all.data[0].trades.at(0).tid, 1u);
  EXPECT_EQ(all.data[1].trades.at(0).tid, 2u);
  EXPECT_EQ(all.data[2].trades.at(0).tid, 3u);
  ASSERT_EQ(btc.data.size(), 1u);
  EXPECT_EQ(btc.data[0].trades.at(0).tid, 1u);
}

TEST_F(HlWsClient, KeylessChannelDeliversUnderItsChannelName)
{
  WsClient& client = make();
  auto& user = keep<Inbox<UserEvent>>();
  client.subscribe(UserEventsSub{std::string{kUser}}, user.onData(), user.onError());
  connect();

  client.handleMessage(
      R"({"channel":"user","data":{"funding":{"time":1741886630493,"coin":"BTC","usdc":"-0.5"}}})");
  // The subscription's type is not the channel its messages arrive on.
  client.handleMessage(R"({"channel":"userEvents","data":{"fills":[]}})");

  ASSERT_EQ(user.data.size(), 1u);
  EXPECT_FALSE(user.data[0].fills.has_value());
  ASSERT_TRUE(user.data[0].funding.has_value());
  EXPECT_EQ(minified(user.data[0].funding->text),
            R"({"time":1741886630493,"coin":"BTC","usdc":"-0.5"})");
  EXPECT_TRUE(user.errors.empty());
}

constexpr std::string_view kPerpCtxFrame =
    R"({"channel":"activeAssetCtx","data":{"coin":"BTC","ctx":{"funding":"0.0000125","openInterest":"48680.8549599999","prevDayPx":"52360.0","dayNtlVlm":"13926940019.7242965698","premium":"-0.0005428513","oraclePx":"44211.0","markPx":"44213.0","midPx":"44186.5","impactPxs":["44186.0","44187.0"],"dayBaseVlm":"288984.6716600005"}}})";
constexpr std::string_view kSpotCtxFrame =
    R"({"channel":"activeSpotAssetCtx","data":{"coin":"@107","ctx":{"prevDayPx":"64.038","dayNtlVlm":"196153240.3736401796","markPx":"58.846","midPx":"58.8455","circulatingSupply":"300749189.2737354636","coin":"@107","totalSupply":"998610479.1001371145","dayBaseVlm":"3193073.9800000046"}}})";

TEST_F(HlWsClient, OneSubscriptionFormatOnTwoChannelsIsTwoIndependentTypes)
{
  WsClient& client = make();
  auto& perp = keep<Inbox<PerpCtxMessage>>();
  auto& spot = keep<Inbox<SpotCtxMessage>>();
  const SubscriptionId perpId = client.subscribe(PerpCtxSub{"BTC"}, perp.onData(), perp.onError());
  const SubscriptionId spotId = client.subscribe(SpotCtxSub{"@107"}, spot.onData(), spot.onError());
  EXPECT_NE(perpId, 0u);
  EXPECT_NE(spotId, 0u) << "the channel, not the subscription's type, decides the data type";
  EXPECT_EQ(client.subscriptionCount(), 2u);

  connect();
  EXPECT_EQ(_socket->sent(),
            (Frames{subscribeFrame(R"({"type":"activeAssetCtx","coin":"BTC"})"),
                    subscribeFrame(R"({"type":"activeAssetCtx","coin":"@107"})")}));

  client.handleMessage(kSpotCtxFrame);
  client.handleMessage(kPerpCtxFrame);

  EXPECT_TRUE(perp.errors.empty());
  EXPECT_TRUE(spot.errors.empty());
  ASSERT_EQ(perp.data.size(), 1u);
  EXPECT_EQ(perp.data[0].coin, "BTC");
  EXPECT_EQ(perp.data[0].ctx.markPx, "44213.0");
  EXPECT_EQ(perp.data[0].ctx.funding, "0.0000125");
  ASSERT_EQ(spot.data.size(), 1u);
  EXPECT_EQ(spot.data[0].coin, "@107");
  EXPECT_EQ(spot.data[0].ctx.markPx, "58.846");
  EXPECT_EQ(spot.data[0].ctx.circulatingSupply, "300749189.2737354636");
}

TEST_F(HlWsClient, MessageForAKeyNobodySubscribedIsDroppedWithoutAnError)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& eth = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{"ETH"}, eth.onData(), eth.onError());
  connect();
  _socket->clear();

  client.handleMessage(tradesFrame("SOL", 1));

  EXPECT_TRUE(btc.data.empty());
  EXPECT_TRUE(eth.data.empty());
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_TRUE(eth.errors.empty());
  EXPECT_EQ(_socket->attempts(), 0u);

  client.handleMessage(tradesFrame("BTC", 2));
  EXPECT_EQ(btc.data.size(), 1u);
}

TEST_F(HlWsClient, MessageOnAChannelNobodySubscribedIsDropped)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  connect();
  _socket->clear();

  client.handleMessage(candleFrame("BTC", "1m", 1));
  client.handleMessage(R"({"channel":"l2Book","data":{"coin":"BTC","time":1,"levels":[[],[]]}})");
  client.handleMessage(compressedFrame("fastAssetCtxs", kDocPayload));

  EXPECT_TRUE(btc.data.empty());
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_EQ(tradeDecodes.load(), 0);
  EXPECT_EQ(_socket->attempts(), 0u);
}

TEST_F(HlWsClient, MessageIsDecodedOnceForSeveralSubscribers)
{
  WsClient& client = make();
  auto& a = keep<Inbox<TradeBatch>>();
  auto& b = keep<Inbox<TradeBatch>>();
  auto& all = keep<Inbox<TradeBatch>>();
  auto& eth = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, a.onData());
  client.subscribe(TradesSub{"BTC"}, b.onData());
  client.subscribe(TradesSub{""}, all.onData());
  client.subscribe(TradesSub{"ETH"}, eth.onData());
  connect();

  client.handleMessage(tradesFrame("BTC", 5));

  EXPECT_EQ(a.data.size(), 1u);
  EXPECT_EQ(b.data.size(), 1u);
  EXPECT_EQ(all.data.size(), 1u);
  EXPECT_TRUE(eth.data.empty());
  EXPECT_EQ(tradeDecodes.load(), 1);

  client.handleMessage(tradesFrame("BTC", 6));
  EXPECT_EQ(tradeDecodes.load(), 2);
  EXPECT_EQ(a.data.size(), 2u);
  EXPECT_EQ(b.data.size(), 2u);
  EXPECT_EQ(all.data.size(), 2u);
}

TEST_F(HlWsClient, RawSubscriptionSendsItsObjectAndRoutesByKey)
{
  WsClient& client = make();
  auto& btc = keep<std::vector<std::string>>();
  const std::string subscription = R"({"type":"l2Book","coin":"BTC","nSigFigs":5})";
  auto coinOf = [](simdjson::dom::element e)
  {
    std::string_view coin;
    if (e.at_key("coin").get(coin) != simdjson::SUCCESS)
    {
      return std::string{};
    }
    return std::string{coin};
  };

  connect();
  const SubscriptionId id = client.subscribeRaw(subscription, "l2Book", "BTC", coinOf,
                                                [&btc](simdjson::dom::element data)
                                                {
                                                  std::string text = simdjson::minify(data);
                                                  btc.push_back(std::move(text));
                                                });

  EXPECT_NE(id, 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(subscription)});

  const std::string btcBook =
      R"({"coin":"BTC","time":1741886630493,"levels":[[{"px":"97500.0","sz":"1.5","n":3}],[{"px":"97501.0","sz":"0.2","n":1}]]})";
  client.handleMessage(R"({"channel":"l2Book","data":)" + btcBook + "}");
  client.handleMessage(R"({"channel":"l2Book","data":{"coin":"ETH","time":1,"levels":[[],[]]}})");

  ASSERT_EQ(btc.size(), 1u);
  EXPECT_EQ(btc[0], minified(btcBook));

  _socket->clear();
  client.unsubscribe(id);
  EXPECT_EQ(_socket->sent(), Frames{unsubscribeFrame(subscription)});
  EXPECT_EQ(client.subscriptionCount(), 0u);
  client.handleMessage(R"({"channel":"l2Book","data":)" + btcBook + "}");
  EXPECT_EQ(btc.size(), 1u);
}

TEST_F(HlWsClient, RawSubscriptionWithoutAKeyGetsEveryMessageOfItsChannel)
{
  WsClient& client = make();
  auto& seen = keep<std::vector<std::string>>();
  client.subscribeRaw(R"({"type":"allMids","dex":""})", "allMids", "", {},
                      [&seen](simdjson::dom::element data)
                      {
                        std::string text = simdjson::minify(data);
                        seen.push_back(std::move(text));
                      });
  connect();
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(R"({"type":"allMids","dex":""})")});

  client.handleMessage(R"({"channel":"allMids","data":{"mids":{"BTC":"97500.5"}}})");
  client.handleMessage(R"({"channel":"allMids","data":{"mids":{"ETH":"3650.25"}}})");
  client.handleMessage(tradesFrame("BTC", 1));

  EXPECT_EQ(seen, (std::vector<std::string>{R"({"mids":{"BTC":"97500.5"}})",
                                            R"({"mids":{"ETH":"3650.25"}})"}));
}

TEST_F(HlWsClient, SecondTypeOnAChannelInUseIsRefused)
{
  WsClient& client = make();
  auto& trades = keep<Inbox<TradeBatch>>();
  auto& other = keep<Inbox<Json>>();
  const SubscriptionId first = client.subscribe(TradesSub{"BTC"}, trades.onData());
  connect();
  _socket->clear();

  EXPECT_EQ(client.subscribe(TradesAsJsonSub{"ETH"}, other.onData(), other.onError()), 0u);
  // The same subscription object as the one in use does not make it the same
  // type.
  EXPECT_EQ(client.subscribe(TradesAsJsonSub{"BTC"}, other.onData(), other.onError()), 0u);

  EXPECT_NE(first, 0u);
  EXPECT_EQ(_socket->attempts(), 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);

  client.handleMessage(tradesFrame("BTC", 1));
  client.handleMessage(tradesFrame("ETH", 2));
  ASSERT_EQ(trades.data.size(), 1u);
  EXPECT_EQ(trades.data[0].trades.at(0).tid, 1u);
  EXPECT_TRUE(other.data.empty());
  EXPECT_TRUE(other.errors.empty());

  reconnect();
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));

  // The refused subscription left nothing behind that id 0 could remove.
  client.unsubscribe(0);
  EXPECT_EQ(client.subscriptionCount(), 1u);
  client.handleMessage(tradesFrame("BTC", 3));
  EXPECT_EQ(trades.data.size(), 2u);
}

TEST_F(HlWsClient, SecondTypeIsRefusedBeforeStartToo)
{
  WsClient& client = make();
  auto& other = keep<Inbox<Json>>();
  EXPECT_NE(client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>()), 0u);
  EXPECT_EQ(client.subscribe(TradesAsJsonSub{"ETH"}, other.onData()), 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);

  connect();
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesBtc}));
  client.handleMessage(tradesFrame("ETH", 1));
  EXPECT_TRUE(other.data.empty());
}

TEST_F(HlWsClient, ChannelTakesAnotherTypeOnceItIsNoLongerInUse)
{
  WsClient& client = make();
  auto& trades = keep<Inbox<TradeBatch>>();
  auto& other = keep<Inbox<Json>>();
  const SubscriptionId first = client.subscribe(TradesSub{"BTC"}, trades.onData());
  connect();
  client.unsubscribe(first);
  _socket->clear();

  const SubscriptionId second = client.subscribe(TradesAsJsonSub{"ETH"}, other.onData());
  EXPECT_NE(second, 0u);
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesEth}));

  client.handleMessage(tradesFrame("ETH", 9));
  EXPECT_TRUE(trades.data.empty());
  ASSERT_EQ(other.data.size(), 1u);
  EXPECT_EQ(minified(other.data[0].text), minified(tradesData("ETH", 9)));
}

TEST_F(HlWsClient, UndecodableMessageGoesToEveryErrorHandlerOfTheChannel)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& btcAgain = keep<Inbox<TradeBatch>>();
  auto& eth = keep<Inbox<TradeBatch>>();
  auto& candles = keep<Inbox<Candle>>();
  auto& silent = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{"BTC"}, btcAgain.onData(), btcAgain.onError());
  client.subscribe(TradesSub{"ETH"}, eth.onData(), eth.onError());
  client.subscribe(CandleSub{"BTC", "1m"}, candles.onData(), candles.onError());
  // No error handler at all: the failure must pass it by.
  client.subscribe(TradesSub{"SOL"}, silent.onData());
  connect();

  // px is a number where the type wants the venue's decimal string.
  const std::string data = R"([{"coin":"BTC","px":97500.5,"sz":"0.01","tid":1}])";
  client.handleMessage(R"({"channel":"trades","data":)" + data + "}");

  for (Inbox<TradeBatch>* inbox : {&btc, &btcAgain, &eth})
  {
    EXPECT_TRUE(inbox->data.empty());
    ASSERT_EQ(inbox->errors.size(), 1u);
    EXPECT_EQ(inbox->errors[0].first, "[0].px: expected decimal string, got number");
    EXPECT_EQ(minified(inbox->errors[0].second), minified(data));
  }
  EXPECT_TRUE(silent.data.empty());
  EXPECT_TRUE(candles.data.empty());
  EXPECT_TRUE(candles.errors.empty()) << "another channel's subscription is not concerned";

  const std::string noTid = R"([{"coin":"ETH","px":"3650.25","sz":"1"}])";
  client.handleMessage(R"({"channel":"trades","data":)" + noTid + "}");
  ASSERT_EQ(eth.errors.size(), 2u);
  EXPECT_EQ(eth.errors[1].first, "[0].tid: missing");
  EXPECT_EQ(minified(eth.errors[1].second), minified(noTid));
  EXPECT_EQ(btc.errors.size(), 2u);

  // A string the venue put where a decimal belongs: the JSON layer's own
  // message, passed through unchanged.
  const std::string notANumber = R"([{"coin":"BTC","px":"N/A","sz":"0.01","tid":3}])";
  client.handleMessage(R"({"channel":"trades","data":)" + notANumber + "}");
  ASSERT_EQ(btc.errors.size(), 3u);
  EXPECT_EQ(btc.errors[2].first, R"([0].px: expected decimal, got "N/A")");
  EXPECT_EQ(minified(btc.errors[2].second), minified(notANumber));
  EXPECT_TRUE(btc.data.empty());

  // The channel keeps working after a bad message.
  client.handleMessage(tradesFrame("BTC", 2));
  EXPECT_EQ(btc.data.size(), 1u);
  EXPECT_EQ(btcAgain.data.size(), 1u);
  EXPECT_EQ(btc.errors.size(), 3u);
}

TEST_F(HlWsClient, UndecodableMessageOfTheWrongJsonTypeIsAnErrorToo)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  connect();

  client.handleMessage(R"({"channel":"trades","data":{"coin":"BTC"}})");

  EXPECT_TRUE(btc.data.empty());
  ASSERT_EQ(btc.errors.size(), 1u);
  EXPECT_EQ(btc.errors[0].first, "expected array, got object");
  EXPECT_EQ(minified(btc.errors[0].second), R"({"coin":"BTC"})");
}

TEST_F(HlWsClient, UnsubscribeTellsTheVenueAndStopsDelivery)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& eth = keep<Inbox<TradeBatch>>();
  const SubscriptionId id = client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{"ETH"}, eth.onData());
  connect();
  client.handleMessage(tradesFrame("BTC", 1));
  _socket->clear();

  client.unsubscribe(id);

  EXPECT_EQ(_socket->sent(), frames({kUnsubscribeTradesBtc}));
  EXPECT_EQ(client.subscriptionCount(), 1u);

  // The venue may still have messages of the feed on the way.
  client.handleMessage(tradesFrame("BTC", 2));
  client.handleMessage(tradesFrame("ETH", 3));
  EXPECT_EQ(btc.data.size(), 1u);
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_EQ(eth.data.size(), 1u);

  _socket->clear();
  reconnect();
  EXPECT_EQ(_socket->sent(), frames({kSubscribeTradesEth}));
}

TEST_F(HlWsClient, VenueIsToldOnlyWhenTheLastHolderGoes)
{
  WsClient& client = make();
  auto& first = keep<Inbox<TradeBatch>>();
  auto& second = keep<Inbox<TradeBatch>>();
  const SubscriptionId a = client.subscribe(TradesSub{"BTC"}, first.onData());
  const SubscriptionId b = client.subscribe(TradesSub{"BTC"}, second.onData());
  connect();
  _socket->clear();

  client.unsubscribe(a);
  EXPECT_EQ(_socket->attempts(), 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_TRUE(first.data.empty());
  EXPECT_EQ(second.data.size(), 1u);

  client.unsubscribe(b);
  EXPECT_EQ(_socket->sent(), frames({kUnsubscribeTradesBtc}));
  EXPECT_EQ(client.subscriptionCount(), 0u);

  client.handleMessage(tradesFrame("BTC", 2));
  EXPECT_EQ(second.data.size(), 1u);
}

TEST_F(HlWsClient, UnsubscribingAnUnknownOrRemovedIdDoesNothing)
{
  WsClient& client = make();
  auto& first = keep<Inbox<TradeBatch>>();
  auto& second = keep<Inbox<TradeBatch>>();
  const SubscriptionId a = client.subscribe(TradesSub{"BTC"}, first.onData());
  const SubscriptionId b = client.subscribe(TradesSub{"BTC"}, second.onData());
  connect();
  _socket->clear();

  client.unsubscribe(0);
  client.unsubscribe(a + b + 1000);
  EXPECT_EQ(_socket->attempts(), 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);

  // Removing the same holder twice must not count as the second holder
  // leaving.
  client.unsubscribe(a);
  client.unsubscribe(a);
  EXPECT_EQ(_socket->attempts(), 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);
  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_TRUE(first.data.empty());
  EXPECT_EQ(second.data.size(), 1u);

  client.unsubscribe(b);
  client.unsubscribe(b);
  client.unsubscribe(a);
  EXPECT_EQ(_socket->sent(), frames({kUnsubscribeTradesBtc}));
  EXPECT_EQ(client.subscriptionCount(), 0u);
}

TEST_F(HlWsClient, SubscribingAgainAfterUnsubscribeSendsASubscribeAgain)
{
  WsClient& client = make();
  auto& old = keep<Inbox<TradeBatch>>();
  auto& fresh = keep<Inbox<TradeBatch>>();
  const SubscriptionId a = client.subscribe(TradesSub{"BTC"}, old.onData());
  connect();
  client.unsubscribe(a);
  const SubscriptionId b = client.subscribe(TradesSub{"BTC"}, fresh.onData());

  EXPECT_NE(b, 0u);
  EXPECT_EQ(_socket->sent(),
            frames({kSubscribeTradesBtc, kUnsubscribeTradesBtc, kSubscribeTradesBtc}));

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_TRUE(old.data.empty());
  EXPECT_EQ(fresh.data.size(), 1u);
}

TEST_F(HlWsClient, UnsubscribingFromInsideTheHandlerIsSafe)
{
  WsClient& client = make();
  auto& id = keep<SubscriptionId>(0);
  auto& calls = keep<int>(0);
  auto& eth = keep<Inbox<TradeBatch>>();
  id = client.subscribe(TradesSub{"BTC"},
                        [&client, &id, &calls](const TradeBatch&)
                        {
                          ++calls;
                          client.unsubscribe(id);
                        });
  client.subscribe(TradesSub{"ETH"}, eth.onData());
  connect();
  _socket->clear();

  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 1)));
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(_socket->sent(), frames({kUnsubscribeTradesBtc}));
  EXPECT_EQ(client.subscriptionCount(), 1u);

  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 2)));
  EXPECT_TRUE(_socket->fireMessage(tradesFrame("ETH", 3)));
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(eth.data.size(), 1u);
}

TEST_F(HlWsClient, UnsubscribeStopsDeliveryOfTheMessageBeingDelivered)
{
  WsClient& client = make();
  auto& ids = keep<std::array<SubscriptionId, 2>>();
  auto& calls = keep<std::array<int, 2>>();
  ids = {0, 0};
  calls = {0, 0};
  // Both match a BTC message and each removes the other: whichever runs
  // first, the second must not see the message.
  ids[0] = client.subscribe(TradesSub{"BTC"},
                            [&client, &ids, &calls](const TradeBatch&)
                            {
                              ++calls[0];
                              client.unsubscribe(ids[1]);
                            });
  ids[1] = client.subscribe(TradesSub{""},
                            [&client, &ids, &calls](const TradeBatch&)
                            {
                              ++calls[1];
                              client.unsubscribe(ids[0]);
                            });
  connect();

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_EQ(calls[0] + calls[1], 1);
  EXPECT_EQ(client.subscriptionCount(), 1u);

  client.handleMessage(tradesFrame("BTC", 2));
  EXPECT_EQ(calls[0] + calls[1], 2);
  EXPECT_TRUE(calls[0] == 0 || calls[1] == 0) << "the removed subscription was called again";
}

TEST_F(HlWsClient, UnsubscribeStopsTheOtherHolderOfTheMessageBeingDelivered)
{
  WsClient& client = make();
  auto& ids = keep<std::array<SubscriptionId, 2>>();
  auto& calls = keep<std::array<int, 2>>();
  ids = {0, 0};
  calls = {0, 0};
  ids[0] = client.subscribe(TradesSub{"BTC"},
                            [&client, &ids, &calls](const TradeBatch&)
                            {
                              ++calls[0];
                              client.unsubscribe(ids[1]);
                            });
  ids[1] = client.subscribe(TradesSub{"BTC"},
                            [&client, &ids, &calls](const TradeBatch&)
                            {
                              ++calls[1];
                              client.unsubscribe(ids[0]);
                            });
  connect();
  _socket->clear();

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_EQ(calls[0] + calls[1], 1);
  EXPECT_EQ(client.subscriptionCount(), 1u);
  EXPECT_EQ(_socket->attempts(), 0u) << "one holder is left, the venue is not told";
}

TEST(HlWsInflate, DecodesTheDocumentationVector)
{
  const std::optional<std::string> text = inflateBase64(kDocPayload);
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ(minified(*text), minified(kDocDecoded));

  simdjson::dom::parser parser;
  simdjson::dom::element root;
  ASSERT_EQ(parser.parse(*text).get(root), simdjson::SUCCESS);
  std::string_view px;
  ASSERT_EQ(root.at_pointer("/BTC/markPx").get(px), simdjson::SUCCESS);
  EXPECT_EQ(px, "97500.5");
  ASSERT_EQ(root.at_pointer("/ETH/markPx").get(px), simdjson::SUCCESS);
  EXPECT_EQ(px, "3650.25");
  ASSERT_EQ(root.at_pointer("/xyz:NVDA/markPx").get(px), simdjson::SUCCESS);
  EXPECT_EQ(px, "145.2");
}

TEST(HlWsInflate, DecodesADynamicHuffmanStream)
{
  const std::optional<std::string> text = inflateBase64(kSixtyCoinsPayload);
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ(text->size(), 2761u);

  Result<AssetCtxs> ctxs = parse<AssetCtxs>(*text);
  ASSERT_TRUE(ctxs.ok()) << ctxs.error;
  ASSERT_EQ(ctxs.value.size(), 60u);
  EXPECT_EQ(*ctxs.value.at("COIN00").markPx, "1000.0");
  EXPECT_EQ(*ctxs.value.at("COIN00").midPx, "1000.5");
  EXPECT_EQ(*ctxs.value.at("COIN31").markPx, "2147.1");
  EXPECT_EQ(*ctxs.value.at("COIN31").midPx, "2147.6");
  EXPECT_EQ(*ctxs.value.at("COIN59").markPx, "3183.9");
  EXPECT_EQ(*ctxs.value.at("COIN59").midPx, "3183.4");
}

TEST(HlWsInflate, ReturnsTheExactBytes)
{
  const std::optional<std::string> digits = inflateBase64(kTenDigitsPayload);
  ASSERT_TRUE(digits.has_value());
  EXPECT_EQ(*digits, "0123456789");

  const std::optional<std::string> letters = inflateBase64(kHundredKPayload);
  ASSERT_TRUE(letters.has_value());
  EXPECT_EQ(*letters, std::string(100000, 'a'));
}

TEST(HlWsInflate, RejectsTextThatIsNotBase64)
{
  EXPECT_FALSE(inflateBase64("this is not base64!").has_value());
  EXPECT_FALSE(inflateBase64(R"({"BTC":{"markPx":"97500.5"}})").has_value());
  // kDocPayload with one character outside the alphabet.
  std::string spoiled{kDocPayload};
  spoiled[10] = '*';
  EXPECT_FALSE(inflateBase64(spoiled).has_value());
}

TEST(HlWsInflate, RejectsBase64ThatIsNotADeflateStream)
{
  EXPECT_FALSE(inflateBase64(kReservedBlockPayload).has_value());
  EXPECT_FALSE(inflateBase64(kTruncatedPayload).has_value());
  EXPECT_FALSE(inflateBase64("").has_value());
}

TEST(HlWsInflate, RejectsZlibAndGzipWrappers)
{
  EXPECT_FALSE(inflateBase64(kZlibWrappedPayload).has_value());
  EXPECT_FALSE(inflateBase64(kGzipWrappedPayload).has_value());
}

TEST(HlWsInflate, RejectsOutputLargerThanMaxBytes)
{
  EXPECT_FALSE(inflateBase64(kHundredKPayload, 1024).has_value());
  EXPECT_FALSE(inflateBase64(kHundredKPayload, 99999).has_value());
  EXPECT_FALSE(inflateBase64(kTenDigitsPayload, 9).has_value());
  EXPECT_FALSE(inflateBase64(kTenDigitsPayload, 0).has_value());

  // The limit is on the output, and output of exactly the limit fits.
  const std::optional<std::string> exact = inflateBase64(kTenDigitsPayload, 10);
  ASSERT_TRUE(exact.has_value());
  EXPECT_EQ(*exact, "0123456789");
  const std::optional<std::string> big = inflateBase64(kHundredKPayload, 100000);
  ASSERT_TRUE(big.has_value());
  EXPECT_EQ(big->size(), 100000u);
}

TEST_F(HlWsClient, CompressedSubscriptionDeliversTheInflatedValue)
{
  WsClient& client = make();
  auto& ctxs = keep<Inbox<AssetCtxs>>();
  client.subscribe(FastCtxsSub{}, ctxs.onData(), ctxs.onError());
  connect();
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(R"({"type":"fastAssetCtxs"})")});

  client.handleMessage(compressedFrame("fastAssetCtxs", kDocPayload));
  client.handleMessage(compressedFrame("fastAssetCtxs", kUpdatePayload));

  EXPECT_TRUE(ctxs.errors.empty());
  ASSERT_EQ(ctxs.data.size(), 2u);
  const AssetCtxs& snapshot = ctxs.data[0];
  ASSERT_EQ(snapshot.size(), 3u);
  EXPECT_EQ(*snapshot.at("BTC").markPx, "97500.5");
  EXPECT_EQ(*snapshot.at("ETH").markPx, "3650.25");
  EXPECT_EQ(*snapshot.at("xyz:NVDA").markPx, "145.2");
  EXPECT_FALSE(snapshot.at("BTC").midPx.has_value());

  const AssetCtxs& update = ctxs.data[1];
  ASSERT_EQ(update.size(), 1u);
  EXPECT_EQ(*update.at("ETH").markPx, "3651.0");
  EXPECT_FALSE(update.at("ETH").midPx.has_value());
}

TEST_F(HlWsClient, CompressedMessageThatDoesNotInflateIsAnError)
{
  WsClient& client = make();
  auto& ctxs = keep<Inbox<AssetCtxs>>();
  client.subscribe(FastCtxsSub{}, ctxs.onData(), ctxs.onError());
  connect();

  client.handleMessage(compressedFrame("fastAssetCtxs", "this is not base64!"));
  EXPECT_TRUE(ctxs.data.empty());
  ASSERT_EQ(ctxs.errors.size(), 1u);
  EXPECT_FALSE(ctxs.errors[0].first.empty());

  client.handleMessage(compressedFrame("fastAssetCtxs", kReservedBlockPayload));
  EXPECT_TRUE(ctxs.data.empty());
  ASSERT_EQ(ctxs.errors.size(), 2u);
  EXPECT_FALSE(ctxs.errors[1].first.empty());

  client.handleMessage(compressedFrame("fastAssetCtxs", kNotJsonPayload));
  EXPECT_TRUE(ctxs.data.empty());
  ASSERT_EQ(ctxs.errors.size(), 3u);
  EXPECT_FALSE(ctxs.errors[2].first.empty());

  client.handleMessage(compressedFrame("fastAssetCtxs", kDocPayload));
  EXPECT_EQ(ctxs.data.size(), 1u);
  EXPECT_EQ(ctxs.errors.size(), 3u);
}

TEST_F(HlWsClient, CompressedMessageOfTheWrongShapeReportsThePath)
{
  WsClient& client = make();
  auto& ctxs = keep<Inbox<AssetCtxs>>();
  client.subscribe(FastCtxsSub{}, ctxs.onData(), ctxs.onError());
  connect();

  client.handleMessage(compressedFrame("fastAssetCtxs", kWrongShapePayload));

  EXPECT_TRUE(ctxs.data.empty());
  ASSERT_EQ(ctxs.errors.size(), 1u);
  EXPECT_EQ(ctxs.errors[0].first, "BTC.markPx: expected decimal string, got number");
}

TEST_F(HlWsClient, CompressedRawSubscriptionGetsTheInflatedDocument)
{
  WsClient& client = make();
  auto& seen = keep<std::vector<std::string>>();
  client.subscribeRaw(
      R"({"type":"sac"})", "sac", "", {},
      [&seen](simdjson::dom::element data)
      {
        std::string text = simdjson::minify(data);
        seen.push_back(std::move(text));
      },
      true);
  connect();
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(R"({"type":"sac"})")});

  client.handleMessage(compressedFrame("sac", kDocPayload));

  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0], minified(kDocDecoded));
}

TEST_F(HlWsClient, RefusedSubscriptionIsReportedToItsHoldersAndStays)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& btc2 = keep<Inbox<TradeBatch>>();
  auto& all = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{"BTC"}, btc2.onData(), btc2.onError());
  client.subscribe(TradesSub{""}, all.onData(), all.onError());
  connect();
  _socket->clear();

  const std::string refusal = venueRefusal(kSubscribeTradesBtc);
  client.handleMessage(refusal);

  const std::string venueText = std::string{kRefusalPrefix} + std::string{kSubscribeTradesBtc};
  ASSERT_EQ(btc.errors.size(), 1u);
  EXPECT_EQ(btc.errors[0].first, venueText);
  EXPECT_EQ(minified(btc.errors[0].second), minified(R"({"type":"trades","coin":"BTC"})"));
  ASSERT_EQ(btc2.errors.size(), 1u);
  EXPECT_EQ(btc2.errors[0].first, venueText);
  // Same channel, another subscription object: not refused.
  EXPECT_TRUE(all.errors.empty());
  EXPECT_TRUE(btc.data.empty());
  EXPECT_EQ(_socket->attempts(), 0u) << "a refusal is not answered";

  // Still registered: delivered, counted, and sent again on the next open.
  EXPECT_EQ(client.subscriptionCount(), 2u);
  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_EQ(btc.data.size(), 1u);
  client.handleClose(1006, "gone");
  _socket->clear();
  client.handleOpen();
  bool resent = false;
  for (const auto& f : _socket->sent())
  {
    resent = resent || minified(f) == minified(kSubscribeTradesBtc);
  }
  EXPECT_TRUE(resent);

  // An echo of a subscription that is not ours reaches nobody.
  client.handleMessage(venueRefusal(kSubscribeTradesEth));
  EXPECT_EQ(btc.errors.size(), 1u);
  EXPECT_TRUE(all.errors.empty());
}

TEST_F(HlWsClient, ControlMessagesReachNoSubscription)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& user = keep<Inbox<UserEvent>>();
  auto& all = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{""}, all.onData(), all.onError());
  client.subscribe(UserEventsSub{std::string{kUser}}, user.onData(), user.onError());
  connect();
  _socket->clear();

  client.handleMessage(
      R"({"channel":"subscriptionResponse","data":{"method":"subscribe","subscription":{"type":"trades","coin":"BTC"}}})");
  // The venue echoes a normalised subscription object: keys it added, keys in
  // its own order. An acknowledgement that does not match the text that was
  // sent is not a reason to send anything.
  client.handleMessage(
      R"({"channel":"subscriptionResponse","data":{"method":"subscribe","subscription":{"type":"userEvents","dex":"","user":"0x00000000000000000000000000000000000000aa"}}})");
  client.handleMessage(
      R"({"channel":"subscriptionResponse","data":{"method":"subscribe","subscription":{"coin":"BTC","type":"trades"}}})");
  client.handleMessage(R"({"channel":"pong"})");
  // A request the venue could not read comes back on the error channel with
  // the request echoed.
  client.handleMessage(
      R"({"channel":"error","data":"Error parsing JSON into valid websocket request: {\"method\":\"subscribe\",\"subscription\":{\"type\":\"bogus\"}}"})");
  client.handleMessage(R"({"channel":"error","data":"something else went wrong"})");
  client.handleMessage(
      R"({"channel":"subscriptionResponse","data":{"method":"unsubscribe","subscription":{"type":"trades","coin":"ETH"}}})");

  EXPECT_TRUE(btc.data.empty());
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_TRUE(all.data.empty());
  EXPECT_TRUE(all.errors.empty());
  EXPECT_TRUE(user.data.empty());
  EXPECT_TRUE(user.errors.empty());
  EXPECT_EQ(_socket->attempts(), 0u) << "a control message is not answered";
  EXPECT_TRUE(client.connected());
  EXPECT_EQ(client.subscriptionCount(), 3u);

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_EQ(btc.data.size(), 1u);
}

TEST_F(HlWsClient, MalformedFramesAreIgnored)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& all = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{""}, all.onData(), all.onError());
  connect();
  _socket->clear();

  client.handleMessage("");
  client.handleMessage("Websocket connection established.");
  client.handleMessage(R"({"channel":"trades","data":[{"coin":"BTC")");
  client.handleMessage(R"({"data":[{"coin":"BTC","px":"1","sz":"1","tid":1}]})");
  client.handleMessage(R"({"channel":42,"data":[]})");
  client.handleMessage(R"({"channel":null})");
  client.handleMessage("[1,2,3]");
  client.handleMessage("null");
  client.handleMessage("42");
  EXPECT_TRUE(_socket->fireMessage(""));
  EXPECT_TRUE(_socket->fireMessage("not json"));

  EXPECT_TRUE(btc.data.empty());
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_TRUE(all.data.empty());
  EXPECT_TRUE(all.errors.empty());
  EXPECT_EQ(_socket->attempts(), 0u);
  EXPECT_TRUE(client.connected());

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_EQ(btc.data.size(), 1u);
  EXPECT_EQ(all.data.size(), 1u);
}

TEST_F(HlWsClient, ChannelMessageWithoutDataDeliversNothing)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{""}, btc.onData(), btc.onError());
  connect();

  client.handleMessage(R"({"channel":"trades"})");
  EXPECT_TRUE(btc.data.empty());

  client.handleMessage(tradesFrame("BTC", 1));
  EXPECT_EQ(btc.data.size(), 1u);
}

TEST_F(HlWsClient, PingIsSentEachTimePingIntervalHasPassed)
{
  WsClient& client = make();
  // The client reads the clock itself when the connection opens; that
  // instant lies between these two.
  const Clock::time_point before = Clock::now();
  connect();
  const Clock::time_point after = Clock::now();

  client.pollTimers(before + 10000ms);
  client.pollTimers(before + 19999ms);
  EXPECT_EQ(_socket->attempts(), 0u);

  const Clock::time_point firstPing = after + 20000ms;
  client.pollTimers(firstPing);
  EXPECT_EQ(_socket->sent(), frames({kPing}));

  client.pollTimers(firstPing);
  client.pollTimers(firstPing + 1ms);
  client.pollTimers(firstPing + 19999ms);
  EXPECT_EQ(_socket->sent(), frames({kPing}));

  client.pollTimers(firstPing + 20000ms);
  EXPECT_EQ(_socket->sent(), frames({kPing, kPing}));

  client.handleMessage(R"({"channel":"pong"})");
  client.pollTimers(firstPing + 39999ms);
  EXPECT_EQ(_socket->sent(), frames({kPing, kPing}));
  client.pollTimers(firstPing + 40000ms);
  EXPECT_EQ(_socket->sent(), frames({kPing, kPing, kPing}));
}

TEST_F(HlWsClient, PingFollowsTheConfiguredInterval)
{
  WsClientConfig config;
  config.pingInterval = 45000ms;
  WsClient& client = make(config);
  const Clock::time_point before = Clock::now();
  connect();
  const Clock::time_point after = Clock::now();

  client.pollTimers(before + 44999ms);
  EXPECT_EQ(_socket->attempts(), 0u);
  client.pollTimers(after + 45000ms);
  EXPECT_EQ(_socket->sent(), frames({kPing}));
}

TEST_F(HlWsClient, NoPingWhileDisconnected)
{
  WsClient& client = make();
  const Clock::time_point origin = Clock::now();

  client.pollTimers(origin + 1h);
  EXPECT_EQ(_socket->attempts(), 0u);

  client.start();
  client.pollTimers(origin + 2h);
  EXPECT_EQ(_socket->attempts(), 0u) << "started, but the connection is not open";

  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  client.pollTimers(Clock::now() + 3h);
  EXPECT_EQ(_socket->attempts(), 0u);

  client.stop();
  client.pollTimers(Clock::now() + 4h);
  EXPECT_EQ(_socket->attempts(), 0u);
}

constexpr std::string_view kL2BookRequest =
    R"({"type":"l2Book","coin":"ETH","nSigFigs":5,"mantissa":null})";
constexpr std::string_view kL2BookData =
    R"({"coin":"ETH","time":1741886630493,"levels":[[{"px":"3007.1","sz":"2.7954","n":1}],[{"px":"3040.1","sz":"3.9499","n":1}]]})";
constexpr std::string_view kOrderAction =
    R"({"action":{"type":"order","orders":[{"a":4,"b":true,"p":"1100","s":"0.2","r":false,"t":{"limit":{"tif":"Gtc"}}}],"grouping":"na"},"nonce":1713825891591,"signature":{"r":"0x1b","s":"0x2c","v":27}})";
constexpr std::string_view kOrderResponse =
    R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":88383}}]}}})";
constexpr std::string_view kMetaRequest = R"({"type":"meta"})";

TEST_F(HlWsClient, PostInfoSendsThePayloadInAnInfoEnvelope)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  connect();

  client.postInfo(std::string{kL2BookRequest}, probe.callback());

  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 1u);
  const PostFrame post = parsePost(sent[0]);
  ASSERT_TRUE(post.ok) << sent[0];
  EXPECT_EQ(post.type, "info");
  EXPECT_EQ(post.payload, kL2BookRequest);
  EXPECT_EQ(sent[0], postFrame(post.id, "info", kL2BookRequest));
  EXPECT_EQ(probe.calls(), 0) << "the answer has not arrived";
}

TEST_F(HlWsClient, PostActionSendsThePayloadInAnActionEnvelope)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  connect();

  client.postAction(std::string{kOrderAction}, probe.callback());

  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 1u);
  const PostFrame post = parsePost(sent[0]);
  ASSERT_TRUE(post.ok) << sent[0];
  EXPECT_EQ(post.type, "action");
  EXPECT_EQ(post.payload, kOrderAction);
  EXPECT_EQ(sent[0], postFrame(post.id, "action", kOrderAction));
  EXPECT_EQ(probe.calls(), 0);
}

TEST_F(HlWsClient, PostIdsAreUniqueAndIncreasing)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  connect();

  for (int i = 0; i < 6; ++i)
  {
    if (i % 2 == 0)
    {
      client.postInfo(std::string{kMetaRequest}, probe.callback());
    }
    else
    {
      client.postAction(std::string{kOrderAction}, probe.callback());
    }
  }
  // An answered request does not give its id back.
  client.handleMessage(infoAnswer(parsePost(_socket->sent().at(0)).id, "meta", "{}"));
  client.postInfo(std::string{kMetaRequest}, probe.callback());

  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 7u);
  uint64_t previous = 0;
  for (size_t i = 0; i < sent.size(); ++i)
  {
    const PostFrame post = parsePost(sent[i]);
    ASSERT_TRUE(post.ok) << sent[i];
    if (i > 0)
    {
      EXPECT_GT(post.id, previous) << "frame " << i;
    }
    previous = post.id;
  }
}

TEST_F(HlWsClient, InfoAnswerCompletesWithWhatTheInfoEndpointWouldAnswer)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  connect();
  client.postInfo(std::string{kL2BookRequest}, probe.callback());
  const uint64_t id = lastPostId();

  // Spaced out: the answer is read as JSON, not cut out by position.
  std::string answer = R"({ "channel": "post", "data": { "id": )";
  answer += std::to_string(id);
  answer += R"(, "response": { "type": "info", "payload": { "type": "l2Book", "data": )";
  answer += kL2BookData;
  answer += " } } } }";
  EXPECT_TRUE(_socket->fireMessage(answer));

  ASSERT_EQ(probe.calls(), 1);
  const Result<std::string> result = probe.last();
  ASSERT_TRUE(result.ok()) << result.error;
  EXPECT_EQ(minified(result.value), minified(kL2BookData));
}

TEST_F(HlWsClient, InfoAnswerDataMayBeAnArrayOrNull)
{
  WsClient& client = make();
  auto& array = keep<PostProbe>();
  auto& null = keep<PostProbe>();
  connect();

  client.postInfo(R"({"type":"openOrders","user":"0x00000000000000000000000000000000000000aa"})",
                  array.callback());
  const uint64_t arrayId = lastPostId();
  client.postInfo(R"({"type":"orderStatus","user":"0x00000000000000000000000000000000000000aa"})",
                  null.callback());
  const uint64_t nullId = lastPostId();

  const std::string orders =
      R"([{"coin":"BTC","limitPx":"97000.0","oid":77738308,"side":"B","sz":"0.01","timestamp":1741886630493}])";
  client.handleMessage(infoAnswer(arrayId, "openOrders", orders));
  client.handleMessage(infoAnswer(nullId, "orderStatus", "null"));

  ASSERT_EQ(array.calls(), 1);
  ASSERT_TRUE(array.last().ok()) << array.last().error;
  EXPECT_EQ(minified(array.last().value), minified(orders));
  ASSERT_EQ(null.calls(), 1);
  ASSERT_TRUE(null.last().ok()) << null.last().error;
  EXPECT_EQ(minified(null.last().value), "null");
}

TEST_F(HlWsClient, ActionAnswerCompletesWithTheExchangeEndpointBody)
{
  WsClient& client = make();
  auto& accepted = keep<PostProbe>();
  auto& rejected = keep<PostProbe>();
  connect();

  client.postAction(std::string{kOrderAction}, accepted.callback());
  const uint64_t acceptedId = lastPostId();
  client.postAction(std::string{kOrderAction}, rejected.callback());
  const uint64_t rejectedId = lastPostId();

  client.handleMessage(actionAnswer(acceptedId, kOrderResponse));
  // A refusal by the exchange is still the endpoint's body, not a failed
  // request.
  const std::string refusal =
      R"({"status":"err","response":"User or API Wallet 0x1234 does not exist."})";
  client.handleMessage(actionAnswer(rejectedId, refusal));

  ASSERT_EQ(accepted.calls(), 1);
  ASSERT_TRUE(accepted.last().ok()) << accepted.last().error;
  EXPECT_EQ(minified(accepted.last().value), minified(kOrderResponse));
  ASSERT_EQ(rejected.calls(), 1);
  ASSERT_TRUE(rejected.last().ok()) << rejected.last().error;
  EXPECT_EQ(minified(rejected.last().value), minified(refusal));
}

TEST_F(HlWsClient, ErrorAnswerCompletesWithAnErrorCarryingThePayload)
{
  WsClient& client = make();
  auto& info = keep<PostProbe>();
  auto& action = keep<PostProbe>();
  connect();

  client.postInfo(std::string{kMetaRequest}, info.callback());
  const uint64_t infoId = lastPostId();
  client.postAction(std::string{kOrderAction}, action.callback());
  const uint64_t actionId = lastPostId();

  client.handleMessage(errorAnswer(infoId, "429 Too Many Requests"));
  client.handleMessage(errorAnswer(actionId, "422 Failed to deserialize the JSON body"));

  ASSERT_EQ(info.calls(), 1);
  EXPECT_FALSE(info.last().ok());
  EXPECT_NE(info.last().error.find("429 Too Many Requests"), std::string::npos)
      << info.last().error;
  ASSERT_EQ(action.calls(), 1);
  EXPECT_FALSE(action.last().ok());
  EXPECT_NE(action.last().error.find("422 Failed to deserialize the JSON body"), std::string::npos)
      << action.last().error;
}

TEST_F(HlWsClient, AnswersOutOfOrderReachTheirOwnCallbacks)
{
  WsClient& client = make();
  auto& first = keep<PostProbe>();
  auto& second = keep<PostProbe>();
  auto& third = keep<PostProbe>();
  connect();

  client.postInfo(R"({"type":"l2Book","coin":"BTC"})", first.callback());
  const uint64_t firstId = lastPostId();
  client.postAction(std::string{kOrderAction}, second.callback());
  const uint64_t secondId = lastPostId();
  client.postInfo(R"({"type":"l2Book","coin":"SOL"})", third.callback());
  const uint64_t thirdId = lastPostId();

  client.handleMessage(
      infoAnswer(thirdId, "l2Book", R"({"coin":"SOL","time":3,"levels":[[],[]]})"));
  EXPECT_EQ(first.calls(), 0);
  EXPECT_EQ(second.calls(), 0);
  ASSERT_EQ(third.calls(), 1);

  client.handleMessage(
      infoAnswer(firstId, "l2Book", R"({"coin":"BTC","time":1,"levels":[[],[]]})"));
  EXPECT_EQ(second.calls(), 0);
  ASSERT_EQ(first.calls(), 1);

  client.handleMessage(actionAnswer(secondId, kOrderResponse));
  ASSERT_EQ(second.calls(), 1);

  EXPECT_EQ(minified(first.last().value), R"({"coin":"BTC","time":1,"levels":[[],[]]})");
  EXPECT_EQ(minified(second.last().value), minified(kOrderResponse));
  EXPECT_EQ(minified(third.last().value), R"({"coin":"SOL","time":3,"levels":[[],[]]})");
  EXPECT_EQ(first.calls(), 1);
  EXPECT_EQ(third.calls(), 1);
}

TEST_F(HlWsClient, AnswerWithAnUnknownIdIsIgnored)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  auto& btc = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{""}, btc.onData(), btc.onError());
  connect();
  client.postInfo(std::string{kMetaRequest}, probe.callback());
  const uint64_t id = lastPostId();
  _socket->clear();

  client.handleMessage(infoAnswer(id + 1000, "meta", R"({"universe":[]})"));
  client.handleMessage(actionAnswer(id + 1001, kOrderResponse));
  client.handleMessage(errorAnswer(id + 1002, "500 Internal Server Error"));
  client.handleMessage(R"({"channel":"post","data":{"response":{"type":"info","payload":{}}}})");
  client.handleMessage(R"({"channel":"post","data":"unexpected"})");
  client.handleMessage(R"({"channel":"post"})");

  EXPECT_EQ(probe.calls(), 0);
  EXPECT_TRUE(btc.data.empty());
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_EQ(_socket->attempts(), 0u);

  client.handleMessage(infoAnswer(id, "meta", R"({"universe":[]})"));
  ASSERT_EQ(probe.calls(), 1);
  EXPECT_TRUE(probe.last().ok());
}

TEST_F(HlWsClient, SecondAnswerForTheSameIdIsIgnored)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  connect();
  client.postInfo(std::string{kMetaRequest}, probe.callback());
  const uint64_t id = lastPostId();

  client.handleMessage(infoAnswer(id, "meta", R"({"universe":[]})"));
  client.handleMessage(infoAnswer(id, "meta", R"({"universe":[1]})"));
  client.handleMessage(errorAnswer(id, "500 Internal Server Error"));
  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  client.pollTimers(Clock::now() + 1h);

  ASSERT_EQ(probe.calls(), 1);
  ASSERT_TRUE(probe.last().ok());
  EXPECT_EQ(minified(probe.last().value), R"({"universe":[]})");
}

TEST_F(HlWsClient, PostTheVenueCannotReadFailsWithTheVenuesText)
{
  WsClientConfig config;
  config.maxInflightPosts = 2;
  config.postTimeout = 3000ms;
  WsClient& client = make(config);
  auto& valid = keep<PostProbe>();
  auto& unreadable = keep<PostProbe>();
  auto& next = keep<PostProbe>();
  connect();

  client.postInfo(std::string{kMetaRequest}, valid.callback());
  const uint64_t validId = lastPostId();
  // The unreadable request carries the other request's id deeper inside, so
  // only the echo's own top-level "id" identifies it.
  client.postInfo(R"({"type":"nope","id":)" + std::to_string(validId) + "}", unreadable.callback());
  const std::string unreadableFrame = _socket->sent().back();
  const uint64_t unreadableId = lastPostId();
  ASSERT_NE(unreadableId, validId);

  // Refusals that are not about a post in flight change nothing.
  client.handleMessage(venueRefusal(kSubscribeTradesBtc));
  client.handleMessage(venueRefusal(postFrame(unreadableId + 1000, "info", R"({"type":"nope"})")));
  client.handleMessage(R"({"channel":"error","data":"something else went wrong"})");
  EXPECT_EQ(valid.calls(), 0);
  EXPECT_EQ(unreadable.calls(), 0);

  client.handleMessage(venueRefusal(unreadableFrame));
  ASSERT_EQ(unreadable.calls(), 1)
      << "the refusal answers the post; it does not wait for a timeout";
  EXPECT_FALSE(unreadable.last().ok());
  EXPECT_NE(unreadable.last().error.find("Error parsing JSON into valid websocket request"),
            std::string::npos)
      << unreadable.last().error;
  EXPECT_EQ(valid.calls(), 0) << "the id nested in the refused request is not the request's id";

  // The slot is free again, and nothing completes the refused post twice.
  _socket->clear();
  client.postInfo(std::string{kMetaRequest}, next.callback());
  EXPECT_EQ(next.calls(), 0);
  ASSERT_EQ(_socket->sent().size(), 1u);
  client.handleMessage(venueRefusal(unreadableFrame));
  client.handleMessage(infoAnswer(unreadableId, "meta", "{}"));
  client.pollTimers(Clock::now() + 1h);
  EXPECT_EQ(unreadable.calls(), 1);
  EXPECT_EQ(valid.calls(), 1);
  EXPECT_TRUE(saysTimedOut(valid.last().error)) << valid.last().error;
}

TEST_F(HlWsClient, TransportReportsAPostTheVenueCannotReadThroughOnError)
{
  WsClient& client = make();
  auto& probe = keep<TransportProbe>();
  connect();
  const std::shared_ptr<ITransport> transport = client.postTransport();
  ASSERT_NE(transport, nullptr);

  transport->post("https://api.hyperliquid.xyz/info", R"({"type":"nope"})", {}, probe.onSuccess(),
                  probe.onError());
  ASSERT_EQ(_socket->sent().size(), 1u);
  client.handleMessage(venueRefusal(_socket->sent().back()));

  EXPECT_TRUE(probe.bodies.empty());
  ASSERT_EQ(probe.errors.size(), 1u);
  EXPECT_NE(probe.errors[0].find("Error parsing JSON into valid websocket request"),
            std::string::npos)
      << probe.errors[0];
}

TEST_F(HlWsClient, PostWhileDisconnectedFailsAtOnceAndSendsNothing)
{
  WsClient& client = make();
  auto& beforeStart = keep<PostProbe>();
  auto& beforeOpen = keep<PostProbe>();
  auto& afterClose = keep<PostProbe>();
  auto& action = keep<PostProbe>();

  client.postInfo(std::string{kMetaRequest}, beforeStart.callback());
  ASSERT_EQ(beforeStart.calls(), 1) << "the failure is reported before postInfo returns";
  EXPECT_FALSE(beforeStart.last().ok());
  EXPECT_FALSE(beforeStart.last().error.empty());

  client.start();
  client.postInfo(std::string{kMetaRequest}, beforeOpen.callback());
  ASSERT_EQ(beforeOpen.calls(), 1);
  EXPECT_FALSE(beforeOpen.last().ok());

  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  client.postInfo(std::string{kMetaRequest}, afterClose.callback());
  client.postAction(std::string{kOrderAction}, action.callback());
  ASSERT_EQ(afterClose.calls(), 1);
  EXPECT_FALSE(afterClose.last().ok());
  ASSERT_EQ(action.calls(), 1);
  EXPECT_FALSE(action.last().ok());

  EXPECT_EQ(_socket->attempts(), 0u);

  // None of them is left waiting for the next connection.
  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_EQ(_socket->attempts(), 0u);
  EXPECT_EQ(beforeStart.calls(), 1);
  EXPECT_EQ(beforeOpen.calls(), 1);
  EXPECT_EQ(afterClose.calls(), 1);
  EXPECT_EQ(action.calls(), 1);
}

TEST_F(HlWsClient, PostWhoseSendFailsIsFailedAtOnce)
{
  WsClientConfig config;
  config.maxInflightPosts = 1;
  WsClient& client = make(config);
  auto& failed = keep<PostProbe>();
  auto& next = keep<PostProbe>();
  connect();

  _socket->failSend(true);
  client.postInfo(std::string{kMetaRequest}, failed.callback());
  ASSERT_EQ(failed.calls(), 1) << "the failure is reported before postInfo returns";
  EXPECT_FALSE(failed.last().ok());
  EXPECT_FALSE(failed.last().error.empty());
  EXPECT_TRUE(_socket->sent().empty());

  // The request that was never sent does not hold a slot, and no late event
  // completes it a second time.
  _socket->failSend(false);
  client.postInfo(std::string{kMetaRequest}, next.callback());
  ASSERT_EQ(_socket->sent().size(), 1u);
  EXPECT_EQ(next.calls(), 0);

  const Frames refused = _socket->refused();
  if (!refused.empty())
  {
    const PostFrame lost = parsePost(refused.back());
    if (lost.ok)
    {
      client.handleMessage(infoAnswer(lost.id, "meta", "{}"));
    }
  }
  client.pollTimers(Clock::now() + 1h);
  EXPECT_EQ(failed.calls(), 1);

  EXPECT_EQ(next.calls(), 1) << "an hour without an answer is past postTimeout";
}

TEST_F(HlWsClient, PendingPostTimesOutAfterPostTimeout)
{
  WsClientConfig config;
  config.postTimeout = 3000ms;
  WsClient& client = make(config);
  auto& slow = keep<PostProbe>();
  connect();
  _socket->clear();

  const Clock::time_point before = Clock::now();
  client.postInfo(std::string{kMetaRequest}, slow.callback());
  const Clock::time_point after = Clock::now();
  const uint64_t id = lastPostId();

  client.pollTimers(before + 1000ms);
  client.pollTimers(before + 2999ms);
  EXPECT_EQ(slow.calls(), 0);

  client.pollTimers(after + 3001ms);
  ASSERT_EQ(slow.calls(), 1);
  EXPECT_FALSE(slow.last().ok());
  EXPECT_TRUE(saysTimedOut(slow.last().error)) << slow.last().error;

  // The late answer finds nobody waiting.
  client.handleMessage(infoAnswer(id, "meta", R"({"universe":[]})"));
  client.pollTimers(after + 6002ms);
  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  EXPECT_EQ(slow.calls(), 1);
  EXPECT_FALSE(slow.last().ok());
  EXPECT_EQ(_socket->sent().size(), 1u) << "a timeout sends nothing";
}

TEST_F(HlWsClient, OnlyOverduePostsTimeOut)
{
  WsClient& client = make();
  auto& old = keep<PostProbe>();
  auto& recent = keep<PostProbe>();
  connect();

  client.postInfo(std::string{kMetaRequest}, old.callback());
  const Clock::time_point oldPosted = Clock::now();
  const uint64_t oldId = lastPostId();
  std::this_thread::sleep_for(60ms);
  client.postInfo(std::string{kMetaRequest}, recent.callback());
  const uint64_t recentId = lastPostId();

  // Past the default 10 s for the first post, at least 59 ms short of it for
  // the second.
  client.pollTimers(oldPosted + 10001ms);
  ASSERT_EQ(old.calls(), 1);
  EXPECT_TRUE(saysTimedOut(old.last().error)) << old.last().error;
  EXPECT_EQ(recent.calls(), 0);

  client.handleMessage(infoAnswer(recentId, "meta", R"({"universe":[]})"));
  client.handleMessage(infoAnswer(oldId, "meta", R"({"universe":[]})"));
  ASSERT_EQ(recent.calls(), 1);
  EXPECT_TRUE(recent.last().ok());
  EXPECT_EQ(old.calls(), 1);
}

TEST_F(HlWsClient, AnsweredPostDoesNotTimeOut)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  connect();
  client.postInfo(std::string{kMetaRequest}, probe.callback());
  client.handleMessage(infoAnswer(lastPostId(), "meta", R"({"universe":[]})"));
  ASSERT_EQ(probe.calls(), 1);

  client.pollTimers(Clock::now() + 1h);
  EXPECT_EQ(probe.calls(), 1);
  EXPECT_TRUE(probe.last().ok());
}

TEST_F(HlWsClient, CloseFailsEveryPendingPost)
{
  WsClient& client = make();
  auto& first = keep<PostProbe>();
  auto& second = keep<PostProbe>();
  auto& third = keep<PostProbe>();
  auto& later = keep<PostProbe>();
  connect();

  client.postInfo(std::string{kMetaRequest}, first.callback());
  const uint64_t firstId = lastPostId();
  client.postAction(std::string{kOrderAction}, second.callback());
  client.postInfo(std::string{kL2BookRequest}, third.callback());
  const uint64_t thirdId = lastPostId();

  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));

  for (PostProbe* probe : {&first, &second, &third})
  {
    ASSERT_EQ(probe->calls(), 1);
    EXPECT_FALSE(probe->last().ok());
    EXPECT_FALSE(probe->last().error.empty());
  }

  // A request is not replayed on the next connection: an order sent twice is
  // two orders.
  _socket->clear();
  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_EQ(_socket->attempts(), 0u);
  client.handleMessage(infoAnswer(firstId, "meta", R"({"universe":[]})"));
  client.pollTimers(Clock::now() + 11000ms);
  EXPECT_EQ(first.calls(), 1);
  EXPECT_EQ(second.calls(), 1);
  EXPECT_EQ(third.calls(), 1);

  client.postInfo(std::string{kMetaRequest}, later.callback());
  const uint64_t laterId = lastPostId();
  EXPECT_GT(laterId, thirdId);
  client.handleMessage(infoAnswer(laterId, "meta", R"({"universe":[]})"));
  ASSERT_EQ(later.calls(), 1);
  EXPECT_TRUE(later.last().ok());
}

TEST_F(HlWsClient, PostBeyondTheInflightLimitIsRefusedLocally)
{
  WsClientConfig config;
  config.maxInflightPosts = 3;
  WsClient& client = make(config);
  std::vector<PostProbe*> probes;
  for (int i = 0; i < 7; ++i)
  {
    probes.push_back(&keep<PostProbe>());
  }
  connect();

  std::vector<uint64_t> ids;
  for (int i = 0; i < 3; ++i)
  {
    client.postInfo(std::string{kMetaRequest}, probes[i]->callback());
    ids.push_back(lastPostId());
  }
  ASSERT_EQ(_socket->sent().size(), 3u);

  client.postInfo(std::string{kMetaRequest}, probes[3]->callback());
  ASSERT_EQ(probes[3]->calls(), 1) << "the refusal is reported before postInfo returns";
  EXPECT_FALSE(probes[3]->last().ok());
  EXPECT_FALSE(probes[3]->last().error.empty());
  client.postAction(std::string{kOrderAction}, probes[4]->callback());
  ASSERT_EQ(probes[4]->calls(), 1);
  EXPECT_FALSE(probes[4]->last().ok());
  EXPECT_EQ(_socket->attempts(), 3u);
  for (int i = 0; i < 3; ++i)
  {
    EXPECT_EQ(probes[i]->calls(), 0);
  }

  client.handleMessage(infoAnswer(ids[1], "meta", R"({"universe":[]})"));
  ASSERT_EQ(probes[1]->calls(), 1);

  client.postAction(std::string{kOrderAction}, probes[5]->callback());
  EXPECT_EQ(probes[5]->calls(), 0);
  ASSERT_EQ(_socket->sent().size(), 4u);
  EXPECT_TRUE(parsePost(_socket->sent().back()).ok);

  client.postInfo(std::string{kMetaRequest}, probes[6]->callback());
  ASSERT_EQ(probes[6]->calls(), 1);
  EXPECT_FALSE(probes[6]->last().ok());
  EXPECT_EQ(_socket->attempts(), 4u);
}

TEST_F(HlWsClient, FailedPostsGiveTheirSlotsBack)
{
  WsClientConfig config;
  config.maxInflightPosts = 2;
  config.postTimeout = 3000ms;
  WsClient& client = make(config);
  connect();

  auto& timedOut1 = keep<PostProbe>();
  auto& timedOut2 = keep<PostProbe>();
  client.postInfo(std::string{kMetaRequest}, timedOut1.callback());
  client.postInfo(std::string{kMetaRequest}, timedOut2.callback());
  client.pollTimers(Clock::now() + 3001ms);
  ASSERT_EQ(timedOut1.calls(), 1);
  ASSERT_EQ(timedOut2.calls(), 1);

  auto& errored = keep<PostProbe>();
  auto& closed = keep<PostProbe>();
  _socket->clear();
  client.postInfo(std::string{kMetaRequest}, errored.callback());
  const uint64_t erroredId = lastPostId();
  client.postInfo(std::string{kMetaRequest}, closed.callback());
  EXPECT_EQ(_socket->sent().size(), 2u) << "timed out requests still hold slots";
  EXPECT_EQ(errored.calls(), 0);
  EXPECT_EQ(closed.calls(), 0);

  client.handleMessage(errorAnswer(erroredId, "429 Too Many Requests"));
  ASSERT_EQ(errored.calls(), 1);
  reconnect();
  ASSERT_EQ(closed.calls(), 1);

  auto& a = keep<PostProbe>();
  auto& b = keep<PostProbe>();
  _socket->clear();
  client.postInfo(std::string{kMetaRequest}, a.callback());
  client.postInfo(std::string{kMetaRequest}, b.callback());
  EXPECT_EQ(_socket->sent().size(), 2u) << "failed requests still hold slots";
  EXPECT_EQ(a.calls(), 0);
  EXPECT_EQ(b.calls(), 0);
}

TEST_F(HlWsClient, TransportSendsAnInfoUrlAsAnInfoPost)
{
  WsClient& client = make();
  auto& probe = keep<TransportProbe>();
  connect();
  const std::shared_ptr<ITransport> transport = client.postTransport();
  ASSERT_NE(transport, nullptr);

  {
    // The transport is handed views: it must not keep them past the call.
    std::string url = "https://api.hyperliquid.xyz/info";
    std::string body{kL2BookRequest};
    transport->post(url, body, {{"Content-Type", "application/json"}}, probe.onSuccess(),
                    probe.onError());
    url.assign(url.size(), 'x');
    body.assign(body.size(), 'x');
  }

  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 1u);
  const PostFrame post = parsePost(sent[0]);
  ASSERT_TRUE(post.ok) << sent[0];
  EXPECT_EQ(sent[0], postFrame(post.id, "info", kL2BookRequest));
  EXPECT_TRUE(probe.bodies.empty());
  EXPECT_TRUE(probe.errors.empty());

  client.handleMessage(infoAnswer(post.id, "l2Book", kL2BookData));
  ASSERT_EQ(probe.bodies.size(), 1u);
  EXPECT_EQ(minified(probe.bodies[0]), minified(kL2BookData));
  EXPECT_TRUE(probe.errors.empty());
}

TEST_F(HlWsClient, TransportSendsAnExchangeUrlAsAnActionPost)
{
  WsClient& client = make();
  auto& probe = keep<TransportProbe>();
  connect();
  const std::shared_ptr<ITransport> transport = client.postTransport();
  ASSERT_NE(transport, nullptr);

  transport->post("https://api.hyperliquid-testnet.xyz/exchange", kOrderAction,
                  {{"Content-Type", "application/json"}}, probe.onSuccess(), probe.onError());

  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 1u);
  const PostFrame post = parsePost(sent[0]);
  ASSERT_TRUE(post.ok) << sent[0];
  EXPECT_EQ(sent[0], postFrame(post.id, "action", kOrderAction));

  client.handleMessage(actionAnswer(post.id, kOrderResponse));
  ASSERT_EQ(probe.bodies.size(), 1u);
  EXPECT_EQ(minified(probe.bodies[0]), minified(kOrderResponse));
  EXPECT_TRUE(probe.errors.empty());
}

TEST_F(HlWsClient, TransportRefusesAnyOtherUrl)
{
  WsClient& client = make();
  connect();
  const std::shared_ptr<ITransport> transport = client.postTransport();
  ASSERT_NE(transport, nullptr);

  for (std::string_view url :
       {"https://api.hyperliquid.xyz/explorer", "https://api.hyperliquid.xyz/info/",
        "https://api.hyperliquid.xyz/exchange?x=1", "https://api.hyperliquid.xyz/myinfo",
        "https://api.hyperliquid.xyz/preexchange", "https://api.hyperliquid.xyz", ""})
  {
    auto& probe = keep<TransportProbe>();
    transport->post(url, kMetaRequest, {}, probe.onSuccess(), probe.onError());
    EXPECT_EQ(probe.errors.size(), 1u) << url;
    EXPECT_TRUE(probe.bodies.empty()) << url;
  }
  EXPECT_EQ(_socket->attempts(), 0u);
}

TEST_F(HlWsClient, TransportReportsAFailureThroughOnErrorOnly)
{
  WsClientConfig config;
  config.postTimeout = 3000ms;
  WsClient& client = make(config);
  const std::shared_ptr<ITransport> transport = client.postTransport();
  ASSERT_NE(transport, nullptr);

  auto& disconnected = keep<TransportProbe>();
  transport->post("https://api.hyperliquid.xyz/info", kMetaRequest, {}, disconnected.onSuccess(),
                  disconnected.onError());
  ASSERT_EQ(disconnected.errors.size(), 1u);
  EXPECT_FALSE(disconnected.errors[0].empty());
  EXPECT_TRUE(disconnected.bodies.empty());
  EXPECT_EQ(_socket->attempts(), 0u);

  connect();

  auto& refusedByVenue = keep<TransportProbe>();
  transport->post("https://api.hyperliquid.xyz/exchange", kOrderAction, {},
                  refusedByVenue.onSuccess(), refusedByVenue.onError());
  client.handleMessage(errorAnswer(lastPostId(), "429 Too Many Requests"));
  ASSERT_EQ(refusedByVenue.errors.size(), 1u);
  EXPECT_NE(refusedByVenue.errors[0].find("429 Too Many Requests"), std::string::npos)
      << refusedByVenue.errors[0];
  EXPECT_TRUE(refusedByVenue.bodies.empty());

  auto& timedOut = keep<TransportProbe>();
  transport->post("https://api.hyperliquid.xyz/info", kMetaRequest, {}, timedOut.onSuccess(),
                  timedOut.onError());
  const uint64_t timedOutId = lastPostId();
  client.pollTimers(Clock::now() + 3001ms);
  ASSERT_EQ(timedOut.errors.size(), 1u);
  EXPECT_TRUE(saysTimedOut(timedOut.errors[0])) << timedOut.errors[0];
  client.handleMessage(infoAnswer(timedOutId, "meta", "{}"));
  EXPECT_TRUE(timedOut.bodies.empty());
  EXPECT_EQ(timedOut.errors.size(), 1u);

  auto& closed = keep<TransportProbe>();
  transport->post("https://api.hyperliquid.xyz/info", kMetaRequest, {}, closed.onSuccess(),
                  closed.onError());
  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  ASSERT_EQ(closed.errors.size(), 1u);
  EXPECT_FALSE(closed.errors[0].empty());
  EXPECT_TRUE(closed.bodies.empty());

  _socket->failSend(true);
  EXPECT_TRUE(_socket->fireOpen());
  auto& notSent = keep<TransportProbe>();
  transport->post("https://api.hyperliquid.xyz/info", kMetaRequest, {}, notSent.onSuccess(),
                  notSent.onError());
  EXPECT_EQ(notSent.errors.size(), 1u);
  EXPECT_TRUE(notSent.bodies.empty());
}

TEST_F(HlWsClient, TransportReportsAnErrorOnceTheClientIsGone)
{
  WsClient& client = make();
  auto& pending = keep<TransportProbe>();
  auto& late = keep<TransportProbe>();
  connect();
  std::shared_ptr<ITransport> transport = client.postTransport();
  ASSERT_NE(transport, nullptr);
  transport->post("https://api.hyperliquid.xyz/info", kMetaRequest, {}, pending.onSuccess(),
                  pending.onError());
  _socket->clear();

  destroyClient();
  EXPECT_TRUE(pending.bodies.empty());
  EXPECT_LE(pending.errors.size(), 1u);

  transport->post("https://api.hyperliquid.xyz/info", kMetaRequest, {}, late.onSuccess(),
                  late.onError());
  transport->post("https://api.hyperliquid.xyz/exchange", kOrderAction, {}, late.onSuccess(),
                  late.onError());
  EXPECT_EQ(late.errors.size(), 2u);
  EXPECT_TRUE(late.bodies.empty());
  EXPECT_EQ(_socket->attempts(), 0u);

  transport.reset();
}

TEST_F(HlWsClient, InfoClientRunsOverTheTransport)
{
  WsClient& client = make();
  auto& answered = keep<PostProbe>();
  auto& failed = keep<PostProbe>();
  connect();
  InfoClient info{client.postTransport(), kMainnetApiUrl};

  info.sendRaw(std::string{kL2BookRequest}, answered.callback());
  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 1u);
  const PostFrame post = parsePost(sent[0]);
  ASSERT_TRUE(post.ok) << sent[0];
  EXPECT_EQ(post.type, "info");
  EXPECT_EQ(post.payload, kL2BookRequest);

  client.handleMessage(infoAnswer(post.id, "l2Book", kL2BookData));
  ASSERT_EQ(answered.calls(), 1);
  ASSERT_TRUE(answered.last().ok()) << answered.last().error;
  EXPECT_EQ(minified(answered.last().value), minified(kL2BookData));

  info.sendRaw(std::string{kMetaRequest}, failed.callback());
  client.handleMessage(errorAnswer(lastPostId(), "429 Too Many Requests"));
  ASSERT_EQ(failed.calls(), 1);
  EXPECT_FALSE(failed.last().ok());
  EXPECT_NE(failed.last().error.find("429 Too Many Requests"), std::string::npos)
      << failed.last().error;
}

TEST_F(HlWsClient, OnConnectedFiresAfterTheSubscriptionsWereSent)
{
  WsClient& client = make();
  auto& seenAtConnect = keep<std::vector<Frames>>();
  auto& connectedInside = keep<std::vector<bool>>();
  client.onConnected(
      [this, &client, &seenAtConnect, &connectedInside]
      {
        seenAtConnect.push_back(_socket->sent());
        connectedInside.push_back(client.connected());
      });
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  client.subscribe(CandleSub{"ETH", "1m"}, ignore<Candle>());

  client.start();
  EXPECT_TRUE(seenAtConnect.empty());
  EXPECT_TRUE(_socket->fireOpen());

  ASSERT_EQ(seenAtConnect.size(), 1u);
  EXPECT_EQ(seenAtConnect[0], frames({kSubscribeTradesBtc, kSubscribeCandleEth1m}));

  _socket->clear();
  reconnect();
  ASSERT_EQ(seenAtConnect.size(), 2u);
  EXPECT_EQ(seenAtConnect[1], frames({kSubscribeTradesBtc, kSubscribeCandleEth1m}));
  EXPECT_EQ(connectedInside, (std::vector<bool>{true, true}));
}

TEST_F(HlWsClient, OnDisconnectedGetsTheCodeAndTheReason)
{
  WsClient& client = make();
  auto& closes = keep<std::vector<std::pair<int, std::string>>>();
  auto& connectedInside = keep<std::vector<bool>>();
  client.onDisconnected(
      [&client, &closes, &connectedInside](int code, std::string_view reason)
      {
        closes.emplace_back(code, std::string{reason});
        connectedInside.push_back(client.connected());
      });
  connect();
  EXPECT_TRUE(closes.empty());

  {
    // The reason is a view valid only during the socket's callback.
    std::string reason = "abnormal closure";
    EXPECT_TRUE(_socket->fireClose(1006, reason));
    reason.assign(reason.size(), 'x');
  }
  ASSERT_EQ(closes.size(), 1u);
  EXPECT_EQ(closes[0].first, 1006);
  EXPECT_EQ(closes[0].second, "abnormal closure");

  EXPECT_TRUE(_socket->fireOpen());
  client.handleClose(1001, "going away");
  ASSERT_EQ(closes.size(), 2u);
  EXPECT_EQ(closes[1].first, 1001);
  EXPECT_EQ(closes[1].second, "going away");
  EXPECT_EQ(connectedInside, (std::vector<bool>{false, false}));
}

TEST_F(HlWsClient, ConnectedFollowsOpenAndClose)
{
  WsClient& client = make();
  EXPECT_FALSE(client.connected());
  client.start();
  EXPECT_FALSE(client.connected());
  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_TRUE(client.connected());
  EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
  EXPECT_FALSE(client.connected());
  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_TRUE(client.connected());
  client.stop();
  EXPECT_FALSE(client.connected());
}

TEST_F(HlWsClient, StopFailsPendingPostsAndSilencesTheHandlers)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& info = keep<PostProbe>();
  auto& action = keep<PostProbe>();
  auto& afterStop = keep<PostProbe>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  connect();
  client.postInfo(std::string{kMetaRequest}, info.callback());
  const uint64_t infoId = lastPostId();
  client.postAction(std::string{kOrderAction}, action.callback());
  _socket->clear();

  client.stop();

  EXPECT_GE(_socket->stopCalls(), 1);
  EXPECT_FALSE(client.connected());
  ASSERT_EQ(info.calls(), 1);
  EXPECT_FALSE(info.last().ok());
  EXPECT_FALSE(info.last().error.empty());
  ASSERT_EQ(action.calls(), 1);
  EXPECT_FALSE(action.last().ok());

  client.handleMessage(tradesFrame("BTC", 1));
  client.handleMessage(R"({"channel":"trades","data":{"coin":"BTC"}})");
  client.handleMessage(infoAnswer(infoId, "meta", R"({"universe":[]})"));
  EXPECT_TRUE(btc.data.empty());
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_EQ(info.calls(), 1);
  EXPECT_FALSE(info.last().ok());

  client.postInfo(std::string{kMetaRequest}, afterStop.callback());
  ASSERT_EQ(afterStop.calls(), 1);
  EXPECT_FALSE(afterStop.last().ok());
  client.pollTimers(Clock::now() + 1h);
  EXPECT_EQ(_socket->attempts(), 0u) << "a stopped client sends no post and no ping";
  EXPECT_EQ(info.calls(), 1);
  EXPECT_EQ(action.calls(), 1);
}

TEST_F(HlWsClient, StopIsSafeBeforeStartAndWhenRepeated)
{
  WsClient& client = make();
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  client.stop();
  EXPECT_FALSE(client.connected());
  EXPECT_EQ(_socket->attempts(), 0u);

  connect();
  client.stop();
  client.stop();
  EXPECT_FALSE(client.connected());
}

TEST_F(HlWsClient, StopCompletesEachPostOnceWhenTheSocketReportsTheCloseWhileStopping)
{
  WsClient& client = make();
  auto& closes = keep<std::atomic<int>>(0);
  auto& first = keep<PostProbe>();
  auto& second = keep<PostProbe>();
  client.onDisconnected(
      [&closes](int, std::string_view)
      {
        closes.fetch_add(1);
      });
  connect();
  client.postInfo(std::string{kMetaRequest}, first.callback());
  client.postAction(std::string{kOrderAction}, second.callback());

  _socket->closeOnStop(true);
  client.stop();

  EXPECT_EQ(first.calls(), 1);
  EXPECT_FALSE(first.last().ok());
  EXPECT_EQ(second.calls(), 1);
  EXPECT_FALSE(second.last().ok());
  EXPECT_LE(closes.load(), 1);
  EXPECT_FALSE(client.connected());
}

TEST_F(HlWsClient, StopFromInsideAHandlerReturns)
{
  WsClient& client = make();
  auto& calls = keep<int>(0);
  auto& returned = keep<bool>(false);
  auto& other = keep<Inbox<Candle>>();
  auto& pending = keep<PostProbe>();
  client.subscribe(TradesSub{"BTC"},
                   [&client, &calls, &returned](const TradeBatch&)
                   {
                     ++calls;
                     client.stop();
                     returned = true;
                   });
  client.subscribe(CandleSub{"BTC", "1m"}, other.onData());
  connect();
  client.postInfo(std::string{kMetaRequest}, pending.callback());

  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 1)));
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(returned);

  client.handleMessage(tradesFrame("BTC", 2));
  client.handleMessage(candleFrame("BTC", "1m", 3));
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(other.data.empty());

  // The stop was only requested inside the handler; whichever thread carries
  // it out, the post in flight is failed by it.
  ASSERT_TRUE(pending.waitForCalls(1, 5000ms));
  EXPECT_FALSE(pending.last().ok());
  EXPECT_EQ(pending.calls(), 1);
}

TEST_F(HlWsClient, StopFromAnotherThreadWaitsForTheRunningHandler)
{
  WsClient& client = make();
  auto& entered = keep<Gate>();
  auto& release = keep<Gate>();
  auto& handlerDone = keep<std::atomic<bool>>(false);
  auto& stopReturned = keep<std::atomic<bool>>(false);
  auto& stopSawHandlerDone = keep<std::atomic<bool>>(false);
  client.subscribe(TradesSub{"BTC"},
                   [&entered, &release, &handlerDone](const TradeBatch&)
                   {
                     entered.open();
                     release.wait();
                     handlerDone.store(true);
                   });
  connect();

  std::thread delivery(
      [this]
      {
        _socket->fireMessage(tradesFrame("BTC", 1));
      });
  entered.wait();
  std::thread stopper(
      [&client, &handlerDone, &stopReturned, &stopSawHandlerDone]
      {
        client.stop();
        stopSawHandlerDone.store(handlerDone.load());
        stopReturned.store(true);
      });

  std::this_thread::sleep_for(150ms);
  EXPECT_FALSE(stopReturned.load()) << "stop() returned while a handler was still running";
  release.open();
  stopper.join();
  delivery.join();

  EXPECT_TRUE(stopReturned.load());
  EXPECT_TRUE(stopSawHandlerDone.load());
}

// A handler that waits for the stopping thread is let go by a listener.
TEST_F(HlWsClient, StopListenersRunBeforeStopWaitsForTheRunningHandler)
{
  struct Signal
  {
    std::mutex mutex;
    std::condition_variable cv;
    bool raised{false};
    bool sawStopping{false};
    std::thread::id thread;
  };
  WsClient& client = make();
  auto& entered = keep<Gate>();
  auto& signal = keep<Signal>();
  auto& handlerWasLetGo = keep<std::atomic<bool>>(false);
  client.subscribe(TradesSub{"BTC"},
                   [&entered, &signal, &handlerWasLetGo](const TradeBatch&)
                   {
                     entered.open();
                     std::unique_lock<std::mutex> lock(signal.mutex);
                     handlerWasLetGo.store(signal.cv.wait_for(lock, 10s,
                                                              [&]
                                                              {
                                                                return signal.raised;
                                                              }));
                   });
  const uint64_t id = client.addStopListener(
      [&client, &signal]
      {
        {
          std::lock_guard<std::mutex> lock(signal.mutex);
          signal.raised = true;
          signal.sawStopping = client.stopping();
          signal.thread = std::this_thread::get_id();
        }
        signal.cv.notify_all();
      });
  EXPECT_NE(id, 0u);
  connect();
  EXPECT_FALSE(client.stopping());

  std::thread delivery(
      [this]
      {
        _socket->fireMessage(tradesFrame("BTC", 1));
      });
  entered.wait();
  const auto before = std::chrono::steady_clock::now();
  client.stop();
  const auto took = std::chrono::steady_clock::now() - before;
  delivery.join();

  EXPECT_TRUE(handlerWasLetGo.load());
  EXPECT_LT(took, 5s) << "stop() waited for the handler before running its listeners";
  EXPECT_TRUE(signal.sawStopping);
  EXPECT_EQ(signal.thread, std::this_thread::get_id());
  EXPECT_TRUE(client.stopping());
  connect();
  EXPECT_FALSE(client.stopping()) << "stopping() lasts until the next start()";
}

TEST_F(HlWsClient, ARemovedStopListenerDoesNotRun)
{
  WsClient& client = make();
  auto& calls = keep<std::vector<int>>();
  const uint64_t first = client.addStopListener(
      [&calls]
      {
        calls.push_back(1);
      });
  const uint64_t second = client.addStopListener(
      [&calls]
      {
        calls.push_back(2);
      });
  EXPECT_NE(first, 0u);
  EXPECT_NE(second, 0u);
  EXPECT_NE(first, second);
  connect();
  client.stop();
  EXPECT_EQ(calls.size(), 2u);

  client.removeStopListener(first);
  client.removeStopListener(first);
  client.removeStopListener(0);
  calls.clear();
  connect();
  client.stop();
  EXPECT_EQ(calls, (std::vector<int>{2}));
}

TEST_F(HlWsClient, DestroyingTheClientWithLiveSubscriptionsIsSafe)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& user = keep<Inbox<UserEvent>>();
  auto& raw = keep<int>(0);
  auto& pending = keep<PostProbe>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  client.subscribe(UserEventsSub{std::string{kUser}}, user.onData(), user.onError());
  client.subscribeRaw(R"({"type":"allMids"})", "allMids", "", {},
                      [&raw](simdjson::dom::element)
                      {
                        ++raw;
                      });
  connect();
  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 1)));
  client.postInfo(std::string{kMetaRequest}, pending.callback());
  ASSERT_EQ(btc.data.size(), 2u);

  destroyClient();

  EXPECT_FALSE(_socket->fireMessage(tradesFrame("BTC", 2)));
  EXPECT_FALSE(_socket->fireClose(1006, "abnormal closure"));
  EXPECT_EQ(btc.data.size(), 2u);
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_TRUE(user.data.empty());
  EXPECT_EQ(raw, 0);
  EXPECT_LE(pending.calls(), 1);
  if (pending.calls() == 1)
  {
    EXPECT_FALSE(pending.last().ok());
  }
}

TEST_F(HlWsClient, DestroyingAClientThatNeverStartedOrWasStoppedIsSafe)
{
  {
    WsClient& client = make();
    client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
    client.subscribe(FastCtxsSub{}, ignore<AssetCtxs>());
    destroyClient();
  }
  {
    WsClient& client = make();
    client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
    connect();
    client.stop();
    destroyClient();
  }
  EXPECT_FALSE(_socket->fireOpen());
}

TEST_F(HlWsClient, SubscribingFromInsideADataHandlerWorks)
{
  WsClient& client = make();
  auto& candles = keep<Inbox<Candle>>();
  auto& nested = keep<SubscriptionId>(0);
  auto& calls = keep<int>(0);
  client.subscribe(TradesSub{"BTC"},
                   [&client, &candles, &nested, &calls](const TradeBatch&)
                   {
                     ++calls;
                     if (nested == 0)
                     {
                       nested = client.subscribe(CandleSub{"BTC", "1m"}, candles.onData());
                     }
                   });
  connect();
  _socket->clear();

  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 1)));

  EXPECT_EQ(calls, 1);
  EXPECT_NE(nested, 0u);
  EXPECT_EQ(client.subscriptionCount(), 2u);
  EXPECT_EQ(_socket->sent(),
            Frames{subscribeFrame(R"({"type":"candle","coin":"BTC","interval":"1m"})")});

  EXPECT_TRUE(_socket->fireMessage(candleFrame("BTC", "1m", 5)));
  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 2)));
  ASSERT_EQ(candles.data.size(), 1u);
  EXPECT_EQ(candles.data[0].t, 5);
  EXPECT_EQ(calls, 2);
}

TEST_F(HlWsClient, PostingFromInsideADataHandlerWorks)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  client.subscribe(TradesSub{"BTC"},
                   [&client, &probe](const TradeBatch&)
                   {
                     client.postInfo(std::string{kL2BookRequest}, probe.callback());
                   });
  connect();
  _socket->clear();

  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 1)));

  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 1u);
  const PostFrame post = parsePost(sent[0]);
  ASSERT_TRUE(post.ok) << sent[0];
  EXPECT_EQ(sent[0], postFrame(post.id, "info", kL2BookRequest));
  EXPECT_EQ(probe.calls(), 0);

  EXPECT_TRUE(_socket->fireMessage(infoAnswer(post.id, "l2Book", kL2BookData)));
  ASSERT_EQ(probe.calls(), 1);
  ASSERT_TRUE(probe.last().ok()) << probe.last().error;
  EXPECT_EQ(minified(probe.last().value), minified(kL2BookData));
}

TEST_F(HlWsClient, PostingAndSubscribingFromInsideAPostCallbackWorks)
{
  WsClient& client = make();
  auto& second = keep<PostProbe>();
  auto& btc = keep<Inbox<TradeBatch>>();
  auto& firstCalls = keep<int>(0);
  connect();

  client.postInfo(std::string{kMetaRequest},
                  [&client, &second, &btc, &firstCalls](Result<std::string> r)
                  {
                    ++firstCalls;
                    EXPECT_TRUE(r.ok()) << r.error;
                    client.postAction(std::string{kOrderAction}, second.callback());
                    client.subscribe(TradesSub{"BTC"}, btc.onData());
                  });
  const uint64_t firstId = lastPostId();
  _socket->clear();

  EXPECT_TRUE(_socket->fireMessage(infoAnswer(firstId, "meta", R"({"universe":[]})")));

  EXPECT_EQ(firstCalls, 1);
  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 2u);
  const PostFrame post = parsePost(sent[0]);
  ASSERT_TRUE(post.ok) << sent[0];
  EXPECT_EQ(post.type, "action");
  EXPECT_GT(post.id, firstId);
  EXPECT_EQ(sent[1], kSubscribeTradesBtc);

  EXPECT_TRUE(_socket->fireMessage(actionAnswer(post.id, kOrderResponse)));
  EXPECT_TRUE(_socket->fireMessage(tradesFrame("BTC", 1)));
  ASSERT_EQ(second.calls(), 1);
  EXPECT_TRUE(second.last().ok());
  EXPECT_EQ(btc.data.size(), 1u);
  EXPECT_EQ(firstCalls, 1);
}

TEST_F(HlWsClient, PostingFromInsideOnConnectedWorks)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  client.onConnected(
      [&client, &probe]
      {
        client.postInfo(std::string{kMetaRequest}, probe.callback());
      });
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  connect();

  const Frames sent = _socket->sent();
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent[0], kSubscribeTradesBtc);
  const PostFrame post = parsePost(sent[1]);
  ASSERT_TRUE(post.ok) << sent[1];
  EXPECT_EQ(probe.calls(), 0);

  client.handleMessage(infoAnswer(post.id, "meta", R"({"universe":[]})"));
  ASSERT_EQ(probe.calls(), 1);
  EXPECT_TRUE(probe.last().ok());
}

TEST_F(HlWsClient, SubscribeUnsubscribeAndPostFromOtherThreadsWhileMessagesArrive)
{
  constexpr int kRounds = 400;
  WsClient& client = make();
  auto& delivered = keep<std::atomic<int>>(0);
  auto& completed = keep<std::atomic<int>>(0);
  auto& failedSubscribes = keep<std::atomic<int>>(0);
  client.subscribe(TradesSub{"BTC"},
                   [&delivered](const TradeBatch&)
                   {
                     delivered.fetch_add(1);
                   });
  connect();

  std::thread subscriber(
      [&client, &failedSubscribes]
      {
        for (int i = 0; i < kRounds; ++i)
        {
          const SubscriptionId candle = client.subscribe(CandleSub{"ETH", "1m"}, ignore<Candle>());
          const SubscriptionId trades = client.subscribe(TradesSub{"SOL"}, ignore<TradeBatch>());
          if (candle == 0 || trades == 0)
          {
            failedSubscribes.fetch_add(1);
          }
          client.unsubscribe(trades);
          client.unsubscribe(candle);
        }
      });
  std::thread poster(
      [&client, &completed]
      {
        for (int i = 0; i < kRounds; ++i)
        {
          client.postInfo(std::string{kMetaRequest},
                          [&completed](Result<std::string>)
                          {
                            completed.fetch_add(1);
                          });
        }
      });
  for (int i = 0; i < kRounds; ++i)
  {
    _socket->fireMessage(tradesFrame("BTC", static_cast<uint64_t>(i)));
    _socket->fireMessage(candleFrame("ETH", "1m", i));
  }
  subscriber.join();
  poster.join();

  EXPECT_EQ(delivered.load(), kRounds);
  EXPECT_EQ(failedSubscribes.load(), 0);
  EXPECT_EQ(client.subscriptionCount(), 1u);

  // The first maxInflightPosts requests are waiting, the rest were refused.
  _socket->fireClose(1006, "abnormal closure");
  EXPECT_EQ(completed.load(), kRounds);
}

}  // namespace

namespace
{

struct RecordingLogger : ILogger
{
  void info(std::string_view m) override { record(m); }
  void warn(std::string_view m) override { record(m); }
  void error(std::string_view m) override { record(m); }

  void record(std::string_view m)
  {
    std::lock_guard<std::mutex> lock(mutex);
    lines.emplace_back(m);
  }

  std::vector<std::string> taken()
  {
    std::lock_guard<std::mutex> lock(mutex);
    return std::exchange(lines, {});
  }

  std::mutex mutex;
  std::vector<std::string> lines;
};

// Standard base64 only: a lone character past the last group, half the
// padding, padding inside the text and whitespace are all refused, each on a
// text that would otherwise decode.
TEST(HlWsInflate, RefusesBase64ThatIsAlmostRight)
{
  ASSERT_EQ(inflateBase64(kTenDigitsPayload), std::optional<std::string>{"0123456789"});
  ASSERT_TRUE(inflateBase64(kUpdatePayload).has_value());
  ASSERT_TRUE(kUpdatePayload.ends_with("=="));

  EXPECT_FALSE(inflateBase64(std::string{kTenDigitsPayload} + "A").has_value());
  std::string halfPadded{kUpdatePayload};
  halfPadded.pop_back();
  EXPECT_FALSE(inflateBase64(halfPadded).has_value());
  EXPECT_FALSE(inflateBase64("Mz=0MjYxNTO3sAQA").has_value());
  EXPECT_FALSE(inflateBase64("MzA0 \r\n\tMjYxNTO3sAQA").has_value());
}

TEST(HlWsInflate, RejectsBytesAfterTheEndOfTheStream)
{
  EXPECT_FALSE(inflateBase64(std::string{kTenDigitsPayload} + "AAAA").has_value());
}

// A channel's data is inflated for all its subscriptions or for none.
TEST_F(HlWsClient, RawSubscriptionsOfBothCompressionsCannotShareAChannel)
{
  WsClient& client = make();
  const SubscriptionId plain =
      client.subscribeRaw(R"({"type":"allMids","dex":""})", "allMids", "", {},
                          [](simdjson::dom::element)
                          {
                          });
  EXPECT_NE(plain, 0u);
  const SubscriptionId packed = client.subscribeRaw(
      R"({"type":"allMids","dex":""})", "allMids", "", {},
      [](simdjson::dom::element)
      {
      },
      true);
  EXPECT_EQ(packed, 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);
}

// onDisconnected is only for a connection that was up.
TEST_F(HlWsClient, FailedConnectionAttemptIsNoDisconnect)
{
  WsClient& client = make();
  auto& closes = keep<std::vector<int>>();
  client.onDisconnected(
      [&closes](int code, std::string_view)
      {
        closes.push_back(code);
      });
  client.start();
  EXPECT_TRUE(_socket->fireClose(1006, "connection refused"));
  EXPECT_TRUE(closes.empty());

  EXPECT_TRUE(_socket->fireOpen());
  EXPECT_TRUE(_socket->fireClose(1001, "going away"));
  EXPECT_TRUE(_socket->fireClose(1006, "connection refused"));
  EXPECT_EQ(closes, (std::vector<int>{1001}));
}

TEST_F(HlWsClient, RoutineFramesLogNothingAndAStrayFrameIsLoggedWithItsStart)
{
  auto logger = std::make_shared<RecordingLogger>();
  _client = std::make_unique<WsClient>(std::make_unique<FakeSocket>(_socket), logger);
  WsClient& client = *_client;
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>());
  connect();
  logger->taken();

  client.handleMessage(R"({"channel":"pong"})");
  client.handleMessage(
      R"({"channel":"subscriptionResponse","data":{"method":"subscribe","subscription":{"type":"trades","coin":"BTC"}}})");
  EXPECT_EQ(logger->taken(), std::vector<std::string>{});

  std::string stray = "not a channel message ";
  while (stray.size() < 1000)
  {
    stray += "and more ";
  }
  client.handleMessage(stray);
  const std::vector<std::string> lines = logger->taken();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_NE(lines[0].find(stray.substr(0, 100)), std::string::npos) << lines[0];
  EXPECT_LT(lines[0].size(), stray.size()) << "a stray frame is quoted, not copied whole";
}

// An unknown answer type, or an error answer with no text.
TEST_F(HlWsClient, PostAnswersOutsideTheDocumentedShapesAreErrors)
{
  WsClient& client = make();
  auto& empty = keep<PostProbe>();
  auto& object = keep<PostProbe>();
  auto& unknown = keep<PostProbe>();
  connect();

  client.postInfo(std::string{kMetaRequest}, empty.callback());
  const uint64_t emptyId = lastPostId();
  client.postInfo(std::string{kMetaRequest}, object.callback());
  const uint64_t objectId = lastPostId();
  client.postInfo(std::string{kMetaRequest}, unknown.callback());
  const uint64_t unknownId = lastPostId();

  client.handleMessage(errorAnswer(emptyId, ""));
  client.handleMessage(R"({"channel":"post","data":{"id":)" + std::to_string(objectId) +
                       R"(,"response":{"type":"error","payload":{"code":5,"why":"no"}}}})");
  client.handleMessage(R"({"channel":"post","data":{"id":)" + std::to_string(unknownId) +
                       R"(,"response":{"type":"surprise","payload":{"x":1}}}})");

  ASSERT_EQ(empty.calls(), 1);
  EXPECT_FALSE(empty.last().ok());
  EXPECT_FALSE(empty.last().error.empty());
  ASSERT_EQ(object.calls(), 1);
  EXPECT_FALSE(object.last().ok());
  EXPECT_EQ(object.last().error, R"({"code":5,"why":"no"})");
  ASSERT_EQ(unknown.calls(), 1);
  EXPECT_FALSE(unknown.last().ok());
  EXPECT_NE(unknown.last().error.find("surprise"), std::string::npos) << unknown.last().error;
}

// A post whose payload is not JSON is echoed as text that is not JSON
// either; the client still finds its id at the front of its own frame. An
// echo with an id this client could not have written answers nothing.
TEST_F(HlWsClient, UnreadablePostWithAPayloadThatIsNotJsonFailsWithTheVenuesText)
{
  WsClient& client = make();
  auto& probe = keep<PostProbe>();
  connect();

  client.postInfo("this is not json", probe.callback());
  const std::string frame = _socket->sent().back();
  const std::string prefix = R"({"method":"post","id":)";
  ASSERT_TRUE(frame.starts_with(prefix)) << frame;
  const std::string id =
      frame.substr(prefix.size(), frame.find(',', prefix.size()) - prefix.size());

  client.handleMessage(venueRefusal(prefix + std::string(21 - id.size(), '0') + id +
                                    R"(,"request":{"type":"info","payload":this is not json}})"));
  client.handleMessage(venueRefusal(prefix + id + "} this is not json"));
  EXPECT_EQ(probe.calls(), 0);

  client.handleMessage(venueRefusal(frame));
  ASSERT_EQ(probe.calls(), 1);
  EXPECT_FALSE(probe.last().ok());
  EXPECT_EQ(probe.last().error, std::string{kRefusalPrefix} + frame);
}

// The venue echoes a refused subscription as it was sent; it is ours however
// it was spaced.
TEST_F(HlWsClient, RefusedSubscriptionIsMatchedByItsObjectNotItsSpelling)
{
  WsClient& client = make();
  auto& inbox = keep<Inbox<TradeBatch>>();
  client.subscribe(SpacedTradesSub{}, inbox.onData(), inbox.onError());
  connect();

  client.handleMessage(venueRefusal(subscribeFrame(SpacedTradesSub{}.json())));
  ASSERT_EQ(inbox.errors.size(), 1u);
  EXPECT_EQ(inbox.errors[0].second, SpacedTradesSub{}.json());
}

TEST_F(HlWsClient, RefusalReachesOnlyHoldersStillSubscribed)
{
  WsClient& client = make();
  auto& second = keep<Inbox<TradeBatch>>();
  auto& secondId = keep<SubscriptionId>(0);
  auto& firstErrors = keep<int>(0);
  client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>(),
                   [&client, &secondId, &firstErrors](std::string_view, std::string_view)
                   {
                     ++firstErrors;
                     client.unsubscribe(secondId);
                   });
  secondId = client.subscribe(TradesSub{"BTC"}, second.onData(), second.onError());
  connect();

  client.handleMessage(venueRefusal(kSubscribeTradesBtc));
  EXPECT_EQ(firstErrors, 1);
  EXPECT_TRUE(second.errors.empty());
}

TEST_F(HlWsClient, DecodeFailureWithoutAMessageIsStillAnError)
{
  WsClient& client = make();
  auto& inbox = keep<Inbox<Mute>>();
  client.subscribe(MuteSub{}, inbox.onData(), inbox.onError());
  connect();

  client.handleMessage(R"({"channel":"mute","data":{"x":1}})");
  EXPECT_TRUE(inbox.data.empty());
  ASSERT_EQ(inbox.errors.size(), 1u);
  EXPECT_FALSE(inbox.errors[0].first.empty());
  EXPECT_EQ(inbox.errors[0].second, R"({"x":1})");
}

// Both would receive every message of the keyless channel.
TEST_F(HlWsClient, ASecondKeylessSubscriptionWithAnotherObjectIsRefused)
{
  auto logger = std::make_shared<RecordingLogger>();
  _client = std::make_unique<WsClient>(std::make_unique<FakeSocket>(_socket), logger);
  WsClient& client = *_client;
  auto& first = keep<Inbox<UserEvent>>();
  auto& second = keep<Inbox<UserEvent>>();
  connect();
  _socket->clear();
  logger->taken();

  const std::string otherUser = "0x00000000000000000000000000000000000000bb";
  const SubscriptionId a =
      client.subscribe(UserEventsSub{std::string{kUser}}, first.onData(), first.onError());
  const SubscriptionId b =
      client.subscribe(UserEventsSub{otherUser}, second.onData(), second.onError());
  EXPECT_NE(a, 0u);
  EXPECT_EQ(b, 0u);
  EXPECT_EQ(client.subscriptionCount(), 1u);
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(UserEventsSub{std::string{kUser}}.json())});
  const auto lines = logger->taken();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_NE(lines[0].find(otherUser), std::string::npos) << lines[0];

  client.handleMessage(R"({"channel":"user","data":{"fills":[]}})");
  EXPECT_EQ(first.data.size(), 1u);
  EXPECT_TRUE(second.data.empty());

  // Once the first one is gone the channel is free for the other object.
  client.unsubscribe(a);
  EXPECT_NE(client.subscribe(UserEventsSub{otherUser}, second.onData(), second.onError()), 0u);
}

TEST_F(HlWsClient, TheSameKeylessObjectAgainSharesTheFeed)
{
  WsClient& client = make();
  connect();
  _socket->clear();
  EXPECT_NE(client.subscribe(UserEventsSub{std::string{kUser}}, ignore<UserEvent>()), 0u);
  EXPECT_NE(client.subscribe(UserEventsSub{std::string{kUser}}, ignore<UserEvent>()), 0u);
  // The same object, spaced and not.
  EXPECT_NE(client.subscribeRaw(R"({"type":"allMids", "dex":""})", "allMids", "", {},
                                [](simdjson::dom::element)
                                {
                                }),
            0u);
  EXPECT_NE(client.subscribeRaw(R"({"type":"allMids","dex":""})", "allMids", "", {},
                                [](simdjson::dom::element)
                                {
                                }),
            0u);
  EXPECT_EQ(client.subscribeRaw(R"({"type":"allMids","dex":"xyz"})", "allMids", "", {},
                                [](simdjson::dom::element)
                                {
                                }),
            0u);
  EXPECT_EQ(_socket->sent(), (Frames{std::string{kSubscribeUserEvents},
                                     subscribeFrame(R"({"type":"allMids", "dex":""})")}))
      << "one subscribe for the user feed, one for the allMids object however it is spelled";
  EXPECT_EQ(client.subscriptionCount(), 2u);
}

TEST_F(HlWsClient, AKeylessObjectWithItsKeysReorderedIsTheSameObject)
{
  WsClient& client = make();
  connect();
  _socket->clear();
  const auto none = [](simdjson::dom::element)
  {
  };
  const std::string first = R"({"type":"allMids","dex":"","n":1})";
  EXPECT_NE(client.subscribeRaw(first, "allMids", "", {}, none), 0u);
  EXPECT_NE(
      client.subscribeRaw(R"({ "n" : 1.0, "dex":"", "type":"allMids"})", "allMids", "", {}, none),
      0u);
  EXPECT_NE(client.subscribeRaw(R"({"dex":"","type":"allMids","n":1e0})", "allMids", "", {}, none),
            0u);
  EXPECT_EQ(client.subscribeRaw(R"({"dex":"","type":"allMids","n":2})", "allMids", "", {}, none),
            0u);
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(first)});
  EXPECT_EQ(client.subscriptionCount(), 1u);
}

// The unsubscribe sent when the last holder goes uses the subscribed text.
TEST_F(HlWsClient, UnsubscribingOneSpellingKeepsTheFeedOfAnother)
{
  WsClient& client = make();
  auto& seen = keep<std::vector<std::string>>();
  const auto coinOf = [](simdjson::dom::element e)
  {
    std::string_view coin;
    return e.at_key("coin").get(coin) == simdjson::SUCCESS ? std::string{coin} : std::string{};
  };
  const auto count = [&seen](simdjson::dom::element)
  {
    seen.push_back("l2Book");
  };
  const std::string first = R"({"type":"l2Book","coin":"BTC","nSigFigs":5})";
  connect();
  const SubscriptionId a = client.subscribeRaw(first, "l2Book", "BTC", coinOf, count);
  const SubscriptionId b = client.subscribeRaw(R"({"nSigFigs":5.0, "coin":"BTC", "type":"l2Book"})",
                                               "l2Book", "BTC", coinOf, count);
  ASSERT_NE(a, 0u);
  ASSERT_NE(b, 0u);
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(first)});
  EXPECT_EQ(client.subscriptionCount(), 1u);

  _socket->clear();
  client.unsubscribe(a);
  EXPECT_EQ(_socket->attempts(), 0u) << "the venue was told to drop a feed still in use";
  EXPECT_EQ(client.subscriptionCount(), 1u);
  const std::string book =
      R"({"channel":"l2Book","data":{"coin":"BTC","time":1,"levels":[[],[]]}})";
  client.handleMessage(book);
  EXPECT_EQ(seen.size(), 1u);

  _socket->clear();
  reconnect();
  EXPECT_EQ(_socket->sent(), Frames{subscribeFrame(first)});

  _socket->clear();
  client.unsubscribe(b);
  EXPECT_EQ(_socket->sent(), Frames{unsubscribeFrame(first)});
  EXPECT_EQ(client.subscriptionCount(), 0u);
}

// The venue may echo a refused subscription with its keys reordered.
TEST_F(HlWsClient, ARefusalEchoWithKeysReorderedReachesTheHolder)
{
  WsClient& client = make();
  auto& btc = keep<Inbox<TradeBatch>>();
  client.subscribe(TradesSub{"BTC"}, btc.onData(), btc.onError());
  connect();

  client.handleMessage(
      venueRefusal(R"({"method":"subscribe","subscription":{"coin":"BTC","type":"trades"}})"));
  ASSERT_EQ(btc.errors.size(), 1u);
  EXPECT_EQ(btc.errors[0].second, TradesSub{"BTC"}.json());
  EXPECT_EQ(client.subscriptionCount(), 1u);
}

// A subscription with a key may share a channel with a keyless one: the
// keyless one asked for the whole channel.
TEST_F(HlWsClient, KeyedAndKeylessSubscriptionsMayShareAChannel)
{
  WsClient& client = make();
  EXPECT_NE(client.subscribe(TradesSub{""}, ignore<TradeBatch>()), 0u);
  EXPECT_NE(client.subscribe(TradesSub{"BTC"}, ignore<TradeBatch>()), 0u);
  EXPECT_NE(client.subscribe(TradesSub{"ETH"}, ignore<TradeBatch>()), 0u);
  EXPECT_EQ(client.subscriptionCount(), 3u);
}

TEST_F(HlWsClient, ConnectListenersRunOnEveryOpenAfterOnConnected)
{
  WsClient& client = make();
  auto& calls = keep<std::vector<std::string>>();
  client.onConnected(
      [&calls]
      {
        calls.push_back("onConnected");
      });
  const uint64_t id = client.addConnectListener(
      [&calls, &client]
      {
        calls.push_back(client.connected() ? "listener connected" : "listener disconnected");
      });
  EXPECT_NE(id, 0u);
  connect();
  EXPECT_EQ(calls, (std::vector<std::string>{"onConnected", "listener connected"}));

  reconnect();
  EXPECT_EQ(calls.size(), 4u);

  client.removeConnectListener(id);
  reconnect();
  EXPECT_EQ(calls.size(), 5u) << "a removed listener ran";
}

TEST_F(HlWsClient, ConnectionErrorsAreToldApartFromOtherFailures)
{
  WsClientConfig config;
  config.maxInflightPosts = 1;
  config.postTimeout = 1000ms;
  WsClient& client = make(config);
  auto& probe = keep<PostProbe>();
  const auto failureOf = [&](auto&& post)
  {
    const int before = probe.calls();
    post();
    EXPECT_EQ(probe.calls(), before + 1);
    return probe.last().error;
  };

  const std::string beforeOpen = failureOf(
      [&]
      {
        client.postInfo(std::string{kMetaRequest}, probe.callback());
      });
  EXPECT_TRUE(isConnectionError(beforeOpen)) << beforeOpen;

  connect();
  client.postInfo(std::string{kMetaRequest}, probe.callback());
  const std::string tooMany = failureOf(
      [&]
      {
        client.postInfo(std::string{kMetaRequest}, probe.callback());
      });
  EXPECT_FALSE(isConnectionError(tooMany)) << tooMany;
  const std::string timedOut = failureOf(
      [&]
      {
        client.pollTimers(Clock::now() + 1h);
      });
  EXPECT_FALSE(isConnectionError(timedOut)) << timedOut;

  client.postInfo(std::string{kMetaRequest}, probe.callback());
  const std::string closed = failureOf(
      [&]
      {
        EXPECT_TRUE(_socket->fireClose(1006, "abnormal closure"));
      });
  EXPECT_TRUE(isConnectionError(closed)) << closed;

  EXPECT_TRUE(_socket->fireOpen());
  client.postInfo(std::string{kMetaRequest}, probe.callback());
  const std::string stopped = failureOf(
      [&]
      {
        client.stop();
      });
  EXPECT_TRUE(isConnectionError(stopped)) << stopped;
  const std::string afterStop = failureOf(
      [&]
      {
        client.postInfo(std::string{kMetaRequest}, probe.callback());
      });
  EXPECT_TRUE(isConnectionError(afterStop)) << afterStop;

  connect();
  _socket->failSend(true);
  const std::string sendFailed = failureOf(
      [&]
      {
        client.postInfo(std::string{kMetaRequest}, probe.callback());
      });
  EXPECT_FALSE(isConnectionError(sendFailed)) << sendFailed;
  EXPECT_FALSE(isConnectionError("post request failed"));
  EXPECT_FALSE(isConnectionError("websocket client is gone"));
}

}  // namespace

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What the Hyperliquid tests say on the private stream: fills and order
 * updates as the venue writes them, and a socket that only records what the
 * client sends. Tests drive the hl::WsClient through its handle* seam.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <lrvx/common.h>
#include <lrvx/net/abstract_websocket_client.h>
#include <lrvx/util/base/move_only_function.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lrvx::hltest
{

inline std::string addr(unsigned n)
{
  static constexpr char kHex[] = "0123456789abcdef";
  std::string s(42, '0');
  s[1] = 'x';
  for (size_t i = 41; n != 0; --i, n >>= 4)
  {
    s[i] = kHex[n & 0xf];
  }
  return s;
}

inline std::string hash(char digit) { return "0x" + std::string(64, digit); }

inline const std::string kUser = addr(1);
inline constexpr uint64_t kOidForeign = 625731154720;

// Times and trade ids of a userFills snapshot, oldest first.
inline constexpr int64_t kT0 = 1796439695324;
inline constexpr int64_t kT1 = 1796439731829;
inline constexpr int64_t kT2 = 1796439736285;
inline constexpr int64_t kT3 = 1796439741726;
inline constexpr int64_t kT4 = 1796440247971;
inline constexpr int64_t kT5 = 1796440380189;
inline constexpr int64_t kT6 = 1796440382705;
inline constexpr int64_t kT7 = 1796440447483;
inline constexpr int64_t kT8 = 1796440447603;
inline constexpr int64_t kBeforeT0 = 1796436938305;

inline constexpr uint64_t kTid0 = 1102881305701876;
inline constexpr uint64_t kTid0b = 912442680071442;
inline constexpr uint64_t kTid1 = 284163404404567;
inline constexpr uint64_t kTid2 = 63546823463931;
inline constexpr uint64_t kTid3 = 556229105582233;
inline constexpr uint64_t kTid4 = 79328259499664;
inline constexpr uint64_t kTid5 = 498362715092011;
inline constexpr uint64_t kTid6 = 1009382745510392;
inline constexpr uint64_t kTid7 = 868043010592254;
inline constexpr uint64_t kTid8 = 341209877123555;
inline constexpr uint64_t kTidOld = 1109171041568256;
inline constexpr uint64_t kTidOld2 = 770104118375710;

struct Fill
{
  int64_t time{0};
  uint64_t tid{0};
  uint64_t oid{kOidForeign};
  std::string sz{"0.11116"};
  std::string px{"44098.0"};
  bool crossed{true};
  std::optional<std::string> cloid;
  std::string coin{"BTC"};
  std::string side{"B"};
  char hashDigit{'8'};
};

inline Fill foreign(int64_t time, uint64_t tid) { return Fill{.time = time, .tid = tid}; }

inline std::string fillJson(const Fill& f)
{
  std::string s = R"({"coin":")" + f.coin + R"(","px":")" + f.px + R"(","sz":")" + f.sz +
                  R"(","side":")" + f.side + R"(","time":)" + std::to_string(f.time) +
                  R"(,"startPosition":"3.05054","dir":")" +
                  (f.side == "B" ? "Open Long" : "Open Short") + R"(","closedPnl":"0.0","hash":")" +
                  hash(f.hashDigit) + R"(","oid":)" + std::to_string(f.oid) + R"(,"crossed":)" +
                  (f.crossed ? "true" : "false") + R"(,"fee":"1.715676","tid":)" +
                  std::to_string(f.tid) + R"(,"feeToken":"USDC","twapId":null)";
  if (f.cloid)
  {
    s += R"(,"cloid":")" + *f.cloid + "\"";
  }
  s += "}";
  return s;
}

inline std::string fillArray(const std::vector<Fill>& fills)
{
  std::string s = "[";
  for (size_t i = 0; i < fills.size(); ++i)
  {
    if (i != 0)
    {
      s += ",";
    }
    s += fillJson(fills[i]);
  }
  s += "]";
  return s;
}

// A live message: the venue leaves isSnapshot out.
inline std::string liveFrame(const std::vector<Fill>& fills)
{
  return R"({"channel":"userFills","data":{"user":")" + kUser + R"(","fills":)" + fillArray(fills) +
         "}}";
}

inline Quantity qty(std::string_view text)
{
  auto q = hl::Decimal{std::string{text}}.quantity();
  EXPECT_TRUE(q.has_value()) << text;
  return q.value_or(Quantity{});
}

inline Price price(std::string_view text)
{
  auto p = hl::Decimal{std::string{text}}.price();
  EXPECT_TRUE(p.has_value()) << text;
  return p.value_or(Price{});
}

class SocketLog
{
 public:
  void push(const std::string& frame)
  {
    std::lock_guard<std::mutex> lock(_mutex);
    _sent.push_back(frame);
  }

  std::vector<std::string> sent() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _sent;
  }

  void clear()
  {
    std::lock_guard<std::mutex> lock(_mutex);
    _sent.clear();
  }

 private:
  mutable std::mutex _mutex;
  std::vector<std::string> _sent;
};

// The socket's own callbacks are never used: the tests drive the client
// through its handle* seam.
class FakeSocket final : public IWebSocketClient
{
 public:
  explicit FakeSocket(std::shared_ptr<SocketLog> log) : _log(std::move(log)) {}

  void onOpen(MoveOnlyFunction<void()>) override {}
  void onMessage(MoveOnlyFunction<void(std::string_view)>) override {}
  void onClose(MoveOnlyFunction<void(int, std::string_view)>) override {}

  bool send(const std::string& data) override
  {
    _log->push(data);
    return true;
  }

  void start() override {}
  void stop() override {}

 private:
  std::shared_ptr<SocketLog> _log;
};

struct OrderReport
{
  uint64_t oid{0};
  std::optional<std::string> cloid;
  std::string status;
  // The order's remaining size as the update reports it.
  std::string sz{"0.4"};
};

// One orderUpdates message carrying several updates, as the venue sends a
// modify (the new order open, the old one canceled) and an IOC that fills at
// once (open, then filled with nothing left).
inline std::string orderUpdatesFrame(const std::vector<OrderReport>& reports)
{
  std::string data;
  for (const auto& r : reports)
  {
    std::string order = R"({"coin":"BTC","side":"B","limitPx":"60000.0","sz":")" + r.sz +
                        R"(","oid":)" + std::to_string(r.oid) +
                        R"(,"timestamp":1796440345665,"origSz":"0.4")";
    if (r.cloid)
    {
      order += R"(,"cloid":")" + *r.cloid + "\"";
    }
    order += "}";
    data += data.empty() ? "" : ",";
    data += R"({"order":)" + order + R"(,"status":")" + r.status + R"(","statusTimestamp":)" +
            std::to_string(kT5) + "}";
  }
  return R"({"channel":"orderUpdates","data":[)" + data + "]}";
}

}  // namespace lrvx::hltest

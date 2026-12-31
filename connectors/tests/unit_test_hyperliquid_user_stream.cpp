/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

/*
 * Offline tests of HyperliquidUserStream: the subscriptions it makes, the
 * order events it publishes for orders the ledger knows, the handlers it
 * calls for everything else, and the fill watermark and the gaps it closes.
 *
 * The websocket is an hl::WsClient over a fake socket that records every
 * frame sent; tests hand it whole frames ({"channel":...,"data":...})
 * through handleMessage, and open and close it through handleOpen and
 * handleClose. The info endpoint is an hl::InfoClient over a fake transport
 * that keeps every request pending until the test answers or fails it, on
 * whichever thread the test chooses.
 *
 * Messages are cut down to a few elements, with account addresses replaced
 * by 0x00...01, 0x00...02 and transaction hashes by a repeated digit.
 *
 * Some tests run the order executor on the same ledger, tracker and bus, over
 * an /exchange transport that answers on the caller's thread and can deliver
 * websocket frames just before an answer, as the venue often does.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_user_stream.h"

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_json.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hl_ws_client.h"
#include "lrvx-connectors/hyperliquid/hl_ws_subscriptions.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

#include "hyperliquid_stream_frames.h"

#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_execution_listener.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/abstract_logger.h>
#include <lrvx/net/abstract_transport.h>
#include <lrvx/net/abstract_websocket_client.h>
#include <lrvx/util/base/move_only_function.h>

#include <gtest/gtest.h>
#include <simdjson.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hltest;
using namespace std::chrono_literals;

namespace
{

const std::string kCloidA = "0x1f3a6c0d9b2e4a7c8d5e6f708192a3b4";
const std::string kCloidB = "0x8e27d4c1a05f936b7c2d1e0f4a5b6c7d";
const std::string kCloidUnknown = "0x00000000000000000000000000000abc";

constexpr uint64_t kOidA = 625720352986;
constexpr uint64_t kOidB = 625729548640;

std::string snapshotFrame(const std::vector<Fill>& fills)
{
  return R"({"channel":"userFills","data":{"isSnapshot":true,"user":")" + kUser + R"(","fills":)" +
         fillArray(fills) + "}}";
}

std::string userEventFillsFrame(const std::vector<Fill>& fills)
{
  return R"({"channel":"user","data":{"fills":)" + fillArray(fills) + "}}";
}

std::string twapSliceFrame(const Fill& fill, uint64_t twapId, bool snapshot = false)
{
  return R"({"channel":"userTwapSliceFills","data":{)" +
         std::string{snapshot ? R"("isSnapshot":true,)" : ""} + R"("user":")" + kUser +
         R"(","twapSliceFills":[{"fill":)" + fillJson(fill) + R"(,"twapId":)" +
         std::to_string(twapId) + "}]}}";
}

std::string orderUpdateFrame(uint64_t oid, const std::optional<std::string>& cloid,
                             std::string_view status, int64_t statusTs = kT5)
{
  std::string order = R"({"coin":"BTC","side":"B","limitPx":"44098.0","sz":"0.2","oid":)" +
                      std::to_string(oid) + R"(,"timestamp":1796440345665,"origSz":"0.2")";
  if (cloid)
  {
    order += R"(,"cloid":")" + *cloid + "\"";
  }
  order += "}";
  return R"({"channel":"orderUpdates","data":[{"order":)" + order + R"(,"status":")" +
         std::string{status} + R"(","statusTimestamp":)" + std::to_string(statusTs) + "}]}";
}

std::string nonUserCancelFrame(uint64_t oid)
{
  return R"({"channel":"user","data":{"nonUserCancel":[{"coin":"BTC","oid":)" +
         std::to_string(oid) + "}]}}";
}

std::string subscriptionAck(std::string_view subscription)
{
  return R"({"channel":"subscriptionResponse","data":{"method":"subscribe","subscription":)" +
         std::string{subscription} + "}}";
}

const std::string kFundingFrame =
    R"({"channel":"user","data":{"funding":{"time":1789516800000,"coin":"BTC",)"
    R"("usdc":"-37.041346","szi":"3.64056","fundingRate":"0.0000122656","nSamples":11}}})";

const std::string kLiquidationFrame =
    R"({"channel":"user","data":{"liquidation":{"lid":40531721,"liquidator":")" + addr(2) +
    R"(","liquidated_user":")" + kUser +
    R"(","liquidated_ntl_pos":"203622.52937","liquidated_account_value":"25043.961183"}}})";

const std::string kClearinghouseFrame =
    R"({"channel":"clearinghouseState","data":{"dex":"","user":")" + kUser +
    R"(","clearinghouseState":{"marginSummary":{"accountValue":"25043.961183",)"
    R"("totalNtlPos":"203622.52937","totalRawUsd":"-178578.568187","totalMarginUsed":"5090.563234"},)"
    R"("crossMarginSummary":{"accountValue":"25043.961183","totalNtlPos":"203622.52937",)"
    R"("totalRawUsd":"-178578.568187","totalMarginUsed":"5090.563234"},)"
    R"("crossMaintenanceMarginUsed":"2545.281617","withdrawable":"0.0","assetPositions":)"
    R"([{"type":"oneWay","position":{"coin":"BTC","szi":"4.60549","leverage":{"type":"cross",)"
    R"("value":40},"entryPx":"44114.8","positionValue":"203622.52937","unrealizedPnl":"451.904486",)"
    R"("returnOnEquity":"0.0889704378","liquidationPx":"39265.9752582024","marginUsed":"5090.563234",)"
    R"("maxLeverage":40,"cumFunding":{"allTime":"57152.84886","sinceOpen":"0.0",)"
    R"("sinceChange":"0.0"}}}],"time":1796440784279}}})";

const std::string kSpotStateFrame =
    R"({"channel":"spotState","data":{"user":")" + kUser +
    R"(","spotState":{"balances":[{"coin":"USDC","token":0,"total":"25043.96118315",)"
    R"("hold":"25043.96118315","entryNtl":"0.0"},{"coin":"HYPE","token":150,"total":"0.00055655",)"
    R"("hold":"0.0","entryNtl":"0.0216175"}],"tokenToAvailableAfterMaintenance":[[0,"22498.67956615"]]}}})";

const std::string kLedgerFrame =
    R"({"channel":"userNonFundingLedgerUpdates","data":{"user":")" + kUser +
    R"(","nonFundingLedgerUpdates":[{"time":1776101014978,"hash":")" + hash('a') +
    R"(","delta":{"type":"send","user":")" + kUser + R"(","destination":")" + addr(3) +
    R"(","sourceDex":"","destinationDex":"","token":"USDC","amount":"10000.0",)"
    R"("usdcValue":"10000.0","fee":"0.0","nativeTokenFee":"0.0","nonce":1776101008000,)"
    R"("feeToken":""}},{"time":1776101014999,"hash":")" +
    hash('b') + R"(","delta":{"type":"send","user":")" + addr(3) + R"(","destination":")" + kUser +
    R"(","sourceDex":"spot","destinationDex":"spot","token":"USDC","amount":"69230.613989",)"
    R"("usdcValue":"69230.613989","fee":"0.0","nativeTokenFee":"0.0","nonce":1776100905058,)"
    R"("feeToken":""}}]}})";

const std::string kTwapSliceFrame = R"({"channel":"userTwapSliceFills","data":{"user":")" + kUser +
                                    R"(","twapSliceFills":[{"fill":)" +
                                    fillJson(Fill{.time = 1789042652014,
                                                  .tid = 694260668855648,
                                                  .oid = 541191825165,
                                                  .sz = "0.00025",
                                                  .px = "77722.0",
                                                  .hashDigit = '0'}) +
                                    R"(,"twapId":2203348}]}})";

const std::string kTwapHistoryFrame =
    R"({"channel":"userTwapHistory","data":{"user":")" + kUser +
    R"(","history":[{"time":1759885035,"state":{"coin":"XPL","user":")" + kUser +
    R"(","side":"B","sz":"10000.0","executedSz":"10000.0","executedNtl":"9024.0177",)"
    R"("minutes":30,"reduceOnly":false,"randomize":true,"timestamp":1759883233928,)"
    R"("trigger":null,"stopPx":null},"status":{"status":"finished"}}]}})";

// Every request stays pending until the test answers or fails it.
class FakeInfoTransport final : public ITransport
{
 public:
  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    {
      std::lock_guard<std::mutex> lock(_mutex);
      Request r;
      r.url = std::string{url};
      r.body = std::string{body};
      r.onSuccess = std::move(onSuccess);
      r.onError = std::move(onError);
      _requests.push_back(std::move(r));
    }
    _cv.notify_all();
  }

  size_t count() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _requests.size();
  }

  bool waitFor(size_t n, std::chrono::milliseconds timeout = 30s) const
  {
    std::unique_lock<std::mutex> lock(_mutex);
    return _cv.wait_for(lock, timeout,
                        [&]
                        {
                          return _requests.size() >= n;
                        });
  }

  std::string body(size_t i) const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return i < _requests.size() ? _requests[i].body : std::string{};
  }

  std::string url(size_t i) const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return i < _requests.size() ? _requests[i].url : std::string{};
  }

  // Runs the callback on the calling thread, outside the transport's lock.
  void answer(size_t i, const std::string& response)
  {
    MoveOnlyFunction<void(std::string_view)> cb;
    {
      std::lock_guard<std::mutex> lock(_mutex);
      ASSERT_LT(i, _requests.size());
      ASSERT_FALSE(_requests[i].done) << "request " << i << " answered twice";
      _requests[i].done = true;
      cb = std::move(_requests[i].onSuccess);
    }
    if (cb)
    {
      cb(response);
    }
  }

  void fail(size_t i, const std::string& error)
  {
    MoveOnlyFunction<void(std::string_view)> cb;
    {
      std::lock_guard<std::mutex> lock(_mutex);
      ASSERT_LT(i, _requests.size());
      ASSERT_FALSE(_requests[i].done) << "request " << i << " answered twice";
      _requests[i].done = true;
      cb = std::move(_requests[i].onError);
    }
    if (cb)
    {
      cb(error);
    }
  }

 private:
  struct Request
  {
    std::string url;
    std::string body;
    MoveOnlyFunction<void(std::string_view)> onSuccess;
    MoveOnlyFunction<void(std::string_view)> onError;
    bool done{false};
  };

  mutable std::mutex _mutex;
  mutable std::condition_variable _cv;
  std::vector<Request> _requests;
};

// Prints nothing; keeps the errors so a test can see what was reported.
// warnHook sees every warning, on the thread that logs it.
struct QuietLogger final : ILogger
{
  void info(std::string_view) override {}
  void warn(std::string_view msg) override
  {
    if (warnHook)
    {
      warnHook(msg);
    }
  }
  void error(std::string_view msg) override
  {
    std::lock_guard<std::mutex> lock(mutex);
    errors.emplace_back(msg);
  }

  std::vector<std::string> errorsLogged() const
  {
    std::lock_guard<std::mutex> lock(mutex);
    return errors;
  }

  mutable std::mutex mutex;
  std::vector<std::string> errors;
  std::function<void(std::string_view)> warnHook;
};

class EventLog final : public IOrderExecutionListener
{
 public:
  EventLog() : IOrderExecutionListener(41) {}

  void onOrderEvent(const OrderEvent& ev) override
  {
    std::lock_guard<std::mutex> lock(_mutex);
    _events.push_back(ev);
  }

  std::vector<OrderEvent> events() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _events;
  }

 private:
  mutable std::mutex _mutex;
  std::vector<OrderEvent> _events;
};

struct Lost
{
  int64_t fromMs{0};
  int64_t toMs{0};
  std::string reason;
};

// What the stream's handlers received. Every handler counts itself in and
// out, so a second handler entered while one runs is recorded as an overlap.
class Recorder
{
 public:
  HyperliquidUserStreamHandlers handlers()
  {
    HyperliquidUserStreamHandlers h;
    h.onForeignFill = [this](const hl::UserFill& f)
    {
      Scope s(*this);
      if (foreignHook)
      {
        foreignHook(f);
      }
      std::lock_guard<std::mutex> lock(_mutex);
      _foreign.push_back(f);
    };
    h.onTwapFill = [this](const hl::TwapSliceFill& f)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _twapFills.push_back(f);
    };
    h.onTwapUpdate = [this](const hl::TwapHistoryEntry& e)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _twapUpdates.push_back(e);
    };
    h.onFunding = [this](const hl::WsUserFunding& f)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _fundings.push_back(f);
    };
    h.onLiquidation = [this](const hl::WsLiquidation& l)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _liquidations.push_back(l);
    };
    h.onClearinghouseState = [this](const hl::ClearinghouseState& c)
    {
      Scope s(*this);
      if (clearinghouseHook)
      {
        clearinghouseHook();
      }
      std::lock_guard<std::mutex> lock(_mutex);
      _clearinghouse.push_back(c);
    };
    h.onSpotState = [this](const hl::SpotClearinghouseState& c)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _spot.push_back(c);
    };
    h.onLedgerUpdate = [this](const hl::LedgerUpdate& u)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _ledger.push_back(u);
    };
    h.onFillsLost = [this](int64_t fromMs, int64_t toMs, std::string_view reason)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _lost.push_back(Lost{fromMs, toMs, std::string{reason}});
    };
    h.onOverflow = [this](size_t dropped)
    {
      Scope s(*this);
      std::lock_guard<std::mutex> lock(_mutex);
      _overflows.push_back(dropped);
    };
    return h;
  }

  std::vector<hl::UserFill> foreign() const { return get(_foreign); }
  std::vector<uint64_t> foreignTids() const
  {
    std::vector<uint64_t> tids;
    for (const auto& f : foreign())
    {
      tids.push_back(f.tid);
    }
    return tids;
  }
  size_t foreignCount() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _foreign.size();
  }
  std::vector<hl::TwapSliceFill> twapFills() const { return get(_twapFills); }
  std::vector<hl::TwapHistoryEntry> twapUpdates() const { return get(_twapUpdates); }
  std::vector<hl::WsUserFunding> fundings() const { return get(_fundings); }
  std::vector<hl::WsLiquidation> liquidations() const { return get(_liquidations); }
  std::vector<hl::ClearinghouseState> clearinghouse() const { return get(_clearinghouse); }
  std::vector<hl::SpotClearinghouseState> spot() const { return get(_spot); }
  std::vector<hl::LedgerUpdate> ledger() const { return get(_ledger); }
  std::vector<Lost> lost() const { return get(_lost); }
  std::vector<size_t> overflows() const { return get(_overflows); }

  int overlaps() const { return _overlaps.load(); }

  // Time each handler stays inside, to widen the window a concurrent call
  // would have to hit.
  std::chrono::microseconds dwell{0};
  std::function<void(const hl::UserFill&)> foreignHook;
  std::function<void()> clearinghouseHook;

 private:
  struct Scope
  {
    explicit Scope(Recorder& r) : rec(r)
    {
      if (rec._inside.fetch_add(1) != 0)
      {
        rec._overlaps.fetch_add(1);
      }
      if (rec.dwell.count() > 0)
      {
        std::this_thread::sleep_for(rec.dwell);
      }
    }
    ~Scope() { rec._inside.fetch_sub(1); }
    Recorder& rec;
  };

  template <typename T>
  std::vector<T> get(const std::vector<T>& v) const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return v;
  }

  mutable std::mutex _mutex;
  std::atomic<int> _inside{0};
  std::atomic<int> _overlaps{0};
  std::vector<hl::UserFill> _foreign;
  std::vector<hl::TwapSliceFill> _twapFills;
  std::vector<hl::TwapHistoryEntry> _twapUpdates;
  std::vector<hl::WsUserFunding> _fundings;
  std::vector<hl::WsLiquidation> _liquidations;
  std::vector<hl::ClearinghouseState> _clearinghouse;
  std::vector<hl::SpotClearinghouseState> _spot;
  std::vector<hl::LedgerUpdate> _ledger;
  std::vector<Lost> _lost;
  std::vector<size_t> _overflows;
};

template <typename F>
bool waitUntil(F&& done, std::chrono::milliseconds timeout = 10s)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done())
  {
    if (std::chrono::steady_clock::now() > deadline)
    {
      return done();
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

struct SentSubscription
{
  std::string method;
  std::string type;
  std::string user;
  std::optional<std::string> dex;
  std::optional<bool> aggregateByTime;
  std::string subscription;  // the subscription object, minified
};

std::vector<SentSubscription> subscriptionsIn(const std::vector<std::string>& frames)
{
  std::vector<SentSubscription> out;
  simdjson::dom::parser parser;
  for (const auto& frame : frames)
  {
    simdjson::dom::element doc;
    if (parser.parse(frame).get(doc) != simdjson::SUCCESS)
    {
      ADD_FAILURE() << "frame is not JSON: " << frame;
      continue;
    }
    std::string_view method;
    simdjson::dom::element sub;
    if (doc["method"].get(method) != simdjson::SUCCESS ||
        doc["subscription"].get(sub) != simdjson::SUCCESS)
    {
      continue;
    }
    SentSubscription s;
    s.method = std::string{method};
    std::string_view v;
    if (sub["type"].get(v) == simdjson::SUCCESS)
    {
      s.type = std::string{v};
    }
    if (sub["user"].get(v) == simdjson::SUCCESS)
    {
      s.user = std::string{v};
    }
    if (sub["dex"].get(v) == simdjson::SUCCESS)
    {
      s.dex = std::string{v};
    }
    bool b = false;
    if (sub["aggregateByTime"].get(b) == simdjson::SUCCESS)
    {
      s.aggregateByTime = b;
    }
    s.subscription = simdjson::minify(sub);
    out.push_back(std::move(s));
  }
  return out;
}

std::multiset<std::string> typesOf(const std::vector<SentSubscription>& subs,
                                   std::string_view method)
{
  std::multiset<std::string> types;
  for (const auto& s : subs)
  {
    if (s.method == method)
    {
      types.insert(s.type);
    }
  }
  return types;
}

struct FillsByTimeRequest
{
  std::string type;
  std::string user;
  int64_t startTime{-1};
  std::optional<int64_t> endTime;
  std::optional<bool> aggregateByTime;
};

FillsByTimeRequest parseRequest(const std::string& body)
{
  FillsByTimeRequest r;
  simdjson::dom::parser parser;
  simdjson::dom::element doc;
  if (parser.parse(body).get(doc) != simdjson::SUCCESS)
  {
    ADD_FAILURE() << "request body is not JSON: " << body;
    return r;
  }
  std::string_view v;
  if (doc["type"].get(v) == simdjson::SUCCESS)
  {
    r.type = std::string{v};
  }
  if (doc["user"].get(v) == simdjson::SUCCESS)
  {
    r.user = std::string{v};
  }
  int64_t n = 0;
  if (doc["startTime"].get(n) == simdjson::SUCCESS)
  {
    r.startTime = n;
  }
  if (doc["endTime"].get(n) == simdjson::SUCCESS)
  {
    r.endTime = n;
  }
  bool b = false;
  if (doc["aggregateByTime"].get(b) == simdjson::SUCCESS)
  {
    r.aggregateByTime = b;
  }
  return r;
}

void expectFillsByTime(const FakeInfoTransport& t, size_t i, int64_t startTime)
{
  const FillsByTimeRequest r = parseRequest(t.body(i));
  EXPECT_EQ(r.type, "userFillsByTime") << t.body(i);
  EXPECT_EQ(r.user, kUser) << t.body(i);
  EXPECT_EQ(r.startTime, startTime) << t.body(i);
  ASSERT_TRUE(r.aggregateByTime.has_value()) << "aggregateByTime must be sent off: " << t.body(i);
  EXPECT_FALSE(*r.aggregateByTime) << t.body(i);
  EXPECT_FALSE(r.endTime.has_value())
      << "the gap is read up to now, without endTime: " << t.body(i);
  EXPECT_TRUE(t.url(i).ends_with("/info")) << t.url(i);
}

// The account's most recent fills, which set the watermark when there is none.
void expectUserFills(const FakeInfoTransport& t, size_t i)
{
  const FillsByTimeRequest r = parseRequest(t.body(i));
  EXPECT_EQ(r.type, "userFills") << t.body(i);
  EXPECT_EQ(r.user, kUser) << t.body(i);
  ASSERT_TRUE(r.aggregateByTime.has_value()) << "aggregateByTime must be sent off: " << t.body(i);
  EXPECT_FALSE(*r.aggregateByTime) << t.body(i);
  EXPECT_TRUE(t.url(i).ends_with("/info")) << t.url(i);
}

void expectWatermark(const HyperliquidFillWatermark& wm, int64_t timeMs, std::set<uint64_t> tids)
{
  EXPECT_EQ(wm.timeMs, timeMs);
  EXPECT_EQ(std::set<uint64_t>(wm.tidsAtTime.begin(), wm.tidsAtTime.end()), tids);
  EXPECT_EQ(wm.tidsAtTime.size(), tids.size()) << "a trade id is remembered twice";
}

// Strictly increasing by (time, position): time order, and no trade id twice.
void expectTimeOrderedUnique(const std::vector<hl::UserFill>& fills)
{
  std::set<uint64_t> seen;
  for (size_t i = 0; i < fills.size(); ++i)
  {
    EXPECT_TRUE(seen.insert(fills[i].tid).second) << "trade id " << fills[i].tid << " passed twice";
    if (i > 0)
    {
      EXPECT_LE(fills[i - 1].time, fills[i].time) << "fill " << i << " out of time order";
    }
  }
}

// Three attempts per request, with no wait between them: the tests fail a
// request and look for the next one at once.
HyperliquidUserStreamConfig baseConfig()
{
  HyperliquidUserStreamConfig c;
  c.user = kUser;
  c.retryDelays = {0ms, 0ms};
  return c;
}

HyperliquidUserStreamConfig resumeConfig(int64_t timeMs = kT0, std::vector<uint64_t> tids = {kTid0})
{
  HyperliquidUserStreamConfig c = baseConfig();
  c.resumeFrom = HyperliquidFillWatermark{timeMs, std::move(tids)};
  return c;
}

struct Harness
{
  std::shared_ptr<SocketLog> socket{std::make_shared<SocketLog>()};
  std::shared_ptr<QuietLogger> logger{std::make_shared<QuietLogger>()};
  std::shared_ptr<hl::WsClient> ws;
  std::shared_ptr<FakeInfoTransport> transport{std::make_shared<FakeInfoTransport>()};
  std::shared_ptr<hl::InfoClient> info;
  std::shared_ptr<HyperliquidOrderLedger> ledger;
  OrderTracker tracker;
  OrderExecutionBus bus;
  EventLog log;
  Recorder rec;
  std::unique_ptr<HyperliquidUserStream> stream;

  // maxFinished 0 makes the ledger forget an order the moment it is
  // completed, which is how a test sees that the stream completed it.
  explicit Harness(HyperliquidUserStreamConfig config = resumeConfig(),
                   size_t maxFinished = 250'000, std::chrono::microseconds dwell = {})
      : ledger(std::make_shared<HyperliquidOrderLedger>(std::chrono::hours{24}, maxFinished))
  {
    ws = std::make_shared<hl::WsClient>(std::make_unique<FakeSocket>(socket), logger);
    info = std::make_shared<hl::InfoClient>(transport, hl::kMainnetApiUrl);
    rec.dwell = dwell;
    bus.subscribe(&log);
    bus.start();
    stream = std::make_unique<HyperliquidUserStream>(ws, info, ledger, &tracker, &bus, logger,
                                                     std::move(config), rec.handlers());
  }

  ~Harness()
  {
    stream.reset();
    bus.stop();
  }

  void feed(const std::string& frame) { ws->handleMessage(frame); }

  std::vector<OrderEvent> events()
  {
    bus.flush();
    return log.events();
  }

  Order registerOrder(OrderId id, const std::string& cloid, std::optional<uint64_t> oid,
                      std::string_view quantity = "0.2", OrderType type = OrderType::LIMIT)
  {
    Order o;
    o.id = id;
    o.side = Side::BUY;
    o.price = price("44098.0");
    o.quantity = qty(quantity);
    o.type = type;
    o.symbol = 1;
    if (type == OrderType::STOP_MARKET)
    {
      o.triggerPrice = price("44500.0");
    }
    EXPECT_TRUE(ledger->registerOrder(cloid, o));
    if (oid)
    {
      EXPECT_TRUE(ledger->bindOid(cloid, *oid));
    }
    EXPECT_TRUE(tracker.onSubmitted(o, oid ? std::to_string(*oid) : std::string{}, cloid));
    return o;
  }

  // Subscribes, opens the connection and closes the gap start() opens with
  // nothing missing (the venue's answer holds only the fill the watermark
  // names), so that every later fill is live. One request. Needs a config
  // resuming from kT0 / kTid0.
  void goLive()
  {
    ASSERT_TRUE(stream->start());
    ws->handleOpen();
    ASSERT_TRUE(transport->waitFor(1));
    expectFillsByTime(*transport, 0, kT0);
    transport->answer(0, fillArray({foreign(kT0, kTid0)}));
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return !stream->catchingUp();
        }));
    ASSERT_TRUE(rec.foreign().empty());
    ASSERT_TRUE(events().empty());
  }
};

// The SUBMITTED the stream publishes ahead of its first event of an order no
// status of which was claimed yet, at the time of the report that made it
// speak (a nonUserCancel carries none).
void expectSubmitted(const OrderEvent& ev, OrderId id, std::optional<int64_t> reportMs)
{
  EXPECT_EQ(ev.status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(ev.order.id, id);
  EXPECT_TRUE(ev.rejectReason.empty());
  EXPECT_EQ(ev.fillQty, Quantity{});
  EXPECT_EQ(ev.exchangeTsNs.raw(), reportMs ? *reportMs * 1'000'000 : 0);
}

TEST(HyperliquidUserStream, SubscribesOrderFeedsAndEveryOptionalFeedWhenTheConnectionOpens)
{
  HyperliquidUserStreamConfig c = resumeConfig();
  c.dex = "xyz";
  Harness h(c);

  ASSERT_TRUE(h.stream->start());
  EXPECT_TRUE(h.socket->sent().empty()) << "nothing goes out before the connection opens";

  h.ws->handleOpen();
  const auto frames = h.socket->sent();
  const auto subs = subscriptionsIn(frames);

  EXPECT_EQ(typesOf(subs, "subscribe"),
            (std::multiset<std::string>{
                "orderUpdates", "userFills", "userEvents", "clearinghouseState", "spotState",
                "userNonFundingLedgerUpdates", "userTwapSliceFills", "userTwapHistory"}));
  EXPECT_EQ(subs.size(), 8u);

  const std::string userFills =
      R"({"method":"subscribe","subscription":{"type":"userFills","user":")" + kUser +
      R"(","aggregateByTime":false}})";
  EXPECT_EQ(std::count(frames.begin(), frames.end(), userFills), 1)
      << "frames sent:\n"
      << ::testing::PrintToString(frames);
  const std::string orderUpdates =
      R"({"method":"subscribe","subscription":{"type":"orderUpdates","user":")" + kUser + R"("}})";
  const std::string userEvents =
      R"({"method":"subscribe","subscription":{"type":"userEvents","user":")" + kUser + R"("}})";
  EXPECT_EQ(std::count(frames.begin(), frames.end(), orderUpdates), 1);
  EXPECT_EQ(std::count(frames.begin(), frames.end(), userEvents), 1);

  for (const auto& s : subs)
  {
    EXPECT_EQ(s.user, kUser) << s.subscription;
    if (s.type == "clearinghouseState")
    {
      ASSERT_TRUE(s.dex.has_value()) << s.subscription;
      EXPECT_EQ(*s.dex, "xyz");
    }
  }
}

TEST(HyperliquidUserStream, SubscribesWhenStartedOnAnOpenConnection)
{
  Harness h;
  h.ws->handleOpen();
  ASSERT_TRUE(h.stream->start());
  const auto subs = subscriptionsIn(h.socket->sent());
  EXPECT_EQ(typesOf(subs, "subscribe").size(), 8u);
  EXPECT_EQ(typesOf(subs, "subscribe").count("userFills"), 1u);
}

TEST(HyperliquidUserStream, SubscribesNoOptionalFeedWhoseFlagIsOff)
{
  HyperliquidUserStreamConfig c = resumeConfig();
  c.clearinghouseState = false;
  c.spotState = false;
  c.ledgerUpdates = false;
  c.twap = false;
  Harness h(c);
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  EXPECT_EQ(typesOf(subscriptionsIn(h.socket->sent()), "subscribe"),
            (std::multiset<std::string>{"orderUpdates", "userFills", "userEvents"}));
}

TEST(HyperliquidUserStream, EachOptionalFlagAddsOnlyItsOwnFeeds)
{
  struct Case
  {
    const char* name;
    void (*set)(HyperliquidUserStreamConfig&);
    std::multiset<std::string> extra;
  };
  const std::vector<Case> cases = {
      {"clearinghouseState",
       [](HyperliquidUserStreamConfig& c)
       {
         c.clearinghouseState = true;
       },
       {"clearinghouseState"}},
      {"spotState",
       [](HyperliquidUserStreamConfig& c)
       {
         c.spotState = true;
       },
       {"spotState"}},
      {"ledgerUpdates",
       [](HyperliquidUserStreamConfig& c)
       {
         c.ledgerUpdates = true;
       },
       {"userNonFundingLedgerUpdates"}},
      {"twap",
       [](HyperliquidUserStreamConfig& c)
       {
         c.twap = true;
       },
       {"userTwapSliceFills", "userTwapHistory"}},
  };
  for (const auto& tc : cases)
  {
    SCOPED_TRACE(tc.name);
    HyperliquidUserStreamConfig c = resumeConfig();
    c.clearinghouseState = false;
    c.spotState = false;
    c.ledgerUpdates = false;
    c.twap = false;
    tc.set(c);
    Harness h(c);
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    std::multiset<std::string> expected{"orderUpdates", "userFills", "userEvents"};
    expected.insert(tc.extra.begin(), tc.extra.end());
    EXPECT_EQ(typesOf(subscriptionsIn(h.socket->sent()), "subscribe"), expected);
  }
}

TEST(HyperliquidUserStream, StopUnsubscribesEverySubscription)
{
  Harness h;
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  const auto subscribed = subscriptionsIn(h.socket->sent());
  ASSERT_EQ(subscribed.size(), 8u);
  h.socket->clear();

  h.stream->stop();
  const auto after = subscriptionsIn(h.socket->sent());
  std::multiset<std::string> unsubscribed;
  for (const auto& s : after)
  {
    EXPECT_EQ(s.method, "unsubscribe") << s.subscription;
    unsubscribed.insert(s.subscription);
  }
  std::multiset<std::string> expected;
  for (const auto& s : subscribed)
  {
    expected.insert(s.subscription);
  }
  EXPECT_EQ(unsubscribed, expected);

  // Nothing of the stream is left on the client: a message now reaches no one.
  h.feed(liveFrame({foreign(kT4, kTid4)}));
  h.feed(kClearinghouseFrame);
  EXPECT_TRUE(h.rec.foreign().empty());
  EXPECT_TRUE(h.rec.clearinghouse().empty());
}

TEST(HyperliquidUserStream, FillsOfAnOrderFoundByCloidPublishPartialThenFilled)
{
  Harness h;
  // Registered, but the venue's order id is not known yet: the stream finds
  // the order by its client order id.
  const Order order = h.registerOrder(101, kCloidA, std::nullopt);
  h.goLive();

  h.feed(liveFrame({Fill{.time = kT1,
                         .tid = kTid1,
                         .oid = kOidA,
                         .sz = "0.05",
                         .px = "44098.0",
                         .crossed = true,
                         .cloid = kCloidA}}));
  auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, kT1);
  EXPECT_EQ(ev[1].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(ev[1].order.id, order.id);
  EXPECT_EQ(ev[1].fillQty, qty("0.05"));
  EXPECT_EQ(ev[1].fillPrice, price("44098.0"));
  EXPECT_FALSE(ev[1].isMaker) << "crossed: the order took liquidity";
  EXPECT_EQ(ev[1].exchangeTsNs.raw(), kT1 * 1'000'000);
  EXPECT_EQ(h.tracker.get(order.id)->filled, qty("0.05"));

  h.feed(liveFrame({Fill{.time = kT2,
                         .tid = kTid2,
                         .oid = kOidA,
                         .sz = "0.15",
                         .px = "44099.0",
                         .crossed = false,
                         .cloid = kCloidA}}));
  ev = h.events();
  ASSERT_EQ(ev.size(), 3u);
  EXPECT_EQ(ev[2].status, OrderEventStatus::FILLED);
  EXPECT_EQ(ev[2].order.id, order.id);
  EXPECT_EQ(ev[2].fillQty, qty("0.15"));
  EXPECT_EQ(ev[2].fillPrice, price("44099.0"));
  EXPECT_TRUE(ev[2].isMaker) << "not crossed: the order rested";
  EXPECT_EQ(ev[2].exchangeTsNs.raw(), kT2 * 1'000'000);

  auto state = h.tracker.get(order.id);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->filled, qty("0.2"));
  EXPECT_EQ(state->status, OrderEventStatus::FILLED);
  EXPECT_EQ(h.ledger->published(order.id), qty("0.2"));

  // The same fill again on userFills, and on userEvents, whose fills are
  // ignored.
  h.feed(liveFrame({Fill{.time = kT2,
                         .tid = kTid2,
                         .oid = kOidA,
                         .sz = "0.15",
                         .px = "44099.0",
                         .crossed = false,
                         .cloid = kCloidA}}));
  h.feed(userEventFillsFrame({Fill{.time = kT2,
                                   .tid = kTid2,
                                   .oid = kOidA,
                                   .sz = "0.15",
                                   .px = "44099.0",
                                   .crossed = false,
                                   .cloid = kCloidA}}));
  EXPECT_EQ(h.events().size(), 3u);
  EXPECT_EQ(h.tracker.get(order.id)->filled, qty("0.2"));
  EXPECT_TRUE(h.rec.foreign().empty());
  expectWatermark(h.stream->watermark(), kT2, {kTid2});
}

TEST(HyperliquidUserStream, FillsWithoutCloidFindTheOrderByOid)
{
  Harness h;
  const Order order = h.registerOrder(102, kCloidB, kOidB);
  h.goLive();

  h.feed(liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = kOidB, .sz = "0.12", .px = "44100.0"}}));
  h.feed(liveFrame({Fill{
      .time = kT3, .tid = kTid3, .oid = kOidB, .sz = "0.08", .px = "44101.0", .crossed = false}}));

  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 3u);
  expectSubmitted(ev[0], order.id, kT1);
  EXPECT_EQ(ev[1].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(ev[1].order.id, order.id);
  EXPECT_EQ(ev[1].fillQty, qty("0.12"));
  EXPECT_EQ(ev[1].fillPrice, price("44100.0"));
  EXPECT_FALSE(ev[1].isMaker);
  EXPECT_EQ(ev[1].exchangeTsNs.raw(), kT1 * 1'000'000);
  EXPECT_EQ(ev[2].status, OrderEventStatus::FILLED);
  EXPECT_EQ(ev[2].fillQty, qty("0.08"));
  EXPECT_EQ(ev[2].fillPrice, price("44101.0"));
  EXPECT_TRUE(ev[2].isMaker);
  EXPECT_EQ(ev[2].exchangeTsNs.raw(), kT3 * 1'000'000);
  EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::FILLED);
  EXPECT_TRUE(h.rec.foreign().empty());
}

TEST(HyperliquidUserStream, FillsTheOrderAnswerAlreadyPublishedPublishNothing)
{
  Harness h;
  const Order order = h.registerOrder(103, kCloidA, kOidA);
  // The order request's answer: filled 0.2 at an average of 44098.5.
  ASSERT_TRUE(h.ledger->onInlineTotal(order.id, qty("0.2"), price("44098.5")).has_value());
  h.goLive();

  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = kOidA, .sz = "0.1", .px = "44098.0", .cloid = kCloidA}}));
  h.feed(liveFrame({Fill{.time = kT1,
                         .tid = kTid1 + 1,
                         .oid = kOidA,
                         .sz = "0.1",
                         .px = "44099.0",
                         .cloid = kCloidA}}));

  EXPECT_TRUE(h.events().empty());
  EXPECT_TRUE(h.rec.foreign().empty()) << "a fill of a known order is never foreign";
  EXPECT_EQ(h.tracker.get(order.id)->filled, Quantity{}) << "nothing was added, nothing told";
  EXPECT_EQ(h.ledger->published(order.id), qty("0.2"));
  // Handled all the same: a restart must not see them again.
  expectWatermark(h.stream->watermark(), kT1, {kTid1, kTid1 + 1});
}

TEST(HyperliquidUserStream, OnlyTheFillBeyondWhatTheOrderAnswerPublishedGoesOut)
{
  Harness h;
  const Order order = h.registerOrder(104, kCloidA, kOidA);
  ASSERT_TRUE(h.ledger->onInlineTotal(order.id, qty("0.05"), price("44098.0")).has_value());
  h.goLive();

  h.feed(liveFrame({Fill{
      .time = kT1, .tid = kTid1, .oid = kOidA, .sz = "0.05", .px = "44098.0", .cloid = kCloidA}}));
  EXPECT_TRUE(h.events().empty());

  h.feed(liveFrame({Fill{.time = kT2,
                         .tid = kTid2,
                         .oid = kOidA,
                         .sz = "0.15",
                         .px = "44097.0",
                         .crossed = false,
                         .cloid = kCloidA}}));
  // The answer's total was booked here without a claim of any status, so the
  // stream's first event of the order is preceded by SUBMITTED.
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, kT2);
  EXPECT_EQ(ev[1].status, OrderEventStatus::FILLED);
  EXPECT_EQ(ev[1].fillQty, qty("0.15"));
  EXPECT_EQ(ev[1].fillPrice, price("44097.0"));
  EXPECT_TRUE(ev[1].isMaker);
}

TEST(HyperliquidUserStream, FillOfNoKnownOrderGoesToOnForeignFillOnly)
{
  Harness h;
  h.registerOrder(105, kCloidA, kOidA);
  h.goLive();

  h.feed(liveFrame({Fill{
      .time = kT4, .tid = kTid4, .oid = kOidForeign, .sz = "0.5", .px = "44053.0", .side = "A"}}));
  // An unknown cloid and an unknown oid: foreign as well.
  h.feed(liveFrame({Fill{.time = kT5,
                         .tid = kTid5,
                         .oid = kOidForeign + 1,
                         .sz = "0.2",
                         .px = "44060.0",
                         .cloid = kCloidUnknown}}));

  const auto f = h.rec.foreign();
  ASSERT_EQ(f.size(), 2u);
  EXPECT_EQ(f[0].tid, kTid4);
  EXPECT_EQ(f[0].oid, kOidForeign);
  EXPECT_EQ(f[0].time, kT4);
  EXPECT_EQ(f[0].sz, "0.5");
  EXPECT_EQ(f[0].px, "44053.0");
  EXPECT_EQ(f[0].side, "A");
  EXPECT_EQ(f[1].tid, kTid5);
  ASSERT_TRUE(f[1].cloid.has_value());
  EXPECT_EQ(*f[1].cloid, kCloidUnknown);
  EXPECT_TRUE(h.events().empty());
  EXPECT_EQ(h.tracker.get(105)->filled, Quantity{});
}

TEST(HyperliquidUserStream, FillsOnUserEventsAreIgnored)
{
  Harness h;
  const Order order = h.registerOrder(106, kCloidA, kOidA);
  h.goLive();

  // A foreign fill and a fill of our order, on userEvents only.
  h.feed(userEventFillsFrame(
      {foreign(kT4, kTid4),
       Fill{.time = kT5, .tid = kTid5, .oid = kOidA, .sz = "0.05", .cloid = kCloidA}}));
  EXPECT_TRUE(h.rec.foreign().empty());
  EXPECT_TRUE(h.events().empty());
  EXPECT_EQ(h.tracker.get(order.id)->filled, Quantity{});
  EXPECT_EQ(h.ledger->published(order.id), Quantity{});
  expectWatermark(h.stream->watermark(), kT0, {kTid0});

  // The same fills on userFills pass: the userEvents copies moved nothing.
  h.feed(liveFrame({foreign(kT4, kTid4)}));
  h.feed(
      liveFrame({Fill{.time = kT5, .tid = kTid5, .oid = kOidA, .sz = "0.05", .cloid = kCloidA}}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}));
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, kT5);
  EXPECT_EQ(ev[1].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(ev[1].fillQty, qty("0.05"));
  expectWatermark(h.stream->watermark(), kT5, {kTid5});

  // A userEvents fill newer than everything still passes nothing.
  h.feed(userEventFillsFrame({foreign(kT6, kTid6)}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}));
  expectWatermark(h.stream->watermark(), kT5, {kTid5});
}

TEST(HyperliquidUserStream, OpenPublishesAcceptedOncePerOrder)
{
  Harness h;
  const Order order = h.registerOrder(201, kCloidA, std::nullopt);
  h.goLive();

  h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
  h.feed(orderUpdateFrame(kOidA, kCloidA, "open", kT6));
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, kT5);
  EXPECT_EQ(ev[1].status, OrderEventStatus::ACCEPTED);
  EXPECT_EQ(ev[1].order.id, order.id);
}

TEST(HyperliquidUserStream, OpenOfATriggerOrderPublishesNothingAndTriggeredPublishesTriggered)
{
  Harness h;
  const Order order = h.registerOrder(202, kCloidA, kOidA, "0.2", OrderType::STOP_MARKET);
  h.goLive();

  h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
  EXPECT_TRUE(h.events().empty()) << "a trigger order was published PENDING_TRIGGER already";

  h.feed(orderUpdateFrame(kOidA, kCloidA, "triggered", kT6));
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, kT6);
  EXPECT_EQ(ev[1].status, OrderEventStatus::TRIGGERED);
  EXPECT_EQ(ev[1].order.id, order.id);
}

TEST(HyperliquidUserStream, EveryCancelStatusPublishesCanceledWithTheStatus)
{
  for (const char* status :
       {"canceled", "marginCanceled", "scheduledCancel", "internalCancel", "siblingFilledCanceled",
        "reduceOnlyCanceled", "liquidatedCanceled", "selfTradeCanceled", "openInterestCapCanceled",
        "vaultWithdrawalCanceled"})
  {
    SCOPED_TRACE(status);
    Harness h(resumeConfig(), 0);
    const Order order = h.registerOrder(203, kCloidA, kOidA);
    h.goLive();
    ASSERT_EQ(h.ledger->size(), 1u);

    h.feed(orderUpdateFrame(kOidA, kCloidA, status));
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 2u);
    expectSubmitted(ev[0], order.id, kT5);
    EXPECT_EQ(ev[1].status, OrderEventStatus::CANCELED);
    EXPECT_EQ(ev[1].order.id, order.id);
    EXPECT_EQ(ev[1].rejectReason, status);
    EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::CANCELED);
    EXPECT_EQ(h.ledger->size(), 0u) << "the ledger's entry is completed";
  }
}

TEST(HyperliquidUserStream, EveryRejectStatusPublishesRejectedWithTheStatus)
{
  for (const char* status : {"rejected", "perpMarginRejected", "iocCancelRejected",
                             "minTradeNtlRejected", "badAloPxRejected"})
  {
    SCOPED_TRACE(status);
    Harness h(resumeConfig(), 0);
    const Order order = h.registerOrder(204, kCloidA, kOidA);
    h.goLive();

    h.feed(orderUpdateFrame(kOidA, kCloidA, status));
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 2u);
    expectSubmitted(ev[0], order.id, kT5);
    EXPECT_EQ(ev[1].status, OrderEventStatus::REJECTED);
    EXPECT_EQ(ev[1].order.id, order.id);
    EXPECT_EQ(ev[1].rejectReason, status);
    EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::REJECTED);
    EXPECT_EQ(h.ledger->size(), 0u) << "the ledger's entry is completed";
  }
}

TEST(HyperliquidUserStream, FilledStatusPublishesNothingButCompletesTheLedgerEntry)
{
  Harness h(resumeConfig(), 0);
  const Order order = h.registerOrder(205, kCloidA, kOidA);
  h.goLive();

  h.feed(orderUpdateFrame(kOidA, kCloidA, "filled"));
  EXPECT_TRUE(h.events().empty());
  EXPECT_EQ(h.ledger->size(), 0u);
  EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::SUBMITTED)
      << "the fills tell the tracker, not the status";
}

TEST(HyperliquidUserStream, UnknownStatusPublishesNothing)
{
  Harness h(resumeConfig(), 0);
  const Order order = h.registerOrder(206, kCloidA, kOidA);
  h.goLive();

  h.feed(orderUpdateFrame(kOidA, kCloidA, "someFutureStatus"));
  EXPECT_TRUE(h.events().empty());
  EXPECT_EQ(h.ledger->size(), 1u) << "an unknown status ends nothing";
  EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::SUBMITTED);
}

TEST(HyperliquidUserStream, UpdatesOfOrdersTheLedgerDoesNotKnowPublishNothing)
{
  Harness h;
  h.goLive();
  for (const char* status : {"open", "triggered", "canceled", "rejected", "filled"})
  {
    h.feed(orderUpdateFrame(kOidForeign, std::nullopt, status));
  }
  h.feed(nonUserCancelFrame(kOidForeign));
  EXPECT_TRUE(h.events().empty());
  EXPECT_TRUE(h.rec.foreign().empty());
}

TEST(HyperliquidUserStream, NonUserCancelPublishesCanceled)
{
  Harness h(resumeConfig(), 0);
  const Order order = h.registerOrder(207, kCloidA, kOidA);
  h.goLive();

  h.feed(nonUserCancelFrame(kOidA));
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, std::nullopt);
  EXPECT_EQ(ev[1].status, OrderEventStatus::CANCELED);
  EXPECT_EQ(ev[1].order.id, order.id);
  EXPECT_EQ(ev[1].rejectReason, "nonUserCancel");
  EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::CANCELED);
  EXPECT_EQ(h.ledger->size(), 0u);
}

TEST(HyperliquidUserStream, AnOrderUpdateBindsItsOidSoReportsCarryingOnlyTheOidResolve)
{
  Harness h(resumeConfig(), 0);
  // The order request's answer has not bound an oid yet.
  const Order order = h.registerOrder(211, kCloidA, std::nullopt);
  h.goLive();
  ASSERT_FALSE(h.ledger->findByOid(kOidA).has_value());

  h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
  const auto bound = h.ledger->findByOid(kOidA);
  ASSERT_TRUE(bound.has_value()) << "the order update binds its oid to its cloid";
  EXPECT_EQ(bound->id, order.id);

  // A fill without a cloid resolves by the oid.
  h.feed(liveFrame({Fill{.time = kT4, .tid = kTid4, .oid = kOidA, .sz = "0.05"}}));
  // A nonUserCancel names only the oid.
  h.feed(nonUserCancelFrame(kOidA));

  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 4u);
  expectSubmitted(ev[0], order.id, kT5);
  EXPECT_EQ(ev[1].status, OrderEventStatus::ACCEPTED);
  EXPECT_EQ(ev[2].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(ev[2].order.id, order.id);
  EXPECT_EQ(ev[2].fillQty, qty("0.05"));
  EXPECT_EQ(ev[3].status, OrderEventStatus::CANCELED);
  EXPECT_EQ(ev[3].order.id, order.id);
  EXPECT_EQ(ev[3].rejectReason, "nonUserCancel");
  EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::CANCELED);
  EXPECT_EQ(h.ledger->size(), 0u);
  EXPECT_TRUE(h.rec.foreign().empty());
}

TEST(HyperliquidUserStream, ANonUserCancelThatResolvesToNoOrderIsDroppedAndTheOrderUpdateReportsIt)
{
  Harness h(resumeConfig(), 0);
  const Order order = h.registerOrder(212, kCloidA, std::nullopt);
  h.goLive();

  // The oid is not bound yet: the cancel resolves to nothing.
  h.feed(nonUserCancelFrame(kOidA));
  EXPECT_TRUE(h.events().empty());
  EXPECT_EQ(h.ledger->size(), 1u) << "nothing completed the entry";
  EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::SUBMITTED);
  EXPECT_TRUE(h.rec.foreign().empty());

  // The order update of the same cancel carries the cloid.
  h.feed(orderUpdateFrame(kOidA, kCloidA, "marginCanceled"));
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, kT5);
  EXPECT_EQ(ev[1].status, OrderEventStatus::CANCELED);
  EXPECT_EQ(ev[1].order.id, order.id);
  EXPECT_EQ(ev[1].rejectReason, "marginCanceled");
  EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::CANCELED);
  EXPECT_EQ(h.ledger->size(), 0u);
}

TEST(HyperliquidUserStream, AnOrderGetsOneTerminalEventWhicheverReportComesFirst)
{
  {
    SCOPED_TRACE("order update, then nonUserCancel");
    Harness h;
    const Order order = h.registerOrder(208, kCloidA, kOidA);
    h.goLive();
    h.feed(orderUpdateFrame(kOidA, kCloidA, "canceled"));
    h.feed(nonUserCancelFrame(kOidA));
    h.feed(orderUpdateFrame(kOidA, kCloidA, "canceled", kT6));
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 2u);
    expectSubmitted(ev[0], order.id, kT5);
    EXPECT_EQ(ev[1].status, OrderEventStatus::CANCELED);
    EXPECT_EQ(ev[1].order.id, order.id);
    EXPECT_EQ(ev[1].rejectReason, "canceled");
  }
  {
    SCOPED_TRACE("nonUserCancel, then order update");
    Harness h;
    const Order order = h.registerOrder(209, kCloidA, kOidA);
    h.goLive();
    h.feed(nonUserCancelFrame(kOidA));
    h.feed(orderUpdateFrame(kOidA, kCloidA, "marginCanceled"));
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 2u);
    expectSubmitted(ev[0], order.id, std::nullopt);
    EXPECT_EQ(ev[1].status, OrderEventStatus::CANCELED);
    EXPECT_EQ(ev[1].rejectReason, "nonUserCancel");
  }
  {
    SCOPED_TRACE("canceled, then rejected");
    Harness h;
    const Order order = h.registerOrder(210, kCloidA, kOidA);
    h.goLive();
    h.feed(orderUpdateFrame(kOidA, kCloidA, "canceled"));
    h.feed(orderUpdateFrame(kOidA, kCloidA, "rejected", kT6));
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 2u);
    expectSubmitted(ev[0], order.id, kT5);
    EXPECT_EQ(ev[1].status, OrderEventStatus::CANCELED);
  }
}

TEST(HyperliquidUserStream, FundingAndLiquidationReachTheirHandlers)
{
  Harness h;
  h.goLive();
  h.feed(kFundingFrame);
  h.feed(kLiquidationFrame);

  const auto fundings = h.rec.fundings();
  ASSERT_EQ(fundings.size(), 1u);
  EXPECT_EQ(fundings[0].time, 1789516800000);
  EXPECT_EQ(fundings[0].coin, "BTC");
  EXPECT_EQ(fundings[0].usdc, "-37.041346");
  EXPECT_EQ(fundings[0].szi, "3.64056");
  EXPECT_EQ(fundings[0].fundingRate, "0.0000122656");

  const auto liqs = h.rec.liquidations();
  ASSERT_EQ(liqs.size(), 1u);
  EXPECT_EQ(liqs[0].lid, 40531721u);
  EXPECT_EQ(liqs[0].liquidator, addr(2));
  EXPECT_EQ(liqs[0].liquidated_user, kUser);
  EXPECT_EQ(liqs[0].liquidated_ntl_pos, "203622.52937");

  EXPECT_TRUE(h.events().empty());
  EXPECT_TRUE(h.rec.foreign().empty());
}

TEST(HyperliquidUserStream, TwapSliceFillsAndHistoryReachTheirHandlers)
{
  Harness h;
  h.goLive();
  h.feed(kTwapSliceFrame);
  h.feed(kTwapHistoryFrame);

  const auto slices = h.rec.twapFills();
  ASSERT_EQ(slices.size(), 1u);
  EXPECT_EQ(slices[0].twapId, 2203348u);
  EXPECT_EQ(slices[0].fill.tid, 694260668855648u);
  EXPECT_EQ(slices[0].fill.sz, "0.00025");
  EXPECT_EQ(slices[0].fill.px, "77722.0");

  const auto history = h.rec.twapUpdates();
  ASSERT_EQ(history.size(), 1u);
  EXPECT_EQ(history[0].time, 1759885035);
  EXPECT_EQ(history[0].state.coin, "XPL");
  EXPECT_EQ(history[0].status.status, "finished");

  EXPECT_TRUE(h.events().empty());
  EXPECT_TRUE(h.rec.foreign().empty());
}

TEST(HyperliquidUserStream, ATwapSliceMovesThePositionThroughOnForeignFillOnly)
{
  Harness h;
  h.goLive();

  Fill slice{.time = kT4, .tid = kTid4, .oid = 541191825165, .sz = "0.00025", .px = "77722.0"};
  slice.hashDigit = '0';

  // The slice on its own feed is bookkeeping: no position change, no
  // watermark move.
  h.feed(twapSliceFrame(slice, 2203348));
  const auto slices = h.rec.twapFills();
  ASSERT_EQ(slices.size(), 1u);
  EXPECT_EQ(slices[0].fill.tid, kTid4);
  EXPECT_EQ(slices[0].twapId, 2203348u);
  EXPECT_TRUE(h.rec.foreign().empty());
  expectWatermark(h.stream->watermark(), kT0, {kTid0});

  // The same fill on userFills is the position change.
  h.feed(liveFrame({slice}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}));
  EXPECT_EQ(h.rec.twapFills().size(), 1u);
  expectWatermark(h.stream->watermark(), kT4, {kTid4});

  // In the other order: a slice whose userFills copy came first.
  Fill slice2 = slice;
  slice2.time = kT5;
  slice2.tid = kTid5;
  h.feed(liveFrame({slice2}));
  h.feed(twapSliceFrame(slice2, 2203348));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4, kTid5}));
  EXPECT_EQ(h.rec.twapFills().size(), 2u);
  EXPECT_TRUE(h.events().empty());
}

TEST(HyperliquidUserStream, TheOtherFeedsSnapshotsReachTheirHandlersAgainOnEveryResubscription)
{
  Harness h;
  h.goLive();

  const std::string ledgerSnapshot = std::string{kLedgerFrame}.replace(
      kLedgerFrame.find(R"("user":)"), 0, R"("isSnapshot":true,)");
  const std::string historySnapshot = std::string{kTwapHistoryFrame}.replace(
      kTwapHistoryFrame.find(R"("user":)"), 0, R"("isSnapshot":true,)");
  Fill slice{.time = kBeforeT0, .tid = kTidOld, .oid = 541191825165, .sz = "0.00025"};
  const std::string sliceSnapshot = twapSliceFrame(slice, 2203348, true);

  h.feed(ledgerSnapshot);
  h.feed(historySnapshot);
  h.feed(sliceSnapshot);
  h.ws->handleClose(1006, "connection lost");
  h.ws->handleOpen();
  h.feed(ledgerSnapshot);
  h.feed(historySnapshot);
  h.feed(sliceSnapshot);

  const auto ledger = h.rec.ledger();
  ASSERT_EQ(ledger.size(), 4u);
  EXPECT_EQ(ledger[0].hash, ledger[2].hash);
  EXPECT_EQ(ledger[1].hash, ledger[3].hash);
  EXPECT_EQ(h.rec.twapUpdates().size(), 2u);
  const auto slices = h.rec.twapFills();
  ASSERT_EQ(slices.size(), 2u);
  EXPECT_EQ(slices[0].fill.tid, kTidOld);
  EXPECT_EQ(slices[1].fill.tid, kTidOld);
  EXPECT_TRUE(h.rec.foreign().empty());
  expectWatermark(h.stream->watermark(), kT0, {kTid0});
}

TEST(HyperliquidUserStream, AccountStateAndLedgerUpdatesReachTheirHandlers)
{
  Harness h;
  h.goLive();
  h.feed(kClearinghouseFrame);
  h.feed(kSpotStateFrame);
  h.feed(kLedgerFrame);

  const auto chs = h.rec.clearinghouse();
  ASSERT_EQ(chs.size(), 1u);
  EXPECT_EQ(chs[0].time, 1796440784279);
  EXPECT_EQ(chs[0].marginSummary.accountValue, "25043.961183");
  ASSERT_EQ(chs[0].assetPositions.size(), 1u);

  const auto spot = h.rec.spot();
  ASSERT_EQ(spot.size(), 1u);
  ASSERT_EQ(spot[0].balances.size(), 2u);

  const auto ledger = h.rec.ledger();
  ASSERT_EQ(ledger.size(), 2u) << "one call per ledger update";
  EXPECT_EQ(ledger[0].time, 1776101014978);
  EXPECT_EQ(ledger[0].hash, hash('a'));
  EXPECT_EQ(ledger[1].time, 1776101014999);
}

// No resumeFrom: start() asks for the account's most recent fills, which are
// history and not passed on. The watermark becomes the newest of them (time
// and every trade id at it). The snapshot, the venue's replay of the same
// history, waits for that answer and is judged against it.
TEST(HyperliquidUserStream, WithoutResumeTheMostRecentFillsAreDroppedAndSetTheWatermark)
{
  Harness h(baseConfig());
  const Order order = h.registerOrder(301, kCloidA, kOidA);
  ASSERT_TRUE(h.stream->start());
  ASSERT_TRUE(h.transport->waitFor(1));
  expectUserFills(*h.transport, 0);
  EXPECT_TRUE(h.stream->catchingUp());
  h.ws->handleOpen();
  h.feed(
      subscriptionAck(R"({"type":"userFills","user":")" + kUser + R"(","aggregateByTime":false})"));

  const std::vector<Fill> history{
      foreign(kT0, kTid0),
      foreign(kT0, kTid0b),
      Fill{.time = kT1, .tid = kTid1, .oid = kOidA, .sz = "0.05", .cloid = kCloidA},
      foreign(kT2, kTid2),
      foreign(kT3, kTid3),
      foreign(kT3, kTid3 + 7)};
  h.feed(snapshotFrame(history));
  EXPECT_TRUE(h.rec.foreign().empty());
  EXPECT_TRUE(h.stream->catchingUp());

  h.transport->answer(0, fillArray(history));
  EXPECT_TRUE(h.rec.foreign().empty());
  EXPECT_TRUE(h.events().empty());
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.transport->count(), 1u) << "with no watermark to resume from there is no gap";
  expectWatermark(h.stream->watermark(), kT3, {kTid3, kTid3 + 7});
  EXPECT_EQ(h.tracker.get(order.id)->filled, Quantity{});

  // Live: a fill of the snapshot again, one older than it, then new ones.
  h.feed(liveFrame({foreign(kT2, kTid2)}));
  h.feed(liveFrame({foreign(kT2, kTid2 + 3)}));
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  EXPECT_TRUE(h.rec.foreign().empty());

  h.feed(liveFrame({foreign(kT3, kTid3 + 11)}));
  expectWatermark(h.stream->watermark(), kT3, {kTid3, kTid3 + 7, kTid3 + 11});
  h.feed(
      liveFrame({Fill{.time = kT4, .tid = kTid4, .oid = kOidA, .sz = "0.05", .cloid = kCloidA}}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid3 + 11}));
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 2u);
  expectSubmitted(ev[0], order.id, kT4);
  EXPECT_EQ(ev[1].status, OrderEventStatus::PARTIALLY_FILLED);
  expectWatermark(h.stream->watermark(), kT4, {kTid4});
}

TEST(HyperliquidUserStream, WithoutResumeAnAccountWithNoFillsLeavesTheWatermarkAtZero)
{
  Harness h(baseConfig());
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({}));
  ASSERT_TRUE(h.transport->waitFor(1));
  expectUserFills(*h.transport, 0);
  h.transport->answer(0, "[]");

  expectWatermark(h.stream->watermark(), 0, {});
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.transport->count(), 1u);

  h.feed(liveFrame({foreign(kT1, kTid1)}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1}));
  expectWatermark(h.stream->watermark(), kT1, {kTid1});
  EXPECT_TRUE(h.rec.lost().empty());
}

TEST(HyperliquidUserStream, WithoutResumeAReconnectClosesTheGapFromTheFirstAnswer)
{
  Harness h(baseConfig());
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
  ASSERT_TRUE(h.transport->waitFor(1));
  h.transport->answer(0, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
  ASSERT_EQ(h.transport->count(), 1u);
  h.feed(liveFrame({foreign(kT2, kTid2)}));
  expectWatermark(h.stream->watermark(), kT2, {kTid2});

  h.ws->handleClose(1006, "connection lost");
  h.ws->handleOpen();
  h.feed(snapshotFrame(
      {foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2), foreign(kT4, kTid4)}));
  ASSERT_TRUE(h.transport->waitFor(2));
  expectFillsByTime(*h.transport, 1, kT2);
  EXPECT_TRUE(h.stream->catchingUp());

  h.transport->answer(1,
                      fillArray({foreign(kT2, kTid2), foreign(kT3, kTid3), foreign(kT4, kTid4)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid2, kTid3, kTid4}));
  expectWatermark(h.stream->watermark(), kT4, {kTid4});
}

TEST(HyperliquidUserStream, WithResumeTheSnapshotWaitsForTheGapAndEverythingGoesOutInTimeOrder)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  const Order order = h.registerOrder(302, kCloidA, kOidA);
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  expectWatermark(h.stream->watermark(), kT0, {kTid0});
  // The gap is closed from the watermark at once, without waiting for the
  // snapshot; the snapshot then starts it over.
  ASSERT_TRUE(h.transport->waitFor(1));
  expectFillsByTime(*h.transport, 0, kT0);
  EXPECT_TRUE(h.stream->catchingUp());

  // The snapshot: one fill older than the watermark, one the gap answer
  // also holds, then two newer ones (one of them of our order).
  h.feed(snapshotFrame({foreign(kBeforeT0, kTidOld), foreign(kT3, kTid3),
                        Fill{.time = kT4,
                             .tid = kTid4,
                             .oid = kOidA,
                             .sz = "0.15",
                             .px = "44099.0",
                             .crossed = false,
                             .cloid = kCloidA},
                        foreign(kT5, kTid5)}));
  ASSERT_TRUE(h.transport->waitFor(2));
  expectFillsByTime(*h.transport, 1, kT0);
  EXPECT_TRUE(h.stream->catchingUp());
  EXPECT_TRUE(h.rec.foreign().empty()) << "nothing of the snapshot before the gap is closed";
  EXPECT_TRUE(h.events().empty());
  expectWatermark(h.stream->watermark(), kT0, {kTid0});

  // Live fills while the request is out are held back too.
  h.feed(liveFrame({foreign(kT7, kTid7)}));
  EXPECT_TRUE(h.stream->catchingUp());
  EXPECT_TRUE(h.rec.foreign().empty());
  EXPECT_TRUE(h.events().empty());
  expectWatermark(h.stream->watermark(), kT0, {kTid0});

  // The venue's fills since the watermark, oldest first: the watermark's own
  // fill, another at the same millisecond, our order's first fill, and two
  // more, the last of which the snapshot repeats.
  h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT0, kTid0b),
                                    Fill{.time = kT1,
                                         .tid = kTid1,
                                         .oid = kOidA,
                                         .sz = "0.05",
                                         .px = "44098.0",
                                         .cloid = kCloidA},
                                    foreign(kT2, kTid2), foreign(kT3, kTid3)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid0b, kTid2, kTid3, kTid5, kTid7}));
  expectTimeOrderedUnique(h.rec.foreign());
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 3u);
  expectSubmitted(ev[0], order.id, kT1);
  EXPECT_EQ(ev[1].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(ev[1].fillQty, qty("0.05"));
  EXPECT_EQ(ev[1].exchangeTsNs.raw(), kT1 * 1'000'000);
  EXPECT_EQ(ev[2].status, OrderEventStatus::FILLED);
  EXPECT_EQ(ev[2].fillQty, qty("0.15"));
  EXPECT_EQ(ev[2].exchangeTsNs.raw(), kT4 * 1'000'000);
  EXPECT_EQ(h.tracker.get(order.id)->filled, qty("0.2"));
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_EQ(h.transport->count(), 2u) << "an answer under the page size is the whole gap";
  expectWatermark(h.stream->watermark(), kT7, {kTid7});

  h.feed(liveFrame({foreign(kT8, kTid8)}));
  EXPECT_EQ(h.rec.foreignTids().back(), kTid8);
  expectWatermark(h.stream->watermark(), kT8, {kTid8});
}

TEST(HyperliquidUserStream, AtTheWatermarkTimeOnlyTradeIdsNotSeenPass)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kT0, kTid0), foreign(kT0, kTid0b)}));
  ASSERT_TRUE(h.transport->waitFor(2));
  h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT0, kTid0b)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid0b}));
  expectWatermark(h.stream->watermark(), kT0, {kTid0, kTid0b});

  // Live, at the same millisecond: both seen ids drop, a third passes.
  h.feed(liveFrame({foreign(kT0, kTid0), foreign(kT0, kTid0b), foreign(kT0, kTid0 + 5)}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid0b, kTid0 + 5}));
  expectWatermark(h.stream->watermark(), kT0, {kTid0, kTid0b, kTid0 + 5});

  // Older than the watermark: dropped whatever its id.
  h.feed(liveFrame({foreign(kT0 - 1, kTidOld2)}));
  EXPECT_EQ(h.rec.foreignTids().size(), 2u);
}

std::vector<Fill> fillRange(int64_t firstTime, uint64_t firstTid, size_t n, int64_t step)
{
  std::vector<Fill> fills;
  fills.reserve(n);
  for (size_t i = 0; i < n; ++i)
  {
    Fill f = foreign(firstTime + static_cast<int64_t>(i) * step,
                     firstTid + static_cast<uint64_t>(i) * 104729);
    f.sz = "0.00011";
    fills.push_back(std::move(f));
  }
  return fills;
}

TEST(HyperliquidUserStream, AFullPageLeadsToAnotherRequestFromItsLastFillsTime)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();

  // A page of 2000, oldest first: the watermark's own fill, then 1999 newer
  // ones, the last two at one millisecond.
  std::vector<Fill> page1{foreign(kT0, kTid0)};
  for (auto& f : fillRange(kT0 + 1, 600000000000000, 1999, 10))
  {
    page1.push_back(std::move(f));
  }
  page1.back().time = page1[page1.size() - 2].time;
  ASSERT_EQ(page1.size(), 2000u);
  const int64_t lastTime = page1.back().time;

  const Fill snap0 = foreign(lastTime + 5000, 700000000000001);
  const Fill snap1 = foreign(lastTime + 6000, 700000000000002);
  h.feed(snapshotFrame({snap0, snap1}));
  ASSERT_TRUE(h.transport->waitFor(2));
  expectFillsByTime(*h.transport, 1, kT0);

  h.transport->answer(1, fillArray(page1));
  ASSERT_TRUE(h.transport->waitFor(3));
  expectFillsByTime(*h.transport, 2, lastTime);
  EXPECT_TRUE(h.stream->catchingUp());
  EXPECT_TRUE(h.rec.lost().empty()) << "the first page reached back to the watermark";

  // The next page starts at that millisecond: the venue repeats the two
  // fills at it, adds a third it had cut, then the rest up to the snapshot.
  const Fill cut = foreign(lastTime, 650000000000003);
  const Fill after = foreign(lastTime + 7, 650000000000004);
  h.transport->answer(2, fillArray({page1[page1.size() - 2], page1.back(), cut, after, snap0}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  EXPECT_EQ(h.transport->count(), 3u);
  const auto passed = h.rec.foreign();
  ASSERT_EQ(passed.size(), 1999u + 2u + 2u);
  expectTimeOrderedUnique(passed);
  EXPECT_EQ(passed.front().tid, page1[1].tid);
  EXPECT_EQ(passed[1998].tid, page1.back().tid);
  EXPECT_EQ(passed[1999].tid, cut.tid);
  EXPECT_EQ(passed[2000].tid, after.tid);
  EXPECT_EQ(passed[2001].tid, snap0.tid);
  EXPECT_EQ(passed[2002].tid, snap1.tid);
  EXPECT_TRUE(h.rec.lost().empty());
  expectWatermark(h.stream->watermark(), snap1.time, {snap1.tid});
}

TEST(HyperliquidUserStream, AFullPageThatReachesTheSnapshotsOldestFillIsTheLastPage)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();

  std::vector<Fill> page{foreign(kT0, kTid0)};
  for (auto& f : fillRange(kT0 + 1, 610000000000000, 1999, 10))
  {
    page.push_back(std::move(f));
  }
  ASSERT_EQ(page.size(), 2000u);

  // The snapshot's oldest fill is inside the page: the snapshot covers the
  // rest.
  const Fill newer = foreign(page.back().time + 3000, 620000000000001);
  h.feed(snapshotFrame({page[1500], page[1999], newer}));
  ASSERT_TRUE(h.transport->waitFor(2));
  h.transport->answer(1, fillArray(page));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  EXPECT_EQ(h.transport->count(), 2u) << "no page after the one that reached the snapshot";
  const auto passed = h.rec.foreign();
  ASSERT_EQ(passed.size(), 1999u + 1u);
  expectTimeOrderedUnique(passed);
  EXPECT_EQ(passed.front().tid, page[1].tid);
  EXPECT_EQ(passed[1998].tid, page.back().tid);
  EXPECT_EQ(passed.back().tid, newer.tid);
  EXPECT_TRUE(h.rec.lost().empty());
  expectWatermark(h.stream->watermark(), newer.time, {newer.tid});
}

TEST(HyperliquidUserStream, ThreeFailedRequestsReportTheFillsLostAndCarryOnFromTheSnapshot)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kBeforeT0, kTidOld), foreign(kT4, kTid4), foreign(kT5, kTid5)}));

  ASSERT_TRUE(h.transport->waitFor(2));
  expectFillsByTime(*h.transport, 1, kT0);
  h.transport->fail(1, "HTTP 500: null");
  h.feed(liveFrame({foreign(kT7, kTid7)}));
  EXPECT_TRUE(h.stream->catchingUp());
  EXPECT_TRUE(h.rec.lost().empty()) << "one failure is retried";

  ASSERT_TRUE(h.transport->waitFor(3));
  expectFillsByTime(*h.transport, 2, kT0);
  h.transport->fail(2, "connect timeout");
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_TRUE(h.rec.foreign().empty());

  ASSERT_TRUE(h.transport->waitFor(4));
  expectFillsByTime(*h.transport, 3, kT0);
  h.transport->fail(3, "connect timeout");
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  const auto lost = h.rec.lost();
  ASSERT_EQ(lost.size(), 1u);
  EXPECT_EQ(lost[0].fromMs, kT0);
  EXPECT_EQ(lost[0].toMs, kT4) << "the window ends at the first fill passed on after the gap";
  EXPECT_FALSE(lost[0].reason.empty());
  EXPECT_EQ(h.transport->count(), 4u) << "no fourth attempt after the snapshot's three";

  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4, kTid5, kTid7}));
  expectWatermark(h.stream->watermark(), kT7, {kTid7});
}

TEST(HyperliquidUserStream, ACappedAnswerNewerThanTheWatermarkReportsTheFillsLost)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();

  // The venue no longer reaches back to the watermark: a full page whose
  // oldest fill is newer than it.
  const std::vector<Fill> page = fillRange(kT1, 800000000000000, 2000, 10);
  const Fill snap0 = foreign(page.back().time + 5000, 810000000000001);
  const Fill snap1 = foreign(page.back().time + 6000, 810000000000002);
  h.feed(snapshotFrame({foreign(kBeforeT0, kTidOld), snap0, snap1}));
  ASSERT_TRUE(h.transport->waitFor(2));
  expectFillsByTime(*h.transport, 1, kT0);
  h.transport->answer(1, fillArray(page));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  EXPECT_EQ(h.transport->count(), 2u) << "the page reaches the snapshot's oldest fill";
  const auto lost = h.rec.lost();
  ASSERT_EQ(lost.size(), 1u);
  EXPECT_EQ(lost[0].fromMs, kT0);
  EXPECT_EQ(lost[0].toMs, page.front().time);
  EXPECT_FALSE(lost[0].reason.empty());

  // The fetched fills are passed on all the same, then the snapshot's.
  const auto passed = h.rec.foreign();
  ASSERT_EQ(passed.size(), 2000u + 2u);
  expectTimeOrderedUnique(passed);
  EXPECT_EQ(passed.front().tid, page.front().tid);
  EXPECT_EQ(passed[1999].tid, page.back().tid);
  EXPECT_EQ(passed[2000].tid, snap0.tid);
  EXPECT_EQ(passed[2001].tid, snap1.tid);
  expectWatermark(h.stream->watermark(), snap1.time, {snap1.tid});
}

// The history-loss rule: the watermark has trade ids, and the first page
// does not begin with a fill at the watermark's time carrying one of them.
struct LossCase
{
  const char* name;
  HyperliquidFillWatermark resume;
  std::vector<Fill> firstPage;
  std::optional<Lost> lost;  // reason not compared
  std::vector<uint64_t> passed;
};

TEST(HyperliquidUserStream, TheFirstPageDecidesWhetherFillsWereLost)
{
  const std::vector<LossCase> cases = {
      {"begins with the watermark's fill",
       {kT0, {kTid0}},
       {foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2)},
       std::nullopt,
       {kTid1, kTid2, kTid4}},
      {"begins with one of the watermark's fills",
       {kT0, {kTid0b, kTid0}},
       {foreign(kT0, kTid0), foreign(kT1, kTid1)},
       std::nullopt,
       {kTid1, kTid4}},
      {"begins after the watermark's time",
       {kT0, {kTid0}},
       {foreign(kT1, kTid1), foreign(kT2, kTid2)},
       Lost{kT0, kT1, {}},
       {kTid1, kTid2, kTid4}},
      {"begins at the watermark's time with another trade id",
       {kT0, {kTid0}},
       {foreign(kT0, kTid0b), foreign(kT1, kTid1)},
       Lost{kT0, kT0, {}},
       {kTid0b, kTid1, kTid4}},
      {"a watermark without trade ids",
       {kT0, {}},
       {foreign(kT1, kTid1), foreign(kT2, kTid2)},
       std::nullopt,
       {kTid1, kTid2, kTid4}},
  };
  for (const auto& tc : cases)
  {
    SCOPED_TRACE(tc.name);
    HyperliquidUserStreamConfig c = baseConfig();
    c.resumeFrom = tc.resume;
    Harness h(c);
    // Every handler call in order, to see that the loss is reported before
    // the fills it precedes.
    std::vector<std::string> order;
    h.rec.foreignHook = [&](const hl::UserFill& f)
    {
      order.push_back((h.rec.lost().empty() ? "fill " : "fill after loss ") +
                      std::to_string(f.tid));
    };
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    h.feed(snapshotFrame({foreign(kT4, kTid4)}));
    ASSERT_TRUE(h.transport->waitFor(2));
    expectFillsByTime(*h.transport, 1, kT0);
    h.transport->answer(1, fillArray(tc.firstPage));
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return !h.stream->catchingUp();
        }));

    EXPECT_EQ(h.rec.foreignTids(), tc.passed);
    const auto lost = h.rec.lost();
    if (tc.lost)
    {
      ASSERT_EQ(lost.size(), 1u);
      EXPECT_EQ(lost[0].fromMs, tc.lost->fromMs);
      EXPECT_EQ(lost[0].toMs, tc.lost->toMs);
      EXPECT_FALSE(lost[0].reason.empty());
      ASSERT_FALSE(order.empty());
      EXPECT_EQ(order.front(), "fill after loss " + std::to_string(tc.passed.front()));
    }
    else
    {
      EXPECT_TRUE(lost.empty());
    }
    EXPECT_EQ(h.transport->count(), 2u);
    expectWatermark(h.stream->watermark(), kT4, {kTid4});
  }
}

TEST(HyperliquidUserStream, AReconnectClosesTheGapFromTheCurrentWatermarkAndRepeatsNothing)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();

  h.feed(snapshotFrame({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2)}));
  ASSERT_TRUE(h.transport->waitFor(2));
  h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid3}));
  expectWatermark(h.stream->watermark(), kT3, {kTid3});

  h.socket->clear();
  h.ws->handleClose(1006, "connection lost");
  h.ws->handleOpen();
  EXPECT_EQ(typesOf(subscriptionsIn(h.socket->sent()), "subscribe").count("userFills"), 1u);

  // The new snapshot repeats everything passed on and adds what happened
  // while the connection was down.
  h.feed(snapshotFrame({foreign(kT1, kTid1), foreign(kT2, kTid2), foreign(kT3, kTid3),
                        foreign(kT5, kTid5), foreign(kT6, kTid6)}));
  ASSERT_TRUE(h.transport->waitFor(3));
  expectFillsByTime(*h.transport, 2, kT3);
  EXPECT_TRUE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreignTids().size(), 3u);

  h.feed(liveFrame({foreign(kT7, kTid7)}));
  EXPECT_EQ(h.rec.foreignTids().size(), 3u);

  h.transport->answer(2, fillArray({foreign(kT3, kTid3), foreign(kT4, kTid4), foreign(kT5, kTid5),
                                    foreign(kT6, kTid6)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  EXPECT_EQ(h.rec.foreignTids(),
            (std::vector<uint64_t>{kTid1, kTid2, kTid3, kTid4, kTid5, kTid6, kTid7}));
  expectTimeOrderedUnique(h.rec.foreign());
  EXPECT_TRUE(h.rec.lost().empty());
  expectWatermark(h.stream->watermark(), kT7, {kTid7});
}

TEST(HyperliquidUserStream, ASecondSnapshotWhileTheGapIsOpenDiscardsThePendingAnswerAndStartsOver)
{
  for (const bool staleFails : {false, true})
  {
    SCOPED_TRACE(staleFails ? "the discarded request fails" : "the discarded request answers");
    Harness h(resumeConfig(kT0, {kTid0}));
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();

    // Request 0 is the gap start() opened; the first snapshot started it over.
    h.feed(snapshotFrame({foreign(kT2, kTid2)}));
    ASSERT_TRUE(h.transport->waitFor(2));
    expectFillsByTime(*h.transport, 0, kT0);
    expectFillsByTime(*h.transport, 1, kT0);
    h.feed(liveFrame({foreign(kT3, kTid3)}));

    h.ws->handleClose(1006, "connection lost");
    h.ws->handleOpen();
    h.feed(snapshotFrame({foreign(kT2, kTid2), foreign(kT3, kTid3), foreign(kT4, kTid4)}));
    ASSERT_TRUE(h.transport->waitFor(3));
    expectFillsByTime(*h.transport, 2, kT0);
    EXPECT_TRUE(h.stream->catchingUp());

    // The earlier requests' outcomes change nothing, and a failure of one is
    // not retried.
    for (size_t stale : {size_t{0}, size_t{1}})
    {
      if (staleFails)
      {
        h.transport->fail(stale, "connect timeout");
      }
      else
      {
        h.transport->answer(stale, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1),
                                              foreign(kT1, kTidOld), foreign(kT2, kTid2)}));
      }
    }
    EXPECT_TRUE(h.rec.foreign().empty());
    EXPECT_TRUE(h.rec.lost().empty());
    EXPECT_TRUE(h.stream->catchingUp());
    EXPECT_EQ(h.transport->count(), 3u);
    expectWatermark(h.stream->watermark(), kT0, {kTid0});

    h.transport->answer(2, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2),
                                      foreign(kT3, kTid3)}));
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return !h.stream->catchingUp();
        }));

    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid3, kTid4}));
    EXPECT_TRUE(h.rec.lost().empty());
    EXPECT_EQ(h.transport->count(), 3u);
    expectWatermark(h.stream->watermark(), kT4, {kTid4});
  }
}

TEST(HyperliquidUserStream, StopFromInsideAHandlerReturnsAtOnceAndNothingRunsAfterIt)
{
  {
    SCOPED_TRACE("on the websocket's thread");
    Harness h;
    h.goLive();
    bool returned = false;
    h.rec.foreignHook = [&](const hl::UserFill&)
    {
      if (!returned)
      {
        h.stream->stop();
        returned = true;
      }
    };
    h.socket->clear();

    h.feed(liveFrame({foreign(kT4, kTid4), foreign(kT5, kTid5)}));
    EXPECT_TRUE(returned);
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}));
    expectWatermark(h.stream->watermark(), kT4, {kTid4});
    EXPECT_EQ(typesOf(subscriptionsIn(h.socket->sent()), "unsubscribe").size(), 8u);

    h.feed(liveFrame({foreign(kT6, kTid6)}));
    h.feed(kClearinghouseFrame);
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}));
    EXPECT_TRUE(h.rec.clearinghouse().empty());
  }
  {
    SCOPED_TRACE("on the info transport's thread");
    Harness h(resumeConfig(kT0, {kTid0}));
    bool returned = false;
    h.rec.foreignHook = [&](const hl::UserFill&)
    {
      if (!returned)
      {
        h.stream->stop();
        returned = true;
      }
    };
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    h.feed(snapshotFrame({foreign(kT4, kTid4)}));
    ASSERT_TRUE(h.transport->waitFor(2));

    std::thread infoThread(
        [&]
        {
          h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1),
                                            foreign(kT2, kTid2), foreign(kT3, kTid3)}));
        });
    infoThread.join();

    EXPECT_TRUE(returned);
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1}));
    EXPECT_FALSE(h.stream->catchingUp());
    EXPECT_TRUE(h.rec.lost().empty());
    EXPECT_EQ(h.transport->count(), 2u);
    expectWatermark(h.stream->watermark(), kT1, {kTid1});
  }
}

TEST(HyperliquidUserStream, HandlersNeverOverlapWhileTheGapAnswerAndFramesArriveTogether)
{
  Harness h(resumeConfig(kT0, {kTid0}), 250'000, 20us);
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();

  std::vector<Fill> gap{foreign(kT0, kTid0)};
  for (auto& f : fillRange(kT0 + 1, 900000000000000, 300, 3))
  {
    gap.push_back(std::move(f));
  }
  const int64_t snapTime = gap.back().time + 100;
  h.feed(snapshotFrame({foreign(snapTime, 910000000000001)}));
  ASSERT_TRUE(h.transport->waitFor(2));
  const std::string answer = fillArray(gap);

  constexpr int kFrames = 200;
  std::latch go(2);
  std::thread infoThread(
      [&]
      {
        go.arrive_and_wait();
        h.transport->answer(1, answer);
      });

  go.arrive_and_wait();
  for (int i = 0; i < kFrames; ++i)
  {
    h.feed(kClearinghouseFrame);
    h.feed(kFundingFrame);
    h.feed(liveFrame({foreign(snapTime + 1000 + i, 920000000000000 + static_cast<uint64_t>(i))}));
  }
  infoThread.join();
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));

  EXPECT_EQ(h.rec.overlaps(), 0) << "two handlers of the stream ran at once";
  EXPECT_EQ(h.rec.clearinghouse().size(), static_cast<size_t>(kFrames));
  EXPECT_EQ(h.rec.fundings().size(), static_cast<size_t>(kFrames));
  const auto passed = h.rec.foreign();
  EXPECT_EQ(passed.size(), 300u + 1u + kFrames);
  expectTimeOrderedUnique(passed);
}

TEST(HyperliquidUserStream, AGapAnswerArrivingAfterStopPublishesNothing)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  h.registerOrder(401, kCloidA, kOidA);
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kT4, kTid4)}));
  h.feed(liveFrame({foreign(kT5, kTid5)}));
  ASSERT_TRUE(h.transport->waitFor(2));

  h.stream->stop();
  for (size_t i : {size_t{0}, size_t{1}})
  {
    h.transport->answer(
        i,
        fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1),
                   Fill{.time = kT2, .tid = kTid2, .oid = kOidA, .sz = "0.05", .cloid = kCloidA}}));
  }
  h.feed(liveFrame({foreign(kT6, kTid6)}));
  std::this_thread::sleep_for(50ms);

  EXPECT_TRUE(h.rec.foreign().empty());
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_TRUE(h.events().empty());
  EXPECT_EQ(h.transport->count(), 2u);
  expectWatermark(h.stream->watermark(), kT0, {kTid0});
}

TEST(HyperliquidUserStream, StopWaitsForARunningHandlerAndNoneRunsAfterIt)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  std::mutex m;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  h.rec.foreignHook = [&](const hl::UserFill&)
  {
    std::unique_lock<std::mutex> lock(m);
    if (!entered)
    {
      entered = true;
      cv.notify_all();
      cv.wait(lock,
              [&]
              {
                return release;
              });
    }
  };

  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kT4, kTid4)}));
  ASSERT_TRUE(h.transport->waitFor(2));

  std::thread infoThread(
      [&]
      {
        h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1),
                                          foreign(kT2, kTid2), foreign(kT3, kTid3)}));
      });
  {
    std::unique_lock<std::mutex> lock(m);
    ASSERT_TRUE(cv.wait_for(lock, 10s,
                            [&]
                            {
                              return entered;
                            }));
  }

  std::atomic<bool> stopped{false};
  std::atomic<size_t> countAtStop{0};
  std::thread stopper(
      [&]
      {
        h.stream->stop();
        countAtStop.store(h.rec.foreignCount());
        stopped.store(true);
      });
  std::this_thread::sleep_for(100ms);
  EXPECT_FALSE(stopped.load()) << "stop() returned while a handler was running";

  {
    std::lock_guard<std::mutex> lock(m);
    release = true;
  }
  cv.notify_all();
  stopper.join();
  infoThread.join();
  EXPECT_TRUE(stopped.load());
  EXPECT_EQ(h.rec.foreignCount(), countAtStop.load()) << "a handler ran after stop() returned";
  EXPECT_EQ(h.rec.overlaps(), 0);
}

// Holds the first handler call that passes through it until release().
class Gate
{
 public:
  void pass()
  {
    std::unique_lock<std::mutex> lock(_m);
    if (_entered)
    {
      return;
    }
    _entered = true;
    _cv.notify_all();
    _cv.wait(lock,
             [&]
             {
               return _released;
             });
  }

  bool waitEntered(std::chrono::milliseconds timeout = 10s)
  {
    std::unique_lock<std::mutex> lock(_m);
    return _cv.wait_for(lock, timeout,
                        [&]
                        {
                          return _entered;
                        });
  }

  void release()
  {
    {
      std::lock_guard<std::mutex> lock(_m);
      _released = true;
    }
    _cv.notify_all();
  }

 private:
  std::mutex _m;
  std::condition_variable _cv;
  bool _entered{false};
  bool _released{false};
};

HyperliquidUserStreamConfig boundedConfig(size_t maxQueued, std::chrono::milliseconds wait)
{
  HyperliquidUserStreamConfig c = resumeConfig(kT0, {kTid0});
  c.maxQueued = maxQueued;
  c.queueFullWait = wait;
  return c;
}

// The info transport's thread runs the queue and is held inside the first
// fill of the gap's answer (kTid1, request 1: the snapshot started over the
// gap start() opened) until the gate opens; the gap's snapshot holds kT4.
// Returns that thread.
std::thread holdTheStreamOnTheInfoThread(Harness& h, Gate& gate)
{
  h.rec.foreignHook = [&gate](const hl::UserFill&)
  {
    gate.pass();
  };
  EXPECT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kT4, kTid4)}));
  EXPECT_TRUE(h.transport->waitFor(2));
  std::thread infoThread(
      [&h]
      {
        h.transport->answer(
            1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2)}));
      });
  EXPECT_TRUE(gate.waitEntered());
  return infoThread;
}

TEST(HyperliquidUserStream, AMessageDeliveredToAFullQueueWaitsForRoom)
{
  Harness h(boundedConfig(2, 10s));
  Gate gate;
  std::thread infoThread = holdTheStreamOnTheInfoThread(h, gate);

  h.feed(kClearinghouseFrame);
  h.feed(kClearinghouseFrame);
  std::atomic<bool> delivered{false};
  std::thread websocketThread(
      [&]
      {
        h.feed(kClearinghouseFrame);
        delivered.store(true);
      });
  std::this_thread::sleep_for(100ms);
  EXPECT_FALSE(delivered.load()) << "a message went into a full queue without waiting";

  gate.release();
  websocketThread.join();
  infoThread.join();
  EXPECT_TRUE(delivered.load());
  EXPECT_EQ(h.rec.clearinghouse().size(), 3u);
  EXPECT_TRUE(h.rec.overflows().empty());
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid4}));
  EXPECT_EQ(h.rec.overlaps(), 0);
}

TEST(HyperliquidUserStream, AQueueFullForTooLongDropsReportsAndFetchesTheDroppedFillsAgain)
{
  Harness h(boundedConfig(2, 100ms));
  Gate gate;
  std::thread infoThread = holdTheStreamOnTheInfoThread(h, gate);

  h.feed(liveFrame({foreign(kT5, kTid5)}));
  h.feed(kClearinghouseFrame);
  const auto before = std::chrono::steady_clock::now();
  h.feed(liveFrame({foreign(kT6, kTid6)}));
  EXPECT_GE(std::chrono::steady_clock::now() - before, 100ms)
      << "the message was dropped without waiting for room";
  // Dropped too: the queue has not run empty since.
  h.feed(kClearinghouseFrame);
  h.feed(orderUpdateFrame(kOidForeign, std::nullopt, "canceled"));

  gate.release();
  infoThread.join();

  // What was queued before the overflow ran first, then the report.
  EXPECT_EQ(h.rec.overflows(), (std::vector<size_t>{3}));
  EXPECT_FALSE(h.logger->errorsLogged().empty()) << "the overflow is logged as an error";
  EXPECT_EQ(h.rec.clearinghouse().size(), 1u);
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid4, kTid5}));

  // A userFills message was dropped: the gap is closed again from the
  // watermark, without waiting for a snapshot, and live fills wait for it.
  ASSERT_TRUE(h.transport->waitFor(3, 2s));
  expectFillsByTime(*h.transport, 2, kT5);
  EXPECT_TRUE(h.stream->catchingUp());
  h.feed(liveFrame({foreign(kT8, kTid8)}));
  EXPECT_EQ(h.rec.foreignTids().size(), 4u);

  h.transport->answer(2,
                      fillArray({foreign(kT5, kTid5), foreign(kT6, kTid6), foreign(kT7, kTid7)}));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreignTids(),
            (std::vector<uint64_t>{kTid1, kTid2, kTid4, kTid5, kTid6, kTid7, kTid8}));
  expectTimeOrderedUnique(h.rec.foreign());
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_EQ(h.rec.overflows().size(), 1u);
  expectWatermark(h.stream->watermark(), kT8, {kTid8});

  // The queue takes messages again.
  h.feed(kClearinghouseFrame);
  EXPECT_EQ(h.rec.clearinghouse().size(), 2u);
}

TEST(HyperliquidUserStream, AnOverflowThatDroppedNoFillsFetchesNothing)
{
  Harness h(boundedConfig(1, 50ms));
  Gate gate;
  std::thread infoThread = holdTheStreamOnTheInfoThread(h, gate);

  h.feed(kClearinghouseFrame);
  h.feed(kFundingFrame);
  gate.release();
  infoThread.join();

  EXPECT_EQ(h.rec.overflows(), (std::vector<size_t>{1}));
  EXPECT_EQ(h.rec.clearinghouse().size(), 1u);
  EXPECT_TRUE(h.rec.fundings().empty());
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.transport->count(), 2u);
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid4}));
}

TEST(HyperliquidUserStream, StartAfterAStopFromInsideAHandlerBeginsANewSession)
{
  {
    SCOPED_TRACE("a live message on the websocket's thread");
    Harness h;
    h.goLive();
    bool restarted = false;
    h.rec.foreignHook = [&](const hl::UserFill&)
    {
      if (!restarted)
      {
        restarted = true;
        h.stream->stop();
        ASSERT_TRUE(h.stream->start());
      }
    };
    h.socket->clear();

    h.feed(liveFrame({foreign(kT4, kTid4), foreign(kT5, kTid5)}));
    EXPECT_TRUE(restarted);
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}))
        << "the rest of the message handled at the stop is dropped";
    const auto subs = subscriptionsIn(h.socket->sent());
    EXPECT_EQ(typesOf(subs, "unsubscribe").size(), 8u);
    EXPECT_EQ(typesOf(subs, "subscribe").size(), 8u);

    // The new session closes the gap from the kept watermark at once.
    ASSERT_TRUE(h.transport->waitFor(2, 2s));
    expectFillsByTime(*h.transport, 1, kT4);
    EXPECT_TRUE(h.stream->catchingUp());

    h.feed(kClearinghouseFrame);
    EXPECT_EQ(h.rec.clearinghouse().size(), 1u);

    // The new subscription's snapshot starts the gap over from the watermark.
    h.feed(snapshotFrame({foreign(kT4, kTid4), foreign(kT5, kTid5), foreign(kT6, kTid6)}));
    ASSERT_TRUE(h.transport->waitFor(3, 2s));
    expectFillsByTime(*h.transport, 2, kT4);
    h.transport->answer(1, fillArray({foreign(kT4, kTid4), foreign(kT5, kTid5)}));
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}));
    h.transport->answer(2,
                        fillArray({foreign(kT4, kTid4), foreign(kT5, kTid5), foreign(kT6, kTid6)}));
    EXPECT_FALSE(h.stream->catchingUp());
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4, kTid5, kTid6}));
    EXPECT_TRUE(h.rec.lost().empty());
    EXPECT_EQ(h.transport->count(), 3u);
    expectWatermark(h.stream->watermark(), kT6, {kTid6});
  }
  {
    SCOPED_TRACE("a gap's answer on the info transport's thread");
    Harness h(resumeConfig(kT0, {kTid0}));
    bool restarted = false;
    h.rec.foreignHook = [&](const hl::UserFill&)
    {
      if (!restarted)
      {
        restarted = true;
        h.stream->stop();
        ASSERT_TRUE(h.stream->start());
      }
    };
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    h.feed(snapshotFrame({foreign(kT4, kTid4)}));
    ASSERT_TRUE(h.transport->waitFor(2));
    std::thread infoThread(
        [&]
        {
          h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1),
                                            foreign(kT2, kTid2), foreign(kT3, kTid3)}));
        });
    infoThread.join();

    EXPECT_TRUE(restarted);
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1}))
        << "the rest of the page and the held snapshot are the stopped session's";
    EXPECT_TRUE(h.rec.lost().empty());
    expectWatermark(h.stream->watermark(), kT1, {kTid1});
    // The stopped session's gap is abandoned; the new one closes its own
    // from the watermark.
    ASSERT_EQ(h.transport->count(), 3u);
    expectFillsByTime(*h.transport, 2, kT1);
    EXPECT_TRUE(h.stream->catchingUp());

    h.feed(snapshotFrame({foreign(kT3, kTid3), foreign(kT4, kTid4)}));
    ASSERT_TRUE(h.transport->waitFor(4, 2s));
    expectFillsByTime(*h.transport, 3, kT1);
    h.transport->answer(3,
                        fillArray({foreign(kT1, kTid1), foreign(kT2, kTid2), foreign(kT3, kTid3)}));
    EXPECT_FALSE(h.stream->catchingUp());
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid3, kTid4}));
    EXPECT_TRUE(h.rec.lost().empty());
    expectWatermark(h.stream->watermark(), kT4, {kTid4});
  }
  {
    SCOPED_TRACE("an answer requested before the stop arrives after the restart");
    Harness h(resumeConfig(kT0, {kTid0}));
    bool restarted = false;
    h.rec.clearinghouseHook = [&]
    {
      if (!restarted)
      {
        restarted = true;
        h.stream->stop();
        ASSERT_TRUE(h.stream->start());
      }
    };
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    h.feed(snapshotFrame({foreign(kT4, kTid4)}));
    ASSERT_TRUE(h.transport->waitFor(2));
    h.feed(kClearinghouseFrame);
    EXPECT_TRUE(restarted);
    ASSERT_EQ(h.transport->count(), 3u);
    expectFillsByTime(*h.transport, 2, kT0);
    EXPECT_TRUE(h.stream->catchingUp());

    h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
    EXPECT_TRUE(h.rec.foreign().empty());
    EXPECT_EQ(h.transport->count(), 3u);
    expectWatermark(h.stream->watermark(), kT0, {kTid0});

    h.feed(snapshotFrame({foreign(kT4, kTid4)}));
    ASSERT_TRUE(h.transport->waitFor(4, 2s));
    expectFillsByTime(*h.transport, 3, kT0);
    h.transport->answer(3, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid4}));
    EXPECT_TRUE(h.rec.lost().empty());
  }
}

// A subscription another holder on the same websocket client keeps alive is
// not sent again, so the venue sends no new snapshot: start() after a stop
// closes the gap from the watermark itself.
TEST(HyperliquidUserStream, StartAfterAStopClosesTheGapWithoutWaitingForASnapshot)
{
  {
    SCOPED_TRACE("another holder keeps userFills alive");
    Harness h;
    const hl::SubscriptionId other = h.ws->subscribe(hl::sub::UserFills{kUser, false},
                                                     [](const hl::WsUserFills&)
                                                     {
                                                     });
    ASSERT_NE(other, 0u);
    h.goLive();
    h.feed(liveFrame({foreign(kT1, kTid1)}));
    ASSERT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1}));

    h.stream->stop();
    h.feed(liveFrame({foreign(kT2, kTid2)}));
    EXPECT_EQ(h.rec.foreignTids().size(), 1u);

    h.socket->clear();
    ASSERT_TRUE(h.stream->start());
    EXPECT_EQ(typesOf(subscriptionsIn(h.socket->sent()), "subscribe").count("userFills"), 0u)
        << "the shared subscription is not sent to the venue again";
    ASSERT_TRUE(h.transport->waitFor(2, 2s)) << "the gap waits for a snapshot that never comes";
    expectFillsByTime(*h.transport, 1, kT1);
    EXPECT_TRUE(h.stream->catchingUp());

    h.feed(liveFrame({foreign(kT3, kTid3)}));
    EXPECT_EQ(h.rec.foreignTids().size(), 1u) << "a live fill went out before the gap was closed";

    h.transport->answer(1, fillArray({foreign(kT1, kTid1), foreign(kT2, kTid2)}));
    EXPECT_FALSE(h.stream->catchingUp());
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid3}));
    expectTimeOrderedUnique(h.rec.foreign());
    EXPECT_TRUE(h.rec.lost().empty());
    EXPECT_EQ(h.transport->count(), 2u);
    expectWatermark(h.stream->watermark(), kT3, {kTid3});
  }
  {
    SCOPED_TRACE("no watermark yet: the new session asks for the most recent fills again");
    Harness h(baseConfig());
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    ASSERT_TRUE(h.transport->waitFor(1));
    expectUserFills(*h.transport, 0);
    h.stream->stop();
    ASSERT_TRUE(h.stream->start());
    EXPECT_TRUE(h.stream->catchingUp());
    ASSERT_TRUE(h.transport->waitFor(2, 2s));
    expectUserFills(*h.transport, 1);

    h.transport->answer(0, fillArray({foreign(kT0, kTid0)}));
    EXPECT_TRUE(h.stream->catchingUp()) << "the stopped session's answer set the watermark";
    expectWatermark(h.stream->watermark(), 0, {});

    h.feed(snapshotFrame({foreign(kT1, kTid1)}));
    h.transport->answer(1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
    EXPECT_FALSE(h.stream->catchingUp());
    EXPECT_EQ(h.transport->count(), 2u);
    EXPECT_TRUE(h.rec.foreign().empty());
    expectWatermark(h.stream->watermark(), kT1, {kTid1});
  }
}

// Another holder on the same websocket client already has the userFills
// subscription: the first start() sends nothing for it and no snapshot comes.
// The stream begins without one all the same.
TEST(HyperliquidUserStream, TheFirstStartOnASharedSubscriptionWithResumeClosesTheGapAtOnce)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  h.ws->handleOpen();
  const hl::SubscriptionId other = h.ws->subscribe(hl::sub::UserFills{kUser, false},
                                                   [](const hl::WsUserFills&)
                                                   {
                                                   });
  ASSERT_NE(other, 0u);
  h.socket->clear();

  ASSERT_TRUE(h.stream->start());
  EXPECT_EQ(typesOf(subscriptionsIn(h.socket->sent()), "subscribe").count("userFills"), 0u)
      << "the shared subscription is not sent to the venue again";
  ASSERT_TRUE(h.transport->waitFor(1, 2s)) << "the gap waits for a snapshot that never comes";
  expectFillsByTime(*h.transport, 0, kT0);
  EXPECT_TRUE(h.stream->catchingUp());

  h.feed(liveFrame({foreign(kT3, kTid3)}));
  EXPECT_TRUE(h.rec.foreign().empty()) << "a live fill went out before the gap was closed";

  h.transport->answer(0,
                      fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2)}));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid3}));
  expectTimeOrderedUnique(h.rec.foreign());
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_EQ(h.transport->count(), 1u);
  expectWatermark(h.stream->watermark(), kT3, {kTid3});
}

TEST(HyperliquidUserStream,
     TheFirstStartOnASharedSubscriptionWithoutResumeAsksForTheMostRecentFills)
{
  Harness h(baseConfig());
  h.ws->handleOpen();
  const hl::SubscriptionId other = h.ws->subscribe(hl::sub::UserFills{kUser, false},
                                                   [](const hl::WsUserFills&)
                                                   {
                                                   });
  ASSERT_NE(other, 0u);
  h.socket->clear();

  ASSERT_TRUE(h.stream->start());
  EXPECT_EQ(typesOf(subscriptionsIn(h.socket->sent()), "subscribe").count("userFills"), 0u);
  ASSERT_TRUE(h.transport->waitFor(1, 2s)) << "the watermark waits for a snapshot that never comes";
  expectUserFills(*h.transport, 0);
  EXPECT_TRUE(h.stream->catchingUp());

  // Held back until the answer says where history ends: the first is part of
  // it, the second is not.
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  h.feed(liveFrame({foreign(kT5, kTid5)}));
  EXPECT_TRUE(h.rec.foreign().empty());

  // The info endpoint answers newest first.
  h.transport->answer(0, fillArray({foreign(kT3, kTid3), foreign(kT3, kTid3 + 7),
                                    foreign(kT1, kTid1), foreign(kT0, kTid0)}));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid5}));
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_EQ(h.transport->count(), 1u);
  expectWatermark(h.stream->watermark(), kT5, {kTid5});

  h.feed(liveFrame({foreign(kT6, kTid6)}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid5, kTid6}));
}

// Without resumeFrom the first request failing three times is logged and
// reported nowhere else: no watermark exists to name a lost window from.
TEST(HyperliquidUserStream, ThreeFailedFirstRequestsBeginWithoutTheAnswer)
{
  const auto failThree = [](Harness& h)
  {
    for (size_t i = 0; i < 3; ++i)
    {
      ASSERT_TRUE(h.transport->waitFor(i + 1, 2s));
      expectUserFills(*h.transport, i);
      EXPECT_TRUE(h.stream->catchingUp()) << "attempt " << i;
      h.transport->fail(i, "HTTP 500: null");
    }
    EXPECT_FALSE(h.stream->catchingUp());
    EXPECT_EQ(h.transport->count(), 3u) << "no fourth attempt";
    EXPECT_TRUE(h.rec.lost().empty());
    EXPECT_FALSE(h.logger->errorsLogged().empty()) << "giving up is logged as an error";
  };
  {
    SCOPED_TRACE("no snapshot came: the live fills held back are new");
    Harness h(baseConfig());
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    h.feed(liveFrame({foreign(kT2, kTid2)}));
    h.feed(liveFrame({foreign(kT1, kTid1)}));
    ASSERT_TRUE(h.transport->waitFor(1, 2s));
    h.transport->fail(0, "connect timeout");
    h.transport->fail(1, "connect timeout");
    EXPECT_TRUE(h.rec.foreign().empty());
    ASSERT_TRUE(h.transport->waitFor(3, 2s));
    h.transport->fail(2, "connect timeout");
    EXPECT_FALSE(h.stream->catchingUp());
    EXPECT_EQ(h.transport->count(), 3u);
    EXPECT_TRUE(h.rec.lost().empty());
    EXPECT_FALSE(h.logger->errorsLogged().empty());
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2}));
    expectWatermark(h.stream->watermark(), kT2, {kTid2});

    h.feed(liveFrame({foreign(kT3, kTid3)}));
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid3}));

    // There is a watermark now: a reconnect closes the gap from it.
    h.ws->handleClose(1006, "connection lost");
    h.ws->handleOpen();
    h.feed(snapshotFrame({foreign(kT2, kTid2), foreign(kT3, kTid3)}));
    ASSERT_TRUE(h.transport->waitFor(4, 2s));
    expectFillsByTime(*h.transport, 3, kT3);
  }
  {
    SCOPED_TRACE("a snapshot came meanwhile: its newest fill is the watermark");
    Harness h(baseConfig());
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    h.feed(snapshotFrame({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT1, kTid1 + 3)}));
    h.feed(liveFrame({foreign(kT2, kTid2)}));
    failThree(h);
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid2}))
        << "the snapshot is history and is not passed on";
    expectWatermark(h.stream->watermark(), kT2, {kTid2});
  }
  {
    SCOPED_TRACE("nothing came: the first snapshot or live fill sets the watermark");
    Harness h(baseConfig());
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    failThree(h);
    expectWatermark(h.stream->watermark(), 0, {});

    h.feed(snapshotFrame({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
    EXPECT_TRUE(h.rec.foreign().empty());
    EXPECT_EQ(h.transport->count(), 3u) << "no gap without a watermark to close it from";
    EXPECT_FALSE(h.stream->catchingUp());
    expectWatermark(h.stream->watermark(), kT1, {kTid1});

    h.feed(liveFrame({foreign(kT1, kTid1), foreign(kT2, kTid2)}));
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid2}));
    expectWatermark(h.stream->watermark(), kT2, {kTid2});
  }
  {
    SCOPED_TRACE("nothing came, then a live fill");
    Harness h(baseConfig());
    ASSERT_TRUE(h.stream->start());
    h.ws->handleOpen();
    failThree(h);
    h.feed(liveFrame({foreign(kT4, kTid4)}));
    EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid4}));
    expectWatermark(h.stream->watermark(), kT4, {kTid4});
    EXPECT_EQ(h.transport->count(), 3u);
  }
}

// The info transport's thread runs the queue, held while it logs the retry
// of the first request; a live fill is delivered to the full queue and
// dropped. Without a watermark it cannot be fetched by time: the overflow
// sends the first request again, holding live fills meanwhile, and its answer
// sets the watermark past the dropped fill.
TEST(HyperliquidUserStream, AnOverflowBeforeTheWatermarkAsksForTheMostRecentFillsAgain)
{
  HyperliquidUserStreamConfig c = baseConfig();
  c.maxQueued = 1;
  c.queueFullWait = 50ms;
  Harness h(c);
  Gate gate;
  h.logger->warnHook = [&gate](std::string_view msg)
  {
    if (msg.find("userFills failed") != std::string_view::npos)
    {
      gate.pass();
    }
  };
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  ASSERT_TRUE(h.transport->waitFor(1));
  expectUserFills(*h.transport, 0);

  std::thread infoThread(
      [&h]
      {
        h.transport->fail(0, "connect timeout");
      });
  ASSERT_TRUE(gate.waitEntered());
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  const auto before = std::chrono::steady_clock::now();
  h.feed(liveFrame({foreign(kT4, kTid4)}));
  EXPECT_GE(std::chrono::steady_clock::now() - before, 50ms);
  gate.release();
  infoThread.join();

  EXPECT_EQ(h.rec.overflows(), (std::vector<size_t>{1}));
  EXPECT_TRUE(h.rec.foreign().empty());
  ASSERT_EQ(h.transport->count(), 3u) << "the retry, then the request sent again by the overflow";
  expectUserFills(*h.transport, 1);
  expectUserFills(*h.transport, 2);
  EXPECT_TRUE(h.stream->catchingUp());
  expectWatermark(h.stream->watermark(), 0, {});

  // The retry's answer is superseded; the last request's answer sets the
  // watermark, the dropped fill and the held one among its history.
  h.transport->answer(1, fillArray({foreign(kT1, kTid1)}));
  EXPECT_TRUE(h.stream->catchingUp());
  h.transport->answer(2,
                      fillArray({foreign(kT4, kTid4), foreign(kT3, kTid3), foreign(kT1, kTid1)}));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_TRUE(h.rec.foreign().empty());
  EXPECT_TRUE(h.rec.lost().empty());
  expectWatermark(h.stream->watermark(), kT4, {kTid4});

  h.feed(liveFrame({foreign(kT5, kTid5)}));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid5}));
}

// A handler on the info transport's thread stops the websocket client while
// a delivery waits for room: WsClient::stop() waits for that delivery, so the
// wait ends at once and the message is queued beyond the bound.
TEST(HyperliquidUserStream, StoppingTheWebsocketClientEndsAWaitForRoomAtOnce)
{
  Harness h(boundedConfig(1, 5s));
  Gate gate;
  std::atomic<bool> stoppedClient{false};
  std::chrono::steady_clock::duration stopTook{};
  h.rec.foreignHook = [&](const hl::UserFill&)
  {
    if (stoppedClient.load())
    {
      return;
    }
    gate.pass();
    const auto before = std::chrono::steady_clock::now();
    h.ws->stop();
    stopTook = std::chrono::steady_clock::now() - before;
    stoppedClient.store(true);
  };
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kT4, kTid4)}));
  ASSERT_TRUE(h.transport->waitFor(2));
  std::thread infoThread(
      [&h]
      {
        h.transport->answer(
            1, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2)}));
      });
  ASSERT_TRUE(gate.waitEntered());

  h.feed(kClearinghouseFrame);
  std::atomic<bool> delivered{false};
  std::thread websocketThread(
      [&]
      {
        h.feed(kClearinghouseFrame);
        delivered.store(true);
      });
  std::this_thread::sleep_for(100ms);
  EXPECT_FALSE(delivered.load()) << "a message went into a full queue without waiting";

  gate.release();
  infoThread.join();
  websocketThread.join();

  EXPECT_TRUE(stoppedClient.load());
  EXPECT_LT(stopTook, 2s) << "WsClient::stop() waited for the delivery's wait for room";
  EXPECT_TRUE(h.rec.overflows().empty());
  EXPECT_EQ(h.rec.clearinghouse().size(), 2u);
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid4}));
  EXPECT_EQ(h.rec.overlaps(), 0);
}

TEST(HyperliquidUserStream, AFullPageAtTheRequestsStartTimeIsFollowedFromTheNextMillisecond)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();

  // 2000 fills at the watermark's millisecond, the watermark's own first.
  std::vector<Fill> page1{foreign(kT0, kTid0)};
  for (auto& f : fillRange(kT0, 630000000000000, 1999, 0))
  {
    page1.push_back(std::move(f));
  }
  ASSERT_EQ(page1.size(), 2000u);
  const Fill snap = foreign(kT0 + 5000, 640000000000001);
  h.feed(snapshotFrame({snap}));
  ASSERT_TRUE(h.transport->waitFor(2));
  h.transport->answer(1, fillArray(page1));

  ASSERT_TRUE(h.transport->waitFor(3, 2s)) << "the gap was given up after the full page";
  expectFillsByTime(*h.transport, 2, kT0 + 1);
  EXPECT_TRUE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreign().size(), 1999u) << "the full page is passed on first";

  const Fill next = foreign(kT0 + 7, 650000000000005);
  h.transport->answer(2, fillArray({next, snap}));
  EXPECT_FALSE(h.stream->catchingUp());

  // Fills at kT0 beyond the page may exist: the window from it is reported,
  // before the first fill passed on after it.
  const auto lost = h.rec.lost();
  ASSERT_EQ(lost.size(), 1u);
  EXPECT_EQ(lost[0].fromMs, kT0);
  EXPECT_EQ(lost[0].toMs, next.time);
  EXPECT_FALSE(lost[0].reason.empty());

  const auto passed = h.rec.foreign();
  ASSERT_EQ(passed.size(), 1999u + 2u);
  expectTimeOrderedUnique(passed);
  EXPECT_EQ(passed.front().tid, page1[1].tid);
  EXPECT_EQ(passed[1998].tid, page1.back().tid);
  EXPECT_EQ(passed[1999].tid, next.tid);
  EXPECT_EQ(passed[2000].tid, snap.tid);
  EXPECT_EQ(h.transport->count(), 3u);
  expectWatermark(h.stream->watermark(), snap.time, {snap.tid});
}

constexpr const char* kSigR = "0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e";
constexpr const char* kSigS = "0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e";

// The oid the venue gives the executor's first order, and those it gives a
// modified order.
constexpr uint64_t kOidFirst = 1000;
constexpr uint64_t kOidModified = 1500;
constexpr uint64_t kOidModifiedAgain = 1501;

class StubSigner final : public hl::ISigner
{
 public:
  std::string address() const override { return addr(0xaa); }
  std::optional<hl::HlSig> signL1(std::string_view, uint64_t, std::optional<std::string_view>,
                                  std::optional<uint64_t>, bool) override
  {
    return hl::HlSig{kSigR, kSigS, 28};
  }
  std::optional<hl::HlSig> signUserSigned(std::string_view, std::string_view,
                                          std::span<const hl::TypedField>) override
  {
    return std::nullopt;
  }
};

// Answers the meta request with a small subset (BTC is asset 0).
class MetaTransport final : public ITransport
{
 public:
  void post(std::string_view, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    if (body != R"({"type":"meta"})")
    {
      onError("HTTP 502: bad gateway");
      return;
    }
    std::ifstream in(std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/exec/meta.json");
    std::stringstream ss;
    ss << in.rdbuf();
    onSuccess(ss.str());
  }
};

std::string actionTypeOf(const std::string& body)
{
  static const std::regex re(R"re(^\{"action":\{"type":"([A-Za-z]+)")re");
  std::smatch m;
  return std::regex_search(body, m, re) ? m[1].str() : std::string{};
}

std::string cloidIn(const std::string& body)
{
  static const std::regex re(R"re("c":"(0x[0-9a-f]{32})")re");
  std::smatch m;
  return std::regex_search(body, m, re) ? m[1].str() : std::string{};
}

// The /exchange side. Every request is answered at once, on the caller's
// thread, with the next reply queued for its action type or a success:
// every order of an order action resting under the next oid (from
// kOidFirst), a modify accepted, every cancel succeeding. A reply starting
// with '!' is a transport error. beforeAnswer runs just before the answer,
// where a test delivers what the venue's websocket sends meanwhile.
class ExchangeFake final : public ITransport
{
 public:
  void post(std::string_view, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    const std::string text{body};
    const std::string type = actionTypeOf(text);
    bodies.push_back(text);
    std::string reply;
    if (auto& queue = replies[type]; !queue.empty())
    {
      reply = queue.front();
      queue.pop_front();
    }
    else
    {
      reply = defaultReply(type, text);
    }
    if (beforeAnswer)
    {
      beforeAnswer(type, text);
    }
    if (!reply.empty() && reply[0] == '!')
    {
      onError(std::string_view{reply}.substr(1));
      return;
    }
    onSuccess(reply);
  }

  size_t countOf(std::string_view type) const
  {
    return static_cast<size_t>(std::count_if(bodies.begin(), bodies.end(),
                                             [&](const std::string& b)
                                             {
                                               return actionTypeOf(b) == type;
                                             }));
  }

  std::vector<std::string> bodies;
  std::map<std::string, std::deque<std::string>> replies;
  std::function<void(const std::string& type, const std::string& body)> beforeAnswer;
  uint64_t nextOid{kOidFirst};

 private:
  std::string defaultReply(const std::string& type, const std::string& body)
  {
    if (type == "order")
    {
      std::string statuses;
      for (size_t at = body.find("{\"a\":"); at != std::string::npos;
           at = body.find("{\"a\":", at + 1))
      {
        statuses += statuses.empty() ? "" : ",";
        statuses += "{\"resting\":{\"oid\":" + std::to_string(nextOid++) + "}}";
      }
      return R"({"status":"ok","response":{"type":"order","data":{"statuses":[)" + statuses +
             "]}}}";
    }
    if (type == "cancel" || type == "cancelByCloid")
    {
      return R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}})";
    }
    return R"({"status":"ok","response":{"type":"default"}})";
  }
};

std::vector<OrderEventStatus> statusesOf(const std::vector<OrderEvent>& events, OrderId id)
{
  std::vector<OrderEventStatus> out;
  for (const auto& e : events)
  {
    if (e.order.id == id)
    {
      out.push_back(e.status);
    }
  }
  return out;
}

std::vector<OrderEvent> fillsOf(const std::vector<OrderEvent>& events, OrderId id)
{
  std::vector<OrderEvent> out;
  for (const auto& e : events)
  {
    if (e.order.id == id &&
        (e.status == OrderEventStatus::FILLED || e.status == OrderEventStatus::PARTIALLY_FILLED))
    {
      out.push_back(e);
    }
  }
  return out;
}

Quantity sumOf(const std::vector<OrderEvent>& fills)
{
  Quantity sum{};
  for (const auto& f : fills)
  {
    sum = sum + f.fillQty;
  }
  return sum;
}

// The old order of a modify the venue carried out ends with exactly one
// REPLACED, which names the replacement (onOrderReplaced(old, new)) and
// reaches the bus ahead of every event of the replacement.
void expectReplacedOnce(const std::vector<OrderEvent>& events, OrderId oldId,
                        const Order& replacement)
{
  size_t replacedAt = events.size();
  size_t count = 0;
  size_t replacementFirst = events.size();
  for (size_t i = 0; i < events.size(); ++i)
  {
    const OrderEvent& e = events[i];
    if (e.order.id == oldId && e.status == OrderEventStatus::REPLACED)
    {
      ++count;
      replacedAt = std::min(replacedAt, i);
      EXPECT_EQ(e.newOrder.id, replacement.id);
      EXPECT_EQ(e.newOrder.price, replacement.price);
      EXPECT_EQ(e.newOrder.quantity, replacement.quantity);
    }
    if (e.order.id == replacement.id)
    {
      replacementFirst = std::min(replacementFirst, i);
    }
  }
  EXPECT_EQ(count, 1u) << "REPLACED events of order " << oldId;
  if (replacementFirst < events.size())
  {
    EXPECT_LT(replacedAt, replacementFirst) << "the replacement " << replacement.id
                                            << " reached the bus before the REPLACED of " << oldId;
  }
}

struct Desk : Harness
{
  std::shared_ptr<ExchangeFake> exchange{std::make_shared<ExchangeFake>()};
  SymbolRegistry registry;
  SymbolId btc{0};
  std::unique_ptr<HyperliquidOrderExecutor> executor;

  Desk()
  {
    SymbolInfo info;
    info.exchange = "hyperliquid";
    info.symbol = "BTC";
    info.type = InstrumentType::Future;
    btc = registry.registerSymbol(info);
    HyperliquidExecutorOptions options;
    options.ledger = ledger;
    executor = std::make_unique<HyperliquidOrderExecutor>(
        std::make_shared<hl::ExchangeClient>(exchange, hl::kMainnetApiUrl,
                                             std::make_shared<StubSigner>(), true),
        std::make_shared<hl::InfoClient>(std::make_shared<MetaTransport>(), hl::kMainnetApiUrl),
        &registry, &tracker, logger, std::move(options));
    executor->setOrderBus(&bus);
  }

  ~Desk() { executor.reset(); }

  Order limit(OrderId id, std::string_view px, std::string_view sz,
              TimeInForce tif = TimeInForce::GTC) const
  {
    Order o;
    o.id = id;
    o.symbol = btc;
    o.side = Side::BUY;
    o.type = OrderType::LIMIT;
    o.price = price(px);
    o.quantity = qty(sz);
    o.timeInForce = tif;
    return o;
  }

  Order alo(OrderId id, std::string_view px, std::string_view sz) const
  {
    Order o = limit(id, px, sz);
    o.flags.postOnly = 1;
    return o;
  }

  // Submits a post-only order of 0.4 that the venue rests as kOidFirst, and
  // returns its cloid.
  std::string restingOrder(OrderId id)
  {
    executor->submitOrder(alo(id, "60000", "0.4"));
    const auto st = tracker.get(id);
    EXPECT_TRUE(st.has_value());
    return st ? st->clientOrderId : std::string{};
  }

  // The venue's one frame for a modify that kept the cloid.
  std::string modifyFrame(const std::string& cloid, uint64_t newOid, uint64_t oldOid) const
  {
    return orderUpdatesFrame({{newOid, cloid, "open"}, {oldOid, cloid, "canceled"}});
  }

  // Delivers frames while the answer to the next request of `type` is on its
  // way, once.
  void beforeAnswerOf(std::string type, std::function<void(const std::string& body)> deliver)
  {
    exchange->beforeAnswer = [this, type = std::move(type), deliver = std::move(deliver)](
                                 const std::string& t, const std::string& body)
    {
      if (t != type)
      {
        return;
      }
      auto run = deliver;
      exchange->beforeAnswer = nullptr;
      run(body);
    };
  }
};

// A modify's frame reports the old order canceled and the new one open. The
// executor already published REPLACED from the modify's answer, so the stream
// publishes nothing for the old order. The replacement starts with ACCEPTED;
// nobody publishes a SUBMITTED of it.
TEST(HyperliquidUserStream, AModifiedOrderGetsNoCancelFromTheModifysFrame)
{
  Desk d;
  d.goLive();
  const std::string cloid = d.restingOrder(41);
  const Order replacement = d.alo(42, "60100", "0.4");
  d.executor->replaceOrder(41, replacement);
  ASSERT_EQ(d.exchange->countOf("modify"), 1u);
  EXPECT_EQ(
      statusesOf(d.events(), 41),
      (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACED}));

  d.feed(d.modifyFrame(cloid, kOidModified, kOidFirst));

  const auto ev = d.events();
  EXPECT_EQ(statusesOf(ev, 41), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                               OrderEventStatus::REPLACED}));
  EXPECT_EQ(statusesOf(ev, 42), (std::vector<OrderEventStatus>{OrderEventStatus::ACCEPTED}));
  expectReplacedOnce(ev, 41, replacement);
  EXPECT_EQ(d.ledger->terminalStatus(41), OrderEventStatus::REPLACED);
  EXPECT_EQ(d.tracker.get(41)->status, OrderEventStatus::REPLACED);
  EXPECT_FALSE(d.tracker.get(42)->isTerminal());
  ASSERT_TRUE(d.ledger->findByOid(kOidModified).has_value());
  EXPECT_EQ(d.ledger->findByOid(kOidModified)->id, 42u);
}

// The modify's frame arrives before its answer. Binding the new oid commits
// the replace, so the stream publishes REPLACED ahead of the replacement's
// first event and the answer publishes no second one. The replacement is
// accepted without SUBMITTED, fills and ends under its oid; a late fill under
// the old oid stays with the old order, which gets no cancel.
TEST(HyperliquidUserStream, AModifyFrameAheadOfTheModifysAnswerReachesTheReplacement)
{
  Desk d;
  d.goLive();
  const std::string cloid = d.restingOrder(41);
  const Order replacement = d.alo(42, "60100", "0.4");
  std::vector<OrderEventStatus> beforeAnswer;
  d.beforeAnswerOf("modify",
                   [&](const std::string&)
                   {
                     d.feed(d.modifyFrame(cloid, kOidModified, kOidFirst));
                     beforeAnswer = statusesOf(d.events(), 41);
                   });
  d.executor->replaceOrder(41, replacement);
  ASSERT_EQ(d.exchange->countOf("modify"), 1u);
  EXPECT_EQ(beforeAnswer, (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                         OrderEventStatus::REPLACED}));

  d.feed(liveFrame({Fill{.time = kT1,
                         .tid = kTid1,
                         .oid = kOidModified,
                         .sz = "0.1",
                         .px = "60100.0",
                         .crossed = false,
                         .cloid = cloid}}));
  d.feed(liveFrame({Fill{.time = kT2,
                         .tid = kTid2,
                         .oid = kOidFirst,
                         .sz = "0.05",
                         .px = "60000.0",
                         .crossed = false,
                         .cloid = cloid}}));
  d.feed(orderUpdatesFrame({{kOidModified, cloid, "canceled", "0.3"}}));

  const auto ev = d.events();
  EXPECT_EQ(statusesOf(ev, 41),
            (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACED,
                                           OrderEventStatus::PARTIALLY_FILLED}));
  EXPECT_EQ(statusesOf(ev, 42), (std::vector<OrderEventStatus>{OrderEventStatus::ACCEPTED,
                                                               OrderEventStatus::PARTIALLY_FILLED,
                                                               OrderEventStatus::CANCELED}));
  expectReplacedOnce(ev, 41, replacement);
  const auto newFills = fillsOf(ev, 42);
  ASSERT_EQ(newFills.size(), 1u);
  EXPECT_EQ(newFills[0].fillQty, qty("0.1"));
  const auto oldFills = fillsOf(ev, 41);
  ASSERT_EQ(oldFills.size(), 1u);
  EXPECT_EQ(oldFills[0].fillQty, qty("0.05"));

  EXPECT_EQ(d.tracker.get(41)->status, OrderEventStatus::REPLACED);
  EXPECT_EQ(d.tracker.get(42)->status, OrderEventStatus::CANCELED);
  EXPECT_EQ(d.tracker.get(42)->filled, qty("0.1"));
  EXPECT_EQ(d.ledger->findByCloid(cloid)->id, 42u);
  EXPECT_EQ(d.ledger->findByOid(kOidModified)->id, 42u);
  EXPECT_EQ(d.ledger->findByOid(kOidFirst)->id, 41u);
  EXPECT_TRUE(d.rec.foreign().empty());
}

// The frame showed that the venue carried the modify out, so an answer that
// never came changes nothing: the order was replaced.
TEST(HyperliquidUserStream, AModifyWhoseFrameCameButWhoseAnswerWasLostStillReplaces)
{
  Desk d;
  d.goLive();
  const std::string cloid = d.restingOrder(41);
  d.exchange->replies["modify"].push_back("!connection reset");
  d.beforeAnswerOf("modify",
                   [&](const std::string&)
                   {
                     d.feed(d.modifyFrame(cloid, kOidModified, kOidFirst));
                   });
  const Order replacement = d.alo(42, "60100", "0.4");
  d.executor->replaceOrder(41, replacement);

  const auto ev = d.events();
  EXPECT_EQ(statusesOf(ev, 41), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                               OrderEventStatus::REPLACED}));
  EXPECT_EQ(statusesOf(ev, 42), (std::vector<OrderEventStatus>{OrderEventStatus::ACCEPTED}));
  expectReplacedOnce(ev, 41, replacement);
  ASSERT_TRUE(d.tracker.get(41).has_value());
  EXPECT_EQ(d.tracker.get(41)->status, OrderEventStatus::REPLACED);
  ASSERT_TRUE(d.tracker.get(42).has_value());
  EXPECT_FALSE(d.tracker.get(42)->isTerminal());
  EXPECT_EQ(d.tracker.get(42)->exchangeOrderId, std::to_string(kOidModified));
}

// A modify the venue refused replaced nothing. One whose answer was lost and
// whose frame never came is given up the same way; when its frame does come
// afterwards, the old order is reported canceled (it is gone at the venue)
// and the order the venue made of it is not this process's: its fills move
// the position as foreign fills, against no order.
TEST(HyperliquidUserStream, AModifyGivenUpLeavesTheOrderAndALateFrameCannotHandItOver)
{
  Desk d;
  d.goLive();
  const std::string cloid = d.restingOrder(41);

  d.exchange->replies["modify"].push_back(
      R"({"status":"err","response":"Cannot modify canceled or filled order"})");
  d.executor->replaceOrder(41, d.alo(42, "60100", "0.4"));
  d.feed(liveFrame({Fill{.time = kT1,
                         .tid = kTid1,
                         .oid = kOidFirst,
                         .sz = "0.1",
                         .px = "60000.0",
                         .crossed = false,
                         .cloid = cloid}}));

  d.exchange->replies["modify"].push_back("!connection reset");
  d.executor->replaceOrder(41, d.alo(43, "60200", "0.3"));
  d.feed(d.modifyFrame(cloid, kOidModifiedAgain, kOidFirst));
  d.feed(liveFrame({Fill{.time = kT2,
                         .tid = kTid2,
                         .oid = kOidModifiedAgain,
                         .sz = "0.2",
                         .px = "60200.0",
                         .crossed = false,
                         .cloid = cloid}}));

  const auto ev = d.events();
  EXPECT_EQ(statusesOf(ev, 41),
            (std::vector<OrderEventStatus>{
                OrderEventStatus::SUBMITTED, OrderEventStatus::REPLACE_REJECTED,
                OrderEventStatus::PARTIALLY_FILLED, OrderEventStatus::REPLACE_REJECTED,
                OrderEventStatus::CANCELED}));
  EXPECT_TRUE(statusesOf(ev, 42).empty());
  EXPECT_TRUE(statusesOf(ev, 43).empty());
  EXPECT_EQ(d.tracker.get(41)->status, OrderEventStatus::CANCELED);
  EXPECT_FALSE(d.tracker.get(42).has_value());
  EXPECT_FALSE(d.tracker.get(43).has_value());
  EXPECT_FALSE(d.ledger->findByOid(kOidModifiedAgain).has_value());
  EXPECT_EQ(d.rec.foreignTids(), (std::vector<uint64_t>{kTid2}));
}

// An IOC that fills at once is one frame: open, then filled with nothing
// left. It is never published ACCEPTED, whether the frame comes before the
// order's answer or after the executor published the fill.
TEST(HyperliquidUserStream, AnIocThatFillsAtOnceIsNeverAcceptedWhicheverDoorSpeaksFirst)
{
  for (const bool frameFirst : {true, false})
  {
    SCOPED_TRACE(frameFirst ? "frame before the answer" : "frame after the answer");
    Desk d;
    d.goLive();
    d.exchange->replies["order"].push_back(
        R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","avgPx":"60000.0","oid":555}}]}}})");
    std::string cloid;
    auto venue = [&]
    {
      d.feed(orderUpdatesFrame({{555, cloid, "open", "0.4"}, {555, cloid, "filled", "0.0"}}));
      d.feed(liveFrame({Fill{.time = kT1,
                             .tid = kTid1,
                             .oid = 555,
                             .sz = "0.4",
                             .px = "60000.0",
                             .crossed = true,
                             .cloid = cloid}}));
    };
    d.beforeAnswerOf("order",
                     [&](const std::string& body)
                     {
                       cloid = cloidIn(body);
                       if (frameFirst)
                       {
                         venue();
                       }
                     });
    d.executor->submitOrder(d.limit(31, "60100", "0.4", TimeInForce::IOC));
    ASSERT_FALSE(cloid.empty());
    if (!frameFirst)
    {
      venue();
    }

    // Whichever side reports first publishes SUBMITTED ahead of the fill, and
    // the other then adds nothing.
    const auto ev = d.events();
    EXPECT_EQ(statusesOf(ev, 31), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                                 OrderEventStatus::FILLED}));
    EXPECT_EQ(sumOf(fillsOf(ev, 31)), qty("0.4"));
    ASSERT_TRUE(d.tracker.get(31).has_value());
    EXPECT_EQ(d.tracker.get(31)->status, OrderEventStatus::FILLED);
    EXPECT_EQ(d.tracker.get(31)->filled, qty("0.4"));
  }
}

// An order the tracker holds as ended is not opened again by a late report.
TEST(HyperliquidUserStream, AnOpenReportOfAnOrderTheTrackerHasEndedPublishesNothing)
{
  Desk d;
  d.goLive();
  d.exchange->replies["order"].push_back(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","avgPx":"60000.0","oid":555}}]}}})");
  d.executor->submitOrder(d.limit(31, "60100", "0.4", TimeInForce::IOC));
  const std::string cloid = d.tracker.get(31)->clientOrderId;
  ASSERT_EQ(d.tracker.get(31)->status, OrderEventStatus::FILLED);

  d.feed(orderUpdatesFrame({{555, cloid, "open", "0.4"}}));
  d.feed(orderUpdatesFrame({{555, cloid, "triggered", "0.4"}}));
  EXPECT_EQ(statusesOf(d.events(), 31),
            (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, OrderEventStatus::FILLED}));
}

// A fill the stream reports before the order's answer reaches the tracker,
// and the tracker counts what was published, no more.
TEST(HyperliquidUserStream, AFillAheadOfTheOrdersAnswerReachesTheTracker)
{
  Desk d;
  d.goLive();
  d.beforeAnswerOf("order",
                   [&](const std::string& body)
                   {
                     d.feed(liveFrame({Fill{.time = kT1,
                                            .tid = kTid1,
                                            .oid = kOidFirst,
                                            .sz = "0.1",
                                            .px = "60000.0",
                                            .crossed = false,
                                            .cloid = cloidIn(body)}}));
                   });
  d.executor->submitOrder(d.alo(41, "60000", "0.4"));
  ASSERT_TRUE(d.tracker.get(41).has_value());
  EXPECT_EQ(d.tracker.get(41)->exchangeOrderId, std::to_string(kOidFirst));
  EXPECT_EQ(d.tracker.get(41)->filled, qty("0.1"));
  EXPECT_EQ(d.tracker.get(41)->status, OrderEventStatus::PARTIALLY_FILLED);

  d.feed(liveFrame({Fill{.time = kT2,
                         .tid = kTid2,
                         .oid = kOidFirst,
                         .sz = "0.3",
                         .px = "60000.0",
                         .crossed = false}}));
  const auto ev = d.events();
  EXPECT_EQ(sumOf(fillsOf(ev, 41)), qty("0.4"));
  EXPECT_EQ(d.tracker.get(41)->filled, qty("0.4"));
  EXPECT_EQ(d.tracker.get(41)->status, OrderEventStatus::FILLED);
}

// Part of an IOC's execution reaches the stream first; the answer's total
// then adds only the rest, and the tracker sums to what was published.
TEST(HyperliquidUserStream, TheTrackerCountsEachPublishedIncrementOnce)
{
  Desk d;
  d.goLive();
  d.exchange->replies["order"].push_back(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","avgPx":"60000.0","oid":555}}]}}})");
  d.beforeAnswerOf("order",
                   [&](const std::string& body)
                   {
                     d.feed(liveFrame({Fill{.time = kT1,
                                            .tid = kTid1,
                                            .oid = 555,
                                            .sz = "0.1",
                                            .px = "59970.0",
                                            .cloid = cloidIn(body)}}));
                   });
  d.executor->submitOrder(d.limit(31, "60100", "0.4", TimeInForce::IOC));

  const auto fills = fillsOf(d.events(), 31);
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0].fillQty, qty("0.1"));
  EXPECT_EQ(fills[1].fillQty, qty("0.3"));
  EXPECT_EQ(fills[1].status, OrderEventStatus::FILLED);
  EXPECT_EQ(d.tracker.get(31)->filled, qty("0.4"));
  EXPECT_EQ(d.tracker.get(31)->status, OrderEventStatus::FILLED);
}

// Answers every request on the caller's thread, before post() returns.
class AnsweringInfoTransport final : public ITransport
{
 public:
  explicit AnsweringInfoTransport(std::string answer) : _answer(std::move(answer)) {}

  void post(std::string_view, std::string_view,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)>) override
  {
    onSuccess(_answer);
  }

 private:
  std::string _answer;
};

// A userFills message whose second fill lacks every required field but two.
std::string undecodableFillsFrame(const Fill& good)
{
  return R"({"channel":"userFills","data":{"user":")" + kUser + R"(","fills":[)" + fillJson(good) +
         R"(,{"coin":"BTC","px":"44098.0"}]}})";
}

// The id of the last post frame the websocket client sent, and its request.
struct SentPost
{
  uint64_t id{0};
  std::string payload;
};

std::optional<SentPost> lastPost(const std::vector<std::string>& frames)
{
  simdjson::dom::parser parser;
  for (auto it = frames.rbegin(); it != frames.rend(); ++it)
  {
    simdjson::dom::element doc;
    std::string_view method;
    if (parser.parse(*it).get(doc) != simdjson::SUCCESS ||
        doc["method"].get(method) != simdjson::SUCCESS || method != "post")
    {
      continue;
    }
    SentPost p;
    simdjson::dom::element payload;
    if (doc["id"].get(p.id) != simdjson::SUCCESS ||
        doc["request"]["payload"].get(payload) != simdjson::SUCCESS)
    {
      continue;
    }
    p.payload = simdjson::minify(payload);
    return p;
  }
  return std::nullopt;
}

std::string postAnswerFrame(uint64_t id, std::string_view type, const std::string& data)
{
  return R"({"channel":"post","data":{"id":)" + std::to_string(id) +
         R"(,"response":{"type":"info","payload":{"type":")" + std::string{type} + R"(","data":)" +
         data + "}}}}";
}

// A handler that destroys the stream while start() runs the queue on the
// caller's thread: the stream's state outlives the drain, and nothing of the
// destroyed stream runs after the handler.
TEST(HyperliquidUserStream, AHandlerMayDestroyTheStreamWhileStartRunsTheQueue)
{
  Harness h;
  const auto info = std::make_shared<hl::InfoClient>(
      std::make_shared<AnsweringInfoTransport>(
          fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2)})),
      hl::kMainnetApiUrl);
  long ownersInside = 0;
  std::vector<uint64_t> passed;
  HyperliquidUserStreamHandlers handlers;
  handlers.onForeignFill = [&](const hl::UserFill& f)
  {
    passed.push_back(f.tid);
    h.stream.reset();
    ownersInside = h.ledger.use_count();
  };
  h.stream = std::make_unique<HyperliquidUserStream>(h.ws, info, h.ledger, &h.tracker, &h.bus,
                                                     h.logger, resumeConfig(), handlers);
  // Copied: start() is called on an object the call itself destroys.
  HyperliquidUserStream* stream = h.stream.get();
  EXPECT_TRUE(stream->start());

  EXPECT_EQ(passed, (std::vector<uint64_t>{kTid1}));
  EXPECT_EQ(ownersInside, 2) << "the stream's state was freed while its queue was running";
  EXPECT_EQ(h.ledger.use_count(), 1) << "the stream's state outlived start()";
  EXPECT_EQ(h.ws->subscriptionCount(), 0u) << "the destroyed stream left subscriptions behind";
}

// The gap is given up and no fill follows it: the window ends at the local
// clock, and nothing at or before its end is passed on later, from the live
// feed or from the next gap close, which starts after it.
TEST(HyperliquidUserStream, AWindowReportedLostIsNeverReplayed)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kBeforeT0, kTidOld)}));
  for (size_t i = 1; i <= 3; ++i)
  {
    ASSERT_TRUE(h.transport->waitFor(i + 1));
    expectFillsByTime(*h.transport, i, kT0);
    h.transport->fail(i, "HTTP 500: null");
  }
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  const auto lost = h.rec.lost();
  ASSERT_EQ(lost.size(), 1u);
  EXPECT_EQ(lost[0].fromMs, kT0);
  const int64_t toMs = lost[0].toMs;
  EXPECT_GE(toMs, kT0);
  expectWatermark(h.stream->watermark(), toMs + 1, {});

  h.feed(liveFrame({foreign(toMs, kTid1)}));
  EXPECT_TRUE(h.rec.foreign().empty()) << "a fill inside the reported window was passed on";

  h.ws->handleClose(1006, "connection lost");
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(toMs, kTid1)}));
  ASSERT_TRUE(h.transport->waitFor(5));
  expectFillsByTime(*h.transport, 4, toMs + 1);
  h.transport->answer(4, fillArray({foreign(toMs, kTid2), foreign(toMs + 1, kTid3)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid3}));
  EXPECT_EQ(h.rec.lost().size(), 1u);
  expectWatermark(h.stream->watermark(), toMs + 1, {kTid3});
}

TEST(HyperliquidUserStream, AUserFillsMessageThatDoesNotDecodeIsFetchedAgain)
{
  Harness h;
  h.goLive();

  h.feed(undecodableFillsFrame(foreign(kT1, kTid1)));
  ASSERT_TRUE(h.transport->waitFor(2)) << "the message's fills were not fetched again";
  expectFillsByTime(*h.transport, 1, kT0);
  EXPECT_TRUE(h.stream->catchingUp());
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  EXPECT_TRUE(h.rec.foreign().empty()) << "a live fill went out before the gap was closed";

  h.transport->answer(1,
                      fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1), foreign(kT2, kTid2)}));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid2, kTid3}));
  EXPECT_TRUE(h.rec.lost().empty());
  EXPECT_FALSE(h.logger->errorsLogged().empty()) << "the undecodable message is logged as an error";
}

TEST(HyperliquidUserStream, AFetchedCopyThatDoesNotDecodeEitherReportsTheWindowLost)
{
  Harness h;
  h.goLive();

  h.feed(undecodableFillsFrame(foreign(kT1, kTid1)));
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  for (size_t i = 1; i <= 3; ++i)
  {
    ASSERT_TRUE(h.transport->waitFor(i + 1));
    expectFillsByTime(*h.transport, i, kT0);
    h.transport->answer(i, R"([{"coin":"BTC","px":"44098.0"}])");
  }
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  const auto lost = h.rec.lost();
  ASSERT_EQ(lost.size(), 1u);
  EXPECT_EQ(lost[0].fromMs, kT0);
  EXPECT_EQ(lost[0].toMs, kT3) << "the window ends at the first fill passed on after it";
  EXPECT_NE(lost[0].reason.find("userFillsByTime"), std::string::npos) << lost[0].reason;
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid3}));
  EXPECT_EQ(h.transport->count(), 4u);
}

// Without a watermark yet, the message's fills are fetched from the one the
// answer to the most recent fills sets.
TEST(HyperliquidUserStream, AnUndecodableMessageBeforeTheWatermarkIsFetchedFromTheAnswersWatermark)
{
  Harness h(baseConfig());
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  ASSERT_TRUE(h.transport->waitFor(1));
  expectUserFills(*h.transport, 0);

  h.feed(undecodableFillsFrame(foreign(kT2, kTid2)));
  h.transport->answer(0, fillArray({foreign(kT1, kTid1)}));
  ASSERT_TRUE(h.transport->waitFor(2)) << "no gap was opened from the answer's watermark";
  expectFillsByTime(*h.transport, 1, kT1);
  EXPECT_TRUE(h.stream->catchingUp());

  h.transport->answer(1, fillArray({foreign(kT1, kTid1), foreign(kT2, kTid2)}));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid2}));
  EXPECT_TRUE(h.rec.lost().empty());
}

// A fill of a known order whose size the fixed point cannot hold publishes
// nothing and is reported as a window of its own time.
TEST(HyperliquidUserStream, AFillThatCannotBeRepresentedIsReportedLost)
{
  Harness h;
  const Order order = h.registerOrder(301, kCloidA, kOidA);
  h.goLive();

  h.feed(liveFrame({Fill{.time = kT1,
                         .tid = kTid1,
                         .oid = kOidA,
                         .sz = "99999999999999999999999999999.0",
                         .cloid = kCloidA}}));
  EXPECT_TRUE(h.events().empty());
  const auto lost = h.rec.lost();
  ASSERT_EQ(lost.size(), 1u);
  EXPECT_EQ(lost[0].fromMs, kT1);
  EXPECT_EQ(lost[0].toMs, kT1);
  EXPECT_NE(lost[0].reason.find(std::to_string(kTid1)), std::string::npos) << lost[0].reason;
  EXPECT_EQ(h.tracker.get(order.id)->filled, Quantity{});
  expectWatermark(h.stream->watermark(), kT1, {kTid1});
}

// Order 401 was sent, and modified into 402, with nothing heard of either: a
// fill under their cloid may be of either.
struct UnheardModify : Harness
{
  explicit UnheardModify(std::chrono::milliseconds fillOwnerWait,
                         HyperliquidUserStreamConfig c = resumeConfig())
      : Harness(
            [&]
            {
              c.fillOwnerWait = fillOwnerWait;
              return c;
            }())
  {
    Order replacement = registerOrder(401, kCloidA, std::nullopt);
    replacement.id = 402;
    EXPECT_TRUE(ledger->beginReplace(kCloidA, 401, replacement));
  }

  static Fill fill(int64_t time, uint64_t tid, uint64_t oid)
  {
    return Fill{.time = time, .tid = tid, .oid = oid, .sz = "0.05", .cloid = kCloidA};
  }

  Quantity filled(OrderId id) const
  {
    const auto state = tracker.get(id);
    return state ? state->filled : Quantity{};
  }
};

TEST(HyperliquidUserStream, AFillWaitsTwoSecondsForItsOrderByDefault)
{
  EXPECT_EQ(HyperliquidUserStreamConfig{}.fillOwnerWait, 2s);
}

// The fills after the one that waits wait behind it, and the watermark stays
// before them all, so a restart from it loses none.
TEST(HyperliquidUserStream, LaterFillsWaitBehindTheOneWhoseOrderIsNotKnown)
{
  UnheardModify h(1h);
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB), foreign(kT2, kTid2)}));
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  EXPECT_TRUE(h.events().empty());
  EXPECT_TRUE(h.rec.foreign().empty());
  expectWatermark(h.stream->watermark(), kT0, {kTid0});

  h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
  EXPECT_EQ(h.filled(401), Quantity{});
  EXPECT_EQ(h.filled(402), qty("0.05"));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid2, kTid3}));
  expectWatermark(h.stream->watermark(), kT3, {kTid3});
}

// The answer to an order request can bind the oid while the fill waits; the
// next message finds it.
TEST(HyperliquidUserStream, AWaitingFillIsPassedOnWithTheNextOnceItsOrderIsKnown)
{
  UnheardModify h(1h);
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidA)}));
  EXPECT_TRUE(h.events().empty());
  ASSERT_TRUE(h.ledger->bindOwnOid(401, kOidA));
  h.feed(liveFrame({foreign(kT2, kTid2)}));
  EXPECT_EQ(h.filled(401), qty("0.05"));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid2}));
}

// Nothing tells whose the fill is: it goes to the older order, and the same
// trade sent again neither counts nor stops what follows.
TEST(HyperliquidUserStream, AFillWhoseOrderNothingTellsIsPassedOnAfterTheWait)
{
  UnheardModify h(50ms);
  h.goLive();
  const auto fedAt = std::chrono::steady_clock::now();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB), foreign(kT2, kTid2)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.rec.foreign().size() == 1;
      }));
  EXPECT_GE(std::chrono::steady_clock::now() - fedAt, 50ms);
  EXPECT_EQ(h.filled(401), qty("0.05"));
  expectWatermark(h.stream->watermark(), kT2, {kTid2});

  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB), foreign(kT3, kTid3)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.rec.foreign().size() == 2;
      }));
  EXPECT_EQ(h.filled(401), qty("0.05"));
}

// Later fills do not start the wait over.
TEST(HyperliquidUserStream, AFillDoesNotWaitLongerWhileOthersKeepComing)
{
  UnheardModify h(300ms);
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB)}));
  for (int i = 0; i < 100 && h.filled(401) == Quantity{}; ++i)
  {
    h.feed(liveFrame({foreign(kT2 + i, kTid2 + 100 + i)}));
    std::this_thread::sleep_for(20ms);
  }
  EXPECT_EQ(h.filled(401), qty("0.05"));
}

// The guess at the end of the wait is for that fill alone: the oid stays free
// for the order the venue names with it.
TEST(HyperliquidUserStream, AFillPassedOnAfterTheWaitDoesNotGiveItsOrderTheOid)
{
  UnheardModify h(50ms);
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.filled(401) == qty("0.05");
      }));
  EXPECT_FALSE(h.ledger->findByOid(kOidB).has_value());
  h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
  h.feed(liveFrame({h.fill(kT2, kTid2, kOidB)}));
  EXPECT_EQ(h.ledger->oidOf(401), kOidA);
  EXPECT_EQ(h.filled(401), qty("0.05"));
  EXPECT_EQ(h.filled(402), qty("0.05"));
}

// With no answer to start from, the first live fill sets the watermark and is
// passed on at once, whoever's it is.
TEST(HyperliquidUserStream, TheFillThatSetsTheWatermarkDoesNotWaitForItsOrder)
{
  HyperliquidUserStreamConfig c = baseConfig();
  c.fillOwnerWait = 1h;
  Harness h(c);
  Order replacement = h.registerOrder(401, kCloidA, std::nullopt);
  replacement.id = 402;
  ASSERT_TRUE(h.ledger->beginReplace(kCloidA, 401, replacement));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  for (size_t i = 0; i < 3; ++i)
  {
    ASSERT_TRUE(h.transport->waitFor(i + 1));
    h.transport->fail(i, "HTTP 500: null");
  }
  ASSERT_FALSE(h.stream->catchingUp());
  h.feed(liveFrame({UnheardModify::fill(kT1, kTid1, kOidB)}));
  EXPECT_EQ(h.tracker.get(401)->filled, qty("0.05"));
  expectWatermark(h.stream->watermark(), kT1, {kTid1});
}

// Each fill has its own wait: one that found its order does not end the wait of
// the next.
TEST(HyperliquidUserStream, TheWaitOfAFillThatFoundItsOrderEndsNoOther)
{
  UnheardModify h(300ms);
  Order other = h.registerOrder(403, kCloidB, std::nullopt);
  other.id = 404;
  ASSERT_TRUE(h.ledger->beginReplace(kCloidB, 403, other));
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidA)}));
  std::this_thread::sleep_for(150ms);
  Fill second = h.fill(kT2, kTid2, kOidB);
  second.cloid = kCloidB;
  const auto fedAt = std::chrono::steady_clock::now();
  h.feed(liveFrame({second}));
  h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
  EXPECT_EQ(h.filled(401), qty("0.05"));
  EXPECT_EQ(h.filled(403), Quantity{});
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.filled(403) == qty("0.05");
      }));
  EXPECT_GE(std::chrono::steady_clock::now() - fedAt, 300ms);
}

// The end of one fill's wait passes on none that came later.
TEST(HyperliquidUserStream, AFillStillWaitsWhenTheWaitOfTheOneBeforeItEnds)
{
  UnheardModify h(300ms);
  Order other = h.registerOrder(403, kCloidB, std::nullopt);
  other.id = 404;
  ASSERT_TRUE(h.ledger->beginReplace(kCloidB, 403, other));
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidA)}));
  std::this_thread::sleep_for(150ms);
  Fill second = h.fill(kT2, kTid2, kOidB);
  second.cloid = kCloidB;
  const auto fedAt = std::chrono::steady_clock::now();
  h.feed(liveFrame({second}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.filled(403) == qty("0.05");
      }));
  EXPECT_GE(std::chrono::steady_clock::now() - fedAt, 300ms);
  EXPECT_EQ(h.filled(401), qty("0.05"));
}

// The waits do not add up: each counts from when its own fill came.
TEST(HyperliquidUserStream, FillsThatWaitOneAfterAnotherWaitNoLongerThanOne)
{
  UnheardModify h(400ms);
  h.goLive();
  const auto fedAt = std::chrono::steady_clock::now();
  for (int i = 0; i < 8; ++i)
  {
    Fill f = h.fill(kT1 + i, kTid1 + 100 + i, kOidB);
    f.sz = "0.01";
    h.feed(liveFrame({f}));
    std::this_thread::sleep_for(20ms);
  }
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.filled(401) == qty("0.08");
      }));
  EXPECT_LT(std::chrono::steady_clock::now() - fedAt, 2500ms);
}

// The end of a wait that finds the queue full is made up for like any fills
// that were dropped: they are fetched, and later ones are passed on again.
TEST(HyperliquidUserStream, FillsGoOnWhenTheQueueHadNoRoomForTheEndOfAWait)
{
  UnheardModify h(50ms, boundedConfig(2, 50ms));
  Gate inGap;
  Gate afterFill;
  h.rec.foreignHook = [&inGap](const hl::UserFill&)
  {
    inGap.pass();
  };
  h.rec.clearinghouseHook = [&afterFill]
  {
    afterFill.pass();
  };
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  ASSERT_TRUE(h.transport->waitFor(1));
  // This thread runs the queue, so the messages below do not wait for it.
  std::thread runner(
      [&h]
      {
        h.transport->answer(0, fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1)}));
      });
  EXPECT_TRUE(inGap.waitEntered());
  h.feed(liveFrame({UnheardModify::fill(kT2, kTid2, kOidB)}));
  h.feed(kClearinghouseFrame);
  inGap.release();
  EXPECT_TRUE(afterFill.waitEntered());
  h.feed(kFundingFrame);
  h.feed(kFundingFrame);
  std::this_thread::sleep_for(500ms);
  afterFill.release();
  runner.join();
  EXPECT_EQ(h.rec.overflows(), (std::vector<size_t>{1}));
  EXPECT_EQ(h.filled(401), qty("0.05"));
  ASSERT_TRUE(h.transport->waitFor(2)) << "the fills after the wait were not fetched";
  expectFillsByTime(*h.transport, 1, kT2);
  h.feed(liveFrame({foreign(kT3, kTid3)}));
  h.transport->answer(1, fillArray({UnheardModify::fill(kT2, kTid2, kOidB)}));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.filled(401), qty("0.05"));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1, kTid3}));
}

// The frames of a time without a connection are not sent again, so a fill does
// not wait through one.
TEST(HyperliquidUserStream, AWaitingFillIsPassedOnWhenTheConnectionIsLost)
{
  UnheardModify h(1h);
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB)}));
  EXPECT_TRUE(h.events().empty());
  h.ws->handleClose(1006, "connection lost");
  h.ws->handleOpen();
  h.feed(snapshotFrame({foreign(kT0, kTid0), h.fill(kT1, kTid1, kOidB), foreign(kT2, kTid2)}));
  ASSERT_TRUE(h.transport->waitFor(2));
  expectFillsByTime(*h.transport, 1, kT1);
  EXPECT_EQ(h.filled(401), qty("0.05"));
  h.transport->answer(1, fillArray({h.fill(kT1, kTid1, kOidB), foreign(kT2, kTid2)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  EXPECT_EQ(h.filled(401), qty("0.05"));
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid2}));
}

// A stream stopped while a fill waits leaves it to the next start.
TEST(HyperliquidUserStream, AWaitingFillIsFetchedAgainAfterAStop)
{
  UnheardModify h(1h);
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB)}));
  h.stream->stop();
  EXPECT_TRUE(h.events().empty());
  expectWatermark(h.stream->watermark(), kT0, {kTid0});

  ASSERT_TRUE(h.stream->start());
  ASSERT_TRUE(h.transport->waitFor(2));
  expectFillsByTime(*h.transport, 1, kT0);
  h.transport->answer(1, fillArray({foreign(kT0, kTid0), h.fill(kT1, kTid1, kOidB)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  EXPECT_EQ(h.filled(401), qty("0.05"));
  expectWatermark(h.stream->watermark(), kT1, {kTid1});
}

// The same fill heard live after a restart waits again, and no longer than that.
TEST(HyperliquidUserStream, AFillThatWaitedBeforeAStopIsPassedOnAfterItsNextWait)
{
  UnheardModify h(300ms);
  h.goLive();
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB)}));
  h.stream->stop();
  ASSERT_TRUE(h.stream->start());
  ASSERT_TRUE(h.transport->waitFor(2));
  h.transport->answer(1, fillArray({foreign(kT0, kTid0)}));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  h.feed(liveFrame({h.fill(kT1, kTid1, kOidB)}));
  EXPECT_TRUE(waitUntil(
      [&]
      {
        return h.filled(401) == qty("0.05");
      }));
}

// The end of an order fails its modify only once nothing more is asked of it.
TEST(HyperliquidUserStream, TheEndOfAnOrderFailsTheModifyLeftOpen)
{
  for (const bool leftOpen : {false, true})
  {
    SCOPED_TRACE(leftOpen);
    UnheardModify h(1h);
    h.goLive();
    ASSERT_TRUE(h.ledger->bindOwnOid(401, kOidA));
    if (leftOpen)
    {
      h.ledger->leaveReplaceOpen(401, 402);
    }
    h.feed(orderUpdateFrame(kOidA, kCloidA, "canceled"));
    const std::vector<OrderEvent> evs = h.events();
    const auto failed =
        std::ranges::find(evs, OrderEventStatus::REPLACE_REJECTED, &OrderEvent::status);
    ASSERT_EQ(failed != evs.end(), leftOpen);
    EXPECT_EQ(evs.back().status, OrderEventStatus::CANCELED);
    EXPECT_EQ(h.ledger->replacePending(401), !leftOpen);
    if (leftOpen)
    {
      EXPECT_EQ(failed->order.id, 401u);
      EXPECT_EQ(failed->newOrder.id, 402u);
      EXPECT_EQ(failed->rejectReason, HyperliquidOrderLedger::kFailedReplace);
      EXPECT_GT(failed->exchangeTsNs.raw(), 0);
    }
  }
}

TEST(HyperliquidUserStream, RetryDelaysDefaultToHalfASecondThenOneThenTwo)
{
  EXPECT_EQ(HyperliquidUserStreamConfig{}.retryDelays,
            (std::vector<std::chrono::milliseconds>{500ms, 1000ms, 2000ms}));
}

TEST(HyperliquidUserStream, AFailedRequestIsRetriedAfterItsDelay)
{
  HyperliquidUserStreamConfig c = resumeConfig(kT0, {kTid0});
  c.retryDelays = {60ms, 120ms};
  Harness h(c);
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  ASSERT_TRUE(h.transport->waitFor(1));

  for (const auto [i, delay] : {std::pair<size_t, std::chrono::milliseconds>{0, 60ms}, {1, 120ms}})
  {
    const auto failedAt = std::chrono::steady_clock::now();
    h.transport->fail(i, "HTTP 500: null");
    EXPECT_EQ(h.transport->count(), i + 1) << "retried before its delay";
    ASSERT_TRUE(h.transport->waitFor(i + 2));
    EXPECT_GE(std::chrono::steady_clock::now() - failedAt, delay);
    expectFillsByTime(*h.transport, i + 1, kT0);
    EXPECT_TRUE(h.rec.lost().empty());
  }
  h.transport->fail(2, "HTTP 500: null");
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  ASSERT_EQ(h.rec.lost().size(), 1u);
  EXPECT_NE(h.rec.lost()[0].reason.find("3 times"), std::string::npos) << h.rec.lost()[0].reason;
  EXPECT_EQ(h.transport->count(), 3u);
}

// The info client runs over the websocket's post channel, and start() comes
// before the socket opens: the request fails at once for want of a
// connection, and is sent again when the connection opens instead of being
// counted as a failed attempt.
TEST(HyperliquidUserStream, ARequestThatFoundNoConnectionIsSentWhenTheConnectionOpens)
{
  Harness h;
  const auto info = std::make_shared<hl::InfoClient>(h.ws->postTransport(), hl::kMainnetApiUrl);
  h.stream =
      std::make_unique<HyperliquidUserStream>(h.ws, info, h.ledger, &h.tracker, &h.bus, h.logger,
                                              resumeConfig(kT0, {kTid0}), h.rec.handlers());
  ASSERT_TRUE(h.stream->start());
  EXPECT_TRUE(h.rec.lost().empty()) << "a request that found no connection counted as failed";
  EXPECT_TRUE(h.stream->catchingUp());

  h.ws->handleOpen();
  const std::optional<SentPost> post = lastPost(h.socket->sent());
  ASSERT_TRUE(post.has_value()) << "the request was not sent when the connection opened";
  const FillsByTimeRequest r = parseRequest(post->payload);
  EXPECT_EQ(r.type, "userFillsByTime");
  EXPECT_EQ(r.startTime, kT0);

  h.feed(postAnswerFrame(post->id, "userFillsByTime",
                         fillArray({foreign(kT0, kTid0), foreign(kT1, kTid1)})));
  EXPECT_FALSE(h.stream->catchingUp());
  EXPECT_EQ(h.rec.foreignTids(), (std::vector<uint64_t>{kTid1}));
  EXPECT_TRUE(h.rec.lost().empty());
}

// The same text while the stream's own websocket is connected comes from
// another connection: it is a failed attempt like any other.
TEST(HyperliquidUserStream, ANoConnectionFailureWhileConnectedCountsAsAnAttempt)
{
  Harness h(resumeConfig(kT0, {kTid0}));
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  for (size_t i = 0; i < 3; ++i)
  {
    ASSERT_TRUE(h.transport->waitFor(i + 1));
    h.transport->fail(i, "websocket is not connected");
  }
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.stream->catchingUp();
      }));
  EXPECT_EQ(h.rec.lost().size(), 1u);
  EXPECT_EQ(h.transport->count(), 3u);
}

// orderUpdates and userEvents messages do not name the user: a second
// account's stream on the same websocket client would receive the first
// account's order updates. Its start() is refused and leaves nothing behind.
TEST(HyperliquidUserStream, ASecondAccountsStreamOnTheSameConnectionDoesNotStart)
{
  Harness h;
  ASSERT_TRUE(h.stream->start());
  h.ws->handleOpen();
  const size_t held = h.ws->subscriptionCount();

  HyperliquidUserStreamConfig other = resumeConfig();
  other.user = addr(2);
  Recorder otherRec;
  HyperliquidUserStream second(h.ws, h.info, h.ledger, &h.tracker, &h.bus, h.logger, other,
                               otherRec.handlers());
  const size_t errorsBefore = h.logger->errorsLogged().size();
  EXPECT_FALSE(second.start());
  EXPECT_GT(h.logger->errorsLogged().size(), errorsBefore) << "the refusal is logged as an error";
  EXPECT_EQ(h.ws->subscriptionCount(), held) << "the refused start left subscriptions behind";
  EXPECT_FALSE(second.catchingUp());

  // The same account again is the same subscriptions, shared.
  HyperliquidUserStream again(h.ws, h.info, h.ledger, &h.tracker, &h.bus, h.logger, resumeConfig(),
                              {});
  EXPECT_TRUE(again.start());
}

TEST(HyperliquidUserStream, ATrailingStopIsNeverPublishedAccepted)
{
  Harness h;
  h.registerOrder(302, kCloidA, kOidA, "0.2", OrderType::TRAILING_STOP);
  h.goLive();

  h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
  EXPECT_TRUE(h.events().empty()) << "a trailing stop is acknowledged as PENDING_TRIGGER";
}

// The executor publishes from the order request's answer and claims each
// status in the ledger first; the stream's report of the same status then
// publishes nothing and tells the tracker nothing.
TEST(HyperliquidUserStream, AStatusTheExecutorClaimedIsNotPublishedAgain)
{
  {
    SCOPED_TRACE("rejected by both doors");
    Harness h;
    const Order order = h.registerOrder(303, kCloidA, kOidA);
    h.goLive();
    ASSERT_TRUE(h.ledger->claimStatus(order.id, OrderEventStatus::REJECTED));
    h.feed(orderUpdateFrame(kOidA, kCloidA, "badAloPxRejected"));
    EXPECT_TRUE(h.events().empty());
    EXPECT_EQ(h.tracker.get(order.id)->status, OrderEventStatus::SUBMITTED);
  }
  {
    SCOPED_TRACE("pending trigger, then open");
    Harness h;
    const Order order = h.registerOrder(304, kCloidA, kOidA);
    h.goLive();
    ASSERT_TRUE(h.ledger->claimStatus(order.id, OrderEventStatus::PENDING_TRIGGER));
    h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
    EXPECT_TRUE(h.events().empty());
  }
  {
    SCOPED_TRACE("accepted by the executor, then open");
    Harness h;
    const Order order = h.registerOrder(305, kCloidA, kOidA);
    h.goLive();
    ASSERT_TRUE(h.ledger->claimStatus(order.id, OrderEventStatus::ACCEPTED));
    h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
    h.feed(orderUpdateFrame(kOidA, kCloidA, "triggered"));
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].status, OrderEventStatus::TRIGGERED);
  }
}

// What the stream publishes it claims, so the executor's later report of the
// order is refused.
TEST(HyperliquidUserStream, EveryStatusTheStreamPublishesIsClaimedInTheLedger)
{
  {
    SCOPED_TRACE("accepted");
    Harness h;
    const Order order = h.registerOrder(306, kCloidA, kOidA);
    h.goLive();
    h.feed(orderUpdateFrame(kOidA, kCloidA, "open"));
    EXPECT_EQ(
        statusesOf(h.events(), order.id),
        (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, OrderEventStatus::ACCEPTED}));
    EXPECT_FALSE(h.ledger->claimStatus(order.id, OrderEventStatus::SUBMITTED));
    EXPECT_FALSE(h.ledger->claimStatus(order.id, OrderEventStatus::ACCEPTED));
  }
  {
    SCOPED_TRACE("triggered");
    Harness h;
    const Order order = h.registerOrder(307, kCloidA, kOidA, "0.2", OrderType::STOP_MARKET);
    h.goLive();
    h.feed(orderUpdateFrame(kOidA, kCloidA, "triggered"));
    EXPECT_EQ(
        statusesOf(h.events(), order.id),
        (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, OrderEventStatus::TRIGGERED}));
    EXPECT_FALSE(h.ledger->claimStatus(order.id, OrderEventStatus::SUBMITTED));
    EXPECT_FALSE(h.ledger->claimStatus(order.id, OrderEventStatus::TRIGGERED));
  }
  for (const auto& [status, expected] :
       {std::pair<const char*, OrderEventStatus>{"canceled", OrderEventStatus::CANCELED},
        {"perpMarginRejected", OrderEventStatus::REJECTED}})
  {
    SCOPED_TRACE(status);
    Harness h;
    const Order order = h.registerOrder(308, kCloidA, kOidA);
    h.goLive();
    h.feed(orderUpdateFrame(kOidA, kCloidA, status));
    EXPECT_EQ(statusesOf(h.events(), order.id),
              (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, expected}));
    EXPECT_EQ(h.ledger->terminalStatus(order.id), expected);
    EXPECT_FALSE(h.ledger->claimStatus(order.id, OrderEventStatus::REJECTED));
  }
  {
    SCOPED_TRACE("filled by a fill");
    Harness h;
    const Order order = h.registerOrder(309, kCloidA, kOidA);
    h.goLive();
    h.feed(
        liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = kOidA, .sz = "0.2", .cloid = kCloidA}}));
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 2u);
    expectSubmitted(ev[0], order.id, kT1);
    EXPECT_EQ(ev[1].status, OrderEventStatus::FILLED);
    EXPECT_EQ(h.ledger->terminalStatus(order.id), OrderEventStatus::FILLED);
    h.feed(orderUpdateFrame(kOidA, kCloidA, "canceled"));
    EXPECT_EQ(h.events().size(), 2u);
  }
}

// A fill that completes an order whose end the executor already published
// still goes out, but as a fill, not as a second FILLED.
TEST(HyperliquidUserStream, AFillAfterAClaimedEndIsPublishedAsAFillOnly)
{
  Harness h;
  const Order order = h.registerOrder(310, kCloidA, kOidA);
  h.goLive();
  ASSERT_TRUE(h.ledger->claimStatus(order.id, OrderEventStatus::CANCELED));
  h.feed(liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = kOidA, .sz = "0.2", .cloid = kCloidA}}));
  const auto ev = h.events();
  ASSERT_EQ(ev.size(), 1u);
  EXPECT_EQ(ev[0].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(ev[0].fillQty, qty("0.2"));
  EXPECT_EQ(h.ledger->terminalStatus(order.id), OrderEventStatus::CANCELED);
}

// The stream often hears of an order before the executor reads the answer to
// its request. An order's sequence on the bus begins with SUBMITTED all the
// same: the stream claims and publishes it ahead of its own first event, and
// the executor's SUBMITTED that follows is refused.
TEST(HyperliquidUserStream, TheStreamPublishesSubmittedAheadOfItsFirstEventOfAnUnclaimedOrder)
{
  struct Case
  {
    const char* name;
    OrderType type;
    std::string frame;
    OrderEventStatus first;
    std::optional<int64_t> reportMs;
  };
  const std::vector<Case> cases{
      {"open", OrderType::LIMIT, orderUpdateFrame(kOidA, kCloidA, "open", kT6),
       OrderEventStatus::ACCEPTED, kT6},
      {"triggered", OrderType::STOP_MARKET, orderUpdateFrame(kOidA, kCloidA, "triggered", kT6),
       OrderEventStatus::TRIGGERED, kT6},
      {"canceled", OrderType::LIMIT, orderUpdateFrame(kOidA, kCloidA, "canceled", kT6),
       OrderEventStatus::CANCELED, kT6},
      {"rejected", OrderType::LIMIT, orderUpdateFrame(kOidA, kCloidA, "perpMarginRejected", kT6),
       OrderEventStatus::REJECTED, kT6},
      {"nonUserCancel", OrderType::LIMIT, nonUserCancelFrame(kOidA), OrderEventStatus::CANCELED,
       std::nullopt},
      {"partial fill", OrderType::LIMIT,
       liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = kOidA, .sz = "0.05", .cloid = kCloidA}}),
       OrderEventStatus::PARTIALLY_FILLED, kT1},
      {"complete fill", OrderType::LIMIT,
       liveFrame({Fill{.time = kT1, .tid = kTid1, .oid = kOidA, .sz = "0.2", .cloid = kCloidA}}),
       OrderEventStatus::FILLED, kT1},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Harness h;
    const Order order = h.registerOrder(401, kCloidA, kOidA, "0.2", c.type);
    h.goLive();

    h.feed(c.frame);
    const auto ev = h.events();
    ASSERT_EQ(ev.size(), 2u);
    expectSubmitted(ev[0], order.id, c.reportMs);
    EXPECT_EQ(ev[1].status, c.first);
    EXPECT_EQ(ev[1].order.id, order.id);
    EXPECT_FALSE(h.ledger->claimStatus(order.id, OrderEventStatus::SUBMITTED))
        << "the executor's SUBMITTED from the order's answer is refused";
  }
}

// One SUBMITTED per order: the stream's later events of an order it already
// introduced publish none.
TEST(HyperliquidUserStream, OnlyTheStreamsFirstEventOfAnOrderIsPrecededBySubmitted)
{
  Harness h;
  const Order order = h.registerOrder(402, kCloidA, kOidA);
  h.goLive();

  h.feed(orderUpdateFrame(kOidA, kCloidA, "open", kT2));
  h.feed(
      liveFrame({Fill{.time = kT3, .tid = kTid3, .oid = kOidA, .sz = "0.05", .cloid = kCloidA}}));
  h.feed(orderUpdateFrame(kOidA, kCloidA, "canceled", kT4));

  EXPECT_EQ(statusesOf(h.events(), order.id),
            (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, OrderEventStatus::ACCEPTED,
                                           OrderEventStatus::PARTIALLY_FILLED,
                                           OrderEventStatus::CANCELED}));
}

// The executor read the answer first and published SUBMITTED: the stream's
// events of the order follow it without one of their own.
TEST(HyperliquidUserStream, AfterTheExecutorClaimedSubmittedTheStreamPublishesNone)
{
  Harness h;
  const Order order = h.registerOrder(403, kCloidA, kOidA);
  h.goLive();
  ASSERT_TRUE(h.ledger->claimStatus(order.id, OrderEventStatus::SUBMITTED));

  h.feed(orderUpdateFrame(kOidA, kCloidA, "open", kT2));
  h.feed(
      liveFrame({Fill{.time = kT3, .tid = kTid3, .oid = kOidA, .sz = "0.05", .cloid = kCloidA}}));
  h.feed(orderUpdateFrame(kOidA, kCloidA, "canceled", kT4));

  EXPECT_EQ(
      statusesOf(h.events(), order.id),
      (std::vector<OrderEventStatus>{OrderEventStatus::ACCEPTED, OrderEventStatus::PARTIALLY_FILLED,
                                     OrderEventStatus::CANCELED}));
}

// The order update of a resting order reaches the stream before the
// executor reads the answer that rests it: the stream publishes SUBMITTED
// and ACCEPTED, and the answer's SUBMITTED is refused.
TEST(HyperliquidUserStream, AnOpenReportAheadOfTheOrdersAnswerIsPrecededBySubmitted)
{
  Desk d;
  d.goLive();
  d.beforeAnswerOf("order",
                   [&](const std::string& body)
                   {
                     d.feed(orderUpdatesFrame({{kOidFirst, cloidIn(body), "open", "0.4"}}));
                   });
  d.executor->submitOrder(d.alo(41, "60000", "0.4"));

  const auto ev = d.events();
  EXPECT_EQ(statusesOf(ev, 41), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                               OrderEventStatus::ACCEPTED}));
  ASSERT_FALSE(ev.empty());
  expectSubmitted(ev[0], 41, kT5);
  ASSERT_TRUE(d.tracker.get(41).has_value());
  EXPECT_EQ(d.tracker.get(41)->exchangeOrderId, std::to_string(kOidFirst));
}

// A fill the stream reports before the order's answer is preceded by
// SUBMITTED, and the answer adds no second one.
TEST(HyperliquidUserStream, AFillTheStreamReportsFirstIsPrecededBySubmitted)
{
  Desk d;
  d.goLive();
  d.beforeAnswerOf("order",
                   [&](const std::string& body)
                   {
                     d.feed(liveFrame({Fill{.time = kT1,
                                            .tid = kTid1,
                                            .oid = kOidFirst,
                                            .sz = "0.1",
                                            .px = "60000.0",
                                            .crossed = false,
                                            .cloid = cloidIn(body)}}));
                   });
  d.executor->submitOrder(d.alo(41, "60000", "0.4"));

  const auto ev = d.events();
  EXPECT_EQ(statusesOf(ev, 41),
            (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                           OrderEventStatus::PARTIALLY_FILLED}));
  ASSERT_FALSE(ev.empty());
  expectSubmitted(ev[0], 41, kT1);
  EXPECT_EQ(sumOf(fillsOf(ev, 41)), qty("0.1"));
}

// The executor's claim of SUBMITTED races the stream's reports on several
// threads. However the claims interleave, each order gets exactly one
// SUBMITTED and one ACCEPTED.
TEST(HyperliquidUserStream, ExactlyOneSubmittedPerOrderWhenTheExecutorRacesTheStream)
{
  constexpr size_t kOrders = 400;
  constexpr size_t kExecutorThreads = 3;
  Harness h;
  std::vector<std::string> cloids;
  for (size_t i = 0; i < kOrders; ++i)
  {
    char buf[35];
    std::snprintf(buf, sizeof(buf), "0x%032zx", i + 1);
    cloids.emplace_back(buf);
    h.registerOrder(1000 + i, cloids.back(), kOidA + i);
  }
  h.goLive();

  // Every thread takes up each order at the same moment.
  std::barrier sync(static_cast<std::ptrdiff_t>(kExecutorThreads + 1));
  std::vector<std::thread> threads;
  for (size_t t = 0; t < kExecutorThreads; ++t)
  {
    threads.emplace_back(
        [&]
        {
          for (size_t i = 0; i < kOrders; ++i)
          {
            sync.arrive_and_wait();
            const OrderId id = 1000 + i;
            if (h.ledger->claimStatus(id, OrderEventStatus::SUBMITTED))
            {
              OrderEvent ev;
              ev.status = OrderEventStatus::SUBMITTED;
              ev.order = *h.ledger->findByCloid(cloids[i]);
              h.bus.publish(std::move(ev));
            }
          }
        });
  }
  threads.emplace_back(
      [&]
      {
        for (size_t i = 0; i < kOrders; ++i)
        {
          sync.arrive_and_wait();
          h.feed(orderUpdateFrame(kOidA + i, cloids[i], "open", kT6));
        }
      });
  for (auto& th : threads)
  {
    th.join();
  }

  const auto ev = h.events();
  for (size_t i = 0; i < kOrders; ++i)
  {
    const auto statuses = statusesOf(ev, 1000 + i);
    SCOPED_TRACE(i);
    EXPECT_EQ(std::count(statuses.begin(), statuses.end(), OrderEventStatus::SUBMITTED), 1);
    EXPECT_EQ(std::count(statuses.begin(), statuses.end(), OrderEventStatus::ACCEPTED), 1);
    EXPECT_EQ(statuses.size(), 2u);
  }
}

// The executor claims an order's SUBMITTED and delays publishing it while the
// stream handles a report of the same order on another thread. The stream
// waits for the executor's turn, so its event still reaches the bus after the
// SUBMITTED.
TEST(HyperliquidUserStream, NothingTheStreamClaimsAfterTheExecutorsSubmittedOvertakesItOnTheBus)
{
  constexpr int kRounds = 5;
  constexpr uint64_t kOrders = 40;
  constexpr auto kLag = 5ms;
  for (int round = 0; round < kRounds; ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    Harness h;
    std::vector<std::string> cloids;
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      char buf[35];
      std::snprintf(buf, sizeof(buf), "0x%032llx", static_cast<unsigned long long>(i + 1));
      cloids.emplace_back(buf);
      h.registerOrder(2000 + i, cloids.back(), kOidA + i);
    }
    h.goLive();

    std::barrier sync(2);
    std::thread executorDoor(
        [&]
        {
          for (uint64_t i = 0; i < kOrders; ++i)
          {
            const OrderId id = 2000 + i;
            sync.arrive_and_wait();
            const HyperliquidOrderLedger::Turn turn = h.ledger->turn(id);
            const bool granted = h.ledger->claimStatus(id, OrderEventStatus::SUBMITTED);
            sync.arrive_and_wait();
            std::this_thread::sleep_for(kLag);
            if (granted)
            {
              OrderEvent ev;
              ev.status = OrderEventStatus::SUBMITTED;
              ev.order = *h.ledger->findByCloid(cloids[i]);
              h.bus.publish(std::move(ev));
            }
          }
        });
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      sync.arrive_and_wait();
      sync.arrive_and_wait();
      if (i % 2 == 0)
      {
        h.feed(orderUpdateFrame(kOidA + i, cloids[i], "open", kT6));
      }
      else
      {
        h.feed(liveFrame({Fill{.time = kT1 + static_cast<int64_t>(i),
                               .tid = 8'000'000 + i,
                               .oid = kOidA + i,
                               .sz = "0.05",
                               .cloid = cloids[i]}}));
      }
    }
    executorDoor.join();

    const auto ev = h.events();
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      SCOPED_TRACE("order " + std::to_string(i));
      EXPECT_EQ(statusesOf(ev, 2000 + i),
                (std::vector<OrderEventStatus>{
                    OrderEventStatus::SUBMITTED,
                    i % 2 == 0 ? OrderEventStatus::ACCEPTED : OrderEventStatus::PARTIALLY_FILLED}));
    }
    if (HasFailure())
    {
      return;
    }
  }
}

// An answer that reports the order filled or rejected on arrival, read before
// the stream's report: the executor publishes SUBMITTED ahead of the fill or
// rejection, and the stream's later reports of the same end add no status. A
// priced fill of an order whose answer had no usable avgPx is still published.
TEST(HyperliquidUserStream, AnAnswerReportingTheOrdersEndOnArrivalLeadsWithSubmitted)
{
  struct Case
  {
    const char* name;
    std::string answer;
    std::vector<OrderEventStatus> expected;
    std::string endStatus;
    std::vector<OrderEventStatus> afterStream;
  };
  const std::vector<Case> cases{
      {"filled",
       R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","avgPx":"60000.0","oid":555}}]}}})",
       {OrderEventStatus::SUBMITTED, OrderEventStatus::FILLED},
       "filled",
       {OrderEventStatus::SUBMITTED, OrderEventStatus::FILLED}},
      {"filled without a usable avgPx",
       R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","oid":555}}]}}})",
       {OrderEventStatus::SUBMITTED, OrderEventStatus::ACCEPTED},
       "filled",
       {OrderEventStatus::SUBMITTED, OrderEventStatus::ACCEPTED, OrderEventStatus::FILLED}},
      {"rejected",
       R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"error":"Order could not immediately match against any resting orders. asset=0"}]}}})",
       {OrderEventStatus::SUBMITTED, OrderEventStatus::REJECTED},
       "iocCancelRejected",
       {OrderEventStatus::SUBMITTED, OrderEventStatus::REJECTED}},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Desk d;
    d.goLive();
    d.exchange->replies["order"].push_back(c.answer);
    d.executor->submitOrder(d.limit(31, "60100", "0.4", TimeInForce::IOC));
    EXPECT_EQ(statusesOf(d.events(), 31), c.expected);

    const auto st = d.tracker.get(31);
    const std::string cloid = st ? st->clientOrderId : cloidIn(d.exchange->bodies.back());
    d.feed(orderUpdatesFrame({{555, cloid, "open", "0.4"}, {555, cloid, c.endStatus, "0.0"}}));
    if (c.endStatus == "filled")
    {
      d.feed(liveFrame({Fill{
          .time = kT1, .tid = kTid1, .oid = 555, .sz = "0.4", .px = "60000.0", .cloid = cloid}}));
    }
    const auto ev = d.events();
    EXPECT_EQ(statusesOf(ev, 31), c.afterStream);
    EXPECT_EQ(std::count_if(ev.begin(), ev.end(),
                            [](const OrderEvent& e)
                            {
                              return e.status == OrderEventStatus::SUBMITTED;
                            }),
              1);
  }
}

// The executor reads an order's answer while the stream handles the venue's
// messages of the same order on another thread. The bus shows events in claim
// order: each order starts with one SUBMITTED, and nothing the stream claimed
// after the executor's SUBMITTED overtakes it.
TEST(HyperliquidUserStream, AnOrdersEventsReachTheBusInClaimOrderWhileBothDoorsSpeakAtOnce)
{
  enum class Kind
  {
    Rests,
    RestsAndFillsInPart,
    FillsOnArrival,
  };
  constexpr int kRounds = 10;
  constexpr uint64_t kOrders = 240;
  constexpr int64_t kStartMs = kT1;
  const auto kindOf = [](uint64_t i)
  {
    return static_cast<Kind>(i % 3);
  };
  for (int round = 0; round < kRounds; ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    Desk d;
    d.goLive();

    std::vector<std::string> cloids(kOrders);
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      const std::string oid = std::to_string(kOidFirst + i);
      d.exchange->replies["order"].push_back(
          kindOf(i) == Kind::FillsOnArrival
              ? R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","avgPx":"60000.0","oid":)" +
                    oid + "}}]}}}"
              : R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":)" +
                    oid + "}}]}}}");
    }

    // The answer to order i is read the moment the venue's thread starts
    // delivering order i's messages.
    std::barrier sync(2);
    uint64_t answered = 0;
    d.exchange->beforeAnswer = [&](const std::string& type, const std::string& body)
    {
      if (type != "order")
      {
        return;
      }
      cloids[answered++] = cloidIn(body);
      sync.arrive_and_wait();
    };
    std::thread venue(
        [&]
        {
          for (uint64_t i = 0; i < kOrders; ++i)
          {
            sync.arrive_and_wait();
            const uint64_t oid = kOidFirst + i;
            const Fill fill{.time = kStartMs + static_cast<int64_t>(i),
                            .tid = 7'000'000 + i,
                            .oid = oid,
                            .sz = kindOf(i) == Kind::FillsOnArrival ? "0.4" : "0.1",
                            .px = "60000.0",
                            .crossed = kindOf(i) == Kind::FillsOnArrival,
                            .cloid = cloids[i]};
            switch (kindOf(i))
            {
              case Kind::Rests:
                d.feed(orderUpdatesFrame({{oid, cloids[i], "open", "0.4"}}));
                break;
              case Kind::RestsAndFillsInPart:
                d.feed(liveFrame({fill}));
                break;
              case Kind::FillsOnArrival:
                d.feed(liveFrame({fill}));
                d.feed(orderUpdatesFrame(
                    {{oid, cloids[i], "open", "0.4"}, {oid, cloids[i], "filled", "0.0"}}));
                break;
            }
          }
        });
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      const OrderId id = 5000 + i;
      d.executor->submitOrder(kindOf(i) == Kind::FillsOnArrival
                                  ? d.limit(id, "60100", "0.4", TimeInForce::IOC)
                                  : d.alo(id, "60000", "0.4"));
    }
    venue.join();

    const auto ev = d.events();
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      SCOPED_TRACE("order " + std::to_string(i));
      const OrderId id = 5000 + i;
      switch (kindOf(i))
      {
        case Kind::Rests:
          EXPECT_EQ(statusesOf(ev, id),
                    (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                   OrderEventStatus::ACCEPTED}));
          break;
        case Kind::RestsAndFillsInPart:
          EXPECT_EQ(statusesOf(ev, id),
                    (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                   OrderEventStatus::PARTIALLY_FILLED}));
          EXPECT_EQ(sumOf(fillsOf(ev, id)), qty("0.1"));
          break;
        case Kind::FillsOnArrival:
          EXPECT_EQ(statusesOf(ev, id), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                                       OrderEventStatus::FILLED}));
          EXPECT_EQ(sumOf(fillsOf(ev, id)), qty("0.4"));
          break;
      }
    }
    if (HasFailure())
    {
      return;
    }
  }
}

// The modify's answer and the venue's frame for it arrive at the same moment
// on two threads, so the replace commits on either: by the executor reading
// the answer, or by the stream binding the new oid. Whichever commits it,
// the old order ends with exactly one REPLACED naming its replacement,
// published ahead of the replacement's ACCEPTED.
TEST(HyperliquidUserStream, AModifyRacingItsFrameEndsTheOldOrderWithOneReplacedAheadOfTheNew)
{
  constexpr int kRounds = 5;
  constexpr uint64_t kOrders = 120;
  constexpr uint64_t kNewOidBase = 900'000;
  for (int round = 0; round < kRounds; ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    Desk d;
    d.goLive();

    std::vector<std::string> cloids;
    std::vector<Order> replacements;
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      cloids.push_back(d.restingOrder(6000 + i));
      replacements.push_back(d.alo(7000 + i, "60100", "0.4"));
    }

    std::barrier sync(2);
    d.exchange->beforeAnswer = [&](const std::string& type, const std::string&)
    {
      if (type == "modify")
      {
        sync.arrive_and_wait();
      }
    };
    std::thread venue(
        [&]
        {
          for (uint64_t i = 0; i < kOrders; ++i)
          {
            sync.arrive_and_wait();
            d.feed(d.modifyFrame(cloids[i], kNewOidBase + i, kOidFirst + i));
          }
        });
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      d.executor->replaceOrder(6000 + i, replacements[i]);
    }
    venue.join();

    const auto ev = d.events();
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      SCOPED_TRACE("order " + std::to_string(i));
      const OrderId oldId = 6000 + i;
      EXPECT_EQ(statusesOf(ev, oldId), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                                      OrderEventStatus::REPLACED}));
      EXPECT_EQ(statusesOf(ev, replacements[i].id),
                (std::vector<OrderEventStatus>{OrderEventStatus::ACCEPTED}));
      expectReplacedOnce(ev, oldId, replacements[i]);
      EXPECT_EQ(d.tracker.get(oldId)->status, OrderEventStatus::REPLACED);
      EXPECT_EQ(d.ledger->findByOid(kNewOidBase + i)->id, replacements[i].id);
    }
    if (HasFailure())
    {
      return;
    }
  }
}

}  // namespace

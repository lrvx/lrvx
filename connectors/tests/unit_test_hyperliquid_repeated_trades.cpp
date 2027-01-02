/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Hyperliquid begins every trades subscription with a frame of the coin's last
 * trades, and the connector subscribes again after each reconnect. These tests
 * pin which trades of such frames reach the TradeBus.
 *
 * Each trade is given its own price, so a list of prices says which trades were
 * published and in what order.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_exchange_connector.h"

#include <lrvx/book/bus/book_update_bus.h>
#include <lrvx/book/bus/trade_bus.h>
#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/log/atomic_logger.h>
#include <lrvx/util/base/time.h>

#include "loopback_ws_server.h"

#include <ixwebsocket/IXWebSocketServer.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr int64_t kT = 1'700'000'000'000;  // venue time, ms

using Prices = std::vector<int>;

struct Tr
{
  int px;
  std::optional<int64_t> ms;
  std::optional<uint64_t> tid;
  std::string coin = "BTC";
  std::string pxText = {};  // sent instead of px when set
  std::string sz = "1";
};

std::string frame(const std::vector<Tr>& trades)
{
  std::string out = R"({"channel":"trades","data":[)";
  for (size_t i = 0; i < trades.size(); ++i)
  {
    const Tr& t = trades[i];
    out += i ? "," : "";
    out += R"({"coin":")" + t.coin + R"(","side":"B","px":")" +
           (t.pxText.empty() ? std::to_string(t.px) : t.pxText) + R"(","sz":")" + t.sz + '"';
    if (t.ms)
    {
      out += R"(,"time":)" + std::to_string(*t.ms);
    }
    // The venue sends the zero hash for many unrelated trades.
    out += R"(,"hash":"0x0000000000000000000000000000000000000000000000000000000000000000")";
    if (t.tid)
    {
      out += R"(,"tid":)" + std::to_string(*t.tid);
    }
    out += "}";
  }
  return out + "]}";
}

// Distinct 50-bit ids in no particular order, like the venue's.
uint64_t scatteredTid(uint64_t i) { return (i * 0x9E3779B97F4A7ULL + 12345) & ((1ULL << 50) - 1); }

int64_t nowMs() { return nowUnixNanos().raw() / 1'000'000; }

int priceOf(const TradeEvent& ev)
{
  return static_cast<int>(std::llround(ev.trade.price.toDouble()));
}

class TradeCapture final : public IMarketDataSubscriber
{
 public:
  SubscriberId id() const override { return 81; }

  void onTrade(const TradeEvent& ev) override
  {
    {
      std::lock_guard<std::mutex> lk(_m);
      _events.push_back(ev);
    }
    _cv.notify_all();
  }

  std::vector<TradeEvent> take()
  {
    std::lock_guard<std::mutex> lk(_m);
    return std::exchange(_events, {});
  }

  bool waitForPrice(int px, std::chrono::seconds timeout)
  {
    std::unique_lock<std::mutex> lk(_m);
    return _cv.wait_for(lk, timeout,
                        [&]
                        {
                          return std::any_of(_events.begin(), _events.end(),
                                             [&](const TradeEvent& ev)
                                             {
                                               return priceOf(ev) == px;
                                             });
                        });
  }

 private:
  std::mutex _m;
  std::condition_variable _cv;
  std::vector<TradeEvent> _events;
};

// The endpoint refuses connections unless a test gives another one, so after
// start() no socket delivers and the test may call handleMessage itself.
struct Feed
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  SymbolRegistry registry;
  TradeCapture capture;
  std::unique_ptr<HyperliquidExchangeConnector> connector;

  explicit Feed(const std::string& url = test::refusingUrl(), int reconnectDelayMs = 60'000,
                InstrumentFetch instrumentFetch = {})
  {
    const auto dir = std::filesystem::temp_directory_path() / "lrvx_hl_repeated_trades_logs";
    std::filesystem::create_directories(dir);
    AtomicLoggerOptions logOpts;
    logOpts.directory = dir.string();
    logOpts.basename = "repeated_trades.log";

    HyperliquidConfig cfg;
    cfg.wsEndpoint = url;
    cfg.instrumentInfoUrl.clear();  // offline: start() reads no instrument info
    if (instrumentFetch)
    {
      cfg.instrumentInfoUrl = "http://unused";
      cfg.instrumentFetch = std::move(instrumentFetch);
    }
    cfg.symbols = {"BTC", "ETH"};
    cfg.reconnectDelayMs = reconnectDelayMs;
    cfg.staleDataTimeoutMs = 1000;
    connector = std::make_unique<HyperliquidExchangeConnector>(
        cfg, &bookBus, &tradeBus, &registry, std::make_shared<AtomicLogger>(logOpts));

    tradeBus.subscribe(&capture);
    bookBus.start();
    tradeBus.start();
  }

  ~Feed()
  {
    connector->stop();
    bookBus.stop();
    tradeBus.stop();
  }

  std::vector<TradeEvent> publishedEvents()
  {
    tradeBus.flush();
    return capture.take();
  }

  // Prices published since the last call.
  Prices published()
  {
    Prices out;
    for (const auto& ev : publishedEvents())
    {
      out.push_back(priceOf(ev));
    }
    return out;
  }

  Prices publishedFrom(const std::vector<Tr>& trades)
  {
    connector->handleMessage(frame(trades));
    return published();
  }

  void reconnect() { connector->handleDisconnect(1006, "test"); }
};

// Answers the n-th trades subscription with the n-th frame and closes the
// connection after every frame but the last.
class ReconnectServer
{
 public:
  explicit ReconnectServer(std::vector<std::string> frames) : _frames(std::move(frames))
  {
    // ix needs the port up front; another process may take a released one.
    for (int attempt = 0; attempt < 10 && !_listening; ++attempt)
    {
      uint16_t port = 0;
      ::close(test::bindLoopback(port));
      _server = std::make_unique<ix::WebSocketServer>(port, "127.0.0.1");
      _server->setOnClientMessageCallback(
          [this](const std::shared_ptr<ix::ConnectionState>&, ix::WebSocket& ws,
                 const ix::WebSocketMessagePtr& msg)
          {
            if (msg->type == ix::WebSocketMessageType::Message &&
                msg->str.find(R"("type":"trades","coin":"BTC")") != std::string::npos)
            {
              answer(ws);
            }
          });
      _listening = _server->listenAndStart();
      _url = "ws://127.0.0.1:" + std::to_string(port);
    }
  }

  ~ReconnectServer() { _server->stop(); }

  bool listening() const { return _listening; }
  const std::string& url() const { return _url; }

 private:
  void answer(ix::WebSocket& ws)
  {
    size_t n = 0;
    {
      std::lock_guard<std::mutex> lk(_m);
      n = _subscriptions++;
    }
    if (n < _frames.size())
    {
      ws.sendText(_frames[n]);
    }
    if (n + 1 < _frames.size())
    {
      ws.close();
    }
  }

  const std::vector<std::string> _frames;
  std::unique_ptr<ix::WebSocketServer> _server;
  bool _listening{false};
  std::string _url;
  std::mutex _m;
  size_t _subscriptions{0};
};

}  // namespace

// Without start() the age of a trade does not matter, only repeats are dropped.
TEST(HyperliquidRepeatedTrades, RecordedFrameIsPublishedOnceOffline)
{
  std::ifstream in(std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/ws/trades.json");
  ASSERT_TRUE(in.good());
  std::stringstream data;
  data << in.rdbuf();
  const std::string recorded = R"({"channel":"trades","data":)" + data.str() + "}";

  Feed f;
  f.connector->handleMessage(recorded);
  EXPECT_EQ(f.published(), (Prices{44208, 44209, 44208}));
  f.connector->handleMessage(recorded);
  EXPECT_EQ(f.published(), Prices{});
}

TEST(HyperliquidRepeatedTrades, ReconnectPublishesOnlyNewerTrades)
{
  // 1..106, two trades per millisecond.
  std::vector<Tr> all;
  for (int i = 1; i <= 106; ++i)
  {
    all.push_back({i, kT + i / 2, scatteredTid(i)});
  }
  const auto range = [&](int first, int last)
  {
    return std::vector<Tr>(all.begin() + first - 1, all.begin() + last);
  };

  Feed f;
  for (int i = 1; i <= 100; ++i)
  {
    ASSERT_EQ(f.publishedFrom(range(i, i)), Prices{i});
  }

  f.reconnect();
  f.connector->handleMessage(frame(range(74, 103)));
  const auto events = f.publishedEvents();
  ASSERT_EQ(events.size(), 3u);
  for (int i = 0; i < 3; ++i)
  {
    EXPECT_EQ(priceOf(events[i]), 101 + i);
    EXPECT_EQ(events[i].trade.exchangeTsNs.raw(), *all[100 + i].ms * 1'000'000);
  }

  f.reconnect();
  EXPECT_EQ(f.publishedFrom(range(74, 103)), Prices{});
  f.reconnect();
  EXPECT_EQ(f.publishedFrom(range(1, 106)), (Prices{104, 105, 106}));
}

TEST(HyperliquidRepeatedTrades, EveryTidOfOneMillisecondIsPublishedOnce)
{
  Feed f;
  EXPECT_EQ(f.publishedFrom({{1, kT, 900}, {2, kT, 100}}), (Prices{1, 2}));
  EXPECT_EQ(f.publishedFrom({{3, kT, 500}}), Prices{3});
  f.reconnect();
  EXPECT_EQ(f.publishedFrom({{1, kT, 900}, {2, kT, 100}, {3, kT, 500}, {4, kT, 300}}), Prices{4});
  f.reconnect();
  EXPECT_EQ(f.publishedFrom({{1, kT, 900}, {2, kT, 100}, {3, kT, 500}, {4, kT, 300}}), Prices{});
}

TEST(HyperliquidRepeatedTrades, LargeBurstInOneMillisecondIsNotRepeated)
{
  std::vector<Tr> burst;
  for (int i = 1; i <= 1000; ++i)
  {
    burst.push_back({i, kT, scatteredTid(i)});
  }

  Feed f;
  EXPECT_EQ(f.publishedFrom(burst).size(), 1000u);
  f.reconnect();
  EXPECT_EQ(f.publishedFrom(burst).size(), 0u);
}

TEST(HyperliquidRepeatedTrades, SameTidAtANewerTimeIsANewTrade)
{
  Feed f;
  EXPECT_EQ(f.publishedFrom({{1, kT, 7}, {2, kT + 1, 7}}), (Prices{1, 2}));
  EXPECT_EQ(f.publishedFrom({{3, kT + 2, 7}}), Prices{3});
  EXPECT_EQ(f.publishedFrom({{1, kT, 7}, {2, kT + 1, 7}, {3, kT + 2, 7}}), Prices{});
}

TEST(HyperliquidRepeatedTrades, TwinsWithDifferentTidsAreTwoTrades)
{
  Feed f;
  EXPECT_EQ(f.publishedFrom({{5, kT, 1}, {5, kT, 2}}), (Prices{5, 5}));
  f.reconnect();
  EXPECT_EQ(f.publishedFrom({{5, kT, 1}, {5, kT, 2}, {5, kT, 3}}), Prices{5});
}

TEST(HyperliquidRepeatedTrades, TidsAreComparedInFull)
{
  Feed f;
  EXPECT_EQ(f.publishedFrom({{1, kT, 7}, {2, kT, 7 + (1ULL << 32)}, {3, kT, 7 + (1ULL << 49)}}),
            (Prices{1, 2, 3}));
}

TEST(HyperliquidRepeatedTrades, CoinsAreIndependent)
{
  Feed f;
  EXPECT_EQ(f.publishedFrom({{1, kT + 1000, 7, "BTC"}}), Prices{1});

  // Older than BTC's newest, and then BTC's very time and tid.
  f.connector->handleMessage(frame({{2, kT, 8, "ETH"}, {3, kT + 1000, 7, "ETH"}}));
  const auto eth = f.publishedEvents();
  ASSERT_EQ(eth.size(), 2u);
  EXPECT_EQ(eth[0].trade.symbol, f.connector->resolveSymbolId("ETH"));
  EXPECT_EQ(eth[1].trade.symbol, f.connector->resolveSymbolId("ETH"));

  f.reconnect();
  EXPECT_EQ(f.publishedFrom({{1, kT + 1000, 7, "BTC"}, {4, kT + 1001, 9, "BTC"}}), Prices{4});
  EXPECT_EQ(f.publishedFrom({{3, kT + 1000, 7, "ETH"}, {5, kT + 1001, 9, "ETH"}}), Prices{5});
}

TEST(HyperliquidRepeatedTrades, FirstFrameDropsTradesMadeBeforeStart)
{
  Feed f;
  const int64_t before = nowMs() - 1;
  f.connector->start();
  const int64_t after = nowMs() + 1;

  EXPECT_EQ(f.publishedFrom({{1, before - 5000, 1}, {2, before, 2}, {3, after, 3}}), Prices{3});
  // BTC's first frame is not ETH's.
  EXPECT_EQ(f.publishedFrom({{4, before, 1, "ETH"}, {5, after, 2, "ETH"}}), Prices{5});
}

TEST(HyperliquidRepeatedTrades, TradeMadeWhileStartReadsInstrumentInfoIsPublished)
{
  std::optional<int64_t> inStart;
  Feed f(test::refusingUrl(), 60'000,
         [&](const std::string&, const std::string&) -> std::expected<std::string, std::string>
         {
           inStart = inStart.value_or(nowMs());
           std::this_thread::sleep_for(std::chrono::milliseconds(20));
           return std::unexpected("offline");
         });
  f.connector->start();
  ASSERT_TRUE(inStart);

  EXPECT_EQ(f.publishedFrom({{1, *inStart - 60'000, 1}, {2, *inStart, 2}}), Prices{2});
}

TEST(HyperliquidRepeatedTrades, LaterFramesAreNotHeldAgainstTheClock)
{
  Feed f;
  const int64_t old = nowMs() - 60'000;
  f.connector->start();

  EXPECT_EQ(f.publishedFrom({{1, old, 1}, {2, old + 1, 2}}), Prices{});
  EXPECT_EQ(f.publishedFrom({{3, old + 2, 3}}), Prices{3});
  f.reconnect();
  EXPECT_EQ(f.publishedFrom({{1, old, 1}, {2, old + 1, 2}, {3, old + 2, 3}, {4, old + 3, 4}}),
            Prices{4});
}

TEST(HyperliquidRepeatedTrades, TradeSkippedAtStartStaysSkippedWhenRepeated)
{
  Feed f;
  const int64_t old = nowMs() - 60'000;
  f.connector->start();

  EXPECT_EQ(f.publishedFrom({{1, old, 1}, {2, old + 1, 2}}), Prices{});
  f.reconnect();
  EXPECT_EQ(f.publishedFrom({{1, old, 1}, {2, old + 1, 2}, {3, old + 1, 3}}), Prices{3});
}

TEST(HyperliquidRepeatedTrades, StartRuleWaitsForTheFirstTradesFrame)
{
  Feed f;
  const int64_t old = nowMs() - 60'000;
  f.connector->start();
  const int64_t after = nowMs() + 1;

  f.connector->handleMessage(
      R"({"channel":"l2Book","data":{"coin":"BTC","time":1700000000000,"levels":)"
      R"([[{"px":"100","sz":"1","n":1}],[{"px":"101","sz":"1","n":1}]]}})");
  f.reconnect();
  EXPECT_EQ(f.publishedFrom({{1, old, 1}, {2, after, 2}}), Prices{2});
}

TEST(HyperliquidRepeatedTrades, RestartAppliesTheStartRuleAgainAndRepeatsNothing)
{
  Feed f;
  const int64_t old = nowMs() - 60'000;
  const int64_t ahead = nowMs() + 600'000;

  f.connector->start();
  EXPECT_EQ(f.publishedFrom({{1, old, 1}}), Prices{});
  EXPECT_EQ(f.publishedFrom({{2, old + 1, 2}}), Prices{2});
  f.connector->stop();

  // Trade 3 is newer than all seen, yet made before the second start().
  f.connector->start();
  EXPECT_EQ(f.publishedFrom({{1, old, 1}, {2, old + 1, 2}, {3, old + 2, 3}, {4, ahead, 4}}),
            Prices{4});
  f.connector->stop();

  // Trade 4 passes the start rule; only having been published keeps it out.
  f.connector->start();
  EXPECT_EQ(f.publishedFrom({{3, old + 2, 3}, {4, ahead, 4}, {5, ahead, 5}}), Prices{5});
}

TEST(HyperliquidRepeatedTrades, TradeWithoutTimeIsPublishedAndDisturbsNothing)
{
  Feed f;
  f.connector->handleMessage(frame({{1, kT, 1}, {2, std::nullopt, 2}, {3, kT + 1, 3}}));
  const auto events = f.publishedEvents();
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(priceOf(events[1]), 2);
  EXPECT_EQ(events[1].trade.exchangeTsNs.raw(), 0);

  EXPECT_EQ(f.publishedFrom({{1, kT, 1}, {4, std::nullopt, 4}, {3, kT + 1, 3}, {5, kT + 2, 5}}),
            (Prices{4, 5}));
}

TEST(HyperliquidRepeatedTrades, TradeWithoutTimeDoesNotEndTheStartRule)
{
  Feed f;
  const int64_t old = nowMs() - 60'000;
  f.connector->start();
  EXPECT_EQ(f.publishedFrom({{1, std::nullopt, 1}, {2, old, 2}}), Prices{1});
}

TEST(HyperliquidRepeatedTrades, TradeWithoutTidIsDroppedOnlyWhenOlder)
{
  Feed f;
  EXPECT_EQ(f.publishedFrom({{1, kT, 1}}), Prices{1});
  EXPECT_EQ(f.publishedFrom(
                {{2, kT - 1, std::nullopt}, {3, kT, std::nullopt}, {4, kT + 1, std::nullopt}}),
            (Prices{3, 4}));
  EXPECT_EQ(f.publishedFrom({{5, kT + 1, std::nullopt}}), Prices{5});
}

TEST(HyperliquidRepeatedTrades, UnparseableTradeDoesNotCountAsSeen)
{
  Feed f;
  EXPECT_EQ(f.publishedFrom({{1, kT, 1, "BTC", "garbage"}, {2, kT + 9, 2, "BTC", "", "garbage"}}),
            Prices{});
  EXPECT_EQ(f.publishedFrom({{1, kT, 1}, {2, kT + 9, 2}}), (Prices{1, 2}));
}

TEST(HyperliquidRepeatedTrades, FrameOfRepeatsCountsAsFeedActivity)
{
  Feed f;
  int staleReports = 0;
  f.connector->setErrorCallbacks(
      [](std::string_view)
      {
      },
      [](uint64_t, uint64_t)
      {
      },
      [&](SymbolId, uint64_t)
      {
        ++staleReports;
      });
  const auto pollPastTheWindow = [&]
  {
    f.connector->pollFeedHealth(MonoNanos::fromRaw(nowMonoNanos().raw() + 2'000'000'000));
  };

  f.connector->handleMessage(frame({{1, kT, 1}}));
  pollPastTheWindow();
  ASSERT_EQ(staleReports, 1);

  // One report per quiet spell: a second one means the repeat ended the first.
  f.connector->handleMessage(frame({{1, kT, 1}}));
  pollPastTheWindow();
  EXPECT_EQ(staleReports, 2);
}

TEST(HyperliquidRepeatedTrades, RealReconnectPublishesEachTradeOnce)
{
  const int64_t old = nowMs() - 60'000;
  const int64_t live = nowMs() + 600'000;  // after start() however slow the run is
  const std::vector<Tr> first = {{1, old, 1}, {2, old + 1, 2}, {3, live, 3}, {4, live, 4}};
  std::vector<Tr> second = first;
  second.insert(second.end(), {{5, live, 5}, {6, live + 1, 6}});

  ReconnectServer server({frame(first), frame(second)});
  ASSERT_TRUE(server.listening());
  Feed f(server.url(), 10);
  f.connector->start();

  ASSERT_TRUE(f.capture.waitForPrice(6, std::chrono::seconds(30)));
  f.connector->stop();
  EXPECT_EQ(f.published(), (Prices{3, 4, 5, 6}));
}

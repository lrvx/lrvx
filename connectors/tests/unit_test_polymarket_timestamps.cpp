/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Offline protocol test: Polymarket book/price_change/trade
 * messages carry the venue's own "timestamp" field, but the connector used
 * to stamp exchangeTsNs with local processing time instead of reading it.
 * Feed frames with a timestamp far in the past and assert the event
 * reports that timestamp, not "now".
 */

#include "lrvx-connectors/polymarket/polymarket_exchange_connector.h"

#include <lrvx/book/bus/book_update_bus.h>
#include <lrvx/book/bus/trade_bus.h>
#include <lrvx/book/events/book_update_event.h>
#include <lrvx/common.h>
#include <lrvx/log/atomic_logger.h>
#include <lrvx/util/base/time.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

std::string tempLogDir()
{
  auto dir = std::filesystem::temp_directory_path() / "lrvx_poly_timestamp_test_logs";
  std::filesystem::create_directories(dir);
  return dir.string();
}

class CapturingSub final : public IMarketDataSubscriber
{
 public:
  SubscriberId id() const override { return 12; }

  void onBookUpdate(const BookUpdateEvent& ev) override
  {
    std::lock_guard<std::mutex> lk(_m);
    _bookTs.push_back(ev.update.exchangeTsNs);
    _bookSystemTs.push_back(ev.update.systemTsNs);
    _bookSources.push_back(ev.sourceExchange);
    _bookRecvNs.push_back(ev.recvNs.raw());
  }

  void onTrade(const TradeEvent& ev) override
  {
    std::lock_guard<std::mutex> lk(_m);
    _tradeTs.push_back(ev.trade.exchangeTsNs);
  }

  std::vector<UnixNanos> bookTimestamps()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _bookTs;
  }

  std::vector<UnixNanos> bookSystemTimestamps()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _bookSystemTs;
  }

  std::vector<ExchangeId> bookSources()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _bookSources;
  }

  std::vector<uint64_t> bookRecvNs()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _bookRecvNs;
  }

  std::vector<UnixNanos> tradeTimestamps()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _tradeTs;
  }

 private:
  std::mutex _m;
  std::vector<UnixNanos> _bookTs;
  std::vector<UnixNanos> _bookSystemTs;
  std::vector<UnixNanos> _tradeTs;
  std::vector<ExchangeId> _bookSources;
  std::vector<uint64_t> _bookRecvNs;
};

// 2023-11-14T22:13:20Z, i.e. deep in the past relative to "now" in any CI
// run -- if exchangeTsNs came from processing time instead of the venue's
// own field, it would land within a few seconds of "now", not here.
constexpr int64_t kVenueTimestampMs = 1700000000000LL;

}  // namespace

TEST(PolymarketTimestamps, BookEventUsesVenueTimestamp)
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  CapturingSub sub;
  bookBus.subscribe(&sub);
  bookBus.start();
  tradeBus.start();

  SymbolRegistry registry;
  AtomicLoggerOptions logOpts;
  logOpts.directory = tempLogDir();
  logOpts.basename = "poly_ts_book.log";
  auto logger = std::make_shared<AtomicLogger>(logOpts);

  PolymarketConfig cfg;
  cfg.wsEndpoint = "wss://unused.invalid";
  cfg.tokenIds = {"TOKEN"};
  PolymarketExchangeConnector connector(cfg, &bookBus, &tradeBus, &registry, logger);

  const UnixNanos beforeCall = nowUnixNanos();

  connector.handleMessage(
      R"({"event_type":"book","asset_id":"TOKEN","market":"0xabc",)"
      R"("bids":[{"price":"0.40","size":"100"}],"asks":[{"price":"0.60","size":"80"}],)"
      R"("timestamp":")" +
      std::to_string(kVenueTimestampMs) + R"("})");

  bookBus.flush();
  bookBus.stop();
  tradeBus.stop();

  const auto ts = sub.bookTimestamps();
  ASSERT_EQ(ts.size(), 1u);

  const UnixNanos expected = msToUnixNs(kVenueTimestampMs);
  EXPECT_EQ(ts[0], expected) << "exchangeTsNs must be the venue's own timestamp field, not "
                                "processing time";
  // Sanity: the venue timestamp is indeed far in the past relative to
  // "now" (beforeCall - ts[0] is a large positive number of nanoseconds)
  // -- if this ever fires, the fixture's constant needs updating, not the
  // connector.
  EXPECT_GT((beforeCall - ts[0]).count(), 0)
      << "test fixture's venue timestamp should be in the past relative to `now`";
}

TEST(PolymarketTimestamps, PriceChangeEventUsesVenueTimestamp)
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  CapturingSub sub;
  bookBus.subscribe(&sub);
  bookBus.start();
  tradeBus.start();

  SymbolRegistry registry;
  AtomicLoggerOptions logOpts;
  logOpts.directory = tempLogDir();
  logOpts.basename = "poly_ts_delta.log";
  auto logger = std::make_shared<AtomicLogger>(logOpts);

  PolymarketConfig cfg;
  cfg.wsEndpoint = "wss://unused.invalid";
  cfg.tokenIds = {"TOKEN"};
  PolymarketExchangeConnector connector(cfg, &bookBus, &tradeBus, &registry, logger);

  connector.handleMessage(
      R"([{"event_type":"book","asset_id":"TOKEN","bids":[{"price":"0.40","size":"100"}],"asks":[{"price":"0.60","size":"80"}]}])");
  connector.handleMessage(
      R"({"event_type":"price_change","market":"0xabc","price_changes":[)"
      R"({"asset_id":"TOKEN","price":"0.41","size":"50","side":"BUY","hash":"h"}],"timestamp":)" +
      std::to_string(kVenueTimestampMs) + "}");

  bookBus.flush();
  bookBus.stop();
  tradeBus.stop();

  const auto ts = sub.bookTimestamps();
  ASSERT_EQ(ts.size(), 2u);  // initial snapshot, then the delta

  const UnixNanos expected = msToUnixNs(kVenueTimestampMs);
  EXPECT_EQ(ts[1], expected) << "the delta's exchangeTsNs must come from the message's own "
                                "\"timestamp\" field";
}

TEST(PolymarketTimestamps, TradeEventUsesVenueTimestamp)
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  CapturingSub sub;
  tradeBus.subscribe(&sub);
  bookBus.start();
  tradeBus.start();

  SymbolRegistry registry;
  AtomicLoggerOptions logOpts;
  logOpts.directory = tempLogDir();
  logOpts.basename = "poly_ts_trade.log";
  auto logger = std::make_shared<AtomicLogger>(logOpts);

  PolymarketConfig cfg;
  cfg.wsEndpoint = "wss://unused.invalid";
  cfg.tokenIds = {"TOKEN"};
  PolymarketExchangeConnector connector(cfg, &bookBus, &tradeBus, &registry, logger);

  connector.handleMessage(
      R"({"event_type":"last_trade_price","asset_id":"TOKEN","price":"0.55","size":"10",)"
      R"("side":"BUY","timestamp":")" +
      std::to_string(kVenueTimestampMs) + R"("})");

  tradeBus.flush();
  bookBus.stop();
  tradeBus.stop();

  const auto ts = sub.tradeTimestamps();
  ASSERT_EQ(ts.size(), 1u);

  const UnixNanos expected = msToUnixNs(kVenueTimestampMs);
  EXPECT_EQ(ts[0], expected);
}

// A book event that does not name the venue it came from is invisible to
// cross-venue consumers: CompositeBookMatrix::onBookUpdate returns at its
// first line when sourceExchange is out of range, and InvalidExchangeId
// always is. Both shapes this connector publishes -- the snapshot and the
// price_change delta -- have to carry it.
TEST(PolymarketTimestamps, BookEventsNameTheirSourceExchange)
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  CapturingSub sub;
  bookBus.subscribe(&sub);
  bookBus.start();
  tradeBus.start();

  SymbolRegistry registry;
  AtomicLoggerOptions logOpts;
  logOpts.directory = tempLogDir();
  logOpts.basename = "poly_source_exchange.log";
  auto logger = std::make_shared<AtomicLogger>(logOpts);

  PolymarketConfig cfg;
  cfg.wsEndpoint = "wss://unused.invalid";
  cfg.tokenIds = {"TOKEN"};
  PolymarketExchangeConnector connector(cfg, &bookBus, &tradeBus, &registry, logger);

  const ExchangeId expected = registry.getExchangeId(connector.exchangeId());
  ASSERT_NE(expected, InvalidExchangeId)
      << "the connector must register itself with the registry, or its events can name no venue";

  connector.handleMessage(
      R"([{"event_type":"book","asset_id":"TOKEN","bids":[{"price":"0.40","size":"100"}],"asks":[{"price":"0.60","size":"80"}]}])");
  connector.handleMessage(
      R"({"event_type":"price_change","market":"0xabc","price_changes":[)"
      R"({"asset_id":"TOKEN","price":"0.41","size":"50","side":"BUY","hash":"h"}],"timestamp":1})");

  bookBus.flush();
  bookBus.stop();
  tradeBus.stop();

  const auto sources = sub.bookSources();
  ASSERT_EQ(sources.size(), 2u);
  EXPECT_EQ(sources[0], expected) << "the snapshot must name polymarket as its source";
  EXPECT_EQ(sources[1], expected) << "the price_change delta must name it too";

  const auto recv = sub.bookRecvNs();
  ASSERT_EQ(recv.size(), 2u);
  EXPECT_NE(recv[0], 0u);
  EXPECT_NE(recv[1], 0u);
}

// systemTsNs is the local wall clock when the message arrived: inside the two
// clock readings around the call, and one value for every update of a message.
TEST(PolymarketTimestamps, SystemTimestampIsTheLocalReceiveTime)
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  CapturingSub sub;
  bookBus.subscribe(&sub);
  bookBus.start();
  tradeBus.start();

  SymbolRegistry registry;
  AtomicLoggerOptions logOpts;
  logOpts.directory = tempLogDir();
  logOpts.basename = "poly_system_ts.log";
  auto logger = std::make_shared<AtomicLogger>(logOpts);

  PolymarketConfig cfg;
  cfg.wsEndpoint = "wss://unused.invalid";
  cfg.tokenIds = {"TOKEN", "OTHER"};
  PolymarketExchangeConnector connector(cfg, &bookBus, &tradeBus, &registry, logger);

  const std::string venueTs = std::to_string(kVenueTimestampMs);
  const std::string messages[] = {
      // One snapshot.
      R"({"event_type":"book","asset_id":"TOKEN","market":"0xabc",)"
      R"("bids":[{"price":"0.40","size":"100"}],"asks":[{"price":"0.60","size":"80"}],)"
      R"("timestamp":")" +
          venueTs + R"("})",
      // An array of two snapshots.
      R"([{"event_type":"book","asset_id":"TOKEN","bids":[{"price":"0.40","size":"100"}],)"
      R"("asks":[{"price":"0.60","size":"80"}],"timestamp":")" +
          venueTs +
          R"("},{"event_type":"book","asset_id":"OTHER","bids":[{"price":"0.30","size":"10"}],)"
          R"("asks":[{"price":"0.70","size":"20"}],"timestamp":")" +
          venueTs + R"("}])",
      // A price_change that touches two assets.
      R"({"event_type":"price_change","market":"0xabc","price_changes":[)"
      R"({"asset_id":"TOKEN","price":"0.41","size":"50","side":"BUY","hash":"h"},)"
      R"({"asset_id":"OTHER","price":"0.31","size":"5","side":"BUY","hash":"i"}],"timestamp":")" +
          venueTs + R"("})",
  };
  const size_t updatesPerMessage[] = {1, 2, 2};

  size_t seen = 0;
  for (size_t m = 0; m < std::size(messages); ++m)
  {
    SCOPED_TRACE("message " + std::to_string(m));
    const UnixNanos before = nowUnixNanos();
    connector.handleMessage(messages[m]);
    const UnixNanos after = nowUnixNanos();
    bookBus.flush();

    const auto ts = sub.bookSystemTimestamps();
    ASSERT_EQ(ts.size(), seen + updatesPerMessage[m]);
    EXPECT_GE(ts[seen].raw(), before.raw());
    EXPECT_LE(ts[seen].raw(), after.raw());
    for (size_t i = seen + 1; i < ts.size(); ++i)
    {
      EXPECT_EQ(ts[i].raw(), ts[seen].raw()) << "one message, one receive time";
    }
    seen = ts.size();
  }

  bookBus.stop();
  tradeBus.stop();
}

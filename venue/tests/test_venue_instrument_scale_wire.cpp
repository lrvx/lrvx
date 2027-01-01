/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Instruments with a priceScale and a qtyScale of their own, over sockets: a
 * FIX client trades, amends and quotes in decimals while the engine and the
 * ledger count in the raws of the instrument; what it is told again, on request
 * and after a restart, is what it was told the first time; and one FIX market
 * data connection carries instruments of different scales. The codecs on their
 * own are in test_venue_instrument_scale.cpp.
 */

#include "support/journal_files.h"
#include "support/session_peers.h"

#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/fix_md_codec.h"
#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/md_distribution.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/metrics.h"
#include "lrvx-venue/sequenced_shard.h"
#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/symbol_scales.h"
#include "lrvx-venue/tcp_gateway.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr SymbolId kSymbol = 1;  // the one FixPeer names in its orders
constexpr AssetId kMoney = 1;
constexpr AssetId kCoin = 101;
constexpr uint64_t kClient = 5;    // trades over FIX
constexpr uint64_t kOpposite = 6;  // trades with it, in raws

using Client = FixPeer<TcpConnection>;

SymbolConfig instrument(SymbolId id, int64_t priceScale, int64_t qtyScale)
{
  SymbolConfig c;
  c.id = id;
  c.priceScale = priceScale;
  c.qtyScale = qtyScale;
  c.baseAsset = static_cast<AssetId>(kCoin - kSymbol + id);
  c.quoteAsset = kMoney;
  return c;
}

// 0.01 is 10'000 raws here and a coin is 10'000.
SymbolConfig coinInstrument() { return instrument(kSymbol, 1'000'000, 10'000); }

SymbolScales tableOf(const std::vector<SymbolConfig>& instruments)
{
  SymbolScales t;
  for (const SymbolConfig& c : instruments)
  {
    t.add(c);
  }
  return t;
}

InboundCommand rawOrder(OrderId id, SymbolId symbol, Side side, int64_t price, int64_t quantity,
                        uint64_t account)
{
  NewOrder o;
  o.id = id;
  o.symbol = symbol;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = Price::fromRaw(price);
  o.quantity = Quantity::fromRaw(quantity);
  o.accountId = account;
  return InboundCommand{o};
}

// The fields of these tags that the message has, in this order.
std::string fieldsOf(const FixMessage& m, const std::vector<int>& tags)
{
  std::string text;
  for (const int tag : tags)
  {
    if (m.has(tag))
    {
      text += (text.empty() ? "" : " ") + std::to_string(tag) + "=" + m[tag];
    }
  }
  return text;
}

// What a report says happened, and every number in it.
std::string figuresOf(const FixMessage& m)
{
  return fieldsOf(m, {150, 39, 44, 32, 31, 6, 151, 14});
}

// The FIX endpoint of one account.
std::unique_ptr<TcpGateway> gatewayFor(uint64_t account, const SymbolScales& scales,
                                       SessionRegistry& registry, FixSessionHost& host,
                                       GatewayCounters& counters)
{
  auto gw = std::make_unique<TcpGateway>(
      [scales](const uint8_t* p, size_t n)
      { return FixCodec::decode(scales, std::string(reinterpret_cast<const char*>(p), n)); },
      account);
  gw->setAccounts({account});
  gw->setDelivery(&registry,
                  [scales](const OutboundEvent& e, uint64_t seq, int64_t tsNs,
                           std::vector<uint8_t>& out)
                  {
                    const std::string m = FixCodec::encode(scales, e, seq, "VENUE", "CLIENT",
                                                           FixSession::sendingTime(tsNs));
                    out.assign(m.begin(), m.end());
                    return !m.empty();
                  });
  gw->setRejectEncoder(
      [scales](const OutboundEvent& e, std::string_view text, uint64_t seq, int64_t tsNs,
               std::vector<uint8_t>& out)
      {
        const std::string m = FixCodec::encode(scales, e, seq, "VENUE", "CLIENT",
                                               FixSession::sendingTime(tsNs), false, {}, text);
        out.assign(m.begin(), m.end());
        return !m.empty();
      });
  gw->setFixSession(&host);
  gw->setCounters(&counters);
  gw->setRateLimit(SessionRateLimit::off());
  return gw;
}

// An engine with a ledger behind the FIX endpoint of kClient.
class FixVenue
{
 public:
  using Resting = std::vector<std::pair<int64_t, int64_t>>;  // price, leaves

  explicit FixVenue(const SymbolConfig& config)
      : scales_(tableOf({config})),
        registry_(DeliveryConfig{}, &counters_),
        host_(scales_),
        engine_(config, [this](const OutboundEvent& e)
                { route(e); }),
        gateway_(gatewayFor(kClient, scales_, registry_, host_, counters_))
  {
    engine_.setLedger(&ledger_);
    EXPECT_GT(gateway_->start(0, [this](const InboundCommand& c, const auto&, int64_t)
                              { submit(c); }),
              0);
  }
  ~FixVenue() { gateway_->stop(); }

  int port() const { return gateway_->port(); }

  void submit(const InboundCommand& cmd)
  {
    std::lock_guard<std::mutex> lk(m_);
    engine_.submit(cmd);
  }
  void route(const OutboundEvent& e) { registry_.route(e); }
  void deposit(uint64_t account, AssetId asset, int64_t raw)
  {
    std::lock_guard<std::mutex> lk(m_);
    ledger_.deposit(account, asset, raw);
  }

  // A report leaves before its command is through: these wait for the command.
  int64_t total(uint64_t account, AssetId asset)
  {
    std::lock_guard<std::mutex> lk(m_);
    return static_cast<int64_t>(ledger_.total(account, asset));
  }
  int64_t reserved(uint64_t account, AssetId asset)
  {
    std::lock_guard<std::mutex> lk(m_);
    return static_cast<int64_t>(ledger_.reserved(account, asset));
  }
  Resting resting(uint64_t account)
  {
    std::lock_guard<std::mutex> lk(m_);
    Resting all;
    for (const auto& o : engine_.snapshotAccount(account).openOrders)
    {
      all.emplace_back(o.price.raw(), o.leaves.raw());
    }
    std::sort(all.begin(), all.end());
    return all;
  }

 private:
  std::mutex m_;  // the engine has one caller at a time
  GatewayCounters counters_;
  SymbolScales scales_;
  SessionRegistry registry_;
  FixSessionHost host_;
  Ledger ledger_;
  MatchingEngine<MatchingBook> engine_;
  std::unique_ptr<TcpGateway> gateway_;
};

// The whole venue on the files of a directory. Started when it is made; stop()
// is a clean stop, and the next one on the same directory goes on from there.
class VenueOnFiles : private IEngineEventListener
{
 public:
  VenueOnFiles(const JournalDir& dir, const SymbolConfig& config)
      : scales_(tableOf({config})),
        registry_(DeliveryConfig{}, &counters_),
        host_(scales_),
        sidecar_(dir.base(), host_, registry_),
        shard_(std::make_unique<Shard>(config, dir.base(), MatchingBook{}, Journal::Sync::Off,
                                       dir.clock(), 0, keepEverything())),
        gateway_(gatewayFor(kClient, scales_, registry_, host_, counters_))
  {
    shard_->setOwnThreads(false);
    shard_->subscribeOutbound(this);
    sidecar_.follow(*shard_);
    shard_->start();
    EXPECT_GT(gateway_->start(0, [this](const InboundCommand& c, const auto&, int64_t)
                              { submit(c); }),
              0);
  }
  ~VenueOnFiles() override { gateway_->stop(); }

  int port() const { return gateway_->port(); }
  bool restored() const { return sidecar_.restored(); }

  void submit(const InboundCommand& cmd)
  {
    std::lock_guard<std::mutex> lk(m_);
    shard_->submit(cmd);
    shard_->flush();
  }
  void stop()
  {
    gateway_->stop();
    std::lock_guard<std::mutex> lk(m_);
    shard_->stop();
  }

 private:
  using Shard = SequencedShard<MatchingBook, 1u << 8, 1u << 8>;

  void onEngineEvent(const EngineEventMsg& e) override { registry_.route(e.event); }

  std::mutex m_;  // the shard is stepped by one thread at a time
  GatewayCounters counters_;
  SymbolScales scales_;
  SessionRegistry registry_;
  FixSessionHost host_;
  FixSessionSidecar sidecar_;
  std::unique_ptr<Shard> shard_;
  std::unique_ptr<TcpGateway> gateway_;
};

void logOn(Client& client, int port)
{
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  ASSERT_EQ(client.read().type(), "A");
}

struct QuoteEntry
{
  const char* bid;
  const char* offer;
  const char* bidSize;
  const char* offerSize;
};

void sendMassQuote(Client& client, uint64_t quoteId, const std::vector<QuoteEntry>& entries)
{
  std::string body;
  const auto add = [&](int tag, const std::string& value)
  { body += std::to_string(tag) + "=" + value + std::string(1, FixCodec::SOH); };
  add(35, "i");
  add(34, std::to_string(client.next++));
  add(49, "CLIENT");
  add(56, "VENUE");
  add(52, FixSession::sendingTime(wallClockNs()));
  add(1, std::to_string(kClient));
  add(117, std::to_string(quoteId));
  int entry = 0;
  for (const QuoteEntry& e : entries)
  {
    add(299, std::to_string(++entry));
    add(55, std::to_string(kSymbol));
    add(132, e.bid);
    add(133, e.offer);
    add(134, e.bidSize);
    add(135, e.offerSize);
  }
  EXPECT_TRUE(client.send(FixCodec::frame(body)));
}

TEST(InstrumentScaleWire, AThousandCoinsAtACentCostTenAndAreReportedAsAThousand)
{
  struct Scale
  {
    int64_t price;
    int64_t qty;
    int64_t cent;
    int64_t thousandCoins;
  };
  for (const Scale& s : {Scale{1'000'000, 10'000, 10'000, 10'000'000},
                         Scale{100'000'000, 10'000'000'000, 1'000'000, 10'000'000'000'000},
                         Scale{1'000'000'000'000, 1, 10'000'000'000, 1'000}})
  {
    SCOPED_TRACE("priceScale " + std::to_string(s.price) + ", qtyScale " + std::to_string(s.qty));
    FixVenue venue(instrument(kSymbol, s.price, s.qty));
    venue.deposit(kOpposite, kCoin, 50'000 * s.thousandCoins);
    venue.deposit(kClient, kMoney, 100'000'000'000'000);
    venue.submit(
        rawOrder(21, kSymbol, Side::SELL, s.cent, 30'000 * s.thousandCoins, kOpposite));
    Client client;
    ASSERT_NO_FATAL_FAILURE(logOn(client, venue.port()));

    client.order(11, Side::BUY, "0.01", "1000");

    EXPECT_EQ(figuresOf(client.read()), "150=F 39=2 32=1000 31=0.01 6=0.01 151=0 14=1000");
    EXPECT_EQ(venue.total(kClient, kMoney), 99'999'000'000'000);
    EXPECT_EQ(venue.total(kClient, kCoin), s.thousandCoins);
    EXPECT_EQ(venue.total(kOpposite, kMoney), 1'000'000'000);
    EXPECT_EQ(venue.total(kOpposite, kCoin), 49'999 * s.thousandCoins);
    EXPECT_EQ(venue.reserved(kOpposite, kCoin), 29'999 * s.thousandCoins);
  }
}

TEST(InstrumentScaleWire, AnAmendSetsThePriceAndTheQuantityItNames)
{
  FixVenue venue(coinInstrument());
  venue.deposit(kClient, kMoney, 10'000'000'000);
  Client client;
  ASSERT_NO_FATAL_FAILURE(logOn(client, venue.port()));

  client.order(11, Side::BUY, "0.01", "1000");
  EXPECT_EQ(figuresOf(client.read()), "150=0 39=0 44=0.01 151=1000 14=0");
  EXPECT_EQ(venue.resting(kClient), (FixVenue::Resting{{10'000, 10'000'000}}));
  EXPECT_EQ(venue.reserved(kClient, kMoney), 1'000'000'000);

  client.replace(11, Side::BUY, "0.02", "700");
  EXPECT_EQ(figuresOf(client.read()), "150=5 39=5 44=0.02 151=700 14=0");
  EXPECT_EQ(venue.resting(kClient), (FixVenue::Resting{{20'000, 7'000'000}}));
  EXPECT_EQ(venue.reserved(kClient, kMoney), 1'400'000'000);
}

TEST(InstrumentScaleWire, AMassQuoteRestsReservesAndTradesWhatItNames)
{
  FixVenue venue(coinInstrument());
  venue.deposit(kClient, kMoney, 10'000'000'000);
  venue.deposit(kClient, kCoin, 10'000'000);
  venue.deposit(kOpposite, kCoin, 2'500'000);
  Client client;
  ASSERT_NO_FATAL_FAILURE(logOn(client, venue.port()));

  sendMassQuote(client, 77, {{"0.01", "0.02", "1000", "700"}, {"0.009", "0.03", "500", "40"}});

  EXPECT_EQ(fieldsOf(client.read(), {35, 117, 55, 297, 58}), "35=AI 117=77 55=1 297=0");
  std::vector<std::string> legs;
  for (const FixMessage& m : client.read(4))
  {
    legs.push_back(fieldsOf(m, {150, 54, 44, 151}));
  }
  std::sort(legs.begin(), legs.end());
  EXPECT_EQ(legs, (std::vector<std::string>{
                      "150=0 54=1 44=0.009 151=500", "150=0 54=1 44=0.01 151=1000",
                      "150=0 54=2 44=0.02 151=700", "150=0 54=2 44=0.03 151=40"}));
  EXPECT_EQ(venue.resting(kClient), (FixVenue::Resting{{9'000, 5'000'000},
                                                       {10'000, 10'000'000},
                                                       {20'000, 7'000'000},
                                                       {30'000, 400'000}}));
  // 0.01 x 1000 + 0.009 x 500, and 700 + 40 coins.
  EXPECT_EQ(venue.reserved(kClient, kMoney), 1'450'000'000);
  EXPECT_EQ(venue.reserved(kClient, kCoin), 7'400'000);

  venue.submit(rawOrder(21, kSymbol, Side::SELL, 10'000, 2'500'000, kOpposite));
  EXPECT_EQ(figuresOf(client.read()), "150=F 39=1 32=250 31=0.01 6=0.01 151=750 14=250");
  EXPECT_EQ(venue.total(kOpposite, kMoney), 250'000'000);
}

TEST(InstrumentScaleWire, AMassQuoteWithDigitsTheInstrumentCannotCarryIsRefusedByField)
{
  FixVenue venue(coinInstrument());
  venue.deposit(kClient, kMoney, 10'000'000'000);
  venue.deposit(kClient, kCoin, 10'000'000);
  Client client;
  ASSERT_NO_FATAL_FAILURE(logOn(client, venue.port()));

  const std::vector<std::pair<std::string, QuoteEntry>> refused = {
      {"BidPx", {"0.0100001", "0.02", "10", "10"}},
      {"OfferPx", {"0.01", "0.0200001", "10", "10"}},
      {"BidSize", {"0.01", "0.02", "10.00001", "10"}},
      {"OfferSize", {"0.01", "0.02", "10", "10.00001"}},
  };
  uint64_t quoteId = 77;
  for (const auto& [field, entry] : refused)
  {
    SCOPED_TRACE(field);
    sendMassQuote(client, quoteId, {entry});
    const FixMessage answer = client.read();
    EXPECT_EQ(fieldsOf(answer, {35, 117, 297}), "35=AI 117=" + std::to_string(quoteId) + " 297=5");
    EXPECT_NE(answer[58].find(field), std::string::npos) << answer[58];
    ++quoteId;
  }
  EXPECT_EQ(client.readAll().size(), 1u) << "a refused quote was reported as an order";
  EXPECT_EQ(venue.resting(kClient), FixVenue::Resting{});
}

TEST(InstrumentScaleWire, AReportSentAgainSaysWhatItSaidTheFirstTime)
{
  FixVenue venue(coinInstrument());
  venue.deposit(kClient, kMoney, 10'000'000'000);
  venue.deposit(kOpposite, kCoin, 3'000'000);
  Client client;
  ASSERT_NO_FATAL_FAILURE(logOn(client, venue.port()));

  std::vector<FixMessage> first;
  client.order(11, Side::BUY, "0.01", "1000");
  first.push_back(client.read());
  venue.submit(rawOrder(21, kSymbol, Side::SELL, 10'000, 3'000'000, kOpposite));
  first.push_back(client.read());
  client.replace(11, Side::BUY, "0.02", "600");
  first.push_back(client.read());
  client.cancel(11, Side::BUY);
  first.push_back(client.read());
  // The engine rejects an order before anything of it is filled. A reject that
  // has a number to carry can only be made here.
  OrderRejected rejected;
  rejected.id = 12;
  rejected.symbol = kSymbol;
  rejected.reason = RejectReason::PositionLimitExceeded;
  rejected.account = kClient;
  rejected.cumQty = Quantity::fromRaw(30'000);
  venue.route(OutboundEvent{rejected});
  first.push_back(client.read());

  const std::vector<std::string> expected = {
      "150=0 39=0 44=0.01 151=1000 14=0",
      "150=F 39=1 32=300 31=0.01 6=0.01 151=700 14=300",
      "150=5 39=5 44=0.02 151=300 14=300",
      "150=4 39=4 151=300 14=300",
      "150=8 39=8 151=0 14=3",
  };
  client.resendRequest(first.front().seq(), first.back().seq());
  const std::vector<FixMessage> again = client.read(expected.size());
  ASSERT_EQ(again.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i)
  {
    SCOPED_TRACE(expected[i]);
    EXPECT_EQ(figuresOf(first[i]), expected[i]);
    EXPECT_FALSE(first[i].possDup());
    EXPECT_EQ(figuresOf(again[i]), expected[i]);
    EXPECT_TRUE(again[i].possDup());
    EXPECT_EQ(again[i].seq(), first[i].seq());
  }
}

TEST(InstrumentScaleWire, AfterACleanRestartTheRestOfAnOrderIsReportedInTheSameDecimals)
{
  const JournalDir dir("instrument_scale_restart");
  uint64_t next = 0;
  uint64_t seen = 0;
  {
    VenueOnFiles venue(dir, coinInstrument());
    Client client;
    ASSERT_NO_FATAL_FAILURE(logOn(client, venue.port()));
    client.order(11, Side::BUY, "0.01", "1000");
    EXPECT_EQ(figuresOf(client.read()), "150=0 39=0 44=0.01 151=1000 14=0");
    venue.submit(rawOrder(21, kSymbol, Side::SELL, 10'000, 3'000'000, kOpposite));
    EXPECT_EQ(figuresOf(client.read()), "150=F 39=1 32=300 31=0.01 6=0.01 151=700 14=300");
    seen = client.readAll().back().seq();
    next = client.next;
    venue.stop();
  }

  VenueOnFiles venue(dir, coinInstrument());
  EXPECT_TRUE(venue.restored());
  Client client;
  client.next = next;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  EXPECT_EQ(fieldsOf(client.read(), {35, 34}), "35=A 34=" + std::to_string(seen + 1));

  const std::string filled = "150=F 39=2 32=700 31=0.01 6=0.01 151=0 14=1000";
  venue.submit(rawOrder(22, kSymbol, Side::SELL, 10'000, 7'000'000, kOpposite));
  const FixMessage report = client.read();
  EXPECT_EQ(report.seq(), seen + 2);
  EXPECT_EQ(figuresOf(report), filled);
  EXPECT_FALSE(report.possDup());

  client.resendRequest(report.seq(), report.seq());
  const FixMessage again = client.read();
  EXPECT_EQ(again.seq(), seen + 2);
  EXPECT_EQ(figuresOf(again), filled);
  EXPECT_TRUE(again.possDup());
}

// ---- market data ----

// The feed port carries FIX messages one after another, without the length in
// front that the order entry port has.
class FixStream : public Connection
{
 public:
  bool send(const uint8_t* p, size_t n) override { return sendAll(p, n); }

 protected:
  bool take(std::vector<uint8_t>& message) override
  {
    const uint8_t* p = in_.data() + used_;
    const size_t left = in_.size() - used_;
    size_t length = 0;
    if (left == 0 || FixMdCodec::messageLength(p, left, length) != 1)
    {
      return false;
    }
    message.assign(p, p + length);
    used_ += length;
    return true;
  }
};

// Instruments whose feeds one distribution server carries.
class FeedVenue
{
 public:
  explicit FeedVenue(const std::vector<SymbolConfig>& instruments)
      : dist_(tableOf(instruments), nullptr, quickToStop())
  {
    for (const SymbolConfig& c : instruments)
    {
      markets_.push_back(std::make_unique<Market>(c, dist_));
      dist_.addPublisher(*markets_.back()->feed);
    }
    EXPECT_GT(dist_.start(0), 0);
  }

  int port() const { return dist_.port(); }

  void submit(size_t market, const InboundCommand& cmd) { markets_[market]->engine.submit(cmd); }

 private:
  struct Market
  {
    Market(const SymbolConfig& c, MdDistributionServer& dist)
        : feed(std::make_unique<MarketDataPublisher<>>([&dist](const MdMessage& m)
                                                       { dist.publish(m); },
                                                       Price::fromRaw(c.priceScale / 4), c.id)),
          engine(c, [this](const OutboundEvent& e)
                 { feed->onEvent(e, engine.engineTimeNs()); })
    {
    }

    std::unique_ptr<MarketDataPublisher<>> feed;
    MatchingEngine<MatchingBook> engine;
  };

  static MdDistributionConfig quickToStop()
  {
    MdDistributionConfig c;
    c.readTimeoutMs = 40;
    return c;
  }

  std::vector<std::unique_ptr<Market>> markets_;
  MdDistributionServer dist_;  // after the publishers, which have to outlive it
};

// The next n messages of this type, each with one entry, in the order of their
// text: two feeds owe each other no order.
std::vector<std::string> entriesOf(FixPeer<FixStream>& client, const std::string& type, size_t n)
{
  std::vector<std::string> all;
  while (all.size() < n)
  {
    const FixMessage m = client.read();
    if (m.fields.empty())
    {
      break;
    }
    if (m.type() == type)
    {
      all.push_back(fieldsOf(m, {55, 268, 279, 269, 270, 271}));
    }
  }
  std::sort(all.begin(), all.end());
  return all;
}

TEST(InstrumentScaleWire, OneMarketDataConnectionCarriesEachInstrumentInItsOwnDecimals)
{
  FeedVenue venue({instrument(1, 1'000'000, 10'000), instrument(2, 1'000'000'000'000, 1)});
  venue.submit(0, rawOrder(11, 1, Side::BUY, 12'250'000, 10'000'000, kClient));
  venue.submit(1, rawOrder(12, 2, Side::SELL, 750'000'000'000, 3, kClient));

  FixPeer<FixStream> client;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  ASSERT_EQ(client.read().type(), "A");
  client.admin("V", {{262, "r1"},
                     {263, "1"},
                     {264, "0"},
                     {267, "3"},
                     {269, "0"},
                     {269, "1"},
                     {269, "2"},
                     {146, "2"},
                     {55, "1"},
                     {55, "2"}});
  EXPECT_EQ(entriesOf(client, "W", 2),
            (std::vector<std::string>{"55=1 268=1 269=0 270=12.25 271=1000",
                                      "55=2 268=1 269=1 270=0.75 271=3"}));

  // 700 of the thousand are sold, and a bid comes to the other instrument.
  venue.submit(0, rawOrder(21, 1, Side::SELL, 12'250'000, 7'000'000, kOpposite));
  venue.submit(1, rawOrder(22, 2, Side::BUY, 500'000'000'000, 40, kOpposite));
  EXPECT_EQ(entriesOf(client, "X", 3),
            (std::vector<std::string>{"55=1 268=1 279=0 269=2 270=12.25 271=700",
                                      "55=1 268=1 279=1 269=0 270=12.25 271=300",
                                      "55=2 268=1 279=0 269=0 270=0.5 271=40"}));
}

}  // namespace

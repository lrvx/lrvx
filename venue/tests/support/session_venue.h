/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The venue's end of a session, in two sizes. `Perimeter` is an engine behind
 * the delivery perimeter, without files: each one is a venue that has just
 * started and remembers nothing. `ShardVenue` is a whole one on the files of a
 * JournalDir, with the FIX numbers file next to its journal: stop() it and
 * start another on the same directory for a restart, or destroy it without
 * stop() for a crash.
 */
#pragma once

#include "journal_files.h"
#include "session_peers.h"

#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/metrics.h"
#include "lrvx-venue/sbe_order_entry_codec.h"
#include "lrvx-venue/sequenced_shard.h"
#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/session_verbs.h"
#include "lrvx-venue/tcp_gateway.h"
#include "lrvx-venue/ws_gateway.h"
#if defined(LRVX_VENUE_TLS)
#include "lrvx-venue/tls_gateway.h"
#endif

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace lrvx::venue::test
{

struct OverTcp
{
  using Gateway = TcpGateway;
  using Connection = TcpConnection;
  static constexpr bool kReadsWhileItWrites = true;
};
struct OverWebSocket
{
  using Gateway = WsGateway;
  using Connection = WsConnection;
  static constexpr bool kReadsWhileItWrites = true;
};
#if defined(LRVX_VENUE_TLS)
struct OverTls
{
  using Gateway = TlsGateway;
  using Connection = TlsConnection;
  // One lock for both directions: a write nobody reads holds up the reader.
  static constexpr bool kReadsWhileItWrites = false;
};
using EveryTransport = ::testing::Types<OverTcp, OverWebSocket, OverTls>;
#else
using EveryTransport = ::testing::Types<OverTcp, OverWebSocket>;
#endif

struct TransportName
{
  template <class T>
  static std::string GetName(int)
  {
    if constexpr (std::is_same_v<typename T::Connection, TcpConnection>)
    {
      return "Tcp";
    }
    else if constexpr (std::is_same_v<typename T::Connection, WsConnection>)
    {
      return "WebSocket";
    }
    else
    {
      return "Tls";
    }
  }
};

inline SessionRegistry::Encoder fixEncoder()
{
  return [](const OutboundEvent& e, uint64_t seq, int64_t tsNs, std::vector<uint8_t>& out)
  {
    const std::string m =
        FixCodec::encode(e, seq, "VENUE", "CLIENT", FixSession::sendingTime(tsNs));
    out.assign(m.begin(), m.end());
    return !m.empty();
  };
}

inline SessionRegistry::RejectEncoder fixRejectEncoder()
{
  return [](const OutboundEvent& e, std::string_view text, uint64_t seq, int64_t tsNs,
            std::vector<uint8_t>& out)
  {
    const std::string m = FixCodec::encode(e, seq, "VENUE", "CLIENT",
                                           FixSession::sendingTime(tsNs), false, {}, text);
    out.assign(m.begin(), m.end());
    return !m.empty();
  };
}

inline SessionRegistry::Encoder sbeEncoder()
{
  return [](const OutboundEvent& e, uint64_t seq, int64_t, std::vector<uint8_t>& out)
  {
    SbeOrderEntryCodec::encode(e, out, seq);
    return !out.empty();
  };
}

inline GatewaySession::Decoder fixDecoder()
{
  return [](const uint8_t* p, size_t n)
  { return FixCodec::decode(std::string(reinterpret_cast<const char*>(p), n)); };
}

inline GatewaySession::Decoder sbeDecoder()
{
  return [](const uint8_t* p, size_t n)
  { return SbeOrderEntryCodec::decode(p, n); };
}

// A report about one order of one account, the smallest event with a message
// of its own in every protocol.
inline OutboundEvent fillOf(uint64_t account, OrderId id)
{
  OrderExecuted x;
  x.id = id;
  x.symbol = kJournalSymbol;
  x.lastQty = Quantity::fromDouble(1.0);
  x.lastPx = Price::fromDouble(100.0);
  x.complete = true;
  x.account = account;
  x.cumQty = x.lastQty;
  return OutboundEvent{x};
}

inline InboundCommand limit(OrderId id, Side side, double price, double quantity, uint64_t account)
{
  NewOrder o;
  o.id = id;
  o.symbol = kJournalSymbol;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(quantity);
  o.accountId = account;
  return InboundCommand{o};
}

// Whether a connection is bound to the account's stream: asks for a resend from
// a number no stream reaches, which sends nothing.
inline bool isConnected(SessionRegistry& registry, uint64_t account)
{
  return registry.resendFrom(account, uint64_t{1} << 62) !=
         SessionRegistry::ResendResult::NoSession;
}

class Perimeter
{
 public:
  explicit Perimeter(DeliveryConfig delivery = {}, const SymbolConfig& config = journalConfig())
      : registry(delivery, &counters),
        engine(config, [this](const OutboundEvent& e)
               { registry.route(e); })
  {
  }
  ~Perimeter() { stop(); }

  // Opens an endpoint for a session that speaks for these accounts and returns
  // its port.
  template <class Transport = OverTcp>
  int openFix(std::vector<uint64_t> accounts)
  {
    auto gw = std::make_shared<typename Transport::Gateway>(fixDecoder(), accounts.front());
    gw->setAccounts(std::move(accounts));
    gw->setDelivery(&registry, fixEncoder());
    gw->setRejectEncoder(fixRejectEncoder());
    gw->setFixSession(&host);
    return open(gw);
  }

  int openSbe(std::vector<uint64_t> accounts)
  {
    auto gw = std::make_shared<TcpGateway>(sbeDecoder(), accounts.front());
    gw->setAccounts(std::move(accounts));
    gw->setDelivery(&registry, sbeEncoder());
    gw->setSessionVerbs(makeSbeSessionVerbs(engine));
    return open(gw);
  }

  void submit(const InboundCommand& cmd)
  {
    std::lock_guard<std::mutex> lk(m_);
    engine.submit(cmd);
  }

  void fill(uint64_t account, OrderId id) { registry.route(fillOf(account, id)); }
  void fill(uint64_t account, OrderId first, OrderId last)
  {
    for (OrderId id = first; id <= last; ++id)
    {
      fill(account, id);
    }
  }

  void stop()
  {
    for (const auto& close : closers_)
    {
      close();
    }
    closers_.clear();
  }

  GatewayCounters counters;
  SessionRegistry registry;
  FixSessionHost host;
  MatchingEngine<MatchingBook> engine;

 private:
  template <class Gateway>
  int open(const std::shared_ptr<Gateway>& gw)
  {
    gw->setCounters(&counters);
    gw->setRateLimit(SessionRateLimit::off());
    const int port = gw->start(0, [this](const InboundCommand& c, const auto&, int64_t)
                               { submit(c); });
    EXPECT_GT(port, 0);
    closers_.push_back([gw]
                       { gw->stop(); });
    return port;
  }

  std::mutex m_;  // the engine has one caller at a time
  std::vector<std::function<void()>> closers_;
};

struct VenueSetup
{
  DeliveryConfig delivery{};
  std::vector<std::vector<uint64_t>> sessions{{1}};  // the accounts of each endpoint
  bool sidecar{true};
  bool ownThreads{false};
  Journal::Sync sync{Journal::Sync::Off};
};

template <class Transport = OverTcp, class Book = MatchingBook>
class ShardVenue : private IEngineEventListener
{
 public:
  using Gateway = typename Transport::Gateway;
  using Peer = FixPeer<typename Transport::Connection>;
  using Shard = SequencedShard<Book, 1u << 8, 1u << 8>;

  explicit ShardVenue(const JournalDir& dir, VenueSetup setup = {}, Book book = Book{})
      : registry(setup.delivery, &counters)
  {
    if (setup.sidecar)
    {
      sidecar = std::make_unique<FixSessionSidecar>(dir.base(), host, registry);
    }
    shard_ = std::make_unique<Shard>(journalConfig(), dir.base(), std::move(book), setup.sync,
                                     dir.clock(), 0, keepEverything());
    shard_->setOwnThreads(setup.ownThreads);
    shard_->subscribeOutbound(this);
    if (sidecar)
    {
      sidecar->follow(*shard_);
    }
    for (std::vector<uint64_t>& accounts : setup.sessions)
    {
      auto gw = std::make_unique<Gateway>(fixDecoder(), accounts.front());
      gw->setAccounts(std::move(accounts));
      gw->setDelivery(&registry, fixEncoder());
      gw->setRejectEncoder(fixRejectEncoder());
      gw->setFixSession(&host);
      gw->setCounters(&counters);
      gw->setRateLimit(SessionRateLimit::off());
      gateways_.push_back(std::move(gw));
    }
  }
  ~ShardVenue() override { stopGateways(); }

  void start()
  {
    shard_->start();
    openGateways();
  }
  void openGateways()
  {
    for (auto& gw : gateways_)
    {
      EXPECT_GT(gw->start(0, [this](const InboundCommand& c, const auto&, int64_t)
                          { submit(c); }),
                0);
    }
  }
  void stopGateways()
  {
    for (auto& gw : gateways_)
    {
      gw->stop();
    }
  }
  void stopShard()
  {
    std::lock_guard<std::mutex> lk(m_);
    shard_->stop();
  }
  void stop()
  {
    stopGateways();
    stopShard();
  }

  // Through the shard and out of it before this returns.
  void submit(const InboundCommand& cmd)
  {
    std::lock_guard<std::mutex> lk(m_);
    shard_->submit(cmd);
    shard_->flush();
  }
  bool checkpoint()
  {
    std::lock_guard<std::mutex> lk(m_);
    return shard_->checkpointNow();
  }

  int port(size_t session = 0) const { return gateways_[session]->port(); }
  Shard& shard() { return *shard_; }
  uint64_t state()
  {
    std::lock_guard<std::mutex> lk(m_);
    return shard_->engine().stateHash();
  }

  GatewayCounters counters;
  SessionRegistry registry;
  FixSessionHost host;
  std::unique_ptr<FixSessionSidecar> sidecar;
  // Runs before a report leaves for its account: its command is in the journal
  // by then and nobody has been told.
  std::function<void()> beforeReport;

 private:
  void onEngineEvent(const EngineEventMsg& e) override
  {
    if (beforeReport)
    {
      beforeReport();
    }
    registry.route(e.event);
  }

  std::mutex m_;  // the shard is stepped by one thread at a time
  std::unique_ptr<Shard> shard_;
  std::vector<std::unique_ptr<Gateway>> gateways_;
};

// Fills that are sent for the first time: numbers from `first` on, the orders
// in this sequence.
inline void expectNewFills(const std::vector<FixMessage>& all, uint64_t first,
                           const std::vector<uint64_t>& orders)
{
  EXPECT_EQ(ordersOf(all), orders);
  EXPECT_EQ(numbersOf(all), range(first, first + orders.size() - 1));
  for (const FixMessage& m : all)
  {
    EXPECT_EQ(m.type(), "8");
    EXPECT_FALSE(m.has(43)) << "a report nobody has seen is marked as a repetition";
    EXPECT_FALSE(m.has(122));
  }
}

// The same fills again: their numbers and 43=Y.
inline void expectRepeatedFills(const std::vector<FixMessage>& all, uint64_t first,
                                const std::vector<uint64_t>& orders)
{
  EXPECT_EQ(ordersOf(all), orders);
  EXPECT_EQ(numbersOf(all), range(first, first + orders.size() - 1));
  for (const FixMessage& m : all)
  {
    EXPECT_EQ(m.type(), "8");
    EXPECT_TRUE(m.possDup());
  }
}

inline void expectGapFill(const FixMessage& m, uint64_t from, uint64_t to)
{
  EXPECT_EQ(m.type(), "4");
  EXPECT_EQ(m[123], "Y");
  EXPECT_TRUE(m.possDup());
  EXPECT_EQ(m.seq(), from);
  EXPECT_EQ(m.number(36), to);
}

inline void expectReply(const FixMessage& m, uint64_t number)
{
  EXPECT_EQ(m.type(), "A") << m[58];
  EXPECT_EQ(m.seq(), number);
}

// Nothing more has come: the next message is the answer to a TestRequest.
template <class Peer>
void expectNothingMore(Peer& client, uint64_t number)
{
  const std::vector<FixMessage> rest = client.readAll();
  EXPECT_EQ(rest.size(), 1u) << ::testing::PrintToString(rest);
  EXPECT_EQ(rest.back().seq(), number);
}

// Returns once the venue has given the connection up.
template <class Peer>
void disconnect(Perimeter& venue, Peer& client, uint64_t account)
{
  client.close();
  ASSERT_TRUE(waitFor([&]
                      { return !isConnected(venue.registry, account); }));
}

// Gives the venue time to see a connection that has not said anything yet. It
// need not show, so this only waits a little.
inline void letItConnect(Perimeter& venue, uint64_t account)
{
  waitFor([&]
          { return isConnected(venue.registry, account); }, Millis(100));
}

}  // namespace lrvx::venue::test

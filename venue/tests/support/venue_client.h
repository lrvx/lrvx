/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * One client for every way into the venue: FIX and SBE, each over TCP,
 * WebSocket and TLS, with the same few requests, so that a test can be written
 * once and run over all six. And the ways its connection can come to an end.
 */
#pragma once

#include "session_peers.h"
#include "session_venue.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace lrvx::venue::test
{

constexpr int kSmallReceiveBuffer = 4096;

template <class T>
class FixOver
{
 public:
  using Transport = T;
  static constexpr bool kIsFix = true;

  FixPeer<typename T::Connection> peer;

  static int open(Perimeter& venue, const std::vector<uint64_t>& accounts, const Endpoint& how)
  {
    return venue.openFix<T>(accounts, how);
  }

  // Connects and logs on, asking for cancel-on-disconnect or for none if told.
  [[nodiscard]] bool enter(int port, int receiveBuffer = 0, std::optional<bool> cancel = {})
  {
    peer.next = 1;
    FixFields fields{{141, "Y"}};
    if (cancel)
    {
      fields.emplace_back(20003, *cancel ? "Y" : "N");
    }
    return peer.connectTo(port, receiveBuffer) && peer.logon(fields) && peer.read().type() == "A";
  }

  // A lot of 1 bid at 90, under every quote.
  bool order(OrderId id, SymbolId symbol = kJournalSymbol, uint64_t account = 0)
  {
    FixFields fields{{11, std::to_string(id)}, {55, std::to_string(symbol)}, {54, "1"}, {38, "1"}, {44, "90"}, {40, "2"}};
    return peer.admin("D", named(fields, account));
  }
  // One level a side, 99 to 101.
  bool quotes(uint64_t account, SymbolId symbol = kJournalSymbol)
  {
    return peer.admin("i", {{1, std::to_string(account)}, {117, std::to_string(++quoteId_)}, {299, "1"}, {55, std::to_string(symbol)}, {132, "99"}, {133, "101"}, {134, "1"}, {135, "1"}});
  }
  bool cancel(OrderId id, SymbolId symbol = kJournalSymbol, uint64_t account = 0)
  {
    return peer.admin("F", named({{11, std::to_string(id + 500)}, {41, std::to_string(id)}, {55, std::to_string(symbol)}, {54, "1"}}, account));
  }
  // Two lots at 91 in the place of the order, under the name id + 700.
  bool replace(OrderId id, SymbolId symbol = kJournalSymbol, uint64_t account = 0)
  {
    return peer.admin("G", named({{11, std::to_string(id + 700)}, {41, std::to_string(id)}, {55, std::to_string(symbol)}, {54, "1"}, {38, "2"}, {44, "91"}, {40, "2"}}, account));
  }

  // A message the venue does not answer.
  bool keepAlive() { return peer.admin("0"); }

  void close() { peer.close(); }
  typename T::Connection& connection() { return peer.connection(); }

 private:
  static FixFields named(FixFields fields, uint64_t account)
  {
    if (account != 0)
    {
      fields.emplace_back(1, std::to_string(account));
    }
    return fields;
  }

  uint64_t quoteId_{9000};
};

template <class T>
class SbeOver
{
 public:
  using Transport = T;
  static constexpr bool kIsFix = false;

  SbePeerOver<typename T::Connection> peer;

  static int open(Perimeter& venue, const std::vector<uint64_t>& accounts, const Endpoint& how)
  {
    return venue.openSbe<T>(accounts, how);
  }

  [[nodiscard]] bool enter(int port, int receiveBuffer = 0, std::optional<bool> cancel = {})
  {
    return peer.connectTo(port, receiveBuffer) && (!cancel || peer.cancelOnDisconnect(*cancel));
  }

  bool order(OrderId id, SymbolId symbol = kJournalSymbol, uint64_t account = 0)
  {
    NewOrder o = std::get<NewOrder>(limit(id, Side::BUY, 90, 1, account));
    o.symbol = symbol;
    return peer.send(InboundCommand{o});
  }
  bool quotes(uint64_t account, SymbolId symbol = kJournalSymbol)
  {
    QuoteLadder l;
    l.accountId = account;
    l.symbol = symbol;
    l.levels = 1;
    l.bidIdBase = 1000 * account;
    l.askIdBase = 1000 * account + kQuoteLadderLevels;
    l.level[0].bidPrice = Price::fromDouble(99);
    l.level[0].bidQty = Quantity::fromDouble(1);
    l.level[0].askPrice = Price::fromDouble(101);
    l.level[0].askQty = Quantity::fromDouble(1);
    return peer.send(InboundCommand{l});
  }
  bool cancel(OrderId id, SymbolId symbol = kJournalSymbol, uint64_t account = 0)
  {
    return peer.send(InboundCommand{CancelOrder{id, symbol, {}, account}});
  }
  bool replace(OrderId id, SymbolId symbol = kJournalSymbol, uint64_t account = 0)
  {
    ModifyOrder m;
    m.id = id;
    m.symbol = symbol;
    m.newPrice = Price::fromDouble(91);
    m.newQty = Quantity::fromDouble(2);
    m.accountId = account;
    return peer.send(InboundCommand{m});
  }

  bool keepAlive() { return peer.cancelOnDisconnect(true); }

  void close() { peer.close(); }
  typename T::Connection& connection() { return peer.connection(); }
};

#if defined(LRVX_VENUE_TLS)
using EveryClient = ::testing::Types<FixOver<OverTcp>, FixOver<OverWebSocket>, FixOver<OverTls>,
                                     SbeOver<OverTcp>, SbeOver<OverWebSocket>, SbeOver<OverTls>>;
#else
using EveryClient = ::testing::Types<FixOver<OverTcp>, FixOver<OverWebSocket>, SbeOver<OverTcp>,
                                     SbeOver<OverWebSocket>>;
#endif

struct ClientName
{
  template <class C>
  static std::string GetName(int n)
  {
    return (C::kIsFix ? "Fix" : "Sbe") + TransportName::GetName<typename C::Transport>(n);
  }
};

template <class Body, class... Clients>
void inParallel(const Body& body, ::testing::Types<Clients...>)
{
  std::vector<std::thread> all;
  (all.emplace_back([&body]
                    {
                      SCOPED_TRACE(ClientName::GetName<Clients>(0));
                      body.template operator()<Clients>(); }),
   ...);
  for (std::thread& t : all)
  {
    t.join();
  }
}

// Runs `body.template operator()<Client>()` for all of them at once, for tests
// that spend their time waiting.
template <class Body>
void withEveryClient(const Body& body)
{
  inParallel(body, EveryClient{});
}

// Stops the venue, which must not wait for these clients. If it does, they are
// closed, which lets it go.
template <class... Clients>
void expectStopsSoon(Perimeter& venue, Clients&... clients)
{
  std::future<void> stopped = std::async(std::launch::async, [&venue]
                                         { venue.stop(); });
  EXPECT_EQ(stopped.wait_for(std::chrono::seconds(3)), std::future_status::ready)
      << "the venue waits for a client";
  (clients.close(), ...);
  stopped.get();
}

constexpr uint64_t kClientAccount = 7;

inline bool heard(Perimeter& venue, size_t commands, Millis limit = kPatience)
{
  return waitFor([&]
                 { return venue.tape.size() >= commands; }, limit);
}

// Two orders on instruments 3 and 1, and then more reports than the client's
// sockets take.
template <class Client>
bool placeAndStopReading(Perimeter& venue, int port, Client& client)
{
  const bool placed = client.enter(port, kSmallReceiveBuffer) && client.order(1, 3) &&
                      client.order(2, 1) && heard(venue, 2);
  venue.flood(kClientAccount);
  return placed;
}

template <class Client>
struct Ending
{
  std::string how;
  Endpoint endpoint;
  // `other` is a client that has not connected yet. It must outlive the check:
  // the connection it takes over has to be ended by the venue.
  std::function<void(Perimeter&, int port, Client& client, Client& other)> end;
  // How long after end() the venue can first know.
  Millis takes{0};
};

// Every way a connection ends, but for the slow one: a FIX client that has
// fallen silent.
template <class Client>
std::vector<Ending<Client>> endings()
{
  const Endpoint cancels{.cancelOnDisconnect = true};
  std::vector<Ending<Client>> all{
      {"the client closes the connection", cancels,
       [](Perimeter&, int, Client& client, Client&)
       { client.close(); }},
      {"the client says it will send nothing more", cancels,
       [](Perimeter&, int, Client& client, Client&)
       { EXPECT_TRUE(client.connection().endSending()); }},
      {"the connection is reset", cancels,
       [](Perimeter&, int, Client& client, Client&)
       { client.connection().reset(); }},
      {"the client breaks the transport's rules", cancels,
       [](Perimeter&, int, Client& client, Client&)
       { EXPECT_TRUE(client.connection().sendGarbage()); }},
      {"the client is too slow for its reports", cancels,
       [](Perimeter& venue, int, Client&, Client&)
       {
         for (int i = 0; i < 100 && venue.counters.slowConsumerDisconnects.load() == 0; ++i)
         {
           venue.flood(kClientAccount);
         }
         EXPECT_EQ(venue.counters.slowConsumerDisconnects.load(), 1u);
       }},
      {"the account connects again", cancels,
       [](Perimeter&, int port, Client&, Client& other)
       { EXPECT_TRUE(other.enter(port)); }},
      {"the gateway is stopped", cancels,
       [](Perimeter& venue, int, Client&, Client&)
       { venue.stop(); }},
  };
  if constexpr (Client::kIsFix)
  {
    all.push_back({"the client logs out", cancels, [](Perimeter&, int, Client& client, Client&)
                   { EXPECT_TRUE(client.peer.admin("5")); }});
    all.push_back({"the client repeats a number", cancels,
                   [](Perimeter&, int, Client& client, Client&)
                   {
                     client.peer.next = 1;
                     EXPECT_TRUE(client.peer.admin("0"));
                   }});
  }
  else
  {
    all.push_back({"the client is silent for too long",
                   {.cancelOnDisconnect = true, .idleTimeout = Millis(400)},
                   [](Perimeter&, int, Client&, Client&) {},
                   Millis(400)});
  }
  return all;
}

}  // namespace lrvx::venue::test

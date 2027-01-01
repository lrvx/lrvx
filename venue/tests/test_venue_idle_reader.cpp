/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * When the venue gives up a client that is still connected: one that has taken
 * nothing for the idle timeout, whatever it sends, and a FIX client that has
 * fallen silent, whether it reads or not.
 */
#include "lrvx-venue/session_registry.h"
#include "support/command_tape.h"
#include "support/session_peers.h"
#include "support/session_venue.h"
#include "support/venue_client.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

using Clock = CommandTape::Clock;

constexpr uint64_t ACCOUNT = kClientAccount;
constexpr Millis AT_ONCE{2000};
constexpr Millis IDLE{300};
constexpr Millis LONGER_IDLE{700};
const Endpoint CANCELS{.cancelOnDisconnect = true};

// Every client of these says something every few milliseconds.

TEST(VenueIdleReader, AClientThatOnlySendsIsDisconnected)
{
  withEveryClient([]<class Client>()
                  {
    Perimeter venue;
    const int port = Client::open(venue, {ACCOUNT}, {.cancelOnDisconnect = true, .idleTimeout = IDLE});
    Client client;
    ASSERT_TRUE(placeAndStopReading(venue, port, client));
    const auto from = Clock::now();
    EXPECT_TRUE(waitFor([&]
                        {
                          client.keepAlive();
                          std::this_thread::sleep_for(Millis(5));
                          return venue.tape.size() >= 4; },
                        IDLE + AT_ONCE));
    EXPECT_GE(Clock::now() - from, IDLE - Millis(100)) << "it had the whole timeout to read";
    EXPECT_EQ(venue.counters.slowConsumerDisconnects.load(), 1u);
    EXPECT_EQ(venue.counters.idleDisconnects.load(), 0u) << "it was never silent";
    EXPECT_TRUE(venue.tape.has("end of A on 1"));
    EXPECT_TRUE(venue.tape.has("end of A on 3")); });
}

TEST(VenueIdleReader, WithoutAnIdleTimeoutItIsNot)
{
  withEveryClient([]<class Client>()
                  {
    Perimeter venue;
    const int port = Client::open(venue, {ACCOUNT}, {.cancelOnDisconnect = true, .idleTimeout = Millis(0)});
    Client client;
    ASSERT_TRUE(placeAndStopReading(venue, port, client));
    EXPECT_FALSE(waitFor([&]
                         {
                           client.keepAlive();
                           std::this_thread::sleep_for(Millis(5));
                           return !isConnected(venue.registry, ACCOUNT); },
                         Millis(800)));
    EXPECT_EQ(venue.tape.size(), 2u); });
}

// Its queue is never empty and for longer than the timeout, but it moves.
TEST(VenueIdleReader, AClientThatReadsSlowlyIsNot)
{
  withEveryClient([]<class Client>()
                  {
    Perimeter venue;
    const int port = Client::open(venue, {ACCOUNT}, {.idleTimeout = LONGER_IDLE});
    Client client;
    ASSERT_TRUE(client.enter(port, 64 * 1024));
    client.order(1);
    ASSERT_TRUE(heard(venue, 1));
    venue.flood(ACCOUNT);
    std::vector<uint8_t> message;
    for (int reports = 0; reports < 160;)
    {
      client.keepAlive();
      ASSERT_EQ(client.connection().read(message), Got::Message) << "after " << reports;
      reports += message.size() == 64 * 1024 ? 1 : 0;
      if (reports % 4 == 0)
      {
        std::this_thread::sleep_for(Millis(40));
      }
    }
    EXPECT_TRUE(isConnected(venue.registry, ACCOUNT)); });
}

// One report takes longer than the timeout to go out, and moves all the time.
TEST(VenueIdleReader, AClientThatReadsOneLongReportSlowlyIsNot)
{
  withEveryClient([]<class Client>()
                  {
    Perimeter venue;
    const int port = Client::open(venue, {ACCOUNT}, {.idleTimeout = LONGER_IDLE});
    Client client;
    ASSERT_TRUE(client.enter(port, 64 * 1024));
    client.order(1);
    ASSERT_TRUE(heard(venue, 1));
    venue.fill(ACCOUNT, kHugeReport);
    size_t taken = 0;
    for (size_t pause = 256 * 1024; taken < kHugeReportBytes;)
    {
      client.keepAlive();
      const long n = client.connection().receiveSome();
      ASSERT_NE(n, 0) << "closed after " << taken << " bytes";
      taken += n > 0 ? static_cast<size_t>(n) : 0;
      if (taken >= pause)
      {
        std::this_thread::sleep_for(Millis(40));
        pause += 256 * 1024;
      }
    }
    // Before the report is decoded: that can take longer than the timeout, and
    // the client is silent meanwhile.
    EXPECT_TRUE(isConnected(venue.registry, ACCOUNT));
    EXPECT_EQ(venue.counters.slowConsumerDisconnects.load(), 0u);
    std::vector<uint8_t> message;
    while (message.size() != kHugeReportBytes)
    {
      ASSERT_EQ(client.connection().read(message), Got::Message);
    } });
}

TEST(VenueIdleReader, AClientWithNothingToReadIsNot)
{
  withEveryClient([]<class Client>()
                  {
    Perimeter venue;
    const int port = Client::open(venue, {ACCOUNT}, {.idleTimeout = IDLE});
    Client client;
    ASSERT_TRUE(client.enter(port));
    client.order(1);
    ASSERT_TRUE(heard(venue, 1));
    EXPECT_FALSE(waitFor([&]
                         {
                           client.keepAlive();
                           std::this_thread::sleep_for(Millis(5));
                           return !isConnected(venue.registry, ACCOUNT); },
                         2 * IDLE + Millis(200))); });
}

// ---- a FIX client that has fallen silent ----------------------------------------

template <class Transport>
void expectCancelsAfterSilence(bool reads)
{
  SCOPED_TRACE(TransportName::GetName<Transport>(0) + (reads ? ", reads" : ", does not read"));
  Perimeter venue;
  const int port = venue.openFix<Transport>({ACCOUNT}, CANCELS);
  FixOver<Transport> client;
  ASSERT_TRUE(client.peer.connectTo(port, kSmallReceiveBuffer));
  client.peer.admin("A", {{108, "1"}, {141, "Y"}});
  ASSERT_EQ(client.peer.read().type(), "A");
  client.order(1);
  ASSERT_TRUE(heard(venue, 1));
  if (!reads)
  {
    venue.flood(ACCOUNT);
  }
  // The venue asks after 1.2 s without a message and gives up 1.2 s later.
  EXPECT_TRUE(heard(venue, 2, Millis(2400) + AT_ONCE));
  expectStopsSoon(venue, client);
  EXPECT_EQ(venue.tape.lines(), (Lines{"A: order 1 on 1", "end of A on 1"}));
}

template <class... Transports>
void silenceOver(::testing::Types<Transports...>)
{
  std::vector<std::thread> all;
  for (const bool reads : {true, false})
  {
    (all.emplace_back([reads]
                      { expectCancelsAfterSilence<Transports>(reads); }),
     ...);
  }
  for (std::thread& t : all)
  {
    t.join();
  }
}

TEST(VenueSilentFixClient, ItsOrdersAreCancelledWhetherItReadsOrNot)
{
  silenceOver(EveryTransport{});
}

}  // namespace

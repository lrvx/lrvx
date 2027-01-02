/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A client that has stopped reading: the sockets of both sides are full, one
 * report is stuck halfway and many wait behind it. None of that may hold up the
 * venue, neither while the connection lives nor when it ends.
 */
#include "lrvx-venue/session_registry.h"
#include "support/command_tape.h"
#include "support/session_peers.h"
#include "support/session_venue.h"
#include "support/venue_client.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <stdexcept>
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
const Endpoint CANCELS{.cancelOnDisconnect = true};

// ---- the end of the connection ------------------------------------------------

template <class Client>
class VenueStuckReader : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueStuckReader, EveryClient, ClientName);

template <class Client>
void expectCancelsAtOnceAfter(const Ending<Client>& ending)
{
  SCOPED_TRACE(ending.how);
  Perimeter venue;
  const int port = Client::open(venue, {ACCOUNT}, ending.endpoint);
  Client client;
  Client other;
  ASSERT_TRUE(placeAndStopReading(venue, port, client));
  const auto from = Clock::now();
  ending.end(venue, port, client, other);
  EXPECT_TRUE(heard(venue, 4, ending.takes + AT_ONCE));
  EXPECT_LE(venue.tape.lastAt() - from, ending.takes + AT_ONCE);
  expectStopsSoon(venue, client, other);
  EXPECT_EQ(venue.tape.lines(),
            (Lines{"A: order 1 on 3", "A: order 2 on 1", "end of A on 1", "end of A on 3"}));
}

TYPED_TEST(VenueStuckReader, HoweverItsConnectionEndsItsOrdersAreCancelledAtOnce)
{
  std::vector<std::thread> venues;
  for (const Ending<TypeParam>& ending : endings<TypeParam>())
  {
    venues.emplace_back([ending]
                        { expectCancelsAtOnceAfter(ending); });
  }
  for (std::thread& t : venues)
  {
    t.join();
  }
}

TYPED_TEST(VenueStuckReader, AnExceptionFromTheHandlerCancelsItsOrdersAtOnce)
{
  Perimeter venue;
  venue.afterCommand = [](const InboundCommand& cmd)
  {
    if (const auto* o = std::get_if<NewOrder>(&cmd); o != nullptr && o->id == 66)
    {
      throw std::runtime_error("the handler has failed");
    }
  };
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(placeAndStopReading(venue, port, client));
  client.order(66, 1);
  EXPECT_TRUE(heard(venue, 5, AT_ONCE));
  expectStopsSoon(venue, client);
  EXPECT_EQ(venue.tape.lines(), (Lines{"A: order 1 on 3", "A: order 2 on 1", "A: order 66 on 1",
                                       "end of A on 1", "end of A on 3"}));
}

TYPED_TEST(VenueStuckReader, StoppingTheVenueDoesNotWaitForIt)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, {.cancelOnDisconnect = false});
  TypeParam client;
  ASSERT_TRUE(placeAndStopReading(venue, port, client));
  expectStopsSoon(venue, client);
}

// ---- while the connection lives -----------------------------------------------

TYPED_TEST(VenueStuckReader, WhatItSendsIsStillHeard)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(placeAndStopReading(venue, port, client));
  for (OrderId id = 101; id <= 150; ++id)
  {
    client.order(id);
  }
  EXPECT_TRUE(heard(venue, 52, AT_ONCE));
  EXPECT_TRUE(venue.rests(101));
  EXPECT_TRUE(venue.rests(150));
}

}  // namespace

/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What the owner of an order tied to a connection hears when the venue has
 * been restarted and the order is gone. Which orders go, and when, is in
 * test_venue_disconnect_restart.cpp, which needs no gateway.
 */
#include "lrvx-venue/fix_session.h"
#include "support/command_tape.h"
#include "support/engine_desk.h"
#include "support/journal_files.h"
#include "support/session_peers.h"
#include "support/session_venue.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t ANNA = 7;
constexpr uint32_t FIRST = 5;  // a connection of an earlier run

template <class Transport>
class RestartOfAFixVenue : public ::testing::Test
{
 protected:
  using Venue = ShardVenue<Transport>;
  using Peer = typename Venue::Peer;

  static VenueSetup setup()
  {
    VenueSetup s;
    s.sessions = {{ANNA}};
    s.ownThreads = true;
    return s;
  }

  JournalDir dir{"disconnect_restart_fix"};
};
TYPED_TEST_SUITE(RestartOfAFixVenue, EveryTransport, TransportName);

TYPED_TEST(RestartOfAFixVenue, AfterACrashTheOwnerHearsOfItWithItsNextLogon)
{
  FileSet crashed;
  {
    typename TestFixture::Venue venue(this->dir, this->setup());
    venue.start();
    typename TestFixture::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logon({{141, "Y"}, {20003, "Y"}});
    expectReply(client.read(), 1);
    client.order(11, Side::BUY, "99", "5");
    EXPECT_EQ(client.read()[150], "0");
    crashed = this->dir.files();
  }
  this->dir.put(crashed);  // without what the end of that venue wrote

  typename TestFixture::Venue venue(this->dir, this->setup());
  venue.start();
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logonWithReset();
  expectReply(client.read(), 1);
  const FixMessage canceled = client.read();
  EXPECT_EQ(canceled.seq(), 2u);
  EXPECT_EQ(canceled.type(), "8");
  EXPECT_EQ(canceled[150], "4");
  EXPECT_EQ(canceled.orderId(), 11u);
  EXPECT_FALSE(canceled.possDup());
  expectNothingMore(client, 3);
}

// The report of the cancel takes the next number of the session, so the client
// sees that one is missing and asks for it.
TYPED_TEST(RestartOfAFixVenue, AfterACleanStopTheNumbersGoOn)
{
  uint64_t next = 0;
  {
    typename TestFixture::Venue venue(this->dir, this->setup());
    venue.start();
    typename TestFixture::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    venue.submit(limitOrder(11, Side::BUY, 99, 5, ANNA, FIRST));
    venue.submit(limitOrder(12, Side::BUY, 98, 5, ANNA, 0));
    EXPECT_EQ(numbersOf(client.read(2)), range(2, 3));
    next = client.next;
    client.close();
    venue.stop();
  }
  {
    typename TestFixture::Venue venue(this->dir, this->setup());
    venue.start();
    EXPECT_TRUE(venue.sidecar->restored());
    venue.shard().flush();
    typename TestFixture::Peer client;
    client.next = next;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logon();
    expectReply(client.read(), 5);
    client.resendRequest(4, 4);
    const FixMessage canceled = client.read();
    EXPECT_EQ(canceled.seq(), 4u);
    EXPECT_EQ(canceled[150], "4");
    EXPECT_EQ(canceled.orderId(), 11u);
    expectNothingMore(client, 6);
    next = client.next;
    client.close();
    venue.stop();
  }
  typename TestFixture::Venue venue(this->dir, this->setup());
  venue.start();
  EXPECT_TRUE(venue.sidecar->restored());
  venue.shard().flush();
  typename TestFixture::Peer client;
  client.next = next;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  expectReply(client.read(), 7);
  expectNothingMore(client, 8);
}

TYPED_TEST(RestartOfAFixVenue, AVenueStoppedInOrderHasNothingToCancel)
{
  {
    typename TestFixture::Venue venue(this->dir, this->setup());
    venue.start();
    typename TestFixture::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logon({{141, "Y"}, {20003, "Y"}});
    expectReply(client.read(), 1);
    client.order(11, Side::BUY, "99", "5");
    EXPECT_EQ(client.read()[150], "0");
    venue.stop();
  }
  EXPECT_EQ(journaled(this->dir), (Lines{"A: order 11 on 1", "end of A on 1"}));

  typename TestFixture::Venue venue(this->dir, this->setup());
  venue.start();
  venue.stop();
  EXPECT_EQ(journaled(this->dir), (Lines{"A: order 11 on 1", "end of A on 1"}));
}

}  // namespace

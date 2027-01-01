/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What a connection lives through and what ends it, over every transport:
// signals, empty and overlong messages, clients that never begin, answers that
// cannot be written.

#include "lrvx-venue/session_registry.h"
#include "support/command_tape.h"
#include "support/session_peers.h"
#include "support/session_venue.h"
#include "support/venue_client.h"

#include "lrvx/util/transport.h"

#include <gtest/gtest.h>

#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(LRVX_VENUE_TLS)
#include <openssl/err.h>
#endif

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t ACCOUNT = kClientAccount;
constexpr Millis AT_ONCE{3000};
constexpr Millis IDLE{300};

template <class T>
class VenueConnectionFaults : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueConnectionFaults, EveryTransport, TransportName);

// SIGUSR1 does nothing here but interrupt the call its thread is in.
class Interruptions
{
 public:
  Interruptions()
  {
    struct sigaction quiet = {};
    quiet.sa_handler = [](int) {};
    sigemptyset(&quiet.sa_mask);
    ::sigaction(SIGUSR1, &quiet, &before_);
  }
  ~Interruptions() { ::sigaction(SIGUSR1, &before_, nullptr); }
  Interruptions(const Interruptions&) = delete;
  Interruptions& operator=(const Interruptions&) = delete;

 private:
  struct sigaction before_ = {};
};

TYPED_TEST(VenueConnectionFaults, ASignalToItsThreadIsNotTheEnd)
{
  const Interruptions possible;
  std::mutex m;
  std::optional<pthread_t> reader;
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT}, {}, [&](const uint8_t* p, size_t n)
                                            {
                                              std::lock_guard<std::mutex> lk(m);
                                              reader = ::pthread_self();
                                              return SbeOrderEntryCodec::decode(p, n); });
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port) && client.order(1));
  ASSERT_TRUE(heard(venue, 1));
  for (int i = 0; i < 20; ++i)
  {
    std::this_thread::sleep_for(Millis(5));
    std::lock_guard<std::mutex> lk(m);
    ::pthread_kill(*reader, SIGUSR1);
  }
  EXPECT_TRUE(client.order(2));
  EXPECT_TRUE(heard(venue, 2, AT_ONCE));
}

// Here the send waits: nobody reads until the signals are over.
TEST(VenueSendFaults, ASignalToItsThreadIsNotTheEnd)
{
  const Interruptions possible;
  int ends[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends), 0);
  std::vector<uint8_t> message(kHugeReportBytes);
  for (size_t i = 0; i < message.size(); ++i)
  {
    message[i] = static_cast<uint8_t>(i % 251);
  }
  bool written = false;
  std::thread writer([&]
                     {
                       written = net::writeAll(ends[0], message.data(), message.size());
                       ::shutdown(ends[0], SHUT_WR); });
  for (int i = 0; i < 20; ++i)
  {
    std::this_thread::sleep_for(Millis(5));
    ::pthread_kill(writer.native_handle(), SIGUSR1);
  }
  std::vector<uint8_t> got(message.size());
  EXPECT_TRUE(net::readAll(ends[1], got.data(), got.size()));
  writer.join();
  EXPECT_TRUE(written);
  EXPECT_TRUE(got == message);
  ::close(ends[0]);
  ::close(ends[1]);
}

TYPED_TEST(VenueConnectionFaults, AnEmptyMessageIsNotTheEnd)
{
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT});
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port));
  EXPECT_TRUE(client.connection().send(nullptr, 0));
  EXPECT_TRUE(client.order(1));
  EXPECT_TRUE(heard(venue, 1, AT_ONCE));
}

// The limit is 16 MB, for every transport. The venue does not wait for a longer
// message to come, and does not make room for it.
TYPED_TEST(VenueConnectionFaults, AMessageOverTheLimitIsTheEndAsSoonAsItIsAnnounced)
{
  for (const uint32_t over : {0u, 1u})
  {
    SCOPED_TRACE(over);
    Perimeter venue;
    const int port = venue.openSbe<TypeParam>({ACCOUNT});
    SbeOver<TypeParam> client;
    ASSERT_TRUE(client.enter(port) && client.order(1));
    ASSERT_TRUE(heard(venue, 1));
    std::vector<uint8_t> message;
    ASSERT_EQ(client.connection().read(message), Got::Message);
    ASSERT_TRUE(client.connection().announce(net::kMaxFrame + over));
    EXPECT_EQ(client.connection().read(message, over == 0 ? kSilence : AT_ONCE),
              over == 0 ? Got::Nothing : Got::Closed);
  }
}

// It has not begun: no order, no WebSocket request, no TLS handshake.
TYPED_TEST(VenueConnectionFaults, AClientThatNeverBeginsIsDisconnected)
{
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT}, {.idleTimeout = IDLE});
  TcpConnection client;
  ASSERT_TRUE(client.connectTo(port));
  std::vector<uint8_t> message;
  EXPECT_EQ(client.read(message, IDLE + AT_ONCE), Got::Closed);
}

// A gateway without a registry writes from the thread that reads. This client
// sends all the time, so it is never idle, and does not take the one answer it
// gets.
TYPED_TEST(VenueConnectionFaults, AnAnswerThatCannotBeWrittenIsTheEnd)
{
  const std::vector<uint8_t> answer(kHugeReportBytes, 'x');
  std::atomic<int> orders{0};
  typename TypeParam::Gateway gateway(sbeDecoder(), ACCOUNT);
  gateway.setIdleTimeout(IDLE);
  gateway.setRateLimit(SessionRateLimit::off());
  const int port = gateway.start(0, [&](const InboundCommand&, const auto& respond, int64_t)
                                 {
                                   if (++orders == 1)
                                   {
                                     respond(answer.data(), answer.size());
                                   } });
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port, kSmallReceiveBuffer) && client.order(1));
  EXPECT_TRUE(waitFor([&]
                      {
                        std::this_thread::sleep_for(Millis(20));
                        return !client.order(2); },
                      IDLE + AT_ONCE))
      << "it is still connected after " << orders.load() << " orders";
  client.close();
  gateway.stop();
}

// The numbers of a FIX session count every message, so the session is the first
// to see each one.
TYPED_TEST(VenueConnectionFaults, AConfigVerbIsAskedAfterTheFixSession)
{
  std::mutex m;
  std::vector<std::string> asked;
  Perimeter venue;
  const int port = venue.openFix<TypeParam>(
      {ACCOUNT},
      {.configVerb = [&](const uint8_t* p, size_t n) -> std::optional<SessionConfigUpdate>
       {
         std::lock_guard<std::mutex> lk(m);
         asked.push_back(FixCodec::parseFields(std::string(p, p + n))[35]);
         return std::nullopt;
       }});
  FixOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port) && client.keepAlive() && client.order(1));
  ASSERT_TRUE(heard(venue, 1));
  std::lock_guard<std::mutex> lk(m);
  EXPECT_EQ(asked, std::vector<std::string>{"D"});
}

#if defined(LRVX_VENUE_TLS)
// OpenSSL keeps errors in a queue of the thread, and tells the result of a call
// by what is in it. A decoder that uses OpenSSL itself can leave one there.
TEST(VenueTlsConnectionFaults, AnErrorOfSomebodyElseIsNotTheEnd)
{
  Perimeter venue;
  const int port = venue.openSbe<OverTls>({ACCOUNT}, {}, [](const uint8_t* p, size_t n)
                                          {
                                            ERR_raise(ERR_LIB_USER, ERR_R_INTERNAL_ERROR);
                                            return SbeOrderEntryCodec::decode(p, n); });
  SbeOver<OverTls> client;
  ASSERT_TRUE(client.enter(port) && client.order(1));
  ASSERT_TRUE(heard(venue, 1));
  std::this_thread::sleep_for(Millis(50));
  EXPECT_TRUE(client.order(2));
  EXPECT_TRUE(heard(venue, 2, AT_ONCE));
}
#endif

}  // namespace

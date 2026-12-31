// How a gateway connection ends, step by step and without a socket: what the
// client's reports, its orders and its writer thread see, and in what order.

#include "lrvx-venue/cancel_on_disconnect.h"
#include "lrvx-venue/connection_end.h"
#include "lrvx-venue/engine/order_sessions.h"
#include "lrvx-venue/session.h"
#include "lrvx-venue/session_registry.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace std::chrono_literals;

namespace
{

constexpr uint64_t ACCOUNT = 7;
constexpr SymbolId FIRST = 1;
constexpr SymbolId SECOND = 2;

using Clock = std::chrono::steady_clock;

GatewaySession sessionOf(bool cancelOnDisconnect)
{
  GatewaySession s(ACCOUNT, [](const uint8_t*, size_t)
                   { return std::optional<InboundCommand>{}; });
  s.setCancelOnDisconnect(cancelOnDisconnect);
  return s;
}

InboundCommand orderOn(SymbolId symbol, uint32_t session)
{
  NewOrder o;
  o.id = 100 + symbol;
  o.symbol = symbol;
  o.accountId = ACCOUNT;
  o.session = session;
  return o;
}

OutboundEvent canceled(OrderId id)
{
  OrderCanceled e{};
  e.id = id;
  e.symbol = FIRST;
  e.account = ACCOUNT;
  return e;
}

// One byte per report: the id of the order.
bool idOnly(const OutboundEvent& e, uint64_t, int64_t, std::vector<uint8_t>& out)
{
  const auto* c = std::get_if<OrderCanceled>(&e);
  if (c == nullptr)
  {
    return false;
  }
  out = {static_cast<uint8_t>(c->id)};
  return true;
}

// What happened, in order, from whichever thread.
class Story
{
 public:
  void add(std::string what)
  {
    {
      std::lock_guard<std::mutex> lk(m_);
      said_.push_back(std::move(what));
    }
    cv_.notify_all();
  }
  std::vector<std::string> said() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return said_;
  }
  // Up to ten seconds for `what` to have been said.
  bool heard(const std::string& what)
  {
    std::unique_lock<std::mutex> lk(m_);
    return cv_.wait_for(lk, 10s, [&]
                        { return std::find(said_.begin(), said_.end(), what) != said_.end(); });
  }

 private:
  mutable std::mutex m_;
  std::condition_variable cv_;
  std::vector<std::string> said_;
};

// A client that takes nothing: a write to it returns, failed, when the
// connection is shut down, or after ten seconds.
class DeafClient
{
 public:
  explicit DeafClient(Story& story) : story_(story) {}

  SessionWriter::WriteFn write()
  {
    return [this](const uint8_t*, size_t)
    {
      story_.add("write");
      std::unique_lock<std::mutex> lk(m_);
      cv_.wait_for(lk, 10s, [this]
                   { return shut_; });
      return false;
    };
  }
  SessionWriter::CloseFn close()
  {
    return [this]
    {
      {
        std::lock_guard<std::mutex> lk(m_);
        shut_ = true;
      }
      cv_.notify_all();
      story_.add("shut down");
    };
  }

 private:
  Story& story_;
  std::mutex m_;
  std::condition_variable cv_;
  bool shut_{false};
};

using Told = std::vector<std::string>;

// ---- the order of the steps ----------------------------------------------------------------

// The report of a cancel made by the end itself is for whoever connects next:
// this client is gone and would never see it.
TEST(VenueConnectionEnd, WhatItCancelsIsReportedToTheNextConnection)
{
  SessionRegistry registry;
  Story old;
  Story next;
  const GatewaySession session = sessionOf(true);
  const DisconnectCanceller::Handler handler = [&](const InboundCommand& c, const auto&, int64_t)
  {
    ASSERT_TRUE(std::holds_alternative<MassCancel>(c));
    registry.send(ACCOUNT, canceled(42));
  };
  const auto say = [](Story& story)
  {
    return [&story](const uint8_t* p, size_t n)
    {
      story.add(std::to_string(n == 1 ? p[0] : 0));
      return true;
    };
  };
  {
    ConnectionEnd end(session, handler, [] {});
    end.attached(registry, registry.attach(ACCOUNT, idOnly, say(old), [] {}));
    end.placing(orderOn(FIRST, session.sessionId()));
  }
  EXPECT_EQ(old.said(), Told{});

  const auto writer = registry.attach(ACCOUNT, idOnly, say(next), [] {});
  registry.resendFrom(ACCOUNT, 1);
  EXPECT_TRUE(next.heard("42"));
  registry.detach(writer);
  writer->stop();
  EXPECT_EQ(next.said(), Told{"42"});
}

// A client that stopped reading may keep the writer for a while. Its orders do
// not stand in the market meanwhile.
TEST(VenueConnectionEnd, OrdersAreCancelledBeforeTheWriterIsWaitedFor)
{
  SessionRegistry registry;
  Story story;
  DeafClient client(story);
  const GatewaySession session = sessionOf(true);
  const DisconnectCanceller::Handler handler = [&](const InboundCommand&, const auto&, int64_t)
  { story.add("cancel"); };
  Clock::time_point from;
  {
    ConnectionEnd end(session, handler, [&]
                      { story.add("end of the transport"); });
    end.attached(registry, registry.attach(ACCOUNT, idOnly, client.write(), client.close()));
    end.placing(orderOn(FIRST, session.sessionId()));
    registry.send(ACCOUNT, canceled(1));
    ASSERT_TRUE(story.heard("write"));
    from = Clock::now();
  }
  EXPECT_LT(Clock::now() - from, 5s) << "the client has a second to take what is left";
  const Told said = story.said();
  ASSERT_GE(said.size(), 4u);
  EXPECT_EQ((Told{said[0], said[1], said[2], said.back()}),
            (Told{"write", "cancel", "shut down", "end of the transport"}));
}

// What is queued leaves first: the answer to a Logout is in there.
TEST(VenueConnectionEnd, TheTransportEndsOnceAndLast)
{
  for (const bool attached : {false, true})
  {
    SCOPED_TRACE(attached ? "after the logon" : "before the logon");
    SessionRegistry registry;
    Story story;
    const GatewaySession session = sessionOf(true);
    const DisconnectCanceller::Handler handler = [&](const InboundCommand&, const auto&, int64_t)
    { story.add("cancel"); };
    {
      ConnectionEnd end(session, handler, [&]
                        { story.add("end of the transport"); });
      if (attached)
      {
        end.attached(registry, registry.attach(
                                   ACCOUNT, idOnly,
                                   [&](const uint8_t*, size_t)
                                   {
                                     std::this_thread::sleep_for(20ms);
                                     story.add("write");
                                     return true;
                                   },
                                   [&]
                                   { story.add("shut down"); }));
        end.placing(orderOn(FIRST, session.sessionId()));
        registry.send(ACCOUNT, canceled(1));
        registry.send(ACCOUNT, canceled(2));
      }
      EXPECT_EQ(std::ranges::count(story.said(), "end of the transport"), 0);
    }
    Told said = story.said();
    ASSERT_FALSE(said.empty());
    EXPECT_EQ(said.back(), "end of the transport");
    said.pop_back();
    std::ranges::sort(said);
    EXPECT_EQ(said, attached ? (Told{"cancel", "write", "write"}) : Told{});
  }
}

// ---- the writer ----------------------------------------------------------------------------

TEST(VenueSessionWriter, AClientThatTakesNothingIsShutDownWhenItsTimeIsUp)
{
  Story story;
  DeafClient client(story);
  SessionWriter writer(client.write(), client.close(), DeliveryConfig{});
  ASSERT_TRUE(writer.enqueue({1}));
  ASSERT_TRUE(story.heard("write"));
  const auto from = Clock::now();
  writer.stop(50ms);
  EXPECT_LT(Clock::now() - from, 5s);
  EXPECT_TRUE(writer.dead());
  EXPECT_FALSE(writer.enqueue({2}));
  EXPECT_EQ(std::ranges::count(story.said(), "write"), 1);
}

// Its thread sleeps while there is nothing to write.
TEST(VenueSessionWriter, OneWithNothingToWriteStopsAtOnce)
{
  Story story;
  SessionWriter writer([&](const uint8_t*, size_t)
                       {
                         story.add("write");
                         return true; },
                       [&]
                       { story.add("shut down"); },
                       DeliveryConfig{});
  ASSERT_TRUE(writer.enqueue({1}));
  ASSERT_TRUE(story.heard("write"));
  std::this_thread::sleep_for(20ms);
  std::future<void> stopped = std::async(std::launch::async, [&]
                                         { writer.stop(60s); });
  if (stopped.wait_for(5s) != std::future_status::ready)
  {
    ADD_FAILURE() << "nobody woke the thread";
    writer.kill();
  }
  stopped.get();
  EXPECT_EQ(story.said(), Told{"write"});
}

// The owner of a connection closes its descriptor as soon as the writer has
// stopped, and the next client can be given the same one. A report that finds
// the queue full is through with the connection by then.
TEST(VenueSessionWriter, NothingIsShutDownOnceItHasStopped)
{
  Story story;
  SessionWriter writer([&](const uint8_t*, size_t)
                       {
                         story.add("write");
                         return story.heard("shutting down"); },
                       [&]
                       {
                         story.add("shutting down");
                         std::this_thread::sleep_for(100ms);
                         story.add("shut down"); },
                       DeliveryConfig{.queueCapacity = 1});
  ASSERT_TRUE(writer.enqueue({1}));
  ASSERT_TRUE(story.heard("write"));
  ASSERT_TRUE(writer.enqueue({2}));
  std::future<bool> oneTooMany = std::async(std::launch::async, [&]
                                            { return writer.enqueue({3}); });
  EXPECT_TRUE(story.heard("shutting down"));
  writer.stop();
  story.add("stopped");
  EXPECT_FALSE(oneTooMany.get());
  EXPECT_EQ(story.said(), (Told{"write", "shutting down", "shut down", "stopped"}));
}

// Without its writer a connection says nothing more, and its client would wait
// for reports that never come.
TEST(VenueSessionWriter, AWriterThatThrowsEndsTheConnection)
{
  Story story;
  SessionWriter writer([](const uint8_t*, size_t) -> bool
                       { throw std::runtime_error("no memory for the frame"); },
                       [&]
                       { story.add("shut down"); },
                       DeliveryConfig{});
  ASSERT_TRUE(writer.enqueue({1}));
  EXPECT_TRUE(story.heard("shut down"));
  EXPECT_TRUE(writer.dead());
  EXPECT_FALSE(writer.enqueue({2}));
  const auto from = Clock::now();
  writer.stop(5s);
  EXPECT_LT(Clock::now() - from, 4s) << "there is nothing left to wait for";
}

// ---- which instruments are named -----------------------------------------------------------

struct Pulled
{
  SymbolId symbol;
  uint64_t account;
  uint32_t session;
  bool operator==(const Pulled&) const = default;
};
void PrintTo(const Pulled& p, std::ostream* os)
{
  *os << "symbol " << p.symbol << " account " << p.account << " session " << p.session;
}

Pulled pulledBy(const InboundCommand& c)
{
  const auto* m = std::get_if<MassCancel>(&c);
  return m == nullptr ? Pulled{} : Pulled{m->symbol, m->accountId, m->session};
}

struct LetGo
{
  SymbolId symbol;
  uint32_t session;
  bool operator==(const LetGo&) const = default;
};
void PrintTo(const LetGo& l, std::ostream* os)
{
  *os << "symbol " << l.symbol << " session " << l.session;
}

LetGo letGoBy(const InboundCommand& c)
{
  const auto* r = std::get_if<ReleaseSession>(&c);
  return r == nullptr ? LetGo{} : LetGo{r->symbol, r->session};
}

TEST(VenueDisconnectCanceller, AFailureOnOneInstrumentDoesNotKeepTheOthers)
{
  for (const bool known : {true, false})
  {
    SCOPED_TRACE(known ? "std::exception" : "something else thrown");
    const GatewaySession session = sessionOf(true);
    DisconnectCanceller cod(session);
    cod.track(orderOn(FIRST, session.sessionId()));
    cod.track(orderOn(SECOND, session.sessionId()));
    std::vector<Pulled> pulled;
    cod.flush([&](const InboundCommand& c, const auto&, int64_t)
              {
                pulled.push_back(pulledBy(c));
                if (known)
                {
                  throw std::runtime_error("the shard has stopped");
                }
                throw 1; });
    EXPECT_EQ(pulled, (std::vector<Pulled>{{FIRST, ACCOUNT, session.sessionId()},
                                           {SECOND, ACCOUNT, session.sessionId()}}));
  }
}

// The client asked for cancel-on-disconnect after it had placed on FIRST: that
// order is not tied to the connection and there is nothing to take there.
TEST(VenueDisconnectCanceller, AnInstrumentWithoutOrdersOfTheConnectionIsLeftAlone)
{
  const GatewaySession session = sessionOf(true);
  DisconnectCanceller cod(session);
  cod.track(orderOn(FIRST, 0));
  std::vector<Pulled> pulled;
  const DisconnectCanceller::Handler handler = [&](const InboundCommand& c, const auto&, int64_t)
  { pulled.push_back(pulledBy(c)); };
  cod.flush(handler);
  EXPECT_EQ(pulled, std::vector<Pulled>{});

  cod.track(orderOn(SECOND, session.sessionId()));
  cod.track(orderOn(SECOND, session.sessionId()));
  cod.flush(handler);
  EXPECT_EQ(pulled, (std::vector<Pulled>{{SECOND, ACCOUNT, session.sessionId()}}));
}

TEST(VenueDisconnectCanceller, TurnedOffItLetsGoOfTheOrdersOnce)
{
  GatewaySession session = sessionOf(true);
  const uint32_t id = session.sessionId();
  DisconnectCanceller cod(session);
  std::vector<LetGo> letGo;
  const DisconnectCanceller::Handler handler = [&](const InboundCommand& c, const auto&, int64_t)
  { letGo.push_back(letGoBy(c)); };

  cod.track(orderOn(SECOND, id));
  cod.track(orderOn(FIRST, id));
  cod.track(orderOn(SECOND, id));
  cod.releaseIfOff(handler);
  EXPECT_EQ(letGo, std::vector<LetGo>{}) << "it is still on";

  session.setCancelOnDisconnect(false);
  cod.releaseIfOff(handler);
  EXPECT_EQ(letGo, (std::vector<LetGo>{{FIRST, id}, {SECOND, id}}));
  cod.releaseIfOff(handler);
  cod.flush(handler);
  session.setCancelOnDisconnect(true);
  cod.flush(handler);
  EXPECT_EQ(letGo.size(), 2u) << "it has no orders any more";
}

TEST(VenueDisconnectCanceller, AfterItIsTurnedOnAgainOnlyInstrumentsUsedSinceAreNamed)
{
  GatewaySession session = sessionOf(true);
  DisconnectCanceller cod(session);
  cod.track(orderOn(FIRST, session.sessionId()));
  cod.track(orderOn(SECOND, session.sessionId()));
  session.setCancelOnDisconnect(false);
  cod.releaseIfOff([](const InboundCommand&, const auto&, int64_t) {});
  session.setCancelOnDisconnect(true);
  cod.track(orderOn(SECOND, session.sessionId()));
  std::vector<Pulled> pulled;
  cod.flush([&](const InboundCommand& c, const auto&, int64_t)
            { pulled.push_back(pulledBy(c)); });
  EXPECT_EQ(pulled, (std::vector<Pulled>{{SECOND, ACCOUNT, session.sessionId()}}));
}

TEST(VenueDisconnectCanceller, WhatCouldNotBeLetGoOfIsTriedAgainAtTheEnd)
{
  GatewaySession session = sessionOf(true);
  const uint32_t id = session.sessionId();
  DisconnectCanceller cod(session);
  cod.track(orderOn(FIRST, id));
  cod.track(orderOn(SECOND, id));
  session.setCancelOnDisconnect(false);
  bool fails = true;
  std::vector<LetGo> letGo;
  const DisconnectCanceller::Handler handler = [&](const InboundCommand& c, const auto&, int64_t)
  {
    letGo.push_back(letGoBy(c));
    if (fails && letGo.back().symbol == FIRST)
    {
      throw std::runtime_error("the shard is busy");
    }
  };
  cod.releaseIfOff(handler);
  EXPECT_EQ(letGo, (std::vector<LetGo>{{FIRST, id}, {SECOND, id}}));
  fails = false;
  letGo.clear();
  cod.flush(handler);
  EXPECT_EQ(letGo, (std::vector<LetGo>{{FIRST, id}}));
}

// ---- the engine's table --------------------------------------------------------------------

TEST(VenueOrderSessionTable, AnIdUsedAgainWithoutAConnectionBelongsToNone)
{
  OrderSessions sessions;
  sessions.tie(1, 5);
  sessions.tie(2, 5);
  sessions.tie(1, 0);
  EXPECT_EQ(sessions.of(1), 0u);
  EXPECT_FALSE(sessions.belongs(1, 5));
  EXPECT_FALSE(sessions.belongs(1, kEverySession));
  EXPECT_EQ(sessions.ordersOf(kEverySession), std::vector<OrderId>{2});
  sessions.tie(2, 0);
  EXPECT_TRUE(sessions.empty());
  EXPECT_EQ(sessions.hashInto(17), 17u);
}

}  // namespace

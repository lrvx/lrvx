/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * FIX session numbers across a restart of the venue. After a clean stop a
 * client goes on with its numbers; after anything else it is told to reset
 * them, because numbers older than the journal make the venue ask for commands
 * it has already executed. `<journal>.fixsessions` carries the numbers, exists
 * only between a clean stop and the next start, and counts only next to
 * exactly the journals it was written with.
 */
#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/session_registry.h"
#include "support/failing_files.h"
#include "support/session_venue.h"

#include "lrvx/util/crc32.h"

#include <dlfcn.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

// Sees every fsync of this program while it lives; one it answers with false
// fails.
class SyncWatch
{
 public:
  explicit SyncWatch(std::function<bool(int)> onSync)
  {
    std::lock_guard<std::mutex> lk(mutex());
    current() = std::move(onSync);
  }
  ~SyncWatch()
  {
    std::lock_guard<std::mutex> lk(mutex());
    current() = nullptr;
  }
  SyncWatch(const SyncWatch&) = delete;
  SyncWatch& operator=(const SyncWatch&) = delete;

  static bool lets(int fd)
  {
    std::lock_guard<std::mutex> lk(mutex());
    return !current() || current()(fd);
  }

 private:
  static std::mutex& mutex()
  {
    static std::mutex m;
    return m;
  }
  static std::function<bool(int)>& current()
  {
    static std::function<bool(int)> f;
    return f;
  }
};

}  // namespace

// fsync is called from headers, so it binds here; the real one is the next in
// the search order.
extern "C" int fsync(int fd)
{
  if (!SyncWatch::lets(fd))
  {
    errno = EIO;
    return -1;
  }
  using SyncFn = int (*)(int);
  static SyncFn real = reinterpret_cast<SyncFn>(::dlsym(RTLD_NEXT, "fsync"));
  return real != nullptr ? real(fd) : -1;
}

namespace
{

constexpr uint64_t kAccount = 1;
const std::string kNumbers = "shard.fixsessions";
const std::string kStart = kNumbers + ".start";

bool hasNumbers(const JournalDir& dir) { return std::filesystem::exists(dir.path(kNumbers)); }

// What one clean run leaves: the files, the number the client would send next,
// the last one it has seen, and the state of the book.
struct Past
{
  FileSet files;
  uint64_t next{0};
  uint64_t seen{0};
  uint64_t state{0};
};

// The journal segment that is written to, the last one in name order.
std::string liveJournal(const FileSet& files)
{
  std::string live = "shard";
  for (const auto& [name, bytes] : files)
  {
    live = name.rfind("shard.journal.", 0) == 0 ? name : live;
  }
  return live;
}

FileSet withoutNumbers(FileSet files)
{
  files.erase(kNumbers);
  return files;
}

// One session of trading with a checkpoint in the middle, two orders resting at
// the end.
template <class Transport = OverTcp>
Past tradeAndStop(const JournalDir& dir, VenueSetup setup = {})
{
  Past past;
  ShardVenue<Transport> venue(dir, std::move(setup));
  venue.start();
  typename ShardVenue<Transport>::Peer client;
  EXPECT_TRUE(client.connectTo(venue.port()));
  client.logonWithReset();
  expectReply(client.read(), 1);
  client.order(11, Side::BUY, "99", "5");
  client.read(1);
  EXPECT_TRUE(venue.checkpoint());
  client.order(12, Side::SELL, "101", "5");
  client.replace(11, Side::BUY, "98", "4");
  past.seen = client.readAll().back().seq();
  past.next = client.next;
  venue.stop();
  past.state = venue.state();
  EXPECT_FALSE(venue.shard().failed());
  past.files = dir.files();
  EXPECT_TRUE(hasNumbers(dir));
  return past;
}

// A Logon that goes on from the old numbers is turned away with the reason, and
// nothing happens to the book.
template <class Venue>
void expectOldNumbersRefused(Venue& venue, uint64_t next)
{
  const uint64_t before = venue.state();
  typename Venue::Peer client;
  client.next = next;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  const FixMessage m = client.read();
  EXPECT_EQ(m.type(), "5") << ::testing::PrintToString(m);
  EXPECT_NE(m[58].find("141=Y"), std::string::npos) << "the reason given is \"" << m[58] << "\"";
  EXPECT_TRUE(client.isClosed());
  EXPECT_EQ(venue.state(), before);
}

// The same Logon is accepted, and nothing is asked for and nothing executed.
template <class Venue>
void expectOldNumbersContinue(Venue& venue, const Past& past)
{
  typename Venue::Peer client;
  client.next = past.next;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  const FixMessage reply = client.read();
  expectReply(reply, past.seen + 1);
  EXPECT_FALSE(reply.has(141));
  expectNothingMore(client, past.seen + 2);
  EXPECT_EQ(venue.state(), past.state);
}

// Starts the venue on the files as they are. The numbers must not be used, the
// file must be gone, and a line on stderr must say so.
void expectNotUsed(const JournalDir& dir, uint64_t next, bool allowDamaged = false)
{
  ShardVenue<> venue(dir);
  venue.shard().allowDamagedHistory(allowDamaged);
  CapturedStderr captured;
  venue.start();
  const std::string err = captured.take();
  EXPECT_FALSE(venue.sidecar->restored());
  EXPECT_TRUE(aLineHas(err, {"WARN", ".fixsessions"})) << "stderr: " << err;
  EXPECT_FALSE(hasNumbers(dir));
  expectOldNumbersRefused(venue, next);
}

template <class Transport>
class SessionRestart : public ::testing::Test
{
 protected:
  using Venue = ShardVenue<Transport>;
  using Peer = typename Venue::Peer;

  JournalDir dir{"session_restart"};
};
TYPED_TEST_SUITE(SessionRestart, EveryTransport, TransportName);

class SessionNumbersFile : public ::testing::Test
{
 protected:
  JournalDir dir{"session_numbers"};
};

}  // namespace

// ---- after a clean stop ----

TYPED_TEST(SessionRestart, AfterACleanStopBothDirectionsGoOn)
{
  const Past past = tradeAndStop<TypeParam>(this->dir);

  typename TestFixture::Venue venue(this->dir);
  EXPECT_FALSE(venue.sidecar->restored());
  venue.start();
  EXPECT_TRUE(venue.sidecar->restored());
  EXPECT_FALSE(hasNumbers(this->dir));
  EXPECT_EQ(venue.state(), past.state);

  typename TestFixture::Peer client;
  client.next = past.next;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  const FixMessage reply = client.read();
  expectReply(reply, past.seen + 1);
  EXPECT_FALSE(reply.has(141));
  expectNothingMore(client, past.seen + 2);
  EXPECT_EQ(venue.state(), past.state) << "a command of the run before was executed again";

  client.order(13, Side::BUY, "97", "1");
  const FixMessage accepted = client.read();
  EXPECT_EQ(accepted.seq(), past.seen + 3);
  EXPECT_EQ(accepted.orderId(), 13u);
  EXPECT_EQ(accepted[150], "0");
  client.cancel(11, Side::BUY);
  const FixMessage canceled = client.read();
  EXPECT_EQ(canceled.seq(), past.seen + 4);
  EXPECT_EQ(canceled.orderId(), 11u);
  EXPECT_EQ(canceled[150], "4") << "the order of the run before is not alive";
  expectNothingMore(client, past.seen + 5);
}

TYPED_TEST(SessionRestart, SeveralCleanRestartsInARow)
{
  Past past = tradeAndStop<TypeParam>(this->dir);
  for (OrderId id = 21; id <= 23; ++id)
  {
    typename TestFixture::Venue venue(this->dir);
    venue.start();
    ASSERT_TRUE(venue.sidecar->restored());
    typename TestFixture::Peer client;
    client.next = past.next;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logon();
    expectReply(client.read(), past.seen + 1);
    client.order(id, Side::SELL, "102", "1");
    const std::vector<FixMessage> all = client.readAll();
    ASSERT_EQ(all.size(), 2u) << ::testing::PrintToString(all);
    EXPECT_EQ(all[0].orderId(), id);
    EXPECT_EQ(numbersOf(all), range(past.seen + 2, past.seen + 3));
    past.seen = all.back().seq();
    past.next = client.next;
    venue.stop();
    ASSERT_TRUE(hasNumbers(this->dir));
  }
}

TYPED_TEST(SessionRestart, ReportsOfTheRunBeforeAreAnsweredWithAGapFill)
{
  const Past past = tradeAndStop<TypeParam>(this->dir);
  typename TestFixture::Venue venue(this->dir);
  venue.start();
  typename TestFixture::Peer client;
  client.next = past.next;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  expectReply(client.read(), past.seen + 1);
  client.resendRequest(2, past.seen);
  expectGapFill(client.read(), 2, past.seen + 1);
  expectNothingMore(client, past.seen + 2);
}

TYPED_TEST(SessionRestart, AfterACrashOldNumbersAreRefusedAndAResetIsAccepted)
{
  uint64_t next = 0;
  {
    typename TestFixture::Venue venue(this->dir);
    venue.start();
    typename TestFixture::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    client.order(11, Side::BUY, "99", "5");
    client.read(1);
    ASSERT_TRUE(venue.checkpoint());
    client.replace(11, Side::BUY, "98", "4");
    client.read(1);
    next = client.next;
  }
  EXPECT_FALSE(hasNumbers(this->dir));

  typename TestFixture::Venue venue(this->dir);
  venue.start();
  EXPECT_FALSE(venue.sidecar->restored());
  ASSERT_NO_FATAL_FAILURE(expectOldNumbersRefused(venue, next));

  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logonWithReset();
  expectReply(client.read(), 1);
  client.cancel(11, Side::BUY);
  const FixMessage canceled = client.read();
  EXPECT_EQ(canceled.seq(), 2u);
  EXPECT_EQ(canceled[150], "4");
}

TYPED_TEST(SessionRestart, NoNumbersAreWrittenWhileAClientIsStillConnected)
{
  uint64_t next = 0;
  {
    typename TestFixture::Venue venue(this->dir);
    venue.start();
    typename TestFixture::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    client.order(11, Side::BUY, "99", "5");
    client.read(1);
    next = client.next;

    CapturedStderr captured;
    venue.stopShard();
    const std::string err = captured.take();
    EXPECT_TRUE(aLineHas(err, {"WARN", "connect"})) << "stderr: " << err;
    EXPECT_FALSE(hasNumbers(this->dir));
    venue.stopGateways();
    EXPECT_FALSE(hasNumbers(this->dir));
  }
  typename TestFixture::Venue venue(this->dir);
  venue.start();
  EXPECT_FALSE(venue.sidecar->restored());
  expectOldNumbersRefused(venue, next);
}

TYPED_TEST(SessionRestart, AConnectionThatHasNotLoggedOnIsAnOpenOneToo)
{
  typename TestFixture::Venue venue(this->dir);
  venue.start();
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(venue.port()));
  // The gateway has taken it once its account has a connection.
  ASSERT_TRUE(waitFor([&]
                      { return isConnected(venue.registry, kAccount); }));

  CapturedStderr captured;
  venue.stopShard();
  const std::string err = captured.take();
  EXPECT_TRUE(aLineHas(err, {"WARN", "connect"})) << "stderr: " << err;
  EXPECT_FALSE(hasNumbers(this->dir));
}

TEST_F(SessionNumbersFile, AShardWithItsOwnThreadsKeepsTheNumbersToo)
{
  VenueSetup setup;
  setup.ownThreads = true;
  setup.sync = Journal::Sync::Group;
  const Past past = tradeAndStop(dir, setup);
  ShardVenue<> venue(dir, setup);
  venue.start();
  EXPECT_TRUE(venue.sidecar->restored());
  expectOldNumbersContinue(venue, past);
}

TEST_F(SessionNumbersFile, NumbersSurviveARunInWhichNobodyLoggedOn)
{
  const Past past = tradeAndStop(dir);
  {
    ShardVenue<> venue(dir);
    venue.start();
    venue.stop();
  }
  ASSERT_TRUE(hasNumbers(dir));
  ShardVenue<> venue(dir);
  venue.start();
  EXPECT_TRUE(venue.sidecar->restored());
  expectOldNumbersContinue(venue, past);
}

TEST_F(SessionNumbersFile, EverySessionKeepsItsOwnNumbers)
{
  VenueSetup setup;
  setup.sessions = {{1}, {2}, {3, 4}};
  std::vector<Past> pasts(3);
  {
    ShardVenue<> venue(dir, setup);
    venue.start();
    for (size_t i = 0; i < 3; ++i)
    {
      ShardVenue<>::Peer client;
      ASSERT_TRUE(client.connectTo(venue.port(i)));
      client.logonWithReset();
      expectReply(client.read(), 1);
      for (OrderId n = 0; n <= i; ++n)
      {
        client.order(10 * (i + 1) + n, Side::BUY, "99", "1", setup.sessions[i].back());
      }
      pasts[i].seen = client.readAll().back().seq();
      pasts[i].next = client.next;
    }
    EXPECT_EQ(pasts[2].seen, 5u);
    venue.stop();
    for (Past& p : pasts)
    {
      p.state = venue.state();
    }
  }
  ShardVenue<> venue(dir, setup);
  venue.start();
  for (size_t i = 0; i < 3; ++i)
  {
    SCOPED_TRACE("session " + std::to_string(i));
    ShardVenue<>::Peer client;
    client.next = pasts[i].next;
    ASSERT_TRUE(client.connectTo(venue.port(i)));
    client.logon();
    expectReply(client.read(), pasts[i].seen + 1);
    expectNothingMore(client, pasts[i].seen + 2);
  }
  EXPECT_EQ(venue.state(), pasts[0].state);
}

// The client lost its numbers, the venue has not: too low a number is refused
// as in any session that exists, and nothing is lost by the refusal.
TEST_F(SessionNumbersFile, AfterACleanStopALogonThatStartsFromOneHasToSaySo)
{
  const Past past = tradeAndStop(dir);
  ShardVenue<> venue(dir);
  venue.start();
  {
    ShardVenue<>::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logon();
    EXPECT_EQ(client.read().type(), "5");
    EXPECT_TRUE(client.isClosed());
  }
  ShardVenue<>::Peer client;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNothingMore(client, 2);
  EXPECT_EQ(venue.state(), past.state);
}

TEST_F(SessionNumbersFile, ARefusedLogonLeavesNoSessionBehind)
{
  const Past past = tradeAndStop(dir);
  dir.put(withoutNumbers(past.files));  // as after a crash
  for (int run = 0; run < 2; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    ShardVenue<> venue(dir);
    CapturedStderr quiet;
    venue.start();
    EXPECT_EQ(venue.sidecar->restored(), run == 1);
    ASSERT_NO_FATAL_FAILURE(expectOldNumbersRefused(venue, past.next));
    venue.stop();
    ASSERT_TRUE(hasNumbers(dir));
  }
}

// The log is not kept, so the client has to see that something is missing: the
// number behind the answer to its Logon is never used.
TEST_F(SessionNumbersFile, ReportsNobodyCameForLeaveAGapInWhicheverRunTheClientReturns)
{
  {
    ShardVenue<> venue(dir);
    venue.start();
    venue.submit(limit(1, Side::BUY, 99.0, 1.0, kAccount));
    venue.stop();
  }
  for (int run = 0; run < 2; ++run)
  {
    ShardVenue<> venue(dir);
    venue.start();
    EXPECT_TRUE(venue.sidecar->restored());
    venue.stop();
  }
  ShardVenue<> venue(dir);
  venue.start();
  ShardVenue<>::Peer client;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logonWithReset();
  expectReply(client.read(), 1);
  client.order(2, Side::BUY, "99", "1");
  const FixMessage accepted = client.read();
  EXPECT_EQ(accepted.orderId(), 2u);
  EXPECT_EQ(accepted.seq(), 3u);
}

// ---- after a crash ----

// Every state the files go through in two runs, the second one after a clean
// stop: what a crash at that moment leaves is started again.
TEST_F(SessionNumbersFile, OldNumbersAreRefusedWhereverTheCrashFalls)
{
  struct Image
  {
    std::string when;
    FileSet files;
    uint64_t next{0};   // the client's, 0 until known
    uint64_t state{0};  // 0 where the engine cannot be asked
  };
  std::vector<Image> images;
  std::mutex m;
  auto hooks = std::make_shared<Hooks>();
  FixPeer<TcpConnection> client;

  const auto run = [&](const std::string& name, uint64_t firstReply)
  {
    ShardVenue<OverTcp, HookedBook> venue(dir, {}, HookedBook(hooks));
    const auto take = [&](const std::string& when, uint64_t state = 0)
    {
      std::lock_guard<std::mutex> lk(m);
      images.push_back({name + ", " + when, dir.files(), 0, state});
    };
    const auto number = [&]
    {
      std::lock_guard<std::mutex> lk(m);
      for (Image& i : images)
      {
        i.next = i.next == 0 ? client.next : i.next;
      }
    };
    venue.beforeReport = [&]
    { take("journaled and not reported"); };

    venue.start();
    if (firstReply > 1)
    {
      take("just started", venue.state());
    }
    ASSERT_TRUE(client.connectTo(venue.port()));
    firstReply > 1 ? client.logon() : client.logonWithReset();
    expectReply(client.read(), firstReply);
    take("logged on", venue.state());
    number();

    const OrderId base = firstReply > 1 ? 100 : 10;
    const std::vector<std::function<void()>> commands{
        [&]
        { client.order(base + 1, Side::BUY, "99", "5"); },
        [&]
        { client.replace(base + 1, Side::BUY, "98", "4"); },
        [&]
        { client.order(base + 2, Side::SELL, "101", "3"); },
        [&]
        { client.cancel(base + 1, Side::BUY); },
        [&]
        { client.replace(base + 2, Side::SELL, "102", "2"); },
        [&]
        { client.order(base + 3, Side::BUY, "97", "1"); },
    };
    for (size_t i = 0; i < commands.size(); ++i)
    {
      if (i == 2 || i == 4)
      {
        hooks->onWalk = [&]
        { take("in the middle of a checkpoint"); };
        ASSERT_TRUE(venue.checkpoint());
        hooks->onWalk = nullptr;
        take("after a checkpoint", venue.state());
      }
      commands[i]();
      client.read(1);
      take("after command " + std::to_string(i + 1), venue.state());
      number();
    }
    client.readAll();
    venue.stopGateways();
    take("the gateways stopped", venue.state());
    number();
    venue.stopShard();
    ASSERT_TRUE(hasNumbers(dir));
  };
  ASSERT_NO_FATAL_FAILURE(run("first run", 1));
  // Six reports and a Heartbeat came after the first reply.
  ASSERT_NO_FATAL_FAILURE(run("run after a clean stop", 9));
  ASSERT_GE(images.size(), 30u);

  std::set<uint64_t> states;
  for (const Image& image : images)
  {
    SCOPED_TRACE(image.when);
    ASSERT_EQ(image.files.count(kNumbers), 0u) << "the numbers are on disk while the venue runs";
    dir.put(image.files);
    ShardVenue<> venue(dir);
    venue.start();
    states.insert(venue.state());
    if (image.state != 0)
    {
      ASSERT_EQ(venue.state(), image.state) << "the files are not those of a crash at this moment";
    }
    EXPECT_FALSE(venue.sidecar->restored());
    ASSERT_NO_FATAL_FAILURE(expectOldNumbersRefused(venue, image.next));
  }
  EXPECT_GE(states.size(), 12u) << "commands are missing from the files";
}

// Protocols other than FIX get no refusal but numbers that are plainly not the
// old ones.
TEST_F(SessionNumbersFile, AJournalGivenUpFromTheFirstRecordIsNoNewVenue)
{
  uint64_t given = 0;
  {
    ShardVenue<> venue(dir);
    venue.start();
    EXPECT_EQ(venue.registry.lastSeq(kAccount), 0u) << "this one is new";
    venue.submit(limit(1, Side::BUY, 99.0, 1.0, kAccount));
    venue.submit(limit(2, Side::BUY, 99.0, 1.0, kAccount));
    given = venue.registry.lastSeq(kAccount);
    ASSERT_GE(given, 2u);
  }
  dir.write("shard", flipped(dir.read("shard"), Journal::kHeaderSize + 4));
  ShardVenue<> venue(dir);
  venue.shard().allowDamagedHistory(true);
  CapturedStderr captured;
  venue.start();
  EXPECT_TRUE(aLineHas(captured.take(), {"WARN", "141=Y"}));
  EXPECT_GT(venue.registry.lastSeq(kAccount), given + 1'000'000);
}

TEST_F(SessionNumbersFile, NumbersBeginBehindTheJournalWhenTheClockWasSetBack)
{
  const int64_t ahead = wallClockNs() + int64_t{3600} * 1'000'000'000;
  dir.write("shard", recordBytes(dir, order(1), ahead));
  ShardVenue<> venue(dir);
  CapturedStderr quiet;
  venue.start();
  EXPECT_GE(venue.registry.lastSeq(kAccount), static_cast<uint64_t>(ahead) / 1000);
}

// ---- where the numbers began ----

namespace
{

// A run that gives account 1 `reports` numbers and crashes. The first and the
// last of them.
std::pair<uint64_t, uint64_t> crashAfter(const JournalDir& dir, OrderId firstOrder, int reports)
{
  ShardVenue<> venue(dir);
  CapturedStderr quiet;
  venue.start();
  const uint64_t before = venue.registry.lastSeq(kAccount);
  for (int i = 0; i < reports; ++i)
  {
    venue.submit(limit(firstOrder + static_cast<OrderId>(i), Side::BUY, 99.0, 1.0, kAccount));
  }
  return {before + 1, venue.registry.lastSeq(kAccount)};
}

}  // namespace

// The journal is an hour ahead of the clock and its time moves by nanoseconds,
// so neither of them tells one run from the next.
TEST_F(SessionNumbersFile, EveryRunBeginsAboveTheOneBeforeWithTheClockSetBack)
{
  const int64_t ahead = wallClockNs() + int64_t{3600} * 1'000'000'000;
  dir.write("shard", recordBytes(dir, order(1), ahead));
  uint64_t given = 0;
  for (OrderId run = 1; run <= 4; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    const auto [first, last] = crashAfter(dir, 100 * run, 10);
    ASSERT_GE(last, first + 9);
    EXPECT_GT(first, given) << "numbers of the run before are given again";
    given = last;
  }
}

// What the first run gave its numbers to never reached the disk.
TEST_F(SessionNumbersFile, AFirstRunThatLeftAnEmptyJournalIsNotTakenForNone)
{
  const auto [first, last] = crashAfter(dir, 1, 5);
  EXPECT_EQ(first, 1u);
  FileSet files = dir.files();
  ASSERT_EQ(files.count(kStart), 1u);
  files["shard"].clear();
  dir.put(files);
  EXPECT_GT(crashAfter(dir, 1, 5).first, last + 1'000'000);
}

TEST_F(SessionNumbersFile, ABeginningThatCannotBeReadIsNoFirstRun)
{
  crashAfter(dir, 1, 5);
  const std::string whole = dir.read(kStart);
  ASSERT_FALSE(whole.empty());
  std::vector<std::string> damaged{"", whole.substr(0, 3), whole.substr(0, whole.size() - 1),
                                   whole + '\0'};
  for (size_t i = 0; i < whole.size(); ++i)
  {
    damaged.push_back(flipped(whole, i));
  }
  for (size_t i = 0; i < damaged.size(); ++i)
  {
    SCOPED_TRACE("file " + std::to_string(i));
    dir.put({{"shard", ""}, {kStart, damaged[i]}});
    EXPECT_GT(crashAfter(dir, 1, 5).first, 1'000'000u);
    EXPECT_NE(dir.read(kStart), damaged[i]) << "it is still damaged for the next start";
  }
}

// Sixteen whole bytes of something else: the number in them is nobody's.
TEST_F(SessionNumbersFile, ABeginningWithAnotherSignatureIsNotUsed)
{
  crashAfter(dir, 1, 5);
  std::string body = dir.read(kStart);
  constexpr uint64_t kForeign = 9'000'000'000'000'000;
  const size_t signature = body.size() - sizeof kForeign - sizeof(uint32_t);
  body.resize(signature);
  body[0] = static_cast<char>(body[0] ^ 1);
  body.append(reinterpret_cast<const char*>(&kForeign), sizeof kForeign);
  const uint32_t crc = lrvx::util::Crc32::compute(body.data(), body.size());
  body.append(reinterpret_cast<const char*>(&crc), sizeof crc);

  dir.put({{"shard", ""}, {kStart, body}});
  const uint64_t first = crashAfter(dir, 1, 5).first;
  EXPECT_GT(first, 1'000'000u) << "the file says that there was a run";
  EXPECT_LT(first, kForeign);
}

// The numbers that went on after a clean stop count from the same beginning.
TEST_F(SessionNumbersFile, ACleanStopKeepsTheBeginning)
{
  const int64_t ahead = wallClockNs() + int64_t{3600} * 1'000'000'000;
  dir.write("shard", recordBytes(dir, order(1), ahead));
  crashAfter(dir, 100, 1);
  std::string beginning;
  uint64_t given = 0;
  for (OrderId run = 2; run <= 4; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    ShardVenue<> venue(dir);
    CapturedStderr quiet;
    venue.start();
    EXPECT_EQ(venue.sidecar->restored(), run > 2);
    beginning = run == 2 ? dir.read(kStart) : beginning;
    EXPECT_EQ(dir.read(kStart), beginning);
    venue.submit(limit(100 * run, Side::BUY, 99.0, 1.0, kAccount));
    EXPECT_GT(venue.registry.lastSeq(kAccount), given);
    given = venue.registry.lastSeq(kAccount);
    venue.stop();
  }
  std::filesystem::remove(dir.path(kNumbers));
  EXPECT_GT(crashAfter(dir, 500, 1).first, given);
}

TEST_F(SessionNumbersFile, ABeginningThatCannotBeKeptIsAWarning)
{
  dir.write("shard", recordBytes(dir, order(1), dir.nextTs()));
  std::filesystem::create_directories(dir.path(kStart) + "/taken");
  ShardVenue<> venue(dir);
  CapturedStderr captured;
  venue.start();
  const std::string err = captured.take();
  EXPECT_TRUE(aLineHas(err, {"WARN", kStart})) << "stderr: " << err;
  EXPECT_TRUE(aLineHas(err, {"WARN", "141=Y"})) << "stderr: " << err;
  EXPECT_TRUE(venue.shard().ready());
  EXPECT_GT(venue.registry.lastSeq(kAccount), 1'000'000u);
  EXPECT_FALSE(std::filesystem::exists(dir.path(kStart) + ".tmp"));
}

TEST_F(SessionNumbersFile, ABeginningWhoseNameMayNotLastIsAWarning)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  std::atomic<bool> refused{false};
  const SyncWatch watch(
      [&](int fd)
      {
        struct stat st
        {
        };
        ::fstat(fd, &st);
        return !S_ISDIR(st.st_mode) || !std::filesystem::exists(dir.path(kStart)) ||
               refused.exchange(true);
      });
  ShardVenue<> venue(dir);
  CapturedStderr captured;
  venue.start();
  const std::string err = captured.take();
  EXPECT_TRUE(refused.load()) << "the directory is not synced once the file is there";
  EXPECT_TRUE(aLineHas(err, {"WARN", kStart})) << "stderr: " << err;
  EXPECT_TRUE(venue.shard().ready());
}

// ---- the file belongs to one stop ----

TEST_F(SessionNumbersFile, AFileThatCannotBeDeletedIsNotUsed)
{
  if (::geteuid() == 0)
  {
    GTEST_SKIP() << "root deletes from a read-only directory";
  }
  const Past past = tradeAndStop(dir);
  const std::string folder = std::filesystem::path(dir.base()).parent_path().string();
  {
    ShardVenue<> venue(dir);
    ASSERT_EQ(::chmod(folder.c_str(), 0555), 0);
    std::string err;
    {
      CapturedStderr captured;
      venue.start();
      err = captured.take();
    }
    ASSERT_EQ(::chmod(folder.c_str(), 0755), 0);
    ASSERT_TRUE(hasNumbers(dir)) << "it could be deleted after all";
    EXPECT_FALSE(venue.sidecar->restored());
    EXPECT_TRUE(aLineHas(err, {"WARN", ".fixsessions"})) << "stderr: " << err;
    expectOldNumbersRefused(venue, past.next);

    // A command, and the crash: the file is still there and still too old.
    ShardVenue<>::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    client.order(21, Side::BUY, "96", "1");
    client.read(1);
  }
  expectNotUsed(dir, past.next);
}

// A power failure could bring it back when the run has moved past it.
TEST_F(SessionNumbersFile, AFileWhoseDeletionMayNotLastIsNotUsed)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  const Past past = tradeAndStop(dir);
  const SyncWatch watch(
      [&](int fd)
      {
        struct stat st
        {
        };
        ::fstat(fd, &st);
        return !S_ISDIR(st.st_mode) || hasNumbers(dir);
      });
  expectNotUsed(dir, past.next);
}

TEST_F(SessionNumbersFile, ADamagedByteMakesItWorthless)
{
  const Past past = tradeAndStop(dir);
  const std::string& whole = past.files.at(kNumbers);
  for (size_t at = 0; at < whole.size(); ++at)
  {
    SCOPED_TRACE("byte " + std::to_string(at) + " of " + std::to_string(whole.size()));
    dir.put(past.files);
    dir.write(kNumbers, flipped(whole, at));
    ASSERT_NO_FATAL_FAILURE(expectNotUsed(dir, past.next));
  }
}

TEST_F(SessionNumbersFile, AFileThatIsNotWholeIsWorthless)
{
  const Past past = tradeAndStop(dir);
  const std::string& whole = past.files.at(kNumbers);
  for (size_t n = 0; n < whole.size(); ++n)
  {
    SCOPED_TRACE(std::to_string(n) + " bytes of " + std::to_string(whole.size()));
    dir.put(past.files);
    dir.write(kNumbers, whole.substr(0, n));
    ASSERT_NO_FATAL_FAILURE(expectNotUsed(dir, past.next));
  }
  for (const std::string& tail : {std::string(1, '\0'), zeroes(8), whole})
  {
    SCOPED_TRACE(std::to_string(tail.size()) + " bytes too many");
    dir.put(past.files);
    dir.write(kNumbers, whole + tail);
    ASSERT_NO_FATAL_FAILURE(expectNotUsed(dir, past.next));
  }
}

// What the versions before this format left: numbers from the last checkpoint.
TEST_F(SessionNumbersFile, AFileOfTheOldFormatIsDeletedAndNotUsed)
{
  const Past past = tradeAndStop(dir);
  std::string old;
  const auto add = [&](auto v)
  { old.append(reinterpret_cast<const char*>(&v), sizeof v); };
  add(uint32_t{0x46495853});  // FIXS
  for (const uint64_t number : {past.next, past.seen})
  {
    add(uint32_t{1});
    add(kAccount);
    add(number);
  }
  add(util::Crc32::compute(reinterpret_cast<const uint8_t*>(old.data()), old.size()));
  dir.write(kNumbers, old);

  ShardVenue<> venue(dir);
  venue.start();
  EXPECT_FALSE(venue.sidecar->restored());
  EXPECT_FALSE(hasNumbers(dir));
  expectOldNumbersRefused(venue, past.next);
}

// Whole and of this journal, only its first bytes name another format.
TEST_F(SessionNumbersFile, AFileOfALaterFormatIsNotUsed)
{
  const Past past = tradeAndStop(dir);
  std::string later = past.files.at(kNumbers);
  later[3] = static_cast<char>(later[3] + 1);
  const size_t covered = later.size() - sizeof(uint32_t);
  const uint32_t crc =
      util::Crc32::compute(reinterpret_cast<const uint8_t*>(later.data()), covered);
  std::memcpy(later.data() + covered, &crc, sizeof crc);
  dir.write(kNumbers, later);
  expectNotUsed(dir, past.next);
}

TEST_F(SessionNumbersFile, AJournalThatLostRecordsDoesNotMatch)
{
  const Past past = tradeAndStop(dir);
  const std::string live = liveJournal(past.files);
  const TimedCommands commands = dir.commandsIn(live);
  ASSERT_GE(commands.size(), 2u);
  const std::string& whole = past.files.at(live);
  for (size_t kept = 0; kept < commands.size(); ++kept)
  {
    for (const size_t rest : {size_t{0}, size_t{7}})
    {
      SCOPED_TRACE(std::to_string(kept) + " of " + std::to_string(commands.size()) +
                   " records and " + std::to_string(rest) + " bytes");
      dir.put(past.files);
      dir.write(live, whole.substr(0, offsetOf(commands, kept) + rest));
      ASSERT_NO_FATAL_FAILURE(expectNotUsed(dir, past.next));
    }
  }
}

TEST_F(SessionNumbersFile, AnEmptyVenueDoesNotMatch)
{
  const Past past = tradeAndStop(dir);
  dir.put({{kNumbers, past.files.at(kNumbers)}});
  expectNotUsed(dir, past.next);
}

TEST_F(SessionNumbersFile, AnotherJournalInItsPlaceDoesNotMatch)
{
  const Past past = tradeAndStop(dir);
  dir.put({});
  const Past other = tradeAndStop(dir);  // the same commands, later
  FileSet mixed = other.files;
  mixed[kNumbers] = past.files.at(kNumbers);
  dir.put(mixed);
  expectNotUsed(dir, past.next);
}

TEST_F(SessionNumbersFile, AJournalContinuedWithoutTheSidecarDoesNotMatch)
{
  const Past past = tradeAndStop(dir);
  {
    VenueSetup without;
    without.sidecar = false;
    ShardVenue<> venue(dir, without);
    venue.start();
    venue.submit(limit(31, Side::BUY, 95.0, 1.0, kAccount));
    venue.stop();
  }
  ASSERT_TRUE(hasNumbers(dir));
  expectNotUsed(dir, past.next);
}

// The records behind the damage are given up, and what is left ends exactly
// where the numbers were written.
TEST_F(SessionNumbersFile, AStartThatGivesUpDamagedHistoryDoesNotUseThem)
{
  const Past past = tradeAndStop(dir);
  const std::string live = liveJournal(past.files);
  const size_t kept = dir.commandsIn(live).size();
  {
    VenueSetup without;
    without.sidecar = false;
    ShardVenue<> venue(dir, without);
    venue.start();
    venue.submit(limit(31, Side::BUY, 95.0, 1.0, kAccount));
    venue.submit(limit(32, Side::BUY, 95.0, 1.0, kAccount));
    venue.stop();
  }
  const uint64_t damage = offsetOf(dir.commandsIn(live), kept) + Journal::kHeaderSize + 4;
  dir.write(live, flipped(dir.read(live), damage));
  ASSERT_TRUE(hasNumbers(dir));
  const FileSet damaged = dir.files();
  expectNotUsed(dir, past.next, true);

  dir.put(damaged);
  ShardVenue<> venue(dir);
  venue.shard().allowDamagedHistory(true);
  CapturedStderr quiet;
  venue.start();
  EXPECT_EQ(venue.state(), past.state) << "the test does not go back to the stop it means";
}

TEST_F(SessionNumbersFile, AStartThatThrowsRestoresNothing)
{
  const Past past = tradeAndStop(dir);
  const std::string live = liveJournal(past.files);
  dir.write(live, flipped(past.files.at(live), Journal::kHeaderSize + 4));
  ShardVenue<> venue(dir);
  EXPECT_THROW(venue.shard().start(), JournalDamageError);
  EXPECT_FALSE(venue.sidecar->restored());
}

// ---- how it is written ----

TEST_F(SessionNumbersFile, IsOnDiskBeforeItGetsItsNameAndTheDirectoryAfterwards)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  const std::string path = dir.path(kNumbers);
  const std::string folder = std::filesystem::path(path).parent_path().string();
  struct stat wantedFolder
  {
  };
  ASSERT_EQ(::stat(folder.c_str(), &wantedFolder), 0);

  std::vector<struct stat> written;  // regular files synced before the name existed
  bool folderAfterwards = false;
  {
    ShardVenue<> venue(dir);
    venue.start();
    ShardVenue<>::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    venue.submit(limit(1, Side::BUY, 99.0, 1.0, kAccount));
    const SyncWatch watch(
        [&](int fd)
        {
          struct stat st
          {
          };
          ::fstat(fd, &st);
          if (S_ISREG(st.st_mode) && !std::filesystem::exists(path))
          {
            written.push_back(st);
          }
          folderAfterwards = folderAfterwards ||
                             (S_ISDIR(st.st_mode) && st.st_ino == wantedFolder.st_ino &&
                              std::filesystem::exists(path));
          return true;
        });
    venue.stop();
  }
  struct stat file
  {
  };
  ASSERT_EQ(::stat(path.c_str(), &file), 0);
  EXPECT_TRUE(std::any_of(written.begin(), written.end(), [&](const struct stat& st)
                          { return st.st_ino == file.st_ino && st.st_size == file.st_size; }))
      << "it had its name before its bytes were on disk";
  EXPECT_TRUE(folderAfterwards) << "the directory was not synced after the rename";
}

namespace
{

// Stops the venue with something in the way of the file. There is a warning,
// nothing is thrown, no file is left under the name, and the next start asks
// for a reset.
template <class Trouble>
void expectNoFile(JournalDir& dir, Trouble&& trouble, bool stderrWorks = true)
{
  uint64_t next = 0;
  {
    ShardVenue<> venue(dir);
    venue.start();
    ShardVenue<>::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    client.order(1, Side::BUY, "99", "1");
    client.read(1);
    next = client.next;
    venue.stopGateways();
    std::string err;
    {
      CapturedStderr captured;
      {
        [[maybe_unused]] const auto inTheWay = trouble();
        EXPECT_NO_THROW(venue.stopShard());
      }
      err = captured.take();
    }
    EXPECT_FALSE(venue.shard().failed()) << err;
    if (stderrWorks)
    {
      EXPECT_TRUE(aLineHas(err, {"WARN", ".fixsessions"})) << "stderr: " << err;
    }
  }
  EXPECT_FALSE(std::filesystem::is_regular_file(dir.path(kNumbers)));
  EXPECT_FALSE(std::filesystem::exists(dir.path(kNumbers) + ".tmp"));

  ShardVenue<> venue(dir);
  CapturedStderr quiet;
  venue.start();
  EXPECT_FALSE(venue.sidecar->restored());
  expectOldNumbersRefused(venue, next);
}

class ReadOnlyFolder
{
 public:
  explicit ReadOnlyFolder(std::string path) : path_(std::move(path))
  {
    EXPECT_EQ(::chmod(path_.c_str(), 0555), 0);
  }
  ~ReadOnlyFolder() { ::chmod(path_.c_str(), 0755); }
  ReadOnlyFolder(const ReadOnlyFolder&) = delete;
  ReadOnlyFolder& operator=(const ReadOnlyFolder&) = delete;

 private:
  std::string path_;
};

}  // namespace

TEST_F(SessionNumbersFile, AFullDiskLeavesNoFile)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  expectNoFile(dir, []
               { return std::make_unique<FileSizeCap>(8); }, false);
}

TEST_F(SessionNumbersFile, AReadOnlyDirectoryGetsNoFile)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  if (::geteuid() == 0)
  {
    GTEST_SKIP() << "root writes to a read-only directory";
  }
  const std::string folder = std::filesystem::path(dir.base()).parent_path().string();
  expectNoFile(dir, [&]
               { return std::make_unique<ReadOnlyFolder>(folder); });
}

TEST_F(SessionNumbersFile, NoDescriptorLeftMeansNoFile)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  expectNoFile(dir, []
               { return std::make_unique<NoMoreDescriptors>(); });
}

TEST_F(SessionNumbersFile, AFileThatCannotBeSyncedIsNotLeft)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  const std::string journal = dir.path("shard");
  expectNoFile(dir,
               [&]
               {
                 return std::make_unique<SyncWatch>(
                     [&](int fd)
                     {
                       struct stat st
                       {
                       };
                       struct stat ofJournal
                       {
                       };
                       ::fstat(fd, &st);
                       ::stat(journal.c_str(), &ofJournal);
                       return !S_ISREG(st.st_mode) || st.st_ino == ofJournal.st_ino;
                     });
               });
}

TEST_F(SessionNumbersFile, ANameThatIsTakenGetsNoFile)
{
  std::filesystem::create_directories(dir.path(kNumbers) + "/taken");
  expectNoFile(dir, []
               { return 0; });
}

TEST_F(SessionNumbersFile, AFailedWriteDoesNotSpoilTheNextStop)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  expectNoFile(dir, []
               { return std::make_unique<NoMoreDescriptors>(); });
  const Past past = tradeAndStop(dir);
  ShardVenue<> venue(dir);
  venue.start();
  EXPECT_TRUE(venue.sidecar->restored());
  expectOldNumbersContinue(venue, past);
}

TEST_F(SessionNumbersFile, AFailedShardLeavesNoFile)
{
  auto hooks = std::make_shared<Hooks>();
  hooks->refuses = 12;
  uint64_t next = 0;
  {
    ShardVenue<OverTcp, HookedBook> venue(dir, {}, HookedBook(hooks));
    venue.start();
    FixPeer<TcpConnection> client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    client.order(11, Side::BUY, "99", "1");
    client.read(1);
    next = client.next;
    CapturedStderr quiet;
    venue.submit(limit(12, Side::BUY, 99.0, 1.0, kAccount));
    ASSERT_TRUE(venue.shard().failed());
    venue.stop();
  }
  EXPECT_FALSE(hasNumbers(dir));
  ShardVenue<> venue(dir);
  venue.start();
  expectOldNumbersRefused(venue, next);
}

// ---- several shards ----

namespace
{

// Shards with a journal each behind one session layer: symbol 1 in "part1",
// symbol 2 in "part2" and so on. The numbers go next to a name of their own.
class Shards
{
 public:
  using Shard = SequencedShard<HookedBook, 1u << 8, 1u << 8>;
  using Peer = FixPeer<TcpConnection>;

  Shards(const JournalDir& dir, const std::vector<SymbolId>& symbols,
         std::vector<std::vector<uint64_t>> sessions = {{kAccount}},
         std::shared_ptr<Hooks> hooks = std::make_shared<Hooks>())
      : registry(DeliveryConfig{}, &counters), sidecar(dir.base(), host, registry)
  {
    for (const SymbolId symbol : symbols)
    {
      venue::SymbolConfig config = journalConfig();
      config.id = symbol;
      auto shard = std::make_unique<Shard>(config, dir.path("part" + std::to_string(symbol)),
                                           HookedBook(hooks), Journal::Sync::Off, dir.clock(), 0,
                                           keepEverything());
      shard->setOwnThreads(false);
      shard->subscribeOutbound(&toClients_);
      sidecar.follow(*shard);
      shards_.emplace_back(symbol, std::move(shard));
    }
    for (std::vector<uint64_t>& accounts : sessions)
    {
      auto gw = std::make_unique<TcpGateway>(fixDecoder(), accounts.front());
      gw->setAccounts(std::move(accounts));
      gw->setDelivery(&registry, fixEncoder());
      gw->setRejectEncoder(fixRejectEncoder());
      gw->setFixSession(&host);
      gw->setCounters(&counters);
      gw->setRateLimit(SessionRateLimit::off());
      gateways_.push_back(std::move(gw));
    }
  }
  ~Shards() { stopGateways(); }

  Shard& operator[](SymbolId symbol)
  {
    for (auto& [s, shard] : shards_)
    {
      if (s == symbol)
      {
        return *shard;
      }
    }
    throw std::out_of_range("no such shard");
  }

  // In the order they were given.
  void startShards()
  {
    for (auto& [symbol, shard] : shards_)
    {
      shard->start();
    }
  }
  void openGateways()
  {
    for (auto& gw : gateways_)
    {
      EXPECT_GT(gw->start(0, [this](const InboundCommand& c, const auto&, int64_t)
                          { submit(shards_.front().first, c); }),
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
  void stop()
  {
    stopGateways();
    for (auto& [symbol, shard] : shards_)
    {
      shard->stop();
    }
  }

  void submit(SymbolId symbol, const InboundCommand& cmd)
  {
    std::lock_guard<std::mutex> lk(m_);
    Shard& shard = (*this)[symbol];
    shard.submit(cmd);
    shard.flush();
  }
  void rest(SymbolId symbol, OrderId id, uint64_t account = kAccount)
  {
    NewOrder o = restingOrder(id);
    o.symbol = symbol;
    o.accountId = account;
    submit(symbol, InboundCommand{o});
  }

  int port(size_t session = 0) const { return gateways_[session]->port(); }
  uint64_t state()
  {
    std::lock_guard<std::mutex> lk(m_);
    uint64_t all = 0;
    for (auto& [symbol, shard] : shards_)
    {
      all = all * 31 + shard->engine().stateHash();
    }
    return all;
  }

  GatewayCounters counters;
  SessionRegistry registry;
  FixSessionHost host{SymbolScales{}};
  FixSessionSidecar sidecar;

 private:
  struct ToClients : IEngineEventListener
  {
    explicit ToClients(SessionRegistry& r) : registry(r) {}
    void onEngineEvent(const EngineEventMsg& e) override { registry.route(e.event); }
    SessionRegistry& registry;
  };

  ToClients toClients_{registry};
  std::mutex m_;
  std::vector<std::pair<SymbolId, std::unique_ptr<Shard>>> shards_;
  std::vector<std::unique_ptr<TcpGateway>> gateways_;
};

// One client and an order in every shard, up to but not including the stop of
// the shards.
Past tradeOn(Shards& venue, const std::vector<SymbolId>& symbols)
{
  Past past;
  venue.startShards();
  venue.openGateways();
  Shards::Peer client;
  EXPECT_TRUE(client.connectTo(venue.port()));
  client.logonWithReset();
  expectReply(client.read(), 1);
  for (const SymbolId symbol : symbols)
  {
    venue.rest(symbol, symbol * 10 + 1);
    client.read(1);
  }
  past.seen = client.readAll().back().seq();
  past.next = client.next;
  venue.stopGateways();
  past.state = venue.state();
  return past;
}

void expectShardsDoNotUse(const JournalDir& dir, const std::vector<SymbolId>& symbols, uint64_t next)
{
  Shards venue(dir, symbols);
  CapturedStderr captured;
  venue.startShards();
  const std::string err = captured.take();
  EXPECT_FALSE(venue.sidecar.restored());
  EXPECT_TRUE(aLineHas(err, {"WARN", ".fixsessions"})) << "stderr: " << err;
  EXPECT_FALSE(hasNumbers(dir));
  venue.openGateways();
  expectOldNumbersRefused(venue, next);
}

class NumbersOfSeveralShards : public ::testing::Test
{
 protected:
  JournalDir dir{"shards_numbers"};
};

}  // namespace

TEST_F(NumbersOfSeveralShards, AreWrittenByTheLastStopAndRestoredByTheLastStart)
{
  Past past;
  {
    Shards venue(dir, {1, 2, 3});
    past = tradeOn(venue, {1, 2, 3});
    venue[2].stop();
    EXPECT_FALSE(hasNumbers(dir));
    venue[1].stop();
    EXPECT_FALSE(hasNumbers(dir));
    venue[3].stop();
    EXPECT_TRUE(hasNumbers(dir));
  }
  Shards venue(dir, {1, 2, 3});
  venue[3].start();
  EXPECT_FALSE(venue.sidecar.restored());
  venue[1].start();
  EXPECT_FALSE(venue.sidecar.restored());
  venue[2].start();
  EXPECT_TRUE(venue.sidecar.restored());
  EXPECT_FALSE(hasNumbers(dir));
  venue.openGateways();
  ASSERT_NO_FATAL_FAILURE(expectOldNumbersContinue(venue, past));
}

TEST_F(NumbersOfSeveralShards, DoNotDependOnTheOrderTheShardsAreFollowedIn)
{
  Past past;
  {
    Shards venue(dir, {1, 2, 3});
    past = tradeOn(venue, {1, 2, 3});
    venue.stop();
  }
  Shards venue(dir, {3, 1, 2});
  venue.startShards();
  EXPECT_TRUE(venue.sidecar.restored());
}

TEST_F(NumbersOfSeveralShards, NoFileWithoutTheStopOfEveryShard)
{
  uint64_t next = 0;
  {
    Shards venue(dir, {1, 2});
    next = tradeOn(venue, {1, 2}).next;
    venue[1].stop();
  }
  EXPECT_FALSE(hasNumbers(dir));
  Shards venue(dir, {1, 2});
  venue.startShards();
  EXPECT_FALSE(venue.sidecar.restored());
  venue.openGateways();
  expectOldNumbersRefused(venue, next);
}

TEST_F(NumbersOfSeveralShards, NoFileWhenOneShardHasFailed)
{
  for (const std::vector<SymbolId>& stops : {std::vector<SymbolId>{1, 2}, std::vector<SymbolId>{2, 1}})
  {
    SCOPED_TRACE("shard 2 has failed, shard " + std::to_string(stops.back()) + " stops last");
    dir.put({});
    auto hooks = std::make_shared<Hooks>();
    hooks->refuses = 99;
    uint64_t next = 0;
    {
      Shards venue(dir, {1, 2}, {{kAccount}}, hooks);
      next = tradeOn(venue, {1, 2}).next;
      CapturedStderr quiet;
      venue.rest(2, 99);
      ASSERT_TRUE(venue[2].failed());
      for (const SymbolId symbol : stops)
      {
        venue[symbol].stop();
      }
    }
    EXPECT_FALSE(hasNumbers(dir));
    Shards venue(dir, {1, 2});
    venue.startShards();
    EXPECT_FALSE(venue.sidecar.restored());
    venue.openGateways();
    ASSERT_NO_FATAL_FAILURE(expectOldNumbersRefused(venue, next));
  }
}

TEST_F(NumbersOfSeveralShards, NoFileWhenAClientWasConnectedAtAnyOfTheStops)
{
  uint64_t next = 0;
  {
    Shards venue(dir, {1, 2});
    venue.startShards();
    venue.openGateways();
    Shards::Peer client;
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    expectReply(client.read(), 1);
    next = client.next;
    venue[1].stop();
    venue.stopGateways();
    CapturedStderr captured;
    venue[2].stop();
    EXPECT_TRUE(aLineHas(captured.take(), {"WARN", "connect"}));
  }
  EXPECT_FALSE(hasNumbers(dir));
  Shards venue(dir, {1, 2});
  venue.startShards();
  EXPECT_FALSE(venue.sidecar.restored());
  venue.openGateways();
  expectOldNumbersRefused(venue, next);
}

TEST_F(NumbersOfSeveralShards, TheFileIsGoneOnceTheFirstShardServes)
{
  Past past;
  {
    Shards venue(dir, {1, 2});
    past = tradeOn(venue, {1, 2});
    venue.stop();
  }
  ASSERT_TRUE(hasNumbers(dir));
  {
    Shards venue(dir, {1, 2});
    venue[2].start();
    EXPECT_FALSE(hasNumbers(dir));
  }  // a crash before the other one has started
  Shards venue(dir, {1, 2});
  CapturedStderr quiet;
  venue.startShards();
  EXPECT_FALSE(venue.sidecar.restored());
  venue.openGateways();
  expectOldNumbersRefused(venue, past.next);
}

TEST_F(NumbersOfSeveralShards, AShardIsNotFollowedAnyMoreOnceOneHasStarted)
{
  Shards venue(dir, {1, 2});
  venue[1].start();
  venue::SymbolConfig config = journalConfig();
  config.id = 3;
  Shards::Shard late(config, dir.path("part3"), HookedBook{}, Journal::Sync::Off, dir.clock());
  EXPECT_THROW(venue.sidecar.follow(late), std::logic_error);
}

// What is left of the journals ends exactly where the numbers were written.
TEST_F(NumbersOfSeveralShards, AreNotUsedWhenAnyShardGaveUpHistory)
{
  uint64_t next = 0;
  {
    Shards venue(dir, {1, 2});
    next = tradeOn(venue, {1, 2}).next;
    venue.stop();
  }
  const FileSet files = dir.files();
  for (const SymbolId damaged : {SymbolId{1}, SymbolId{2}})
  {
    SCOPED_TRACE("shard " + std::to_string(damaged));
    dir.put(files);
    const std::string name = "part" + std::to_string(damaged);
    const std::string more = recordBytes(dir, InboundCommand{TimeTick{damaged}}, dir.nextTs());
    dir.write(name, files.at(name) + flipped(more, Journal::kHeaderSize + 1) + more);
    Shards venue(dir, {1, 2});
    venue[1].allowDamagedHistory(true);
    venue[2].allowDamagedHistory(true);
    CapturedStderr captured;
    venue.startShards();
    const std::string err = captured.take();
    ASSERT_TRUE(venue[damaged].historyDropped()) << err;
    EXPECT_FALSE(venue.sidecar.restored());
    EXPECT_TRUE(aLineHas(err, {"WARN", ".fixsessions"})) << "stderr: " << err;
    EXPECT_FALSE(hasNumbers(dir));
    venue.openGateways();
    ASSERT_NO_FATAL_FAILURE(expectOldNumbersRefused(venue, next));
  }
}

TEST_F(NumbersOfSeveralShards, AShardMoreOrLessThanAtTheStopDoesNotMatch)
{
  uint64_t next = 0;
  {
    Shards venue(dir, {1, 2});
    next = tradeOn(venue, {1, 2}).next;
    venue.stop();
  }
  const FileSet files = dir.files();
  for (const std::vector<SymbolId>& now :
       {std::vector<SymbolId>{1}, std::vector<SymbolId>{2}, std::vector<SymbolId>{1, 2, 3}})
  {
    SCOPED_TRACE(::testing::PrintToString(now));
    dir.put(files);
    ASSERT_NO_FATAL_FAILURE(expectShardsDoNotUse(dir, now, next));
  }
}

TEST_F(NumbersOfSeveralShards, AJournalOfAnyShardThatWentOnAloneDoesNotMatch)
{
  uint64_t next = 0;
  {
    Shards venue(dir, {1, 2});
    next = tradeOn(venue, {1, 2}).next;
    venue.stop();
  }
  const FileSet files = dir.files();
  for (const SymbolId alone : {SymbolId{1}, SymbolId{2}})
  {
    SCOPED_TRACE("shard " + std::to_string(alone));
    dir.put(files);
    {
      venue::SymbolConfig config = journalConfig();
      config.id = alone;
      SequencedShard<MatchingBook, 1u << 8, 1u << 8> shard(
          config, dir.path("part" + std::to_string(alone)), MatchingBook{}, Journal::Sync::Off,
          dir.clock());
      shard.setOwnThreads(false);
      shard.start();
      shard.submit(InboundCommand{TimeTick{alone}});
      shard.stop();
    }
    ASSERT_NO_FATAL_FAILURE(expectShardsDoNotUse(dir, {1, 2}, next));
  }
}

// Each shard went on exactly as far as the other had: the same numbers, on the
// wrong shards.
TEST_F(NumbersOfSeveralShards, JournalsThatChangedPlacesDoNotMatch)
{
  uint64_t next = 0;
  {
    Shards venue(dir, {1, 2});
    next = tradeOn(venue, {1, 2}).next;
    venue.stop();
  }
  FileSet files = dir.files();
  std::swap(files["part1"], files["part2"]);
  dir.put(files);
  expectShardsDoNotUse(dir, {1, 2}, next);
}

TEST(SessionNumbersBytes, DependOnTheStateAloneNotOnTheOrderThingsWereAdded)
{
  const auto run = [](const std::vector<SymbolId>& symbols, const std::vector<uint64_t>& accounts)
  {
    // The same directory and the same clock each time.
    JournalDir dir("numbers_bytes");
    std::vector<std::vector<uint64_t>> sessions;
    for (const uint64_t account : accounts)
    {
      sessions.push_back({account});
    }
    Shards venue(dir, symbols, sessions);
    venue.startShards();
    venue.openGateways();
    for (size_t i = 0; i < accounts.size(); ++i)
    {
      Shards::Peer client;
      EXPECT_TRUE(client.connectTo(venue.port(i)));
      client.logonWithReset();
      expectReply(client.read(), 1);
      for (uint64_t n = 0; n < accounts[i]; ++n)
      {
        client.admin("1", {{112, "x"}});
        client.read(1);
      }
    }
    // Every account has reports nobody has come for.
    for (uint64_t account = 1; account <= accounts.size(); ++account)
    {
      EXPECT_TRUE(waitFor([&]
                          { return !isConnected(venue.registry, account); }));
      venue.rest(1 + account % 3, account, account);
    }
    venue.stop();
    EXPECT_TRUE(hasNumbers(dir));
    return std::make_pair(dir.read(kNumbers), dir.files());
  };
  const auto one = run({1, 2, 3}, {1, 2, 3, 4, 5, 6, 7, 8});
  const auto other = run({3, 1, 2}, {8, 3, 1, 7, 5, 2, 6, 4});
  ASSERT_EQ(withoutNumbers(one.second), withoutNumbers(other.second)) << "not the same state";
  EXPECT_FALSE(one.first.empty());
  EXPECT_EQ(one.first, other.first);
}

// ---- where the numbers of a stream begin ----

namespace
{

// The number of the order each kept report is about, by its own number.
std::vector<std::pair<uint64_t, OrderId>> keptIn(SessionRegistry& registry, uint64_t account)
{
  std::vector<std::pair<uint64_t, OrderId>> all;
  for (const SessionRegistry::Logged& l : registry.logSlice(account, 0))
  {
    all.emplace_back(l.seq, std::get<OrderExecuted>(l.event).id);
  }
  return all;
}
using Kept = std::vector<std::pair<uint64_t, OrderId>>;

std::shared_ptr<SessionWriter> connect(SessionRegistry& registry, uint64_t account)
{
  return registry.attach(account, sbeEncoder(), [](const uint8_t*, size_t)
                         { return true; }, [] {});
}

}  // namespace

TEST(StartOfTheNumbers, MovesWhatIsKeptAndAppliesToStreamsToCome)
{
  SessionRegistry registry;
  registry.expect({1}, sbeEncoder());
  registry.route(fillOf(1, 11));
  registry.route(fillOf(1, 12));
  registry.startAfter(1000);
  EXPECT_EQ(registry.lastSeq(1), 1002u);
  EXPECT_EQ(keptIn(registry, 1), (Kept{{1001, 11}, {1002, 12}}));
  // The number it begins after replaces the first one, it is not added to it.
  registry.startAfter(3000);
  EXPECT_EQ(keptIn(registry, 1), (Kept{{3001, 11}, {3002, 12}}));

  registry.expect({2}, sbeEncoder());
  registry.route(fillOf(2, 21));
  EXPECT_EQ(keptIn(registry, 2), (Kept{{3001, 21}}));
  registry.startAfter(5000);
  EXPECT_EQ(keptIn(registry, 2), (Kept{{5001, 21}}));
}

TEST(StartOfTheNumbers, DoesNotMoveUnderAConnection)
{
  SessionRegistry registry;
  const auto writer = connect(registry, 1);
  registry.route(fillOf(1, 11));
  registry.startAfter(1000);
  EXPECT_EQ(keptIn(registry, 1), (Kept{{1, 11}}));
  registry.route(fillOf(1, 12));
  EXPECT_EQ(registry.lastSeq(1), 2u);
  registry.detach(writer);
  writer->stop();
}

// A run that began anew stops cleanly: accounts it had no number for begin
// behind the same one in the next run.
TEST(StartOfTheNumbers, IsKeptForAccountsWithoutANumber)
{
  std::vector<uint8_t> starts;
  std::vector<uint8_t> numbers;
  {
    SessionRegistry registry;
    registry.startAfter(1000);
    registry.expect({1}, sbeEncoder());
    registry.route(fillOf(1, 11));
    registry.serializeStarts(starts);
    registry.serializeSeqs(numbers);
  }
  SessionRegistry registry;
  ASSERT_EQ(registry.restoreStarts(starts.data(), starts.size()), starts.size());
  ASSERT_EQ(registry.restoreSeqs(numbers.data(), numbers.size()), numbers.size());
  EXPECT_EQ(registry.lastSeq(1), 1001u);
  registry.expect({2}, sbeEncoder());
  EXPECT_EQ(registry.lastSeq(2), 1000u);
}

// ---- what must not change ----

TEST(WithASidecar, TheJournalIsTheSameByteForByte)
{
  const auto run = [](bool sidecar)
  {
    JournalDir dir("same_journal");
    VenueSetup setup;
    setup.sidecar = sidecar;
    for (OrderId base = 10; base <= 30; base += 10)
    {
      ShardVenue<> venue(dir, setup);
      venue.start();
      ShardVenue<>::Peer client;
      EXPECT_TRUE(client.connectTo(venue.port()));
      client.logonWithReset();
      EXPECT_EQ(client.read().type(), "A");
      client.order(base + 1, Side::BUY, "99", "5");
      client.read(1);
      EXPECT_TRUE(venue.checkpoint());
      client.order(base + 2, Side::SELL, "101", "5");
      client.replace(base + 1, Side::BUY, "98", "4");
      client.readAll();
      venue.stop();
    }
    return dir.files();
  };
  FileSet with = run(true);
  const FileSet without = run(false);
  EXPECT_EQ(with.erase(kStart), 1u);
  EXPECT_EQ(with.count(kNumbers), 1u);
  EXPECT_EQ(without.count(kNumbers), 0u);
  EXPECT_GE(without.size(), 4u);
  EXPECT_EQ(withoutNumbers(with), without);
}

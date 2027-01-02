/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Asking a running shard about its engine. query() hands a function to the
 * thread that matches, which runs it between two commands: what it sees is a
 * state the journal leads to, and nothing in the journal, the reports or the
 * state says that somebody looked. A shard that has failed or stopped has no
 * state to show, and says so.
 */
#include "support/failing_files.h"
#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

using Engine = MatchingEngine<MatchingBook>;

constexpr std::chrono::seconds kLimit{5};  // for what has to happen

template <class Pred>
bool within(std::chrono::milliseconds limit, Pred&& reached)
{
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!reached())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

InboundCommand cancelOf(OrderId id)
{
  CancelOrder c;
  c.id = id;
  c.symbol = kJournalSymbol;
  c.accountId = 1;
  return InboundCommand{c};
}

class ShardQuery : public ::testing::TestWithParam<std::tuple<bool, Journal::Sync>>
{
 protected:
  bool ownThreads() const { return std::get<0>(GetParam()); }
  Journal::Sync sync() const { return std::get<1>(GetParam()); }

  JournalDir dir{"shard_query"};
};

// Holds the matching thread inside a cancel until it is let go. Declared after
// the shard, so that a test that gives up lets go before the shard is joined.
class Busy
{
 public:
  explicit Busy(Hooks& hooks)
  {
    hooks.onCancel = [gate = gate_]
    {
      if (!gate->entered.exchange(true))
      {
        gate->released.wait(false);
      }
    };
  }
  ~Busy() { letGo(); }

  bool isIn() const
  {
    return within(kLimit, [&]
                  { return gate_->entered.load(); });
  }
  void letGo()
  {
    gate_->released = true;
    gate_->released.notify_all();
  }

 private:
  struct Gate
  {
    std::atomic<bool> entered{false};
    std::atomic<bool> released{false};
  };
  std::shared_ptr<Gate> gate_{std::make_shared<Gate>()};
};

}  // namespace

TEST_P(ShardQuery, RunsOnTheThreadThatMatchesAndSeesItsState)
{
  auto hooks = std::make_shared<Hooks>();
  std::thread::id matching;
  hooks->onCancel = [&]
  { matching = std::this_thread::get_id(); };
  ShardOn<HookedBook> shard(dir, sync(), ownThreads(), keepEverything(), HookedBook(hooks));
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  ASSERT_TRUE(shard.send(order(2)));
  ASSERT_TRUE(shard.send(cancelOf(1)));
  ASSERT_NE(matching, std::thread::id{});

  std::thread::id asked;
  const MatchingEngine<HookedBook>* seen = nullptr;
  bool gone = false;
  bool rests = false;
  ASSERT_TRUE(shard->query(
      [&](const MatchingEngine<HookedBook>& engine)
      {
        asked = std::this_thread::get_id();
        seen = &engine;
        gone = engine.book().find(1) == nullptr;
        rests = engine.book().find(2) != nullptr;
      }));
  shard->flush();
  EXPECT_EQ(asked, matching);
  EXPECT_EQ(asked != std::this_thread::get_id(), ownThreads());
  EXPECT_EQ(seen, &shard->engine());
  EXPECT_TRUE(gone);
  EXPECT_TRUE(rests);
}

// Two shards take the same commands, one of them is asked in between.
TEST_P(ShardQuery, LeavesNoTrace)
{
  const JournalDir other("shard_query_other");
  ShardOn<> asked(dir, sync(), ownThreads());
  ShardOn<> left(other, sync(), ownThreads());
  asked->start();
  left->start();
  size_t answers = 0;
  for (OrderId id = 1; id <= 20; ++id)
  {
    ASSERT_TRUE(asked->query([&](const Engine&)
                             { ++answers; }));
    ASSERT_TRUE(asked.send(order(id)));
    ASSERT_TRUE(left.send(order(id)));
  }
  const uint64_t before = asked.state();
  ASSERT_TRUE(asked->query([&](const Engine& engine)
                           {
                             ++answers;
                             EXPECT_EQ(engine.stateHash(), before); }));
  asked->flush();
  EXPECT_EQ(answers, 21u);
  EXPECT_EQ(asked.state(), before);
  EXPECT_EQ(asked.state(), left.state());
  EXPECT_EQ(asked->journaled(), 20u);
  EXPECT_EQ(asked.reports.events, left.reports.events);
  asked->stop();
  left->stop();
  EXPECT_EQ(dir.files(), other.files()) << "a question is in the journal, or took a timestamp";
}

// While commands go in, every state that is seen is one the journal leads to.
TEST_P(ShardQuery, SeesTheStateBetweenTwoCommands)
{
  constexpr OrderId kOrders = 200;
  std::vector<uint64_t> seen;
  {
    ShardOn<> shard(dir, sync(), ownThreads());
    shard->start();
    for (OrderId id = 1; id <= kOrders; ++id)
    {
      ASSERT_GE(shard->submit(order(id)), 0);
      ASSERT_TRUE(shard->query([&](const Engine& engine)
                               { seen.push_back(engine.stateHash()); }));
      if (id % 10 == 0)
      {
        ASSERT_GE(shard->submit(cancelOf(id)), 0);
        shard->flush();
      }
    }
    shard->flush();
    shard->stop();
  }
  ASSERT_EQ(seen.size(), kOrders);

  std::vector<uint64_t> states;
  Engine engine(journalConfig(), [](const OutboundEvent&) {});
  states.push_back(engine.stateHash());
  for (const auto& [ts, cmd] : dir.commandsIn("shard"))
  {
    engine.submit(cmd, ts);
    states.push_back(engine.stateHash());
  }
  size_t at = 0;
  for (size_t i = 0; i < seen.size(); ++i)
  {
    while (at < states.size() && states[at] != seen[i])
    {
      ++at;
    }
    ASSERT_LT(at, states.size()) << "query " << i << " saw a state that is not in the history, or "
                                 << "one from before the query ahead of it";
  }
}

TEST_P(ShardQuery, IsRefusedBeforeTheStartAndAfterTheStop)
{
  std::atomic<int> ran{0};
  const auto count = [&](const Engine&)
  { ++ran; };
  ShardOn<> shard(dir, sync(), ownThreads());
  EXPECT_FALSE(shard->query(count));
  shard->start();
  EXPECT_FALSE(shard->query({})) << "there is nothing to run";
  EXPECT_TRUE(shard->query(count));
  shard->flush();
  EXPECT_EQ(ran.load(), 1);
  shard->stop();
  EXPECT_FALSE(shard->query(count));
  EXPECT_EQ(ran.load(), 1);
}

TEST_P(ShardQuery, IsRefusedByAShardThatDidNotStart)
{
  {
    ShardOn<> shard(dir, sync(), ownThreads());
    shard->start();
    ASSERT_TRUE(shard.send(order(1)));
    ASSERT_TRUE(shard.send(order(2)));
    shard->stop();
  }
  dir.write("shard", flipped(dir.read("shard"), Journal::kHeaderSize + 4));
  std::atomic<int> ran{0};
  ShardOn<> shard(dir, sync(), ownThreads());
  EXPECT_THROW(shard->start(), JournalDamageError);
  EXPECT_FALSE(shard->query([&](const Engine&)
                            { ++ran; }));
  shard->stop();
  EXPECT_EQ(ran.load(), 0);
}

TEST_P(ShardQuery, IsRefusedByAShardThatHasFailed)
{
  auto hooks = std::make_shared<Hooks>();
  hooks->refuses = 2;
  std::atomic<int> ran{0};
  ShardOn<HookedBook> shard(dir, sync(), ownThreads(), keepEverything(), HookedBook(hooks));
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  {
    CapturedStderr quiet;
    shard.send(order(2));
  }
  ASSERT_TRUE(shard->failed());
  EXPECT_FALSE(shard->query([&](const MatchingEngine<HookedBook>&)
                            { ++ran; }));
  shard->stop();
  EXPECT_EQ(ran.load(), 0);
}

// What was waiting when a command broke the state is not shown that state.
TEST_P(ShardQuery, IsDestroyedUnrunWhenTheShardFailsFirst)
{
  auto hooks = std::make_shared<Hooks>();
  hooks->refuses = 3;
  ShardOn<HookedBook> shard(dir, sync(), ownThreads(), keepEverything(), HookedBook(hooks));
  Busy busy(*hooks);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  ASSERT_TRUE(shard.send(order(2)));
  // With threads of its own the shard has to be kept from running ahead.
  ASSERT_GE(shard->submit(cancelOf(ownThreads() ? 1 : 1000)), 0);
  ASSERT_TRUE(!ownThreads() || busy.isIn());
  ASSERT_GE(shard->submit(order(3)), 0);
  std::atomic<int> ran{0};
  auto token = std::make_shared<int>(0);
  const std::weak_ptr<int> held = token;
  ASSERT_TRUE(shard->query([&ran, token](const MatchingEngine<HookedBook>&)
                           { ++ran; }));
  token.reset();
  EXPECT_FALSE(held.expired());
  {
    CapturedStderr quiet;
    busy.letGo();
    shard->flush();
  }
  ASSERT_TRUE(shard->failed());
  EXPECT_EQ(ran.load(), 0);
  shard->stop();
  EXPECT_EQ(ran.load(), 0);
  EXPECT_TRUE(held.expired()) << "kept although it will never run";
}

TEST_P(ShardQuery, DoesNotWaitForAShardThatIsBusy)
{
  if (!ownThreads())
  {
    GTEST_SKIP() << "the caller is the one that steps this shard";
  }
  auto hooks = std::make_shared<Hooks>();
  ShardOn<HookedBook> shard(dir, sync(), true, keepEverything(), HookedBook(hooks));
  Busy busy(*hooks);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  ASSERT_GE(shard->submit(cancelOf(1)), 0);
  ASSERT_TRUE(busy.isIn());
  std::atomic<int> ran{0};
  auto call = std::async(std::launch::async, [&]
                         { return shard->query([&](const MatchingEngine<HookedBook>&)
                                               { ++ran; }); });
  const bool returned = call.wait_for(kLimit) == std::future_status::ready;
  EXPECT_TRUE(returned) << "waits for the matching thread";
  EXPECT_EQ(ran.load(), 0) << "ran while a command was being applied";
  busy.letGo();
  EXPECT_TRUE(call.get());
  shard->flush();
  EXPECT_EQ(ran.load(), 1);
}

// The stop comes while other threads ask. Whatever they were told "yes" about
// has run or is gone by the end of it, and nothing runs afterwards.
TEST_P(ShardQuery, AStopLeavesNothingBehind)
{
  if (!ownThreads())
  {
    GTEST_SKIP() << "a stepped shard is stopped by the thread that steps it";
  }
  ShardOn<> shard(dir, sync(), true);
  shard->start();
  std::atomic<int> ran{0};
  std::atomic<int> alive{0};
  std::atomic<int> accepted{0};
  struct Alive
  {
    explicit Alive(std::atomic<int>& n) : n(n) { ++n; }
    ~Alive() { --n; }
    std::atomic<int>& n;
  };
  std::vector<std::thread> askers;
  for (int i = 0; i < 3; ++i)
  {
    askers.emplace_back(
        [&]
        {
          for (;;)
          {
            auto token = std::make_shared<Alive>(alive);
            if (!shard->query([&ran, token](const Engine&)
                              { ++ran; }))
            {
              return;
            }
            ++accepted;
          }
        });
  }
  EXPECT_TRUE(within(kLimit, [&]
                     { return ran.load() > 100; }));
  shard->stop();
  const int atTheStop = ran.load();
  for (std::thread& t : askers)
  {
    t.join();
  }
  EXPECT_EQ(ran.load(), atTheStop);
  EXPECT_LE(ran.load(), accepted.load());
  EXPECT_EQ(alive.load(), 0);
  EXPECT_FALSE(shard->failed());
}

TEST_P(ShardQuery, EveryOneThatWasAcceptedRunsOnce)
{
  if (!ownThreads())
  {
    GTEST_SKIP() << "nobody steps the shard while the callers fill its queue";
  }
  constexpr int kCallers = 4;
  constexpr int kEach = 300;
  ShardOn<> shard(dir, sync(), true);
  shard->start();
  std::vector<int> runs(kCallers * kEach, 0);  // only the matching thread writes
  std::vector<std::thread> callers;
  std::atomic<int> accepted{0};
  for (int c = 0; c < kCallers; ++c)
  {
    callers.emplace_back(
        [&, c]
        {
          for (int i = 0; i < kEach; ++i)
          {
            accepted += shard->query([&runs, n = c * kEach + i](const Engine&)
                                     { ++runs[static_cast<size_t>(n)]; })
                            ? 1
                            : 0;
          }
        });
  }
  for (std::thread& t : callers)
  {
    t.join();
  }
  shard->flush();
  EXPECT_EQ(accepted.load(), kCallers * kEach);
  EXPECT_EQ(runs, std::vector<int>(runs.size(), 1));
}

TEST_P(ShardQuery, MayAskAgainFromTheInside)
{
  ShardOn<> shard(dir, sync(), ownThreads());
  shard->start();
  std::atomic<int> second{0};
  std::atomic<bool> accepted{false};
  ASSERT_TRUE(shard->query([&](const Engine&)
                           { accepted = shard->query([&](const Engine&)
                                                     { ++second; }); }));
  shard->flush();
  EXPECT_TRUE(accepted.load());
  EXPECT_TRUE(within(kLimit, [&]
                     {
                       shard->flush();
                       return second.load() == 1; }));
}

TEST_P(ShardQuery, AnExceptionOutOfItIsNoFailureOfTheShard)
{
  ShardOn<> shard(dir, sync(), ownThreads());
  shard->start();
  int after = 0;
  {
    CapturedStderr quiet;
    ASSERT_GE(shard->submit(order(1)), 0);
    ASSERT_TRUE(shard->query([](const Engine&)
                             { throw std::runtime_error("nobody to tell"); }));
    ASSERT_TRUE(shard->query([](const Engine&)
                             { throw 1; }));
    ASSERT_TRUE(shard->query([&](const Engine&)
                             { ++after; }));
    ASSERT_GE(shard->submit(order(2)), 0);
    shard->flush();
  }
  EXPECT_EQ(after, 1);
  EXPECT_FALSE(shard->failed());
  EXPECT_TRUE(shard.send(order(3)));
  EXPECT_EQ(shard.reports.accepted, (std::set<OrderId>{1, 2, 3}));
  shard->stop();
  EXPECT_FALSE(shard->failed());
  EXPECT_EQ(dir.commandsIn("shard").size(), 3u);
}

INSTANTIATE_TEST_SUITE_P(Modes, ShardQuery, ::testing::Combine(::testing::Bool(), everySync()),
                         [](const ::testing::TestParamInfo<ShardQuery::ParamType>& p)
                         { return std::string(std::get<0>(p.param) ? "OwnThreads" : "Stepped") +
                                  nameOf(std::get<1>(p.param)); });

// ---- a shard that somebody steps ----

TEST(SteppedShardQuery, WaitsForTheNextStep)
{
  const JournalDir dir("shard_query_step");
  ShardOn<> shard(dir);
  shard->start();
  int ran = 0;
  EXPECT_FALSE(shard->hasPending());
  ASSERT_TRUE(shard->query([&](const Engine&)
                           { ++ran; }));
  EXPECT_EQ(ran, 0);
  EXPECT_TRUE(shard->hasPending()) << "the driver would go to sleep over it";
  EXPECT_TRUE(shard->pollOnce());
  while (shard->pollOnce())
  {
  }
  EXPECT_EQ(ran, 1);
  EXPECT_FALSE(shard->hasPending());
}

TEST(SteppedShardQuery, RunsInTheOrderOfTheAsking)
{
  const JournalDir dir("shard_query_order");
  ShardOn<> shard(dir);
  shard->start();
  std::vector<int> ran;
  for (int n = 0; n < 3; ++n)
  {
    ASSERT_GE(shard->submit(order(static_cast<OrderId>(n) + 1)), 0);
    ASSERT_TRUE(shard->query([&ran, n](const Engine&)
                             { ran.push_back(n); }));
  }
  shard->flush();
  EXPECT_EQ(ran, (std::vector<int>{0, 1, 2}));
}

TEST(SteppedShardQuery, IsDestroyedUnrunByAStop)
{
  const JournalDir dir("shard_query_stop");
  ShardOn<> shard(dir);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  int ran = 0;
  auto token = std::make_shared<int>(0);
  const std::weak_ptr<int> held = token;
  ASSERT_GE(shard->submit(order(2)), 0);
  ASSERT_TRUE(shard->query([&ran, token](const Engine&)
                           { ++ran; }));
  token.reset();
  EXPECT_FALSE(held.expired());
  shard->stop();
  EXPECT_EQ(ran, 0);
  EXPECT_TRUE(held.expired());
  EXPECT_FALSE(shard->failed());
  EXPECT_EQ(shard.reports.accepted, (std::set<OrderId>{1, 2})) << "a command is not dropped so";
}

TEST(SteppedShardQuery, IsDestroyedUnrunWithAShardThatNobodyStopped)
{
  const JournalDir dir("shard_query_destroyed");
  int ran = 0;
  auto token = std::make_shared<int>(0);
  const std::weak_ptr<int> held = token;
  {
    ShardOn<> shard(dir);
    shard->start();
    ASSERT_GE(shard->submit(order(1)), 0);
    ASSERT_TRUE(shard->query([&ran, token](const Engine&)
                             { ++ran; }));
    token.reset();
    EXPECT_FALSE(held.expired());
  }
  EXPECT_EQ(ran, 0);
  EXPECT_TRUE(held.expired());
}

// What a query holds may come back to the shard when it goes.
TEST(SteppedShardQuery, MayAskWhileItIsDestroyed)
{
  withTimeLimit(
      []
      {
        struct AsksOnItsWayOut
        {
          AsksOnItsWayOut(ShardOn<>& shard, std::optional<bool>& answer)
              : shard(shard), answer(answer)
          {
          }
          ~AsksOnItsWayOut()
          {
            answer = shard->query([](const Engine&) {});
          }
          ShardOn<>& shard;
          std::optional<bool>& answer;
        };
        const JournalDir dir("shard_query_way_out");
        std::optional<bool> answer;
        ShardOn<> shard(dir);
        shard->start();
        ASSERT_TRUE(shard->query([asks = std::make_shared<AsksOnItsWayOut>(shard, answer)](
                                     const Engine&) {}));
        EXPECT_FALSE(answer.has_value());
        shard->stop();
        EXPECT_EQ(answer, std::optional<bool>(false));
      },
      kLimit);
}

// ---- a ring without room for the mark of a query ----

constexpr OrderId kRing = 256;  // what the ingress of a ShardOn<> takes

TEST(SteppedShardQuery, DoesNotWaitForRoomInTheRing)
{
  withTimeLimit(
      []
      {
        const JournalDir dir("shard_query_full");
        ShardOn<> shard(dir);
        shard->start();
        for (OrderId id = 1; id <= kRing; ++id)
        {
          ASSERT_GE(shard->submit(order(id)), 0);
        }
        int ran = 0;
        size_t seen = 0;
        ASSERT_TRUE(shard->query(
            [&](const Engine& engine)
            {
              ++ran;
              seen = engine.snapshotAccount(1).openOrders.size();
            }));
        EXPECT_EQ(ran, 0);
        shard->flush();
        EXPECT_EQ(ran, 1) << "nothing but another command would have it run";
        EXPECT_EQ(seen, kRing);
      },
      kLimit);
}

// The thread that would make room is the one that asks.
TEST(SteppedShardQuery, MayAskAgainFromTheInsideWhenTheRingIsFull)
{
  withTimeLimit(
      []
      {
        const JournalDir dir("shard_query_full_inside");
        ShardOn<> shard(dir);
        shard->start();
        for (OrderId id = 1; id < kRing; ++id)
        {
          ASSERT_GE(shard->submit(order(id)), 0);
        }
        bool accepted = false;
        int second = 0;
        // Its mark takes the last place.
        ASSERT_TRUE(shard->query([&](const Engine&)
                                 { accepted = shard->query([&](const Engine&)
                                                           { ++second; }); }));
        shard->flush();
        EXPECT_TRUE(accepted);
        EXPECT_EQ(second, 1);
      },
      kLimit);
}

// ---- group commit ----

// The record of a command that failed is what a restart applies, so it is made
// as durable as any other.
TEST(GroupCommit, SyncsABatchWhoseFirstCommandFailed)
{
  const JournalDir dir("shard_query_first_failed");
  auto hooks = std::make_shared<Hooks>();
  hooks->refuses = 2;
  ShardOn<HookedBook> shard(dir, Journal::Sync::Group, false, keepEverything(), HookedBook(hooks));
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  const uint64_t before = shard->journalSyncs();
  {
    CapturedStderr quiet;
    ASSERT_GE(shard->submit(order(2)), 0);
    shard->flush();
  }
  ASSERT_TRUE(shard->failed());
  EXPECT_EQ(shard->journaled(), 2u);
  EXPECT_EQ(shard->journalSyncs(), before + 1);
}

// Commands, a question, more commands, all in one batch. Whatever the question
// is shown has been synced by then.
TEST(GroupCommitQuery, SeesNothingBeforeItsBarrier)
{
  const JournalDir dir("shard_query_group");
  ShardOn<> shard(dir, Journal::Sync::Group);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  const uint64_t before = shard->journalSyncs();
  for (OrderId id = 2; id <= 10; ++id)
  {
    ASSERT_GE(shard->submit(order(id)), 0);
  }
  uint64_t atTheQuery = 0;
  size_t seen = 0;
  ASSERT_TRUE(shard->query(
      [&](const Engine& engine)
      {
        atTheQuery = shard->journalSyncs();
        seen = engine.snapshotAccount(1).openOrders.size();
      }));
  for (OrderId id = 11; id <= 20; ++id)
  {
    ASSERT_GE(shard->submit(order(id)), 0);
  }
  shard->flush();
  EXPECT_GT(seen, 1u) << "the commands in front of it are not in";
  EXPECT_GT(atTheQuery, before) << "shown orders that are not durable";
}

TEST(GroupCommitQuery, IsNotRunWhenTheBatchCouldNotBeSynced)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  const JournalDir dir("shard_query_unsynced");
  ShardOn<> shard(dir, Journal::Sync::Group);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  int ran = 0;
  {
    UnsyncableFile broken(dir.base());
    CapturedStderr quiet;
    ASSERT_GE(shard->submit(order(2)), 0);
    ASSERT_TRUE(shard->query([&](const Engine&)
                             { ++ran; }));
    shard->flush();
  }
  ASSERT_TRUE(shard->failed());
  EXPECT_EQ(shard.reports.accepted, (std::set<OrderId>{1}));
  EXPECT_EQ(ran, 0) << "shown an order that nobody was told about";
  shard->stop();
  EXPECT_EQ(ran, 0);
}

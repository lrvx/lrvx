/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// start() and stop() of a live host that meet: one is called while the other is
// in progress, on another thread or from a callback. The run that ends is ended
// whole, and so is the one after it.

#include "lrvx/live/live_engine.h"
#include "lrvx/live/runner.h"
#include "support/live_host_parts.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{

using namespace lrvx;
using namespace lrvx::test_support;

constexpr SymbolId kSymbol = 5;

void feedTrade(Runner& runner) { runner.onTrade(tradeAt(kSymbol, 100.0)); }
void feedTrade(LiveEngine& engine)
{
  engine.publishTrade(tradeAt(kSymbol, 100.0));
  engine.drain();
}

// Two strategies, an executor and a recorder that write down what is called.
template <typename Host>
class LiveHostRuns : public testing::Test
{
 protected:
  LiveHostRuns()
  {
    write(first, "first");
    write(second, "second");
    host.addStrategy(first);
    host.addStrategy(second);
    host.signals().setExecutor(std::make_shared<JournalExecutor>(journal));
    host.setMarketDataRecorder(std::make_shared<JournalRecorder>(journal));
  }

  void write(HookedStrategy& strategy, const std::string& name)
  {
    strategy.whenStarted = [this, name]
    { journal.add(name + " start"); };
    strategy.whenStopped = [this, name]
    { journal.add(name + " stop"); };
    strategy.whenTrade = [this, name](const TradeEvent&)
    { journal.add(name + " trade"); };
  }

  // Does `then` once, after the line the hook writes.
  static void once(std::function<void()>& hook, std::function<void()> then)
  {
    hook = [write = hook, then = std::move(then), done = false]() mutable
    {
      write();
      if (!std::exchange(done, true))
      {
        then();
      }
    };
  }

  void expectRefusals()
  {
    EXPECT_THROW(host.start(), std::logic_error);
    EXPECT_THROW(host.addStrategy(late), std::logic_error);
  }

  // The host runs once more and nothing of the runs before is left in it.
  void expectAWholeRun()
  {
    const size_t before = journal.lines().size();
    host.start();
    EXPECT_THROW(host.addStrategy(late), std::logic_error);
    // The strategies of a LiveEngine hear of it in any order.
    first.whenTrade = {};
    feedTrade(host);
    host.stop();
    const Lines all = journal.lines();
    EXPECT_EQ(Lines(all.begin() + static_cast<std::ptrdiff_t>(before), all.end()),
              (Lines{"executor start", "recorder start", "first start", "second start",
                     "second trade", "first stop", "second stop", "recorder stop",
                     "executor stop"}));
  }

  const Lines aRunWithoutTrades{"executor start", "recorder start", "first start",
                                "second start", "first stop", "second stop",
                                "recorder stop", "executor stop"};
  Journal journal;
  HookedStrategy first{1};
  HookedStrategy second{2};
  HookedStrategy late{3};
  Host host;
};

using Hosts = testing::Types<Runner, LiveEngine>;
TYPED_TEST_SUITE(LiveHostRuns, Hosts);

}  // namespace

TYPED_TEST(LiveHostRuns, AStartFromTheStopOfAStrategyIsRefused)
{
  this->once(this->first.whenStopped, [this]
             { this->expectRefusals(); });
  this->host.start();
  this->host.stop();
  EXPECT_EQ(this->journal.lines(), this->aRunWithoutTrades);
  this->expectAWholeRun();
}

TYPED_TEST(LiveHostRuns, AStartOfAnotherThreadDuringAStopIsRefused)
{
  HeldCall stopping;
  this->once(this->first.whenStopped, [&]
             { stopping.hold(); });
  this->host.start();
  auto stopped = std::async(std::launch::async, [this]
                            { this->host.stop(); });
  stopping.waitUntilEntered();
  this->host.stop();
  this->expectRefusals();
  stopping.release();
  stopped.get();
  EXPECT_EQ(this->journal.lines(), this->aRunWithoutTrades);
  this->expectAWholeRun();
}

// A strategy that finds at its start that it cannot run stops the host. The one
// after it is started and stopped like any other.
TYPED_TEST(LiveHostRuns, AStopFromTheStartOfAStrategyEndsTheRunOnceAllHaveStarted)
{
  this->once(this->first.whenStarted, [this]
             {
               this->host.stop();
               this->host.stop();
               this->expectRefusals(); });
  this->host.start();
  EXPECT_EQ(this->journal.lines(), this->aRunWithoutTrades);
  this->expectAWholeRun();
}

TYPED_TEST(LiveHostRuns, AStopOfAnotherThreadDuringAStartIsCarriedOutByTheStart)
{
  HeldCall starting;
  this->once(this->first.whenStarted, [&]
             { starting.hold(); });
  auto started = std::async(std::launch::async, [this]
                            { this->host.start(); });
  starting.waitUntilEntered();
  EXPECT_NO_THROW(this->host.start());
  EXPECT_THROW(this->host.addStrategy(this->late), std::logic_error);
  this->host.stop();
  this->expectRefusals();
  EXPECT_EQ(this->journal.lines(), (Lines{"executor start", "recorder start", "first start"}));
  starting.release();
  started.get();
  EXPECT_EQ(this->journal.lines(), this->aRunWithoutTrades);
  this->expectAWholeRun();
}

TYPED_TEST(LiveHostRuns, AStrategyThatThrowsInItsStartLeavesTheHostRunningUntilAStop)
{
  this->once(this->first.whenStarted, []
             { throw std::runtime_error("cannot start"); });
  EXPECT_THROW(this->host.start(), std::runtime_error);
  this->host.start();
  EXPECT_THROW(this->host.addStrategy(this->late), std::logic_error);
  EXPECT_EQ(this->journal.lines(), (Lines{"executor start", "recorder start", "first start"}));
  this->host.stop();
  this->expectAWholeRun();
}

TYPED_TEST(LiveHostRuns, AStopBeforeAStartThatThrowsIsCarriedOutToo)
{
  this->once(this->first.whenStarted, [this]
             {
               this->host.stop();
               throw std::runtime_error("cannot start"); });
  EXPECT_THROW(this->host.start(), std::runtime_error);
  EXPECT_EQ(this->journal.lines(),
            (Lines{"executor start", "recorder start", "first start", "first stop",
                   "second stop", "recorder stop", "executor stop"}));
  this->expectAWholeRun();
}

TYPED_TEST(LiveHostRuns, AStrategyThatThrowsInItsStopLeavesTheHostStopped)
{
  this->once(this->first.whenStopped, []
             { throw std::runtime_error("cannot stop"); });
  this->host.start();
  EXPECT_THROW(this->host.stop(), std::runtime_error);
  EXPECT_NO_THROW(this->host.addStrategy(this->late));
  EXPECT_NO_THROW(this->host.start());
  this->host.stop();
  EXPECT_EQ(this->journal.count("first start"), 2u);
  EXPECT_EQ(this->journal.count("first stop"), 2u);
  EXPECT_EQ(this->journal.count("executor start"), this->journal.count("executor stop"));
  this->expectAWholeRun();
}

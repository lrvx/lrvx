/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <future>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "lrvx/util/eventing/event_bus.h"
#include "support/captured_log.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace lrvx
{

struct HealthTestEvent
{
  using Listener = struct IHealthTestListener
  {
    virtual ~IHealthTestListener() = default;
    virtual void onEvent(const HealthTestEvent& e) = 0;
  };

  int value{0};
  uint64_t tickSequence{0};
};

template <>
struct EventDispatcher<HealthTestEvent>
{
  static void dispatch(const HealthTestEvent& event, HealthTestEvent::Listener& listener)
  {
    listener.onEvent(event);
  }
};

// Shows a reader that its slot was taken away: the destructor spoils the value
// and frees the cell, and the event written over it carries another value.
struct TrackedEvent
{
  using Listener = struct ITrackedListener
  {
    virtual ~ITrackedListener() = default;
    virtual void onEvent(const TrackedEvent& e) = 0;
    virtual void onBatchEnd() = 0;
  };

  explicit TrackedEvent(int v) : value(v), cell(new int(v)) { ++constructed; }
  TrackedEvent(const TrackedEvent& other) : TrackedEvent(other.value) {}
  TrackedEvent& operator=(const TrackedEvent&) = delete;
  ~TrackedEvent()
  {
    *static_cast<volatile int*>(&value) = -1;
    *static_cast<volatile int*>(cell) = -1;
    delete cell;
    ++destroyed;
  }

  int value;
  int* cell;
  uint64_t tickSequence{0};

  static inline std::atomic<int64_t> constructed{0};
  static inline std::atomic<int64_t> destroyed{0};
};

template <>
struct EventDispatcher<TrackedEvent>
{
  template <typename L>
  static void dispatch(const TrackedEvent& event, L& listener)
  {
    listener.onEvent(event);
  }
  template <typename L>
  static void endOfBatch(L& listener)
  {
    listener.onBatchEnd();
  }
};

}  // namespace lrvx

namespace
{

using namespace lrvx;

constexpr size_t kCapacity = 64;
using SmallBus = EventBus<HealthTestEvent, kCapacity, 4>;

class Counting : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent& e) override
  {
    ++count;
    lastValue = e.value;
  }
  std::atomic<int> count{0};
  std::atomic<int> lastValue{0};
};

class Blocking : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent&) override
  {
    ++entered;
    while (blocked.load())
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ++count;
  }
  std::atomic<int> entered{0};
  std::atomic<bool> blocked{true};
  std::atomic<int> count{0};
};

class ThrowingOnFirst : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent&) override
  {
    throw std::runtime_error("handler failure");
  }
};

struct CallbackRecord
{
  std::atomic<int> stalledEvents{0};
  std::atomic<int> deadEvents{0};
  std::atomic<int> healthyEvents{0};
};

void recordCallback(uint32_t, SmallBus::ConsumerHealth state, void* user)
{
  auto* rec = static_cast<CallbackRecord*>(user);
  switch (state)
  {
    case SmallBus::ConsumerHealth::STALLED:
      ++rec->stalledEvents;
      break;
    case SmallBus::ConsumerHealth::DEAD:
      ++rec->deadEvents;
      break;
    case SmallBus::ConsumerHealth::HEALTHY:
      ++rec->healthyEvents;
      break;
  }
}

class SlowEach : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent&) override
  {
    // Slow but always returns to the loop top -- drop-behind fires there.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ++count;
  }
  std::atomic<int> count{0};
};

TEST(EventBusHealth, DropBehindOptionalDoesNotStallPublisher)
{
  SmallBus bus;
  SmallBus::HealthConfig cfg;
  cfg.dropBehindOptional = true;
  cfg.dropBehindSlack = kCapacity / 2;
  bus.setHealthConfig(cfg);

  Counting fast;
  SlowEach slow;
  bus.subscribe(&fast, /*required=*/true);
  bus.subscribe(&slow, /*required=*/false);
  bus.start();

  // Flood far beyond capacity while the optional consumer is stuck in its
  // first event. Without drop-behind the publisher would freeze at the
  // reclaim fence once the ring wraps.
  constexpr int kEvents = int(kCapacity) * 8;
  for (int i = 0; i < kEvents; ++i)
  {
    HealthTestEvent ev;
    ev.value = i;
    ASSERT_GE(bus.publish(ev), 0) << "publisher stalled at event " << i;
  }

  // Fast required consumer sees everything.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (fast.count.load() < kEvents && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(fast.count.load(), kEvents);

  bus.stop();

  const auto stats = bus.stats();
  EXPECT_GT(stats.droppedBehind, 0u);
  EXPECT_EQ(stats.published, uint64_t(kEvents));
}

TEST(EventBusHealth, CheckHealthReportsStallAndRecovery)
{
  SmallBus bus;
  CallbackRecord rec;
  SmallBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(20);
  cfg.callback = &recordCallback;
  cfg.callbackUser = &rec;
  bus.setHealthConfig(cfg);

  Blocking blocking;
  bus.subscribe(&blocking, /*required=*/true);
  bus.start();

  HealthTestEvent ev;
  ev.value = 1;
  bus.publish(ev);
  ev.value = 2;
  bus.publish(ev);  // pending work behind the blocked consumer

  // Wait until the consumer is inside the handler, then let the stall age.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (blocking.entered.load() == 0 && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_GT(blocking.entered.load(), 0);

  bus.checkHealth();  // baseline sweep records lastSeen
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  const auto sweep = bus.checkHealth();
  EXPECT_EQ(sweep.stalled, 1u);
  EXPECT_EQ(rec.stalledEvents.load(), 1);

  // Recovery: unblock, wait for progress, next sweep reports healthy.
  blocking.blocked = false;
  while (blocking.count.load() < 2 && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const auto sweep2 = bus.checkHealth();
  EXPECT_EQ(sweep2.stalled, 0u);
  EXPECT_EQ(rec.healthyEvents.load(), 1);

  bus.stop();
}

TEST(EventBusHealth, ThrowingHandlerIsDetectedAsDead)
{
  SmallBus bus;
  CallbackRecord rec;
  SmallBus::HealthConfig cfg;
  cfg.callback = &recordCallback;
  cfg.callbackUser = &rec;
  bus.setHealthConfig(cfg);

  ThrowingOnFirst throwing;
  Counting healthy;
  bus.subscribe(&throwing, /*required=*/false);
  bus.subscribe(&healthy, /*required=*/true);
  bus.start();

  HealthTestEvent ev;
  ev.value = 7;
  bus.publish(ev);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  SmallBus::HealthSweep sweep{};
  while (std::chrono::steady_clock::now() < deadline)
  {
    sweep = bus.checkHealth();
    if (sweep.dead > 0)
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(sweep.dead, 1u);
  EXPECT_EQ(rec.deadEvents.load(), 1);

  // The rest of the bus keeps working.
  ev.value = 8;
  bus.publish(ev);
  while (healthy.count.load() < 2 && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(healthy.count.load(), 2);

  bus.stop();
}

TEST(EventBusHealth, DeadRequiredConsumerStopsBusUnderStopPolicy)
{
  SmallBus bus;
  SmallBus::HealthConfig cfg;
  cfg.deadPolicy = SmallBus::DeadConsumerPolicy::STOP_BUS;
  bus.setHealthConfig(cfg);

  ThrowingOnFirst throwing;
  bus.subscribe(&throwing, /*required=*/true);
  bus.start();

  HealthTestEvent ev;
  ev.value = 1;
  bus.publish(ev);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool stopped = false;
  while (std::chrono::steady_clock::now() < deadline)
  {
    bus.checkHealth();
    HealthTestEvent probe;
    probe.value = 2;
    if (bus.publish(probe) < 0)
    {
      stopped = true;  // publish on a stopped bus returns -1
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_TRUE(stopped);
}

TEST(EventBusHealth, MonitorThreadSweepsAutomatically)
{
  SmallBus bus;
  CallbackRecord rec;
  SmallBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(10);
  cfg.enableMonitorThread = true;
  cfg.callback = &recordCallback;
  cfg.callbackUser = &rec;
  bus.setHealthConfig(cfg);

  Blocking blocking;
  bus.subscribe(&blocking, /*required=*/true);
  bus.start();

  HealthTestEvent ev;
  ev.value = 1;
  bus.publish(ev);
  ev.value = 2;
  bus.publish(ev);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (rec.stalledEvents.load() == 0 && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_GT(rec.stalledEvents.load(), 0);

  blocking.blocked = false;
  bus.stop();
}

// Regression: STOP_BUS tripped from the monitor thread used to call stop(),
// which reset (joined) the monitor thread from within its own body -> self-join
// -> std::terminate. This must complete without crashing.
TEST(EventBusHealth, StopBusFromMonitorThreadDoesNotSelfJoin)
{
  SmallBus bus;
  SmallBus::HealthConfig cfg;
  cfg.deadPolicy = SmallBus::DeadConsumerPolicy::STOP_BUS;
  cfg.stallThreshold = std::chrono::milliseconds(10);
  cfg.enableMonitorThread = true;
  bus.setHealthConfig(cfg);

  ThrowingOnFirst throwing;
  bus.subscribe(&throwing, /*required=*/true);
  bus.start();

  HealthTestEvent ev;
  ev.value = 1;
  bus.publish(ev);

  // The monitor thread detects the dead consumer and stops the bus on its own.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool stopped = false;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (bus.publish(ev) < 0)
    {
      stopped = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_TRUE(stopped);

  // Level-triggered query works after the bus stopped itself.
  EXPECT_EQ(bus.consumerHealth(0), SmallBus::ConsumerHealth::DEAD);
  EXPECT_EQ(bus.healthSnapshot().dead, 1u);

  bus.stop();  // idempotent; must not double-join or crash
}

// ---------------------------------------------------------------------------
// The monitor thread's period.
//
// It is stallThreshold / 2 in integer milliseconds, so any threshold below
// 2 ms truncates to zero and the monitor calls checkHealth() -- an
// O(consumers) scan over atomics -- as fast as the core will let it. 1 ms is
// where the arithmetic first collapses, and a plausible setting for a bus on
// which a millisecond of stall matters.

// Process CPU time so far, in milliseconds. A thread that sleeps out a window
// costs none of it; a thread that spins through it costs the whole window.
// std::clock() is CPU time on POSIX but wall time on Windows, where a sleeping
// process would be charged the whole window; the kernel's own per-process
// counters answer the question there.
double processCpuMillis()
{
#if defined(_WIN32)
  FILETIME creation{}, exitTime{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user))
  {
    return 0.0;
  }
  const auto toTicks = [](const FILETIME& ft)
  {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  };
  // FILETIME counts 100 ns units.
  return static_cast<double>(toTicks(kernel) + toTicks(user)) / 10000.0;
#else
  return 1000.0 * static_cast<double>(std::clock()) / static_cast<double>(CLOCKS_PER_SEC);
#endif
}

// Nothing is published in these two, and the consumer parks rather than
// spinning, so the only thread that can burn CPU is the monitor.
constexpr auto kCpuWindow = std::chrono::milliseconds(300);
constexpr double kIdleBudgetMillis = 60.0;

TEST(EventBusMonitor, AMillisecondStallThresholdDoesNotSpinTheMonitorThread)
{
  SmallBus bus;
  SmallBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(1);
  cfg.enableMonitorThread = true;
  bus.setHealthConfig(cfg);

  Counting listener;
  ASSERT_TRUE(bus.subscribe(&listener, /*required=*/true, SmallBus::WaitMode::PARKED));
  bus.start();

  const double before = processCpuMillis();
  std::this_thread::sleep_for(kCpuWindow);
  const double spent = processCpuMillis() - before;
  bus.stop();

  EXPECT_LT(spent, kIdleBudgetMillis)
      << "an idle bus burned " << spent << " ms of CPU over a " << kCpuWindow.count()
      << " ms window: the monitor period truncated to a zero sleep";
}

// Control: the same bus with the default threshold, where the halving does not
// truncate. Idle costs nothing, today and after.
TEST(EventBusMonitor, ADefaultStallThresholdLeavesTheMonitorThreadIdle)
{
  SmallBus bus;
  SmallBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(100);
  cfg.enableMonitorThread = true;
  bus.setHealthConfig(cfg);

  Counting listener;
  ASSERT_TRUE(bus.subscribe(&listener, /*required=*/true, SmallBus::WaitMode::PARKED));
  bus.start();

  const double before = processCpuMillis();
  std::this_thread::sleep_for(kCpuWindow);
  const double spent = processCpuMillis() - before;
  bus.stop();

  EXPECT_LT(spent, kIdleBudgetMillis)
      << "an idle bus burned " << spent << " ms of CPU over a " << kCpuWindow.count()
      << " ms window";
}

// The same floor stated directly, value by value, so the fix is a rule rather
// than a number that happens to keep one measurement under a budget. Both
// halves are pinned: the floor, which is what a 1 ms threshold needs, and the
// halving, which is what everything above it needs. A floor set one
// millisecond too high would sleep through half the stall it was configured to
// notice, and reads as "a floor" just as well.
TEST(EventBusMonitor, TheMonitorPeriodIsHalfTheThresholdWithAFloor)
{
  using Ms = std::chrono::milliseconds;
  const auto periodMs = [](int64_t threshold)
  { return SmallBus::monitorPeriod(Ms(threshold)).count(); };

  EXPECT_EQ(periodMs(0), 1) << "a zero threshold must still not mean a zero sleep";
  EXPECT_EQ(periodMs(1), 1) << "the floor, which is the whole point of it";
  EXPECT_EQ(periodMs(2), 1);
  EXPECT_EQ(periodMs(3), 1);
  EXPECT_EQ(periodMs(4), 2) << "above the floor the period is the halving again";
  EXPECT_EQ(periodMs(10), 5);
  EXPECT_EQ(periodMs(100), 50);
  EXPECT_EQ(periodMs(101), 50) << "integer milliseconds, rounded down";
}

// ---------------------------------------------------------------------------
// consumerHealth() and healthSnapshot() are advertised as readable at any
// time, and read the bytes the monitor thread writes: _healthBook is plain
// memory, documented as "touched only by the single health-checker thread".
//
// In a plain build these two only have to hold their invariants; under
// ThreadSanitizer they are the reproduction -- but only while the monitor is
// actually writing, which it does on a state transition and never otherwise.
// Hence the consumer held and released on a schedule below, and the
// transition count asserted at the end: a run with no transitions proves
// nothing and looks exactly like a pass.

// Held and released by the test, so the health checker flips the consumer
// between STALLED and HEALTHY on a schedule instead of by luck. A consumer
// publishes its progress once per consume run, so a listener that is merely
// slow inside a long run looks like one uninterrupted stall and the monitor
// writes a state twice in a whole test; being held inside one event and then
// let go is what produces transitions at a known rate.
class Held : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent&) override
  {
    while (hold.load(std::memory_order_acquire))
    {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    count.fetch_add(1, std::memory_order_relaxed);
  }
  std::atomic<bool> hold{false};
  std::atomic<int> count{0};
};

TEST(EventBusHealth, HealthIsReadableWhileTheMonitorWritesIt)
{
  SmallBus bus;
  CallbackRecord transitions;
  SmallBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(4);
  cfg.enableMonitorThread = true;
  cfg.callback = &recordCallback;
  cfg.callbackUser = &transitions;
  bus.setHealthConfig(cfg);

  Held held;
  ASSERT_TRUE(bus.subscribe(&held));
  bus.start();

  std::atomic<bool> run{true};
  std::atomic<uint64_t> reads{0};

  // Ten milliseconds held, ten milliseconds free, against a four millisecond
  // stall threshold: a STALLED and a HEALTHY write every twenty milliseconds.
  std::thread toggler(
      [&held, &run]
      {
        while (run.load(std::memory_order_acquire))
        {
          held.hold.store(true, std::memory_order_release);
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          held.hold.store(false, std::memory_order_release);
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      });

  std::thread publisher(
      [&bus, &run]
      {
        HealthTestEvent ev;
        int i = 0;
        while (run.load(std::memory_order_acquire))
        {
          ev.value = ++i;
          if (bus.publish(ev) < 0)
          {
            break;
          }
        }
      });

  std::thread supervisor(
      [&bus, &run, &reads]
      {
        while (run.load(std::memory_order_acquire))
        {
          // A compiler barrier, nothing more: no instruction is emitted and
          // no thread is synchronised with. It is here because the fields
          // behind consumerHealth() are plain memory, which the optimiser is
          // entitled to read once and keep in a register for the rest of the
          // loop -- and a supervisor that polls health has to read it every
          // time, which is the same reason those fields need to be atomic.
          std::atomic_signal_fence(std::memory_order_acq_rel);
          for (uint32_t i = 0; i < bus.consumerCount(); ++i)
          {
            const auto state = bus.consumerHealth(i);
            EXPECT_TRUE(state == SmallBus::ConsumerHealth::HEALTHY ||
                        state == SmallBus::ConsumerHealth::STALLED ||
                        state == SmallBus::ConsumerHealth::DEAD);
          }
          const auto sweep = bus.healthSnapshot();
          EXPECT_LE(sweep.stalled + sweep.dead, bus.consumerCount());
          reads.fetch_add(1, std::memory_order_relaxed);
          // Paced deliberately. A supervisor polling health in a tight loop
          // hides the very race this test is here for: the race detector
          // folds a run of identical reads from one thread into a single
          // shadow entry, and a monitor write landing in the middle of that
          // run has nothing left to conflict with. Half a millisecond between
          // reads is also what a supervisor actually does.
          std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
      });

  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  run.store(false, std::memory_order_release);
  held.hold.store(false, std::memory_order_release);
  toggler.join();
  publisher.join();
  supervisor.join();
  bus.stop();

  EXPECT_GT(reads.load(std::memory_order_relaxed), 0u);
  EXPECT_EQ(bus.healthSnapshot().dead, 0u);
  EXPECT_GT(transitions.stalledEvents.load() + transitions.healthyEvents.load(), 0)
      << "the monitor never wrote a state, so nothing was read against a write";
}

// A state on its own does not tell a supervisor whether a consumer is making
// progress; the sequence and the instant it last moved do, and checkHealth()
// writes those two together. A reader has to get them from the same update:
// lastChange moves only when lastSeen moves, so a report where one advanced
// without the other is a torn read.
// needs: struct ConsumerHealthReport { ConsumerHealth state; int64_t lastSeen;
//        std::chrono::steady_clock::time_point lastChange; };
//        ConsumerHealthReport consumerHealthReport(uint32_t consumerIndex) const
TEST(EventBusHealth, AConsumerHealthReportCarriesOneUpdate)
{
  const auto check = [](auto& bus)
  {
    if constexpr (requires { bus.consumerHealthReport(uint32_t{0}); })
    {
      std::atomic<bool> run{true};
      std::thread publisher(
          [&bus, &run]
          {
            HealthTestEvent ev;
            int i = 0;
            while (run.load(std::memory_order_acquire))
            {
              ev.value = ++i;
              if (bus.publish(ev) < 0)
              {
                break;
              }
            }
          });

      auto previous = bus.consumerHealthReport(0);
      uint64_t moves = 0;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
      while (std::chrono::steady_clock::now() < deadline)
      {
        const auto current = bus.consumerHealthReport(0);
        EXPECT_GE(current.lastSeen, previous.lastSeen) << "lastSeen went backwards";
        EXPECT_GE(current.lastChange, previous.lastChange) << "lastChange went backwards";
        const bool seenMoved = current.lastSeen != previous.lastSeen;
        const bool changeMoved = current.lastChange != previous.lastChange;
        EXPECT_EQ(seenMoved, changeMoved)
            << "the sequence and the instant it moved came from different updates";
        moves += seenMoved ? 1 : 0;
        previous = current;
      }

      run.store(false, std::memory_order_release);
      publisher.join();
      bus.stop();
      EXPECT_GT(moves, 0u) << "the consumer never progressed; nothing was observed";
    }
    else
    {
      FAIL() << "needs: ConsumerHealthReport consumerHealthReport(uint32_t) const, "
                "carrying state, lastSeen and lastChange from one update";
    }
  };

  SmallBus bus;
  SmallBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(5);
  cfg.enableMonitorThread = true;
  bus.setHealthConfig(cfg);
  Counting listener;
  ASSERT_TRUE(bus.subscribe(&listener));
  bus.start();
  check(bus);
}

// What the state in a report is worth is what the pair next to it says. A
// consumer the sweep called STALLED had not moved for at least the stall
// threshold when the sweep looked at it, and the instant it last moved is in
// the same report -- so a report that says STALLED next to an instant that has
// only just passed is two different updates read as one.
TEST(EventBusHealth, AStalledReportIsAtLeastTheStallThresholdOld)
{
  constexpr auto kThreshold = std::chrono::milliseconds(4);
  constexpr auto kHold = std::chrono::milliseconds(6);
  constexpr auto kWindow = std::chrono::milliseconds(3500);
  constexpr int kReaders = 6;

  SmallBus bus;
  SmallBus::HealthConfig cfg;
  cfg.stallThreshold = kThreshold;
  cfg.enableMonitorThread = true;
  bus.setHealthConfig(cfg);

  Held held;
  ASSERT_TRUE(bus.subscribe(&held));
  bus.start();

  std::atomic<bool> run{true};

  // Held and released on a schedule, so the sweep writes a state -- both ways
  // round, and the way back carries a fresh pair -- often enough for a reader
  // to be halfway through a report while it does. The readers are several for
  // the same reason: the seam between the state and the version it is checked
  // against is a couple of instructions wide, and the only way at it from
  // outside is to have more than one thread standing in it.
  std::thread toggler(
      [&held, &run, kHold]
      {
        while (run.load(std::memory_order_acquire))
        {
          held.hold.store(true, std::memory_order_release);
          std::this_thread::sleep_for(kHold);
          held.hold.store(false, std::memory_order_release);
          std::this_thread::sleep_for(kHold);
        }
      });

  std::thread publisher(
      [&bus, &run]
      {
        HealthTestEvent ev;
        int i = 0;
        while (run.load(std::memory_order_acquire))
        {
          ev.value = ++i;
          if (bus.publish(ev) < 0)
          {
            break;
          }
        }
      });

  std::atomic<uint64_t> stalledSeen{0};
  std::atomic<uint64_t> tooYoung{0};
  std::atomic<int64_t> youngestUs{0};

  std::vector<std::thread> readers;
  for (int r = 0; r < kReaders; ++r)
  {
    readers.emplace_back(
        [&bus, &stalledSeen, &tooYoung, &youngestUs, kWindow, kThreshold]
        {
          const auto until = std::chrono::steady_clock::now() + kWindow;
          while (std::chrono::steady_clock::now() < until)
          {
            const auto report = bus.consumerHealthReport(0);
            const auto now = std::chrono::steady_clock::now();
            if (report.state != SmallBus::ConsumerHealth::STALLED)
            {
              continue;
            }
            stalledSeen.fetch_add(1, std::memory_order_relaxed);
            const auto age = now - report.lastChange;
            if (age >= kThreshold)
            {
              continue;
            }
            const auto us =
                std::chrono::duration_cast<std::chrono::microseconds>(age).count();
            if (tooYoung.fetch_add(1, std::memory_order_relaxed) == 0)
            {
              youngestUs.store(us, std::memory_order_relaxed);
            }
          }
        });
  }

  for (auto& r : readers)
  {
    r.join();
  }
  run.store(false, std::memory_order_release);
  held.hold.store(false, std::memory_order_release);
  toggler.join();
  publisher.join();
  bus.stop();

  EXPECT_GT(stalledSeen.load(std::memory_order_relaxed), 0u)
      << "no report ever said STALLED; nothing was checked";
  EXPECT_EQ(tooYoung.load(std::memory_order_relaxed), 0u)
      << tooYoung.load(std::memory_order_relaxed) << " reports said STALLED next to a "
      << "lastChange " << youngestUs.load(std::memory_order_relaxed)
      << " us old, younger than the " << kThreshold.count()
      << " ms it takes to be called stalled: the state and the pair came from "
         "different updates";
}

// ---------------------------------------------------------------------------
// A consumer whose handler threw is out of service. An optional one then holds
// nobody, a required one holds the bus, and one that is still inside its
// handler is not out of service yet.

using TrackedBus = EventBus<TrackedEvent, kCapacity, 4>;
using test_support::CapturedLog;

constexpr int kRing = int(kCapacity);
constexpr int kManyLaps = kRing * 10;
constexpr int kBatch = kRing / 4;
constexpr auto kDeadline = std::chrono::seconds(10);
constexpr auto kStandsStill = std::chrono::milliseconds(20);
// A test that repeats a race stops here if the machine is too slow for all of
// its runs.
constexpr auto kLongEnough = std::chrono::seconds(4);

// Takes `time`. sleep_for() ends on a tick of the system clock, every 15.6 ms
// on Windows, so a test that slept for each event would take minutes there.
void linger(std::chrono::microseconds time)
{
  const auto until = std::chrono::steady_clock::now() + time;
  while (std::chrono::steady_clock::now() < until)
  {
    std::this_thread::yield();
  }
}

template <typename Condition>
bool reached(Condition condition)
{
  const auto began = std::chrono::steady_clock::now();
  while (!condition())
  {
    const auto waited = std::chrono::steady_clock::now() - began;
    if (waited >= kDeadline)
    {
      return condition();
    }
    if (waited < std::chrono::milliseconds(2))
    {
      std::this_thread::yield();
    }
    else
    {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
  }
  return true;
}

// Ends the process, and says where the test stood, if a stop() or a join() in
// it never returns. A test of many runs reports each step with at(): it may
// take long, but no step may.
class HangGuard
{
 public:
  // `state` is called while the test stands still, so what it reads has to be
  // atomic and to outlive the guard.
  explicit HangGuard(std::function<std::string()> state = {})
      : _state(std::move(state)), _watch([this, over = _over.get_future()]
                                         { watch(over); })
  {
  }
  ~HangGuard()
  {
    _over.set_value();
    _watch.join();
  }
  HangGuard(const HangGuard&) = delete;
  HangGuard& operator=(const HangGuard&) = delete;

  void at(int run, const char* phase)
  {
    _run = run;
    _phase = phase;
    ++_steps;
  }

 private:
  void watch(const std::future<void>& over)
  {
    uint64_t seen = 0;
    auto since = std::chrono::steady_clock::now();
    while (over.wait_for(kDeadline / 10) == std::future_status::timeout)
    {
      const auto now = std::chrono::steady_clock::now();
      if (const uint64_t steps = _steps; steps != seen)
      {
        seen = steps;
        since = now;
      }
      else if (now - since >= 3 * kDeadline)
      {
        const std::string state = _state ? _state() : std::string();
        std::fprintf(stderr, "the test hangs in run %d, %s. %s\n", _run.load(), _phase.load(),
                     state.c_str());
        std::abort();
      }
    }
  }

  std::function<std::string()> _state;
  std::atomic<int> _run{0};
  std::atomic<const char*> _phase{"in stop() or join()"};
  std::atomic<uint64_t> _steps{0};
  std::promise<void> _over;
  std::thread _watch;
};

// What the listener does, by sequence: in the handler of that event, or at the
// end of the batch the event is in. Changed only while the bus is stopped.
struct Plan
{
  int holdAt{-1};
  int dieAt{-1};
  int holdBatchAt{-1};
  int batchDiesAt{-1};
  bool throwsInt{false};
  std::chrono::microseconds pace{0};
};

constexpr const char* kWhat = "ladder rung missing";
constexpr const char* kBatchWhat = "ledger page torn";

class Probe final : public TrackedEvent::Listener
{
 public:
  void arm(const Plan& plan)
  {
    _plan = plan;
    _expected = 0;
    _batch.clear();
    _threw = false;
    _batchThrew = false;
    received = 0;
    committed = 0;
    batchEnds = 0;
    misplaced = 0;
    damaged = 0;
    uncalledFor = 0;
    holding = false;
    released = false;
    holdingBatch = false;
    batchReleased = false;
  }

  void subscribedTo(const TrackedBus& bus, uint32_t index)
  {
    _bus = &bus;
    _index = index;
  }

  void onEvent(const TrackedEvent& e) override
  {
    const int value = e.value;
    const int* const cell = e.cell;
    const uint64_t seq = e.tickSequence;
    const auto check = [&]
    {
      if (*cell != value || e.value != value || e.tickSequence != seq)
      {
        ++damaged;
      }
    };

    check();
    if (_threw)
    {
      ++uncalledFor;
    }
    if (seq != _expected)
    {
      ++misplaced;
    }
    _expected = seq + 1;

    if (int(seq) == _plan.holdAt)
    {
      holding = true;
      while (!released)
      {
        check();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
      check();
    }
    if (_plan.pace.count() != 0)
    {
      linger(_plan.pace);
      check();
    }
    if (int(seq) == _plan.dieAt)
    {
      fail(kWhat);
    }
    _batch.push_back({&e, value, int(seq)});
    ++received;
  }

  void onBatchEnd() override
  {
    ++batchEnds;
    if (_batch.empty() || _batchThrew || (_bus != nullptr && _bus->consumerFailed(_index)))
    {
      ++uncalledFor;
      return;
    }
    if (inBatch(_plan.holdBatchAt))
    {
      holdingBatch = true;
      while (!batchReleased && _bus->running())
      {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
      damaged += uncommittedAreWhole() ? 0 : 1;
    }
    if (inBatch(_plan.batchDiesAt))
    {
      _batchThrew = true;
      fail(kBatchWhat);
    }
    committed += int(_batch.size());
    _batch.clear();
  }

  // Every event so far came in order and stayed whole while it was read, every
  // batch end had events to commit, and nothing came after an exception but
  // the batch end for the events before it.
  bool clean() const { return misplaced == 0 && damaged == 0 && uncalledFor == 0; }

  // For a listener that is inside a batch end or out of service.
  bool uncommittedAreWhole() const
  {
    return std::all_of(_batch.begin(), _batch.end(),
                       [](const Handed& h)
                       { return h.event->value == h.value && *h.event->cell == h.value; });
  }

  std::atomic<int> received{0};
  std::atomic<int> committed{0};
  std::atomic<int> batchEnds{0};
  std::atomic<int> uncalledFor{0};
  std::atomic<int> misplaced{0};
  std::atomic<int> damaged{0};
  std::atomic<bool> holding{false};
  std::atomic<bool> released{false};
  std::atomic<bool> holdingBatch{false};
  std::atomic<bool> batchReleased{false};

 private:
  struct Handed
  {
    const TrackedEvent* event;
    int value;
    int seq;
  };

  bool inBatch(int seq) const { return _batch.front().seq <= seq && seq <= _batch.back().seq; }

  [[noreturn]] void fail(const char* what)
  {
    _threw = true;
    if (_plan.throwsInt)
    {
      throw 42;
    }
    throw std::runtime_error(what);
  }

  Plan _plan;
  uint64_t _expected{0};
  std::vector<Handed> _batch;
  bool _threw{false};
  bool _batchThrew{false};
  const TrackedBus* _bus{nullptr};
  uint32_t _index{0};
};

enum class Send
{
  PUBLISH,
  TRY_PUBLISH,
  PUBLISH_BATCH
};

enum class Drive
{
  OWN_THREAD,
  POLL,
  DRAIN,
  ONLY_STOP  // nobody steps the consumers, stop() drains them
};

struct Setup
{
  const char* name{"Publish"};
  Send send{Send::PUBLISH};
  Drive drive{Drive::OWN_THREAD};
  bool isStatic{false};
  ConsumerWaitMode wait{ConsumerWaitMode::ACTIVE};
  bool drainsOnStop{false};
};

void PrintTo(const Setup& setup, std::ostream* os) { *os << setup.name; }

// A bus, its consumers, whoever drives them, and one publisher on a thread of
// its own. stop() releases all of them; if the bus does not come back from its
// own stop(), they are left behind instead of hanging the test.
class Rig
{
 public:
  explicit Rig(const Setup& setup = {}) : _s(new State{.setup = setup})
  {
    _s->bus.setOwnConsumerThreads(setup.drive == Drive::OWN_THREAD);
    if (setup.drainsOnStop)
    {
      _s->bus.enableDrainOnStop();
    }
  }
  ~Rig()
  {
    if (stop())
    {
      delete _s;
    }
  }
  Rig(const Rig&) = delete;
  Rig& operator=(const Rig&) = delete;

  TrackedBus& bus() { return _s->bus; }
  Probe& probe(uint32_t i) { return _s->probes[i]; }

  Probe& required(const Plan& plan = {}) { return add(true, plan); }
  Probe& optional(const Plan& plan = {}) { return add(false, plan); }

  void start()
  {
    _s->stopped = false;
    _s->driving = true;
    _s->bus.start();
    const bool driven = _s->setup.drive == Drive::POLL || _s->setup.drive == Drive::DRAIN;
    for (uint32_t i = 0; driven && i < _s->bus.consumerCount(); ++i)
    {
      _s->drivers.emplace_back([s = _s, i]
                               { s->driveConsumer(i); });
    }
  }

  // Publishes `count` events and flushes, in the publisher's thread.
  void publish(int count)
  {
    if (_s->publisher.joinable())
    {
      _s->publisher.join();
    }
    _s->accepted = 0;
    _s->finished = false;
    _s->publisher = std::thread([s = _s, count]
                                { s->publishAndFlush(count); });
  }

  int accepted() const { return _s->accepted; }
  bool finished() const { return _s->finished; }

  testing::AssertionResult allPublished() const
  {
    if (reached([this]
                { return finished(); }))
    {
      return testing::AssertionSuccess();
    }
    return testing::AssertionFailure() << "the publisher is stuck after " << accepted() << " events";
  }

  testing::AssertionResult heldAfter(int count) const
  {
    if (!reached([&]
                 { return accepted() >= count; }))
    {
      return testing::AssertionFailure() << "only " << accepted() << " events were accepted";
    }
    std::this_thread::sleep_for(kStandsStill);
    if (accepted() != count || finished())
    {
      return testing::AssertionFailure() << "the publisher went on to " << accepted() << " events";
    }
    return testing::AssertionSuccess();
  }

  testing::AssertionResult dies(uint32_t i) const
  {
    if (reached([&]
                { return _s->bus.consumerFailed(i); }))
    {
      return testing::AssertionSuccess();
    }
    return testing::AssertionFailure() << "consumer " << i << " is still in service";
  }

  testing::AssertionResult stop()
  {
    if (_s->stopped)
    {
      return testing::AssertionSuccess();
    }
    if (_abandoned)
    {
      return testing::AssertionFailure() << "the bus did not stop";
    }
    for (auto& probe : _s->probes)
    {
      probe.released = true;
    }
    std::thread stopper([s = _s]
                        { s->shutDown(); });
    if (!reached([this]
                 { return _s->stopped.load(); }))
    {
      _abandoned = true;
      stopper.detach();
      ADD_FAILURE() << "stop() did not return";
      return testing::AssertionFailure() << "the bus did not stop";
    }
    stopper.join();
    return testing::AssertionSuccess();
  }

 private:
  struct State
  {
    Setup setup;
    std::array<Probe, 4> probes{};
    TrackedBus bus{};
    std::vector<std::thread> drivers{};
    std::thread publisher{};
    std::atomic<bool> driving{false};
    std::atomic<bool> stopped{true};
    std::atomic<bool> finished{false};
    std::atomic<int> accepted{0};

    void driveConsumer(uint32_t i)
    {
      while (driving)
      {
        if (setup.drive == Drive::DRAIN)
        {
          bus.drainConsumer(i);
        }
        else if (bus.pollConsumer(i))
        {
          continue;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(20));
      }
    }

    bool send(int first, int count)
    {
      switch (setup.send)
      {
        case Send::PUBLISH:
          return bus.publish(TrackedEvent(first)) >= 0;
        case Send::TRY_PUBLISH:
          return bus.tryPublish(TrackedEvent(first), 2 * kDeadline).first ==
                 TrackedBus::PublishResult::SUCCESS;
        case Send::PUBLISH_BATCH:
          break;
      }
      std::vector<TrackedEvent> batch;
      batch.reserve(size_t(count));
      for (int i = 0; i < count; ++i)
      {
        batch.emplace_back(first + i);
      }
      return bus.publishBatch(batch.data(), batch.size()) >= 0;
    }

    void publishAndFlush(int count)
    {
      const int step = setup.send == Send::PUBLISH_BATCH ? kBatch : 1;
      for (int i = 0; i < count; i += step)
      {
        if (!send(i, std::min(step, count - i)))
        {
          return;
        }
        accepted += std::min(step, count - i);
      }
      bus.flush();
      finished = true;
    }

    void shutDown()
    {
      driving = false;
      for (auto& driver : drivers)
      {
        driver.join();
      }
      drivers.clear();
      bus.stop();
      if (publisher.joinable())
      {
        publisher.join();
      }
      stopped = true;
    }
  };

  Probe& add(bool isRequired, const Plan& plan)
  {
    const uint32_t index = _s->bus.consumerCount();
    Probe& added = _s->probes[index];
    added.arm(plan);
    added.subscribedTo(_s->bus, index);
    const bool subscribed = _s->setup.isStatic
                                ? _s->bus.subscribeStatic(&added, isRequired, _s->setup.wait)
                                : _s->bus.subscribe(&added, isRequired, _s->setup.wait);
    EXPECT_TRUE(subscribed);
    return added;
  }

  State* _s;
  bool _abandoned{false};
};

class EventBusOutOfService : public testing::Test
{
 protected:
  void SetUp() override
  {
    TrackedEvent::constructed = 0;
    TrackedEvent::destroyed = 0;
  }
  void TearDown() override
  {
    EXPECT_EQ(TrackedEvent::constructed.load(), TrackedEvent::destroyed.load());
  }
};

class EventBusOutOfServiceEachWay : public EventBusOutOfService,
                                    public testing::WithParamInterface<Setup>
{
};

INSTANTIATE_TEST_SUITE_P(
    Ways, EventBusOutOfServiceEachWay,
    testing::Values(Setup{.name = "Publish"},
                    Setup{.name = "TryPublish", .send = Send::TRY_PUBLISH},
                    Setup{.name = "PublishBatch", .send = Send::PUBLISH_BATCH},
                    Setup{.name = "StaticListener", .isStatic = true},
                    Setup{.name = "Polled", .drive = Drive::POLL},
                    Setup{.name = "Drained", .drive = Drive::DRAIN},
                    Setup{.name = "Parked", .wait = ConsumerWaitMode::PARKED}),
    [](const auto& way)
    { return std::string(way.param.name); });

TEST_P(EventBusOutOfServiceEachWay, ADeadOptionalConsumerHoldsNobody)
{
  for (const int dieAt : {0, kRing / 2, kRing + 5})
  {
    SCOPED_TRACE(dieAt);
    Rig rig(GetParam());
    const Probe& alive = rig.required();
    const Probe& dead = rig.optional({.dieAt = dieAt});
    rig.start();

    rig.publish(kManyLaps);
    ASSERT_TRUE(rig.allPublished());
    EXPECT_EQ(alive.received, kManyLaps) << "flush() returned early";
    EXPECT_TRUE(alive.clean());
    EXPECT_TRUE(rig.bus().consumerFailed(1));
    EXPECT_EQ(dead.received, dieAt);
    EXPECT_EQ(dead.committed, dieAt);
    EXPECT_TRUE(dead.clean());
    ASSERT_TRUE(rig.stop());
  }
}

TEST_P(EventBusOutOfServiceEachWay, AConsumerInsideTheHandlerThatWillThrowHoldsThePublisher)
{
  Rig rig(GetParam());
  rig.required();
  const Probe& dying = rig.optional({.holdAt = 0, .dieAt = 0});
  rig.start();

  rig.publish(kManyLaps);
  EXPECT_TRUE(rig.heldAfter(kRing));
  EXPECT_TRUE(dying.holding);
  EXPECT_FALSE(rig.bus().consumerFailed(1));
  ASSERT_TRUE(rig.stop());
  EXPECT_EQ(dying.damaged, 0) << "the event was overwritten under the handler";
}

TEST_P(EventBusOutOfServiceEachWay, AWaitingPublisherGoesOnWhenTheConsumerDies)
{
  Rig rig(GetParam());
  const Probe& alive = rig.required();
  Probe& dying = rig.optional({.holdAt = 0, .dieAt = 0});
  rig.start();

  rig.publish(kManyLaps);
  ASSERT_TRUE(rig.heldAfter(kRing));
  dying.released = true;
  EXPECT_TRUE(rig.allPublished());
  EXPECT_EQ(alive.received, kManyLaps);
  EXPECT_TRUE(alive.clean());
  EXPECT_TRUE(dying.clean());
}

TEST_P(EventBusOutOfServiceEachWay, PublishingGoesOnWithEveryConsumerDead)
{
  Rig rig(GetParam());
  rig.optional({.dieAt = 20});
  rig.optional({.dieAt = 0});
  rig.optional({.dieAt = kRing + 5});
  rig.start();

  rig.publish(kManyLaps);
  ASSERT_TRUE(rig.allPublished());
  for (uint32_t i = 0; i < 3; ++i)
  {
    EXPECT_TRUE(rig.dies(i));
    EXPECT_TRUE(rig.probe(i).clean());
  }
  rig.publish(kManyLaps);
  EXPECT_TRUE(rig.allPublished());
  EXPECT_EQ(rig.bus().stats().published, uint64_t(2 * kManyLaps));
}

TEST_P(EventBusOutOfServiceEachWay, ALiveOptionalConsumerHoldsThePublisherBesideADeadOne)
{
  for (const uint32_t deadIndex : {0u, 1u})
  {
    SCOPED_TRACE(deadIndex);
    const Plan dies{.dieAt = 0};
    const Plan holds{.holdAt = 0};
    Rig rig(GetParam());
    rig.optional(deadIndex == 0 ? dies : holds);
    rig.optional(deadIndex == 0 ? holds : dies);
    const Probe& alive = rig.probe(1 - deadIndex);
    rig.start();

    rig.publish(kManyLaps);
    EXPECT_TRUE(rig.dies(deadIndex));
    EXPECT_TRUE(rig.heldAfter(kRing));
    EXPECT_TRUE(alive.holding);
    ASSERT_TRUE(rig.stop());
    EXPECT_TRUE(alive.clean());
  }
}

TEST_P(EventBusOutOfServiceEachWay, ASlowOptionalConsumerMissesNothingBesideADeadOne)
{
  constexpr int kEvents = kRing * 4;
  for (const uint32_t deadIndex : {0u, 1u})
  {
    SCOPED_TRACE(deadIndex);
    const Plan dies{.dieAt = 0};
    const Plan slow{.pace = std::chrono::microseconds(20)};
    Rig rig(GetParam());
    rig.optional(deadIndex == 0 ? dies : slow);
    rig.optional(deadIndex == 0 ? slow : dies);
    const Probe& alive = rig.probe(1 - deadIndex);
    rig.start();

    rig.publish(kEvents);
    ASSERT_TRUE(rig.allPublished());
    EXPECT_TRUE(reached([&]
                        { return alive.received >= kEvents; }))
        << alive.received;
    EXPECT_TRUE(alive.clean());
  }
}

TEST_P(EventBusOutOfServiceEachWay, ADeadRequiredConsumerHoldsTheBus)
{
  Rig rig(GetParam());
  const Probe& alive = rig.required();
  rig.required({.dieAt = 0});
  rig.optional({.dieAt = 0});
  rig.start();

  rig.publish(kManyLaps);
  EXPECT_TRUE(rig.dies(1));
  EXPECT_TRUE(rig.dies(2));
  EXPECT_TRUE(rig.heldAfter(kRing));
  EXPECT_EQ(rig.bus().tryPublish(TrackedEvent(0)).first, TrackedBus::PublishResult::TIMEOUT);
  EXPECT_TRUE(rig.bus().running());
  EXPECT_TRUE(reached([&]
                      { return alive.received >= kRing; }));
  EXPECT_TRUE(rig.stop());
  EXPECT_FALSE(rig.finished());
}

TEST_P(EventBusOutOfServiceEachWay, ARestartPutsTheConsumerBackInServiceAndUnderProtection)
{
  constexpr int kEvents = kRing * 4;
  for (const bool besideRequired : {false, true})
  {
    SCOPED_TRACE(besideRequired ? "beside a required consumer" : "alone");
    Rig rig(GetParam());
    Probe& revived = rig.optional({.dieAt = 0});
    if (besideRequired)
    {
      rig.required();
    }
    rig.start();
    rig.publish(kEvents);
    ASSERT_TRUE(rig.allPublished());
    ASSERT_TRUE(rig.dies(0));
    ASSERT_TRUE(rig.stop());

    revived.arm({.holdAt = 0, .pace = std::chrono::microseconds(20)});
    rig.probe(1).arm({});
    rig.start();
    EXPECT_FALSE(rig.bus().consumerFailed(0));
    rig.publish(kEvents);
    EXPECT_TRUE(rig.heldAfter(kRing));
    revived.released = true;
    EXPECT_TRUE(rig.allPublished());
    EXPECT_TRUE(reached([&]
                        { return revived.received >= kEvents; }))
        << revived.received;
    EXPECT_TRUE(revived.clean());
    ASSERT_TRUE(rig.stop());

    revived.arm({.dieAt = 5});
    rig.probe(1).arm({});
    rig.start();
    rig.publish(kEvents);
    EXPECT_TRUE(rig.allPublished()) << "the second death holds the bus";
    EXPECT_TRUE(rig.dies(0));
  }
}

TEST_P(EventBusOutOfServiceEachWay, EventsAreDestroyedOnceWhenTheBusStopsInMidStream)
{
  {
    Rig rig(GetParam());
    rig.optional({.dieAt = 3});
    rig.required();
    for (int run = 0; run < 2; ++run)
    {
      rig.probe(0).arm({.dieAt = 3});
      rig.probe(1).arm({});
      rig.start();
      rig.publish(100'000);
      EXPECT_TRUE(rig.dies(0));
      EXPECT_TRUE(reached([&]
                          { return rig.accepted() >= kRing; }));
      ASSERT_TRUE(rig.stop());
    }
  }
  EXPECT_GT(TrackedEvent::constructed, 2 * kRing);
  EXPECT_EQ(TrackedEvent::constructed.load(), TrackedEvent::destroyed.load());
}

// The lines logged for the one consumer that dies, out of three.
std::vector<std::string> linesAboutTheDeathOf(uint32_t deadIndex, bool isRequired, Plan plan,
                                              const Setup& setup)
{
  const CapturedLog log;
  const std::string name = "consumer " + std::to_string(deadIndex);
  {
    Rig rig(setup);
    for (uint32_t i = 0; i < 3; ++i)
    {
      const bool dead = i == deadIndex;
      (dead == isRequired ? rig.required(dead ? plan : Plan{}) : rig.optional(dead ? plan : Plan{}));
    }
    rig.start();
    rig.publish(1);
    EXPECT_TRUE(rig.dies(deadIndex));
    // A stop() before the line is written changes what it says.
    EXPECT_TRUE(reached([&]
                        { return CapturedLog::mentioning(log.errors(), name) +
                                     CapturedLog::mentioning(log.warnings(), name) >
                                 0; }));
  }
  auto lines = log.errors();
  const auto warnings = log.warnings();
  lines.insert(lines.end(), warnings.begin(), warnings.end());
  std::erase_if(lines, [&](const std::string& line)
                { return line.find(name) == std::string::npos; });
  return lines;
}

TEST_P(EventBusOutOfServiceEachWay, TheLogSaysWhoDiedWhyAndWhatTheBusDoes)
{
  for (const bool isRequired : {true, false})
  {
    for (const uint32_t deadIndex : {0u, 2u})
    {
      SCOPED_TRACE(std::string(isRequired ? "required " : "optional ") + std::to_string(deadIndex));
      const auto lines = linesAboutTheDeathOf(deadIndex, isRequired, {.dieAt = 0}, GetParam());
      EXPECT_GT(CapturedLog::mentioning(lines, kWhat), 0u);
      EXPECT_GT(CapturedLog::mentioning(lines, isRequired ? "required" : "optional"), 0u);
    }
  }
}

TEST_P(EventBusOutOfServiceEachWay, AThrownIntIsLoggedAndTheProcessLives)
{
  for (const bool isRequired : {true, false})
  {
    SCOPED_TRACE(isRequired ? "required" : "optional");
    const auto lines = linesAboutTheDeathOf(1, isRequired, {.dieAt = 0, .throwsInt = true}, GetParam());
    EXPECT_GT(CapturedLog::mentioning(lines, isRequired ? "required" : "optional"), 0u);
  }
}

TEST_F(EventBusOutOfService, TryPublishTimesOutOnceADeadRequiredConsumerFillsTheRing)
{
  Rig rig;
  const Probe& alive = rig.required();
  rig.required({.dieAt = 0});
  rig.start();

  for (int i = 0; i < kRing; ++i)
  {
    ASSERT_EQ(rig.bus().tryPublish(TrackedEvent(i)).first, TrackedBus::PublishResult::SUCCESS) << i;
  }
  ASSERT_TRUE(rig.dies(1));
  for (int i = 0; i < 3; ++i)
  {
    EXPECT_EQ(rig.bus().tryPublish(TrackedEvent(i)).first, TrackedBus::PublishResult::TIMEOUT);
  }
  EXPECT_EQ(rig.bus().stats().dropped, 3u);
  EXPECT_TRUE(reached([&]
                      { return alive.received >= kRing; }));
  EXPECT_TRUE(rig.stop());
}

TEST_F(EventBusOutOfService, ADeathInTheDrainOfStopIsLoggedAndTheOthersGetTheirEvents)
{
  for (const bool throwsInt : {false, true})
  {
    SCOPED_TRACE(throwsInt);
    const CapturedLog log;
    TrackedBus bus;
    bus.setOwnConsumerThreads(false);
    bus.enableDrainOnStop();
    Probe dying;
    Probe alive;
    dying.arm({.dieAt = 1, .throwsInt = throwsInt});
    ASSERT_TRUE(bus.subscribe(&dying, /*required=*/false));
    ASSERT_TRUE(bus.subscribe(&alive, /*required=*/true));
    bus.start();
    for (int i = 0; i < 5; ++i)
    {
      ASSERT_GE(bus.publish(TrackedEvent(i)), 0);
    }
    bus.stop();

    EXPECT_EQ(dying.received, 1);
    EXPECT_EQ(alive.received, 5);
    EXPECT_GT(CapturedLog::mentioning(log.errors(), "consumer 0"), 0u);
    EXPECT_EQ(CapturedLog::mentioning(log.errors(), "consumer 1"), 0u);
    EXPECT_EQ(CapturedLog::mentioning(log.errors(), kWhat) > 0, !throwsInt);
    EXPECT_GT(CapturedLog::mentioning(log.errors(), "The bus is stopping"), 0u);
    EXPECT_EQ(CapturedLog::mentioning(log.errors(), "goes on without it"), 0u);
  }
}

// Slow enough for a publisher that is not held to overtake it, and dead after
// `last`. The event has no heap part: publishers that are not held write one
// slot at the same time, and the test is to fail then, not to crash.
class DiesAtTheEnd : public HealthTestEvent::Listener
{
 public:
  explicit DiesAtTheEnd(uint64_t last) : _last(last) {}

  void arm()
  {
    _expected = 0;
    inOrder = 0;
  }

  void onEvent(const HealthTestEvent& e) override
  {
    const uint64_t seq = e.tickSequence;
    linger(std::chrono::microseconds(5));
    if (seq == _expected && e.tickSequence == seq)
    {
      ++inOrder;
    }
    ++_expected;
    if (seq == _last)
    {
      throw std::runtime_error(kWhat);
    }
  }

  std::atomic<uint64_t> inOrder{0};

 private:
  const uint64_t _last;
  uint64_t _expected{0};
};

// Each run ends with the only consumer dead, and the next one is published to
// from the instant start() opens the sequence line. A ring of one slot wraps
// on the second event, so a mark left over from the last run frees the slot
// the consumer is about to read.
TEST_F(EventBusOutOfService, APublisherRacingStartFindsTheRevivedConsumerProtected)
{
  constexpr int kRuns = 1000;
  constexpr int kPublishers = 2;
  constexpr int kPerPublisher = 6;
  constexpr int kEvents = kPublishers * kPerPublisher;

  const CapturedLog quiet;
  DiesAtTheEnd consumer(kEvents - 1);
  EventBus<HealthTestEvent, 1, 1> bus;
  ASSERT_TRUE(bus.subscribe(&consumer, /*required=*/false));

  std::atomic<int> run{0};
  std::atomic<int> ready{0};
  std::atomic<int> done{0};
  std::atomic<int> accepted{0};
  std::atomic<bool> quit{false};
  HangGuard guard([&]
                  { return std::to_string(accepted) + " accepted, claimed through " +
                           std::to_string(bus.claimedThrough()) + ", " +
                           std::to_string(consumer.inOrder) + " handled in order, consumer " +
                           (bus.consumerFailed(0) ? "dead, " : "alive, ") + std::to_string(ready) +
                           " publishers ready, " + std::to_string(done) + " done"; });
  std::vector<std::thread> publishers;
  for (int p = 0; p < kPublishers; ++p)
  {
    publishers.emplace_back(
        [&]
        {
          for (int mine = 1;; ++mine)
          {
            while (run < mine)
            {
              if (quit)
              {
                return;
              }
              std::this_thread::yield();
            }
            ++ready;
            for (int i = 0; i < kPerPublisher && !quit;)
            {
              if (bus.publish(HealthTestEvent{}) >= 0)
              {
                ++i;
                ++accepted;
              }
            }
            ++done;
          }
        });
  }

  const auto enough = std::chrono::steady_clock::now() + kLongEnough;
  for (int i = 1; i <= kRuns && std::chrono::steady_clock::now() < enough && !HasFailure(); ++i)
  {
    SCOPED_TRACE(i);
    guard.at(i, "before start()");
    consumer.arm();
    ready = 0;
    done = 0;
    accepted = 0;
    run = i;
    EXPECT_TRUE(reached([&]
                        { return ready == kPublishers; }));
    // Ready is said before the call of publish(). start() is to come while the
    // publishers wait in it, at a different moment in each run.
    linger(std::chrono::microseconds(i % 20));
    guard.at(i, "in start()");
    bus.start();
    guard.at(i, "while the publishers publish");
    EXPECT_TRUE(reached([&]
                        { return done == kPublishers && bus.consumerFailed(0); }));
    guard.at(i, "in stop()");
    bus.stop();
    EXPECT_EQ(accepted, kEvents);
    EXPECT_EQ(consumer.inOrder, uint64_t(kEvents));
  }
  quit = true;
  guard.at(kRuns, "in join()");
  for (auto& publisher : publishers)
  {
    publisher.join();
  }
}

struct DeathCount
{
  std::array<std::atomic<int>, 4> dead{};
};

TEST_F(EventBusOutOfService, TheDeathOfAnOptionalConsumerDoesNotStopAMonitoredBus)
{
  DeathCount deaths;
  Rig rig;
  TrackedBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(4);
  cfg.dropBehindOptional = true;
  cfg.deadPolicy = TrackedBus::DeadConsumerPolicy::STOP_BUS;
  cfg.enableMonitorThread = true;
  cfg.callbackUser = &deaths;
  cfg.callback = [](uint32_t i, TrackedBus::ConsumerHealth state, void* user)
  {
    if (state == TrackedBus::ConsumerHealth::DEAD)
    {
      ++static_cast<DeathCount*>(user)->dead[i];
    }
  };
  rig.bus().setHealthConfig(cfg);
  const Probe& alive = rig.required();
  rig.optional({.dieAt = 0});
  const Probe& slow = rig.optional({.pace = std::chrono::microseconds(20)});
  rig.start();

  rig.publish(1);
  ASSERT_TRUE(rig.allPublished());
  ASSERT_TRUE(rig.dies(1));
  EXPECT_TRUE(reached([&]
                      { return rig.bus().consumerHealth(1) == TrackedBus::ConsumerHealth::DEAD; }));
  rig.publish(kManyLaps);
  EXPECT_TRUE(rig.allPublished());
  EXPECT_TRUE(rig.bus().running());
  EXPECT_EQ(alive.received, kManyLaps + 1);
  EXPECT_TRUE(alive.clean());
  EXPECT_EQ(slow.damaged, 0);
  EXPECT_FALSE(rig.bus().consumerFailed(2));
  ASSERT_TRUE(rig.stop());
  EXPECT_EQ(deaths.dead[1], 1);
  EXPECT_EQ(deaths.dead[0] + deaths.dead[2], 0);
}

TEST_F(EventBusOutOfService, AStalledOptionalConsumerIsNotADeadOne)
{
  Rig rig;
  TrackedBus::HealthConfig cfg;
  cfg.stallThreshold = std::chrono::milliseconds(4);
  cfg.enableMonitorThread = true;
  rig.bus().setHealthConfig(cfg);
  rig.required();
  const Probe& stalled = rig.optional({.holdAt = 0});
  rig.start();

  rig.publish(kManyLaps);
  EXPECT_TRUE(reached([&]
                      { return rig.bus().consumerHealth(1) == TrackedBus::ConsumerHealth::STALLED; }));
  EXPECT_TRUE(rig.heldAfter(kRing));
  ASSERT_TRUE(rig.stop());
  EXPECT_TRUE(stalled.clean());
}

// ---------------------------------------------------------------------------
// Publishers that do not know about stop() and start(): they call publish in a
// loop, and a refusal means "again". Every run starts at sequence 0, takes
// them in, and delivers each accepted event once.

// Many consumers make what start(), stop() and a publisher do over all of them
// long enough to overlap. The test steps them, so a restart is short.
constexpr int kStepped = 64;
constexpr int kSteppedRing = 16;
constexpr int kLoopers = 3;
constexpr int kLooperBatch = 3;
using SteppedBus = EventBus<HealthTestEvent, kSteppedRing, kStepped>;

// An event says who published it and how many that publisher had accepted
// before it.
class Ledger : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent& e) override
  {
    const size_t who = size_t(e.value % kLoopers);
    // A publisher that waited for room when the bus stopped leaves a gap.
    const bool inSequence = _stopping && _inRun != 0 ? e.tickSequence >= _nextSequence
                                                     : e.tickSequence == _nextSequence;
    if (!inSequence || e.value / kLoopers != _delivered[who])
    {
      ++_wrong;
    }
    _nextSequence = e.tickSequence + 1;
    _delivered[who] = e.value / kLoopers + 1;
    ++_inRun;
  }

  void runBegins()
  {
    _stopping = false;
    _nextSequence = 0;
    _inRun = 0;
  }
  void runEnds() { _stopping = true; }

  int inRun() const { return _inRun; }
  int wrong() const { return _wrong; }
  int delivered(size_t who) const { return _delivered[who]; }

 private:
  bool _stopping{false};
  uint64_t _nextSequence{0};
  std::array<int, kLoopers> _delivered{};
  int _inRun{0};
  int _wrong{0};
};

struct Loopers
{
  const char* name;
  std::array<Send, kLoopers> sends;
};

void PrintTo(const Loopers& loopers, std::ostream* os) { *os << loopers.name; }

class EventBusLoopingPublishers : public testing::TestWithParam<Loopers>
{
 protected:
  // Takes the publishers over `buses` new buses, `runs` times start() and
  // stop() on each.
  void loopAcross(int buses, int runs)
  {
    constexpr int kPerRun = 3 * kSteppedRing;

    std::vector<std::unique_ptr<SteppedBus>> all;
    for (int i = 0; i < buses; ++i)
    {
      all.push_back(std::make_unique<SteppedBus>());
      all.back()->setOwnConsumerThreads(false);
      all.back()->enableDrainOnStop();
      ASSERT_TRUE(all.back()->subscribe(&_ledger, /*required=*/false));
      for (int c = 1; c < kStepped; ++c)
      {
        ASSERT_TRUE(all.back()->subscribe(&_others, /*required=*/false));
      }
    }
    _current = all.front().get();
    HangGuard guard([this]
                    {
                      const SteppedBus* const bus = _current;
                      return "claimed through " + std::to_string(bus->claimedThrough()) +
                             (bus->running() ? ", running" : ", stopped"); });
    std::vector<std::thread> publishers;
    for (size_t who = 0; who < kLoopers; ++who)
    {
      publishers.emplace_back([this, who]
                              { publishInALoop(who); });
    }

    const auto enough = std::chrono::steady_clock::now() + kLongEnough;
    const auto goOn = [&]
    { return std::chrono::steady_clock::now() < enough && !HasFailure(); };
    for (int b = 0; b < buses && goOn(); ++b)
    {
      guard.at(b * runs, "before start()");
      SteppedBus& bus = *all[size_t(b)];
      _current = &bus;
      EXPECT_TRUE(reached([&]
                          { return std::all_of(_refusedBy.begin(), _refusedBy.end(),
                                               [&](const auto& by)
                                               { return by == &bus; }); }));
      for (int run = 0; run < runs && goOn(); ++run)
      {
        SCOPED_TRACE("bus " + std::to_string(b) + ", run " + std::to_string(run));
        _ledger.runBegins();
        guard.at(b * runs + run, "in start()");
        bus.start();
        guard.at(b * runs + run, "while the publishers publish");
        EXPECT_TRUE(reached([&]
                            {
                              for (uint32_t c = 0; c < kStepped; ++c)
                              {
                                bus.pollConsumer(c);
                              }
                              return _ledger.inRun() >= kPerRun; }))
            << _ledger.inRun() << " events came, claimed through " << bus.claimedThrough();
        _ledger.runEnds();
        guard.at(b * runs + run, "in stop()");
        bus.stop();
        EXPECT_EQ(_ledger.wrong(), 0);
      }
    }

    _quit = true;
    guard.at(buses * runs, "in join()");
    for (auto& publisher : publishers)
    {
      publisher.join();
    }
    for (size_t who = 0; who < kLoopers; ++who)
    {
      EXPECT_EQ(_ledger.delivered(who), _accepted[who]) << "publisher " << who;
    }
  }

 private:
  void publishInALoop(size_t who)
  {
    int& accepted = _accepted[who];
    while (!_quit)
    {
      SteppedBus* const bus = _current;
      std::array<HealthTestEvent, kLooperBatch> events;
      for (int i = 0; i < kLooperBatch; ++i)
      {
        events[size_t(i)].value = (accepted + i) * kLoopers + int(who);
      }
      int taken = 0;
      switch (GetParam().sends[who])
      {
        case Send::PUBLISH:
          taken = bus->publish(events[0]) >= 0 ? 1 : 0;
          break;
        case Send::TRY_PUBLISH:
          taken = bus->tryPublish(events[0], std::chrono::microseconds(0)).second >= 0 ? 1 : 0;
          break;
        case Send::PUBLISH_BATCH:
          taken = bus->publishBatch(events.data(), events.size()) >= 0 ? kLooperBatch : 0;
          break;
      }
      accepted += taken;
      if (taken == 0)
      {
        _refusedBy[who] = bus;
      }
    }
  }

  Ledger _ledger;
  Counting _others;
  std::atomic<SteppedBus*> _current{nullptr};
  std::atomic<bool> _quit{false};
  std::array<std::atomic<const SteppedBus*>, kLoopers> _refusedBy{};
  std::array<int, kLoopers> _accepted{};
};

INSTANTIATE_TEST_SUITE_P(
    Ways, EventBusLoopingPublishers,
    testing::Values(
        Loopers{"Publish", {Send::PUBLISH, Send::PUBLISH, Send::PUBLISH}},
        Loopers{"PublishBatch", {Send::PUBLISH_BATCH, Send::PUBLISH_BATCH, Send::PUBLISH_BATCH}},
        Loopers{"TryPublish", {Send::TRY_PUBLISH, Send::TRY_PUBLISH, Send::TRY_PUBLISH}},
        Loopers{"Mixed", {Send::PUBLISH, Send::PUBLISH_BATCH, Send::TRY_PUBLISH}}),
    [](const auto& way)
    { return std::string(way.param.name); });

TEST_P(EventBusLoopingPublishers, EveryRestartTakesThemInFromSequenceZero)
{
  loopAcross(/*buses=*/1, /*runs=*/400);
}

TEST_P(EventBusLoopingPublishers, TheFirstStartTakesThemInFromSequenceZero)
{
  loopAcross(/*buses=*/200, /*runs=*/1);
}

// Every consumer of the bus: each is to get one ring of events from sequence 0.
class ReadsOneRing : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent& e) override
  {
    wrong += e.tickSequence == uint64_t(seen % kSteppedRing) ? 0 : 1;
    ++seen;
  }
  int seen{0};
  int wrong{0};
};

// A publisher that looks over the consumers while the bus stops and starts
// finds them where the old run left them. It must not take that for room in
// the new run: nobody has read anything there yet, so one ring fits.
TEST(EventBusSequenceLine, TryPublishLoopingAcrossRestartsFillsOneRingAndWaits)
{
  // Looking over this many consumers takes longer than a stop().
  constexpr uint32_t kConsumers = 1024;
  constexpr int kRestarts = 3000;
  const auto enough = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  const auto bus = std::make_unique<EventBus<HealthTestEvent, kSteppedRing, kConsumers>>();
  bus->setOwnConsumerThreads(false);
  ReadsOneRing reader;
  for (uint32_t c = 0; c < kConsumers; ++c)
  {
    ASSERT_TRUE(bus->subscribe(&reader, /*required=*/false));
  }

  std::atomic<bool> quit{false};
  std::atomic<int> refused{0};
  HangGuard guard([&]
                  { return "claimed through " + std::to_string(bus->claimedThrough()) + ", " +
                           std::to_string(refused) + " refused"; });
  std::vector<std::thread> publishers;
  for (int p = 0; p < kLoopers; ++p)
  {
    publishers.emplace_back([&]
                            {
                              while (!quit)
                              {
                                const auto result = bus->tryPublish(HealthTestEvent{}, std::chrono::microseconds(0));
                                refused += result.second < 0 ? 1 : 0;
                              } });
  }

  for (int run = 0; run < kRestarts && std::chrono::steady_clock::now() < enough && !HasFailure();
       ++run)
  {
    SCOPED_TRACE(run);
    const uint64_t publishedBefore = bus->stats().published;
    guard.at(run, "from start() to stop()");
    bus->start();
    const auto deadline = std::chrono::steady_clock::now() + kDeadline;
    // A sleep here would bring the stop() too late to meet the publishers.
    const auto spunUntil = [&](const auto& condition)
    {
      while (!condition() && std::chrono::steady_clock::now() < deadline)
      {
      }
      return condition();
    };
    EXPECT_TRUE(spunUntil([&]
                          { return bus->stats().published - publishedBefore >= kSteppedRing; }));
    // Every further try is refused, or waits with the next sequence in hand.
    EXPECT_TRUE(spunUntil([&, before = refused.load()]
                          { return refused >= before + 2 * kLoopers ||
                                   bus->claimedThrough() >= kSteppedRing; }));
    EXPECT_EQ(bus->stats().published - publishedBefore, uint64_t(kSteppedRing));
    // The first consumer makes the room, and the stop() comes while the
    // publishers are still looking over the others.
    reader = {};
    for (uint32_t c = kConsumers; c-- > 0;)
    {
      bus->pollConsumer(c);
    }
    bus->stop();
    EXPECT_EQ(reader.seen, int(kConsumers) * kSteppedRing);
    EXPECT_EQ(reader.wrong, 0);
  }

  quit = true;
  guard.at(kRestarts, "in join()");
  for (auto& publisher : publishers)
  {
    publisher.join();
  }
}

// What a publisher does between its look at the consumers and its claim.
struct RestartingSeam : NoPublishSeam
{
  static inline std::function<void()> once;
  static void beforeBoundedClaim() noexcept
  {
    if (once)
    {
      std::exchange(once, nullptr)();
    }
  }
};

class Values : public HealthTestEvent::Listener
{
 public:
  void onEvent(const HealthTestEvent& e) override { values.push_back(e.value); }
  std::vector<int> values;
};

// The ring of the new run is filled up to the very number the publisher is
// about to take, so the number alone looks as it did.
TEST(EventBusSequenceLine, RoomSeenBeforeARestartIsNotRoomInTheNewRun)
{
  constexpr int kRing = 4;
  using RestartingBus = EventBus<HealthTestEvent, kRing, 2, RestartingSeam>;
  for (const bool required : {true, false})
  {
    SCOPED_TRACE(required ? "required" : "optional");
    const HangGuard guard;
    RestartingBus bus;
    bus.setOwnConsumerThreads(false);
    Values reader;
    ASSERT_TRUE(bus.subscribe(&reader, required));
    bus.start();
    const auto fillFrom = [&](int first)
    {
      for (int i = 0; i < kRing; ++i)
      {
        bus.publish(HealthTestEvent{first + i});
      }
    };
    fillFrom(0);
    while (bus.pollConsumer(0))
    {
    }
    reader.values.clear();

    std::atomic<bool> restarted{false};
    std::atomic<bool> published{false};
    RestartingSeam::once = [&]
    {
      bus.stop();
      bus.start();
      fillFrom(100);
      restarted = true;
    };
    std::thread publisher([&]
                          {
                            const auto result = bus.tryPublish(HealthTestEvent{100 + kRing}).first;
                            EXPECT_EQ(result, RestartingBus::PublishResult::SUCCESS);
                            published = true; });
    EXPECT_TRUE(reached([&]
                        { return restarted.load(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(published) << "the event it overwrites has not been read";
    EXPECT_TRUE(reached([&]
                        {
                             bus.pollConsumer(0);
                             return reader.values.size() > kRing; }));
    bus.stop();
    publisher.join();
    EXPECT_EQ(reader.values, (std::vector<int>{100, 101, 102, 103, 104}));
  }
}

TEST(EventBusSequenceLine, IsClosedWheneverTheBusDoesNotRun)
{
  SmallBus bus;
  Counting consumer;
  ASSERT_TRUE(bus.subscribe(&consumer));
  EXPECT_TRUE(bus.sequenceLineClosed()) << "before the first start()";
  EXPECT_EQ(bus.publish(HealthTestEvent{}), -1);
  for (int run = 0; run < 3; ++run)
  {
    bus.start();
    EXPECT_FALSE(bus.sequenceLineClosed());
    EXPECT_EQ(bus.publish(HealthTestEvent{}), 0);
    bus.stop();
    EXPECT_TRUE(bus.sequenceLineClosed());
    EXPECT_EQ(bus.publish(HealthTestEvent{}), -1);
  }
}

TEST(EventBusSequenceLine, ClaimedThroughIsMinusOneUntilTheFirstClaimOfARun)
{
  SmallBus bus;
  Counting consumer;
  ASSERT_TRUE(bus.subscribe(&consumer));
  EXPECT_EQ(bus.claimedThrough(), -1);
  for (int run = 0; run < 3; ++run)
  {
    bus.start();
    EXPECT_EQ(bus.claimedThrough(), -1);
    for (int i = 0; i < 5; ++i)
    {
      bus.publish(HealthTestEvent{});
      EXPECT_EQ(bus.claimedThrough(), i);
    }
    bus.stop();
    EXPECT_EQ(bus.claimedThrough(), -1) << "after stop()";
    EXPECT_EQ(bus.publish(HealthTestEvent{}), -1);
    EXPECT_EQ(bus.claimedThrough(), -1) << "after a refused publish";
  }
}

// ---------------------------------------------------------------------------
// A listener that batches commits what it was handed when endOfBatch is called.
// What it has not committed it has not handled.

// How a consumer goes out of service.
enum class Death
{
  AT_THE_EVENT,
  IN_THE_BATCH_END,
  IN_BOTH
};

constexpr std::array kDeaths{Death::AT_THE_EVENT, Death::IN_THE_BATCH_END, Death::IN_BOTH};

std::string nameOf(Death death)
{
  return death == Death::AT_THE_EVENT       ? "dies at the event"
         : death == Death::IN_THE_BATCH_END ? "dies in the batch end"
                                            : "dies in both";
}

// The batch starts at `batch`, and a handler that throws does it at `event`.
Plan planFor(Death death, int batch, int event)
{
  Plan plan;
  if (death != Death::IN_THE_BATCH_END)
  {
    plan.dieAt = event;
  }
  if (death != Death::AT_THE_EVENT)
  {
    plan.batchDiesAt = batch;
  }
  return plan;
}

void expectTheLogSaysWhy(const CapturedLog& log, Death death)
{
  const bool atTheEvent = death != Death::IN_THE_BATCH_END;
  const bool inTheBatchEnd = death != Death::AT_THE_EVENT;
  const auto logged = [&](const char* what)
  { return CapturedLog::mentioning(log.errors(), what) > 0; };
  EXPECT_TRUE(reached([&]
                      { return logged(kWhat) == atTheEvent && logged(kBatchWhat) == inTheBatchEnd; }))
      << testing::PrintToString(log.errors());
}

class EventBusBatchEnd : public EventBusOutOfServiceEachWay
{
};

INSTANTIATE_TEST_SUITE_P(
    Ways, EventBusBatchEnd,
    testing::Values(Setup{.name = "Publish"},
                    Setup{.name = "TryPublish", .send = Send::TRY_PUBLISH},
                    Setup{.name = "PublishBatch", .send = Send::PUBLISH_BATCH},
                    Setup{.name = "StaticListener", .isStatic = true},
                    Setup{.name = "Polled", .drive = Drive::POLL},
                    Setup{.name = "Drained", .drive = Drive::DRAIN},
                    Setup{.name = "Parked", .wait = ConsumerWaitMode::PARKED}),
    [](const auto& way)
    { return std::string(way.param.name); });

// The first run is committed. The second one is a whole ring, because the
// handler of its first event holds until the ring is full.
TEST_P(EventBusBatchEnd, OnlyCommittedEventsCountAsHandled)
{
  for (const bool isRequired : {false, true})
  {
    for (const Death death : kDeaths)
    {
      SCOPED_TRACE((isRequired ? "required, " : "optional, ") + nameOf(death));
      const CapturedLog log;
      Rig rig(GetParam());
      Plan plan = planFor(death, kRing, kRing + 5);
      plan.holdAt = kRing;
      Probe& dying = isRequired ? rig.required(plan) : rig.optional(plan);
      const Probe& alive = rig.required();
      rig.start();
      rig.publish(kRing);
      ASSERT_TRUE(rig.allPublished());
      ASSERT_TRUE(reached([&]
                          { return dying.committed == kRing && rig.bus().consumedThrough(0) == kRing - 1; }));

      rig.publish(kManyLaps);
      ASSERT_TRUE(reached([&]
                          { return dying.holding && rig.accepted() == kRing; }));
      const int endsBefore = dying.batchEnds;
      dying.released = true;
      ASSERT_TRUE(rig.dies(0));

      const int handled = death == Death::AT_THE_EVENT ? kRing + 5 : kRing;
      EXPECT_EQ(rig.bus().consumedThrough(0), handled - 1);
      EXPECT_EQ(dying.received, death == Death::IN_THE_BATCH_END ? 2 * kRing : kRing + 5);
      EXPECT_EQ(dying.committed, handled);
      EXPECT_EQ(dying.batchEnds, endsBefore + 1);
      expectTheLogSaysWhy(log, death);
      if (isRequired)
      {
        // Room for what it has handled, and a batch goes in whole or waits.
        EXPECT_TRUE(rig.heldAfter(GetParam().send == Send::PUBLISH_BATCH ? kRing : handled));
        EXPECT_TRUE(dying.uncommittedAreWhole());
        EXPECT_TRUE(reached([&]
                            { return alive.received == kRing + rig.accepted(); }));
      }
      else
      {
        EXPECT_TRUE(rig.allPublished());
        EXPECT_EQ(alive.received, kRing + kManyLaps);
      }
      EXPECT_TRUE(dying.clean());
      EXPECT_TRUE(alive.clean());
      ASSERT_TRUE(rig.stop());
      EXPECT_EQ(rig.bus().stats().consumed, uint64_t(dying.received + alive.received));
    }
  }
}

TEST_P(EventBusBatchEnd, AListenerInsideItsLastBatchEndHoldsThePublisher)
{
  for (const Death death : {Death::AT_THE_EVENT, Death::IN_THE_BATCH_END})
  {
    SCOPED_TRACE(nameOf(death));
    Rig rig(GetParam());
    Plan plan = planFor(death, 0, 5);
    plan.holdAt = 0;
    plan.holdBatchAt = 0;
    Probe& dying = rig.optional(plan);
    const Probe& alive = rig.required();
    rig.start();

    rig.publish(kManyLaps);
    ASSERT_TRUE(reached([&]
                        { return dying.holding && rig.accepted() == kRing; }));
    dying.released = true;
    ASSERT_TRUE(reached([&]
                        { return dying.holdingBatch.load(); }));
    EXPECT_TRUE(rig.heldAfter(kRing));
    EXPECT_FALSE(rig.bus().consumerFailed(0));
    EXPECT_EQ(rig.bus().consumedThrough(0), -1);
    dying.batchReleased = true;
    EXPECT_TRUE(rig.allPublished());
    EXPECT_TRUE(rig.dies(0));
    EXPECT_TRUE(dying.clean()) << "the events were overwritten before they were committed";
    EXPECT_EQ(alive.received, kManyLaps);
    ASSERT_TRUE(rig.stop());
  }
}

class EventBusDrainOnStop : public EventBusOutOfServiceEachWay
{
};

INSTANTIATE_TEST_SUITE_P(
    Ways, EventBusDrainOnStop,
    testing::Values(Setup{.name = "OwnThread", .drainsOnStop = true},
                    Setup{.name = "OwnThreadStatic", .isStatic = true, .drainsOnStop = true},
                    Setup{.name = "OwnThreadParked",
                          .wait = ConsumerWaitMode::PARKED,
                          .drainsOnStop = true},
                    Setup{.name = "Stepped", .drive = Drive::ONLY_STOP, .drainsOnStop = true},
                    Setup{.name = "SteppedStatic",
                          .drive = Drive::ONLY_STOP,
                          .isStatic = true,
                          .drainsOnStop = true}),
    [](const auto& way)
    { return std::string(way.param.name); });

// Event 0 is delivered by a step. A consumer with a thread of its own stays in
// the batch end of that step until the bus stops, so the rest is for the drain.
TEST_P(EventBusDrainOnStop, AConsumerThatDiesInTheDrainGetsNoMoreAndOneBatchEnd)
{
  constexpr int kEvents = 11;
  const bool ownThread = GetParam().drive == Drive::OWN_THREAD;
  for (const bool isRequired : {false, true})
  {
    for (const Death death : kDeaths)
    {
      for (const int dieAt : {1, 6})
      {
        SCOPED_TRACE((isRequired ? "required, " : "optional, ") + nameOf(death) + " " +
                     std::to_string(dieAt));
        const CapturedLog log;
        Rig rig(GetParam());
        Plan plan = planFor(death, 1, dieAt);
        plan.holdBatchAt = ownThread ? 0 : -1;
        const Probe& before = rig.optional();
        const Probe& dying = isRequired ? rig.required(plan) : rig.optional(plan);
        const Probe& after = rig.required();
        rig.start();
        ASSERT_EQ(rig.bus().publish(TrackedEvent(0)), 0);
        for (uint32_t i = 0; !ownThread && i < 3; ++i)
        {
          rig.bus().pollConsumer(i);
        }
        ASSERT_TRUE(reached([&]
                            { return dying.batchEnds == 1; }));
        for (int i = 1; i < kEvents; ++i)
        {
          ASSERT_EQ(rig.bus().publish(TrackedEvent(i)), i);
        }
        ASSERT_TRUE(rig.stop());

        // Nothing to commit if the first event of the drain threw.
        const bool hasBatch = death == Death::IN_THE_BATCH_END || dieAt > 1;
        EXPECT_TRUE(rig.bus().consumerFailed(1));
        EXPECT_EQ(dying.received, death == Death::IN_THE_BATCH_END ? kEvents : dieAt);
        EXPECT_EQ(dying.committed, death == Death::AT_THE_EVENT ? dieAt : 1);
        EXPECT_EQ(dying.batchEnds, hasBatch ? 2 : 1);
        EXPECT_TRUE(dying.clean());
        expectTheLogSaysWhy(log, hasBatch ? death : Death::AT_THE_EVENT);
        for (const Probe* other : {&before, &after})
        {
          EXPECT_EQ(other->received, kEvents);
          EXPECT_EQ(other->committed, kEvents);
          EXPECT_TRUE(other->clean());
        }
      }
    }
  }
}

// The drain ends a batch after a bounded number of events and goes on.
// In the first run of the drain and in a later one, on the way down and while
// the bus runs.
TEST_F(EventBusOutOfService, ABatchEndThatThrowsInTheMiddleOfTheDrainEndsIt)
{
  constexpr int kEvents = 4000;
  for (const bool byStop : {true, false})
  {
    for (const int diesAt : {0, kEvents / 2})
    {
      SCOPED_TRACE((byStop ? "stop, " : "drainConsumer, ") + std::to_string(diesAt));
      const CapturedLog log;
      const auto bus = std::make_unique<EventBus<TrackedEvent, 4096, 2>>();
      bus->setOwnConsumerThreads(false);
      bus->enableDrainOnStop();
      Probe dying;
      Probe alive;
      dying.arm({.batchDiesAt = diesAt});
      ASSERT_TRUE(bus->subscribe(&dying, /*required=*/true));
      ASSERT_TRUE(bus->subscribe(&alive, /*required=*/true));
      bus->start();
      for (int i = 0; i < kEvents; ++i)
      {
        ASSERT_EQ(bus->publish(TrackedEvent(i)), i);
      }
      if (!byStop)
      {
        EXPECT_NO_THROW(bus->drainConsumer(0));
        EXPECT_NO_THROW(bus->drainConsumer(1));
        EXPECT_EQ(bus->consumedThrough(0), dying.committed - 1);
        EXPECT_EQ(bus->consumedThrough(1), kEvents - 1);
      }
      EXPECT_NO_THROW(bus->stop());

      EXPECT_LT(dying.received, kEvents) << "one batch took the rest of the ring";
      EXPECT_EQ(dying.batchEnds, diesAt == 0 ? 1 : 2);
      EXPECT_EQ(dying.committed > 0, diesAt != 0);
      EXPECT_TRUE(dying.clean());
      EXPECT_EQ(alive.committed, kEvents);
      EXPECT_TRUE(alive.clean());
      EXPECT_EQ(bus->stats().consumed, uint64_t(dying.received + alive.received));
      expectTheLogSaysWhy(log, Death::IN_THE_BATCH_END);
    }
  }
}

// One thread steps every consumer of two buses, and it is this one.
TEST_F(EventBusOutOfService, ADeathUnderASharedDriverTakesNothingFromTheOthers)
{
  constexpr int kRounds = 4;
  constexpr int kPerRound = 8;
  for (const bool drains : {false, true})
  {
    for (const bool throwsInt : {false, true})
    {
      for (const Death death : kDeaths)
      {
        SCOPED_TRACE(nameOf(death) + (drains ? ", drained" : ", polled") + (throwsInt ? ", int" : ""));
        const CapturedLog quiet;
        std::array<TrackedBus, 2> buses;
        std::array<std::array<Probe, 3>, 2> probes;
        Probe& dying = probes[0][1];
        for (size_t b = 0; b < buses.size(); ++b)
        {
          buses[b].setOwnConsumerThreads(false);
          for (uint32_t i = 0; i < 3; ++i)
          {
            probes[b][i].subscribedTo(buses[b], i);
            ASSERT_TRUE(buses[b].subscribe(&probes[b][i], /*required=*/i == 2));
          }
        }
        Plan plan = planFor(death, kPerRound, kPerRound + 3);
        plan.throwsInt = throwsInt;
        dying.arm(plan);

        for (auto& bus : buses)
        {
          bus.start();
        }
        for (int round = 0; round < kRounds; ++round)
        {
          for (auto& bus : buses)
          {
            for (int i = 0; i < kPerRound; ++i)
            {
              ASSERT_GE(bus.publish(TrackedEvent(i)), 0);
            }
          }
          for (auto& bus : buses)
          {
            for (uint32_t i = 0; i < 3; ++i)
            {
              EXPECT_NO_THROW(drains ? bus.drainConsumer(i) : void(bus.pollConsumer(i)));
            }
          }
        }

        EXPECT_TRUE(buses[0].consumerFailed(1));
        EXPECT_EQ(dying.committed, death == Death::AT_THE_EVENT ? kPerRound + 3 : kPerRound);
        EXPECT_EQ(dying.batchEnds, 2);
        EXPECT_TRUE(dying.clean());
        for (const auto& onOneBus : probes)
        {
          for (const Probe& probe : onOneBus)
          {
            if (&probe != &dying)
            {
              EXPECT_EQ(probe.committed, kRounds * kPerRound);
              EXPECT_TRUE(probe.clean());
            }
          }
        }
        for (auto& bus : buses)
        {
          bus.stop();
        }
      }
    }
  }
}

}  // namespace

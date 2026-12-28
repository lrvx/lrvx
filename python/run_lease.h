/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <pybind11/pybind11.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace py = pybind11;

namespace lrvx
{

// Lets a run release the GIL and keeps one thread at a time in its runner.
//
// While a run holds the GIL, another Python thread reaches the runner or its
// strategy only during one of the run's calls into Python. The lease keeps that
// rule for a run without the GIL: a call from another thread (a visit) waits
// for the run's next call into Python or for its end, and the run goes back
// into the engine only when no visit is left.
//
// Giving the GIL up is not always a gain. Taking it back costs microseconds
// when other runs want it too, and up to the interpreter's switch interval (5
// ms) when another thread is busy in Python. So the run measures itself, and
// when that costs more than it gives, it holds the GIL until it ends.
//
// Every member function is called holding the GIL, except enterPython. Fields
// change under the GIL and, while a run is active, under the mutex as well,
// because the two waits read them without the GIL. Nobody waits for the GIL
// holding the mutex.
class RunLease
{
 public:
  // The innermost run on this thread that started without the GIL.
  static RunLease*& ofThisThread() noexcept
  {
    thread_local RunLease* lease = nullptr;
    return lease;
  }

  // Releases the GIL, unless the run is to `hold` it throughout. False when the
  // runner is in use already, by another run or by a visit: the GIL is then
  // left alone.
  bool begin(bool hold)
  {
    _runs.push_back(std::this_thread::get_id());
    if (_active || _visits > 0)
    {
      return false;
    }
    _active = true;
    _holding = hold;
    _mustHold = false;
    _owner = std::this_thread::get_id();
    _outer = std::exchange(ofThisThread(), this);
    _calls = 0;
    _worked = _waited = {};
    if (!hold)
    {
      ++releasedRuns();
      releaseGil();
    }
    return true;
  }

  // After every begin, with what it returned and the GIL as the run left it.
  // Returns holding the GIL.
  void end(bool begun)
  {
    if (begun)
    {
      finish();
    }
    _runs.erase(std::ranges::find(_runs, std::this_thread::get_id()));
  }

  // Whether a callback of this run has to take the GIL.
  bool released() const noexcept { return _active && !_holding; }

  // Whether the runner is running, and none of its runs is on this thread.
  bool runsOnAnotherThread() const noexcept
  {
    return !_runs.empty() &&
           std::ranges::find(_runs, std::this_thread::get_id()) == _runs.end();
  }

  // Makes the current run hold the GIL from its next return to the engine on.
  void holdGil() { _mustHold = true; }

  void enterPython()
  {
    if (_depth++ == 0 && !_holding)
    {
      takeGil();
    }
  }

  void leavePython()
  {
    if (--_depth > 0 || _holding)
    {
      return;
    }
    if (_visits > 0)
    {
      const auto start = Clock::now();
      waitForVisits();
      _waited += Clock::now() - start;
    }
    if (_mustHold || !worthReleasing())
    {
      _holding = true;
      --releasedRuns();
      return;
    }
    releaseGil();
  }

  // False when the caller is the run itself, which needs no visit.
  bool arrive()
  {
    if (!_active)
    {
      ++_visits;
      return true;
    }
    if (_owner == std::this_thread::get_id())
    {
      return false;
    }
    {
      std::lock_guard lock(_mutex);
      ++_visits;
    }
    if (_inEngine)
    {
      py::gil_scoped_release nogil;
      std::unique_lock lock(_mutex);
      _changed.wait(lock, [this]
                    { return !_inEngine; });
    }
    return true;
  }

  void depart()
  {
    if (!_active)
    {
      --_visits;
      return;
    }
    {
      std::lock_guard lock(_mutex);
      --_visits;
    }
    _changed.notify_all();
  }

 private:
  using Clock = std::chrono::steady_clock;

  // Below this much engine work per call into Python, passing the GIL around
  // costs more than running the threads one after another.
  static constexpr Clock::duration kWorkPerCall = std::chrono::microseconds(5);
  static constexpr int kCallsToJudge = 16;
  // The most a run loses to waiting before it gives up on releasing the GIL.
  static constexpr Clock::duration kSpareWait = std::chrono::milliseconds(2);

  static int& releasedRuns() noexcept
  {
    static int runs = 0;
    return runs;
  }

  // One after another, each of N runs would wait for the work of N - 1 others.
  bool worthReleasing() const
  {
    if (_calls >= kCallsToJudge && _worked < _calls * kWorkPerCall)
    {
      return false;
    }
    return _waited <= kSpareWait + (releasedRuns() - 1) * _worked;
  }

  void releaseGil()
  {
    {
      std::lock_guard lock(_mutex);
      _inEngine = true;
    }
    _thread = PyEval_SaveThread();
    _releasedAt = Clock::now();
  }

  void takeGil()
  {
    const auto asked = Clock::now();
    PyEval_RestoreThread(_thread);
    _waited += Clock::now() - asked;
    _worked += asked - _releasedAt;
    ++_calls;
    {
      std::lock_guard lock(_mutex);
      _inEngine = false;
    }
    _changed.notify_all();
  }

  void finish()
  {
    if (!_holding)
    {
      takeGil();
      --releasedRuns();
    }
    waitForVisits();
    _active = false;
    _owner = {};
    ofThisThread() = std::exchange(_outer, nullptr);
  }

  void waitForVisits()
  {
    while (_visits > 0)
    {
      py::gil_scoped_release nogil;
      std::unique_lock lock(_mutex);
      _changed.wait(lock, [this]
                    { return _visits == 0; });
    }
  }

  std::mutex _mutex;
  std::condition_variable _changed;
  // The thread of the run that began, and the threads of all runs in progress.
  std::thread::id _owner;
  std::vector<std::thread::id> _runs;
  RunLease* _outer{nullptr};
  int _visits{0};
  bool _active{false};
  bool _holding{false};
  bool _mustHold{false};
  bool _inEngine{false};

  // The run's own; no other thread reads these.
  PyThreadState* _thread{nullptr};
  int _depth{0};
  int _calls{0};
  Clock::duration _worked{};
  Clock::duration _waited{};
  Clock::time_point _releasedAt{};
};

// One use of a runner's engine from Python code. A null lease belongs to a
// runner that never releases the GIL.
class RunVisit
{
 public:
  explicit RunVisit(std::shared_ptr<RunLease> lease)
  {
    if (lease && lease->arrive())
    {
      _lease = std::move(lease);
    }
  }
  ~RunVisit()
  {
    if (_lease)
    {
      _lease->depart();
    }
  }
  RunVisit(RunVisit&&) = default;
  RunVisit& operator=(RunVisit&&) = delete;

 private:
  // Shared: the runner may be gone by the time a waiting call is let in.
  std::shared_ptr<RunLease> _lease;
};

// A pointer into the engine whose every `->` is a visit, held to the end of
// the full expression.
template <typename Ptr>
class Leased
{
 public:
  using Element = typename std::pointer_traits<Ptr>::element_type;

  class Access
  {
   public:
    // In this order: a call let in before this one may have replaced the pointer.
    explicit Access(const Leased& from) : _visit(from.visit()), _p(from.get()) {}
    Element* operator->() const noexcept { return _p; }

   private:
    RunVisit _visit;
    Element* _p;
  };

  void set(Ptr p, std::shared_ptr<RunLease> lease)
  {
    _ptr = std::move(p);
    _lease = std::move(lease);
  }

  bool runsOnAnotherThread() const noexcept { return _lease && _lease->runsOnAnotherThread(); }

  explicit operator bool() const noexcept { return static_cast<bool>(_ptr); }
  Element* get() const noexcept { return std::to_address(_ptr); }
  Access operator->() const { return Access(*this); }
  RunVisit visit() const
  {
    while (true)
    {
      const auto lease = _lease;
      RunVisit visit(lease);
      // The wait can end with the pointer moved to another runner.
      if (lease == _lease)
      {
        return visit;
      }
    }
  }

 private:
  Ptr _ptr{};
  std::shared_ptr<RunLease> _lease;
};

// One run. When the runner is in use already, the run is a visit like any other
// call and holds the GIL throughout.
class RunScope
{
 public:
  RunScope(const std::shared_ptr<RunLease>& lease, bool holdGil)
      : _lease(*lease), _begun(lease->begin(holdGil))
  {
    if (!_begun)
    {
      _visit.emplace(lease);
    }
  }
  ~RunScope()
  {
    _visit.reset();
    _lease.end(_begun);
  }
  RunScope(const RunScope&) = delete;
  RunScope& operator=(const RunScope&) = delete;

 private:
  RunLease& _lease;
  const bool _begun;
  std::optional<RunVisit> _visit;
};

// The GIL for one call from the engine into Python.
class PythonCall
{
 public:
  PythonCall() = default;
  PythonCall(const PythonCall&) = delete;
  PythonCall& operator=(const PythonCall&) = delete;

 private:
  struct LeasePart
  {
    LeasePart() : lease(RunLease::ofThisThread())
    {
      if (lease)
      {
        lease->enterPython();
      }
    }
    ~LeasePart()
    {
      if (lease)
      {
        lease->leavePython();
      }
    }
    LeasePart(const LeasePart&) = delete;
    LeasePart& operator=(const LeasePart&) = delete;
    RunLease* lease;
  };

  // In this order: the lease takes the GIL back for the run and may keep it.
  LeasePart _lease;
  py::gil_scoped_acquire _gil;
};

}  // namespace lrvx

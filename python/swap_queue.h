/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <pybind11/pybind11.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

namespace py = pybind11;

namespace lrvx
{

// Market data on its way to a strategy that is being replaced.
//
// From the on_stop of the old strategy to the end of the on_start of the new
// one, what other threads bring is handed to neither. It is kept, and once the
// swap is over a thread of the queue hands it to the new strategy, in order.
//
// The threads that bring market data do not wait for the swap: an on_stop that
// closes the position may need the same thread to report the fill. They do
// wait for the queue to be delivered, so it grows during a swap only. The
// thread that swaps does not deliver: it may hold a lock of the user's that
// the handlers take.
//
// A swap begins and ends, and a call is kept, holding the GIL. Nobody waits
// for the GIL holding the mutex.
class SwapQueue
{
 public:
  using Call = std::function<void()>;

  SwapQueue() = default;
  SwapQueue(const SwapQueue&) = delete;
  SwapQueue& operator=(const SwapQueue&) = delete;
  ~SwapQueue()
  {
    finish();
    if (_thread.joinable())
    {
      _thread.join();
    }
  }

  // False while another thread is swapping. A swap may be nested in itself.
  bool begin()
  {
    const std::lock_guard lock(_mutex);
    if (_depth > 0 && _swapper != std::this_thread::get_id())
    {
      return false;
    }
    _swapper = std::this_thread::get_id();
    ++_depth;
    _busy.store(true, std::memory_order_release);
    _changed.notify_all();
    return true;
  }

  void end()
  {
    std::unique_lock lock(_mutex);
    if (--_depth > 0)
    {
      return;
    }
    _swapper = {};
    bool here = false;
    if (!_calls.empty() && !delivering())
    {
      if (_thread.joinable())
      {
        // It has delivered what it had to.
        _thread.join();
      }
      try
      {
        _thread = std::thread([this]
                              { deliver(); });
        _deliverer = _thread.get_id();
      }
      catch (const std::system_error&)
      {
        _deliverer = std::this_thread::get_id();
        here = true;
      }
    }
    _busy.store(delivering(), std::memory_order_release);
    _changed.notify_all();
    if (here)
    {
      lock.unlock();
      deliver();
    }
  }

  bool swapping() const
  {
    if (!_busy.load(std::memory_order_acquire))
    {
      return false;
    }
    const std::lock_guard lock(_mutex);
    return _depth > 0;
  }

  // Whether a market-data call that has come this far has to wait for its
  // turn. If so, keeps what `make` returns.
  template <typename Make>
  bool keep(Make&& make)
  {
    if (!_busy.load(std::memory_order_acquire))
    {
      return false;
    }
    const std::lock_guard lock(_mutex);
    const bool mine = _deliverer == std::this_thread::get_id();
    if (_depth > 0 ? _swapper == std::this_thread::get_id() : !delivering() || mine)
    {
      return false;
    }
    // The call in delivery came before every other one kept.
    _calls.insert(mine ? _calls.begin() : _calls.end(), Call(std::forward<Make>(make)()));
    return true;
  }

  // Before market data is taken into the strategy: waits for the queue to be
  // delivered. Order does not depend on it, keep() sees to that, so the wait
  // has a limit: this thread may be inside a handler that the delivery needs
  // to get past.
  void awaitDelivery() { wait(std::chrono::seconds(1), false); }

  // Waits for a swap and the delivery after it. False when there was nothing
  // to wait for, or it is this thread that swaps or delivers.
  bool awaitSwap() { return wait(std::nullopt, true); }

  // awaitSwap() that drops what is kept instead of having it delivered. When
  // it returns false the GIL was not let go of, so no other thread can have
  // begun a swap since.
  bool finish() { return wait(std::nullopt, true, true); }

 private:
  // The GIL released, if this thread has it.
  struct Nogil
  {
    Nogil()
    {
      if (PyGILState_Check() != 0)
      {
        release.emplace();
      }
    }
    std::optional<py::gil_scoped_release> release;
  };

  bool delivering() const { return _deliverer != std::thread::id{}; }

  bool wait(std::optional<std::chrono::seconds> limit, bool forSwap, bool drop = false)
  {
    if (!_busy.load(std::memory_order_acquire))
    {
      return false;
    }
    const auto me = std::this_thread::get_id();
    const auto done = [&]
    {
      if (drop)
      {
        _calls.clear();
      }
      return _depth > 0 ? !forSwap || _swapper == me : !delivering() || _deliverer == me;
    };
    {
      const std::lock_guard lock(_mutex);
      if (done())
      {
        return false;
      }
    }
    const Nogil nogil;
    std::unique_lock lock(_mutex);
    limit ? void(_changed.wait_for(lock, *limit, done)) : _changed.wait(lock, done);
    return true;
  }

  void deliver()
  {
    std::unique_lock lock(_mutex);
    while (_depth == 0 && !_calls.empty())
    {
      {
        const Call call = std::move(_calls.front());
        _calls.pop_front();
        lock.unlock();
        call();
      }
      lock.lock();
    }
    _deliverer = {};
    _busy.store(_depth > 0, std::memory_order_release);
    _changed.notify_all();
  }

  mutable std::mutex _mutex;
  std::condition_variable _changed;
  std::deque<Call> _calls;
  std::thread _thread;
  std::thread::id _swapper;
  // Set from the end of a swap to the end of the delivery after it.
  std::thread::id _deliverer;
  int _depth{0};
  // Whether there is a swap, or calls still to deliver. Clear, it keeps every
  // other thread from the mutex, and from letting go of the GIL to get it.
  std::atomic<bool> _busy{false};
};

}  // namespace lrvx

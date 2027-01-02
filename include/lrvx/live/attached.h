/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace lrvx
{

/// An optional part of a live host that can be swapped while the host runs.
/// Whoever uses it takes a strong reference first, so the part it is inside of
/// stays alive after another thread has swapped it out. An empty slot costs
/// its reader one load.
template <typename T>
class Attached
{
 public:
  std::shared_ptr<T> get() const
  {
    if (!_attached.load(std::memory_order_acquire))
    {
      return nullptr;
    }
    std::lock_guard lock(_mutex);
    return _part;
  }

  bool isAttached() const { return _attached.load(std::memory_order_acquire); }

  /// Puts `next` in the slot, or empties it with nullptr. Returns what was
  /// there, for the caller to let go of.
  std::shared_ptr<T> exchange(std::shared_ptr<T> next)
  {
    std::lock_guard lock(_mutex);
    _part.swap(next);
    _attached.store(_part != nullptr, std::memory_order_release);
    return next;
  }

 private:
  mutable std::mutex _mutex;
  std::atomic<bool> _attached{false};
  std::shared_ptr<T> _part;
};

/// An Attached part with a start() and a stop() of its own, which follow the
/// host's: a part attached to a running host is started at once, one that is
/// swapped out or detached is stopped. Attaching the part that is there already
/// changes nothing.
///
/// Every start() of a part is followed by exactly one stop(), and only one of
/// these calls is in progress at a time, whichever threads swap parts and start
/// or stop the host. No lock is held during the call. A thread that finds
/// another one inside such a call returns at once, and that other thread does
/// what is left to do.
template <typename T>
class AttachedSubsystem
{
 public:
  std::shared_ptr<T> get() const { return _slot.get(); }
  bool isAttached() const { return _slot.isAttached(); }

  void set(std::shared_ptr<T> next)
  {
    const auto previous = exchange(std::move(next));
    settle();
  }

  /// set() in two steps, for a host that has to swap under a lock of its own
  /// and must not hold it while the parts are stopped and started: settle()
  /// does that part.
  std::shared_ptr<T> exchange(std::shared_ptr<T> next) { return _slot.exchange(std::move(next)); }

  void settle()
  {
    std::unique_lock lock(_mutex);
    if (_settling)
    {
      return;
    }
    const Settling settling(_settling);
    for (;;)
    {
      auto wanted = _running ? _slot.get() : nullptr;
      if (wanted == _started)
      {
        return;
      }
      auto previous = std::exchange(_started, nullptr);
      {
        const Unlocked unlocked(lock);
        if (previous)
        {
          // Both are let go of here: that may run code that is not ours.
          wanted.reset();
          previous->stop();
          previous.reset();
        }
        else
        {
          wanted->start();
        }
      }
      _started = std::move(wanted);
    }
  }

  void start() { run(true); }
  void stop() { run(false); }

 private:
  // Ends with settle(), also when a part throws.
  class Settling
  {
   public:
    explicit Settling(bool& flag) : _flag(flag) { _flag = true; }
    ~Settling() { _flag = false; }
    Settling(const Settling&) = delete;
    Settling& operator=(const Settling&) = delete;

   private:
    bool& _flag;
  };

  class Unlocked
  {
   public:
    explicit Unlocked(std::unique_lock<std::mutex>& lock) : _lock(lock) { _lock.unlock(); }
    ~Unlocked() { _lock.lock(); }
    Unlocked(const Unlocked&) = delete;
    Unlocked& operator=(const Unlocked&) = delete;

   private:
    std::unique_lock<std::mutex>& _lock;
  };

  void run(bool running)
  {
    {
      const std::lock_guard lock(_mutex);
      _running = running;
    }
    settle();
  }

  Attached<T> _slot;
  std::mutex _mutex;
  bool _running{false};
  bool _settling{false};
  // The part that has been started and not stopped yet.
  std::shared_ptr<T> _started;
};

}  // namespace lrvx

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

/// An Attached part with a start() and a stop() of its own. They are balanced
/// against the host's: a part attached to a running host is started at once,
/// one that is swapped out or detached is stopped.
template <typename T>
class AttachedSubsystem
{
 public:
  std::shared_ptr<T> get() const { return _slot.get(); }

  void set(const std::shared_ptr<T>& next) { handOver(_slot.exchange(next), next); }

  /// set() in two steps, for a host that has to swap under a lock of its own
  /// and must not hold it while the parts are stopped and started.
  std::shared_ptr<T> exchange(const std::shared_ptr<T>& next) { return _slot.exchange(next); }
  void handOver(const std::shared_ptr<T>& previous, const std::shared_ptr<T>& next)
  {
    if (!_running.load(std::memory_order_acquire))
    {
      return;
    }
    if (previous)
    {
      previous->stop();
    }
    if (next)
    {
      next->start();
    }
  }

  void start()
  {
    _running.store(true, std::memory_order_release);
    if (const auto part = get())
    {
      part->start();
    }
  }
  void stop()
  {
    if (const auto part = get())
    {
      part->stop();
    }
    _running.store(false, std::memory_order_release);
  }

 private:
  Attached<T> _slot;
  std::atomic<bool> _running{false};
};

}  // namespace lrvx

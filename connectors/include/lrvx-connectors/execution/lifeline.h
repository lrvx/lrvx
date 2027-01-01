/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace lrvx
{

// Keeps an answer from reaching an executor that is gone. The transport
// answers on its own thread and may outlive the executor, so every callback
// handed to it goes through guarded(), and the destructor closes the lifeline.
struct Lifeline
{
  std::mutex mutex;
  std::condition_variable idle;
  std::condition_variable closing;
  // One entry per callback running, naming its thread (a thread can run
  // callbacks nested in one another).
  std::vector<std::thread::id> inFlight;
  bool open{true};

  // Waits `d`, or less when the lifeline closes meanwhile; false when it has.
  bool sleepFor(std::chrono::milliseconds d)
  {
    std::unique_lock lock(mutex);
    closing.wait_for(lock, d,
                     [&]
                     {
                       return !open;
                     });
    return open;
  }

  bool enter()
  {
    std::lock_guard lock(mutex);
    if (!open)
    {
      return false;
    }
    inFlight.push_back(std::this_thread::get_id());
    return true;
  }

  void leave()
  {
    std::lock_guard lock(mutex);
    inFlight.erase(std::find(inFlight.begin(), inFlight.end(), std::this_thread::get_id()));
    idle.notify_all();
  }

  // After this returns no callback runs on another thread and none will
  // start. It does not wait for callbacks of the calling thread, which are
  // below it on the stack. Returns whether it was called from inside one.
  bool close()
  {
    std::unique_lock lock(mutex);
    open = false;
    closing.notify_all();
    const auto self = std::this_thread::get_id();
    idle.wait(lock,
              [&]
              {
                return std::all_of(inFlight.begin(), inFlight.end(),
                                   [&](std::thread::id t)
                                   {
                                     return t == self;
                                   });
              });
    return !inFlight.empty();
  }

  bool isOpen()
  {
    std::lock_guard lock(mutex);
    return open;
  }

  void awaitIdle()
  {
    std::unique_lock lock(mutex);
    idle.wait(lock,
              [&]
              {
                return inFlight.empty();
              });
  }
};

struct LifelineLease
{
  explicit LifelineLease(Lifeline* l) : life(l) {}
  ~LifelineLease() { life->leave(); }
  LifelineLease(const LifelineLease&) = delete;
  LifelineLease& operator=(const LifelineLease&) = delete;

  Lifeline* life;
};

// `f`, called only while the lifeline is open.
template <typename F>
auto guarded(std::shared_ptr<Lifeline> life, F f)
{
  return [life = std::move(life), f = std::move(f)](auto&&... args) mutable
  {
    if (!life->enter())
    {
      return;
    }
    LifelineLease lease{life.get()};
    f(std::forward<decltype(args)>(args)...);
  };
}

}  // namespace lrvx

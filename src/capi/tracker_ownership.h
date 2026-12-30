/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// src/capi/tracker_ownership.h -- one ownership rule for every optional
// bridge hook reachable from the engine's signal-dispatch threads (risk
// manager, kill switch, order validator, PnL tracker, storage sink,
// executor).
//
// Each hook is created and destroyed through a C handle that is nothing more
// than a pointer value. Freeing the object in destroy() would only be safe if
// nothing could still be using it, and something can: a dispatch thread that
// is mid-way through the hook's callback, which may run Python for an
// arbitrary amount of time. Detaching the hook first stops later dispatches,
// not that one.
//
// So the object is shared. create() keeps the master reference here and
// destroy() drops it; the handle is still a plain T*. Whatever a hook is
// attached to holds a strong reference of its own, looked up here by the
// handle's address, and keeps the previous hook alive until a callback in
// progress returns (lrvx::Attached). destroy() is therefore safe the instant
// set(NULL) returns, on any thread: the object is freed once every reference
// has let go, never before.

#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace capi_impl
{

// Where create() and destroy() live for a hook type T. The C handle stays
// the address of the T; this registry is what turns that bare address into
// a managed lifetime.
template <typename T>
class TrackerRegistry
{
 public:
  // Builds the object and keeps the master reference alive until destroy()
  // is called with the returned address.
  static T* create(T value)
  {
    auto owned = std::make_shared<T>(std::move(value));
    T* raw = owned.get();
    std::lock_guard<std::mutex> lock(mutex());
    map().emplace(raw, std::move(owned));
    return raw;
  }

  // A strong reference to the object behind `raw`, or an empty shared_ptr
  // if `raw` is null or was already destroyed. Safe to call from any
  // thread, including concurrently with create()/destroy() for other
  // handles of the same type.
  static std::shared_ptr<T> lookup(T* raw)
  {
    if (raw == nullptr)
    {
      return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex());
    auto it = map().find(raw);
    return it == map().end() ? nullptr : it->second;
  }

  // Drops this registry's reference. The object is freed here only if
  // nothing it was attached to still holds a copy.
  static void destroy(T* raw)
  {
    if (raw == nullptr)
    {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex());
    map().erase(raw);
  }

 private:
  // Never destroyed: a handle held by an object with static storage is
  // destroyed on the way out of the process, after a local static that was
  // first used later than it.
  static std::mutex& mutex()
  {
    static auto& m = *new std::mutex;
    return m;
  }
  static std::unordered_map<T*, std::shared_ptr<T>>& map()
  {
    static auto& m = *new std::unordered_map<T*, std::shared_ptr<T>>;
    return m;
  }
};

}  // namespace capi_impl

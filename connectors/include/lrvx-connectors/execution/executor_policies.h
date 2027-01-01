/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/execution/timeout_order_tracker.h"
#include "lrvx-connectors/util/rate_limit_config.h"

#include <lrvx/common.h>
#include <lrvx/log/log.h>
#include <lrvx/util/concurrency/thread_body.h>
#include <lrvx/util/rate_limiter.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace lrvx
{

// ============================================================================
// Rate Limit Policies - compile-time dispatch, zero overhead when disabled
// ============================================================================

/// No rate limiting - zero overhead
struct NoRateLimitPolicy
{
  static constexpr bool enabled = false;

  void init(const RateLimitConfig&) {}

  template <typename Action, typename OnRejected>
  void gate(OrderId, Action&& action, OnRejected&&)
  {
    action();
  }

  void stop() {}
};

/// Active rate limiting with configurable behavior.
///
/// Every send path of every executor goes through gate(): it owns the decision
/// of whether the request may leave, and when. A path that consults nothing is
/// a path the venue budget does not cover, which is how a single trailing stop
/// used to spend a whole endpoint quota by itself.
///
/// Threading model. A request that holds a token is sent inline on the calling
/// thread -- ordering and latency are unchanged, and nothing is queued. Only
/// RateLimitPolicy::WAIT defers, onto this policy's own sender thread: the
/// action is queued, gate() returns, and the sender sends it once the bucket
/// really has a token. WAIT used to sleep_for on the calling thread (the
/// strategy / event-bus consumer thread, so one contended submit stopped the
/// engine from processing market data) and then proceed whether or not the
/// retry found a token, which sent over the budget -- the one thing a
/// client-side limiter exists to prevent.
///
/// Requests leave in the order they came. While a deferred one is waiting or
/// being sent, the next one queues behind it even if a token has become free:
/// otherwise a cancel could overtake the order it cancels.
///
/// The handoff is bounded: past kMaxDeferred queued requests the submit is
/// refused through onRejected instead of queueing without limit. Deferred
/// actions run after gate() returned, so they must own everything they touch;
/// both callbacks are stored by value.
///
/// A deferred action or refusal may destroy the owner, and this policy, from
/// the sender thread. The queue, lock and limiter live in a state the sender
/// thread co-owns, so the thread can safely outlive the policy.
class ActiveRateLimitPolicy
{
 public:
  static constexpr bool enabled = true;

  ActiveRateLimitPolicy() = default;
  ActiveRateLimitPolicy(const ActiveRateLimitPolicy&) = delete;
  ActiveRateLimitPolicy& operator=(const ActiveRateLimitPolicy&) = delete;

  ~ActiveRateLimitPolicy() { stop(); }

  // Joins the sender thread and refuses every request still queued, through
  // its onRejected. No deferred action starts once this returns, so an owner
  // calls it before tearing down anything a deferred action touches. Safe to
  // call more than once.
  //
  // Called on the sender thread itself, it detaches that thread instead of
  // joining it; the thread ends once the call in progress returns.
  void stop()
  {
    {
      std::lock_guard<std::mutex> lock(_state->mutex);
      _state->stopping = true;
    }
    _state->cv.notify_all();
    if (_sender.joinable())
    {
      if (_sender.get_id() == std::this_thread::get_id())
      {
        _sender.detach();
      }
      else
      {
        _sender.join();
      }
    }

    std::deque<Deferred> leftovers;
    {
      std::lock_guard<std::mutex> lock(_state->mutex);
      leftovers.swap(_state->deferred);
    }
    for (auto& item : leftovers)
    {
      LRVX_LOG_WARN("[RateLimit] Dropping deferred orderId=" << item.orderId << " on shutdown");
      item.onRejected();
    }
  }

  // Throws std::invalid_argument for a config that is not valid, which is also
  // what an executor passes that was given none. Every order would otherwise go
  // out without a limit.
  void init(RateLimitConfig config)
  {
    if (!config.isValid())
    {
      throw std::invalid_argument(
          "RateLimitConfig: capacity and refillRate must be above 0, got capacity " +
          std::to_string(config.capacity) + " and refillRate " + std::to_string(config.refillRate) +
          ". To send without a limit, use an executor whose policies have none: NoPolicies or "
          "WithTimeout");
    }
    _config = std::move(config);
    _state->limiter.emplace(_config.toRateLimiterConfig());
  }

  // onRejected fires whenever the request is refused -- REJECT and CALLBACK
  // both deny it, and so does a full deferral queue. Until this existed none
  // of them told the caller anything beyond a log line: a rate-limited
  // cancelOrder() silently never reached the transport while OrderTracker kept
  // reporting the order active. Callers wire onRejected to publish a
  // REJECTED_RATE_LIMIT event on their OrderExecutionBus, matching what
  // SimulatedExecutor already does for the backtest path.
  template <typename Action, typename OnRejected>
  void gate(OrderId orderId, Action&& action, OnRejected&& onRejected)
  {
    auto& limiter = _state->limiter;
    // No limiter before init().
    if (!limiter)
    {
      action();
      return;
    }

    if (_config.policy == RateLimitPolicy::WAIT && hasBacklog())
    {
      defer(orderId, std::function<void()>(std::forward<Action>(action)),
            std::function<void()>(std::forward<OnRejected>(onRejected)));
      return;
    }

    if (limiter->tryAcquire())
    {
      action();
      return;
    }

    const auto waitTime = limiter->timeUntilAvailable();

    switch (_config.policy)
    {
      case RateLimitPolicy::REJECT:
        LRVX_LOG_WARN("[RateLimit] Rejected orderId="
                      << orderId << " wait="
                      << std::chrono::duration_cast<std::chrono::milliseconds>(waitTime).count()
                      << "ms");
        onRejected();
        return;

      case RateLimitPolicy::WAIT:
        defer(orderId, std::function<void()>(std::forward<Action>(action)),
              std::function<void()>(std::forward<OnRejected>(onRejected)));
        return;

      case RateLimitPolicy::CALLBACK:
        if (_config.onRateLimited)
        {
          _config.onRateLimited(orderId, waitTime);
        }
        onRejected();
        return;
    }
  }

 private:
  struct Deferred
  {
    OrderId orderId{};
    std::function<void()> action;
    std::function<void()> onRejected;
  };

  struct State
  {
    std::optional<RateLimiter> limiter;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Deferred> deferred;
    bool sending{false};  // the sender thread holds a request it has not finished with
    bool stopping{false};
  };

  // Deep enough that a burst against a venue budget rides through, shallow
  // enough that a venue which stops draining is noticed instead of being
  // absorbed into memory.
  static constexpr std::size_t kMaxDeferred = 1024;

  // Upper bound on one sleep, so a stop is noticed promptly even when the
  // bucket says to wait for a long time.
  static constexpr auto kMaxSleepSlice = std::chrono::milliseconds(50);

  bool hasBacklog() const
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    return _state->sending || !_state->deferred.empty();
  }

  void defer(OrderId orderId, std::function<void()> action, std::function<void()> onRejected)
  {
    {
      std::unique_lock<std::mutex> lock(_state->mutex);
      if (_state->stopping)
      {
        lock.unlock();
        onRejected();
        return;
      }
      if (_state->deferred.size() >= kMaxDeferred)
      {
        lock.unlock();
        LRVX_LOG_WARN("[RateLimit] Deferral queue full, rejecting orderId=" << orderId);
        onRejected();
        return;
      }
      if (!_sender.joinable())
      {
        // Started on the first deferral: a WAIT-configured executor that never
        // hits its budget pays for no thread.
        _sender = lrvx::makeThread("rate-limit-sender",
                                   [state = _state]
                                   {
                                     senderLoop(*state);
                                   });
      }
      _state->deferred.push_back(Deferred{orderId, std::move(action), std::move(onRejected)});
    }
    _state->cv.notify_one();
  }

  // Touches only the state: the policy may be gone by the time an action or
  // a refusal returns.
  static void senderLoop(State& state)
  {
    for (;;)
    {
      Deferred item;
      {
        std::unique_lock<std::mutex> lock(state.mutex);
        state.sending = false;
        state.cv.wait(lock,
                      [&state]
                      {
                        return state.stopping || !state.deferred.empty();
                      });
        if (state.stopping)
        {
          return;
        }
        item = std::move(state.deferred.front());
        state.deferred.pop_front();
        state.sending = true;
      }

      if (!waitForToken(state))
      {
        item.onRejected();
        continue;
      }

      item.action();
    }
  }

  // Returns once this call has taken a token, or false if the request must be
  // refused instead. The budget is re-checked after every sleep rather than
  // assumed: several deferred requests wake into the same refill and only the
  // one that actually takes the token may send.
  static bool waitForToken(State& state)
  {
    for (;;)
    {
      if (state.limiter->tryAcquire())
      {
        return true;
      }

      const auto wait = state.limiter->timeUntilAvailable();
      if (wait == RateLimiter::Duration::max())
      {
        // A bucket that never refills cannot be waited out.
        return false;
      }

      const auto slice = std::min<std::chrono::nanoseconds>(wait, kMaxSleepSlice);
      std::unique_lock<std::mutex> lock(state.mutex);
      if (state.stopping)
      {
        return false;
      }
      state.cv.wait_for(lock, slice,
                        [&state]
                        {
                          return state.stopping;
                        });
      if (state.stopping)
      {
        return false;
      }
    }
  }

  RateLimitConfig _config{};
  std::shared_ptr<State> _state{std::make_shared<State>()};
  std::thread _sender;
};

// ============================================================================
// Timeout Tracking Policies - compile-time dispatch, zero overhead when disabled
// ============================================================================

/// No timeout tracking - zero overhead
struct NoTimeoutPolicy
{
  static constexpr bool enabled = false;
  using Wait = TimeoutOrderTracker::Wait;

  void init(const OrderTimeoutConfig&) {}
  void start() {}
  Wait trackSubmit(OrderId) { return {}; }
  Wait trackCancel(OrderId) { return {}; }
  Wait trackReplace(OrderId) { return {}; }
  void clear(Wait) {}
  void clearPending(OrderId) {}
};

/// Active timeout tracking
class ActiveTimeoutPolicy
{
 public:
  static constexpr bool enabled = true;
  using Wait = TimeoutOrderTracker::Wait;

  // Throws std::invalid_argument for a config that is not valid: no request
  // would be watched.
  void init(OrderTimeoutConfig config)
  {
    if (!config.isValid())
    {
      throw std::invalid_argument(
          "OrderTimeoutConfig: every time must be above 0, got submitTimeoutMs " +
          std::to_string(config.submitTimeoutMs) + ", cancelTimeoutMs " +
          std::to_string(config.cancelTimeoutMs) + ", replaceTimeoutMs " +
          std::to_string(config.replaceTimeoutMs) + " and checkIntervalMs " +
          std::to_string(config.checkIntervalMs) +
          ". To send without timeouts, use an executor whose policies have none: NoPolicies or "
          "WithRateLimit");
    }
    _tracker = std::make_unique<TimeoutOrderTracker>(std::move(config));
  }

  void start()
  {
    if (_tracker)
    {
      _tracker->start();
    }
  }

  Wait trackSubmit(OrderId id) { return _tracker ? _tracker->trackSubmit(id) : Wait{}; }

  Wait trackCancel(OrderId id) { return _tracker ? _tracker->trackCancel(id) : Wait{}; }

  Wait trackReplace(OrderId id) { return _tracker ? _tracker->trackReplace(id) : Wait{}; }

  void clear(Wait wait)
  {
    if (_tracker)
    {
      _tracker->clear(wait);
    }
  }

  void clearPending(OrderId id)
  {
    if (_tracker)
    {
      _tracker->clearPending(id);
    }
  }

 private:
  std::unique_ptr<TimeoutOrderTracker> _tracker;
};

// ============================================================================
// Policy Bundle - combines rate limit and timeout policies
// ============================================================================

template <typename RateLimitPolicyT = NoRateLimitPolicy, typename TimeoutPolicyT = NoTimeoutPolicy>
struct ExecutorPolicies
{
  using RateLimitType = RateLimitPolicyT;
  using TimeoutType = TimeoutPolicyT;

  RateLimitPolicyT rateLimit;
  TimeoutPolicyT timeout;
};

// Common policy configurations
using NoPolicies = ExecutorPolicies<NoRateLimitPolicy, NoTimeoutPolicy>;
using WithRateLimit = ExecutorPolicies<ActiveRateLimitPolicy, NoTimeoutPolicy>;
using WithTimeout = ExecutorPolicies<NoRateLimitPolicy, ActiveTimeoutPolicy>;
using FullPolicies = ExecutorPolicies<ActiveRateLimitPolicy, ActiveTimeoutPolicy>;

}  // namespace lrvx

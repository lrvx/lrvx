/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/execution/timeout_order_tracker.h"
#include "lrvx/util/concurrency/thread_body.h"

#include <lrvx/log/log.h>

#include <algorithm>
#include <vector>

namespace lrvx
{

TimeoutOrderTracker::TimeoutOrderTracker(OrderTimeoutConfig config) : _config(std::move(config)) {}

TimeoutOrderTracker::~TimeoutOrderTracker() { stop(); }

void TimeoutOrderTracker::start()
{
  if (_running.exchange(true))
  {
    return;  // Already running
  }

  _checkerThread = makeThread("conn.timeout_tracker",
                              [this]()
                              {
                                while (_running.load())
                                {
                                  checkTimeouts();

                                  // Sleep in small intervals to allow quick shutdown
                                  int sleepMs = _config.checkIntervalMs;
                                  while (sleepMs > 0 && _running.load())
                                  {
                                    int chunk = std::min(sleepMs, 50);
                                    std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
                                    sleepMs -= chunk;
                                  }
                                }
                              });
}

void TimeoutOrderTracker::stop()
{
  if (!_running.exchange(false))
  {
    return;  // Not running
  }

  if (_checkerThread.joinable())
  {
    _checkerThread.join();
  }
}

TimeoutOrderTracker::Wait TimeoutOrderTracker::track(OrderId orderId, OpType opType)
{
  std::lock_guard lock(_mutex);
  _pending[++_lastWait] = {orderId, opType, std::chrono::steady_clock::now()};
  return _lastWait;
}

TimeoutOrderTracker::Wait TimeoutOrderTracker::trackSubmit(OrderId orderId)
{
  return track(orderId, OpType::SUBMIT);
}

TimeoutOrderTracker::Wait TimeoutOrderTracker::trackCancel(OrderId orderId)
{
  return track(orderId, OpType::CANCEL);
}

TimeoutOrderTracker::Wait TimeoutOrderTracker::trackReplace(OrderId orderId)
{
  return track(orderId, OpType::REPLACE);
}

void TimeoutOrderTracker::clear(Wait wait)
{
  std::lock_guard lock(_mutex);
  _pending.erase(wait);
}

void TimeoutOrderTracker::clearPending(OrderId orderId)
{
  std::lock_guard lock(_mutex);
  std::erase_if(_pending,
                [orderId](const auto& entry)
                {
                  return entry.second.orderId == orderId;
                });
}

bool TimeoutOrderTracker::hasPending(OrderId orderId) const
{
  std::lock_guard lock(_mutex);
  return std::any_of(_pending.begin(), _pending.end(),
                     [orderId](const auto& entry)
                     {
                       return entry.second.orderId == orderId;
                     });
}

size_t TimeoutOrderTracker::pendingCount() const
{
  std::lock_guard lock(_mutex);
  return _pending.size();
}

void TimeoutOrderTracker::checkTimeouts()
{
  auto now = std::chrono::steady_clock::now();
  std::vector<PendingOp> timedOut;

  {
    std::lock_guard lock(_mutex);
    for (auto it = _pending.begin(); it != _pending.end();)
    {
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.sentAt).count();

      if (elapsed >= getTimeoutMs(it->second.type))
      {
        timedOut.push_back(it->second);
        it = _pending.erase(it);
      }
      else
      {
        ++it;
      }
    }
  }

  // Handle timeouts outside the lock
  for (const auto& [orderId, opType, sentAt] : timedOut)
  {
    auto opStr = opTypeToString(opType);

    switch (_config.policy)
    {
      case TimeoutPolicy::LOG_ONLY:
        LRVX_LOG_WARN("[TimeoutOrderTracker] Operation timed out: orderId=" << orderId
                                                                            << " op=" << opStr);
        break;

      case TimeoutPolicy::REJECT:
        LRVX_LOG_WARN("[TimeoutOrderTracker] Rejecting timed out order: orderId="
                      << orderId << " op=" << opStr);
        if (_config.onReject)
        {
          std::string reason = std::string(opStr) + " timeout";
          _config.onReject(orderId, reason);
        }
        break;

      case TimeoutPolicy::CALLBACK:
        if (_config.onTimeout)
        {
          _config.onTimeout(orderId, opStr);
        }
        else
        {
          LRVX_LOG_WARN("[TimeoutOrderTracker] Timeout but no callback: orderId="
                        << orderId << " op=" << opStr);
        }
        break;

      case TimeoutPolicy::RECONCILE:
        LRVX_LOG_INFO("[TimeoutOrderTracker] Reconcile needed: orderId=" << orderId
                                                                         << " op=" << opStr);
        if (_config.onTimeout)
        {
          _config.onTimeout(orderId, opStr);
        }
        break;
    }
  }
}

int TimeoutOrderTracker::getTimeoutMs(OpType opType) const
{
  switch (opType)
  {
    case OpType::SUBMIT:
      return _config.submitTimeoutMs;
    case OpType::CANCEL:
      return _config.cancelTimeoutMs;
    case OpType::REPLACE:
      return _config.replaceTimeoutMs;
  }
  return _config.submitTimeoutMs;  // Default
}

std::string_view TimeoutOrderTracker::opTypeToString(OpType opType)
{
  switch (opType)
  {
    case OpType::SUBMIT:
      return "submit";
    case OpType::CANCEL:
      return "cancel";
    case OpType::REPLACE:
      return "replace";
  }
  return "unknown";
}

}  // namespace lrvx

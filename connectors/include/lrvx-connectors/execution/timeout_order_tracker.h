/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <lrvx/execution/order.h>
#include <lrvx/util/base/move_only_function.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace lrvx
{

enum class TimeoutPolicy
{
  LOG_ONLY,  // Only log timeout, don't take any action
  REJECT,    // Mark order as rejected via callback
  CALLBACK,  // Call user-provided callback for custom handling
  RECONCILE  // Request order status from exchange (requires reconcile callback)
};

// Every time must be above 0: an executor refuses a config in which one is not.
struct OrderTimeoutConfig
{
  int submitTimeoutMs{5000};
  int cancelTimeoutMs{3000};
  int replaceTimeoutMs{5000};
  int checkIntervalMs{100};
  TimeoutPolicy policy{TimeoutPolicy::REJECT};

  /// Callback invoked when an operation times out
  /// Parameters: orderId, operation type ("submit", "cancel", "replace")
  using TimeoutCallback = MoveOnlyFunction<void(OrderId, std::string_view)>;
  TimeoutCallback onTimeout;

  /// Callback for REJECT policy to mark order as rejected
  using RejectCallback = MoveOnlyFunction<void(OrderId, std::string_view reason)>;
  RejectCallback onReject;

  bool isValid() const
  {
    return submitTimeoutMs > 0 && cancelTimeoutMs > 0 && replaceTimeoutMs > 0 &&
           checkIntervalMs > 0;
  }
};

class TimeoutOrderTracker
{
 public:
  explicit TimeoutOrderTracker(OrderTimeoutConfig config);
  ~TimeoutOrderTracker();

  TimeoutOrderTracker(const TimeoutOrderTracker&) = delete;
  TimeoutOrderTracker& operator=(const TimeoutOrderTracker&) = delete;

  // One request waiting for its answer. An order can have several at a time: a
  // cancel can be on its way before the submit is answered.
  using Wait = uint64_t;

  Wait trackSubmit(OrderId orderId);
  Wait trackCancel(OrderId orderId);
  Wait trackReplace(OrderId orderId);
  // The answer to that request came.
  void clear(Wait wait);
  // The order is over: ends all of its waits.
  void clearPending(OrderId orderId);
  bool hasPending(OrderId orderId) const;
  size_t pendingCount() const;

  void start();
  void stop();

 private:
  enum class OpType
  {
    SUBMIT,
    CANCEL,
    REPLACE
  };

  struct PendingOp
  {
    OrderId orderId{};
    OpType type{OpType::SUBMIT};
    std::chrono::steady_clock::time_point sentAt;
  };

  Wait track(OrderId orderId, OpType opType);
  void checkTimeouts();
  int getTimeoutMs(OpType opType) const;
  static std::string_view opTypeToString(OpType opType);

  OrderTimeoutConfig _config;

  mutable std::mutex _mutex;
  std::map<Wait, PendingOp> _pending;
  Wait _lastWait{0};

  std::atomic<bool> _running{false};
  std::thread _checkerThread;
};

}  // namespace lrvx

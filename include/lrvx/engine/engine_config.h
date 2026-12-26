/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace lrvx
{

// What the engine itself needs to start. Exchanges and their symbols used to
// be declared here -- EngineConfig::exchanges, ExchangeConfig, SymbolConfig --
// and were read by nothing: the engine touched only the two fields below, and
// a caller who filled them in got no registered symbol, no tick size and no
// error. Connectors are constructed with the venue and symbols they serve and
// register what they resolve in a SymbolRegistry, which is the one place a
// configured symbol is observable; a second, silent declaration of the same
// thing was worse than none.
struct EngineConfig
{
  uint32_t drainTimeoutMs = 5000;  ///< Timeout for draining in-flight orders on shutdown

  /// Deployment memory profile: "default" (no page locking) or "colo"
  /// (mlockall at start; requires memlock privilege, degrades with a warning).
  std::string memoryProfile = "default";
};

#ifndef LRVX_DEFAULT_EVENTBUS_CAPACITY
#define LRVX_DEFAULT_EVENTBUS_CAPACITY 4096
#endif

#ifndef LRVX_DEFAULT_EVENTBUS_MAX_CONSUMERS
#define LRVX_DEFAULT_EVENTBUS_MAX_CONSUMERS 128
#endif

#ifndef LRVX_DEFAULT_ORDER_TRACKER_CAPACITY
#define LRVX_DEFAULT_ORDER_TRACKER_CAPACITY 4096
#endif

// Pool capacity for connectors must be > EventBus capacity to prevent pool exhaustion.
// EventBus only reclaims events on wrap-around, so if pool < bus capacity, pool exhausts
// before any events are returned.
#ifndef LRVX_DEFAULT_CONNECTOR_POOL_CAPACITY
#define LRVX_DEFAULT_CONNECTOR_POOL_CAPACITY 8191
#endif

// SCHED_FIFO priorities of bus consumer threads (LRVX_ENABLE_CPU_AFFINITY). The
// boost is added to a consumer pinned to an isolated core.
#ifndef LRVX_DEFAULT_ISOLATED_CORE_PRIORITY_BOOST
#define LRVX_DEFAULT_ISOLATED_CORE_PRIORITY_BOOST 5
#endif

#ifndef LRVX_DEFAULT_REALTIME_PRIORITY
#define LRVX_DEFAULT_REALTIME_PRIORITY 80
#endif

#ifndef LRVX_DEFAULT_MARKET_DATA_PRIORITY
#define LRVX_DEFAULT_MARKET_DATA_PRIORITY 90
#endif

#ifndef LRVX_DEFAULT_EXECUTION_PRIORITY
#define LRVX_DEFAULT_EXECUTION_PRIORITY 85
#endif

#ifndef LRVX_DEFAULT_STRATEGY_PRIORITY
#define LRVX_DEFAULT_STRATEGY_PRIORITY 80
#endif

#ifndef LRVX_DEFAULT_RISK_PRIORITY
#define LRVX_DEFAULT_RISK_PRIORITY 75
#endif

#ifndef LRVX_DEFAULT_GENERAL_PRIORITY
#define LRVX_DEFAULT_GENERAL_PRIORITY 70
#endif

namespace config
{

inline constexpr size_t DEFAULT_EVENTBUS_CAPACITY = LRVX_DEFAULT_EVENTBUS_CAPACITY;
inline constexpr size_t DEFAULT_EVENTBUS_MAX_CONSUMERS = LRVX_DEFAULT_EVENTBUS_MAX_CONSUMERS;

/// Pool capacity for exchange connectors. Must be greater than DEFAULT_EVENTBUS_CAPACITY
/// to prevent pool exhaustion before EventBus wrap-around triggers reclamation.
inline constexpr size_t DEFAULT_CONNECTOR_POOL_CAPACITY = LRVX_DEFAULT_CONNECTOR_POOL_CAPACITY;

static_assert(DEFAULT_CONNECTOR_POOL_CAPACITY > DEFAULT_EVENTBUS_CAPACITY,
              "Connector pool capacity must be greater than EventBus capacity to prevent exhaustion");

// CPU Affinity Priority Constants
inline constexpr int ISOLATED_CORE_PRIORITY_BOOST = LRVX_DEFAULT_ISOLATED_CORE_PRIORITY_BOOST;
inline constexpr int DEFAULT_REALTIME_PRIORITY = LRVX_DEFAULT_REALTIME_PRIORITY;

// Component-specific priority constants
inline constexpr int MARKET_DATA_PRIORITY = LRVX_DEFAULT_MARKET_DATA_PRIORITY;
inline constexpr int EXECUTION_PRIORITY = LRVX_DEFAULT_EXECUTION_PRIORITY;
inline constexpr int STRATEGY_PRIORITY = LRVX_DEFAULT_STRATEGY_PRIORITY;
inline constexpr int RISK_PRIORITY = LRVX_DEFAULT_RISK_PRIORITY;
inline constexpr int GENERAL_PRIORITY = LRVX_DEFAULT_GENERAL_PRIORITY;

// The kernel takes SCHED_FIFO priorities 1 to 99 and refuses the rest.
constexpr bool isValidPriority(int priority)
{
  return priority >= 1 && priority + ISOLATED_CORE_PRIORITY_BOOST <= 99;
}

static_assert(ISOLATED_CORE_PRIORITY_BOOST >= 0, "Isolated core priority boost must not be negative");
static_assert(isValidPriority(DEFAULT_REALTIME_PRIORITY) && isValidPriority(MARKET_DATA_PRIORITY) &&
                  isValidPriority(EXECUTION_PRIORITY) && isValidPriority(STRATEGY_PRIORITY) &&
                  isValidPriority(RISK_PRIORITY) && isValidPriority(GENERAL_PRIORITY),
              "Real-time priorities must be at least 1 and, with the isolated core boost, at most 99");

// Order tracker capacity
inline constexpr int ORDER_TRACKER_CAPACITY = LRVX_DEFAULT_ORDER_TRACKER_CAPACITY;

}  // namespace config
}  // namespace lrvx

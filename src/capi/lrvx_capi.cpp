/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/capi/lrvx_capi.h"
#include "drop_reason.h"
#include "lrvx/capi/bridge_strategy.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/log/abstract_logger.h"
#include "lrvx/log/console_logger.h"
#include "lrvx/log/log_stream.h"
#include "tracker_ownership.h"

#include "lrvx/aggregator/bar.h"
#include "lrvx/aggregator/open_bar.h"
#include "lrvx/aggregator/policies/time_bar_policy.h"
#include "lrvx/backtest/backtest_config.h"
#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/latency_model.h"
#include "lrvx/backtest/modified_order.h"
#include "lrvx/backtest/runner_fill_settings.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/backtest/walk_forward.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/nlevel_order_book.h"
#include "lrvx/execution/order_price_rule.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/delta_book.h"
#include "lrvx/replay/ohlcv_replay_source.h"
#include "lrvx/replay/tape_diff.h"
#include "lrvx/run/trace_handlers.h"
#include "lrvx/run/trace_reader.h"
#include "lrvx/run/trace_recorder.h"
#include "lrvx/util/ohlcv_csv.h"
#include "lrvx/version.h"

#include "lrvx/aggregator/bus/bar_bus.h"
#include "lrvx/book/bus/book_update_bus.h"
#include "lrvx/book/bus/trade_bus.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/exchange_capabilities.h"
#include "lrvx/execution/order.h"
#include "lrvx/execution/order_tracker.h"
#include "lrvx/live/live_engine.h"
#include "lrvx/live/runner.h"
#include "lrvx/position/position_group.h"
#include "lrvx/position/position_tracker.h"
#include "lrvx/replay/binary_log_recorder_hook.h"
#include "lrvx/replay/merged_tape_reader.h"
#include "lrvx/replay/ops/partitioner.h"
#include "lrvx/replay/ops/segment_ops.h"
#include "lrvx/replay/ops/validator.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "lrvx/strategy/abstract_signal_handler.h"
#include "lrvx/strategy/history.h"
#include "lrvx/strategy/signal_order.h"
#include "lrvx/strategy/signal_refusal.h"
#include "lrvx/util/int/i256.h"
#include "lrvx/util/int/u256.h"
#include "lrvx/util/memory/pool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace lrvx;

// ============================================================
// C ABI entry contract
// ============================================================
//
// Every exported function opens with LRVX_CAPI_ENTER (or one of its
// variants) and closes with the matching LRVX_CAPI_LEAVE. The pair does two
// things a C caller cannot do for itself. Both are written down for callers
// in the "Calling contract" section at the top of lrvx_capi.h.
//
// A null handle returns the function's documented zero value: dereferencing
// it is undefined behaviour, returning zero is not.
//
// No exception leaves the boundary. Unwinding out of a frame with C linkage
// is undefined behaviour, and the friendly outcome -- std::terminate --
// takes down the host process with nothing the caller can do about it. The
// firewall turns any exception into the same zero return and records what
// happened, which lrvx_last_error_code and
// lrvx_last_error_message hand back.
//
// `return {}` value-initialises whatever the function returns: zero for the
// integer and floating-point returns, NULL for handles and strings, an
// all-zero struct for the handful of by-value struct returns. Each of those
// is the value the function already documents as its failure result, so the
// guard adds a path callers already handle rather than a new one.

namespace
{

// Mirrors the codes documented on lrvx_last_error_code in lrvx_capi.h.
constexpr int kLrvxCapiOk = 0;
constexpr int kLrvxCapiErrNullHandle = 1;
constexpr int kLrvxCapiErrException = 2;

struct LrvxCapiLastError
{
  int code{kLrvxCapiOk};
  std::string message;
};

LrvxCapiLastError& lrvxCapiLastError() noexcept
{
  static thread_local LrvxCapiLastError e;
  return e;
}

// Recording an error must never itself throw out of the guard, hence the
// swallow: a bad_alloc while building the message string would otherwise
// escape the very frame the guard exists to protect.
void lrvxCapiNoteNullHandle(const char* fn) noexcept
{
  try
  {
    auto& e = lrvxCapiLastError();
    e.code = kLrvxCapiErrNullHandle;
    e.message = std::string(fn != nullptr ? fn : "?") + ": null handle";
  }
  catch (...)
  {
  }
}

void lrvxCapiNoteNullArgument(const char* fn, const char* argument) noexcept
{
  try
  {
    auto& e = lrvxCapiLastError();
    e.code = kLrvxCapiErrNullHandle;
    e.message = std::string(fn != nullptr ? fn : "?") + ": argument '" +
                (argument != nullptr ? argument : "?") + "' must not be NULL";
  }
  catch (...)
  {
  }
}

void lrvxCapiNoteException(const char* fn, const char* what) noexcept
{
  try
  {
    auto& e = lrvxCapiLastError();
    e.code = kLrvxCapiErrException;
    e.message = std::string(fn != nullptr ? fn : "?") + ": " +
                (what != nullptr ? what : "unknown exception");
  }
  catch (...)
  {
  }
}

// A refusal inside a call that itself succeeds: the reason says where it
// comes from.
void lrvxCapiNoteReason(const std::string& reason)
{
  auto& e = lrvxCapiLastError();
  e.code = kLrvxCapiErrException;
  e.message = reason;
}

// lrvx_binary_log_recorder_hook_as_recorder hands back a pointer the hook
// still owns. A caller cannot tell that apart from an owned handle, because
// both are void*, so wrapping every handle in a finaliser would delete the
// hook's member and the hook would then delete it again.
//
// Registering the borrowed addresses lets _destroy recognise and ignore them.
// Entries go in when the owner is created and come out when it is destroyed,
// so a registered address always belongs to a live object.
//
// The mutex and the set are never destroyed: a handle held by an object with
// static storage is destroyed on the way out of the process, after a local
// static that was first used later than it.
class LrvxBorrowedHandles
{
 public:
  static void add(const void* p)
  {
    if (p == nullptr)
    {
      return;
    }
    const std::lock_guard<std::mutex> lock(mutex());
    registry().insert(p);
  }

  static void remove(const void* p)
  {
    if (p == nullptr)
    {
      return;
    }
    const std::lock_guard<std::mutex> lock(mutex());
    registry().erase(p);
  }

  static bool contains(const void* p)
  {
    if (p == nullptr)
    {
      return false;
    }
    const std::lock_guard<std::mutex> lock(mutex());
    return registry().find(p) != registry().end();
  }

 private:
  static std::mutex& mutex()
  {
    static auto& m = *new std::mutex;
    return m;
  }

  static std::set<const void*>& registry()
  {
    static auto& r = *new std::set<const void*>;
    return r;
  }
};

}  // namespace

void lrvxCapiNoteBacktestDrop(const lrvx::BacktestRunner::SignalDrop& drop) noexcept
{
  try
  {
    lrvxCapiNoteReason(droppedSignalReason(drop.signal, drop.gate, drop.token, drop.detail,
                                           "it reached no executor"));
  }
  catch (...)
  {
  }
}

// Every _destroy opens with this. Destroying NULL has always been legal and
// stays legal -- a binding's finaliser runs on a half-constructed object often
// enough that making it an error would be a downgrade -- and it is not
// recorded as an error. Destroying a borrowed handle is the same no-op: the
// composite that owns the object frees it.
//
// A plain `delete` would need neither check, but several _destroy bodies
// flush or close before deleting, and those do dereference.
// clang-format off
#define LRVX_CAPI_ENTER_DESTROY(handle)                                     \
  if ((handle) == nullptr || LrvxBorrowedHandles::contains(handle))         \
  {                                                                         \
    return;                                                                 \
  }                                                                         \
  try                                                                       \
  {
// clang-format on

// clang-format off
#define LRVX_CAPI_ENTER(handle)                                             \
  if ((handle) == nullptr)                                                  \
  {                                                                         \
    lrvxCapiNoteNullHandle(__func__);                                       \
    return {};                                                              \
  }                                                                         \
  try                                                                       \
  {

#define LRVX_CAPI_ENTER_VOID(handle)                                        \
  if ((handle) == nullptr)                                                  \
  {                                                                         \
    lrvxCapiNoteNullHandle(__func__);                                       \
    return;                                                                 \
  }                                                                         \
  try                                                                       \
  {

#define LRVX_CAPI_ENTER_NOHANDLE                                            \
  try                                                                       \
  {

// A required non-handle argument: a path, a name, an output buffer. The entry
// guard covers handles only, so these say so one by one. Reported through
// lrvx_last_error_code the same way a null handle is.
#define LRVX_CAPI_REQUIRE(argument)                                         \
  if ((argument) == nullptr)                                                \
  {                                                                         \
    lrvxCapiNoteNullArgument(__func__, #argument);                          \
    return {};                                                              \
  }

#define LRVX_CAPI_REQUIRE_VOID(argument)                                    \
  if ((argument) == nullptr)                                                \
  {                                                                         \
    lrvxCapiNoteNullArgument(__func__, #argument);                          \
    return;                                                                 \
  }

#define LRVX_CAPI_LEAVE                                                     \
  }                                                                         \
  catch (const std::exception& lrvxCapiEx)                                  \
  {                                                                         \
    lrvxCapiNoteException(__func__, lrvxCapiEx.what());                     \
    return {};                                                              \
  }                                                                         \
  catch (...)                                                               \
  {                                                                         \
    lrvxCapiNoteException(__func__, nullptr);                               \
    return {};                                                              \
  }

#define LRVX_CAPI_LEAVE_VOID                                                \
  }                                                                         \
  catch (const std::exception& lrvxCapiEx)                                  \
  {                                                                         \
    lrvxCapiNoteException(__func__, lrvxCapiEx.what());                     \
    return;                                                                 \
  }                                                                         \
  catch (...)                                                               \
  {                                                                         \
    lrvxCapiNoteException(__func__, nullptr);                               \
    return;                                                                 \
  }
// clang-format on

// ============================================================
// Internal helpers
// ============================================================

static BridgeStrategy* toStrategy(LrvxStrategyHandle h)
{
  return static_cast<BridgeStrategy*>(h);
}

static SymbolRegistry* toRegistry(LrvxRegistryHandle h)
{
  return static_cast<SymbolRegistry*>(h);
}

// ============================================================
// Registry
// ============================================================

LrvxRegistryHandle lrvx_registry_create(void)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxRegistryHandle>(new SymbolRegistry());
  LRVX_CAPI_LEAVE;
}

void lrvx_registry_destroy(LrvxRegistryHandle registry)
{
  LRVX_CAPI_ENTER_DESTROY(registry);
  delete toRegistry(registry);
  LRVX_CAPI_LEAVE_VOID;
}

uint32_t lrvx_registry_add_symbol(LrvxRegistryHandle registry, const char* exchange,
                                  const char* name, double tick_size)
{
  return lrvx_registry_add_symbol_with_lot(registry, exchange, name, tick_size, 0.0);
}

uint32_t lrvx_registry_add_symbol_with_lot(LrvxRegistryHandle registry, const char* exchange,
                                           const char* name, double tick_size, double lot_size)
{
  LRVX_CAPI_ENTER(registry);
  LRVX_CAPI_REQUIRE(exchange);
  LRVX_CAPI_REQUIRE(name);
  auto* reg = toRegistry(registry);
  SymbolInfo info;
  info.exchange = exchange;
  info.symbol = name;
  // A positive tick is the venue's and order prices are checked against it;
  // zero or less keeps the 0.01 default for books and checks nothing.
  if (tick_size > 0.0)
  {
    info.tickSize = Price::fromDouble(tick_size);
    info.tickSizeKnown = true;
  }
  // A positive lot is declared and order quantities are checked against it.
  if (lot_size > 0.0)
  {
    info.lotSize = Quantity::fromDouble(lot_size);
    if (info.lotSize.raw() <= 0)
    {
      throw std::invalid_argument("lot_size " + std::to_string(lot_size) +
                                  " is below the smallest quantity the engine represents");
    }
  }
  return reg->registerSymbol(info);
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_registry_get_symbol_id(LrvxRegistryHandle registry, const char* exchange,
                                    const char* name, uint32_t* id_out)
{
  LRVX_CAPI_ENTER(registry);
  LRVX_CAPI_REQUIRE(exchange);
  LRVX_CAPI_REQUIRE(name);
  LRVX_CAPI_REQUIRE(id_out);
  auto* reg = toRegistry(registry);
  auto result = reg->getSymbolId(exchange, name);
  if (result.has_value())
  {
    *id_out = result.value();
    return 1;
  }
  return 0;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_registry_get_symbol_name(LrvxRegistryHandle registry, uint32_t symbol_id,
                                      char* exchange_out, size_t exchange_len, char* name_out,
                                      size_t name_len)
{
  LRVX_CAPI_ENTER(registry);
  LRVX_CAPI_REQUIRE(exchange_out);
  LRVX_CAPI_REQUIRE(name_out);
  // A buffer the caller declared as holding nothing gets nothing written.
  // `exchange_len - 1` is unsigned, so zero wrapped to SIZE_MAX: strncpy
  // copied with no bound and the terminator landed at buf[SIZE_MAX], which
  // wraps to buf[-1]. Measured 136 zeroed bytes from buf-65 to buf+70, and
  // the call still reported success.
  if (exchange_len == 0 || name_len == 0)
  {
    return 0;
  }
  auto* reg = toRegistry(registry);
  auto info = reg->getSymbolInfo(symbol_id);
  if (!info.has_value())
  {
    return 0;
  }
  std::strncpy(exchange_out, info->exchange.c_str(), exchange_len - 1);
  exchange_out[exchange_len - 1] = '\0';
  std::strncpy(name_out, info->symbol.c_str(), name_len - 1);
  name_out[name_len - 1] = '\0';
  return 1;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_registry_get_symbol_tick(LrvxRegistryHandle registry, uint32_t symbol_id,
                                      double* tick_size_out, uint8_t* declared_out)
{
  LRVX_CAPI_ENTER(registry);
  LRVX_CAPI_REQUIRE(tick_size_out);
  const auto info = toRegistry(registry)->getSymbolInfo(symbol_id);
  if (!info.has_value())
  {
    return 0;
  }
  *tick_size_out = info->tickSize.toDouble();
  if (declared_out != nullptr)
  {
    *declared_out = lrvx::orderTickRaw(*info) != 0 ? 1 : 0;
  }
  return 1;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_registry_get_symbol_lot(LrvxRegistryHandle registry, uint32_t symbol_id,
                                     double* lot_size_out, uint8_t* declared_out)
{
  LRVX_CAPI_ENTER(registry);
  LRVX_CAPI_REQUIRE(lot_size_out);
  const auto info = toRegistry(registry)->getSymbolInfo(symbol_id);
  if (!info.has_value())
  {
    return 0;
  }
  const int64_t lot = lrvx::orderLotRaw(*info);
  *lot_size_out = Quantity::fromRaw(lot).toDouble();
  if (declared_out != nullptr)
  {
    *declared_out = lot != 0 ? 1 : 0;
  }
  return 1;
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_registry_symbol_count(LrvxRegistryHandle registry)
{
  LRVX_CAPI_ENTER(registry);
  return static_cast<uint32_t>(toRegistry(registry)->size());
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Strategy lifecycle
// ============================================================

// Returns NULL if the strategy cannot be constructed. BridgeStrategy's base
// throws std::invalid_argument for a SymbolId absent from the registry -- an
// easy mistake to make from a foreign runtime, where the id is just an integer
// the caller made up. Letting that propagate out of extern "C" is undefined
// behaviour, so it becomes a NULL handle the caller can test.
LrvxStrategyHandle lrvx_strategy_create(uint32_t id, const uint32_t* symbols,
                                        uint32_t num_symbols, LrvxRegistryHandle registry,
                                        LrvxStrategyCallbacks callbacks)
{
  LRVX_CAPI_ENTER(registry);
  if (num_symbols > 0)
  {
    LRVX_CAPI_REQUIRE(symbols);
  }
  // A throw from the constructor (a symbol id the registry does not hold, a
  // subscriber id that is reserved) leaves through the guard, which records
  // why before returning NULL.
  std::vector<SymbolId> syms(symbols, symbols + num_symbols);
  auto* strat = new BridgeStrategy(static_cast<SubscriberId>(id), std::move(syms),
                                   *toRegistry(registry), callbacks);
  return static_cast<LrvxStrategyHandle>(strat);
  LRVX_CAPI_LEAVE;
}

void lrvx_strategy_set_id(LrvxStrategyHandle strategy, uint32_t id)
{
  LRVX_CAPI_ENTER_VOID(strategy);
  toStrategy(strategy)->setSubscriberId(static_cast<SubscriberId>(id));
  LRVX_CAPI_LEAVE_VOID;
}

uint32_t lrvx_strategy_id(LrvxStrategyHandle strategy)
{
  LRVX_CAPI_ENTER(strategy);
  return static_cast<uint32_t>(toStrategy(strategy)->id());
  LRVX_CAPI_LEAVE;
}

LrvxStrategyHandle lrvx_strategy_create_p(uint32_t id, const uint32_t* symbols,
                                          uint32_t num_symbols, LrvxRegistryHandle registry,
                                          const LrvxStrategyCallbacks* callbacks)
{
  LRVX_CAPI_ENTER(registry);
  LrvxStrategyCallbacks cbs = callbacks ? *callbacks : LrvxStrategyCallbacks{};
  return lrvx_strategy_create(id, symbols, num_symbols, registry, cbs);
  LRVX_CAPI_LEAVE;
}

void lrvx_strategy_destroy(LrvxStrategyHandle strategy)
{
  LRVX_CAPI_ENTER_DESTROY(strategy);
  delete toStrategy(strategy);
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// Signal emission
// ============================================================

uint64_t lrvx_emit_market_buy(LrvxStrategyHandle s, uint32_t symbol, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitMarketBuy(symbol, Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_market_sell(LrvxStrategyHandle s, uint32_t symbol, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitMarketSell(symbol, Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_limit_buy(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                             int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitLimitBuy(symbol, Price::fromRaw(price_raw),
                                           Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_limit_sell(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                              int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitLimitSell(symbol, Price::fromRaw(price_raw),
                                            Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

void lrvx_emit_cancel(LrvxStrategyHandle s, uint64_t order_id)
{
  LRVX_CAPI_ENTER_VOID(s);
  toStrategy(s)->publicEmitCancel(order_id);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_emit_cancel_all(LrvxStrategyHandle s, uint32_t symbol)
{
  LRVX_CAPI_ENTER_VOID(s);
  toStrategy(s)->publicEmitCancelAll(symbol);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_emit_modify(LrvxStrategyHandle s, uint64_t order_id, int64_t new_price_raw,
                      int64_t new_qty_raw)
{
  LRVX_CAPI_ENTER_VOID(s);
  toStrategy(s)->publicEmitModify(order_id, Price::fromRaw(new_price_raw),
                                  Quantity::fromRaw(new_qty_raw));
  LRVX_CAPI_LEAVE_VOID;
}

uint64_t lrvx_emit_stop_market(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                               int64_t trigger_raw, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitStopMarket(symbol, side == 0 ? Side::BUY : Side::SELL,
                                             Price::fromRaw(trigger_raw),
                                             Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_stop_limit(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                              int64_t trigger_raw, int64_t limit_raw, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitStopLimit(symbol, side == 0 ? Side::BUY : Side::SELL,
                                            Price::fromRaw(trigger_raw),
                                            Price::fromRaw(limit_raw),
                                            Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_take_profit_market(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                      int64_t trigger_raw, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitTakeProfitMarket(symbol, side == 0 ? Side::BUY : Side::SELL,
                                                   Price::fromRaw(trigger_raw),
                                                   Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_trailing_stop(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                 int64_t offset_raw, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitTrailingStop(symbol, side == 0 ? Side::BUY : Side::SELL,
                                               Price::fromRaw(offset_raw),
                                               Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_trailing_stop_percent(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                         int32_t callback_bps, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitTrailingStopPercent(
      symbol, side == 0 ? Side::BUY : Side::SELL, callback_bps, Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_take_profit_limit(LrvxStrategyHandle s, uint32_t symbol, uint8_t side,
                                     int64_t trigger_raw, int64_t limit_raw, int64_t qty_raw)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitTakeProfitLimit(
      symbol, side == 0 ? Side::BUY : Side::SELL, Price::fromRaw(trigger_raw),
      Price::fromRaw(limit_raw), Quantity::fromRaw(qty_raw));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_limit_buy_tif(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                                 int64_t qty_raw, uint8_t time_in_force)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitLimitBuyTif(
      symbol, Price::fromRaw(price_raw), Quantity::fromRaw(qty_raw),
      static_cast<TimeInForce>(time_in_force));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_limit_sell_tif(LrvxStrategyHandle s, uint32_t symbol, int64_t price_raw,
                                  int64_t qty_raw, uint8_t time_in_force)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitLimitSellTif(
      symbol, Price::fromRaw(price_raw), Quantity::fromRaw(qty_raw),
      static_cast<TimeInForce>(time_in_force));
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_emit_close_position(LrvxStrategyHandle s, uint32_t symbol)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->publicEmitClosePosition(symbol);
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Context queries
// ============================================================

int64_t lrvx_position_raw(LrvxStrategyHandle s, uint32_t symbol)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->position(symbol).raw();
  LRVX_CAPI_LEAVE;
}

int64_t lrvx_best_bid_raw(LrvxStrategyHandle s, uint32_t symbol)
{
  LRVX_CAPI_ENTER(s);
  const auto& bid = toStrategy(s)->ctx(symbol).touchBid;
  return bid ? bid->price.raw() : 0;
  LRVX_CAPI_LEAVE;
}

int64_t lrvx_best_ask_raw(LrvxStrategyHandle s, uint32_t symbol)
{
  LRVX_CAPI_ENTER(s);
  const auto& ask = toStrategy(s)->ctx(symbol).touchAsk;
  return ask ? ask->price.raw() : 0;
  LRVX_CAPI_LEAVE;
}

int64_t lrvx_mid_price_raw(LrvxStrategyHandle s, uint32_t symbol)
{
  LRVX_CAPI_ENTER(s);
  auto mid = toStrategy(s)->ctx(symbol).touchMid();
  return mid ? mid->raw() : 0;
  LRVX_CAPI_LEAVE;
}

// The three above cannot separate "no quote" from a best quote of exactly 0.0:
// both come back as a raw of 0, and a book that quotes through zero reaches
// that price. These carry the presence flag in the return value instead.
uint8_t lrvx_best_bid_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out)
{
  LRVX_CAPI_ENTER(s);
  const auto& bid = toStrategy(s)->ctx(symbol).touchBid;
  if (!bid)
  {
    return 0;
  }
  if (price_out)
  {
    *price_out = bid->price.raw();
  }
  return 1;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_best_ask_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out)
{
  LRVX_CAPI_ENTER(s);
  const auto& ask = toStrategy(s)->ctx(symbol).touchAsk;
  if (!ask)
  {
    return 0;
  }
  if (price_out)
  {
    *price_out = ask->price.raw();
  }
  return 1;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_mid_price_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out)
{
  LRVX_CAPI_ENTER(s);
  auto mid = toStrategy(s)->ctx(symbol).touchMid();
  if (!mid)
  {
    return 0;
  }
  if (price_out)
  {
    *price_out = mid->raw();
  }
  return 1;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_entry_price_raw_opt(LrvxStrategyHandle s, uint32_t symbol, int64_t* price_out)
{
  LRVX_CAPI_ENTER(s);
  const auto& entry = toStrategy(s)->ctx(symbol).entryPrice;
  if (!entry)
  {
    return 0;
  }
  if (price_out)
  {
    *price_out = entry->raw();
  }
  return 1;
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_bars_in_position(LrvxStrategyHandle s, uint32_t symbol)
{
  LRVX_CAPI_ENTER(s);
  return toStrategy(s)->ctx(symbol).barsInPosition;
  LRVX_CAPI_LEAVE;
}

void lrvx_get_symbol_context(LrvxStrategyHandle s, uint32_t symbol, LrvxSymbolContext* out)
{
  LRVX_CAPI_ENTER_VOID(s);
  const auto& c = toStrategy(s)->ctx(symbol);
  out->symbol_id = c.symbolId;
  out->position_raw = c.position.raw();
  out->has_avg_entry_price = c.avgEntryPrice ? 1u : 0u;
  out->avg_entry_price_raw = c.avgEntryPrice ? c.avgEntryPrice->raw() : 0;
  out->last_trade_price_raw = c.lastTradePrice.raw();
  out->last_update_ns = c.lastUpdateNs;
  out->last_touch_ns = c.lastTouchNs;

  // The touch, same as BridgeStrategy::toBookSnapshot. The flags say whether
  // a side has a quote; the price fields cannot, since a book may be quoted
  // at exactly zero, and a size of 0 is reserved for an empty side.
  out->book.has_bid = c.touchBid ? 1u : 0u;
  out->book.has_ask = c.touchAsk ? 1u : 0u;
  out->book.bid_price_raw = c.touchBid ? c.touchBid->price.raw() : 0;
  out->book.bid_qty_raw = c.touchBid ? c.touchBid->quantity.raw() : 0;
  out->book.ask_price_raw = c.touchAsk ? c.touchAsk->price.raw() : 0;
  out->book.ask_qty_raw = c.touchAsk ? c.touchAsk->quantity.raw() : 0;
  auto mid = c.touchMid();
  out->book.mid_raw = mid ? mid->raw() : 0;
  out->book.spread_raw =
      (c.touchBid && c.touchAsk) ? (c.touchAsk->price.raw() - c.touchBid->price.raw()) : 0;
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// Fixed-point conversion
// ============================================================

int64_t lrvx_price_from_double(double value)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return Price::fromDouble(value).raw();
  LRVX_CAPI_LEAVE;
}

double lrvx_price_to_double(int64_t raw)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return Price::fromRaw(raw).toDouble();
  LRVX_CAPI_LEAVE;
}

int64_t lrvx_quantity_from_double(double value)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return Quantity::fromDouble(value).raw();
  LRVX_CAPI_LEAVE;
}

double lrvx_quantity_to_double(int64_t raw)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return Quantity::fromRaw(raw).toDouble();
  LRVX_CAPI_LEAVE;
}

// ============================================================
// History
// ============================================================

namespace
{

History* toHistory(LrvxHistoryHandle h) { return static_cast<History*>(h); }

}  // namespace

LrvxHistoryHandle lrvx_history_create(uint32_t capacity)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  if (capacity == 0)
  {
    throw std::invalid_argument("History capacity must be >= 1");
  }
  return static_cast<LrvxHistoryHandle>(new History(capacity));
  LRVX_CAPI_LEAVE;
}

void lrvx_history_destroy(LrvxHistoryHandle h)
{
  LRVX_CAPI_ENTER_DESTROY(h);
  delete toHistory(h);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_history_push(LrvxHistoryHandle h, double value)
{
  LRVX_CAPI_ENTER_VOID(h);
  toHistory(h)->push(value);
  LRVX_CAPI_LEAVE_VOID;
}

double lrvx_history_get(LrvxHistoryHandle h, uint32_t index)
{
  LRVX_CAPI_ENTER(h);
  return toHistory(h)->at(index);
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_history_size(LrvxHistoryHandle h)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<uint32_t>(toHistory(h)->size());
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_history_capacity(LrvxHistoryHandle h)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<uint32_t>(toHistory(h)->capacity());
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_history_full(LrvxHistoryHandle h)
{
  LRVX_CAPI_ENTER(h);
  return toHistory(h)->full() ? 1 : 0;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_crossed_above(double a_prev, double a, double b_prev, double b)
{
  return crossedAbove(a_prev, a, b_prev, b) ? 1 : 0;
}

uint8_t lrvx_crossed_below(double a_prev, double a, double b_prev, double b)
{
  return crossedBelow(a_prev, a, b_prev, b) ? 1 : 0;
}

// ============================================================
// Order book
// ============================================================

struct LrvxBookImpl
{
  NLevelOrderBook<8192> book;
  explicit LrvxBookImpl(double tickSize) : book(Price::fromDouble(tickSize)) {}
};

// ============================================================
// Simulated executor
// ============================================================

// A LrvxSimulatedExecutorHandle points at this wrapper, never at the
// SimulatedExecutor itself: every lrvx_simulated_executor_* function reaches
// `executor` through it, and the engine object sits at a non-zero offset
// inside. Handing out the engine object instead read every field sixteen
// bytes off -- fill counts came back as billions, advancing the clock
// overwrote the executor's own header, and submitting an order crashed.
//
// The members are references so a wrapper can either own the pair or borrow
// one that a VenueStack owns, without every call site having to know which.
struct LrvxSimulatedExecutorImpl
{
 private:
  // Declared first so they are constructed before the references bind.
  std::unique_ptr<SimulatedClock> _ownedClock;
  std::unique_ptr<SimulatedExecutor> _ownedExecutor;

 public:
  SimulatedClock& clock;
  SimulatedExecutor& executor;

  LrvxSimulatedExecutorImpl()
      : _ownedClock(std::make_unique<SimulatedClock>()),
        _ownedExecutor(std::make_unique<SimulatedExecutor>(*_ownedClock)),
        clock(*_ownedClock),
        executor(*_ownedExecutor)
  {
  }

  LrvxSimulatedExecutorImpl(SimulatedClock& borrowedClock, SimulatedExecutor& borrowedExecutor)
      : clock(borrowedClock), executor(borrowedExecutor)
  {
  }
};

LrvxSimulatedExecutorHandle lrvx_simulated_executor_create(void)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return new LrvxSimulatedExecutorImpl();
  LRVX_CAPI_LEAVE;
}

void lrvx_simulated_executor_destroy(LrvxSimulatedExecutorHandle executor)
{
  LRVX_CAPI_ENTER_DESTROY(executor);
  delete static_cast<LrvxSimulatedExecutorImpl*>(executor);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_simulated_executor_submit_order(LrvxSimulatedExecutorHandle h, uint64_t id, uint8_t side, double price,
                                          double quantity, uint8_t order_type, uint32_t symbol)
{
  LRVX_CAPI_ENTER_VOID(h);
  auto* impl = static_cast<LrvxSimulatedExecutorImpl*>(h);
  Order order{};
  order.id = id;
  order.side = side == 0 ? Side::BUY : Side::SELL;
  order.price = Price::fromDouble(price);
  order.quantity = Quantity::fromDouble(quantity);
  order.type = static_cast<OrderType>(order_type);
  order.symbol = symbol;
  impl->executor.submitOrder(order);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_simulated_executor_submit_bracket(LrvxSimulatedExecutorHandle h, uint64_t bracket_id,
                                            uint32_t symbol, uint8_t entry_side,
                                            uint8_t entry_type, double entry_price,
                                            double quantity, uint8_t tp_side, uint8_t tp_type,
                                            double tp_price, uint8_t stop_side,
                                            uint8_t stop_type, double stop_trigger_price)
{
  LRVX_CAPI_ENTER_VOID(h);
  BracketOrder b;
  b.bracketId = bracket_id;
  b.symbol = symbol;
  b.entry.side = entry_side == 0 ? Side::BUY : Side::SELL;
  b.entry.type = static_cast<OrderType>(entry_type);
  b.entry.price = Price::fromDouble(entry_price);
  b.entry.quantity = Quantity::fromDouble(quantity);
  b.takeProfit.side = tp_side == 0 ? Side::BUY : Side::SELL;
  b.takeProfit.type = static_cast<OrderType>(tp_type);
  b.takeProfit.price = Price::fromDouble(tp_price);
  b.takeProfit.quantity = Quantity::fromDouble(quantity);
  b.stop.side = stop_side == 0 ? Side::BUY : Side::SELL;
  b.stop.type = static_cast<OrderType>(stop_type);
  b.stop.triggerPrice = Price::fromDouble(stop_trigger_price);
  b.stop.quantity = Quantity::fromDouble(quantity);
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.submitBracket(b);
  LRVX_CAPI_LEAVE_VOID;
}

uint8_t lrvx_simulated_executor_bracket_state(LrvxSimulatedExecutorHandle h, uint64_t bracket_id)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<uint8_t>(
      static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.bracketStatus(bracket_id).state);
  LRVX_CAPI_LEAVE;
}

void lrvx_simulated_executor_on_bar(LrvxSimulatedExecutorHandle h, uint32_t symbol, double close_price)
{
  LRVX_CAPI_ENTER_VOID(h);
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.onBar(symbol, Price::fromDouble(close_price));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_simulated_executor_advance_clock(LrvxSimulatedExecutorHandle h, int64_t timestamp_ns)
{
  LRVX_CAPI_ENTER_VOID(h);
  static_cast<LrvxSimulatedExecutorImpl*>(h)->clock.advanceTo(UnixNanos::fromRaw(timestamp_ns));
  LRVX_CAPI_LEAVE_VOID;
}

uint32_t lrvx_simulated_executor_fill_count(LrvxSimulatedExecutorHandle h)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<uint32_t>(static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.fills().size());
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Bar aggregation
// ============================================================

static LrvxBar toLrvxBar(const Bar& bar)
{
  return {bar.startTime.time_since_epoch().count(),
          bar.endTime.time_since_epoch().count(),
          bar.open.raw(),
          bar.high.raw(),
          bar.low.raw(),
          bar.close.raw(),
          bar.volume.raw(),
          bar.buyVolume.raw(),
          static_cast<uint32_t>(bar.tradeCount.raw()),
          static_cast<uint8_t>(bar.reason)};
}

// The batch aggregation. The steps are OpenBar's (lrvx/aggregator/open_bar.h),
// shared with BarAggregator, MultiTimeframeAggregator and the Python batch
// function, so it agrees with them bar for bar.
template <typename Policy>
static uint32_t doAggregateC(Policy& policy, const int64_t* ts, const double* px,
                             const double* qty, const uint8_t* ib, size_t n, LrvxBar* bars_out,
                             uint32_t max_bars)
{
  uint32_t count = 0;

  // Reports the true total even past max_bars so a caller that sized its
  // buffer to the trade count can tell the result was truncated and retry.
  const auto writeBar = [&](const Bar& bar, InstrumentType)
  {
    if (count < max_bars)
    {
      bars_out[count] = toLrvxBar(bar);
    }
    count++;
  };

  OpenBar open;
  DroppedTradeCounts dropped;
  for (size_t i = 0; i < n; ++i)
  {
    TradeEvent trade;
    trade.trade.price = Price::fromDouble(px[i]);
    trade.trade.quantity = Quantity::fromDouble(qty[i]);
    trade.trade.isBuy = (ib[i] != 0);
    trade.trade.exchangeTsNs = UnixNanos::fromRaw(ts[i]);
    trade.trade.symbol = 1;
    trade.trade.instrument = InstrumentType::Spot;
    open.add(policy, trade, dropped, writeBar);
  }
  // A trade still held as far ahead is applied when the input ends; the bar
  // left open after it is not returned.
  open.finish(policy, dropped, writeBar);
  return count;
}

uint32_t lrvx_aggregate_time_bars(const int64_t* ts, const double* px, const double* qty,
                                  const uint8_t* ib, size_t len, double interval_seconds,
                                  LrvxBar* bars_out, uint32_t max_bars)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  auto policy = TimeBarPolicy::fromCallerSeconds(interval_seconds);
  return doAggregateC(policy, ts, px, qty, ib, len, bars_out, max_bars);
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Multi-timeframe alignment helpers
// ============================================================

static void writeLrvxBar(const Bar& bar, LrvxBar* out)
{
  *out = toLrvxBar(bar);
}

uint8_t lrvx_strategy_last_closed_bar(LrvxStrategyHandle s, uint32_t symbol,
                                      uint8_t bar_type, uint64_t param, LrvxBar* out)
{
  LRVX_CAPI_ENTER(s);
  auto bar = toStrategy(s)->lastClosedBar(symbol, static_cast<BarType>(bar_type), param);
  if (!bar || !out)
  {
    return 0;
  }
  writeLrvxBar(*bar, out);
  return 1;
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_strategy_last_n_closed_bars(LrvxStrategyHandle s, uint32_t symbol,
                                          uint8_t bar_type, uint64_t param,
                                          LrvxBar* bars_out, uint32_t max_bars)
{
  LRVX_CAPI_ENTER(s);
  if (!bars_out || max_bars == 0)
  {
    return 0;
  }
  auto bars = toStrategy(s)->lastNClosedBars(symbol, static_cast<BarType>(bar_type),
                                             param, static_cast<size_t>(max_bars));
  uint32_t count = static_cast<uint32_t>(std::min<size_t>(bars.size(), max_bars));
  for (uint32_t i = 0; i < count; ++i)
  {
    writeLrvxBar(bars[i], &bars_out[i]);
  }
  return count;
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_strategy_get_bar_ring_capacity(LrvxStrategyHandle s)
{
  LRVX_CAPI_ENTER(s);
  return static_cast<uint32_t>(toStrategy(s)->barRingCapacity());
  LRVX_CAPI_LEAVE;
}

void lrvx_strategy_set_bar_ring_capacity(LrvxStrategyHandle s, uint32_t capacity)
{
  LRVX_CAPI_ENTER_VOID(s);
  toStrategy(s)->setBarRingCapacity(static_cast<size_t>(capacity));
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// Executor fill access
// ============================================================

uint32_t lrvx_simulated_executor_get_fills(LrvxSimulatedExecutorHandle h, LrvxFill* fills_out, uint32_t max_fills)
{
  LRVX_CAPI_ENTER(h);
  auto& fills = static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.fills();
  uint32_t count = static_cast<uint32_t>(std::min(fills.size(), static_cast<size_t>(max_fills)));
  for (uint32_t i = 0; i < count; i++)
  {
    fills_out[i].order_id = fills[i].orderId;
    fills_out[i].symbol = fills[i].symbol;
    fills_out[i].side = fills[i].side == Side::BUY ? 0 : 1;
    fills_out[i].price_raw = fills[i].price.raw();
    fills_out[i].quantity_raw = fills[i].quantity.raw();
    fills_out[i].timestamp_ns = fills[i].timestampNs.raw();
  }
  return count;
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Data writer
// ============================================================

LrvxDataWriterHandle lrvx_data_writer_create(const char* output_dir, uint64_t max_segment_mb,
                                             uint8_t exchange_id)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(output_dir);
  replay::WriterConfig cfg;
  cfg.output_dir = output_dir;
  cfg.max_segment_bytes = replay::segmentBytesFromMb(max_segment_mb);
  cfg.exchange_id = exchange_id;
  return new replay::BinaryLogWriter(cfg);
  LRVX_CAPI_LEAVE;
}

void lrvx_data_writer_destroy(LrvxDataWriterHandle h)
{
  LRVX_CAPI_ENTER_DESTROY(h);
  auto* w = static_cast<replay::BinaryLogWriter*>(h);
  w->close();
  delete w;
  LRVX_CAPI_LEAVE_VOID;
}

uint8_t lrvx_data_writer_write_trade(LrvxDataWriterHandle h, int64_t exchange_ts_ns,
                                     int64_t recv_ts_ns, double price, double qty,
                                     uint64_t trade_id, uint32_t symbol_id, uint8_t side)
{
  LRVX_CAPI_ENTER(h);
  replay::TradeRecord tr{};
  tr.exchange_ts_ns = exchange_ts_ns;
  tr.recv_ts_ns = recv_ts_ns;
  tr.price_raw = Price::fromDouble(price).raw();
  tr.qty_raw = Quantity::fromDouble(qty).raw();
  tr.trade_id = trade_id;
  tr.symbol_id = symbol_id;
  tr.side = side;
  return static_cast<replay::BinaryLogWriter*>(h)->writeTrade(tr) ? 1 : 0;
  LRVX_CAPI_LEAVE;
}

static void throwOnLoss(const replay::BinaryLogWriter& writer)
{
  if (writer.failed())
  {
    throw LrvxError("E_IO_002", writer.failure());
  }
}

void lrvx_data_writer_flush(LrvxDataWriterHandle h)
{
  LRVX_CAPI_ENTER_VOID(h);
  auto* writer = static_cast<replay::BinaryLogWriter*>(h);
  writer->flush();
  throwOnLoss(*writer);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_data_writer_close(LrvxDataWriterHandle h)
{
  LRVX_CAPI_ENTER_VOID(h);
  auto* writer = static_cast<replay::BinaryLogWriter*>(h);
  writer->close();
  throwOnLoss(*writer);
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// Data reader
// ============================================================

LrvxDataReaderHandle lrvx_data_reader_create(const char* data_dir)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(data_dir);
  replay::ReaderConfig cfg;
  cfg.data_dir = data_dir;
  return new replay::BinaryLogReader(cfg);
  LRVX_CAPI_LEAVE;
}

void lrvx_data_reader_destroy(LrvxDataReaderHandle h)
{
  LRVX_CAPI_ENTER_DESTROY(h);
  delete static_cast<replay::BinaryLogReader*>(h);
  LRVX_CAPI_LEAVE_VOID;
}

uint64_t lrvx_data_reader_count(LrvxDataReaderHandle h)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<replay::BinaryLogReader*>(h)->count();
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Order book level access
// ============================================================

uint32_t lrvx_book_get_bids(LrvxBookHandle h, double* prices_out, double* qtys_out,
                            uint32_t max_levels)
{
  LRVX_CAPI_ENTER(h);
  auto levels = static_cast<LrvxBookImpl*>(h)->book.getBidLevels(max_levels);
  uint32_t count = static_cast<uint32_t>(levels.size());
  for (uint32_t i = 0; i < count; i++)
  {
    prices_out[i] = levels[i].price.toDouble();
    qtys_out[i] = levels[i].quantity.toDouble();
  }
  return count;
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Segment operations
// ============================================================

// A segment that fails its checks is an answer; one that could not be read at
// all is an error, and the reason goes to lrvx_last_error_message. The
// validator's message names the file.
static void noteUnreadable(const char* fn, const std::vector<replay::ValidationIssue>& issues)
{
  for (const auto& issue : issues)
  {
    if (issue.type != replay::IssueType::FileNotFound &&
        issue.type != replay::IssueType::FileReadError)
    {
      continue;
    }
    lrvxCapiNoteException(fn, issue.message.c_str());
    return;
  }
}

uint8_t lrvx_segment_validate(const char* path)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(path);
  replay::SegmentValidator validator;
  auto result = validator.validate(path);
  noteUnreadable(__func__, result.issues);
  return result.valid ? 1 : 0;
  LRVX_CAPI_LEAVE;
}

// "a; b; c"
static std::string joinErrors(const std::vector<std::string>& errors, std::string_view separator)
{
  std::string out;
  for (const auto& e : errors)
  {
    if (!out.empty())
    {
      out += separator;
    }
    out += e;
  }
  return out;
}

uint8_t lrvx_segment_merge(const char* input_dir, const char* output_path)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_dir);
  LRVX_CAPI_REQUIRE(output_path);
  replay::MergeConfig cfg;
  cfg.output_dir = output_path;
  std::error_code ec;
  if (replay::isSegmentExtension(cfg.output_dir.extension().string()) &&
      !std::filesystem::is_directory(cfg.output_dir, ec))
  {
    cfg.output_name = cfg.output_dir.filename().string();
    cfg.output_dir.remove_filename();
  }
  auto result = replay::SegmentOps::mergeDirectory(input_dir, cfg);
  if (result.segments_merged == 0)
  {
    std::string why =
        result.errors.empty() ? "no segment was merged" : joinErrors(result.errors, "; ");
    if (why.find(input_dir) == std::string::npos)
    {
      why += ": ";
      why += input_dir;
    }
    lrvxCapiNoteException(__func__, why.c_str());
  }
  else if (!result.errors.empty())
  {
    // Not a success, as MergeResult::success says: the output is short. What
    // could be read was written; the inputs that did not open or are damaged
    // are named here, each as the merge reported it.
    const std::string why = "merged " + std::to_string(result.segments_merged) +
                            " segment(s); errors: " + joinErrors(result.errors, "; ");
    lrvxCapiNoteException(__func__, why.c_str());
  }
  else if (!result.success)
  {
    const std::string why = "merged " + std::to_string(result.segments_merged) +
                            " segment(s) that hold no event: " + input_dir;
    lrvxCapiNoteException(__func__, why.c_str());
  }
  return result.success ? 1 : 0;
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Backtest: slippage, queue, result, metrics, equity curve
// ============================================================

namespace
{
// "0 (none), 1 (fixed_ticks), 2 (fixed_bps), 3 (volume_impact)"
std::string slippageModelCodeList()
{
  std::string out;
  for (int32_t code = 0; const auto m = slippageModelFromCode(code); ++code)
  {
    if (code > 0)
    {
      out += ", ";
    }
    out += std::to_string(code) + " (" + slippageModelName(*m) + ")";
  }
  return out;
}

// An out-of-range model code is refused (the setter records the error and
// leaves the executor as it was) rather than read as some other model.
SlippageProfile makeSlippageProfile(int32_t model, int32_t ticks, double tick_size,
                                    double bps, double impact_coeff)
{
  const std::optional<SlippageModel> parsed = slippageModelFromCode(model);
  if (!parsed)
  {
    throw std::invalid_argument("slippage model must be one of " + slippageModelCodeList() +
                                "; got " + std::to_string(model));
  }
  SlippageProfile prof;
  prof.model = *parsed;
  prof.ticks = ticks;
  prof.tickSize = (tick_size > 0.0) ? Price::fromDouble(tick_size) : Price{};
  prof.bps = bps;
  prof.impactCoeff = impact_coeff;
  return prof;
}
}  // namespace

void lrvx_simulated_executor_set_default_slippage(LrvxSimulatedExecutorHandle h, int32_t model, int32_t ticks,
                                                  double tick_size, double bps, double impact_coeff)
{
  LRVX_CAPI_ENTER_VOID(h);
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.setDefaultSlippage(
      makeSlippageProfile(model, ticks, tick_size, bps, impact_coeff));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_simulated_executor_set_symbol_slippage(LrvxSimulatedExecutorHandle h, uint32_t symbol, int32_t model,
                                                 int32_t ticks, double tick_size, double bps,
                                                 double impact_coeff)
{
  LRVX_CAPI_ENTER_VOID(h);
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.setSymbolSlippage(
      symbol, makeSlippageProfile(model, ticks, tick_size, bps, impact_coeff));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_simulated_executor_set_queue_model(LrvxSimulatedExecutorHandle h, int32_t model, uint32_t depth)
{
  LRVX_CAPI_ENTER_VOID(h);
  // An out-of-range code is refused, like a slippage model code, and the
  // model installed before stays.
  const std::optional<QueueModel> parsed = queueModelFromCode(model);
  if (!parsed)
  {
    std::string codes;
    for (int32_t code = 0; const auto m = queueModelFromCode(code); ++code)
    {
      codes += (code > 0 ? ", " : "") + std::to_string(code) + " (" + queueModelName(*m) + ")";
    }
    throw std::invalid_argument("queue model must be one of " + codes + "; got " +
                                std::to_string(model));
  }
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.setQueueModel(*parsed, depth);
  LRVX_CAPI_LEAVE_VOID;
}

// ====== Rate-limit policy bridging ======

#include "lrvx/backtest/rate_limit_policy.h"
#include "lrvx/backtest/venue_availability.h"

void lrvx_simulated_executor_on_trade_qty(LrvxSimulatedExecutorHandle h, uint32_t symbol, double price,
                                          double quantity, uint8_t is_buy)
{
  LRVX_CAPI_ENTER_VOID(h);
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.onTrade(
      symbol, Price::fromDouble(price), Quantity::fromDouble(quantity), is_buy != 0);
  LRVX_CAPI_LEAVE_VOID;
}

// Build the (at most one level per side) book a touch frame carries and
// hand it to the executor. Replacing the ladder with a one-level book here
// would price every taker as if the book were one level deep, so both C
// entry points below land on SimulatedExecutor::onTopOfBook.
static void simTopOfBook(LrvxSimulatedExecutorHandle h, uint32_t symbol, bool has_bid,
                         double bid_price, double bid_qty, bool has_ask, double ask_price,
                         double ask_qty)
{
  std::pmr::monotonic_buffer_resource pool(256);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);
  if (has_bid)
  {
    bids.emplace_back(Price::fromDouble(bid_price), Quantity::fromDouble(bid_qty));
  }
  if (has_ask)
  {
    asks.emplace_back(Price::fromDouble(ask_price), Quantity::fromDouble(ask_qty));
  }
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.onTopOfBook(symbol, bids, asks);
}

void lrvx_simulated_executor_on_best_levels(LrvxSimulatedExecutorHandle h, uint32_t symbol, double bid_price,
                                            double bid_qty, double ask_price, double ask_qty)
{
  LRVX_CAPI_ENTER_VOID(h);
  simTopOfBook(h, symbol, true, bid_price, bid_qty, true, ask_price, ask_qty);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_simulated_executor_on_top_of_book(LrvxSimulatedExecutorHandle h, uint32_t symbol,
                                            uint8_t has_bid, double bid_price, double bid_qty,
                                            uint8_t has_ask, double ask_price, double ask_qty)
{
  LRVX_CAPI_ENTER_VOID(h);
  simTopOfBook(h, symbol, has_bid != 0, bid_price, bid_qty, has_ask != 0, ask_price,
               ask_qty);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_simulated_executor_on_book_snapshot(LrvxSimulatedExecutorHandle h, uint32_t symbol,
                                              const double* bid_prices, const double* bid_qtys,
                                              uint32_t n_bids, const double* ask_prices,
                                              const double* ask_qtys, uint32_t n_asks)
{
  LRVX_CAPI_ENTER_VOID(h);
  std::pmr::monotonic_buffer_resource pool(1024);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);
  bids.reserve(n_bids);
  asks.reserve(n_asks);
  for (uint32_t i = 0; i < n_bids; ++i)
  {
    bids.emplace_back(Price::fromDouble(bid_prices[i]), Quantity::fromDouble(bid_qtys[i]));
  }
  for (uint32_t i = 0; i < n_asks; ++i)
  {
    asks.emplace_back(Price::fromDouble(ask_prices[i]), Quantity::fromDouble(ask_qtys[i]));
  }
  static_cast<LrvxSimulatedExecutorImpl*>(h)->executor.onBookUpdate(symbol, bids, asks);
  LRVX_CAPI_LEAVE_VOID;
}

struct LrvxBacktestResultImpl
{
  BacktestConfig config;
  std::unique_ptr<BacktestResult> result;
};

LrvxBacktestResultHandle lrvx_backtest_result_create(double initial_capital, double fee_rate,
                                                     uint8_t use_percentage_fee,
                                                     double fixed_fee_per_trade,
                                                     double risk_free_rate,
                                                     double annualization_factor)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  auto* impl = new LrvxBacktestResultImpl();
  impl->config.initialCapital = initial_capital;
  impl->config.feeRate = fee_rate;
  impl->config.usePercentageFee = use_percentage_fee != 0;
  impl->config.fixedFeePerTrade = fixed_fee_per_trade;
  impl->config.riskFreeRate = risk_free_rate;
  impl->config.metricsAnnualizationFactor =
      (annualization_factor > 0.0) ? annualization_factor : 252.0;
  impl->result = std::make_unique<BacktestResult>(impl->config);
  return impl;
  LRVX_CAPI_LEAVE;
}

void lrvx_backtest_result_destroy(LrvxBacktestResultHandle h)
{
  LRVX_CAPI_ENTER_DESTROY(h);
  delete static_cast<LrvxBacktestResultImpl*>(h);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_backtest_result_record_fill(LrvxBacktestResultHandle h, uint64_t order_id,
                                      uint32_t symbol, uint8_t side, double price,
                                      double quantity, int64_t timestamp_ns)
{
  LRVX_CAPI_ENTER_VOID(h);
  Fill fill{};
  fill.orderId = order_id;
  fill.symbol = symbol;
  fill.side = (side == 0) ? Side::BUY : Side::SELL;
  fill.price = Price::fromDouble(price);
  fill.quantity = Quantity::fromDouble(quantity);
  fill.timestampNs = UnixNanos::fromRaw(timestamp_ns);
  static_cast<LrvxBacktestResultImpl*>(h)->result->recordFill(fill);
  LRVX_CAPI_LEAVE_VOID;
}

namespace
{
// Every field LrvxBacktestStats declares, so no caller reads what an earlier
// call or an uninitialised buffer left there.
void fillStatsStruct(const BacktestStats& s, LrvxBacktestStats* out)
{
  out->totalTrades = s.totalTrades;
  out->winningTrades = s.winningTrades;
  out->losingTrades = s.losingTrades;
  out->maxConsecutiveWins = s.maxConsecutiveWins;
  out->maxConsecutiveLosses = s.maxConsecutiveLosses;
  out->initialCapital = s.initialCapital;
  out->finalCapital = s.finalCapital;
  out->totalPnl = s.totalPnl;
  out->totalFees = s.totalFees;
  out->netPnl = s.netPnl;
  out->grossProfit = s.grossProfit;
  out->grossLoss = s.grossLoss;
  out->maxDrawdown = s.maxDrawdown;
  out->maxDrawdownPct = s.maxDrawdownPct;
  out->winRate = s.winRate;
  out->profitFactor = s.profitFactor;
  out->avgWin = s.avgWin;
  out->avgLoss = s.avgLoss;
  out->avgWinLossRatio = s.avgWinLossRatio;
  out->avgTradeDurationNs = s.avgTradeDurationNs;
  out->medianTradeDurationNs = s.medianTradeDurationNs;
  out->maxTradeDurationNs = s.maxTradeDurationNs;
  out->sharpeRatio = s.sharpeRatio;
  out->sortinoRatio = s.sortinoRatio;
  out->calmarRatio = s.calmarRatio;
  out->timeWeightedReturn = s.timeWeightedReturn;
  out->returnPct = s.returnPct;
  out->startTimeNs = s.startTimeNs.raw();
  out->endTimeNs = s.endTimeNs.raw();
  // Record counts belong to a run, not to a result: a runner overwrites
  // these with what its run read.
  out->optionQuoteCount = 0;
  out->poolStateCount = 0;
}

// The symbol a bar run is for. No name means the registry's first symbol. A
// name the registry does not hold is refused: resolving it to id 0 ran the
// whole backtest against a symbol nobody registered.
uint32_t resolveRunSymbol(const SymbolRegistry* registry, const char* symbol)
{
  const auto all = registry->getAllSymbols();
  if (symbol == nullptr || symbol[0] == '\0')
  {
    return all.empty() ? 0 : all.front().id;
  }
  for (const auto& info : all)
  {
    if (info.symbol == symbol)
    {
      return info.id;
    }
  }
  throw std::invalid_argument(std::string("symbol '") + symbol + "' is not registered");
}

}  // namespace

void lrvx_backtest_result_stats(LrvxBacktestResultHandle h, LrvxBacktestStats* out)
{
  LRVX_CAPI_ENTER_VOID(h);
  if (!out)
  {
    return;
  }
  fillStatsStruct(static_cast<LrvxBacktestResultImpl*>(h)->result->computeStats(), out);
  LRVX_CAPI_LEAVE_VOID;
}

uint32_t lrvx_backtest_result_equity_curve(LrvxBacktestResultHandle h, LrvxEquityPoint* out,
                                           uint32_t max_points)
{
  LRVX_CAPI_ENTER(h);
  const auto& curve = static_cast<LrvxBacktestResultImpl*>(h)->result->equityCurve();
  const uint32_t total = static_cast<uint32_t>(curve.size());
  if (!out)
  {
    return total;
  }
  const uint32_t n = (total < max_points) ? total : max_points;
  for (uint32_t i = 0; i < n; ++i)
  {
    out[i].timestamp_ns = curve[i].timestampNs.raw();
    out[i].equity = curve[i].equity;
    out[i].drawdown_pct = curve[i].drawdownPct;
  }
  return n;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_backtest_result_write_equity_curve_csv(LrvxBacktestResultHandle h, const char* path)
{
  LRVX_CAPI_ENTER(h);
  if (!path)
  {
    return 0;
  }
  return static_cast<LrvxBacktestResultImpl*>(h)->result->writeEquityCurveCsv(path) ? 1 : 0;
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_backtest_result_trades(LrvxBacktestResultHandle h, LrvxBacktestTrade* out,
                                     uint32_t max_trades)
{
  LRVX_CAPI_ENTER(h);
  const auto& trades = static_cast<LrvxBacktestResultImpl*>(h)->result->trades();
  const uint32_t total = static_cast<uint32_t>(trades.size());
  if (!out)
  {
    return total;
  }
  const uint32_t n = (total < max_trades) ? total : max_trades;
  for (uint32_t i = 0; i < n; ++i)
  {
    const auto& t = trades[i];
    out[i].symbol = static_cast<uint32_t>(t.symbol);
    out[i].side = static_cast<uint8_t>(t.side);
    out[i].entry_price = t.entryPrice.toDouble();
    out[i].exit_price = t.exitPrice.toDouble();
    out[i].quantity = t.quantity.toDouble();
    out[i].entry_time_ns = t.entryTimeNs.raw();
    out[i].exit_time_ns = t.exitTimeNs.raw();
    out[i].pnl = t.pnl.toDouble();
    out[i].fee = t.fee.toDouble();
  }
  return n;
  LRVX_CAPI_LEAVE;
}

void lrvx_backtest_result_mark_price(LrvxBacktestResultHandle h, uint32_t symbol, double price)
{
  LRVX_CAPI_ENTER_VOID(h);
  static_cast<LrvxBacktestResultImpl*>(h)->result->markPrice(symbol, Price::fromDouble(price));
  LRVX_CAPI_LEAVE_VOID;
}

double lrvx_backtest_result_unrealized_pnl(LrvxBacktestResultHandle h)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<LrvxBacktestResultImpl*>(h)->result->computeStats().unrealizedPnl;
  LRVX_CAPI_LEAVE;
}

double lrvx_backtest_result_final_equity(LrvxBacktestResultHandle h)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<LrvxBacktestResultImpl*>(h)->result->computeStats().finalEquity;
  LRVX_CAPI_LEAVE;
}

uint32_t lrvx_backtest_result_open_positions(LrvxBacktestResultHandle h,
                                             LrvxBacktestOpenPosition* out,
                                             uint32_t max_positions)
{
  LRVX_CAPI_ENTER(h);
  const auto open = static_cast<LrvxBacktestResultImpl*>(h)->result->openPositions();
  const uint32_t total = static_cast<uint32_t>(open.size());
  if (!out)
  {
    return total;
  }
  const uint32_t n = (total < max_positions) ? total : max_positions;
  for (uint32_t i = 0; i < n; ++i)
  {
    const auto& p = open[i];
    out[i].symbol = static_cast<uint32_t>(p.symbol);
    out[i].side = static_cast<uint8_t>(p.side);
    out[i].quantity = p.quantity.toDouble();
    out[i].entry_price = p.entryPrice.toDouble();
    out[i].mark_price = p.markPrice.toDouble();
    out[i].unrealized_pnl = p.unrealizedPnl.toDouble();
  }
  return n;
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Segment operations (full API)
// ============================================================

static replay::CompressionType toCompression(uint8_t c)
{
  return c == 1 ? replay::CompressionType::LZ4 : replay::CompressionType::None;
}

// The merge, split and export results count what is in the output, which on a
// failure can be a part of the inputs, so they are returned as they are and
// the reason goes to lrvx_last_error_message beside them: every error the
// operation collected, joined with "; ".
template <typename Result>
static void noteSegmentOpFailure(const char* fn, const Result& r)
{
  if (!r.success)
  {
    lrvxCapiNoteException(fn, r.errors.empty() ? "failed" : joinErrors(r.errors, "; ").c_str());
  }
}

LrvxMergeResult lrvx_segment_merge_full(const char* input_paths, size_t num_paths,
                                        const char* output_dir, const char* output_name,
                                        uint8_t sort)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_paths);
  LRVX_CAPI_REQUIRE(output_dir);
  std::vector<std::filesystem::path> paths;
  const char* p = input_paths;
  for (size_t i = 0; i < num_paths; ++i)
  {
    paths.emplace_back(p);
    p += std::strlen(p) + 1;
  }
  replay::MergeConfig cfg;
  cfg.output_dir = output_dir;
  cfg.output_name = output_name ? output_name : "merged";
  cfg.sort_by_timestamp = sort != 0;
  auto r = replay::SegmentOps::merge(paths, cfg);
  noteSegmentOpFailure(__func__, r);
  return {r.success ? (uint8_t)1 : (uint8_t)0, r.segments_merged, r.events_written,
          r.bytes_written};
  LRVX_CAPI_LEAVE;
}

LrvxMergeResult lrvx_segment_merge_dir(const char* input_dir, const char* output_dir)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_dir);
  LRVX_CAPI_REQUIRE(output_dir);
  auto r = replay::quickMerge(input_dir, output_dir);
  noteSegmentOpFailure(__func__, r);
  return {r.success ? (uint8_t)1 : (uint8_t)0, r.segments_merged, r.events_written,
          r.bytes_written};
  LRVX_CAPI_LEAVE;
}

// Copies `text` into a caller's buffer, truncated to fit and always
// terminated. A NULL buffer or a zero length takes nothing.
static void copyOut(const std::string& text, char* out, size_t out_len)
{
  if (out == nullptr || out_len == 0)
  {
    return;
  }
  const size_t n = std::min(text.size(), out_len - 1);
  std::memcpy(out, text.data(), n);
  out[n] = '\0';
}

uint8_t lrvx_segment_merge_dir_report(const char* input_dir, const char* output_dir,
                                      LrvxMergeResult* result_out, char* output_path_out,
                                      size_t output_path_len, char* errors_out, size_t errors_len)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_dir);
  LRVX_CAPI_REQUIRE(output_dir);
  auto r = replay::quickMerge(input_dir, output_dir);
  noteSegmentOpFailure(__func__, r);
  if (result_out != nullptr)
  {
    *result_out = {r.success ? (uint8_t)1 : (uint8_t)0, r.segments_merged, r.events_written,
                   r.bytes_written};
  }
  copyOut(r.output_path.string(), output_path_out, output_path_len);
  copyOut(joinErrors(r.errors, "\n"), errors_out, errors_len);
  return r.success ? 1 : 0;
  LRVX_CAPI_LEAVE;
}

LrvxSplitResult lrvx_segment_split(const char* input_path, const char* output_dir, uint8_t mode,
                                   int64_t time_interval_ns, uint64_t per_file)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_path);
  LRVX_CAPI_REQUIRE(output_dir);
  replay::SplitConfig cfg;
  cfg.output_dir = output_dir;
  cfg.mode = static_cast<replay::SplitMode>(mode);
  cfg.time_interval_ns = time_interval_ns;
  (cfg.mode == replay::SplitMode::BySize ? cfg.bytes_per_file : cfg.events_per_file) = per_file;
  auto r = replay::SegmentOps::split(input_path, cfg);
  noteSegmentOpFailure(__func__, r);
  return {r.success ? (uint8_t)1 : (uint8_t)0, r.segments_created, r.events_written};
  LRVX_CAPI_LEAVE;
}

LrvxExportResult lrvx_segment_export(const char* input_path, const char* output_path,
                                     uint8_t format, int64_t from_ns, int64_t to_ns,
                                     const uint32_t* symbols, uint32_t num_symbols)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_path);
  LRVX_CAPI_REQUIRE(output_path);
  replay::ExportConfig cfg;
  cfg.output_path = output_path;
  cfg.format = static_cast<replay::ExportFormat>(format);
  if (from_ns > 0)
  {
    cfg.from_ts = from_ns;
  }
  if (to_ns > 0)
  {
    cfg.to_ts = to_ns;
  }
  if (symbols && num_symbols > 0)
  {
    cfg.symbols.insert(symbols, symbols + num_symbols);
  }
  auto r = replay::SegmentOps::exportData(input_path, cfg);
  noteSegmentOpFailure(__func__, r);
  return {r.success ? (uint8_t)1 : (uint8_t)0, r.events_exported, r.bytes_written};
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_segment_recompress(const char* input_path, const char* output_path,
                                uint8_t compression)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_path);
  LRVX_CAPI_REQUIRE(output_path);
  std::string error;
  const bool ok =
      replay::SegmentOps::recompress(input_path, output_path, toCompression(compression), &error);
  if (!ok)
  {
    lrvxCapiNoteException(__func__, error.empty() ? "failed" : error.c_str());
  }
  return ok ? 1 : 0;
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_segment_extract_symbols(const char* input_path, const char* output_path,
                                      const uint32_t* symbols, uint32_t num_symbols)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_path);
  LRVX_CAPI_REQUIRE(output_path);
  std::set<uint32_t> symSet;
  if (symbols != nullptr)
  {
    symSet.insert(symbols, symbols + num_symbols);
  }
  replay::WriterConfig wc;
  auto out = std::filesystem::path(output_path);
  wc.output_dir = out.parent_path();
  wc.output_filename = out.filename().string();
  std::string error;
  const uint64_t written =
      replay::SegmentOps::extractSymbols(input_path, output_path, symSet, wc, &error);
  if (!error.empty())
  {
    lrvxCapiNoteException(__func__, error.c_str());
  }
  return written;
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_segment_extract_time_range(const char* input_path, const char* output_path,
                                         int64_t from_ns, int64_t to_ns)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(input_path);
  LRVX_CAPI_REQUIRE(output_path);
  replay::WriterConfig wc;
  auto out = std::filesystem::path(output_path);
  wc.output_dir = out.parent_path();
  wc.output_filename = out.filename().string();
  std::string error;
  const uint64_t written = replay::SegmentOps::extractTimeRange(input_path, output_path, from_ns,
                                                                to_ns, wc, nullptr, &error);
  if (!error.empty())
  {
    lrvxCapiNoteException(__func__, error.c_str());
  }
  return written;
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Validation (full API)
// ============================================================

LrvxSegmentValidation lrvx_segment_validate_full(const char* path, uint8_t verify_crc,
                                                 uint8_t verify_timestamps)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(path);
  replay::ValidatorConfig cfg;
  cfg.verify_crc = verify_crc != 0;
  cfg.verify_timestamps = verify_timestamps != 0;
  replay::SegmentValidator validator(cfg);
  auto r = validator.validate(path);
  noteUnreadable(__func__, r.issues);
  return {r.valid ? (uint8_t)1 : (uint8_t)0,
          r.header_valid ? (uint8_t)1 : (uint8_t)0,
          r.reported_event_count,
          r.actual_event_count,
          r.has_index ? (uint8_t)1 : (uint8_t)0,
          r.index_valid ? (uint8_t)1 : (uint8_t)0,
          r.trades_found,
          r.book_updates_found,
          r.crc_errors,
          r.timestamp_anomalies};
  LRVX_CAPI_LEAVE;
}

LrvxDatasetValidation lrvx_dataset_validate(const char* data_dir)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(data_dir);
  replay::DatasetValidator validator;
  auto r = validator.validate(data_dir);
  noteUnreadable(__func__, r.issues);
  return {r.valid ? (uint8_t)1 : (uint8_t)0, r.total_segments, r.valid_segments,
          r.corrupted_segments, r.total_events, r.total_bytes,
          r.first_timestamp, r.last_timestamp};
  LRVX_CAPI_LEAVE;
}

// ============================================================
// DataReader (full API)
// ============================================================

uint64_t lrvx_data_reader_read_trades(LrvxDataReaderHandle h, LrvxTradeRecord* trades_out,
                                      uint64_t max_trades)
{
  LRVX_CAPI_ENTER(h);
  auto* reader = static_cast<replay::BinaryLogReader*>(h);
  uint64_t count = 0;
  reader->forEach(
      [&](const replay::ReplayEvent& ev) -> bool
      {
        if (ev.type == replay::EventType::Trade)
        {
          if (trades_out && count < max_trades)
          {
            trades_out[count] = {ev.trade.exchange_ts_ns, ev.trade.recv_ts_ns, ev.trade.price_raw,
                                 ev.trade.qty_raw, ev.trade.trade_id, ev.trade.symbol_id,
                                 ev.trade.side};
          }
          ++count;
        }
        return !trades_out || count < max_trades;
      });
  return count;
  LRVX_CAPI_LEAVE;
}

// Layout invariants: a struct that changes shape has to move
// LRVX_CAPI_ABI_VERSION, which the Python module compares at import.
static_assert(sizeof(LrvxBBO) == 64, "LrvxBBO must be 64 bytes");
static_assert(sizeof(LrvxBookUpdateHeader) == 48, "LrvxBookUpdateHeader must be 48 bytes");
static_assert(sizeof(LrvxLevel) == 24, "LrvxLevel must be 24 bytes");
static_assert(sizeof(LrvxReaderStats) == 13 * sizeof(uint64_t),
              "LrvxReaderStats must be 13 x u64 (ABI version 7)");
static_assert(sizeof(LrvxBacktestStats) == 31 * sizeof(uint64_t),
              "LrvxBacktestStats must be 31 x 8 bytes (ABI version 6)");
static_assert(offsetof(LrvxBacktestStats, optionQuoteCount) == 29 * sizeof(uint64_t) &&
                  offsetof(LrvxBacktestStats, poolStateCount) == 30 * sizeof(uint64_t),
              "the skipped-record counts close LrvxBacktestStats (ABI version 6)");

// ── _from variants ─────────────────────────────────────────────
// Mid-stream seek: start iterating from start_ts_ns instead of segment
// beginning. Behaviour is otherwise identical to the matching non-_from
// reader.

// ============================================================
// DataWriter (extras)
// ============================================================

LrvxWriterStats lrvx_data_writer_stats(LrvxDataWriterHandle h)
{
  LRVX_CAPI_ENTER(h);
  auto* w = static_cast<replay::BinaryLogWriter*>(h);
  auto s = w->stats();
  return {s.bytes_written, s.events_written, s.segments_created, s.trades_written};
  LRVX_CAPI_LEAVE;
}

// ============================================================
// MergedTapeReader — N-tape merged consumption
// ============================================================
namespace capi_impl
{
struct LrvxMergedTapeReaderImpl
{
  std::unique_ptr<lrvx::replay::MergedTapeReader> reader;
  // Cached result of readTrades / readBooks so two-phase count→read
  // doesn't re-merge. Cleared on first read of each kind.
  std::optional<std::vector<lrvx::replay::MergedTradeRow>> cached_trades;
  std::optional<std::pair<std::vector<lrvx::replay::MergedBookRow>,
                          std::vector<lrvx::replay::BookLevel>>>
      cached_books;

  // Owning strings for symbol_table and per-tape paths so the borrowed
  // const char* pointers we hand out stay valid for the reader's lifetime.
  std::vector<std::string> sym_exchanges;
  std::vector<std::string> sym_names;
  std::vector<std::string> tape_paths;
};
}  // namespace capi_impl

LrvxMergedTapeReaderHandle
lrvx_merged_tape_reader_create(const char* const* paths, uint32_t n_paths,
                               int64_t from_ns, int64_t to_ns,
                               const uint32_t* symbol_filter,
                               uint32_t n_filter)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(paths);
  lrvx::replay::MergedTapeReaderConfig cfg{};
  cfg.tape_dirs.reserve(n_paths);
  for (uint32_t i = 0; i < n_paths; ++i)
  {
    cfg.tape_dirs.emplace_back(paths[i] ? paths[i] : "");
  }
  if (from_ns >= 0)
  {
    cfg.from_ns = from_ns;
  }
  if (to_ns >= 0)
  {
    cfg.to_ns = to_ns;
  }
  if (symbol_filter && n_filter > 0)
  {
    cfg.symbol_filter.assign(symbol_filter, symbol_filter + n_filter);
  }

  // Construction throws on a directory that is not a tape and on overlapping
  // book streams; the guard records which.
  auto impl = std::make_unique<capi_impl::LrvxMergedTapeReaderImpl>();
  impl->reader = std::make_unique<lrvx::replay::MergedTapeReader>(std::move(cfg));
  // Cache symbol / path strings now so const char* pointers stay stable.
  for (const auto& sym : impl->reader->symbols())
  {
    impl->sym_exchanges.push_back(sym.exchange);
    impl->sym_names.push_back(sym.name);
  }
  for (const auto& t : impl->reader->perTapeStats())
  {
    impl->tape_paths.push_back(t.path.string());
  }
  return static_cast<LrvxMergedTapeReaderHandle>(impl.release());
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Partitioner
// ============================================================

LrvxPartitionerHandle lrvx_partitioner_create(const char* data_dir)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(data_dir);
  return new replay::Partitioner(std::filesystem::path(data_dir));
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Shared internals: the hook handles, LrvxRunnerImpl, LrvxLiveEngineImpl
// ============================================================

namespace capi_impl
{

// LrvxRiskManagerImpl — non-owning callback bundle. Outlives any runner /
// engine it's attached to (caller manages destruction). Thread-safe to
// invoke from multiple consumer threads concurrently as long as the user-
// supplied callback is itself thread-safe.
struct LrvxRiskManagerImpl
{
  LrvxRiskManagerCallbacks cb;
};

// Same shape, different intent. See header docs for the evaluation order.
struct LrvxKillSwitchImpl
{
  LrvxKillSwitchCallbacks cb;
};

struct LrvxOrderValidatorImpl
{
  LrvxOrderValidatorCallbacks cb;
};

// Post-emission observers. Fire after the user on_signal callback.
// Never block; return type is void.
struct LrvxPnLTrackerImpl
{
  LrvxPnLTrackerCallbacks cb;
};

struct LrvxStorageSinkImpl
{
  LrvxStorageSinkCallbacks cb;
};

struct LrvxMarketDataRecorderImpl
{
  LrvxMarketDataRecorderCallbacks cb;
};

struct LrvxReplaySourceImpl
{
  LrvxReplaySourceCallbacks cb;
};

// LrvxOrder has no field for a trailing stop's callback rate and its shape
// is frozen, so the rate travels beside the struct: while a callback is
// running with an LrvxOrder, that pointer answers lrvx_order_trailing_bps on
// the thread the callback runs on.
struct TrailingBpsInCallback
{
  const LrvxOrder* order;
  int32_t bps;
};
inline thread_local std::vector<TrailingBpsInCallback> t_trailingBpsInCallback;

class TrailingBpsScope
{
 public:
  TrailingBpsScope(const LrvxOrder* order, int32_t bps) : _order(bps != 0 ? order : nullptr)
  {
    if (_order != nullptr)
    {
      t_trailingBpsInCallback.push_back({_order, bps});
    }
  }
  ~TrailingBpsScope()
  {
    if (_order == nullptr)
    {
      return;
    }
    auto& open = t_trailingBpsInCallback;
    for (auto it = open.rbegin(); it != open.rend(); ++it)
    {
      if (it->order == _order)
      {
        open.erase(std::next(it).base());
        break;
      }
    }
  }
  TrailingBpsScope(const TrailingBpsScope&) = delete;
  TrailingBpsScope& operator=(const TrailingBpsScope&) = delete;

 private:
  const LrvxOrder* _order;
};

inline int32_t trailingBpsInCallback(const LrvxOrder* order) noexcept
{
  const auto& open = t_trailingBpsInCallback;
  for (auto it = open.rbegin(); it != open.rend(); ++it)
  {
    if (it->order == order)
    {
      return it->bps;
    }
  }
  return 0;
}

// An LrvxOrder on its way into a binding callback, with its trailing
// callback rate readable for as long as it lives. Lives where it was made:
// its address is what the accessor is asked about.
class PackedOrder : public LrvxOrder
{
 public:
  PackedOrder(const LrvxOrder& order, int32_t trailingBps)
      : LrvxOrder(order), _scope(this, trailingBps)
  {
  }
  PackedOrder(const PackedOrder&) = delete;
  PackedOrder& operator=(const PackedOrder&) = delete;

 private:
  TrailingBpsScope _scope;
};

// Pack a lrvx::Order into the ABI-stable LrvxOrder for binding callbacks.
inline PackedOrder packOrder(const lrvx::Order& o)
{
  LrvxOrder fo{};
  fo.id = o.id;
  fo.client_order_id = o.clientOrderId;
  fo.symbol = o.symbol;
  fo.strategy_id = o.strategyId;
  fo.order_tag = o.orderTag;
  fo.side = (o.side == lrvx::Side::BUY) ? 0u : 1u;
  fo.type = static_cast<uint8_t>(o.type);
  fo.time_in_force = static_cast<uint8_t>(o.timeInForce);
  // Pack ExecutionFlags bit-by-bit for ABI stability.
  uint8_t flags = 0;
  flags |= (o.flags.reduceOnly ? 0x01 : 0);
  flags |= (o.flags.closePosition ? 0x02 : 0);
  flags |= (o.flags.postOnly ? 0x04 : 0);
  flags |= static_cast<uint8_t>((o.flags.holdSide & 0x03) << 3);
  fo.flags = flags;
  fo.price_raw = o.price.raw();
  fo.quantity_raw = o.quantity.raw();
  fo.filled_quantity_raw = o.filledQuantity.raw();
  fo.trigger_price_raw = o.triggerPrice.raw();
  fo.trailing_offset_raw = o.trailingOffset.raw();
  fo.created_at_ns = o.createdAt.time_since_epoch().count();
  fo.exchange_ts_ns = o.exchangeTimestamp.has_value()
                          ? o.exchangeTimestamp->time_since_epoch().count()
                          : 0;
  return PackedOrder(fo, o.trailingCallbackRate);
}

struct LrvxExecutionListenerImpl
{
  LrvxExecutionListenerCallbacks cb;
};

// Adapter that exposes a binding's LrvxExecutionListenerCallbacks as a
// lrvx::IOrderExecutionListener — pluggable into BacktestRunner.
class CapiExecutionListener : public lrvx::IOrderExecutionListener
{
 public:
  CapiExecutionListener(lrvx::SubscriberId id, LrvxExecutionListenerImpl* impl)
      : lrvx::IOrderExecutionListener(id), _impl(impl)
  {
  }

  void onOrderSubmitted(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_submitted)
    {
      auto fo = packOrder(o);
      _impl->cb.on_submitted(_impl->cb.user_data, &fo);
    }
  }
  void onOrderAccepted(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_accepted)
    {
      auto fo = packOrder(o);
      _impl->cb.on_accepted(_impl->cb.user_data, &fo);
    }
  }
  void onOrderPartiallyFilled(const lrvx::Order& o, lrvx::Quantity q) override
  {
    if (_impl && _impl->cb.on_partially_filled)
    {
      auto fo = packOrder(o);
      _impl->cb.on_partially_filled(_impl->cb.user_data, &fo, q.raw());
    }
  }
  void onOrderFilled(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_filled)
    {
      auto fo = packOrder(o);
      _impl->cb.on_filled(_impl->cb.user_data, &fo);
    }
  }
  void onOrderPendingCancel(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_pending_cancel)
    {
      auto fo = packOrder(o);
      _impl->cb.on_pending_cancel(_impl->cb.user_data, &fo);
    }
  }
  void onOrderCanceled(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_canceled)
    {
      auto fo = packOrder(o);
      _impl->cb.on_canceled(_impl->cb.user_data, &fo);
    }
  }
  void onOrderExpired(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_expired)
    {
      auto fo = packOrder(o);
      _impl->cb.on_expired(_impl->cb.user_data, &fo);
    }
  }
  void onOrderRejected(const lrvx::Order& o, const std::string& reason) override
  {
    if (_impl && _impl->cb.on_rejected)
    {
      auto fo = packOrder(o);
      _impl->cb.on_rejected(_impl->cb.user_data, &fo, reason.c_str());
    }
  }
  void onOrderReplaced(const lrvx::Order& oldOrder, const lrvx::Order& newOrder) override
  {
    if (_impl && _impl->cb.on_replaced)
    {
      auto fo_old = packOrder(oldOrder);
      auto fo_new = packOrder(newOrder);
      _impl->cb.on_replaced(_impl->cb.user_data, &fo_old, &fo_new);
    }
  }
  void onOrderPendingTrigger(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_pending_trigger)
    {
      auto fo = packOrder(o);
      _impl->cb.on_pending_trigger(_impl->cb.user_data, &fo);
    }
  }
  void onOrderTriggered(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.on_triggered)
    {
      auto fo = packOrder(o);
      _impl->cb.on_triggered(_impl->cb.user_data, &fo);
    }
  }
  void onTrailingStopUpdated(const lrvx::Order& o, lrvx::Price newTrigger) override
  {
    if (_impl && _impl->cb.on_trailing_stop_updated)
    {
      auto fo = packOrder(o);
      _impl->cb.on_trailing_stop_updated(_impl->cb.user_data, &fo, newTrigger.raw());
    }
  }
  void onOrderQueuePositionChange(const lrvx::Order& o, lrvx::Quantity queueAhead,
                                  lrvx::Quantity queueTotal) override
  {
    if (_impl && _impl->cb.on_queue_position_change)
    {
      auto fo = packOrder(o);
      _impl->cb.on_queue_position_change(_impl->cb.user_data, &fo, queueAhead.raw(),
                                         queueTotal.raw());
    }
  }
  void onOrderMarketPositionChange(const lrvx::Order& o, uint8_t position,
                                   int32_t distanceToBestTicks) override
  {
    if (_impl && _impl->cb.on_market_position_change)
    {
      auto fo = packOrder(o);
      _impl->cb.on_market_position_change(_impl->cb.user_data, &fo, position,
                                          distanceToBestTicks);
    }
  }
  void onOrderReplaceSubmitted(const lrvx::Order& oldOrder,
                               const lrvx::Order& newOrder) override
  {
    if (_impl && _impl->cb.on_replace_submitted)
    {
      auto fo_old = packOrder(oldOrder);
      auto fo_new = packOrder(newOrder);
      _impl->cb.on_replace_submitted(_impl->cb.user_data, &fo_old, &fo_new);
    }
  }
  void onOrderReplaceAccepted(const lrvx::Order& oldOrder,
                              const lrvx::Order& newOrder) override
  {
    if (_impl && _impl->cb.on_replace_accepted)
    {
      auto fo_old = packOrder(oldOrder);
      auto fo_new = packOrder(newOrder);
      _impl->cb.on_replace_accepted(_impl->cb.user_data, &fo_old, &fo_new);
    }
  }
  void onOrderReplaceRejected(const lrvx::Order& oldOrder, const lrvx::Order& newOrder,
                              const std::string& reason) override
  {
    if (_impl && _impl->cb.on_replace_rejected)
    {
      auto fo_old = packOrder(oldOrder);
      auto fo_new = packOrder(newOrder);
      _impl->cb.on_replace_rejected(_impl->cb.user_data, &fo_old, &fo_new,
                                    reason.c_str());
    }
  }

 private:
  LrvxExecutionListenerImpl* _impl;
};

struct LrvxExecutorImpl
{
  LrvxExecutorCallbacks cb;
};

// Adapter that exposes a binding's LrvxExecutorCallbacks as a
// lrvx::IOrderExecutor, for a backtest runner, a runner and a live engine.
class CapiExecutor : public lrvx::IOrderExecutor
{
 public:
  explicit CapiExecutor(std::shared_ptr<LrvxExecutorImpl> impl) : _impl(std::move(impl)) {}

  void start() override
  {
    if (_impl && _impl->cb.on_start)
    {
      _impl->cb.on_start(_impl->cb.user_data);
    }
  }
  void stop() override
  {
    if (_impl && _impl->cb.on_stop)
    {
      _impl->cb.on_stop(_impl->cb.user_data);
    }
  }

  void submitOrder(const lrvx::Order& o) override
  {
    if (_impl && _impl->cb.submit)
    {
      auto fo = packOrder(o);
      _impl->cb.submit(_impl->cb.user_data, &fo);
    }
  }
  void cancelOrder(lrvx::OrderId orderId) override
  {
    if (_impl && _impl->cb.cancel)
    {
      _impl->cb.cancel(_impl->cb.user_data, static_cast<uint64_t>(orderId));
    }
  }
  void cancelAllOrders(lrvx::SymbolId symbol) override
  {
    if (_impl && _impl->cb.cancel_all)
    {
      _impl->cb.cancel_all(_impl->cb.user_data, static_cast<uint32_t>(symbol));
    }
  }
  void replaceOrder(lrvx::OrderId oldId, const lrvx::Order& newOrder) override
  {
    if (_impl && _impl->cb.replace)
    {
      auto fo = packOrder(newOrder);
      _impl->cb.replace(_impl->cb.user_data, static_cast<uint64_t>(oldId), &fo);
    }
  }
  void submitOCO(const lrvx::OCOParams& params) override
  {
    if (_impl && _impl->cb.submit_oco)
    {
      auto fo1 = packOrder(params.order1);
      auto fo2 = packOrder(params.order2);
      _impl->cb.submit_oco(_impl->cb.user_data, &fo1, &fo2);
    }
  }
  lrvx::ExchangeCapabilities capabilities() const override
  {
    if (_impl == nullptr || _impl->cb.capabilities == nullptr)
    {
      return lrvx::ExchangeCapabilities{};
    }
    LrvxExchangeCapabilities cc{};
    _impl->cb.capabilities(_impl->cb.user_data, &cc);
    lrvx::ExchangeCapabilities out{};
    out.supportsStopMarket = (cc.supports_stop_market != 0);
    out.supportsStopLimit = (cc.supports_stop_limit != 0);
    out.supportsTakeProfitMarket = (cc.supports_take_profit_market != 0);
    out.supportsTakeProfitLimit = (cc.supports_take_profit_limit != 0);
    out.supportsTrailingStop = (cc.supports_trailing_stop != 0);
    out.supportsIceberg = (cc.supports_iceberg != 0);
    out.supportsOCO = (cc.supports_oco != 0);
    out.supportsGTC = (cc.supports_gtc != 0);
    out.supportsIOC = (cc.supports_ioc != 0);
    out.supportsFOK = (cc.supports_fok != 0);
    out.supportsGTD = (cc.supports_gtd != 0);
    out.supportsPostOnly = (cc.supports_post_only != 0);
    out.supportsReduceOnly = (cc.supports_reduce_only != 0);
    out.supportsClosePosition = (cc.supports_close_position != 0);
    out.supportsBatchSubmit = (cc.supports_batch_submit != 0);
    return out;
  }

 private:
  std::shared_ptr<LrvxExecutorImpl> _impl;
};

// Adapter that exposes a binding's LrvxReplaySourceCallbacks as a
// lrvx::replay::IMultiSegmentReader so BacktestRunner can drive it via
// the existing forEach contract.
class CapiReplaySourceReader : public lrvx::replay::IMultiSegmentReader
{
 public:
  explicit CapiReplaySourceReader(LrvxReplaySourceImpl* source) : _source(source) {}

  uint64_t forEach(EventCallback callback) override
  {
    if (_source == nullptr || _source->cb.next == nullptr)
    {
      return 0;
    }
    uint64_t count = 0;
    LrvxReplayEvent ev{};
    while (_source->cb.next(_source->cb.user_data, &ev) != 0)
    {
      lrvx::replay::ReplayEvent re;
      re.timestamp_ns = ev.timestamp_ns;
      switch (ev.type)
      {
        case 1:  // Trade
        {
          re.type = lrvx::replay::EventType::Trade;
          re.trade.exchange_ts_ns = ev.timestamp_ns;
          re.trade.recv_ts_ns = ev.timestamp_ns;
          re.trade.price_raw = ev.trade_price_raw;
          re.trade.qty_raw = ev.trade_quantity_raw;
          re.trade.symbol_id = ev.trade_symbol;
          re.trade.side = ev.trade_is_buy ? 0u : 1u;
          break;
        }
        case 2:  // BookSnapshot
        case 3:  // BookDelta
        case 6:  // BookTop
        {
          re.type = (ev.type == 2)   ? lrvx::replay::EventType::BookSnapshot
                    : (ev.type == 6) ? lrvx::replay::EventType::BookTop
                                     : lrvx::replay::EventType::BookDelta;
          re.book_header.exchange_ts_ns = ev.timestamp_ns;
          re.book_header.recv_ts_ns = ev.timestamp_ns;
          re.book_header.symbol_id = ev.book_symbol;
          re.book_header.bid_count = static_cast<uint16_t>(ev.n_bids);
          re.book_header.ask_count = static_cast<uint16_t>(ev.n_asks);
          re.book_header.type = static_cast<uint8_t>(re.type);
          re.bids.clear();
          re.asks.clear();
          re.bids.reserve(ev.n_bids);
          re.asks.reserve(ev.n_asks);
          for (uint32_t i = 0; i < ev.n_bids; ++i)
          {
            lrvx::replay::BookLevel lvl{};
            lvl.price_raw = ev.bids[i].price_raw;
            lvl.qty_raw = ev.bids[i].quantity_raw;
            re.bids.push_back(lvl);
          }
          for (uint32_t i = 0; i < ev.n_asks; ++i)
          {
            lrvx::replay::BookLevel lvl{};
            lvl.price_raw = ev.asks[i].price_raw;
            lvl.qty_raw = ev.asks[i].quantity_raw;
            re.asks.push_back(lvl);
          }
          break;
        }
        default:
          // Unknown event type — skip without aborting playback.
          continue;
      }
      ++count;
      if (!callback(re))
      {
        break;
      }
    }
    return count;
  }

  uint64_t forEachFrom(int64_t start_ts_ns, EventCallback callback) override
  {
    if (_source != nullptr && _source->cb.seek_to != nullptr)
    {
      _source->cb.seek_to(_source->cb.user_data, start_ts_ns);
    }
    return forEach(std::move(callback));
  }

  const std::vector<lrvx::replay::SegmentInfo>& segments() const override
  {
    return _empty_segments;
  }
  uint64_t totalEvents() const override { return 0; }

 private:
  LrvxReplaySourceImpl* _source;
  std::vector<lrvx::replay::SegmentInfo> _empty_segments;
};

// lrvx::SignalType and the LRVX_SIGNAL_TYPE_* wire codes are numbered
// differently.
inline uint8_t signalTypeCode(SignalType type) noexcept
{
  switch (type)
  {
    case SignalType::Market:
      return LRVX_SIGNAL_TYPE_MARKET;
    case SignalType::Limit:
      return LRVX_SIGNAL_TYPE_LIMIT;
    case SignalType::StopMarket:
      return LRVX_SIGNAL_TYPE_STOP_MARKET;
    case SignalType::StopLimit:
      return LRVX_SIGNAL_TYPE_STOP_LIMIT;
    case SignalType::TakeProfitMarket:
      return LRVX_SIGNAL_TYPE_TAKE_PROFIT_MARKET;
    case SignalType::TakeProfitLimit:
      return LRVX_SIGNAL_TYPE_TAKE_PROFIT_LIMIT;
    case SignalType::TrailingStop:
      return LRVX_SIGNAL_TYPE_TRAILING_STOP;
    case SignalType::Cancel:
      return LRVX_SIGNAL_TYPE_CANCEL;
    case SignalType::CancelAll:
      return LRVX_SIGNAL_TYPE_CANCEL_ALL;
    case SignalType::Modify:
      return LRVX_SIGNAL_TYPE_MODIFY;
    case SignalType::OCO:
      return LRVX_SIGNAL_TYPE_OCO;
    case SignalType::ProvideLiquidity:
      return LRVX_SIGNAL_TYPE_PROVIDE_LIQUIDITY;
    case SignalType::WithdrawLiquidity:
      return LRVX_SIGNAL_TYPE_WITHDRAW_LIQUIDITY;
  }
  return LRVX_SIGNAL_TYPE_MARKET;
}

inline LrvxSignal toLrvxSignal(const Signal& sig) noexcept
{
  LrvxSignal fs{};
  fs.order_id = sig.orderId;
  fs.symbol = sig.symbol;
  fs.side = (sig.side == Side::BUY) ? 0 : 1;
  fs.order_type = signalTypeCode(sig.type);
  fs.price = sig.price.toDouble();
  fs.quantity = sig.quantity.toDouble();
  fs.trigger_price = sig.triggerPrice.toDouble();
  fs.trailing_offset = sig.trailingOffset.toDouble();
  fs.trailing_bps = sig.trailingCallbackRate;
  fs.time_in_force = static_cast<uint8_t>(sig.timeInForce);
  fs.flags = (sig.reduceOnly ? 0x01 : 0) | (sig.postOnly ? 0x04 : 0);
  fs.new_price = sig.newPrice.toDouble();
  fs.new_quantity = sig.newQuantity.toDouble();
  fs.range_lower = sig.priceLower.toDouble();
  fs.range_upper = sig.priceUpper.toDouble();
  fs.liquidity = sig.liquidity.toDouble();
  return fs;
}

// The hooks of a C host as the core one takes them. Each holds a strong
// reference to its callbacks (see tracker_ownership.h) and is empty for a
// NULL handle. A gate without a callback lets everything pass, but is
// attached all the same.
template <typename Impl, typename Fn>
SignalPath::Gate toGate(Impl* handle, Fn check)
{
  auto impl = TrackerRegistry<Impl>::lookup(handle);
  if (!impl)
  {
    return {};
  }
  return [impl, check](const Signal& sig)
  {
    if (impl->cb.*check == nullptr)
    {
      return true;
    }
    const LrvxSignal fs = toLrvxSignal(sig);
    return (impl->cb.*check)(impl->cb.user_data, &fs) != 0;
  };
}

template <typename Impl, typename Fn>
SignalPath::Observer toObserver(Impl* handle, Fn observe)
{
  auto impl = TrackerRegistry<Impl>::lookup(handle);
  if (!impl || impl->cb.*observe == nullptr)
  {
    return {};
  }
  return [impl, observe](const Signal& sig)
  {
    const LrvxSignal fs = toLrvxSignal(sig);
    (impl->cb.*observe)(impl->cb.user_data, &fs);
  };
}

inline SignalPath::Observer toOnSignal(LrvxOnSignalCallback cb, void* ud)
{
  if (cb == nullptr)
  {
    return {};
  }
  return [cb, ud](const Signal& sig)
  {
    const LrvxSignal fs = toLrvxSignal(sig);
    cb(ud, &fs);
  };
}

// A recorder's callbacks as a lrvx::IMarketDataRecorder.
class CapiMarketDataRecorder : public lrvx::IMarketDataRecorder
{
 public:
  explicit CapiMarketDataRecorder(const LrvxMarketDataRecorderCallbacks& cb) : _cb(cb) {}

  void start() override
  {
    if (_cb.on_start != nullptr)
    {
      _cb.on_start(_cb.user_data);
    }
  }
  void stop() override
  {
    if (_cb.on_stop != nullptr)
    {
      _cb.on_stop(_cb.user_data);
    }
  }

  void onTrade(const TradeEvent& ev) override
  {
    if (_cb.on_trade == nullptr)
    {
      return;
    }
    LrvxTradeData td{};
    td.symbol = ev.trade.symbol;
    td.price_raw = ev.trade.price.raw();
    td.quantity_raw = ev.trade.quantity.raw();
    td.is_buy = ev.trade.isBuy ? 1 : 0;
    td.exchange_ts_ns = ev.trade.exchangeTsNs.raw();
    _cb.on_trade(_cb.user_data, &td);
  }

  void onBookUpdate(const BookUpdateEvent& ev) override
  {
    if (_cb.on_book_update == nullptr)
    {
      return;
    }
    const Levels bids(ev.update.bids);
    const Levels asks(ev.update.asks);
    const uint8_t type = (ev.update.type == BookUpdateType::SNAPSHOT) ? 1u
                         : (ev.update.type == BookUpdateType::DELTA)  ? 0u
                                                                      : 2u;
    _cb.on_book_update(_cb.user_data, ev.update.symbol, type, bids.data(), bids.size(),
                       asks.data(), asks.size(), ev.update.exchangeTsNs.raw());
  }

 private:
  // One side of a book in the C layout: on the stack up to a small depth, on
  // the heap past it.
  class Levels
  {
   public:
    explicit Levels(const std::pmr::vector<BookLevel>& side)
        : _size(static_cast<uint32_t>(side.size()))
    {
      LrvxBookLevel* out = _stack.data();
      if (side.size() > _stack.size())
      {
        _heap.resize(side.size());
        out = _heap.data();
      }
      for (const BookLevel& level : side)
      {
        out->price_raw = level.price.raw();
        out->quantity_raw = level.quantity.raw();
        ++out;
      }
    }
    const LrvxBookLevel* data() const { return _heap.empty() ? _stack.data() : _heap.data(); }
    uint32_t size() const { return _size; }

   private:
    std::array<LrvxBookLevel, 64> _stack;
    std::vector<LrvxBookLevel> _heap;
    uint32_t _size;
  };

  LrvxMarketDataRecorderCallbacks _cb;
};

// Refuses a status, side or order type out of range.
static OrderEvent toOrderEvent(const LrvxOrderEventData& d)
{
  if (d.status > static_cast<uint8_t>(OrderEventStatus::REPLACED_GAS))
  {
    throw std::invalid_argument("order event status " + std::to_string(d.status) +
                                " is not an order event status");
  }
  if (d.side > 1)
  {
    throw std::invalid_argument("order event side " + std::to_string(d.side) +
                                " is neither 0 (buy) nor 1 (sell)");
  }
  if (d.order_type > static_cast<uint8_t>(OrderType::ICEBERG))
  {
    throw std::invalid_argument("order event order_type " + std::to_string(d.order_type) +
                                " is not an order type");
  }
  OrderEvent ev;
  ev.status = static_cast<OrderEventStatus>(d.status);
  ev.order.id = d.order_id;
  ev.order.symbol = d.symbol_id;
  ev.order.side = d.side == 0 ? Side::BUY : Side::SELL;
  ev.order.type = static_cast<OrderType>(d.order_type);
  ev.fillQty = Quantity::fromRaw(d.fill_qty_raw);
  ev.fillPrice = Price::fromRaw(d.fill_price_raw);
  ev.exchangeTsNs = UnixNanos{d.exchange_ts_ns};
  if (d.reject_reason != nullptr)
  {
    ev.rejectReason = d.reject_reason;
  }
  ev.queueAhead = Quantity::fromRaw(d.queue_ahead_raw);
  ev.queueTotal = Quantity::fromRaw(d.queue_total_raw);
  ev.timestamps.submittedAtNs = UnixNanos{d.submitted_at_ns};
  ev.timestamps.acceptedAtNs = UnixNanos{d.accepted_at_ns};
  ev.timestamps.firstFillAtNs = UnixNanos{d.first_fill_at_ns};
  ev.timestamps.lastFillAtNs = UnixNanos{d.last_fill_at_ns};
  ev.timestamps.canceledAtNs = UnixNanos{d.canceled_at_ns};
  ev.timestamps.rejectedAtNs = UnixNanos{d.rejected_at_ns};
  ev.timestamps.triggeredAtNs = UnixNanos{d.triggered_at_ns};
  ev.timestamps.expiredAtNs = UnixNanos{d.expired_at_ns};
  ev.isMaker = d.is_maker != 0;
  ev.marketPosition = static_cast<MarketPosition>(d.market_position);
  ev.distanceToBestTicks = d.distance_to_best_ticks;
  return ev;
}

static TradeEvent toTradeEvent(uint32_t symbol, double price, double qty, bool is_buy,
                               int64_t ts_ns)
{
  TradeEvent ev{};
  ev.trade.symbol = symbol;
  ev.trade.price = Price::fromDouble(price);
  ev.trade.quantity = Quantity::fromDouble(qty);
  ev.trade.isBuy = is_buy;
  ev.trade.exchangeTsNs = UnixNanos(ts_ns);
  return ev;
}

static void fillBookSnapshot(BookUpdate& book, uint32_t symbol, const double* bid_prices,
                             const double* bid_qtys, uint32_t n_bids, const double* ask_prices,
                             const double* ask_qtys, uint32_t n_asks, int64_t ts_ns)
{
  book.symbol = symbol;
  book.type = BookUpdateType::SNAPSHOT;
  book.exchangeTsNs = UnixNanos(ts_ns);
  for (uint32_t i = 0; i < n_bids; ++i)
  {
    book.bids.push_back({Price::fromDouble(bid_prices[i]), Quantity::fromDouble(bid_qtys[i])});
  }
  for (uint32_t i = 0; i < n_asks; ++i)
  {
    book.asks.push_back({Price::fromDouble(ask_prices[i]), Quantity::fromDouble(ask_qtys[i])});
  }
}

static void fillBookTop(BookUpdate& book, uint32_t symbol, bool has_bid, double bid_price,
                        double bid_qty, bool has_ask, double ask_price, double ask_qty,
                        int64_t ts_ns)
{
  book.symbol = symbol;
  book.type = BookUpdateType::TOP_OF_BOOK;
  book.exchangeTsNs = UnixNanos(ts_ns);
  if (has_bid)
  {
    book.bids.push_back({Price::fromDouble(bid_price), Quantity::fromDouble(bid_qty)});
  }
  if (has_ask)
  {
    book.asks.push_back({Price::fromDouble(ask_price), Quantity::fromDouble(ask_qty)});
  }
}

static BarEvent toBarEvent(uint32_t symbol, uint8_t bar_type, uint64_t bar_type_param,
                           double open, double high, double low, double close, double volume,
                           double buy_volume, int64_t start_time_ns, int64_t end_time_ns,
                           uint8_t close_reason)
{
  BarEvent ev{};
  ev.symbol = symbol;
  ev.barType = static_cast<BarType>(bar_type);
  ev.barTypeParam = bar_type_param;
  ev.bar.open = Price::fromDouble(open);
  ev.bar.high = Price::fromDouble(high);
  ev.bar.low = Price::fromDouble(low);
  ev.bar.close = Price::fromDouble(close);
  ev.bar.volume = Volume::fromDouble(volume);
  ev.bar.buyVolume = Volume::fromDouble(buy_volume);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{start_time_ns}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{end_time_ns}};
  ev.bar.reason = static_cast<BarCloseReason>(close_reason);
  return ev;
}

// What the two C hosts share: the hooks go to the core host behind them, and
// a refused signal leaves its reason in the last error of the thread that
// emitted it.
template <typename Host>
struct CapiHost
{
  Host host;

  template <typename... Args>
  explicit CapiHost(Args&&... args) : host(std::forward<Args>(args)...)
  {
    host.signals().setRefusalHandler([](const SignalRefusal& refusal)
                                     { lrvxCapiNoteReason(refusal.reason); });
  }

  template <typename... OnSignal>
  void addStrategy(BridgeStrategy* s, OnSignal&&... onSignal)
  {
    host.addStrategy(*s, std::forward<OnSignal>(onSignal)...);
    // A bridge may be asked for its position after the host is gone.
    s->sharePositionManager(host.positionsOf(*s));
  }

  void setRiskManager(LrvxRiskManagerImpl* rm)
  {
    host.signals().setRiskManager(toGate(rm, &LrvxRiskManagerCallbacks::allow));
  }
  void setKillSwitch(LrvxKillSwitchImpl* ks)
  {
    host.signals().setKillSwitch(toGate(ks, &LrvxKillSwitchCallbacks::check));
  }
  void setOrderValidator(LrvxOrderValidatorImpl* ov)
  {
    host.signals().setOrderValidator(toGate(ov, &LrvxOrderValidatorCallbacks::validate));
  }
  void setPnLTracker(LrvxPnLTrackerImpl* p)
  {
    host.signals().setPnLTracker(toObserver(p, &LrvxPnLTrackerCallbacks::on_signal));
  }
  void setStorageSink(LrvxStorageSinkImpl* s)
  {
    host.signals().setStorageSink(toObserver(s, &LrvxStorageSinkCallbacks::store));
  }
  void setExecutor(LrvxExecutorImpl* e)
  {
    auto impl = TrackerRegistry<LrvxExecutorImpl>::lookup(e);
    host.signals().setExecutor(impl ? std::make_shared<CapiExecutor>(std::move(impl)) : nullptr);
  }
  void setMarketDataRecorder(const LrvxMarketDataRecorderImpl* r)
  {
    host.setMarketDataRecorder(r != nullptr ? std::make_shared<CapiMarketDataRecorder>(r->cb)
                                            : nullptr);
  }
};

struct LrvxRunnerImpl : CapiHost<Runner>
{
  using CapiHost::CapiHost;

  // The caller owns the recorder and detaches it before destroying it.
  void attachTraceRecorder(lrvx::run::TraceRecorder* recorder)
  {
    host.signals().setTraceRecorder(
        std::shared_ptr<lrvx::run::TraceRecorder>(recorder, [](lrvx::run::TraceRecorder*) {}));
  }

  // Behind the levels of a book event for the length of a call.
  std::pmr::unsynchronized_pool_resource bookMemory;
};

static LrvxRunnerImpl* toRunner(LrvxRunnerHandle h)
{
  return static_cast<LrvxRunnerImpl*>(h);
}

struct LrvxLiveEngineImpl : CapiHost<LiveEngine>
{
};

static LrvxLiveEngineImpl* toLiveEngine(LrvxLiveEngineHandle h)
{
  return static_cast<LrvxLiveEngineImpl*>(h);
}

// ──────────────────────────────────────────────────────────────
// OhlcvBacktestReader — synthesises trade events from OHLCV bars
// ──────────────────────────────────────────────────────────────

class OhlcvBacktestReader : public replay::IMultiSegmentReader
{
 public:
  struct Bar
  {
    int64_t ts_ns;
    int64_t price_raw;
    uint32_t symbol_id;
  };

  explicit OhlcvBacktestReader(std::vector<Bar> bars) : _bars(std::move(bars)) {}

  uint64_t forEach(EventCallback cb) override
  {
    uint64_t n = 0;
    for (const auto& b : _bars)
    {
      if (!cb(make(b)))
      {
        break;
      }
      ++n;
    }
    return n;
  }

  uint64_t forEachFrom(int64_t start_ns, EventCallback cb) override
  {
    uint64_t n = 0;
    for (const auto& b : _bars)
    {
      if (b.ts_ns < start_ns)
      {
        continue;
      }
      if (!cb(make(b)))
      {
        break;
      }
      ++n;
    }
    return n;
  }

  const std::vector<replay::SegmentInfo>& segments() const override { return _segs; }
  uint64_t totalEvents() const override { return _bars.size(); }

 private:
  static replay::ReplayEvent make(const Bar& b)
  {
    replay::ReplayEvent ev{};
    ev.type = replay::EventType::Trade;
    ev.timestamp_ns = b.ts_ns;
    ev.trade.exchange_ts_ns = b.ts_ns;
    ev.trade.price_raw = b.price_raw;
    ev.trade.qty_raw = Quantity::fromDouble(1.0).raw();
    ev.trade.symbol_id = b.symbol_id;
    ev.trade.side = 0;  // buy, in the tape's encoding
    return ev;
  }

  std::vector<Bar> _bars;
  std::vector<replay::SegmentInfo> _segs;
};

// ──────────────────────────────────────────────────────────────
// Adapters: wrap callback-shaped LrvxRiskManagerImpl /
// LrvxKillSwitchImpl / LrvxOrderValidatorImpl / LrvxPnLTrackerImpl
// into engine-side I* interfaces so the new BacktestRunner setters
// (which are C++-typed) accept the existing C ABI handles bindings
// already create. The live hosts don't need this bridge: their gates
// judge a signal (see toGate). BacktestRunner's take an Order, so we
// build a LrvxSignal from the Order and forward.
// ──────────────────────────────────────────────────────────────

// An iceberg order has a wire code of its own and no signal that places it.
inline LrvxSignal orderToLrvxSignal(const Order& order) noexcept
{
  LrvxSignal fs = toLrvxSignal(signalFromOrder(order));
  if (order.type == OrderType::ICEBERG)
  {
    fs.order_type = LRVX_SIGNAL_TYPE_ICEBERG;
  }
  return fs;
}

class CapiBacktestRiskManager : public lrvx::IRiskManager
{
 public:
  explicit CapiBacktestRiskManager(LrvxRiskManagerImpl* impl) : _impl(impl) {}

  bool allow(const Order& order) const override
  {
    if (_impl == nullptr || _impl->cb.allow == nullptr)
    {
      return true;
    }
    LrvxSignal fs = orderToLrvxSignal(order);
    return _impl->cb.allow(_impl->cb.user_data, &fs) != 0;
  }

 private:
  LrvxRiskManagerImpl* _impl;
};

class CapiBacktestKillSwitch : public lrvx::IKillSwitch
{
 public:
  explicit CapiBacktestKillSwitch(LrvxKillSwitchImpl* impl) : _impl(impl) {}

  // The C ABI kill switch is a per-signal check. The engine contract
  // is "check(order) may trigger; isTriggered() reports current state".
  //
  // Triggering latches, and only lrvx_kill_switch_reset clears it. The
  // assignment this used to be let a single "allow" answer un-trigger the
  // switch: after a callback said HALT, the next five orders executed and two
  // round trips completed. The same user code through the Python adapter
  // stayed halted, so one strategy produced two different backtest results
  // depending on which binding ran it.
  void check(const Order& order) override
  {
    if (_impl == nullptr || _impl->cb.check == nullptr)
    {
      return;
    }
    LrvxSignal fs = orderToLrvxSignal(order);
    // C ABI: 0 → drop / kill-switch active.
    if (_impl->cb.check(_impl->cb.user_data, &fs) == 0)
    {
      _triggered = true;
    }
  }
  void trigger(const std::string& reason) override
  {
    _triggered = true;
    _reason = reason;
  }
  bool isTriggered() const override { return _triggered; }
  std::string reason() const override { return _reason; }

 private:
  LrvxKillSwitchImpl* _impl;
  bool _triggered{false};
  std::string _reason;
};

class CapiBacktestOrderValidator : public lrvx::IOrderValidator
{
 public:
  explicit CapiBacktestOrderValidator(LrvxOrderValidatorImpl* impl) : _impl(impl) {}

  // The C ABI validator returns 0/1 without a reason string. Engine
  // contract returns a `reason` parameter — leave it empty when the
  // C ABI rejects so the rejected event still surfaces upward; the
  // user-visible reason can be plumbed through the binding's own
  // PyOrderValidator if richer messaging is needed.
  bool validate(const Order& order, std::string& /*reason*/) const override
  {
    if (_impl == nullptr || _impl->cb.validate == nullptr)
    {
      return true;
    }
    LrvxSignal fs = orderToLrvxSignal(order);
    return _impl->cb.validate(_impl->cb.user_data, &fs) != 0;
  }

 private:
  LrvxOrderValidatorImpl* _impl;
};

class CapiBacktestPnLTracker : public lrvx::IPnLTracker
{
 public:
  explicit CapiBacktestPnLTracker(LrvxPnLTrackerImpl* impl) : _impl(impl) {}

  // Engine fires onOrderFilled per fill; C ABI signature takes a
  // LrvxSignal. Convert and forward — bindings that want richer fill
  // detail should attach an ExecutionListener instead.
  void onOrderFilled(const Order& order) override
  {
    if (_impl == nullptr || _impl->cb.on_signal == nullptr)
    {
      return;
    }
    LrvxSignal fs = orderToLrvxSignal(order);
    _impl->cb.on_signal(_impl->cb.user_data, &fs);
  }

 private:
  LrvxPnLTrackerImpl* _impl;
};

// ──────────────────────────────────────────────────────────────
// LrvxBacktestRunnerImpl
// ──────────────────────────────────────────────────────────────

struct LrvxBacktestRunnerImpl
{
  SymbolRegistry* registry;
  std::unique_ptr<BacktestRunner> runner;
  // Adapters created when bindings register execution listeners. Owned
  // here so they outlive the listener registration on the runner.
  std::vector<std::unique_ptr<CapiExecutionListener>> executionListenerAdapters;
  // Adapter for the binding-supplied executor. Owned so it outlives the
  // runner's non-owning pointer. Replaced on every set call.
  std::unique_ptr<CapiExecutor> executorAdapter;
  // Adapters for the four pre-trade gate hooks. The runner stores
  // raw IRiskManager / IKillSwitch / etc pointers; we own the
  // adapters so they outlive the runner's non-owning references.
  // Replaced on every set call (NULL detaches).
  std::unique_ptr<CapiBacktestRiskManager> riskAdapter;
  std::unique_ptr<CapiBacktestKillSwitch> killAdapter;
  std::unique_ptr<CapiBacktestOrderValidator> validatorAdapter;
  std::unique_ptr<CapiBacktestPnLTracker> pnlAdapter;
  // Most recent BacktestResult, kept after each run_* call so bindings
  // can fetch the equity curve / trades without re-running the
  // backtest. Replaced on every run.
  std::optional<BacktestResult> lastResult;

  explicit LrvxBacktestRunnerImpl(SymbolRegistry* reg, double feeRate, double initialCapital)
      : registry(reg)
  {
    BacktestConfig cfg{};
    cfg.feeRate = feeRate;
    cfg.initialCapital = initialCapital;
    cfg.usePercentageFee = true;
    runner = std::make_unique<BacktestRunner>(cfg);
    runner->setSymbolRegistry(reg);
    runner->setSignalDropHandler(&lrvxCapiNoteBacktestDrop);
  }

  void addExecutionListener(LrvxExecutionListenerImpl* impl)
  {
    if (impl == nullptr)
    {
      return;
    }
    auto id = static_cast<lrvx::SubscriberId>(executionListenerAdapters.size() + 1);
    auto adapter = std::make_unique<CapiExecutionListener>(id, impl);
    runner->addExecutionListener(adapter.get());
    executionListenerAdapters.push_back(std::move(adapter));
  }

  void setExecutor(LrvxExecutorImpl* impl)
  {
    if (impl == nullptr)
    {
      runner->setExecutor(nullptr);
      executorAdapter.reset();
      return;
    }
    executorAdapter = std::make_unique<CapiExecutor>(TrackerRegistry<LrvxExecutorImpl>::lookup(impl));
    runner->setExecutor(executorAdapter.get());
  }

  void setStrategy(BridgeStrategy* bridge)
  {
    runner->setStrategy(bridge);
  }

  // Pre-trade gate parity with the live runner. NULL detaches.
  // The adapter owns conversion from LrvxSignal-shaped callbacks
  // into the engine's Order-shaped I* interfaces.
  void setRiskManager(LrvxRiskManagerImpl* rm)
  {
    if (rm == nullptr)
    {
      runner->setRiskManager(nullptr);
      riskAdapter.reset();
      return;
    }
    riskAdapter = std::make_unique<CapiBacktestRiskManager>(rm);
    runner->setRiskManager(riskAdapter.get());
  }
  void setKillSwitch(LrvxKillSwitchImpl* ks)
  {
    if (ks == nullptr)
    {
      runner->setKillSwitch(nullptr);
      killAdapter.reset();
      return;
    }
    killAdapter = std::make_unique<CapiBacktestKillSwitch>(ks);
    runner->setKillSwitch(killAdapter.get());
  }
  void setOrderValidator(LrvxOrderValidatorImpl* ov)
  {
    if (ov == nullptr)
    {
      runner->setOrderValidator(nullptr);
      validatorAdapter.reset();
      return;
    }
    validatorAdapter = std::make_unique<CapiBacktestOrderValidator>(ov);
    runner->setOrderValidator(validatorAdapter.get());
  }
  void setPnLTracker(LrvxPnLTrackerImpl* tracker)
  {
    if (tracker == nullptr)
    {
      runner->setPnLTracker(nullptr);
      pnlAdapter.reset();
      return;
    }
    pnlAdapter = std::make_unique<CapiBacktestPnLTracker>(tracker);
    runner->setPnLTracker(pnlAdapter.get());
  }

  uint32_t resolveSymbol(const char* symbol) const
  {
    return resolveRunSymbol(registry, symbol);
  }

  void fillStats(const BacktestStats& s, LrvxBacktestStats* out) const
  {
    fillStatsStruct(s, out);
    // Every run starts from cleared counters, so a run that read no tape
    // reports zero here.
    const BacktestState st = runner->state();
    out->optionQuoteCount = st.optionQuoteCount;
    out->poolStateCount = st.poolStateCount;
  }

  int runBars(std::vector<OhlcvBacktestReader::Bar> bars, LrvxBacktestStats* out)
  {
    OhlcvBacktestReader reader(std::move(bars));
    BacktestResult result = runner->run(reader);
    if (out)
    {
      fillStats(result.computeStats(), out);
    }
    lastResult = std::move(result);
    return 1;
  }

  int runTape(const char* tape_dir, LrvxBacktestStats* out)
  {
    BacktestResult result = runner->runTape(std::filesystem::path(tape_dir));
    if (out)
    {
      fillStats(result.computeStats(), out);
    }
    lastResult = std::move(result);
    return 1;
  }

  int runTapes(const char* const* tape_dirs, uint32_t n_dirs,
               LrvxBacktestStats* out)
  {
    std::vector<std::filesystem::path> paths;
    paths.reserve(n_dirs);
    for (uint32_t i = 0; i < n_dirs; ++i)
    {
      paths.emplace_back(tape_dirs[i] ? tape_dirs[i] : "");
    }
    BacktestResult result = runner->runTapes(paths);
    if (out)
    {
      fillStats(result.computeStats(), out);
    }
    lastResult = std::move(result);
    return 1;
  }

  int runCsv(const char* path, const char* symbol, LrvxBacktestStats* out)
  {
    const uint32_t id = resolveSymbol(symbol);
    std::vector<OhlcvBacktestReader::Bar> bars;
    util::readOhlcvCsv(path, util::CsvColumns::CloseOnly,
                       [&](const util::OhlcvCsvRow& row)
                       { bars.push_back({row.timestampNs, Price::fromDouble(row.close).raw(), id}); });
    return runBars(std::move(bars), out);
  }

  int runOhlcv(const int64_t* ts, const double* close, uint32_t n,
               const char* symbol, LrvxBacktestStats* out)
  {
    uint32_t id = resolveSymbol(symbol);
    std::vector<OhlcvBacktestReader::Bar> bars;
    bars.reserve(n);
    for (uint32_t i = 0; i < n; ++i)
    {
      // ts[i] is lrvx_backtest_runner_run_ohlcv's documented
      // timestamps_ns -- already nanoseconds by contract, not run through
      // csvTimestamp's unit guesser (see its comment).
      bars.push_back({ts[i], Price::fromDouble(close[i]).raw(), id});
    }
    return runBars(std::move(bars), out);
  }

  int runFullBars(const int64_t* start_ns, const int64_t* end_ns,
                  const double* open, const double* high, const double* low,
                  const double* close, const double* volume, uint32_t n,
                  const char* symbol, uint8_t bar_type, uint64_t bar_type_param,
                  LrvxBacktestStats* out)
  {
    uint32_t id = resolveSymbol(symbol);
    std::vector<BarEvent> events;
    events.reserve(n);
    for (uint32_t i = 0; i < n; ++i)
    {
      BarEvent ev{};
      ev.symbol = id;
      ev.barType = static_cast<BarType>(bar_type);
      ev.barTypeParam = bar_type_param;
      ev.bar.open = Price::fromDouble(open[i]);
      ev.bar.high = Price::fromDouble(high[i]);
      ev.bar.low = Price::fromDouble(low[i]);
      ev.bar.close = Price::fromDouble(close[i]);
      ev.bar.volume = Volume::fromDouble(volume ? volume[i] : 0.0);
      // start_ns[i] / end_ns[i] are lrvx_backtest_runner_run_bars's
      // documented start_time_ns / end_time_ns -- already nanoseconds by
      // contract, not run through csvTimestamp's unit guesser (see its
      // comment).
      ev.bar.startTime = TimePoint{std::chrono::nanoseconds{start_ns[i]}};
      ev.bar.endTime = TimePoint{std::chrono::nanoseconds{end_ns[i]}};
      ev.bar.reason = BarCloseReason::Threshold;
      events.push_back(ev);
    }
    BacktestResult result = runner->runBars(events);
    if (out)
    {
      fillStats(result.computeStats(), out);
    }
    lastResult = std::move(result);
    return 1;
  }

  int runReplaySource(LrvxReplaySourceImpl* source, LrvxBacktestStats* out)
  {
    if (source->cb.on_start != nullptr)
    {
      source->cb.on_start(source->cb.user_data);
    }
    CapiReplaySourceReader reader(source);
    BacktestResult result = runner->run(reader);
    if (source->cb.on_stop != nullptr)
    {
      source->cb.on_stop(source->cb.user_data);
    }
    if (out)
    {
      fillStats(result.computeStats(), out);
    }
    lastResult = std::move(result);
    return 1;
  }
};

static LrvxBacktestRunnerImpl* toBacktestRunner(LrvxBacktestRunnerHandle h)
{
  return static_cast<LrvxBacktestRunnerImpl*>(h);
}

}  // namespace capi_impl

using namespace capi_impl;

// ============================================================
// LrvxRiskManager C API
// ============================================================

LrvxRiskManagerHandle lrvx_risk_manager_create(LrvxRiskManagerCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxRiskManagerHandle>(
      TrackerRegistry<LrvxRiskManagerImpl>::create(LrvxRiskManagerImpl{callbacks}));
  LRVX_CAPI_LEAVE;
}

void lrvx_risk_manager_destroy(LrvxRiskManagerHandle rm)
{
  LRVX_CAPI_ENTER_DESTROY(rm);
  TrackerRegistry<LrvxRiskManagerImpl>::destroy(static_cast<LrvxRiskManagerImpl*>(rm));
  LRVX_CAPI_LEAVE_VOID;
}

LrvxKillSwitchHandle lrvx_kill_switch_create(LrvxKillSwitchCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxKillSwitchHandle>(
      TrackerRegistry<LrvxKillSwitchImpl>::create(LrvxKillSwitchImpl{callbacks}));
  LRVX_CAPI_LEAVE;
}

void lrvx_kill_switch_destroy(LrvxKillSwitchHandle ks)
{
  LRVX_CAPI_ENTER_DESTROY(ks);
  TrackerRegistry<LrvxKillSwitchImpl>::destroy(static_cast<LrvxKillSwitchImpl*>(ks));
  LRVX_CAPI_LEAVE_VOID;
}

LrvxOrderValidatorHandle lrvx_order_validator_create(LrvxOrderValidatorCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxOrderValidatorHandle>(
      TrackerRegistry<LrvxOrderValidatorImpl>::create(LrvxOrderValidatorImpl{callbacks}));
  LRVX_CAPI_LEAVE;
}

void lrvx_order_validator_destroy(LrvxOrderValidatorHandle ov)
{
  LRVX_CAPI_ENTER_DESTROY(ov);
  TrackerRegistry<LrvxOrderValidatorImpl>::destroy(static_cast<LrvxOrderValidatorImpl*>(ov));
  LRVX_CAPI_LEAVE_VOID;
}

LrvxPnLTrackerHandle lrvx_pnl_tracker_create(LrvxPnLTrackerCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxPnLTrackerHandle>(
      TrackerRegistry<LrvxPnLTrackerImpl>::create(LrvxPnLTrackerImpl{callbacks}));
  LRVX_CAPI_LEAVE;
}

void lrvx_pnl_tracker_destroy(LrvxPnLTrackerHandle tracker)
{
  LRVX_CAPI_ENTER_DESTROY(tracker);
  TrackerRegistry<LrvxPnLTrackerImpl>::destroy(static_cast<LrvxPnLTrackerImpl*>(tracker));
  LRVX_CAPI_LEAVE_VOID;
}

LrvxStorageSinkHandle lrvx_storage_sink_create(LrvxStorageSinkCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxStorageSinkHandle>(
      TrackerRegistry<LrvxStorageSinkImpl>::create(LrvxStorageSinkImpl{callbacks}));
  LRVX_CAPI_LEAVE;
}

void lrvx_storage_sink_destroy(LrvxStorageSinkHandle sink)
{
  LRVX_CAPI_ENTER_DESTROY(sink);
  TrackerRegistry<LrvxStorageSinkImpl>::destroy(static_cast<LrvxStorageSinkImpl*>(sink));
  LRVX_CAPI_LEAVE_VOID;
}

LrvxMarketDataRecorderHandle lrvx_market_data_recorder_create(
    LrvxMarketDataRecorderCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxMarketDataRecorderHandle>(
      new LrvxMarketDataRecorderImpl{callbacks});
  LRVX_CAPI_LEAVE;
}

void lrvx_market_data_recorder_destroy(LrvxMarketDataRecorderHandle recorder)
{
  LRVX_CAPI_ENTER_DESTROY(recorder);
  delete static_cast<LrvxMarketDataRecorderImpl*>(recorder);
  LRVX_CAPI_LEAVE_VOID;
}

// ── Binary-log recorder hook ──────────────────────────────────────────
namespace capi_impl
{
struct LrvxBinaryLogRecorderHookImpl
{
  lrvx::replay::BinaryLogRecorderHook hook;
  // LrvxMarketDataRecorderImpl whose callbacks bridge engine events
  // straight into hook.onTrade / onBookUpdate. user_data points at
  // `this`. Lifetime is tied to the owning impl — DO NOT separately
  // free via lrvx_market_data_recorder_destroy.
  LrvxMarketDataRecorderImpl recorder_view{};

  explicit LrvxBinaryLogRecorderHookImpl(lrvx::replay::BinaryLogRecorderHookConfig cfg)
      : hook(std::move(cfg))
  {
  }
};

static void blrhOnTrade(void* ud, const LrvxTradeData* t)
{
  if (!t)
  {
    return;
  }
  auto* self = static_cast<LrvxBinaryLogRecorderHookImpl*>(ud);
  self->hook.onTrade(t->symbol, t->price_raw, t->quantity_raw,
                     t->is_buy != 0, t->exchange_ts_ns, /*recv_ts_ns=*/0);
}

static void blrhOnBookUpdate(void* ud, uint32_t symbol, uint8_t is_snapshot,
                             const LrvxBookLevel* bids, uint32_t n_bids,
                             const LrvxBookLevel* asks, uint32_t n_asks,
                             int64_t exchange_ts_ns)
{
  auto* self = static_cast<LrvxBinaryLogRecorderHookImpl*>(ud);
  auto* bid_levels = reinterpret_cast<const lrvx::replay::BookLevel*>(bids);
  auto* ask_levels = reinterpret_cast<const lrvx::replay::BookLevel*>(asks);
  self->hook.onBookUpdate(symbol, is_snapshot, bid_levels, n_bids,
                          ask_levels, n_asks, exchange_ts_ns, /*recv_ts_ns=*/0);
}

static void blrhOnStart(void* ud)
{
  static_cast<LrvxBinaryLogRecorderHookImpl*>(ud)->hook.start();
}

static void blrhOnStop(void* ud)
{
  static_cast<LrvxBinaryLogRecorderHookImpl*>(ud)->hook.stop();
}
}  // namespace capi_impl

LrvxBinaryLogRecorderHookHandle
lrvx_binary_log_recorder_hook_create(const char* output_dir,
                                     uint64_t max_segment_mb,
                                     uint8_t exchange_id,
                                     uint8_t compression)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return lrvx_binary_log_recorder_hook_create_ex(output_dir, max_segment_mb,
                                                 exchange_id, compression,
                                                 nullptr, nullptr);
  LRVX_CAPI_LEAVE;
}

LrvxBinaryLogRecorderHookHandle
lrvx_binary_log_recorder_hook_create_ex(const char* output_dir,
                                        uint64_t max_segment_mb,
                                        uint8_t exchange_id,
                                        uint8_t compression,
                                        const char* exchange_name,
                                        const char* instrument_type)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  lrvx::replay::BinaryLogRecorderHookConfig cfg{};
  cfg.output_dir = output_dir ? output_dir : "";
  cfg.max_segment_bytes = replay::segmentBytesFromMb(max_segment_mb);
  cfg.exchange_id = exchange_id;
  cfg.compression = static_cast<lrvx::replay::CompressionType>(compression);

  const bool has_exchange = exchange_name && *exchange_name;
  const bool has_instrument = instrument_type && *instrument_type;
  if (has_exchange || has_instrument)
  {
    lrvx::replay::RecordingMetadata meta{};
    if (has_exchange)
    {
      meta.exchange = exchange_name;
    }
    if (has_instrument)
    {
      meta.instrument_type = instrument_type;
    }
    cfg.metadata = std::move(meta);
  }

  auto* impl = new capi_impl::LrvxBinaryLogRecorderHookImpl(std::move(cfg));
  impl->recorder_view.cb.on_trade = &capi_impl::blrhOnTrade;
  impl->recorder_view.cb.on_book_update = &capi_impl::blrhOnBookUpdate;
  impl->recorder_view.cb.on_start = &capi_impl::blrhOnStart;
  impl->recorder_view.cb.on_stop = &capi_impl::blrhOnStop;
  impl->recorder_view.cb.user_data = impl;
  // Borrowed: the recorder handle callers get from
  // lrvx_binary_log_recorder_hook_as_recorder points at this member, so
  // lrvx_market_data_recorder_destroy on it would free part of the hook.
  // The header has always said not to; registering it means a caller that
  // does anyway gets a no-op instead of a corrupted heap.
  LrvxBorrowedHandles::add(&impl->recorder_view);
  return static_cast<LrvxBinaryLogRecorderHookHandle>(impl);
  LRVX_CAPI_LEAVE;
}

void lrvx_binary_log_recorder_hook_destroy(LrvxBinaryLogRecorderHookHandle h)
{
  LRVX_CAPI_ENTER_DESTROY(h);
  auto* impl = static_cast<capi_impl::LrvxBinaryLogRecorderHookImpl*>(h);
  LrvxBorrowedHandles::remove(&impl->recorder_view);
  delete impl;
  LRVX_CAPI_LEAVE_VOID;
}

LrvxMarketDataRecorderHandle
lrvx_binary_log_recorder_hook_as_recorder(LrvxBinaryLogRecorderHookHandle h)
{
  LRVX_CAPI_ENTER(h);
  if (!h)
  {
    return nullptr;
  }
  return static_cast<LrvxMarketDataRecorderHandle>(
      &static_cast<capi_impl::LrvxBinaryLogRecorderHookImpl*>(h)->recorder_view);
  LRVX_CAPI_LEAVE;
}

void lrvx_binary_log_recorder_hook_add_symbol(LrvxBinaryLogRecorderHookHandle h,
                                              uint32_t symbol_id,
                                              const char* name,
                                              const char* base,
                                              const char* quote,
                                              int8_t price_precision,
                                              int8_t qty_precision)
{
  LRVX_CAPI_ENTER_VOID(h);
  if (!h)
  {
    return;
  }
  lrvx::replay::SymbolInfo info;
  info.symbol_id = symbol_id;
  info.name = name ? name : "";
  info.base_asset = base ? base : "";
  info.quote_asset = quote ? quote : "";
  info.price_precision = price_precision;
  info.qty_precision = qty_precision;
  static_cast<capi_impl::LrvxBinaryLogRecorderHookImpl*>(h)->hook.addSymbol(info);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_binary_log_recorder_hook_flush(LrvxBinaryLogRecorderHookHandle h)
{
  LRVX_CAPI_ENTER_VOID(h);
  if (h)
  {
    static_cast<capi_impl::LrvxBinaryLogRecorderHookImpl*>(h)->hook.flush();
  }
  LRVX_CAPI_LEAVE_VOID;
}

LrvxWriterStats lrvx_binary_log_recorder_hook_stats(LrvxBinaryLogRecorderHookHandle h)
{
  LRVX_CAPI_ENTER(h);
  if (!h)
  {
    return {};
  }
  auto s = static_cast<capi_impl::LrvxBinaryLogRecorderHookImpl*>(h)->hook.stats();
  return {s.bytes_written, s.trades_written + s.book_updates_written,
          s.segments_created, s.trades_written};
  LRVX_CAPI_LEAVE;
}

uint64_t lrvx_binary_log_recorder_hook_errors(LrvxBinaryLogRecorderHookHandle h)
{
  LRVX_CAPI_ENTER(h);
  return static_cast<capi_impl::LrvxBinaryLogRecorderHookImpl*>(h)->hook.stats().errors;
  LRVX_CAPI_LEAVE;
}

LrvxReplaySourceHandle lrvx_replay_source_create(LrvxReplaySourceCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxReplaySourceHandle>(
      new LrvxReplaySourceImpl{callbacks});
  LRVX_CAPI_LEAVE;
}

void lrvx_replay_source_destroy(LrvxReplaySourceHandle source)
{
  LRVX_CAPI_ENTER_DESTROY(source);
  delete static_cast<LrvxReplaySourceImpl*>(source);
  LRVX_CAPI_LEAVE_VOID;
}

uint8_t lrvx_replay_source_seek_to(LrvxReplaySourceHandle source, int64_t timestamp_ns)
{
  LRVX_CAPI_ENTER(source);
  auto* s = static_cast<LrvxReplaySourceImpl*>(source);
  if (s == nullptr || s->cb.seek_to == nullptr)
  {
    return 0;
  }
  return s->cb.seek_to(s->cb.user_data, timestamp_ns);
  LRVX_CAPI_LEAVE;
}

LrvxExecutionListenerHandle
lrvx_execution_listener_create(LrvxExecutionListenerCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxExecutionListenerHandle>(
      new LrvxExecutionListenerImpl{callbacks});
  LRVX_CAPI_LEAVE;
}

void lrvx_execution_listener_destroy(LrvxExecutionListenerHandle listener)
{
  LRVX_CAPI_ENTER_DESTROY(listener);
  delete static_cast<LrvxExecutionListenerImpl*>(listener);
  LRVX_CAPI_LEAVE_VOID;
}

LrvxExecutorHandle lrvx_executor_create(LrvxExecutorCallbacks callbacks)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return static_cast<LrvxExecutorHandle>(
      TrackerRegistry<LrvxExecutorImpl>::create(LrvxExecutorImpl{callbacks}));
  LRVX_CAPI_LEAVE;
}

void lrvx_executor_destroy(LrvxExecutorHandle executor)
{
  LRVX_CAPI_ENTER_DESTROY(executor);
  TrackerRegistry<LrvxExecutorImpl>::destroy(static_cast<LrvxExecutorImpl*>(executor));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_executor_get_capabilities(LrvxExecutorHandle executor,
                                    LrvxExchangeCapabilities* caps_out)
{
  LRVX_CAPI_ENTER_VOID(executor);
  if (caps_out == nullptr)
  {
    return;
  }
  *caps_out = LrvxExchangeCapabilities{};
  auto* impl = static_cast<LrvxExecutorImpl*>(executor);
  if (impl == nullptr || impl->cb.capabilities == nullptr)
  {
    return;
  }
  impl->cb.capabilities(impl->cb.user_data, caps_out);
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// Logger callback adapter
// ============================================================

namespace
{

// The callback lrvx_set_log_callback installed. One adapter is the global
// logger from the first call on and is never freed, so a thread that loaded
// it just before a replacement still calls into live memory; with no
// callback set it writes to the console, as the default logger does. The
// callback it forwards to is swapped under a mutex, and a replacement waits
// for the calls already inside the old callback on other threads to return:
// once lrvx_set_log_callback returns, the old callback is neither running
// elsewhere nor called again, and its user data may be freed. The adapter
// used to be freed right after the swap, while a logging thread could still
// be in it.
class CapiCallbackLogger : public lrvx::ILogger
{
 public:
  void info(std::string_view msg) override { dispatch(lrvx::LogLevel::Info, msg); }
  void warn(std::string_view msg) override { dispatch(lrvx::LogLevel::Warn, msg); }
  void error(std::string_view msg) override { dispatch(lrvx::LogLevel::Error, msg); }

  void set(LrvxLogCallback cb, void* ud)
  {
    std::shared_ptr<Target> old;
    {
      std::lock_guard<std::mutex> lock(_mutex);
      old = std::move(_target);
      if (cb != nullptr)
      {
        _target = std::make_shared<Target>(cb, ud);
      }
    }
    if (old == nullptr)
    {
      return;
    }
    // A callback that replaces or removes itself, at any depth of logging
    // from inside itself, has its own calls in flight on this thread; it
    // waits only for the other threads'.
    const auto own = static_cast<int>(std::count(t_frames.begin(), t_frames.end(), old.get()));
    while (old->inFlight.load(std::memory_order_acquire) > own)
    {
      std::this_thread::yield();
    }
  }

 private:
  struct Target
  {
    Target(LrvxLogCallback c, void* u) : cb(c), ud(u) {}
    LrvxLogCallback cb;
    void* ud;
    std::atomic<int> inFlight{0};
  };

  // Ends one call into a target, however the callback leaves: a call left
  // counted would make every later replacement wait for it forever.
  struct Frame
  {
    explicit Frame(std::shared_ptr<Target> target) : t(std::move(target))
    {
      t_frames.push_back(t.get());
    }
    ~Frame()
    {
      t_frames.pop_back();
      t->inFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
    std::shared_ptr<Target> t;
  };

  void dispatch(lrvx::LogLevel level, std::string_view msg)
  {
    std::shared_ptr<Target> t;
    {
      std::lock_guard<std::mutex> lock(_mutex);
      t = _target;
      if (t != nullptr)
      {
        t->inFlight.fetch_add(1, std::memory_order_acq_rel);
      }
    }
    if (t == nullptr)
    {
      _console.log(level, msg);
      return;
    }
    Frame frame(std::move(t));
    // string_view is not guaranteed null-terminated; the C callback expects
    // const char*. Construct a std::string for the call duration.
    const std::string s(msg);
    frame.t->cb(frame.t->ud, static_cast<int32_t>(level), s.c_str());
  }

  std::mutex _mutex;
  std::shared_ptr<Target> _target;
  lrvx::ConsoleLogger _console;
  // The targets this thread is inside, innermost last.
  static thread_local std::vector<const Target*> t_frames;
};

thread_local std::vector<const CapiCallbackLogger::Target*> CapiCallbackLogger::t_frames;

CapiCallbackLogger& capiLogger()
{
  static auto* logger = new CapiCallbackLogger;
  return *logger;
}

}  // namespace

void lrvx_set_log_callback(LrvxLogCallback callback, void* user_data)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  CapiCallbackLogger& logger = capiLogger();
  // The adapter stays the global logger either way. Swapping the global to
  // the default and the adapter's target in two steps let two concurrent
  // calls interleave so that the adapter stayed installed with no target.
  logger.set(callback, user_data);
  lrvx::setGlobalLogger(&logger);
  LRVX_CAPI_LEAVE_VOID;
}

LrvxRunnerHandle lrvx_runner_create(LrvxRegistryHandle registry,
                                    LrvxOnSignalCallback on_signal,
                                    void* user_data)
{
  LRVX_CAPI_ENTER(registry);
  return static_cast<LrvxRunnerHandle>(new LrvxRunnerImpl(toOnSignal(on_signal, user_data)));
  LRVX_CAPI_LEAVE;
}

void lrvx_runner_destroy(LrvxRunnerHandle runner)
{
  LRVX_CAPI_ENTER_DESTROY(runner);
  delete toRunner(runner);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_add_strategy(LrvxRunnerHandle runner, LrvxStrategyHandle strategy)
{
  LRVX_CAPI_ENTER_VOID(runner);
  LRVX_CAPI_REQUIRE_VOID(strategy);
  toRunner(runner)->addStrategy(toStrategy(strategy));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_risk_manager(LrvxRunnerHandle runner, LrvxRiskManagerHandle rm)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setRiskManager(static_cast<capi_impl::LrvxRiskManagerImpl*>(rm));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_kill_switch(LrvxRunnerHandle runner, LrvxKillSwitchHandle ks)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setKillSwitch(static_cast<capi_impl::LrvxKillSwitchImpl*>(ks));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_order_validator(LrvxRunnerHandle runner, LrvxOrderValidatorHandle ov)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setOrderValidator(
      static_cast<capi_impl::LrvxOrderValidatorImpl*>(ov));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_pnl_tracker(LrvxRunnerHandle runner, LrvxPnLTrackerHandle tracker)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setPnLTracker(
      static_cast<capi_impl::LrvxPnLTrackerImpl*>(tracker));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_storage_sink(LrvxRunnerHandle runner, LrvxStorageSinkHandle sink)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setStorageSink(
      static_cast<capi_impl::LrvxStorageSinkImpl*>(sink));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_executor(LrvxRunnerHandle runner, LrvxExecutorHandle executor)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setExecutor(
      static_cast<capi_impl::LrvxExecutorImpl*>(executor));
  LRVX_CAPI_LEAVE_VOID;
}

uint8_t lrvx_runner_seed_position(LrvxRunnerHandle runner, LrvxStrategyHandle strategy,
                                  uint32_t symbol, int64_t position_raw,
                                  int64_t avg_entry_price_raw)
{
  LRVX_CAPI_ENTER(runner);
  LRVX_CAPI_REQUIRE(strategy);
  toRunner(runner)->host.seedPosition(*toStrategy(strategy), symbol,
                                      Quantity::fromRaw(position_raw),
                                      Price::fromRaw(avg_entry_price_raw));
  return 1;
  LRVX_CAPI_LEAVE;
}

uint8_t lrvx_live_engine_seed_position(LrvxLiveEngineHandle engine, LrvxStrategyHandle strategy,
                                       uint32_t symbol, int64_t position_raw,
                                       int64_t avg_entry_price_raw)
{
  LRVX_CAPI_ENTER(engine);
  LRVX_CAPI_REQUIRE(strategy);
  toLiveEngine(engine)->host.seedPosition(*toStrategy(strategy), symbol,
                                          Quantity::fromRaw(position_raw),
                                          Price::fromRaw(avg_entry_price_raw));
  return 1;
  LRVX_CAPI_LEAVE;
}

int32_t lrvx_order_trailing_bps(const LrvxOrder* order)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(order);
  return trailingBpsInCallback(order);
  LRVX_CAPI_LEAVE;
}

void lrvx_runner_order_closed(LrvxRunnerHandle runner, uint64_t order_id)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->host.orderClosed(order_id);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_order_event(LrvxRunnerHandle runner, const LrvxOrderEventData* event)
{
  LRVX_CAPI_ENTER_VOID(runner);
  LRVX_CAPI_REQUIRE_VOID(event);
  toRunner(runner)->host.onOrderEvent(toOrderEvent(*event));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_market_data_recorder(LrvxRunnerHandle runner,
                                          LrvxMarketDataRecorderHandle recorder)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setMarketDataRecorder(
      static_cast<capi_impl::LrvxMarketDataRecorderImpl*>(recorder));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_attach_trace_recorder(LrvxRunnerHandle runner, LrvxRunRecorderHandle recorder)
{
  LRVX_CAPI_ENTER_VOID(runner);
  // recorder is a `lrvx::run::TraceRecorder*` (from
  // `lrvx_run_recorder_create`) or NULL to detach.
  toRunner(runner)->attachTraceRecorder(static_cast<lrvx::run::TraceRecorder*>(recorder));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_trace_feed_ts_ns(LrvxRunnerHandle runner, int64_t feed_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->host.signals().setTraceFeedTsNs(feed_ts_ns);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_trace_order_event(LrvxRunnerHandle runner, uint64_t order_id,
                                   uint64_t parent_signal_id, uint32_t symbol_id,
                                   uint8_t event_kind, uint8_t side, uint8_t order_type,
                                   int64_t price_raw, int64_t qty_raw, uint32_t flags)
{
  LRVX_CAPI_ENTER_VOID(runner);
  SignalPath& signals = toRunner(runner)->host.signals();
  const auto rec = signals.traceRecorder();
  if (!rec)
  {
    return;
  }
  lrvx::run::OrderEventView e;
  e.run_ts_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
  e.feed_ts_ns = signals.traceFeedTsNs();
  e.order_id = order_id;
  e.parent_signal_id = parent_signal_id;
  e.symbol_id = symbol_id;
  e.event_kind = static_cast<lrvx::run::OrderEventKind>(event_kind);
  e.side = side;
  e.order_type = order_type;
  e.price_raw = price_raw;
  e.qty_raw = qty_raw;
  e.flags = flags;
  rec->writeOrderEvent(e);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_trace_fill(LrvxRunnerHandle runner, uint64_t order_id, uint64_t fill_id,
                            int64_t price_raw, int64_t qty_raw, int64_t fee_raw,
                            uint32_t symbol_id, uint8_t side, uint8_t liquidity)
{
  LRVX_CAPI_ENTER_VOID(runner);
  SignalPath& signals = toRunner(runner)->host.signals();
  const auto rec = signals.traceRecorder();
  if (!rec)
  {
    return;
  }
  lrvx::run::FillView f;
  f.run_ts_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
  f.feed_ts_ns = signals.traceFeedTsNs();
  f.order_id = order_id;
  f.fill_id = fill_id;
  f.price_raw = price_raw;
  f.qty_raw = qty_raw;
  f.fee_raw = fee_raw;
  f.symbol_id = symbol_id;
  f.side = side;
  f.liquidity = static_cast<lrvx::run::FillLiquidity>(liquidity);
  rec->writeFill(f);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_start(LrvxRunnerHandle runner)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->host.start();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_stop(LrvxRunnerHandle runner)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->host.stop();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_trade(LrvxRunnerHandle runner, uint32_t symbol,
                          double price, double qty, uint8_t is_buy,
                          int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->host.onTrade(
      toTradeEvent(symbol, price, qty, is_buy != 0, exchange_ts_ns));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_book_snapshot(LrvxRunnerHandle runner, uint32_t symbol,
                                  const double* bid_prices, const double* bid_qtys,
                                  uint32_t n_bids,
                                  const double* ask_prices, const double* ask_qtys,
                                  uint32_t n_asks,
                                  int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(runner);
  auto* impl = toRunner(runner);
  BookUpdateEvent ev(&impl->bookMemory);
  fillBookSnapshot(ev.update, symbol, bid_prices, bid_qtys, n_bids, ask_prices, ask_qtys, n_asks,
                   exchange_ts_ns);
  impl->host.onBookUpdate(ev);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_book_top(LrvxRunnerHandle runner, uint32_t symbol,
                             uint8_t has_bid, double bid_price, double bid_qty,
                             uint8_t has_ask, double ask_price, double ask_qty,
                             int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(runner);
  auto* impl = toRunner(runner);
  BookUpdateEvent ev(&impl->bookMemory);
  fillBookTop(ev.update, symbol, has_bid != 0, bid_price, bid_qty, has_ask != 0, ask_price,
              ask_qty, exchange_ts_ns);
  impl->host.onBookUpdate(ev);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_bar(LrvxRunnerHandle runner, uint32_t symbol,
                        uint8_t bar_type, uint64_t bar_type_param,
                        double open, double high, double low, double close,
                        double volume, double buy_volume,
                        int64_t start_time_ns, int64_t end_time_ns,
                        uint8_t close_reason)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->host.onBar(toBarEvent(symbol, bar_type, bar_type_param, open, high, low, close,
                                          volume, buy_volume, start_time_ns, end_time_ns,
                                          close_reason));
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// LrvxLiveEngine C API
// ============================================================

LrvxLiveEngineHandle lrvx_live_engine_create(LrvxRegistryHandle registry)
{
  LRVX_CAPI_ENTER(registry);
  return static_cast<LrvxLiveEngineHandle>(new LrvxLiveEngineImpl);
  LRVX_CAPI_LEAVE;
}

void lrvx_live_engine_destroy(LrvxLiveEngineHandle engine)
{
  LRVX_CAPI_ENTER_DESTROY(engine);
  delete toLiveEngine(engine);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_add_strategy(LrvxLiveEngineHandle engine,
                                   LrvxStrategyHandle strategy,
                                   LrvxOnSignalCallback on_signal,
                                   void* user_data)
{
  LRVX_CAPI_ENTER_VOID(engine);
  LRVX_CAPI_REQUIRE_VOID(strategy);
  toLiveEngine(engine)->addStrategy(toStrategy(strategy), toOnSignal(on_signal, user_data));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_set_risk_manager(LrvxLiveEngineHandle engine, LrvxRiskManagerHandle rm)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->setRiskManager(
      static_cast<capi_impl::LrvxRiskManagerImpl*>(rm));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_set_kill_switch(LrvxLiveEngineHandle engine, LrvxKillSwitchHandle ks)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->setKillSwitch(
      static_cast<capi_impl::LrvxKillSwitchImpl*>(ks));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_set_order_validator(LrvxLiveEngineHandle engine,
                                          LrvxOrderValidatorHandle ov)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->setOrderValidator(
      static_cast<capi_impl::LrvxOrderValidatorImpl*>(ov));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_set_pnl_tracker(LrvxLiveEngineHandle engine,
                                      LrvxPnLTrackerHandle tracker)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->setPnLTracker(
      static_cast<capi_impl::LrvxPnLTrackerImpl*>(tracker));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_set_storage_sink(LrvxLiveEngineHandle engine,
                                       LrvxStorageSinkHandle sink)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->setStorageSink(
      static_cast<capi_impl::LrvxStorageSinkImpl*>(sink));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_set_market_data_recorder(LrvxLiveEngineHandle engine,
                                               LrvxMarketDataRecorderHandle recorder)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->setMarketDataRecorder(
      static_cast<capi_impl::LrvxMarketDataRecorderImpl*>(recorder));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_set_executor(LrvxLiveEngineHandle engine,
                                   LrvxExecutorHandle executor)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->setExecutor(
      static_cast<capi_impl::LrvxExecutorImpl*>(executor));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_order_closed(LrvxLiveEngineHandle engine, uint64_t order_id)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->host.orderClosed(order_id);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_on_order_event(LrvxLiveEngineHandle engine, const LrvxOrderEventData* event)
{
  LRVX_CAPI_ENTER_VOID(engine);
  LRVX_CAPI_REQUIRE_VOID(event);
  toLiveEngine(engine)->host.reportOrderEvent(toOrderEvent(*event));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_drain(LrvxLiveEngineHandle engine)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->host.drain();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_start(LrvxLiveEngineHandle engine)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->host.start();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_stop(LrvxLiveEngineHandle engine)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->host.stop();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_publish_trade(LrvxLiveEngineHandle engine,
                                    uint32_t symbol,
                                    double price, double qty, uint8_t is_buy,
                                    int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->host.publishTrade(
      toTradeEvent(symbol, price, qty, is_buy != 0, exchange_ts_ns));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_publish_book_snapshot(LrvxLiveEngineHandle engine,
                                            uint32_t symbol,
                                            const double* bid_prices,
                                            const double* bid_qtys,
                                            uint32_t n_bids,
                                            const double* ask_prices,
                                            const double* ask_qtys,
                                            uint32_t n_asks,
                                            int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(engine);
  LiveEngine& host = toLiveEngine(engine)->host;
  if (auto ev = host.acquireBook())
  {
    fillBookSnapshot((*ev)->update, symbol, bid_prices, bid_qtys, n_bids, ask_prices, ask_qtys,
                     n_asks, exchange_ts_ns);
    host.publishBook(std::move(*ev));
  }
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_publish_book_top(LrvxLiveEngineHandle engine, uint32_t symbol,
                                       uint8_t has_bid, double bid_price, double bid_qty,
                                       uint8_t has_ask, double ask_price, double ask_qty,
                                       int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(engine);
  LiveEngine& host = toLiveEngine(engine)->host;
  if (auto ev = host.acquireBook())
  {
    fillBookTop((*ev)->update, symbol, has_bid != 0, bid_price, bid_qty, has_ask != 0, ask_price,
                ask_qty, exchange_ts_ns);
    host.publishBook(std::move(*ev));
  }
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_publish_bar(LrvxLiveEngineHandle engine,
                                  uint32_t symbol,
                                  uint8_t bar_type, uint64_t bar_type_param,
                                  double open, double high, double low, double close,
                                  double volume, double buy_volume,
                                  int64_t start_time_ns, int64_t end_time_ns,
                                  uint8_t close_reason)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->host.publishBar(toBarEvent(symbol, bar_type, bar_type_param, open, high,
                                                   low, close, volume, buy_volume, start_time_ns,
                                                   end_time_ns, close_reason));
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// LrvxBacktestRunner C API
// ============================================================

LrvxBacktestRunnerHandle lrvx_backtest_runner_create(LrvxRegistryHandle registry,
                                                     double fee_rate,
                                                     double initial_capital)
{
  LRVX_CAPI_ENTER(registry);
  return static_cast<LrvxBacktestRunnerHandle>(
      new LrvxBacktestRunnerImpl(toRegistry(registry), fee_rate, initial_capital));
  LRVX_CAPI_LEAVE;
}

void lrvx_backtest_runner_destroy(LrvxBacktestRunnerHandle h)
{
  LRVX_CAPI_ENTER_DESTROY(h);
  delete toBacktestRunner(h);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_backtest_runner_set_strategy(LrvxBacktestRunnerHandle h,
                                       LrvxStrategyHandle strategy)
{
  LRVX_CAPI_ENTER_VOID(h);
  toBacktestRunner(h)->setStrategy(toStrategy(strategy));
  LRVX_CAPI_LEAVE_VOID;
}

int lrvx_backtest_runner_run_csv(LrvxBacktestRunnerHandle h,
                                 const char* path,
                                 const char* symbol,
                                 LrvxBacktestStats* out)
{
  LRVX_CAPI_ENTER(h);
  LRVX_CAPI_REQUIRE(path);
  return toBacktestRunner(h)->runCsv(path, symbol, out);
  LRVX_CAPI_LEAVE;
}

int lrvx_backtest_runner_run_tape(LrvxBacktestRunnerHandle h,
                                  const char* tape_dir,
                                  LrvxBacktestStats* out)
{
  LRVX_CAPI_ENTER(h);
  LRVX_CAPI_REQUIRE(tape_dir);
  return toBacktestRunner(h)->runTape(tape_dir, out);
  LRVX_CAPI_LEAVE;
}

int lrvx_backtest_runner_run_tapes(LrvxBacktestRunnerHandle h,
                                   const char* const* tape_dirs,
                                   uint32_t n_dirs,
                                   LrvxBacktestStats* out)
{
  LRVX_CAPI_ENTER(h);
  // An empty list may come with no array behind it; it fails below as an
  // empty list, not as a missing argument.
  if (n_dirs > 0)
  {
    LRVX_CAPI_REQUIRE(tape_dirs);
  }
  return toBacktestRunner(h)->runTapes(tape_dirs, n_dirs, out);
  LRVX_CAPI_LEAVE;
}

int lrvx_backtest_runner_run_ohlcv(LrvxBacktestRunnerHandle h,
                                   const int64_t* timestamps_ns,
                                   const double* close_prices,
                                   uint32_t n,
                                   const char* symbol,
                                   LrvxBacktestStats* out)
{
  LRVX_CAPI_ENTER(h);
  // No bars need no arrays behind them.
  if (n > 0)
  {
    LRVX_CAPI_REQUIRE(timestamps_ns);
    LRVX_CAPI_REQUIRE(close_prices);
  }
  return toBacktestRunner(h)->runOhlcv(timestamps_ns, close_prices, n, symbol, out);
  LRVX_CAPI_LEAVE;
}

int lrvx_backtest_runner_run_bars(LrvxBacktestRunnerHandle h,
                                  const int64_t* start_time_ns,
                                  const int64_t* end_time_ns,
                                  const double* open,
                                  const double* high,
                                  const double* low,
                                  const double* close,
                                  const double* volume,
                                  uint32_t n,
                                  const char* symbol,
                                  uint8_t bar_type,
                                  uint64_t bar_type_param,
                                  LrvxBacktestStats* out)
{
  LRVX_CAPI_ENTER(h);
  // volume may be NULL: the bars then carry zero volume.
  if (n > 0)
  {
    LRVX_CAPI_REQUIRE(start_time_ns);
    LRVX_CAPI_REQUIRE(end_time_ns);
    LRVX_CAPI_REQUIRE(open);
    LRVX_CAPI_REQUIRE(high);
    LRVX_CAPI_REQUIRE(low);
    LRVX_CAPI_REQUIRE(close);
  }
  return toBacktestRunner(h)->runFullBars(start_time_ns, end_time_ns,
                                          open, high, low, close, volume,
                                          n, symbol, bar_type, bar_type_param, out);
  LRVX_CAPI_LEAVE;
}

int lrvx_backtest_runner_run_replay_source(LrvxBacktestRunnerHandle h,
                                           LrvxReplaySourceHandle source,
                                           LrvxBacktestStats* out)
{
  LRVX_CAPI_ENTER(h);
  LRVX_CAPI_REQUIRE(source);
  return toBacktestRunner(h)->runReplaySource(
      static_cast<capi_impl::LrvxReplaySourceImpl*>(source), out);
  LRVX_CAPI_LEAVE;
}

LrvxBacktestResultHandle lrvx_backtest_runner_take_result(LrvxBacktestRunnerHandle h)
{
  LRVX_CAPI_ENTER(h);
  auto* impl = toBacktestRunner(h);
  if (!impl->lastResult.has_value())
  {
    return nullptr;
  }
  auto* out = new LrvxBacktestResultImpl();
  out->config = impl->lastResult->config();
  out->result = std::make_unique<BacktestResult>(*impl->lastResult);
  return static_cast<LrvxBacktestResultHandle>(out);
  LRVX_CAPI_LEAVE;
}

void lrvx_backtest_runner_add_execution_listener(LrvxBacktestRunnerHandle h,
                                                 LrvxExecutionListenerHandle listener)
{
  LRVX_CAPI_ENTER_VOID(h);
  toBacktestRunner(h)->addExecutionListener(
      static_cast<capi_impl::LrvxExecutionListenerImpl*>(listener));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_backtest_runner_set_executor(LrvxBacktestRunnerHandle h,
                                       LrvxExecutorHandle executor)
{
  LRVX_CAPI_ENTER_VOID(h);
  toBacktestRunner(h)->setExecutor(
      static_cast<capi_impl::LrvxExecutorImpl*>(executor));
  LRVX_CAPI_LEAVE_VOID;
}

// Pre-trade gate parity with the live runner. The Impl wrappers
// already inherit from the IRiskManager / IKillSwitch / IOrderValidator
// / IPnLTracker interfaces, so the cast handed to the BacktestRunner
// setters is direct.
void lrvx_backtest_runner_set_risk_manager(LrvxBacktestRunnerHandle h,
                                           LrvxRiskManagerHandle rm)
{
  LRVX_CAPI_ENTER_VOID(h);
  toBacktestRunner(h)->setRiskManager(
      static_cast<capi_impl::LrvxRiskManagerImpl*>(rm));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_backtest_runner_set_kill_switch(LrvxBacktestRunnerHandle h,
                                          LrvxKillSwitchHandle ks)
{
  LRVX_CAPI_ENTER_VOID(h);
  toBacktestRunner(h)->setKillSwitch(
      static_cast<capi_impl::LrvxKillSwitchImpl*>(ks));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_backtest_runner_set_order_validator(LrvxBacktestRunnerHandle h,
                                              LrvxOrderValidatorHandle ov)
{
  LRVX_CAPI_ENTER_VOID(h);
  toBacktestRunner(h)->setOrderValidator(
      static_cast<capi_impl::LrvxOrderValidatorImpl*>(ov));
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// Walk-forward
// ============================================================

namespace
{

// Throws for a size the runner refuses, so that a call that only counts the
// folds, and one over an empty file, refuse it as a run does.
WalkForwardConfig toWalkForwardConfig(const LrvxWalkForwardConfig& cfg)
{
  WalkForwardConfig wcfg{};
  wcfg.mode = (cfg.mode == 0) ? WalkForwardMode::Anchored : WalkForwardMode::Sliding;
  wcfg.trainSize = cfg.train_size;
  wcfg.testSize = cfg.test_size;
  wcfg.step = cfg.step;
  wcfg.minTrainSize = cfg.min_train_size;
  validateWalkForwardConfig(wcfg);
  return wcfg;
}

// The close bars of the CSV for `symbol`. Throws with the path for a file that
// cannot be read and with the name for a symbol the registry does not hold.
std::vector<OhlcvReplaySource::Bar> readWalkForwardBars(const SymbolRegistry* registry,
                                                        const char* csv_path, const char* symbol)
{
  const uint32_t symId = resolveRunSymbol(registry, symbol);
  std::vector<OhlcvReplaySource::Bar> bars;
  util::readOhlcvCsv(csv_path, util::CsvColumns::CloseOnly,
                     [&](const util::OhlcvCsvRow& row)
                     { bars.push_back({row.timestampNs, Price::fromDouble(row.close).raw(), symId}); });
  return bars;
}

// The fold count `bars` bars give under `wcfg`, without running anything.
uint32_t countWalkForwardFolds(uint64_t n, const WalkForwardConfig& wcfg)
{
  const uint64_t step = wcfg.step == 0 ? wcfg.testSize : wcfg.step;
  if (wcfg.testSize == 0 || step == 0)
  {
    return 0;
  }
  if (wcfg.mode == WalkForwardMode::Anchored)
  {
    const uint64_t firstSplit = wcfg.minTrainSize > 0 ? wcfg.minTrainSize : wcfg.testSize;
    if (firstSplit + wcfg.testSize > n)
    {
      return 0;
    }
    return static_cast<uint32_t>((n - firstSplit - wcfg.testSize) / step + 1);
  }
  if (wcfg.trainSize + wcfg.testSize > n)
  {
    return 0;
  }
  return static_cast<uint32_t>((n - wcfg.trainSize - wcfg.testSize) / step + 1);
}

// Runs every fold over `bars`, asking `factory` for a strategy per window.
std::vector<WalkForwardFold> runWalkForwardFolds(const std::vector<OhlcvReplaySource::Bar>& bars,
                                                 double fee_rate, double initial_capital,
                                                 const WalkForwardConfig& wcfg,
                                                 LrvxWalkForwardFactoryFn factory,
                                                 void* user_data)
{
  // A file with a header and no rows is no data, not an error: zero folds,
  // like any file too short for one.
  if (bars.empty())
  {
    return {};
  }
  BacktestConfig bcfg{};
  bcfg.feeRate = fee_rate;
  bcfg.initialCapital = initial_capital;
  bcfg.usePercentageFee = true;

  WalkForwardRunner wfr(bcfg, wcfg);
  wfr.setStrategyFactory([factory, user_data](std::size_t foldIdx) -> IStrategy*
                         {
                           LrvxStrategyHandle h = factory(user_data, foldIdx);
                           return reinterpret_cast<BridgeStrategy*>(h); });
  return wfr.run(bars);
}

void fillFoldStruct(const WalkForwardFold& f, LrvxWalkForwardFold* out)
{
  out->fold_index = f.foldIndex;
  out->train_start_bar = f.trainStartBar;
  out->train_end_bar = f.trainEndBar;
  out->test_start_bar = f.testStartBar;
  out->test_end_bar = f.testEndBar;
  out->train_start_ns = static_cast<int64_t>(f.trainStartNs);
  out->train_end_ns = static_cast<int64_t>(f.trainEndNs);
  out->test_start_ns = static_cast<int64_t>(f.testStartNs);
  out->test_end_ns = static_cast<int64_t>(f.testEndNs);
  fillStatsStruct(f.trainStats, &out->train_stats);
  fillStatsStruct(f.testStats, &out->test_stats);
}

}  // namespace

uint32_t lrvx_walk_forward_run_csv(LrvxRegistryHandle reg_handle,
                                   const char* csv_path, const char* symbol,
                                   double fee_rate, double initial_capital,
                                   const LrvxWalkForwardConfig* cfg,
                                   LrvxWalkForwardFactoryFn factory,
                                   void* user_data,
                                   LrvxWalkForwardFold* folds_out,
                                   uint32_t max_folds)
{
  LRVX_CAPI_ENTER(reg_handle);
  LRVX_CAPI_REQUIRE(csv_path);
  LRVX_CAPI_REQUIRE(cfg);
  LRVX_CAPI_REQUIRE(factory);
  const auto bars = readWalkForwardBars(toRegistry(reg_handle), csv_path, symbol);
  const WalkForwardConfig wcfg = toWalkForwardConfig(*cfg);

  // If the caller only wants a count, compute it from the config + bar
  // count without invoking the factory or running anything.
  if (!folds_out || max_folds == 0)
  {
    return bars.empty() ? 0 : countWalkForwardFolds(bars.size(), wcfg);
  }

  const auto folds = runWalkForwardFolds(bars, fee_rate, initial_capital, wcfg, factory, user_data);
  const uint32_t total = static_cast<uint32_t>(folds.size());
  const uint32_t n = (total < max_folds) ? total : max_folds;
  for (uint32_t i = 0; i < n; ++i)
  {
    fillFoldStruct(folds[i], &folds_out[i]);
  }
  return n;
  LRVX_CAPI_LEAVE;
}

// ── Tape diff ─────────────────────────────────────────────────────

extern "C" LrvxTapeDiffHandle lrvx_tape_diff_create(const char* left_path,
                                                    const char* right_path,
                                                    uint32_t max_mismatches,
                                                    int64_t field_tolerance_ns)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(left_path);
  LRVX_CAPI_REQUIRE(right_path);
  for (const char* side : {left_path, right_path})
  {
    if (!std::filesystem::is_directory(side))
    {
      throw std::runtime_error(std::string("'") + side + "' is not a tape directory");
    }
  }
  lrvx::replay::TapeDiffOptions opts;
  opts.max_mismatches = max_mismatches;
  opts.field_tolerance_ns = field_tolerance_ns;
  return new lrvx::replay::TapeDiffResult(lrvx::replay::diffTapes(left_path, right_path, opts));
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Strategy run trace (.lrvxrun) — implementation
// ============================================================

namespace
{

inline lrvx::run::TraceRecorder* asRecorder(LrvxRunRecorderHandle h)
{
  return static_cast<lrvx::run::TraceRecorder*>(h);
}

struct RunReaderState
{
  std::unique_ptr<lrvx::run::TraceReader> reader;
  std::vector<lrvx::run::OwnedSignal> signals;
  std::vector<lrvx::run::OwnedOrderEvent> orders;
  std::vector<lrvx::run::FillRecord> fills;
};

inline RunReaderState* asReader(LrvxRunReaderHandle h)
{
  return static_cast<RunReaderState*>(h);
}

}  // namespace

extern "C" LrvxRunRecorderHandle lrvx_run_recorder_create(const char* path,
                                                          const char* strategy_id,
                                                          const char* strategy_hash,
                                                          int64_t run_started_ns)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(path);
  lrvx::run::TraceRecorderOptions opts;
  opts.strategy_id = strategy_id ? strategy_id : "";
  opts.strategy_hash = strategy_hash ? strategy_hash : "";
  opts.run_started_ns = run_started_ns;
  return new lrvx::run::TraceRecorder(path, std::move(opts));
  LRVX_CAPI_LEAVE;
}

extern "C" void lrvx_run_recorder_destroy(LrvxRunRecorderHandle handle)
{
  LRVX_CAPI_ENTER_DESTROY(handle);
  delete asRecorder(handle);
  LRVX_CAPI_LEAVE_VOID;
}

namespace
{
void writeSignalView(lrvx::run::TraceRecorder* rec, int64_t run_ts_ns, int64_t feed_ts_ns,
                     uint64_t signal_id, uint32_t flags, int64_t strength_raw, const char* name,
                     size_t name_len, const uint32_t* symbol_ids, size_t symbol_count,
                     const uint8_t* payload, size_t payload_len)
{
  lrvx::run::SignalView s;
  s.run_ts_ns = run_ts_ns;
  s.feed_ts_ns = feed_ts_ns;
  s.signal_id = signal_id;
  s.flags = flags;
  s.strength_raw = strength_raw;
  if (name && name_len > 0)
  {
    s.name = std::string_view(name, name_len);
  }
  if (symbol_ids && symbol_count > 0)
  {
    s.symbol_ids.assign(symbol_ids, symbol_ids + symbol_count);
  }
  if (payload && payload_len > 0)
  {
    s.payload = std::string_view(reinterpret_cast<const char*>(payload), payload_len);
  }
  rec->writeSignal(s);
}
}  // namespace

extern "C" void lrvx_run_recorder_write_signal(LrvxRunRecorderHandle handle,
                                               int64_t run_ts_ns, int64_t feed_ts_ns,
                                               uint32_t signal_id, uint32_t flags,
                                               int64_t strength_raw,
                                               const char* name, size_t name_len,
                                               const uint32_t* symbol_ids, size_t symbol_count,
                                               const uint8_t* payload, size_t payload_len)
{
  LRVX_CAPI_ENTER_VOID(handle);
  if (auto* rec = asRecorder(handle))
  {
    writeSignalView(rec, run_ts_ns, feed_ts_ns, signal_id, flags, strength_raw, name, name_len,
                    symbol_ids, symbol_count, payload, payload_len);
  }
  LRVX_CAPI_LEAVE_VOID;
}

extern "C" void lrvx_run_recorder_write_signal64(LrvxRunRecorderHandle handle,
                                                 int64_t run_ts_ns, int64_t feed_ts_ns,
                                                 uint64_t signal_id, uint32_t flags,
                                                 int64_t strength_raw,
                                                 const char* name, size_t name_len,
                                                 const uint32_t* symbol_ids, size_t symbol_count,
                                                 const uint8_t* payload, size_t payload_len)
{
  LRVX_CAPI_ENTER_VOID(handle);
  if (auto* rec = asRecorder(handle))
  {
    writeSignalView(rec, run_ts_ns, feed_ts_ns, signal_id, flags, strength_raw, name, name_len,
                    symbol_ids, symbol_count, payload, payload_len);
  }
  LRVX_CAPI_LEAVE_VOID;
}

extern "C" void lrvx_run_recorder_close(LrvxRunRecorderHandle handle)
{
  LRVX_CAPI_ENTER_VOID(handle);
  if (auto* rec = asRecorder(handle))
  {
    rec->close();
  }
  LRVX_CAPI_LEAVE_VOID;
}

extern "C" LrvxRunReaderHandle lrvx_run_reader_open(const char* path)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  LRVX_CAPI_REQUIRE(path);
  auto state = std::make_unique<RunReaderState>();
  state->reader = std::make_unique<lrvx::run::TraceReader>(path);
  state->signals = state->reader->readAllSignals();
  state->orders = state->reader->readAllOrderEvents();
  state->fills = state->reader->readAllFills();
  return state.release();
  LRVX_CAPI_LEAVE;
}

extern "C" void lrvx_run_reader_close(LrvxRunReaderHandle handle)
{
  LRVX_CAPI_ENTER_VOID(handle);
  delete asReader(handle);
  LRVX_CAPI_LEAVE_VOID;
}

extern "C" uint64_t lrvx_run_reader_signal_count(LrvxRunReaderHandle handle)
{
  LRVX_CAPI_ENTER(handle);
  auto* state = asReader(handle);
  return state ? state->signals.size() : 0;
  LRVX_CAPI_LEAVE;
}

extern "C" void lrvx_run_reader_signal_header(LrvxRunReaderHandle handle, uint64_t index,
                                              int64_t* out_run_ts, int64_t* out_feed_ts,
                                              uint32_t* out_signal_id, uint32_t* out_flags,
                                              int64_t* out_strength_raw,
                                              uint64_t* out_name_len, uint64_t* out_symbol_count,
                                              uint64_t* out_payload_len)
{
  LRVX_CAPI_ENTER_VOID(handle);
  auto* state = asReader(handle);
  if (state == nullptr || index >= state->signals.size())
  {
    return;
  }
  const auto& s = state->signals[index];
  if (out_run_ts)
  {
    *out_run_ts = s.run_ts_ns;
  }
  if (out_feed_ts)
  {
    *out_feed_ts = s.feed_ts_ns;
  }
  if (out_signal_id)
  {
    *out_signal_id = s.signal_id;
  }
  if (out_flags)
  {
    *out_flags = s.flags;
  }
  if (out_strength_raw)
  {
    *out_strength_raw = s.strength_raw;
  }
  if (out_name_len)
  {
    *out_name_len = s.name.size();
  }
  if (out_symbol_count)
  {
    *out_symbol_count = s.symbol_ids.size();
  }
  if (out_payload_len)
  {
    *out_payload_len = s.payload.size();
  }
  LRVX_CAPI_LEAVE_VOID;
}

extern "C" uint64_t lrvx_run_reader_signal_id64(LrvxRunReaderHandle handle, uint64_t index)
{
  LRVX_CAPI_ENTER(handle);
  auto* state = asReader(handle);
  if (state == nullptr || index >= state->signals.size())
  {
    return 0;
  }
  return state->signals[index].signalId64();
  LRVX_CAPI_LEAVE;
}

extern "C" uint64_t lrvx_run_reader_signal_payload(LrvxRunReaderHandle handle, uint64_t index, uint8_t* out, uint64_t max_bytes)
{
  LRVX_CAPI_ENTER(handle);
  auto* state = asReader(handle);
  if (state == nullptr || index >= state->signals.size())
  {
    return 0;
  }
  const auto& p = state->signals[index].payload;
  if (out == nullptr || max_bytes == 0)
  {
    return p.size();
  }
  uint64_t n = std::min(static_cast<uint64_t>(p.size()), max_bytes);
  // An empty payload's data() may be null, and memcpy's source must not be.
  if (n > 0)
  {
    std::memcpy(out, p.data(), n);
  }
  return n;
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Funding schedule
// ============================================================

#include "lrvx/backtest/funding_schedule.h"

namespace
{
inline lrvx::FundingSchedule* toFunding(LrvxFundingScheduleHandle h)
{
  return static_cast<lrvx::FundingSchedule*>(h);
}
}  // namespace

extern "C" LrvxFundingScheduleHandle lrvx_funding_schedule_create(void)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return new lrvx::FundingSchedule();
  LRVX_CAPI_LEAVE;
}
extern "C" void lrvx_funding_schedule_destroy(LrvxFundingScheduleHandle h)
{
  LRVX_CAPI_ENTER_DESTROY(h);
  delete toFunding(h);
  LRVX_CAPI_LEAVE_VOID;
}
extern "C" uint8_t lrvx_funding_schedule_load_tape(LrvxFundingScheduleHandle h,
                                                   const char* path)
{
  LRVX_CAPI_ENTER(h);
  LRVX_CAPI_REQUIRE(path);
  if (!toFunding(h)->loadTape(std::string(path)))
  {
    // The only way loadTape fails; the schedule keeps the tape it had.
    lrvxCapiNoteException(__func__, (std::string("cannot open '") + path + "'").c_str());
    return 0;
  }
  return 1;
  LRVX_CAPI_LEAVE;
}

// ============================================================
// Diagnostics: ABI version and the last error on this thread
// ============================================================

// The structs on this boundary are solid, with no reserved tail, so a version
// skew shows up as silently wrong numbers rather than a failed load.
extern "C" uint32_t lrvx_capi_abi_version(void)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return LRVX_CAPI_ABI_VERSION;
  LRVX_CAPI_LEAVE;
}

extern "C" const char* lrvx_version(void)
{
  LRVX_CAPI_ENTER_NOHANDLE;
  return lrvx::projectVersion();
  LRVX_CAPI_LEAVE;
}

// These three are the only exported functions without the LRVX_CAPI_ENTER /
// LRVX_CAPI_LEAVE pair, because the pair reports through them: catching here
// and returning {} would hand back a NULL message pointer and lose the very
// error the caller is asking about. They take no handle and touch nothing
// that throws once the thread-local slot exists, so each carries its own
// narrow catch instead.
extern "C" int lrvx_last_error_code(void)
{
  try
  {
    return lrvxCapiLastError().code;
  }
  catch (...)
  {
    return kLrvxCapiErrException;
  }
}

extern "C" const char* lrvx_last_error_message(void)
{
  try
  {
    return lrvxCapiLastError().message.c_str();
  }
  catch (...)
  {
    return "";
  }
}

extern "C" void lrvx_clear_last_error(void)
{
  try
  {
    auto& e = lrvxCapiLastError();
    e.code = kLrvxCapiOk;
    e.message.clear();
  }
  catch (...)
  {
  }
}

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
#include "queued_order_event.h"
#include "tracker_ownership.h"

#include "lrvx/aggregator/bar.h"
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

// The names a captured signal carries in a trace, and the ones the reason
// for a drop uses.
static const char* signalTypeName(lrvx::SignalType type) noexcept
{
  switch (type)
  {
    case SignalType::Market:
      return "market";
    case SignalType::Limit:
      return "limit";
    case SignalType::Cancel:
      return "cancel";
    case SignalType::CancelAll:
      return "cancel_all";
    case SignalType::Modify:
      return "modify";
    case SignalType::StopMarket:
      return "stop_market";
    case SignalType::StopLimit:
      return "stop_limit";
    case SignalType::TakeProfitMarket:
      return "take_profit_market";
    case SignalType::TakeProfitLimit:
      return "take_profit_limit";
    case SignalType::TrailingStop:
      return "trailing_stop";
    case SignalType::OCO:
      return "oco";
    case SignalType::ProvideLiquidity:
      return "provide_liquidity";
    case SignalType::WithdrawLiquidity:
      return "withdraw_liquidity";
  }
  return "unknown";
}

void lrvxCapiNoteDroppedSignal(const lrvx::Signal& sig, std::string_view gate,
                               std::string_view token, std::string_view detail,
                               std::string_view outcome) noexcept
{
  try
  {
    std::string why = std::string(signalTypeName(sig.type)) + " signal for order " +
                      std::to_string(sig.orderId) + " on symbol " + std::to_string(sig.symbol) +
                      " was dropped by the ";
    why += gate;
    if (!detail.empty())
    {
      why += " (";
      why += detail;
      why += ")";
    }
    why += "; ";
    why += outcome;
    why += " [";
    why += token;
    why += "]";
    lrvxCapiNoteException("emit", why.c_str());
  }
  catch (...)
  {
  }
}

void lrvxCapiNoteBacktestDrop(const lrvx::BacktestRunner::SignalDrop& drop) noexcept
{
  lrvxCapiNoteDroppedSignal(drop.signal, drop.gate, drop.token, drop.detail,
                            "it reached no executor");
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

// The batch copy of the close path. It has to agree bar for bar with
// BarAggregator::onTrade and MultiTimeframeAggregator::processPolicy, so the
// two policy customization points -- a late trade the policy recognizes, and
// a policy that owns its own close -- are branched on here in the same order
// and with the same meaning.
template <typename Policy>
static uint32_t doAggregateC(Policy& policy, const int64_t* ts, const double* px,
                             const double* qty, const uint8_t* ib, size_t n, LrvxBar* bars_out,
                             uint32_t max_bars)
{
  uint32_t count = 0;
  Bar currentBar;
  bool initialized = false;

  // Reports the true total even past max_bars so a caller that sized its
  // buffer to the trade count can tell the result was truncated and retry.
  const auto writeBar = [&](const Bar& bar)
  {
    if (count < max_bars)
    {
      bars_out[count] = toLrvxBar(bar);
    }
    count++;
  };

  for (size_t i = 0; i < n; ++i)
  {
    TradeEvent trade;
    trade.trade.price = Price::fromDouble(px[i]);
    trade.trade.quantity = Quantity::fromDouble(qty[i]);
    trade.trade.isBuy = (ib[i] != 0);
    trade.trade.exchangeTsNs = UnixNanos::fromRaw(ts[i]);
    trade.trade.symbol = 1;
    trade.trade.instrument = InstrumentType::Spot;

    if (!initialized)
    {
      policy.initBar(trade, currentBar);
      initialized = true;
      continue;
    }

    if constexpr (DetectsLateTrades<Policy>)
    {
      if (policy.isLate(trade, currentBar))
      {
        continue;
      }
    }

    if (policy.shouldClose(trade, currentBar))
    {
      if constexpr (ClosesAndReopens<Policy>)
      {
        policy.closeAndReopen(trade, currentBar, writeBar);
      }
      else
      {
        writeBar(currentBar);
        policy.initBar(trade, currentBar);
      }
      continue;
    }
    policy.update(trade, currentBar);
  }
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
// Shared internals: RunnerSignalHandler, LrvxRunnerImpl, LrvxLiveEngineImpl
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
// lrvx::IOrderExecutor — pluggable into BacktestRunner via setExecutor()
// and into LrvxLiveEngineImpl's executor slot.
class CapiExecutor : public lrvx::IOrderExecutor
{
 public:
  explicit CapiExecutor(LrvxExecutorImpl* impl) : _impl(impl) {}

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
  LrvxExecutorImpl* _impl;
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

// Build a LrvxOrder from a Signal for the binding-side executor hook.
// Maps SignalType → OrderType for the order types that turn into orders;
// flow-control signals (Cancel/CancelAll/Modify/OCO) don't go through
// this path because they call cancel/replace/submit_oco on the executor.
inline LrvxOrder signalToLrvxOrder(const Signal& sig) noexcept
{
  LrvxOrder fo{};
  fo.id = sig.orderId;
  fo.symbol = sig.symbol;
  fo.side = (sig.side == Side::BUY) ? 0 : 1;
  fo.time_in_force = static_cast<uint8_t>(sig.timeInForce);
  uint8_t flags = 0;
  flags |= (sig.reduceOnly ? 0x01 : 0);
  flags |= (sig.postOnly ? 0x04 : 0);
  fo.flags = flags;
  fo.price_raw = sig.price.raw();
  fo.quantity_raw = sig.quantity.raw();
  fo.trigger_price_raw = sig.triggerPrice.raw();
  fo.trailing_offset_raw = sig.trailingOffset.raw();

  switch (sig.type)
  {
    case SignalType::Market:
      fo.type = static_cast<uint8_t>(OrderType::MARKET);
      break;
    case SignalType::Limit:
      fo.type = static_cast<uint8_t>(OrderType::LIMIT);
      break;
    case SignalType::StopMarket:
      fo.type = static_cast<uint8_t>(OrderType::STOP_MARKET);
      break;
    case SignalType::StopLimit:
      fo.type = static_cast<uint8_t>(OrderType::STOP_LIMIT);
      break;
    case SignalType::TakeProfitMarket:
      fo.type = static_cast<uint8_t>(OrderType::TAKE_PROFIT_MARKET);
      break;
    case SignalType::TakeProfitLimit:
      fo.type = static_cast<uint8_t>(OrderType::TAKE_PROFIT_LIMIT);
      break;
    case SignalType::TrailingStop:
      fo.type = static_cast<uint8_t>(OrderType::TRAILING_STOP);
      break;
    default:
      fo.type = static_cast<uint8_t>(OrderType::MARKET);
      break;
  }
  return fo;
}

// lrvx::OrderType and the LRVX_SIGNAL_TYPE_* wire codes disagree on 0
// and 1 (OrderType::LIMIT is 0, the wire code for LIMIT is 1), so a raw
// static_cast here made LrvxSignal.order_type mean one thing on the
// strategy-signal path and the opposite on the risk-manager /
// kill-switch / order-validator / PnL-tracker callbacks. Map explicitly.
inline uint8_t signalTypeCodeFromOrderType(OrderType type) noexcept
{
  switch (type)
  {
    case OrderType::MARKET:
      return LRVX_SIGNAL_TYPE_MARKET;
    case OrderType::LIMIT:
      return LRVX_SIGNAL_TYPE_LIMIT;
    case OrderType::STOP_MARKET:
      return LRVX_SIGNAL_TYPE_STOP_MARKET;
    case OrderType::STOP_LIMIT:
      return LRVX_SIGNAL_TYPE_STOP_LIMIT;
    case OrderType::TAKE_PROFIT_MARKET:
      return LRVX_SIGNAL_TYPE_TAKE_PROFIT_MARKET;
    case OrderType::TAKE_PROFIT_LIMIT:
      return LRVX_SIGNAL_TYPE_TAKE_PROFIT_LIMIT;
    case OrderType::TRAILING_STOP:
      return LRVX_SIGNAL_TYPE_TRAILING_STOP;
    case OrderType::ICEBERG:
      return LRVX_SIGNAL_TYPE_ICEBERG;
  }
  return LRVX_SIGNAL_TYPE_MARKET;
}

// An order as a gate or a PnL tracker is shown it. A Modify is shown as the
// order it would become, so new_price and new_quantity stay 0.
inline LrvxSignal orderToLrvxSignal(const LrvxOrder& order, int32_t trailingBps) noexcept
{
  LrvxSignal fs{};
  fs.order_id = order.id;
  fs.symbol = order.symbol;
  fs.side = order.side;
  fs.order_type = signalTypeCodeFromOrderType(static_cast<OrderType>(order.type));
  fs.price = Price::fromRaw(order.price_raw).toDouble();
  fs.quantity = Quantity::fromRaw(order.quantity_raw).toDouble();
  fs.trigger_price = Price::fromRaw(order.trigger_price_raw).toDouble();
  fs.trailing_offset = Price::fromRaw(order.trailing_offset_raw).toDouble();
  fs.trailing_bps = trailingBps;
  return fs;
}

// The orders a live host has at work, by id, and the ids of the OCO second
// legs sent to an executor. A Modify carries an id, a price and a quantity;
// this is where the rest of the order comes from, for the executor that
// replaces it and for the gates that judge the change. One per executor path:
// a runner has one handler and one of these, a live engine gives every
// strategy its own handler and all of them this one record, because they
// share the executor and the gates, and a strategy may modify or cancel an
// order another one placed.
//
// Kept while an executor or a gate is attached, and empty otherwise, so a
// host with neither pays for nothing. Without an executor it starts with the
// first gate and ends with the last: what the host did to an order while no
// gate watched is not known here. Attaching, detaching or swapping an
// executor starts it over, because the orders of one are unknown to the next.
//
// Only an order that can rest and passed the gates is kept (see
// restsOnTheVenue), and an entry goes with its cancel or when the host reports
// the order closed (lrvx_runner_order_closed / lrvx_live_engine_order_closed);
// a reported status alone takes nothing off. The two legs of an OCO go
// together. filled_quantity_raw of an entry counts the fills reported since
// the order was placed or last modified.
//
// Signals arrive from more than one consumer thread, fills and closes from the
// host's threads, hence the lock. It is never held while host code runs.
class ForwardedOrders
{
 public:
  // What keeps the record.
  enum Hook : uint8_t
  {
    kKillSwitch = 1,
    kOrderValidator = 2,
    kRiskManager = 4,
    kExecutor = 8,
  };

  // Who works the orders: an executor, or the host itself from on_signal.
  enum class Route : uint8_t
  {
    Executor,
    OnSignal,
  };

  struct Entry
  {
    LrvxOrder order;
    // The callback rate a percent trailing stop was sent with; 0 for every
    // other order.
    int32_t trailingBps;
  };

  bool keepsNothing() const noexcept { return hooks() == 0; }
  // Gates and no executor: the host works its orders from on_signal, and the
  // gates judge a Modify of them by this record.
  bool servesGatesAlone() const noexcept
  {
    const uint8_t attached = hooks();
    return attached != 0 && (attached & kExecutor) == 0;
  }

  // Attach or detach a gate. `setSlots` puts it where the signal handlers
  // read it, or takes it away. The record is kept before the first order can
  // be put to a new gate and until none can be put to the last one. One change
  // at a time, so the record and the slots agree on what is attached.
  template <typename SetSlots>
  void changeGate(Hook gate, bool attached, SetSlots&& setSlots)
  {
    std::lock_guard change(_changeMutex);
    if (attached)
    {
      noteGate(gate, true);
      setSlots();
    }
    else
    {
      setSlots();
      noteGate(gate, false);
    }
  }

  // Attach, detach or swap the executor, likewise.
  template <typename SetSlots>
  void changeExecutor(bool attached, SetSlots&& setSlots)
  {
    std::lock_guard change(_changeMutex);
    noteExecutor(attached);
    setSlots();
  }

  void put(Route route, const LrvxOrder& order, int32_t trailingBps = 0)
  {
    std::lock_guard lock(_mutex);
    if (!keepsFor(route))
    {
      return;
    }
    _orders[order.id] = order;
    if (trailingBps != 0)
    {
      _trailingBps[order.id] = trailingBps;
    }
  }
  // The two legs of an OCO. The venue cancels one when the other fills or
  // is cancelled, so whatever takes one off the record takes both.
  void putOco(const LrvxOrder& first, const LrvxOrder& second)
  {
    std::lock_guard lock(_mutex);
    if (!keepsFor(Route::Executor))
    {
      return;
    }
    _orders[first.id] = first;
    _orders[second.id] = second;
    _ocoSibling[first.id] = second.id;
    _ocoSibling[second.id] = first.id;
  }
  // The id an OCO's second leg was issued beside: the first leg's, which is
  // in its strategy's block. nullopt for anything that is not a second leg on
  // record.
  std::optional<uint64_t> firstLegOf(uint64_t id)
  {
    if (id < lrvx::kRunnerOrderIdBase)
    {
      return std::nullopt;
    }
    std::lock_guard lock(_mutex);
    const auto it = _ocoSibling.find(id);
    return it == _ocoSibling.end() ? std::nullopt : std::optional<uint64_t>{it->second};
  }
  void erase(uint64_t id)
  {
    if (keepsNothing())
    {
      return;
    }
    std::lock_guard lock(_mutex);
    _orders.erase(id);
    _trailingBps.erase(id);
    if (const auto it = _ocoSibling.find(id); it != _ocoSibling.end())
    {
      const uint64_t sibling = it->second;
      _ocoSibling.erase(it);
      _ocoSibling.erase(sibling);
      _orders.erase(sibling);
    }
  }
  void eraseSymbol(uint32_t symbol)
  {
    std::lock_guard lock(_mutex);
    // order: not observable -- every order of the symbol is dropped
    std::erase_if(_orders,
                  [&](const auto& entry)
                  { return entry.second.symbol == symbol; });
    // order: not observable -- every pair whose legs are gone is dropped
    std::erase_if(_ocoSibling,
                  [&](const auto& entry)
                  { return _orders.find(entry.first) == _orders.end(); });
    // order: not observable -- every rate whose order is gone is dropped
    std::erase_if(_trailingBps,
                  [&](const auto& entry)
                  { return _orders.find(entry.first) == _orders.end(); });
  }
  // A copy of what is on record under `id`.
  std::optional<Entry> find(uint64_t id)
  {
    std::lock_guard lock(_mutex);
    const auto it = _orders.find(id);
    if (it == _orders.end())
    {
      return std::nullopt;
    }
    const auto rate = _trailingBps.find(id);
    return Entry{it->second, rate == _trailingBps.end() ? 0 : rate->second};
  }
  // Puts `order` in place of the one on record under its id. False when there
  // is none any more; nothing is added then.
  bool replace(const LrvxOrder& order)
  {
    std::lock_guard lock(_mutex);
    const auto it = _orders.find(order.id);
    if (it == _orders.end())
    {
      return false;
    }
    it->second = order;
    return true;
  }
  // A reported fill of the order. Counting stops at the whole quantity: no
  // less than nothing can be left, however much a host reports.
  void countFill(uint64_t id, Quantity filled)
  {
    if (filled.raw() <= 0 || keepsNothing())
    {
      return;
    }
    std::lock_guard lock(_mutex);
    const auto it = _orders.find(id);
    if (it == _orders.end())
    {
      return;
    }
    LrvxOrder& order = it->second;
    const int64_t left = std::max<int64_t>(order.quantity_raw - order.filled_quantity_raw, 0);
    order.filled_quantity_raw += std::min(filled.raw(), left);
  }
  // From the runner's own block, as the backtest runner counts them, so no
  // strategy's (subscriber id << 32) + n can equal one.
  uint64_t nextLegId() noexcept { return _nextLegId.fetch_add(1, std::memory_order_relaxed); }

 private:
  static constexpr uint8_t kGates = kKillSwitch | kOrderValidator | kRiskManager;

  uint8_t hooks() const noexcept { return _hooks.load(std::memory_order_acquire); }

  // With _mutex held. An order on its way in is dropped when what it was meant
  // for has been detached, or an executor has taken over, since it set out.
  bool keepsFor(Route route) const noexcept
  {
    const bool executor = (hooks() & kExecutor) != 0;
    return route == Route::Executor ? executor : !executor && !keepsNothing();
  }
  void noteGate(Hook gate, bool attached)
  {
    std::lock_guard lock(_mutex);
    const uint8_t before = hooks();
    const uint8_t after = attached ? static_cast<uint8_t>(before | gate)
                                   : static_cast<uint8_t>(before & ~gate);
    _hooks.store(after, std::memory_order_release);
    if ((after & kExecutor) == 0 && ((before & kGates) == 0 || (after & kGates) == 0))
    {
      clearLocked();
    }
  }
  void noteExecutor(bool attached)
  {
    std::lock_guard lock(_mutex);
    const uint8_t before = hooks();
    if (!attached && (before & kExecutor) == 0)
    {
      return;
    }
    _hooks.store(attached ? static_cast<uint8_t>(before | kExecutor)
                          : static_cast<uint8_t>(before & ~kExecutor),
                 std::memory_order_release);
    clearLocked();
  }
  void clearLocked()
  {
    _orders.clear();
    _ocoSibling.clear();
    _trailingBps.clear();
  }

  // Serializes attaching and detaching. Taken before _mutex, never by a signal.
  std::mutex _changeMutex;
  std::mutex _mutex;
  // The hooks attached, as a set of Hook bits. Written with _mutex held, read
  // without it by a signal that may have nothing to do here.
  std::atomic<uint8_t> _hooks{0};
  std::unordered_map<uint64_t, LrvxOrder> _orders;
  // Each OCO leg on record -> the other leg.
  std::unordered_map<uint64_t, uint64_t> _ocoSibling;
  // Percent trailing stops on record -> their callback rate in bps.
  std::unordered_map<uint64_t, int32_t> _trailingBps;
  std::atomic<uint64_t> _nextLegId{lrvx::kRunnerOrderIdBase + 1};
};

// What a runner or a live engine refuses to attach: a strategy whose
// subscriber id is already attached there would issue the same order ids as
// the first, and one holding the runner's own block would issue the ids of
// OCO second legs.
static void requireAttachableId(const std::vector<BridgeStrategy*>& attached,
                                const BridgeStrategy* s)
{
  if (s->id() == lrvx::kRunnerOrderIdSubscriber)
  {
    throw std::invalid_argument(
        "subscriber id " + std::to_string(s->id()) +
        " is the block the runner takes its own order ids from; give the strategy another id");
  }
  for (const auto* other : attached)
  {
    if (other->id() == s->id())
    {
      throw std::invalid_argument(
          "a strategy with subscriber id " + std::to_string(s->id()) +
          " is already attached; order ids are (subscriber id << 32) + n, so the two would "
          "issue the same ids. Give each strategy its own id");
    }
  }
}

class RunnerSignalHandler : public ISignalHandler
{
 public:
  RunnerSignalHandler(LrvxOnSignalCallback cb, void* ud,
                      std::shared_ptr<ForwardedOrders> forwarded =
                          std::make_shared<ForwardedOrders>())
      : _cb(cb), _ud(ud), _forwarded(std::move(forwarded))
  {
  }

  ForwardedOrders& forwarded() noexcept { return *_forwarded; }

  // Set or clear the optional pre-trade hooks. Safe to call from any
  // thread while consumer threads are active: the handle is resolved to a
  // strong reference through the registry, and set() swaps that reference
  // into the slot atomically. See tracker_ownership.h for why a bare
  // pointer swap is not enough here -- a dispatch thread may already be
  // inside the previous hook's callback with the old reference in hand.
  void setRiskManager(LrvxRiskManagerImpl* rm)
  {
    _risk.set(TrackerRegistry<LrvxRiskManagerImpl>::lookup(rm));
  }
  void setKillSwitch(LrvxKillSwitchImpl* ks)
  {
    _kill.set(TrackerRegistry<LrvxKillSwitchImpl>::lookup(ks));
  }
  void setOrderValidator(LrvxOrderValidatorImpl* ov)
  {
    _validator.set(TrackerRegistry<LrvxOrderValidatorImpl>::lookup(ov));
  }
  void setPnLTracker(LrvxPnLTrackerImpl* p)
  {
    _pnl.set(TrackerRegistry<LrvxPnLTrackerImpl>::lookup(p));
  }
  void setStorageSink(LrvxStorageSinkImpl* s)
  {
    _sink.set(TrackerRegistry<LrvxStorageSinkImpl>::lookup(s));
  }
  // The owner tells the forwarded-order record of the hooks it attaches
  // (ForwardedOrders::changeGate, changeExecutor); a handler that only joins
  // an engine's hooks must leave it alone.
  void setExecutor(LrvxExecutorImpl* e)
  {
    _executor.set(TrackerRegistry<LrvxExecutorImpl>::lookup(e));
  }
  void setTraceRecorder(void* rec) noexcept
  {
    _traceRecorder.store(rec, std::memory_order_release);
  }
  void* traceRecorder() const noexcept
  {
    return _traceRecorder.load(std::memory_order_acquire);
  }
  void setTraceFeedTsNs(int64_t ts) noexcept
  {
    _traceFeedTsNs.store(ts, std::memory_order_relaxed);
  }
  int64_t traceFeedTsNs() const noexcept
  {
    return _traceFeedTsNs.load(std::memory_order_relaxed);
  }

  void onSignal(const Signal& sig) override
  {
    // Auto-capture into the attached TraceRecorder, if any. Done before
    // the user callback so the recorded signal is in flight even if the
    // user mutates state in their callback.
    if (auto* rec = _traceRecorder.load(std::memory_order_acquire))
    {
      auto* recorder = static_cast<lrvx::run::TraceRecorder*>(rec);
      lrvx::run::SignalView view;
      view.run_ts_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
      view.feed_ts_ns = _traceFeedTsNs.load(std::memory_order_relaxed);
      view.signal_id = static_cast<uint64_t>(sig.orderId);
      view.flags = 0;
      switch (sig.type)
      {
        case SignalType::Market:
        case SignalType::Limit:
        case SignalType::StopMarket:
        case SignalType::StopLimit:
        case SignalType::TakeProfitMarket:
        case SignalType::TakeProfitLimit:
        case SignalType::TrailingStop:
        case SignalType::OCO:
          view.flags = static_cast<uint32_t>(lrvx::run::SignalFlags::Enter);
          break;
        case SignalType::Cancel:
        case SignalType::CancelAll:
          view.flags = static_cast<uint32_t>(lrvx::run::SignalFlags::Exit);
          break;
        case SignalType::Modify:
        case SignalType::ProvideLiquidity:
        case SignalType::WithdrawLiquidity:
          // Neither an entry nor an exit: a modify keeps the position it
          // already has, and the liquidity pair acts on a pool, not a
          // position. Listed rather than left to a default so the next
          // SignalType added does not silently join them.
          break;
      }
      view.strength_raw = 0;
      view.symbol_ids = {static_cast<uint32_t>(sig.symbol)};
      view.name = signalTypeName(sig.type);
      const std::string payload = lrvx::run::conditionalTriggerPayload(sig);
      view.payload = payload;
      recorder->writeSignal(view);
    }

    LrvxSignal fs{};
    fs.order_id = sig.orderId;
    fs.symbol = sig.symbol;
    fs.side = (sig.side == Side::BUY) ? 0 : 1;
    fs.price = sig.price.toDouble();
    fs.quantity = sig.quantity.toDouble();
    fs.trigger_price = sig.triggerPrice.toDouble();
    fs.trailing_offset = sig.trailingOffset.toDouble();
    fs.trailing_bps = sig.trailingCallbackRate;
    fs.new_price = sig.newPrice.toDouble();
    fs.new_quantity = sig.newQuantity.toDouble();
    fs.range_lower = sig.priceLower.toDouble();
    fs.range_upper = sig.priceUpper.toDouble();
    fs.liquidity = sig.liquidity.toDouble();

    switch (sig.type)
    {
      case SignalType::Market:
        fs.order_type = LRVX_SIGNAL_TYPE_MARKET;
        break;
      case SignalType::Limit:
        fs.order_type = LRVX_SIGNAL_TYPE_LIMIT;
        break;
      case SignalType::StopMarket:
        fs.order_type = LRVX_SIGNAL_TYPE_STOP_MARKET;
        break;
      case SignalType::StopLimit:
        fs.order_type = LRVX_SIGNAL_TYPE_STOP_LIMIT;
        break;
      case SignalType::TakeProfitMarket:
        fs.order_type = LRVX_SIGNAL_TYPE_TAKE_PROFIT_MARKET;
        break;
      case SignalType::TakeProfitLimit:
        fs.order_type = LRVX_SIGNAL_TYPE_TAKE_PROFIT_LIMIT;
        break;
      case SignalType::TrailingStop:
        fs.order_type = LRVX_SIGNAL_TYPE_TRAILING_STOP;
        break;
      case SignalType::Cancel:
        fs.order_type = LRVX_SIGNAL_TYPE_CANCEL;
        break;
      case SignalType::CancelAll:
        fs.order_type = LRVX_SIGNAL_TYPE_CANCEL_ALL;
        break;
      case SignalType::Modify:
        fs.order_type = LRVX_SIGNAL_TYPE_MODIFY;
        break;
      case SignalType::OCO:
        fs.order_type = LRVX_SIGNAL_TYPE_OCO;
        break;
      case SignalType::ProvideLiquidity:
        fs.order_type = LRVX_SIGNAL_TYPE_PROVIDE_LIQUIDITY;
        break;
      case SignalType::WithdrawLiquidity:
        fs.order_type = LRVX_SIGNAL_TYPE_WITHDRAW_LIQUIDITY;
        break;
    }

    // What a Modify makes of the order it names, judged once against the
    // record as it is now. Empty for an id that is not on record: whatever
    // comes under that id later has not been judged.
    std::optional<ForwardedOrders::Entry> modified;

    // Pre-trade gates, evaluated in order: KillSwitch → OrderValidator →
    // RiskManager. Each is optional; an unset hook or a NULL fn pointer
    // is a no-op (let the signal through). Returning 0 drops the signal
    // and skips the remaining hooks. A Cancel, a CancelAll, a reduce-only
    // order and a Modify that surely adds no risk are not put to them, as in
    // the backtest runner; any other Modify is, as the order it would become.
    //
    // A drop is not silent: the emit that produced the signal returned an
    // order id, so the reason is left in the last error of this thread, which
    // is the thread that emitted.
    if (sig.type == SignalType::Modify)
    {
      if (!_forwarded->keepsNothing())
      {
        modified = _forwarded->find(sig.orderId);
      }
      if (modified)
      {
        LrvxOrder& order = modified->order;
        const bool unasked = modifyPassesPreTradeGatesUnasked(sig, atWork(order));
        applyModify(order, sig);
        if (!unasked)
        {
          Signal named = sig;
          named.symbol = order.symbol;
          named.side = order.side == 0 ? Side::BUY : Side::SELL;
          if (!passesPreTradeGates(named, orderToLrvxSignal(order, modified->trailingBps)))
          {
            return;
          }
        }
      }
    }
    else if (!passesPreTradeGatesUnasked(sig) && !passesPreTradeGates(sig, fs))
    {
      return;
    }

    // Without an executor the host works its orders from on_signal and may
    // answer from inside it, so the record is written first.
    if (_forwarded->servesGatesAlone() && !recordForOnSignal(sig, modified))
    {
      lrvxCapiNoteException(
          "modify",
          ("order " + std::to_string(sig.orderId) +
           " is not on record with this runner (not seen while a gate was attached, not an "
           "order that rests, cancelled, or reported closed); on_signal did not see the "
           "request [" +
           kRejectUnknownOrder + "]")
              .c_str());
      return;
    }

    // on_signal observes what passed the gates. Without one the signal is
    // gated and forwarded just the same.
    if (_cb != nullptr)
    {
      _cb(_ud, &fs);
    }

    // Binding-supplied executor — alternative path for order routing.
    // Runs after the user on_signal so existing on_signal-based wiring
    // (where the user submits orders directly) keeps working unchanged.
    // If a user has both an executor and on_signal-based submission, the
    // order will be sent twice — that's the user's responsibility.
    if (auto exec = _executor.get(); exec)
    {
      switch (sig.type)
      {
        case SignalType::Market:
        case SignalType::Limit:
        case SignalType::StopMarket:
        case SignalType::StopLimit:
        case SignalType::TakeProfitMarket:
        case SignalType::TakeProfitLimit:
        case SignalType::TrailingStop:
        {
          const LrvxOrder fo = signalToLrvxOrder(sig);
          // An order that cannot rest has nothing left to modify or cancel
          // once the venue has answered, and nothing would ever take it off
          // the record.
          if (restsOnTheVenue(sig))
          {
            _forwarded->put(ForwardedOrders::Route::Executor, fo, sig.trailingCallbackRate);
          }
          if (exec->cb.submit != nullptr)
          {
            const TrailingBpsScope rate(&fo, sig.trailingCallbackRate);
            exec->cb.submit(exec->cb.user_data, &fo);
          }
          break;
        }
        case SignalType::Cancel:
        {
          _forwarded->erase(sig.orderId);
          if (exec->cb.cancel != nullptr)
          {
            exec->cb.cancel(exec->cb.user_data, sig.orderId);
          }
          break;
        }
        case SignalType::CancelAll:
        {
          _forwarded->eraseSymbol(sig.symbol);
          if (exec->cb.cancel_all != nullptr)
          {
            exec->cb.cancel_all(exec->cb.user_data, sig.symbol);
          }
          break;
        }
        case SignalType::Modify:
        {
          // A Modify names an id and its new price and quantity. Without the
          // order on record there is no symbol, side or type to send: the
          // request is refused here, not forwarded as a guess.
          if (!modified || !_forwarded->replace(modified->order))
          {
            lrvxCapiNoteException(
                "modify",
                ("order " + std::to_string(sig.orderId) +
                 " is not on record with this executor (never sent to it, not an order that "
                 "rests, cancelled, or reported closed); nothing was sent [" +
                 kRejectUnknownOrder + "]")
                    .c_str());
            break;
          }
          if (exec->cb.replace != nullptr)
          {
            const TrailingBpsScope rate(&modified->order, modified->trailingBps);
            exec->cb.replace(exec->cb.user_data, sig.orderId, &modified->order);
          }
          break;
        }
        case SignalType::OCO:
        {
          // Two limit orders, as in the backtest runner: the first keeps the
          // signal's id and price, the second takes an id from the runner's
          // own block and the signal's second price.
          const LrvxOrder fo1 = firstOcoLeg(sig);
          LrvxOrder fo2 = fo1;
          fo2.id = _forwarded->nextLegId();
          fo2.price_raw = sig.triggerPrice.raw();
          if (restsOnTheVenue(sig))
          {
            _forwarded->putOco(fo1, fo2);
          }
          if (exec->cb.submit_oco != nullptr)
          {
            exec->cb.submit_oco(exec->cb.user_data, &fo1, &fo2);
          }
          break;
        }
        case SignalType::ProvideLiquidity:
        case SignalType::WithdrawLiquidity:
          // DEX/AMM liquidity ops are handled by the on-chain connector,
          // not the CEX executor callback surface.
          break;
      }
    }

    // Post-emission observers, fired in declared order: PnL → Storage.
    // Return type is void; observers cannot drop the signal (it's already
    // been delivered). The user callback runs first so the binding's
    // hot-path latency isn't affected by observer cost.
    if (auto pnl = _pnl.get(); pnl && pnl->cb.on_signal != nullptr)
    {
      pnl->cb.on_signal(pnl->cb.user_data, &fs);
    }
    if (auto sink = _sink.get(); sink && sink->cb.store != nullptr)
    {
      sink->cb.store(sink->cb.user_data, &fs);
    }
  }

 private:
  // The tokens a drop's reason ends in, as a refused Modify's ends in
  // [unknown_order].
  static constexpr const char* kDroppedByKillSwitch = "kill_switch";
  static constexpr const char* kDroppedByOrderValidator = "order_validator";
  static constexpr const char* kDroppedByRiskManager = "risk_manager";

  static void noteDropped(const Signal& sig, const char* gate, const char* token) noexcept
  {
    lrvxCapiNoteDroppedSignal(sig, gate, token, {},
                              "it reached neither on_signal nor the executor");
  }

  // Market orders and IOC / FOK orders are answered at once and never rest.
  static bool restsOnTheVenue(const Signal& sig) noexcept
  {
    return sig.type != SignalType::Market && sig.timeInForce != TimeInForce::IOC &&
           sig.timeInForce != TimeInForce::FOK;
  }

  // Asks the attached gates in order; the first that says no drops `sig`.
  // `shown` is what they see of it. Each get() returns a strong reference that
  // outlives whatever destroy() may do concurrently on another thread for the
  // rest of its scope -- see tracker_ownership.h.
  bool passesPreTradeGates(const Signal& sig, const LrvxSignal& shown)
  {
    if (auto ks = _kill.get(); ks && ks->cb.check != nullptr)
    {
      if (ks->cb.check(ks->cb.user_data, &shown) == 0)
      {
        noteDropped(sig, "kill switch", kDroppedByKillSwitch);
        return false;
      }
    }
    if (auto ov = _validator.get(); ov && ov->cb.validate != nullptr)
    {
      if (ov->cb.validate(ov->cb.user_data, &shown) == 0)
      {
        noteDropped(sig, "order validator", kDroppedByOrderValidator);
        return false;
      }
    }
    if (auto rm = _risk.get(); rm && rm->cb.allow != nullptr)
    {
      if (rm->cb.allow(rm->cb.user_data, &shown) == 0)
      {
        noteDropped(sig, "risk manager", kDroppedByRiskManager);
        return false;
      }
    }
    return true;
  }

  // The one price a Modify carries is the price the order works at, as in the
  // backtest runner (worksAtTrigger).
  static int64_t& workingPriceRaw(LrvxOrder& order) noexcept
  {
    return worksAtTrigger(static_cast<OrderType>(order.type)) ? order.trigger_price_raw
                                                              : order.price_raw;
  }

  static OrderAtWork atWork(LrvxOrder& order) noexcept
  {
    return {.price = Price::fromRaw(workingPriceRaw(order)),
            .quantity = Quantity::fromRaw(order.quantity_raw),
            .filled = Quantity::fromRaw(order.filled_quantity_raw),
            .reduceOnly = (order.flags & 0x01) != 0};
  }

  // A Modify signal names an order and its new price and quantity, nothing
  // else; id, symbol, side and type stay.
  static void applyModify(LrvxOrder& order, const Signal& sig) noexcept
  {
    workingPriceRaw(order) = sig.newPrice.raw();
    order.quantity_raw = sig.newQuantity.raw();
    // The replacement is a fresh order: newQuantity is what is left to work.
    order.filled_quantity_raw = 0;
  }

  // The first leg of an OCO: a limit order. The signal's triggerPrice is the
  // price of the second one, and neither has a trigger.
  static LrvxOrder firstOcoLeg(const Signal& sig) noexcept
  {
    LrvxOrder leg = signalToLrvxOrder(sig);
    leg.type = static_cast<uint8_t>(OrderType::LIMIT);
    leg.trigger_price_raw = 0;
    return leg;
  }

  // Puts what on_signal is about to be shown on the record the gates judge a
  // Modify by. False for a Modify of an order that is not there, or left while
  // the gates ran: they had nothing to judge, and on_signal must not see it.
  bool recordForOnSignal(const Signal& sig,
                         const std::optional<ForwardedOrders::Entry>& modified)
  {
    constexpr auto kRoute = ForwardedOrders::Route::OnSignal;
    switch (sig.type)
    {
      case SignalType::Market:
      case SignalType::Limit:
      case SignalType::StopMarket:
      case SignalType::StopLimit:
      case SignalType::TakeProfitMarket:
      case SignalType::TakeProfitLimit:
      case SignalType::TrailingStop:
        if (restsOnTheVenue(sig))
        {
          _forwarded->put(kRoute, signalToLrvxOrder(sig), sig.trailingCallbackRate);
        }
        return true;
      case SignalType::OCO:
        // The host places the second leg under an id of its own, which no
        // strategy is told: only the first can be named by a Modify.
        if (restsOnTheVenue(sig))
        {
          _forwarded->put(kRoute, firstOcoLeg(sig));
        }
        return true;
      case SignalType::Cancel:
        _forwarded->erase(sig.orderId);
        return true;
      case SignalType::CancelAll:
        _forwarded->eraseSymbol(sig.symbol);
        return true;
      case SignalType::Modify:
        return modified && _forwarded->replace(modified->order);
      case SignalType::ProvideLiquidity:
      case SignalType::WithdrawLiquidity:
        return true;
    }
    return true;
  }

  LrvxOnSignalCallback _cb;
  void* _ud;
  std::shared_ptr<ForwardedOrders> _forwarded;
  TrackerSlot<LrvxRiskManagerImpl> _risk;
  TrackerSlot<LrvxKillSwitchImpl> _kill;
  TrackerSlot<LrvxOrderValidatorImpl> _validator;
  TrackerSlot<LrvxPnLTrackerImpl> _pnl;
  TrackerSlot<LrvxStorageSinkImpl> _sink;
  TrackerSlot<LrvxExecutorImpl> _executor;
  // Optional trace recorder. Owned by caller; written into on every
  // signal so the run captures without per-strategy instrumentation.
  std::atomic<void*> _traceRecorder{nullptr};
  std::atomic<int64_t> _traceFeedTsNs{0};
};

// Re-pack a book event into LrvxBookLevel arrays and hand it to a recorder
// hook. Shared by the runner and the live engine: both mirror every book
// push, and the byte space (1 snapshot, 0 delta, 2 top) has to be computed
// in exactly one place.
static void mirrorBookToRecorder(LrvxMarketDataRecorderImpl* r, const BookUpdateEvent& ev,
                                 uint32_t symbol, uint32_t n_bids, uint32_t n_asks,
                                 int64_t ts_ns)
{
  if (r == nullptr || r->cb.on_book_update == nullptr)
  {
    return;
  }
  // Stack buffers up to a small threshold; heap-fall back for deep books.
  constexpr uint32_t kStackLevels = 64;
  LrvxBookLevel stackBids[kStackLevels];
  LrvxBookLevel stackAsks[kStackLevels];
  std::vector<LrvxBookLevel> heapBids;
  std::vector<LrvxBookLevel> heapAsks;
  LrvxBookLevel* bidPtr = stackBids;
  LrvxBookLevel* askPtr = stackAsks;
  if (n_bids > kStackLevels)
  {
    heapBids.resize(n_bids);
    bidPtr = heapBids.data();
  }
  if (n_asks > kStackLevels)
  {
    heapAsks.resize(n_asks);
    askPtr = heapAsks.data();
  }
  for (uint32_t i = 0; i < n_bids; ++i)
  {
    bidPtr[i].price_raw = ev.update.bids[i].price.raw();
    bidPtr[i].quantity_raw = ev.update.bids[i].quantity.raw();
  }
  for (uint32_t i = 0; i < n_asks; ++i)
  {
    askPtr[i].price_raw = ev.update.asks[i].price.raw();
    askPtr[i].quantity_raw = ev.update.asks[i].quantity.raw();
  }
  const uint8_t updateType = (ev.update.type == BookUpdateType::SNAPSHOT) ? 1u
                             : (ev.update.type == BookUpdateType::DELTA)  ? 0u
                                                                          : 2u;
  r->cb.on_book_update(r->cb.user_data, symbol, updateType,
                       bidPtr, n_bids, askPtr, n_asks, ts_ns);
}

// Order events a venue reported, on their way to the strategies of a runner
// or a live engine. Each strategy has a position tracker of its own, as it
// has in a backtest: it counts the fills of the orders that strategy issued
// and nothing else. The tracker sees an event before the strategy does, as
// in the backtest runner, so the context a strategy's on_fill reads already
// counts the fill.
class ReportedOrderEvents
{
 public:
  void attach(BridgeStrategy* s)
  {
    auto positions = std::make_shared<MultiModePositionTracker>(0xFEFEFEFEu);
    s->sharePositionManager(positions);
    _positions[s->id()] = std::move(positions);
  }

  MultiModePositionTracker* positionsOf(SubscriberId strategy) const
  {
    const auto it = _positions.find(strategy);
    return it == _positions.end() ? nullptr : it->second.get();
  }

  // What the strategy holds before any fill is reported here: the position
  // an account already has when a host starts or restarts. Signed; applied
  // as one opening fill at the average entry price.
  void seed(const BridgeStrategy* s, SymbolId symbol, Quantity position, Price avgEntry) const
  {
    auto* positions = positionsOf(s->id());
    if (positions == nullptr)
    {
      throw std::invalid_argument("the strategy with subscriber id " + std::to_string(s->id()) +
                                  " is not attached here");
    }
    if (const Quantity held = positions->getPosition(symbol); held.raw() != 0)
    {
      throw std::invalid_argument(
          "the strategy with subscriber id " + std::to_string(s->id()) +
          " already holds " + std::to_string(held.toDouble()) + " of symbol " +
          std::to_string(symbol) + "; a position is seeded once, before any fill is reported");
    }
    if (position.raw() > 0)
    {
      positions->openLong(symbol, avgEntry, position);
    }
    else if (position.raw() < 0)
    {
      positions->openShort(symbol, avgEntry, Quantity::fromRaw(-position.raw()));
    }
  }

  // Refuses a status, side or order type out of range.
  static OrderEvent toEvent(const LrvxOrderEventData& d)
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

  // An order id is (subscriber id << 32) + n: the strategy that issued the
  // order is the one that hears of it and whose position counts it. The
  // second leg of an OCO has an id from the runner's block and belongs to
  // the strategy of its first leg for as long as the pair is on record.
  // nullopt for an id no attached strategy issued (an order placed by hand):
  // every strategy hears of it and no position counts it.
  std::optional<SubscriberId> ownerOf(uint64_t orderId, ForwardedOrders& forwarded) const
  {
    const uint64_t issued = forwarded.firstLegOf(orderId).value_or(orderId);
    const auto owner = static_cast<SubscriberId>(issued >> 32);
    return _positions.find(owner) != _positions.end() ? std::optional<SubscriberId>{owner}
                                                      : std::nullopt;
  }

  // Runs on the thread that hands the strategy its order events.
  void deliverOwned(BridgeStrategy* owner, const OrderEvent& ev) const
  {
    if (auto* positions = positionsOf(owner->id()))
    {
      ev.dispatchTo(*positions);
    }
    owner->onOrderEvent(ev);
  }

  // The whole delivery on the calling thread.
  void deliver(const std::vector<BridgeStrategy*>& strategies, ForwardedOrders& forwarded,
               const OrderEvent& ev) const
  {
    const std::optional<SubscriberId> owner = ownerOf(ev.order.id, forwarded);
    for (BridgeStrategy* s : strategies)
    {
      if (!owner)
      {
        s->onOrderEvent(ev);
      }
      else if (s->id() == *owner)
      {
        deliverOwned(s, ev);
        return;
      }
    }
  }

 private:
  // Written while strategies are attached, before any event is reported.
  std::unordered_map<SubscriberId, std::shared_ptr<MultiModePositionTracker>> _positions;
};

struct LrvxRunnerImpl
{
  SymbolRegistry* registry;
  RunnerSignalHandler handler;
  std::vector<BridgeStrategy*> strategies;
  ReportedOrderEvents orderEvents;
  std::pmr::unsynchronized_pool_resource pool;

  // Optional market data recorder hook. Owned by caller; non-owning ptr.
  std::atomic<LrvxMarketDataRecorderImpl*> recorder{nullptr};
  // Tracks whether on_start has fired without a matching on_stop, so that
  // attaching mid-run or detaching emits the right lifecycle callback.
  std::atomic<bool> recorderRunning{false};

  // Optional binding-supplied executor. Same lifecycle pattern as recorder.
  std::atomic<LrvxExecutorImpl*> executor{nullptr};
  std::atomic<bool> executorRunning{false};

  LrvxRunnerImpl(SymbolRegistry* reg, LrvxOnSignalCallback cb, void* ud)
      : registry(reg), handler(cb, ud)
  {
  }

  void addStrategy(BridgeStrategy* s)
  {
    requireAttachableId(strategies, s);
    s->setSignalHandler(&handler);
    orderEvents.attach(s);
    strategies.push_back(s);
  }

  void setRiskManager(LrvxRiskManagerImpl* rm)
  {
    handler.forwarded().changeGate(ForwardedOrders::kRiskManager, rm != nullptr,
                                   [&]
                                   { handler.setRiskManager(rm); });
  }
  void setKillSwitch(LrvxKillSwitchImpl* ks)
  {
    handler.forwarded().changeGate(ForwardedOrders::kKillSwitch, ks != nullptr,
                                   [&]
                                   { handler.setKillSwitch(ks); });
  }
  void setOrderValidator(LrvxOrderValidatorImpl* ov)
  {
    handler.forwarded().changeGate(ForwardedOrders::kOrderValidator, ov != nullptr,
                                   [&]
                                   { handler.setOrderValidator(ov); });
  }
  void setPnLTracker(LrvxPnLTrackerImpl* p) { handler.setPnLTracker(p); }
  void setStorageSink(LrvxStorageSinkImpl* s) { handler.setStorageSink(s); }
  void attachTraceRecorder(void* rec) { handler.setTraceRecorder(rec); }
  void setTraceFeedTsNs(int64_t ts) { handler.setTraceFeedTsNs(ts); }
  lrvx::run::TraceRecorder* traceRecorder() const noexcept
  {
    return static_cast<lrvx::run::TraceRecorder*>(handler.traceRecorder());
  }
  int64_t traceFeedTsNs() const noexcept { return handler.traceFeedTsNs(); }

  // Attach / detach a binding-supplied executor. Lifecycle (on_start /
  // on_stop) is balanced against runner start/stop, with hot-swap
  // semantics so attach-while-running and detach fire the lifecycle
  // callbacks correctly.
  void setExecutor(LrvxExecutorImpl* e)
  {
    LrvxExecutorImpl* prev = nullptr;
    handler.forwarded().changeExecutor(e != nullptr,
                                       [&]
                                       {
                                         prev = executor.exchange(e, std::memory_order_acq_rel);
                                         handler.setExecutor(e);
                                       });
    if (executorRunning.load(std::memory_order_acquire))
    {
      if (prev != nullptr && prev->cb.on_stop != nullptr)
      {
        prev->cb.on_stop(prev->cb.user_data);
      }
      if (e != nullptr && e->cb.on_start != nullptr)
      {
        e->cb.on_start(e->cb.user_data);
      }
    }
  }

  // Attach / detach a market data recorder. If the runner is already started
  // (recorderRunning == true), fire on_stop on the outgoing recorder and
  // on_start on the incoming one so the lifecycle stays balanced.
  void setMarketDataRecorder(LrvxMarketDataRecorderImpl* r)
  {
    auto* prev = recorder.exchange(r, std::memory_order_acq_rel);
    if (recorderRunning.load(std::memory_order_acquire))
    {
      if (prev != nullptr && prev->cb.on_stop != nullptr)
      {
        prev->cb.on_stop(prev->cb.user_data);
      }
      if (r != nullptr && r->cb.on_start != nullptr)
      {
        r->cb.on_start(r->cb.user_data);
      }
    }
  }

  void start()
  {
    for (auto* s : strategies)
    {
      s->start();
    }
    recorderRunning.store(true, std::memory_order_release);
    if (auto* r = recorder.load(std::memory_order_acquire);
        r != nullptr && r->cb.on_start != nullptr)
    {
      r->cb.on_start(r->cb.user_data);
    }
    executorRunning.store(true, std::memory_order_release);
    if (auto* e = executor.load(std::memory_order_acquire);
        e != nullptr && e->cb.on_start != nullptr)
    {
      e->cb.on_start(e->cb.user_data);
    }
  }

  void stop()
  {
    if (auto* e = executor.load(std::memory_order_acquire);
        e != nullptr && e->cb.on_stop != nullptr)
    {
      e->cb.on_stop(e->cb.user_data);
    }
    executorRunning.store(false, std::memory_order_release);
    if (auto* r = recorder.load(std::memory_order_acquire);
        r != nullptr && r->cb.on_stop != nullptr)
    {
      r->cb.on_stop(r->cb.user_data);
    }
    recorderRunning.store(false, std::memory_order_release);
    for (auto* s : strategies)
    {
      s->stop();
    }
  }

  void onTrade(uint32_t symbol, double price, double qty, bool is_buy, int64_t ts_ns)
  {
    Trade trade{};
    trade.symbol = symbol;
    trade.price = Price::fromDouble(price);
    trade.quantity = Quantity::fromDouble(qty);
    trade.isBuy = is_buy;
    trade.exchangeTsNs = UnixNanos(ts_ns);

    TradeEvent ev{};
    ev.trade = trade;

    for (auto* s : strategies)
    {
      s->onTrade(ev);
    }

    if (auto* r = recorder.load(std::memory_order_acquire);
        r != nullptr && r->cb.on_trade != nullptr)
    {
      LrvxTradeData td{};
      td.symbol = symbol;
      td.price_raw = trade.price.raw();
      td.quantity_raw = trade.quantity.raw();
      td.is_buy = is_buy ? 1 : 0;
      td.exchange_ts_ns = ts_ns;
      r->cb.on_trade(r->cb.user_data, &td);
    }
  }

  void onBookSnapshot(uint32_t symbol,
                      const double* bid_prices, const double* bid_qtys, uint32_t n_bids,
                      const double* ask_prices, const double* ask_qtys, uint32_t n_asks,
                      int64_t ts_ns)
  {
    BookUpdateEvent ev(&pool);
    ev.update.symbol = symbol;
    ev.update.type = BookUpdateType::SNAPSHOT;
    ev.update.exchangeTsNs = UnixNanos(ts_ns);

    for (uint32_t i = 0; i < n_bids; ++i)
    {
      ev.update.bids.push_back({Price::fromDouble(bid_prices[i]),
                                Quantity::fromDouble(bid_qtys[i])});
    }
    for (uint32_t i = 0; i < n_asks; ++i)
    {
      ev.update.asks.push_back({Price::fromDouble(ask_prices[i]),
                                Quantity::fromDouble(ask_qtys[i])});
    }

    dispatchBook(ev, symbol, n_bids, n_asks, ts_ns);
  }

  void onBookTop(uint32_t symbol, bool has_bid, double bid_price, double bid_qty,
                 bool has_ask, double ask_price, double ask_qty, int64_t ts_ns)
  {
    BookUpdateEvent ev(&pool);
    ev.update.symbol = symbol;
    ev.update.type = BookUpdateType::TOP_OF_BOOK;
    ev.update.exchangeTsNs = UnixNanos(ts_ns);

    if (has_bid)
    {
      ev.update.bids.push_back({Price::fromDouble(bid_price), Quantity::fromDouble(bid_qty)});
    }
    if (has_ask)
    {
      ev.update.asks.push_back({Price::fromDouble(ask_price), Quantity::fromDouble(ask_qty)});
    }

    dispatchBook(ev, symbol, static_cast<uint32_t>(ev.update.bids.size()),
                 static_cast<uint32_t>(ev.update.asks.size()), ts_ns);
  }

  // Shared tail of onBookSnapshot / onBookTop: strategy dispatch, then the
  // recorder mirror.
  void dispatchBook(const BookUpdateEvent& ev, uint32_t symbol, uint32_t n_bids,
                    uint32_t n_asks, int64_t ts_ns)
  {
    for (auto* s : strategies)
    {
      s->onBookUpdate(ev);
    }
    mirrorBookToRecorder(recorder.load(std::memory_order_acquire), ev, symbol,
                         n_bids, n_asks, ts_ns);
  }

  void onBar(uint32_t symbol, uint8_t bar_type, uint64_t bar_type_param,
             double open, double high, double low, double close,
             double volume, double buy_volume,
             int64_t start_time_ns, int64_t end_time_ns,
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

    for (auto* s : strategies)
    {
      s->onBar(ev);
    }
  }
};

static LrvxRunnerImpl* toRunner(LrvxRunnerHandle h)
{
  return static_cast<LrvxRunnerImpl*>(h);
}

// ============================================================
// LrvxLiveEngineImpl — real Disruptor-based live engine
// ============================================================

struct LrvxLiveEngineImpl
{
  SymbolRegistry* registry;
  std::unique_ptr<TradeBus> tradeBus;
  std::unique_ptr<BookUpdateBus> bookBus;
  std::unique_ptr<BarBus> barBus;
  pool::Pool<BookUpdateEvent, config::DEFAULT_CONNECTOR_POOL_CAPACITY> bookPool;

  // Per-strategy signal handlers (owned here, outlive strategies)
  std::vector<std::unique_ptr<RunnerSignalHandler>> handlers;
  // The one record of the orders at work, shared by every handler.
  std::shared_ptr<ForwardedOrders> forwarded{std::make_shared<ForwardedOrders>()};
  std::vector<BridgeStrategy*> strategies;
  ReportedOrderEvents orderEvents;

  // A strategy's consumer on the order-event bus: its own thread, like the
  // ones the trade, book and bar buses give it.
  struct OrderEventConsumer
  {
    LrvxLiveEngineImpl* engine;
    BridgeStrategy* strategy;
    // The strategy's consumer index on every bus of this engine.
    uint32_t index;

    void onQueuedOrderEvent(const QueuedOrderEvent& queued)
    {
      if (!queued.toEveryone && queued.owner != strategy->id())
      {
        return;
      }
      engine->awaitMarketData(index, queued.marketHead);
      if (queued.toEveryone)
      {
        strategy->onOrderEvent(queued.event);
      }
      else
      {
        engine->orderEvents.deliverOwned(strategy, queued.event);
      }
    }
  };
  using OrderEventBus = EventBus<QueuedOrderEvent>;
  std::unique_ptr<OrderEventBus> orderBus;
  std::vector<std::unique_ptr<OrderEventConsumer>> orderConsumers;

  // Latest pre-trade hooks attached to this engine. Stored here (rather
  // than only on the handlers) so newly-added strategies inherit the
  // existing setting. Caller owns the *Impl objects; we hold non-owning ptrs.
  std::atomic<LrvxRiskManagerImpl*> riskManager{nullptr};
  std::atomic<LrvxKillSwitchImpl*> killSwitch{nullptr};
  std::atomic<LrvxOrderValidatorImpl*> orderValidator{nullptr};
  std::atomic<LrvxPnLTrackerImpl*> pnlTracker{nullptr};
  std::atomic<LrvxStorageSinkImpl*> storageSink{nullptr};
  std::atomic<LrvxMarketDataRecorderImpl*> recorder{nullptr};
  std::atomic<bool> recorderRunning{false};
  std::atomic<LrvxExecutorImpl*> executor{nullptr};
  std::atomic<bool> executorRunning{false};

  explicit LrvxLiveEngineImpl(SymbolRegistry* reg)
      : registry(reg),
        tradeBus(std::make_unique<TradeBus>()),
        bookBus(std::make_unique<BookUpdateBus>()),
        barBus(std::make_unique<BarBus>()),
        orderBus(std::make_unique<OrderEventBus>())
  {
    // A fill reported just before stop() still reaches its strategy.
    orderBus->enableDrainOnStop();
  }

  // Holds an order event back until consumer `index` has been handed the
  // market data published before the event was reported. A bus that is not
  // running or whose consumer has failed is not waited for.
  void awaitMarketData(uint32_t index, const std::array<int64_t, 3>& head) const
  {
    const auto passed = [index](const auto& bus, int64_t seq)
    {
      return !bus.running() || bus.consumerFailed(index) || bus.consumedThrough(index) >= seq;
    };
    BusyBackoff backoff;
    while (!(passed(*tradeBus, head[0]) && passed(*bookBus, head[1]) &&
             passed(*barBus, head[2])))
    {
      backoff.pause();
    }
  }

  // Queues the event for the strategies' order-event consumers. With the
  // engine not running there is no consumer thread, and the event is
  // delivered on the calling thread.
  void reportOrderEvent(const OrderEvent& ev)
  {
    // On the calling thread, so that a Modify emitted from now on is judged
    // against what is left.
    forwarded->countFill(ev.order.id, ev.fillQty);
    const std::optional<SubscriberId> owner = orderEvents.ownerOf(ev.order.id, *forwarded);
    QueuedOrderEvent queued;
    queued.event = ev;
    queued.owner = owner.value_or(SubscriberId{});
    queued.toEveryone = !owner.has_value();
    queued.marketHead = {tradeBus->claimedThrough(), bookBus->claimedThrough(),
                         barBus->claimedThrough()};
    if (orderBus->publish(std::move(queued)) < 0)
    {
      orderEvents.deliver(strategies, *forwarded, ev);
    }
  }

  // Returns once every consumer in service has handled everything published
  // so far on the four buses, including what those callbacks published in
  // turn. Returns at once when the engine is not running.
  void drain() const
  {
    const auto heads = [this]
    {
      return std::array<int64_t, 4>{tradeBus->claimedThrough(), bookBus->claimedThrough(),
                                    barBus->claimedThrough(), orderBus->claimedThrough()};
    };
    const auto consumed = [](const auto& bus, int64_t seq)
    {
      const uint32_t n = bus.consumerCount();
      for (uint32_t i = 0; i < n; ++i)
      {
        if (!bus.consumerFailed(i) && bus.consumedThrough(i) < seq)
        {
          return false;
        }
      }
      return true;
    };
    BusyBackoff backoff;
    for (;;)
    {
      if (!orderBus->running())
      {
        return;
      }
      const auto before = heads();
      if (consumed(*tradeBus, before[0]) && consumed(*bookBus, before[1]) &&
          consumed(*barBus, before[2]) && consumed(*orderBus, before[3]) && heads() == before)
      {
        return;
      }
      backoff.pause();
    }
  }

  void addStrategy(BridgeStrategy* s, LrvxOnSignalCallback cb, void* ud)
  {
    requireAttachableId(strategies, s);
    auto h = std::make_unique<RunnerSignalHandler>(cb, ud, forwarded);
    h->setRiskManager(riskManager.load(std::memory_order_acquire));
    h->setKillSwitch(killSwitch.load(std::memory_order_acquire));
    h->setOrderValidator(orderValidator.load(std::memory_order_acquire));
    h->setPnLTracker(pnlTracker.load(std::memory_order_acquire));
    h->setStorageSink(storageSink.load(std::memory_order_acquire));
    h->setExecutor(executor.load(std::memory_order_acquire));
    s->setSignalHandler(h.get());
    orderEvents.attach(s);
    handlers.push_back(std::move(h));
    tradeBus->subscribe(s);
    bookBus->subscribe(s);
    barBus->subscribe(s);
    orderConsumers.push_back(std::make_unique<OrderEventConsumer>(
        OrderEventConsumer{this, s, static_cast<uint32_t>(strategies.size())}));
    // Parked: order events are rare next to market data, and a fourth
    // spinning consumer per strategy would cost more than their wake-up.
    orderBus->subscribeStatic(orderConsumers.back().get(), true, OrderEventBus::WaitMode::PARKED);
    strategies.push_back(s);
  }

  // Update the pre-trade hooks on every existing handler and remember the
  // setting so subsequently-added strategies inherit it.
  void setRiskManager(LrvxRiskManagerImpl* rm)
  {
    forwarded->changeGate(ForwardedOrders::kRiskManager, rm != nullptr,
                          [&]
                          {
                            riskManager.store(rm, std::memory_order_release);
                            for (auto& h : handlers)
                            {
                              h->setRiskManager(rm);
                            }
                          });
  }
  void setKillSwitch(LrvxKillSwitchImpl* ks)
  {
    forwarded->changeGate(ForwardedOrders::kKillSwitch, ks != nullptr,
                          [&]
                          {
                            killSwitch.store(ks, std::memory_order_release);
                            for (auto& h : handlers)
                            {
                              h->setKillSwitch(ks);
                            }
                          });
  }
  void setOrderValidator(LrvxOrderValidatorImpl* ov)
  {
    forwarded->changeGate(ForwardedOrders::kOrderValidator, ov != nullptr,
                          [&]
                          {
                            orderValidator.store(ov, std::memory_order_release);
                            for (auto& h : handlers)
                            {
                              h->setOrderValidator(ov);
                            }
                          });
  }
  void setPnLTracker(LrvxPnLTrackerImpl* p)
  {
    pnlTracker.store(p, std::memory_order_release);
    for (auto& h : handlers)
    {
      h->setPnLTracker(p);
    }
  }
  void setStorageSink(LrvxStorageSinkImpl* s)
  {
    storageSink.store(s, std::memory_order_release);
    for (auto& h : handlers)
    {
      h->setStorageSink(s);
    }
  }

  // Attach / detach a market data recorder. Lifecycle (on_start/on_stop)
  // is balanced against engine.start()/stop(), mirroring runner semantics.
  void setMarketDataRecorder(LrvxMarketDataRecorderImpl* r)
  {
    auto* prev = recorder.exchange(r, std::memory_order_acq_rel);
    if (recorderRunning.load(std::memory_order_acquire))
    {
      if (prev != nullptr && prev->cb.on_stop != nullptr)
      {
        prev->cb.on_stop(prev->cb.user_data);
      }
      if (r != nullptr && r->cb.on_start != nullptr)
      {
        r->cb.on_start(r->cb.user_data);
      }
    }
  }

  // Attach / detach a binding-supplied executor. Updates every existing
  // signal handler (each strategy has its own) and remembers the setting
  // so subsequently-added strategies inherit it. Lifecycle balanced
  // against engine.start()/stop().
  void setExecutor(LrvxExecutorImpl* e)
  {
    LrvxExecutorImpl* prev = nullptr;
    forwarded->changeExecutor(e != nullptr,
                              [&]
                              {
                                prev = executor.exchange(e, std::memory_order_acq_rel);
                                for (auto& h : handlers)
                                {
                                  h->setExecutor(e);
                                }
                              });
    if (executorRunning.load(std::memory_order_acquire))
    {
      if (prev != nullptr && prev->cb.on_stop != nullptr)
      {
        prev->cb.on_stop(prev->cb.user_data);
      }
      if (e != nullptr && e->cb.on_start != nullptr)
      {
        e->cb.on_start(e->cb.user_data);
      }
    }
  }

  void start()
  {
    tradeBus->start();
    bookBus->start();
    barBus->start();
    orderBus->start();
    for (auto* s : strategies)
    {
      s->start();
    }
    recorderRunning.store(true, std::memory_order_release);
    if (auto* r = recorder.load(std::memory_order_acquire);
        r != nullptr && r->cb.on_start != nullptr)
    {
      r->cb.on_start(r->cb.user_data);
    }
    executorRunning.store(true, std::memory_order_release);
    if (auto* e = executor.load(std::memory_order_acquire);
        e != nullptr && e->cb.on_start != nullptr)
    {
      e->cb.on_start(e->cb.user_data);
    }
  }

  void stop()
  {
    // First, while the market-data consumers it may be waiting for still run.
    orderBus->stop();
    tradeBus->stop();
    bookBus->stop();
    barBus->stop();
    // The consumer threads are gone, so on_stop is the last callback of this
    // run and the only one in progress, unless order events are still being
    // reported: those now run on the threads that report them.
    if (auto* e = executor.load(std::memory_order_acquire);
        e != nullptr && e->cb.on_stop != nullptr)
    {
      e->cb.on_stop(e->cb.user_data);
    }
    executorRunning.store(false, std::memory_order_release);
    if (auto* r = recorder.load(std::memory_order_acquire);
        r != nullptr && r->cb.on_stop != nullptr)
    {
      r->cb.on_stop(r->cb.user_data);
    }
    recorderRunning.store(false, std::memory_order_release);
    for (auto* s : strategies)
    {
      s->stop();
    }
  }

  void publishTrade(uint32_t symbol, double price, double qty, bool is_buy, int64_t ts_ns)
  {
    TradeEvent ev{};
    ev.trade.symbol = symbol;
    ev.trade.price = Price::fromDouble(price);
    ev.trade.quantity = Quantity::fromDouble(qty);
    ev.trade.isBuy = is_buy;
    ev.trade.exchangeTsNs = UnixNanos(ts_ns);
    tradeBus->publish(ev);

    // Recorder runs on the publisher thread (caller), before publish
    // becomes visible to consumer-side strategies. This mirrors "the
    // engine is being fed this event"; consumer-side timing isn't part
    // of the recorder contract.
    if (auto* r = recorder.load(std::memory_order_acquire);
        r != nullptr && r->cb.on_trade != nullptr)
    {
      LrvxTradeData td{};
      td.symbol = symbol;
      td.price_raw = ev.trade.price.raw();
      td.quantity_raw = ev.trade.quantity.raw();
      td.is_buy = is_buy ? 1 : 0;
      td.exchange_ts_ns = ts_ns;
      r->cb.on_trade(r->cb.user_data, &td);
    }
  }

  void publishBookSnapshot(uint32_t symbol,
                           const double* bid_prices, const double* bid_qtys, uint32_t n_bids,
                           const double* ask_prices, const double* ask_qtys, uint32_t n_asks,
                           int64_t ts_ns)
  {
    auto evOpt = bookPool.acquire();
    if (!evOpt)
    {
      return;
    }
    auto& ev = *evOpt;
    ev->update.symbol = symbol;
    ev->update.type = BookUpdateType::SNAPSHOT;
    ev->update.exchangeTsNs = UnixNanos(ts_ns);
    ev->update.bids.clear();
    ev->update.asks.clear();
    for (uint32_t i = 0; i < n_bids; ++i)
    {
      ev->update.bids.push_back({Price::fromDouble(bid_prices[i]),
                                 Quantity::fromDouble(bid_qtys[i])});
    }
    for (uint32_t i = 0; i < n_asks; ++i)
    {
      ev->update.asks.push_back({Price::fromDouble(ask_prices[i]),
                                 Quantity::fromDouble(ask_qtys[i])});
    }

    // Mirror to recorder before publish — see publishTrade comment.
    mirrorBookToRecorder(recorder.load(std::memory_order_acquire), *ev, symbol,
                         n_bids, n_asks, ts_ns);

    bookBus->publish(std::move(evOpt.value()));
  }

  void publishBookTop(uint32_t symbol,
                      bool has_bid, double bid_price, double bid_qty,
                      bool has_ask, double ask_price, double ask_qty,
                      int64_t ts_ns)
  {
    auto evOpt = bookPool.acquire();
    if (!evOpt)
    {
      return;
    }
    auto& ev = *evOpt;
    ev->update.symbol = symbol;
    ev->update.type = BookUpdateType::TOP_OF_BOOK;
    ev->update.exchangeTsNs = UnixNanos(ts_ns);
    ev->update.bids.clear();
    ev->update.asks.clear();
    if (has_bid)
    {
      ev->update.bids.push_back({Price::fromDouble(bid_price), Quantity::fromDouble(bid_qty)});
    }
    if (has_ask)
    {
      ev->update.asks.push_back({Price::fromDouble(ask_price), Quantity::fromDouble(ask_qty)});
    }

    mirrorBookToRecorder(recorder.load(std::memory_order_acquire), *ev, symbol,
                         static_cast<uint32_t>(ev->update.bids.size()),
                         static_cast<uint32_t>(ev->update.asks.size()), ts_ns);

    bookBus->publish(std::move(evOpt.value()));
  }

  void publishBar(uint32_t symbol, uint8_t bar_type, uint64_t bar_type_param,
                  double open, double high, double low, double close,
                  double volume, double buy_volume,
                  int64_t start_time_ns, int64_t end_time_ns,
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
    barBus->publish(ev);
  }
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
// already create. The live runner doesn't need this bridge — it
// gates at signal-level inside RunnerSignalHandler — but the
// engine-level BacktestRunner takes Order-shaped callbacks, so we
// build a LrvxSignal from the Order and forward.
// ──────────────────────────────────────────────────────────────

inline LrvxSignal orderToLrvxSignal(const Order& order) noexcept
{
  return orderToLrvxSignal(packOrder(order), order.trailingCallbackRate);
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
    executorAdapter = std::make_unique<CapiExecutor>(impl);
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
  return static_cast<LrvxRunnerHandle>(
      new LrvxRunnerImpl(toRegistry(registry), on_signal, user_data));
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
  toRunner(runner)->orderEvents.seed(toStrategy(strategy), symbol,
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
  toLiveEngine(engine)->orderEvents.seed(toStrategy(strategy), symbol,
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
  toRunner(runner)->handler.forwarded().erase(order_id);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_order_event(LrvxRunnerHandle runner, const LrvxOrderEventData* event)
{
  LRVX_CAPI_ENTER_VOID(runner);
  LRVX_CAPI_REQUIRE_VOID(event);
  auto* impl = toRunner(runner);
  const OrderEvent ev = ReportedOrderEvents::toEvent(*event);
  impl->handler.forwarded().countFill(ev.order.id, ev.fillQty);
  impl->orderEvents.deliver(impl->strategies, impl->handler.forwarded(), ev);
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
  toRunner(runner)->attachTraceRecorder(static_cast<void*>(recorder));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_set_trace_feed_ts_ns(LrvxRunnerHandle runner, int64_t feed_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->setTraceFeedTsNs(feed_ts_ns);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_trace_order_event(LrvxRunnerHandle runner, uint64_t order_id,
                                   uint64_t parent_signal_id, uint32_t symbol_id,
                                   uint8_t event_kind, uint8_t side, uint8_t order_type,
                                   int64_t price_raw, int64_t qty_raw, uint32_t flags)
{
  LRVX_CAPI_ENTER_VOID(runner);
  auto* rec = toRunner(runner)->traceRecorder();
  if (!rec)
  {
    return;
  }
  lrvx::run::OrderEventView e;
  e.run_ts_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
  e.feed_ts_ns = toRunner(runner)->traceFeedTsNs();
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
  auto* rec = toRunner(runner)->traceRecorder();
  if (!rec)
  {
    return;
  }
  lrvx::run::FillView f;
  f.run_ts_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
  f.feed_ts_ns = toRunner(runner)->traceFeedTsNs();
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
  toRunner(runner)->start();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_stop(LrvxRunnerHandle runner)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->stop();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_trade(LrvxRunnerHandle runner, uint32_t symbol,
                          double price, double qty, uint8_t is_buy,
                          int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->onTrade(symbol, price, qty, is_buy != 0, exchange_ts_ns);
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
  toRunner(runner)->onBookSnapshot(symbol,
                                   bid_prices, bid_qtys, n_bids,
                                   ask_prices, ask_qtys, n_asks,
                                   exchange_ts_ns);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_runner_on_book_top(LrvxRunnerHandle runner, uint32_t symbol,
                             uint8_t has_bid, double bid_price, double bid_qty,
                             uint8_t has_ask, double ask_price, double ask_qty,
                             int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(runner);
  toRunner(runner)->onBookTop(symbol, has_bid != 0, bid_price, bid_qty,
                              has_ask != 0, ask_price, ask_qty, exchange_ts_ns);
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
  toRunner(runner)->onBar(symbol, bar_type, bar_type_param,
                          open, high, low, close, volume, buy_volume,
                          start_time_ns, end_time_ns, close_reason);
  LRVX_CAPI_LEAVE_VOID;
}

// ============================================================
// LrvxLiveEngine C API
// ============================================================

LrvxLiveEngineHandle lrvx_live_engine_create(LrvxRegistryHandle registry)
{
  LRVX_CAPI_ENTER(registry);
  return static_cast<LrvxLiveEngineHandle>(new LrvxLiveEngineImpl(toRegistry(registry)));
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
  toLiveEngine(engine)->addStrategy(toStrategy(strategy), on_signal, user_data);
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
  toLiveEngine(engine)->forwarded->erase(order_id);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_on_order_event(LrvxLiveEngineHandle engine, const LrvxOrderEventData* event)
{
  LRVX_CAPI_ENTER_VOID(engine);
  LRVX_CAPI_REQUIRE_VOID(event);
  toLiveEngine(engine)->reportOrderEvent(ReportedOrderEvents::toEvent(*event));
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_drain(LrvxLiveEngineHandle engine)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->drain();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_start(LrvxLiveEngineHandle engine)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->start();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_stop(LrvxLiveEngineHandle engine)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->stop();
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_publish_trade(LrvxLiveEngineHandle engine,
                                    uint32_t symbol,
                                    double price, double qty, uint8_t is_buy,
                                    int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->publishTrade(symbol, price, qty, is_buy != 0, exchange_ts_ns);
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
  toLiveEngine(engine)->publishBookSnapshot(symbol,
                                            bid_prices, bid_qtys, n_bids,
                                            ask_prices, ask_qtys, n_asks,
                                            exchange_ts_ns);
  LRVX_CAPI_LEAVE_VOID;
}

void lrvx_live_engine_publish_book_top(LrvxLiveEngineHandle engine, uint32_t symbol,
                                       uint8_t has_bid, double bid_price, double bid_qty,
                                       uint8_t has_ask, double ask_price, double ask_qty,
                                       int64_t exchange_ts_ns)
{
  LRVX_CAPI_ENTER_VOID(engine);
  toLiveEngine(engine)->publishBookTop(symbol, has_bid != 0, bid_price, bid_qty,
                                       has_ask != 0, ask_price, ask_qty, exchange_ts_ns);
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
  toLiveEngine(engine)->publishBar(symbol, bar_type, bar_type_param,
                                   open, high, low, close, volume, buy_volume,
                                   start_time_ns, end_time_ns, close_reason);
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

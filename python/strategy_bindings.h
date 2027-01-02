// python/strategy_bindings.h

#pragma once

#include <pybind11/functional.h>
#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <limits>
#include <stdexcept>

#include "ahead_of_strategy.h"
#include "backtest_bindings.h"
#include "bindings_common.h"
#include "callback_guard.h"
#include "handler_call.h"
#include "hook_bindings.h"
#include "last_error.h"
#include "latency_bindings.h"
#include "lrvx/backtest/backtest_config.h"
#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/latency_model.h"
#include "lrvx/backtest/runner_fill_settings.h"
#include "lrvx/backtest/venue_stack.h"
#include "lrvx/book/bus/book_update_bus.h"
#include "lrvx/book/bus/trade_bus.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/error/lrvx_error.h"
#include "lrvx/execution/order_price_rule.h"
#include "lrvx/execution/order_status_names.h"
#include "lrvx/execution/order_type_names.h"
#include "lrvx/live/live_engine.h"
#include "lrvx/live/runner.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/binary_log_recorder_hook.h"
#include "lrvx/run/trace_recorder.h"
#include "lrvx/strategy/signal_refusal.h"
#include "lrvx/strategy/strategy.h"
#include "lrvx/util/memory/pool.h"
#include "lrvx/util/ohlcv_csv.h"
#include "replay_bindings.h"
#include "run_lease.h"
#include "swap_queue.h"
#include "symbol_names.h"
#include "types_bindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace py = pybind11;

namespace
{

using namespace lrvx;

// PyTradeData lives in types_bindings.h (shared with hook_bindings.h).

struct PyBarData
{
  uint32_t symbol;
  std::string symbol_name;
  uint8_t bar_type;
  uint64_t bar_type_param;
  double open;
  double high;
  double low;
  double close;
  double volume;
  double buy_volume;
  int64_t start_time_ns;
  int64_t end_time_ns;
  uint8_t close_reason;
};

struct PySymbolCtx
{
  uint32_t symbol_id;
  std::string symbol;
  double position;
  double last_trade_price;
  // None when the side has no best level. A book may be quoted at exactly
  // zero, so 0.0 is a price here, never a stand-in for "no quote".
  std::optional<double> best_bid;
  std::optional<double> best_ask;
  std::optional<double> mid_price;
  double unrealized_pnl;
  // Exchange timestamps in nanoseconds. last_update_ns stamps the last
  // trade, depth frame or bar; last_touch_ns stamps the frame that last
  // wrote the touch, which a TOP_OF_BOOK frame does without touching
  // last_update_ns, so it can be the fresher of the two.
  int64_t last_update_ns;
  int64_t last_touch_ns;
  // The quantity-weighted average entry of the open position (None when
  // flat), and the bar callbacks received while holding it, the bar on which
  // it is first seen counting as 1.
  std::optional<double> entry_price;
  uint32_t bars_in_position{0};

  std::optional<double> book_spread() const
  {
    if (best_bid && best_ask)
    {
      return *best_ask - *best_bid;
    }
    return std::nullopt;
  }

  bool is_long() const { return position > 0; }
  bool is_short() const { return position < 0; }
  bool is_flat() const { return position == 0; }
};

inline PySymbolCtx toPySymbolCtx(const SymbolContext& c)
{
  PySymbolCtx pc{};
  pc.symbol_id = c.symbolId;
  pc.symbol = c.symbolName;
  pc.position = c.position.toDouble();
  pc.last_trade_price = c.lastTradePrice.toDouble();
  // The touch, not book.bestBid()/bestAsk(): it also follows the TOP_OF_BOOK
  // frames that the depth book ignores.
  if (c.touchBid)
  {
    pc.best_bid = c.touchBid->price.toDouble();
  }
  if (c.touchAsk)
  {
    pc.best_ask = c.touchAsk->price.toDouble();
  }
  if (const auto mid = c.touchMid())
  {
    pc.mid_price = mid->toDouble();
  }
  // NaN when there is no entry price or no price to mark the position at: the
  // profit is unknown, not zero.
  pc.unrealized_pnl = c.unrealizedPnl().value_or(std::numeric_limits<double>::quiet_NaN());
  pc.last_update_ns = c.lastUpdateNs;
  pc.last_touch_ns = c.lastTouchNs;
  if (c.entryPrice)
  {
    pc.entry_price = c.entryPrice->toDouble();
  }
  pc.bars_in_position = c.barsInPosition;
  return pc;
}

// Order-event payload exposed to the Python `on_fill` /
// `on_order_update` hooks.
struct PyOrderEventData
{
  uint64_t order_id;
  uint32_t symbol_id;
  std::string side;        // "buy" | "sell"
  std::string order_type;  // "limit" | "market" | "stop_market" | ...
  std::string status;      // "FILLED" | "PARTIALLY_FILLED" | "CANCELED" | ...
  double fill_qty;
  double fill_price;
  int64_t exchange_ts_ns;
  std::string reject_reason;  // empty unless status == "REJECTED"
  double queue_ahead{0.0};    // backtest only: volume ahead at level
  double queue_total{0.0};    // backtest only: total quantity at level
  // Per-lifecycle-stage timestamps. Zero means the stage has not
  // fired yet for this order.
  int64_t submitted_at_ns{0};
  int64_t accepted_at_ns{0};
  int64_t first_fill_at_ns{0};
  int64_t last_fill_at_ns{0};
  int64_t canceled_at_ns{0};
  int64_t rejected_at_ns{0};
  int64_t triggered_at_ns{0};
  int64_t expired_at_ns{0};
  bool is_maker{false};         // fill statuses only
  std::string fill_role;        // "maker" | "taker" | "" if not a fill
  std::string market_position;  // "best" | "behind_best" | "mid_spread" | "level_empty" | "crossed" | ""
  int32_t distance_to_best_ticks{0};
};

// The strategy the engine runs for a Python one: it opens the calls that
// PyStrategyBase makes.
class BridgeStrategy : public Strategy
{
 public:
  BridgeStrategy(SubscriberId id, std::vector<SymbolId> symbols, const SymbolRegistry& registry)
      : Strategy(id, std::move(symbols), registry), _registry(&registry)
  {
  }

  const SymbolRegistry& registry() const { return *_registry; }

  // Shared with the runner that feeds it, which may be gone first.
  void sharePositionManager(std::shared_ptr<IPositionManager> positions)
  {
    _sharedPositions = std::move(positions);
    setPositionManager(_sharedPositions.get());
  }

  // Whether a runner takes the orders.
  bool attached() const noexcept { return _attached; }

  // The runner is gone, or has another strategy. What the run left here can
  // still be read.
  void letGo()
  {
    _attached = false;
    setSignalHandler(nullptr);
    setPositionManager(_sharedPositions.get());
  }

  Quantity position(SymbolId symbol) const
  {
    if (_attached || _sharedPositions)
    {
      return Strategy::position(symbol);
    }
    const auto other = _unsubscribed.find(symbol);
    return other != _unsubscribed.end() ? other->second : ctx(symbol).position;
  }

  void start() override { _unsubscribed.clear(); }

  void onOrderEvent(const OrderEvent& event) override
  {
    if (const SymbolId symbol = event.order.symbol; !_sharedPositions && !isSubscribed(symbol))
    {
      _unsubscribed[symbol] = Strategy::position(symbol);
    }
    Strategy::onOrderEvent(event);
  }

  using Strategy::ctx;
  using Strategy::getOrder;
  using Strategy::getOrderStatus;

 private:
  const SymbolRegistry* _registry;
  std::shared_ptr<IPositionManager> _sharedPositions;
  // What it holds in symbols it trades without a subscription. They have no
  // context to follow the position, and the runner's manager goes with the
  // runner unless it is shared.
  std::unordered_map<SymbolId, Quantity> _unsubscribed;
  bool _attached{true};
};

class PyStrategyBase
{
 public:
  PyStrategyBase(std::vector<uint32_t> symbols) : _symbols(std::move(symbols)) {}

  // What super().on_trade(...) gets to. The engine calls the handler of the
  // Python object itself (PyStrategyHost::call).
  void on_trade(const PySymbolCtx& /*ctx*/, const PyTradeData& /*trade*/) {}
  void on_book_update(const PySymbolCtx& /*ctx*/) {}
  void on_touch(const PySymbolCtx& /*ctx*/) {}
  void on_bar(const PySymbolCtx& /*ctx*/, const PyBarData& /*bar*/) {}
  void on_fill(const PySymbolCtx& /*ctx*/, const PyOrderEventData& /*event*/) {}
  void on_order_update(const PySymbolCtx& /*ctx*/, const PyOrderEventData& /*event*/) {}
  void on_queue_position_change(const PySymbolCtx& /*ctx*/, const PyOrderEventData& /*event*/) {}
  void on_market_position_change(const PySymbolCtx& /*ctx*/, const PyOrderEventData& /*event*/) {}
  void on_start() {}
  void on_stop() {}

  uint64_t emit_market_buy(uint32_t symbol, double qty)
  {
    requireFinite("market_buy", {{"quantity", qty}});
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitMarketBuy(symbol, Quantity::fromDouble(qty));
  }

  uint64_t emit_market_sell(uint32_t symbol, double qty)
  {
    requireFinite("market_sell", {{"quantity", qty}});
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitMarketSell(symbol, Quantity::fromDouble(qty));
  }

  uint64_t emit_limit_buy(uint32_t symbol, double price, double qty)
  {
    requireFinite("limit_buy", {{"price", price}, {"quantity", qty}});
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitLimitBuy(symbol, Price::fromDouble(price),
                                    Quantity::fromDouble(qty));
  }

  uint64_t emit_limit_sell(uint32_t symbol, double price, double qty)
  {
    requireFinite("limit_sell", {{"price", price}, {"quantity", qty}});
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitLimitSell(symbol, Price::fromDouble(price),
                                     Quantity::fromDouble(qty));
  }

  uint64_t emit_provide_liquidity(uint32_t pool, double price_lower, double price_upper,
                                  double liquidity)
  {
    requireFinite("emit_provide_liquidity", {{"price_lower", price_lower},
                                             {"price_upper", price_upper},
                                             {"liquidity", liquidity}});
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitProvideLiquidity(pool, Price::fromDouble(price_lower),
                                            Price::fromDouble(price_upper),
                                            Quantity::fromDouble(liquidity));
  }

  uint64_t emit_withdraw_liquidity(uint32_t pool, double liquidity)
  {
    requireFinite("emit_withdraw_liquidity", {{"liquidity", liquidity}});
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitWithdrawLiquidity(pool, Quantity::fromDouble(liquidity));
  }

  void emit_cancel(uint64_t order_id)
  {
    if (attached())
    {
      emitting()->emitCancel(order_id);
    }
  }

  void emit_cancel_all(uint32_t symbol)
  {
    if (attached())
    {
      emitting()->emitCancelAll(symbol);
    }
  }

  void emit_modify(uint64_t order_id, double new_price, double new_qty)
  {
    requireFinite("modify_order", {{"new_price", new_price}, {"new_quantity", new_qty}});
    if (attached())
    {
      emitting()->emitModify(order_id, Price::fromDouble(new_price),
                             Quantity::fromDouble(new_qty));
    }
  }

  uint64_t emit_stop_market(uint32_t symbol, const std::string& side, double trigger, double qty)
  {
    requireFinite("stop_market", {{"trigger", trigger}, {"quantity", qty}});
    // Checked before the guard: an unattached strategy still refuses a side
    // it does not know.
    const Side parsedSide = parseSide(side);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitStopMarket(symbol, parsedSide, Price::fromDouble(trigger),
                                      Quantity::fromDouble(qty));
  }

  uint64_t emit_stop_limit(uint32_t symbol, const std::string& side, double trigger,
                           double limit_price, double qty)
  {
    requireFinite("stop_limit", {{"trigger", trigger},
                                 {"limit_price", limit_price},
                                 {"quantity", qty}});
    // Checked before the guard: an unattached strategy still refuses a side
    // it does not know.
    const Side parsedSide = parseSide(side);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitStopLimit(symbol, parsedSide, Price::fromDouble(trigger),
                                     Price::fromDouble(limit_price),
                                     Quantity::fromDouble(qty));
  }

  uint64_t emit_take_profit_market(uint32_t symbol, const std::string& side, double trigger,
                                   double qty)
  {
    requireFinite("take_profit_market", {{"trigger", trigger}, {"quantity", qty}});
    // Checked before the guard: an unattached strategy still refuses a side
    // it does not know.
    const Side parsedSide = parseSide(side);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitTakeProfitMarket(symbol, parsedSide,
                                            Price::fromDouble(trigger),
                                            Quantity::fromDouble(qty));
  }

  uint64_t emit_take_profit_limit(uint32_t symbol, const std::string& side, double trigger,
                                  double limit_price, double qty)
  {
    requireFinite("take_profit_limit", {{"trigger", trigger},
                                        {"limit_price", limit_price},
                                        {"quantity", qty}});
    // Checked before the guard: an unattached strategy still refuses a side
    // it does not know.
    const Side parsedSide = parseSide(side);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitTakeProfitLimit(symbol, parsedSide,
                                           Price::fromDouble(trigger),
                                           Price::fromDouble(limit_price),
                                           Quantity::fromDouble(qty));
  }

  uint64_t emit_trailing_stop(uint32_t symbol, const std::string& side, double offset, double qty)
  {
    requireFinite("trailing_stop", {{"offset", offset}, {"quantity", qty}});
    // Checked before the guard: an unattached strategy still refuses a side
    // it does not know.
    const Side parsedSide = parseSide(side);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitTrailingStop(symbol, parsedSide, Price::fromDouble(offset),
                                        Quantity::fromDouble(qty));
  }

  uint64_t emit_trailing_stop_percent(uint32_t symbol, const std::string& side,
                                      int32_t callback_bps, double qty)
  {
    requireFinite("trailing_stop_percent", {{"quantity", qty}});
    // Checked before the guard: an unattached strategy still refuses a side
    // it does not know.
    const Side parsedSide = parseSide(side);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitTrailingStopPercent(symbol, parsedSide, callback_bps,
                                               Quantity::fromDouble(qty));
  }

  uint64_t emit_limit_buy_tif(uint32_t symbol, double price, double qty, const std::string& tif)
  {
    requireFinite("limit_buy", {{"price", price}, {"quantity", qty}});
    const TimeInForce t = parseTimeInForce(tif);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitLimitBuy(symbol, Price::fromDouble(price),
                                    Quantity::fromDouble(qty), t);
  }

  uint64_t emit_limit_sell_tif(uint32_t symbol, double price, double qty, const std::string& tif)
  {
    requireFinite("limit_sell", {{"price", price}, {"quantity", qty}});
    const TimeInForce t = parseTimeInForce(tif);
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitLimitSell(symbol, Price::fromDouble(price),
                                     Quantity::fromDouble(qty), t);
  }

  uint64_t emit_close_position(uint32_t symbol)
  {
    if (!attached())
    {
      return 0;
    }
    return emitting()->emitClosePosition(symbol);
  }

  int32_t get_order_status(uint64_t order_id) const
  {
    if (!_bridge)
    {
      return -1;
    }
    auto status = _bridge->getOrderStatus(order_id);
    return status ? static_cast<int32_t>(*status) : -1;
  }

  double position(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return 0.0;
    }
    return _bridge->position(_resolve(symbol)).toDouble();
  }

  PySymbolCtx ctx(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return {};
    }
    const SymbolId id = _resolve(symbol);
    PySymbolCtx pc = toPySymbolCtx(_bridge->ctx(id));
    // The context of a symbol the strategy is not subscribed to is a blank one.
    pc.symbol_id = id;
    if (pc.symbol.empty())
    {
      if (const auto info = _bridge->registry().getSymbolInfo(id))
      {
        pc.symbol = info->symbol;
      }
    }
    return pc;
  }

  const std::vector<uint32_t>& symbols() const { return _symbols; }

  const std::vector<std::string>& symbol_names() const { return _symbolNames; }

  // The thread inside on_start and the one inside on_stop. Written and read
  // holding the GIL.
  std::thread::id _starting;
  std::thread::id _stopping;

  // Internal: set up bridge for backtest
  void _initBridge(std::shared_ptr<BridgeStrategy> bridge, std::shared_ptr<lrvx::RunLease> lease)
  {
    _bridge.set(std::move(bridge), std::move(lease));
    if (_bridge && _barRingCapacity)
    {
      _bridge->setBarRingCapacity(*_barRingCapacity);
    }
    _buildSymbolMap();
  }

  // ------------------------------------------------------------------
  // Ergonomic API: symbols by name, number or Symbol; kwargs; no emit_ prefix
  // ------------------------------------------------------------------

  uint64_t market_buy(double qty, const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_market_buy(_resolve(symbol), qty);
  }

  uint64_t market_sell(double qty, const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_market_sell(_resolve(symbol), qty);
  }

  uint64_t limit_buy(double price, double qty, const std::optional<SymbolArg>& symbol = std::nullopt,
                     const std::string& tif = "gtc")
  {
    return emit_limit_buy_tif(_resolve(symbol), price, qty, tif);
  }

  uint64_t limit_sell(double price, double qty, const std::optional<SymbolArg>& symbol = std::nullopt,
                      const std::string& tif = "gtc")
  {
    return emit_limit_sell_tif(_resolve(symbol), price, qty, tif);
  }

  uint64_t stop_market(const std::string& side, double trigger, double qty,
                       const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_stop_market(_resolve(symbol), side, trigger, qty);
  }

  uint64_t stop_limit(const std::string& side, double trigger, double limit_price, double qty,
                      const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_stop_limit(_resolve(symbol), side, trigger, limit_price, qty);
  }

  uint64_t take_profit_market(const std::string& side, double trigger, double qty,
                              const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_take_profit_market(_resolve(symbol), side, trigger, qty);
  }

  uint64_t take_profit_limit(const std::string& side, double trigger, double limit_price,
                             double qty, const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_take_profit_limit(_resolve(symbol), side, trigger, limit_price, qty);
  }

  uint64_t trailing_stop(const std::string& side, double offset, double qty,
                         const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_trailing_stop(_resolve(symbol), side, offset, qty);
  }

  uint64_t trailing_stop_percent(const std::string& side, int32_t callback_bps, double qty,
                                 const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_trailing_stop_percent(_resolve(symbol), side, callback_bps, qty);
  }

  uint64_t close_position(const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    return emit_close_position(_resolve(symbol));
  }

  void cancel_order(uint64_t order_id) { emit_cancel(order_id); }

  void cancel_all_orders(const std::optional<SymbolArg>& symbol = std::nullopt)
  {
    emit_cancel_all(_resolve(symbol));
  }

  // lrvx.last_error() after the call is '' unless a live runner refused the
  // modify (an id it has no order on record for) or a gate dropped it:
  // every emit clears the last error first (see emitting()).
  void modify_order(uint64_t order_id, double new_price, double new_qty)
  {
    emit_modify(order_id, new_price, new_qty);
  }

  double pos(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    return position(_resolve(symbol));
  }

  double last_price(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return 0.0;
    }
    return _bridge->ctx(_resolve(symbol)).lastTradePrice.toDouble();
  }

  // None when there is no quote (no book yet, or an empty side); 0.0 is a price.
  std::optional<double> best_bid(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return std::nullopt;
    }
    const auto& bid = _bridge->ctx(_resolve(symbol)).touchBid;
    return bid ? std::optional<double>(bid->price.toDouble()) : std::nullopt;
  }

  std::optional<double> best_ask(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return std::nullopt;
    }
    const auto& ask = _bridge->ctx(_resolve(symbol)).touchAsk;
    return ask ? std::optional<double>(ask->price.toDouble()) : std::nullopt;
  }

  std::optional<double> mid_price(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return std::nullopt;
    }
    auto mid = _bridge->ctx(_resolve(symbol)).touchMid();
    return mid ? std::optional<double>(mid->toDouble()) : std::nullopt;
  }

  std::optional<double> entry_price(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return std::nullopt;
    }
    const auto& entry = _bridge->ctx(_resolve(symbol)).entryPrice;
    return entry ? std::optional<double>(entry->toDouble()) : std::nullopt;
  }

  uint32_t bars_in_position(const std::optional<SymbolArg>& symbol = std::nullopt) const
  {
    if (!_bridge)
    {
      return 0;
    }
    return _bridge->ctx(_resolve(symbol)).barsInPosition;
  }

  int32_t order_status(uint64_t order_id) const { return get_order_status(order_id); }

  std::string primary_symbol_name() const
  {
    return _symbolNames.empty() ? "" : _symbolNames[0];
  }

  // Multi-TF alignment helpers. Bars get pushed into a per-(symbol,
  // timeframe) ring as the engine dispatches them; these accessors
  // pull the most recent N back without bookkeeping in user code.
  std::optional<py::dict> last_closed_bar(uint32_t symbol_id, int64_t bar_type, uint64_t param) const
  {
    checkBarType("last_closed_bar", bar_type);
    if (!_bridge)
    {
      return std::nullopt;
    }
    auto bar = _bridge->lastClosedBar(symbol_id, static_cast<lrvx::BarType>(bar_type), param);
    if (!bar)
    {
      return std::nullopt;
    }
    py::dict d;
    d["open"] = bar->open.toDouble();
    d["high"] = bar->high.toDouble();
    d["low"] = bar->low.toDouble();
    d["close"] = bar->close.toDouble();
    d["volume"] = bar->volume.toDouble();
    d["start_ns"] = bar->startTime.time_since_epoch().count();
    d["end_ns"] = bar->endTime.time_since_epoch().count();
    return d;
  }

  py::list last_n_closed_bars(uint32_t symbol_id, int64_t bar_type, uint64_t param, size_t n) const
  {
    checkBarType("last_n_closed_bars", bar_type);
    py::list out;
    if (!_bridge)
    {
      return out;
    }
    auto bars = _bridge->lastNClosedBars(symbol_id, static_cast<lrvx::BarType>(bar_type), param, n);
    for (const auto& bar : bars)
    {
      py::dict d;
      d["open"] = bar.open.toDouble();
      d["high"] = bar.high.toDouble();
      d["low"] = bar.low.toDouble();
      d["close"] = bar.close.toDouble();
      d["volume"] = bar.volume.toDouble();
      d["start_ns"] = bar.startTime.time_since_epoch().count();
      d["end_ns"] = bar.endTime.time_since_epoch().count();
      out.append(d);
    }
    return out;
  }

  size_t bar_ring_capacity() const
  {
    return _bridge ? _bridge->barRingCapacity() : _barRingCapacity.value_or(64);
  }

  void set_bar_ring_capacity(size_t n)
  {
    if (n > std::numeric_limits<uint32_t>::max())
    {
      throw lrvx::LrvxError("E_VAL_002", "set_bar_ring_capacity: capacity must be 0..4294967295, got " +
                                             std::to_string(n));
    }
    _barRingCapacity = std::max<size_t>(n, 1);
    if (_bridge)
    {
      _bridge->setBarRingCapacity(n);
    }
  }

 private:
  static void checkBarType(const char* method, int64_t bar_type)
  {
    if (bar_type < 0 || bar_type > static_cast<int64_t>(lrvx::BarType::BpsRange))
    {
      throw lrvx::LrvxError("E_VAL_002", std::string(method) + ": bar_type must be 0..6, got " +
                                             std::to_string(bar_type));
    }
  }

  std::vector<uint32_t> _symbols;
  std::vector<std::string> _symbolNames;
  lrvx::SymbolNames _names;
  // Shared with the runner, which may be gone first.
  lrvx::Leased<std::shared_ptr<BridgeStrategy>> _bridge;
  std::optional<size_t> _barRingCapacity;

  bool attached() const { return _bridge && _bridge.get()->attached(); }

  // What every emit calls through. The last error is cleared first, so
  // lrvx.last_error() read right after an emit is '' unless that emit left a
  // reason: a live runner refused a modify, or a pre-trade gate dropped the
  // signal.
  //
  // Refused during a backtest on another thread. That thread holds the symbol's
  // lock for as long as its handler runs, and the order would wait for the lock
  // holding the GIL, which the handler needs to finish.
  lrvx::Leased<std::shared_ptr<BridgeStrategy>>::Access emitting() const
  {
    if (_bridge.runsOnAnotherThread())
    {
      throw lrvx::LrvxError(
          "E_RUN_004",
          "The strategy's backtest is running on another thread. During a run, send orders "
          "from the strategy's own callbacks.");
    }
    lrvx::clearLastError();
    return _bridge.operator->();
  }

  void _buildSymbolMap()
  {
    if (!_bridge)
    {
      return;
    }
    _symbolNames.clear();
    _names.clear();
    const auto& reg = _bridge->registry();
    for (uint32_t id : _symbols)
    {
      auto [exchange, name] = reg.getSymbolName(id);
      _symbolNames.push_back(name);
      _names.add(id, exchange, name);
    }
  }

  // The strategy's first symbol when none is given.
  uint32_t _resolve(const std::optional<SymbolArg>& symbol) const
  {
    if (!symbol)
    {
      return _symbols.empty() ? 0 : _symbols[0];
    }
    if (const SymbolId* id = std::get_if<SymbolId>(&*symbol))
    {
      return *id;
    }
    return _names.idOf(std::get<std::string>(*symbol),
                       " with this strategy. Pass it in Strategy(symbols).");
  }
};

inline PyBarData toPyBar(const BarEvent& event, const std::string& symbolName)
{
  const Bar& bar = event.bar;
  PyBarData pb{};
  pb.symbol = event.symbol;
  pb.symbol_name = symbolName;
  pb.bar_type = static_cast<uint8_t>(event.barType);
  pb.bar_type_param = event.barTypeParam;
  pb.open = bar.open.toDouble();
  pb.high = bar.high.toDouble();
  pb.low = bar.low.toDouble();
  pb.close = bar.close.toDouble();
  pb.volume = bar.volume.toDouble();
  pb.buy_volume = bar.buyVolume.toDouble();
  pb.start_time_ns = bar.startTime.time_since_epoch().count();
  pb.end_time_ns = bar.endTime.time_since_epoch().count();
  pb.close_reason = static_cast<uint8_t>(bar.reason);
  return pb;
}

inline const char* marketPositionName(MarketPosition position)
{
  switch (position)
  {
    case MarketPosition::Best:
      return "best";
    case MarketPosition::BehindBest:
      return "behind_best";
    case MarketPosition::MidSpread:
      return "mid_spread";
    case MarketPosition::LevelEmpty:
      return "level_empty";
    case MarketPosition::Crossed:
      return "crossed";
    default:
      return "";
  }
}

inline PyOrderEventData toPyOrderEvent(const OrderEvent& event)
{
  const OrderTimestamps& at = event.timestamps;
  PyOrderEventData pe{};
  pe.order_id = event.order.id;
  pe.symbol_id = event.order.symbol;
  pe.side = event.order.side == Side::BUY ? "buy" : "sell";
  pe.order_type = orderTypeNameLower(static_cast<uint8_t>(event.order.type));
  pe.status = orderEventStatusName(static_cast<uint8_t>(event.status));
  pe.fill_qty = event.fillQty.toDouble();
  pe.fill_price = event.fillPrice.toDouble();
  pe.exchange_ts_ns = event.exchangeTsNs.raw();
  pe.reject_reason = event.rejectReason;
  pe.queue_ahead = event.queueAhead.toDouble();
  pe.queue_total = event.queueTotal.toDouble();
  pe.submitted_at_ns = at.submittedAtNs.raw();
  pe.accepted_at_ns = at.acceptedAtNs.raw();
  pe.first_fill_at_ns = at.firstFillAtNs.raw();
  pe.last_fill_at_ns = at.lastFillAtNs.raw();
  pe.canceled_at_ns = at.canceledAtNs.raw();
  pe.rejected_at_ns = at.rejectedAtNs.raw();
  pe.triggered_at_ns = at.triggeredAtNs.raw();
  pe.expired_at_ns = at.expiredAtNs.raw();
  pe.is_maker = event.isMaker;
  if (event.status == OrderEventStatus::PARTIALLY_FILLED || event.status == OrderEventStatus::FILLED)
  {
    pe.fill_role = event.isMaker ? "maker" : "taker";
  }
  pe.market_position = marketPositionName(event.marketPosition);
  pe.distance_to_best_ticks = event.distanceToBestTicks;
  return pe;
}

// ──────────────────────────────────────────────────────────────────────
// PyStrategyHost: the engine's callbacks, handed to a Python strategy.
// with_gil: true when they come from a thread of the engine, not of Python.
// ──────────────────────────────────────────────────────────────────────

struct PyStrategyHost final : public BridgeStrategy,
                              public std::enable_shared_from_this<PyStrategyHost>
{
  enum Handler : uint32_t
  {
    OnTrade,
    OnBookUpdate,
    OnTouch,
    OnBar,
    OnFill,
    OnOrderUpdate,
    OnQueuePositionChange,
    OnMarketPositionChange,
    OnStart,
    OnStop,
  };
  static constexpr std::array<const char*, 10> kHandlerNames{
      "Strategy.on_trade",
      "Strategy.on_book_update",
      "Strategy.on_touch",
      "Strategy.on_bar",
      "Strategy.on_fill",
      "Strategy.on_order_update",
      "Strategy.on_queue_position_change",
      "Strategy.on_market_position_change",
      "Strategy.on_start",
      "Strategy.on_stop",
  };

  std::atomic<PyStrategyBase*> strategy;
  // The Python object of `strategy`. Written and read holding the GIL.
  py::handle strategy_object;
  bool with_gil;
  // Between start() and stop(). Written and read holding the GIL.
  bool running{false};
  // replace_strategy is in the on_stop of the old strategy. Used by the thread
  // that swaps only.
  bool stopping_old{false};
  // One bit per Handler: looked up already, and found missing. An event whose
  // handler is missing never crosses into Python and never takes the GIL. The
  // lookup waits for the first event of its kind, so a handler that on_start
  // assigns is found.
  std::atomic<uint32_t> looked_up{0};
  std::atomic<uint32_t> missing{0};
  std::shared_ptr<lrvx::RunLease> lease;
  // Keeps the registry for as long as the strategy can ask for a name in it.
  py::object registry_object;
  lrvx::SwapQueue swap;
  std::tuple<lrvx::ReusableArgument<PySymbolCtx>, lrvx::ReusableArgument<PyTradeData>,
             lrvx::ReusableArgument<PyBarData>, lrvx::ReusableArgument<PyOrderEventData>>
      arguments;

  static py::handle objectOf(const PyStrategyBase* s)
  {
    return py::cast(s, py::return_value_policy::reference);
  }

  static PyObject* handlerName(Handler handler)
  {
    static const auto names = []
    {
      std::array<PyObject*, kHandlerNames.size()> interned{};
      for (size_t i = 0; i < interned.size(); ++i)
      {
        interned[i] = PyUnicode_InternFromString(kHandlerNames[i] + std::strlen("Strategy."));
      }
      return interned;
    }();
    return names[handler];
  }

  // Calls the handler for one event. A handler that sends an order is called
  // from inside that call when the engine answers the order at once.
  template <typename... Args>
  void call(Handler handler, Args... args)
  {
    const auto self = py::reinterpret_borrow<py::object>(strategy_object);
    lrvx::callMethod(self.ptr(), handlerName(handler),
                     typename lrvx::ReusableArgument<Args>::Use(
                         std::get<lrvx::ReusableArgument<Args>>(arguments), std::move(args))...);
  }

  // Every callback goes through here. The engine is in the middle of
  // delivering an event, so a Python exception must not unwind past this
  // frame: on a thread of the engine it would end the process. It is contained
  // and its text goes to the engine log; callback_guard.h has the policy.
  template <typename Fn>
  void dispatch(Handler handler, Fn&& fn)
  {
    if (isMissing(handler))
    {
      return;
    }
    withGil([&]
            { callHandler(handler, fn); });
  }

  template <typename Fn>
  void withGil(Fn&& fn)
  {
    if (with_gil || (lease && lease->released()))
    {
      const lrvx::PythonCall call;
      fn();
    }
    else
    {
      fn();
    }
  }

  template <typename Fn>
  void callHandler(Handler handler, Fn&& fn)
  {
    lookUp(handler);
    lrvx::guardCallback(fn, kHandlerNames[handler]);
  }

  // The lock of the symbol, which its handlers run under. The thread that
  // feeds a synchronous runner holds the GIL, and a handler on another thread
  // may have the lock and wait for the GIL, so this one never waits for the
  // lock holding it.
  auto enter(SymbolId symbol)
  {
    auto& lock = lockFor(symbol);
    std::unique_lock held(lock, std::try_to_lock);
    while (!held)
    {
      std::optional<py::gil_scoped_release> nogil;
      if (PyGILState_Check() != 0)
      {
        nogil.emplace();
      }
      {
        const std::lock_guard freed(lock);
      }
      nogil.reset();
      static_cast<void>(held.try_lock());
    }
    return held;
  }

  // dispatch() for market data, which waits while the strategy is replaced.
  // `arguments` makes the handler's arguments, as they are when the event
  // comes.
  template <typename Make>
  void dispatchMarketData(Handler handler, SymbolId symbol, Make&& arguments)
  {
    if (isMissing(handler))
    {
      return;
    }
    withGil(
        [&]
        {
          if (!swap.keep([&]
                         { return later(handler, symbol, arguments()); }))
          {
            callHandler(handler, [&]
                        { std::apply([&](auto&&... args)
                                     { call(handler, std::move(args)...); },
                                     arguments()); });
          }
        });
  }

  template <typename... Args>
  lrvx::SwapQueue::Call later(Handler handler, SymbolId symbol, std::tuple<Args...> arguments)
  {
    return [this, handler, symbol, arguments = std::move(arguments)]
    {
      // As on a thread that feeds the runner: with the GIL for the synchronous
      // one, without it for the threaded one.
      std::optional<py::gil_scoped_acquire> gil;
      if (!with_gil)
      {
        gil.emplace();
      }
      const auto held = enter(symbol);
      dispatchMarketData(handler, symbol, [&]
                         { return arguments; });
    };
  }

  void forgetHandlers()
  {
    looked_up.store(0, std::memory_order_release);
    missing.store(0, std::memory_order_release);
  }

  bool isMissing(Handler handler) const
  {
    return ((missing.load(std::memory_order_acquire) >> handler) & 1U) != 0;
  }

  // Called holding the GIL.
  void lookUp(Handler handler)
  {
    const uint32_t bit = 1U << handler;
    if ((looked_up.load(std::memory_order_acquire) & bit) != 0)
    {
      return;
    }
    PyStrategyBase* s = strategy.load(std::memory_order_acquire);
    const py::object found =
        py::getattr(strategy_object, handlerName(handler), py::none());
    // Reading an attribute can run Python code, and that can replace the strategy.
    // Nothing is remembered during a swap: the new strategy is ready once its
    // on_start is over.
    if (strategy.load(std::memory_order_acquire) != s || swap.swapping())
    {
      return;
    }
    if (lrvx::isOfBaseClass(found, strategy_object.ptr()))
    {
      missing.fetch_or(bit, std::memory_order_acq_rel);
    }
    looked_up.fetch_or(bit, std::memory_order_acq_rel);
  }

  // on_start or on_stop of `s`. One that starts or stops the runner itself is
  // not entered again for that. Called holding the GIL.
  void startOrStop(PyStrategyBase& s, Handler handler)
  {
    dispatch(handler,
             [&]
             {
               const auto self = py::reinterpret_borrow<py::object>(objectOf(&s));
               std::thread::id& inside = handler == OnStart ? s._starting : s._stopping;
               if (inside == std::this_thread::get_id())
               {
                 return;
               }
               inside = std::this_thread::get_id();
               struct Leave
               {
                 std::thread::id& inside;
                 ~Leave() { inside = {}; }
               } const leave{inside};
               lrvx::callMethod(self.ptr(), handlerName(handler));
             });
  }

  // on_stop of the old strategy, on_start of the new one, and from the one to
  // the other no market data for either (swap_queue.h). Subscriptions, orders
  // and the state the engine keeps for the strategy stay as they are, and the
  // events of orders are delivered throughout. Outside a run neither is called:
  // the old strategy is not running, and start() is what starts the new one.
  void replace_strategy(PyStrategyBase* new_strat)
  {
    refuseOtherSymbols(new_strat->symbols());
    if (!swap.begin())
    {
      throw LrvxError("E_VAL_002",
                      "replace_strategy: another thread is replacing this strategy already");
    }
    struct End
    {
      SwapQueue& swap;
      ~End() { swap.end(); }
    } const end{swap};
    if (stopping_old)
    {
      // Two strategies for one slot, and the outer call has the last word.
      throw LrvxError("E_VAL_002",
                      "replace_strategy: called from the on_stop of a strategy that is being "
                      "replaced already");
    }
    forgetHandlers();
    if (running)
    {
      stopping_old = true;
      startOrStop(*strategy.load(std::memory_order_acquire), OnStop);
      stopping_old = false;
    }
    new_strat->_initBridge(shared_from_this(), lease);
    strategy.store(new_strat, std::memory_order_release);
    strategy_object = objectOf(new_strat);
    if (running)
    {
      startOrStop(*new_strat, OnStart);
    }
  }

  // The slot hears the symbols it was made with, whatever strategy sits in it.
  void refuseOtherSymbols(const std::vector<SymbolId>& asked) const
  {
    const std::set<SymbolId> heard(symbols().begin(), symbols().end());
    const std::set<SymbolId> wanted(asked.begin(), asked.end());
    if (wanted == heard)
    {
      return;
    }
    const auto names = [this](const std::set<SymbolId>& ids)
    {
      std::string out;
      for (const SymbolId id : ids)
      {
        const auto info = registry().getSymbolInfo(id);
        out += (out.empty() ? "" : ", ") +
               (info ? info->exchange + ":" + info->symbol : std::to_string(id));
      }
      return "[" + out + "]";
    };
    throw LrvxError("E_VAL_002", "replace_strategy: the new strategy has the symbols " +
                                     names(wanted) + ", and the one it replaces " + names(heard) +
                                     ". They have to be the same");
  }

  PyStrategyHost(PyStrategyBase* strat, SymbolRegistry* reg,
                 uint32_t id, bool with_gil_, std::shared_ptr<lrvx::RunLease> lease_ = nullptr)
      : BridgeStrategy(static_cast<SubscriberId>(id), strat->symbols(), *reg),
        strategy(strat),
        strategy_object(objectOf(strat)),
        with_gil(with_gil_),
        lease(std::move(lease_)),
        registry_object(py::cast(reg, py::return_value_policy::reference))
  {
  }

  // Ends the hold of a runner on a strategy (HostPtr).
  struct LetGo
  {
    std::shared_ptr<PyStrategyHost> host;

    void operator()(PyStrategyHost* /*host*/) const { host->letGo(); }
  };

  // Waits for a swap on another thread, and drops the market data it kept.
  void finishSwap()
  {
    while (swap.finish())
    {
    }
  }

  void start() override
  {
    BridgeStrategy::start();
    withGil(
        [this]
        {
          running = true;
          startOrStop(*strategy.load(std::memory_order_acquire), OnStart);
        });
  }

  // on_stop is the last callback of a run, so a swap that another thread is in
  // the middle of comes first, and one that comes later finds nothing running.
  void stop() override
  {
    withGil(
        [this]
        {
          finishSwap();
          running = false;
          startOrStop(*strategy.load(std::memory_order_acquire), OnStop);
        });
  }

  void onTrade(const TradeEvent& event) override
  {
    swap.awaitDelivery();
    const auto held = enter(event.trade.symbol);
    BridgeStrategy::onTrade(event);
  }

  void onBookUpdate(const BookUpdateEvent& event) override
  {
    swap.awaitDelivery();
    const auto held = enter(event.update.symbol);
    BridgeStrategy::onBookUpdate(event);
  }

  void onBar(const BarEvent& event) override
  {
    swap.awaitDelivery();
    const auto held = enter(event.symbol);
    BridgeStrategy::onBar(event);
  }

  void onOrderEvent(const OrderEvent& event) override
  {
    const auto held = enter(event.order.symbol);
    BridgeStrategy::onOrderEvent(event);
  }

  void onPositionSet(SymbolId symbol, std::optional<Price> entry) override
  {
    const auto held = enter(symbol);
    BridgeStrategy::onPositionSet(symbol, entry);
  }

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& event) override
  {
    dispatchMarketData(OnTrade, c.symbolId, [&]
                       { return std::tuple(toPySymbolCtx(c), toPyTrade(event, c.symbolName)); });
  }

  void onSymbolBook(SymbolContext& c, const BookUpdateEvent& /*event*/) override
  {
    dispatchMarketData(OnBookUpdate, c.symbolId, [&]
                       { return std::tuple(toPySymbolCtx(c)); });
  }

  void onSymbolTouch(SymbolContext& c, const BookUpdateEvent& /*event*/) override
  {
    dispatchMarketData(OnTouch, c.symbolId, [&]
                       { return std::tuple(toPySymbolCtx(c)); });
  }

  void onSymbolBar(SymbolContext& c, const BarEvent& event) override
  {
    dispatchMarketData(OnBar, c.symbolId, [&]
                       { return std::tuple(toPySymbolCtx(c), toPyBar(event, c.symbolName)); });
  }

  void onSymbolFill(SymbolContext& c, const OrderEvent& event) override
  {
    onOrder(OnFill, c, event);
  }

  void onSymbolOrderUpdate(SymbolContext& c, const OrderEvent& event) override
  {
    onOrder(OnOrderUpdate, c, event);
  }

  void onSymbolQueuePositionChange(SymbolContext& c, const OrderEvent& event) override
  {
    onOrder(OnQueuePositionChange, c, event);
  }

  void onSymbolMarketPositionChange(SymbolContext& c, const OrderEvent& event) override
  {
    onOrder(OnMarketPositionChange, c, event);
  }

 private:
  void onOrder(Handler handler, const SymbolContext& c, const OrderEvent& event)
  {
    dispatch(handler, [&]
             { call(handler, toPySymbolCtx(c), toPyOrderEvent(event)); });
  }
};

// A runner's hold on a strategy. The strategy holds the host as well, so what
// it reads there outlives the runner. Let go of holding the GIL.
using HostPtr = std::unique_ptr<PyStrategyHost, PyStrategyHost::LetGo>;

inline HostPtr attach(PyStrategyBase* strat, SymbolRegistry* reg, uint32_t id, bool with_gil,
                      std::shared_ptr<lrvx::RunLease> lease = nullptr)
{
  auto host = std::make_shared<PyStrategyHost>(strat, reg, id, with_gil, lease);
  strat->_initBridge(host, std::move(lease));
  PyStrategyHost* const p = host.get();
  return HostPtr(p, {std::move(host)});
}

// ──────────────────────────────────────────────────────────────────────
// PyRunner: lrvx::Runner, or lrvx::LiveEngine with threaded=True.
//
// The synchronous runner calls the strategies and on_signal on the thread
// that feeds it, before the call returns. The threaded one queues the event;
// its strategies and on_signal run on the threads of the engine and take the
// GIL there.
// ──────────────────────────────────────────────────────────────────────

class PyRunner
{
 public:
  PyRunner(SymbolRegistry* reg, py::object on_signal, bool threaded)
      : _reg(reg), _on_signal(std::move(on_signal))
  {
    if (threaded)
    {
      _live = std::make_unique<LiveEngine>();
    }
    else
    {
      _sync = std::make_unique<Runner>(onSignal());
    }
    signals().setRefusalHandler([](const SignalRefusal& refusal)
                                { noteDroppedSignal(refusal.token, refusal.reason); });
  }

  // The thread that delivers after a swap may be in a handler, which can send
  // an order, so it finishes while the engine is there. The threads of the
  // engine need the GIL to finish.
  ~PyRunner()
  {
    for (const HostPtr& host : _hosts)
    {
      host->finishSwap();
    }
    const py::gil_scoped_release nogil;
    _live.reset();
  }

  const SymbolRegistry& registry() const { return *_reg; }

  void add_strategy(PyStrategyBase* strat)
  {
    const auto id = static_cast<uint32_t>(_hosts.size()) + 1;
    HostPtr host = attach(strat, _reg, id, _live != nullptr);
    try
    {
      if (_live)
      {
        _live->addStrategy(*host, onSignal());
      }
      else
      {
        _sync->addStrategy(*host);
      }
    }
    catch (const std::exception& e)
    {
      throw LrvxError("E_VAL_002", std::string(_live ? "LiveEngine" : "Runner") +
                                       ".add_strategy: " + e.what());
    }
    host->sharePositionManager(liveHost().positionsOf(*host));
    _hosts.push_back(std::move(host));
  }

  void replace_strategy(uint32_t index, PyStrategyBase* new_strat)
  {
    if (index >= _hosts.size())
    {
      throw LrvxError("E_VAL_002", "replace_strategy: index out of range");
    }
    _hosts[index]->replace_strategy(new_strat);
  }

  void start()
  {
    try
    {
      if (_live)
      {
        // stop() of another thread may leave it to this call to end the
        // threads, which take the GIL for their last callbacks.
        const py::gil_scoped_release nogil;
        _live->start();
      }
      else
      {
        _sync->start();
      }
    }
    catch (const std::logic_error& e)
    {
      throw LrvxError("E_VAL_002", std::string("Runner.start: ") + e.what());
    }
  }

  void stop()
  {
    if (_live)
    {
      const py::gil_scoped_release nogil;
      _live->stop();
    }
    else
    {
      _sync->stop();
    }
  }

  void set_pnl_tracker(std::shared_ptr<PyPnLTracker> hook)
  {
    signals().setPnLTracker(cxx_adapters::observerOf(std::move(hook), "on_signal",
                                                     "PnLTracker.on_signal"));
  }

  void set_storage_sink(std::shared_ptr<PyStorageSink> hook)
  {
    signals().setStorageSink(
        cxx_adapters::observerOf(std::move(hook), "store", "StorageSink.store"));
  }

  void set_risk_manager(std::shared_ptr<PyRiskManager> hook)
  {
    signals().setRiskManager(
        cxx_adapters::gateOf(std::move(hook), "allow", "RiskManager.allow"));
  }

  void set_kill_switch(std::shared_ptr<PyKillSwitch> hook)
  {
    signals().setKillSwitch(
        cxx_adapters::gateOf(std::move(hook), "check", "KillSwitch.check"));
  }

  void set_order_validator(std::shared_ptr<PyOrderValidator> hook)
  {
    signals().setOrderValidator(cxx_adapters::gateOf(
        std::move(hook), "validate", "OrderValidator.validate"));
  }

  // The core knows a part by its adapter, and every call here would make a new
  // one. So a part that is attached already is recognised here.
  void set_executor(std::shared_ptr<PyExecutor> hook)
  {
    if (hook != nullptr && hook == _executor)
    {
      return;
    }
    signals().setExecutor(hook ? std::make_shared<cxx_adapters::PyExecutorCxxAdapter>(hook)
                               : nullptr);
    _executor = std::move(hook);
  }

  void set_market_data_recorder(std::shared_ptr<PyMarketDataRecorderHook> hook)
  {
    attachRecorder<cxx_adapters::PyMarketDataRecorderCxxAdapter>(std::move(hook), *_reg);
  }

  // The built-in `.lrvx` recorder, in the slot the Python hook uses.
  void set_market_data_recorder(std::shared_ptr<PyBinaryLogRecorderHook> hook)
  {
    attachRecorder<PyBinaryLogRecorderAdapter>(std::move(hook));
  }

  void order_closed(uint64_t order_id) { liveHost().orderClosed(order_id); }

  // The position `strat` holds before any fill is reported to this runner.
  void seed_position(PyStrategyBase* strat, uint32_t symbol, double position,
                     double avg_entry_price)
  {
    requireFinite("Runner.seed_position", {{"position", position},
                                           {"avg_entry_price", avg_entry_price}});
    const IStrategy& host = hostOf(strat, "seed_position");
    try
    {
      liveHost().seedPosition(host, symbol, Quantity::fromDouble(position),
                              Price::fromDouble(avg_entry_price));
    }
    catch (const std::invalid_argument& e)
    {
      throw py::value_error(std::string("Runner.seed_position: ") + e.what());
    }
  }

  // The position `strat` has after fills that were not reported to this runner.
  void correct_position(PyStrategyBase* strat, uint32_t symbol, double position,
                        double avg_entry_price)
  {
    requireFinite("Runner.correct_position", {{"position", position},
                                              {"avg_entry_price", avg_entry_price}});
    liveHost().correctPosition(hostOf(strat, "correct_position"), symbol,
                               Quantity::fromDouble(position),
                               Price::fromDouble(avg_entry_price));
  }

  // A synchronous runner has delivered everything by the time a call returns.
  void drain()
  {
    const py::gil_scoped_release nogil;
    do
    {
      if (_live)
      {
        _live->drain();
      }
    } while (std::ranges::any_of(_hosts, [](const auto& host)
                                 { return host->swap.awaitSwap(); }));
  }

  void attach_trace_recorder(run::TraceRecorder* recorder)
  {
    // Python owns it and keeps it alive as long as this runner.
    signals().setTraceRecorder({recorder, [](run::TraceRecorder*) {}});
  }

  void set_trace_feed_ts_ns(int64_t ts_ns) { signals().setTraceFeedTsNs(ts_ns); }

  void trace_order_event(run::OrderEventView event)
  {
    if (const auto recorder = signals().traceRecorder())
    {
      event.run_ts_ns = wallClockNs();
      event.feed_ts_ns = signals().traceFeedTsNs();
      recorder->writeOrderEvent(event);
    }
  }

  void trace_fill(run::FillView fill)
  {
    if (const auto recorder = signals().traceRecorder())
    {
      fill.run_ts_ns = wallClockNs();
      fill.feed_ts_ns = signals().traceFeedTsNs();
      recorder->writeFill(fill);
    }
  }

  // Replays a `.lrvx` tape into this runner with `sim` standing in for the
  // venue. The loop is BacktestRunner's own tape loop (run / processEvent),
  // pointed at `sim` in place of its built-in executor: each trade, book
  // snapshot, book delta and top-of-book frame moves the simulator's clock
  // and reaches the simulator first, then this runner's strategies, in the
  // tape's time order. So an order resting in `sim` fills from the books as
  // it would in a backtest of the same tape, not from trades alone.
  py::dict replay_tape(const std::string& path, PySimulatedExecutor& sim,
                       std::optional<uint32_t> tape_symbol, std::optional<uint32_t> symbol,
                       py::object lock, py::object after_event, py::object on_start)
  {
    namespace fs = std::filesystem;
    if (!fs::is_directory(fs::path(path)))
    {
      throw py::value_error("Runner.replay_tape: not a directory: " + path);
    }
    if (symbol.has_value() != tape_symbol.has_value())
    {
      throw py::value_error(
          "Runner.replay_tape: tape_symbol_id and symbol go together: the tape's id and the "
          "registered id its events are delivered under");
    }
    replay::ReaderFilter filter;
    if (tape_symbol)
    {
      filter.symbols.insert(*tape_symbol);
    }
    auto inner = replay::createMultiSegmentReader(fs::path(path), filter);
    if (!inner)
    {
      throw std::runtime_error("Runner.replay_tape: cannot open `.lrvx` directory: " + path);
    }

    // Holds `lock` (anything with acquire / release) while the simulator is
    // shown an event, so that whoever else submits to it under the same lock
    // never does so mid-event.
    struct Held
    {
      py::object lock;
      bool held{false};
      void acquire()
      {
        if (!lock.is_none() && !held)
        {
          lock.attr("acquire")();
          held = true;
        }
      }
      void release()
      {
        if (held)
        {
          held = false;
          lock.attr("release")();
        }
      }
    } held{std::move(lock)};

    // The tape's events with the chosen symbol's id rewritten to the
    // registered one.
    struct Remapped final : replay::IMultiSegmentReader
    {
      replay::IMultiSegmentReader& inner;
      std::optional<uint32_t> to;
      Held& held;
      py::object& afterEvent;
      py::object& onStart;
      PyRunner& runner;
      bool started{false};

      Remapped(replay::IMultiSegmentReader& r, std::optional<uint32_t> id, Held& h,
               py::object& after, py::object& start, PyRunner& owner)
          : inner(r), to(id), held(h), afterEvent(after), onStart(start), runner(owner)
      {
      }

      // The driver asks for the events once it has reset the simulator.
      void begin()
      {
        if (!started && !onStart.is_none())
        {
          started = true;
          onStart();
        }
      }

      bool one(const replay::ReplayEvent& event, const EventCallback& callback)
      {
        held.acquire();
        bool more = true;
        try
        {
          if (to)
          {
            replay::ReplayEvent copy = event;
            copy.trade.symbol_id = *to;
            copy.book_header.symbol_id = *to;
            copy.option_quote.symbol_id = *to;
            copy.pool_state_header.symbol_id = *to;
            more = callback(copy);
          }
          else
          {
            more = callback(event);
          }
        }
        catch (...)
        {
          held.release();
          throw;
        }
        held.release();
        // The barrier of a threaded runner: its strategies have been handed
        // this event, and have sent whatever orders it made them send,
        // before the hook runs; and they have heard whatever the hook
        // reported before the simulator is shown the next event. Without it
        // an order met the tape wherever the strategy thread happened to be.
        runner.drain();
        if (!afterEvent.is_none())
        {
          afterEvent();
          runner.drain();
        }
        return more;
      }
      uint64_t forEach(EventCallback callback) override
      {
        begin();
        return inner.forEach([&](const replay::ReplayEvent& e)
                             { return one(e, callback); });
      }
      uint64_t forEachFrom(int64_t start, EventCallback callback) override
      {
        begin();
        return inner.forEachFrom(start, [&](const replay::ReplayEvent& e)
                                 { return one(e, callback); });
      }
      const std::vector<replay::SegmentInfo>& segments() const override
      {
        return inner.segments();
      }
      uint64_t totalEvents() const override { return inner.totalEvents(); }
    } reader{*inner, symbol, held, after_event, on_start, *this};

    // The runner's side of the loop: what a backtest hands its strategy goes
    // to this runner instead. The simulator has seen the event by now, so
    // the lock is given back before a strategy can submit under it.
    struct Feed final : IMarketDataSubscriber
    {
      PyRunner& runner;
      Held& held;
      uint64_t trades{0};
      uint64_t books{0};
      uint64_t deltas{0};

      Feed(PyRunner& r, Held& h) : runner(r), held(h) {}
      SubscriberId id() const override { return 0xFEFEFEFDu; }

      void onTrade(const TradeEvent& ev) override
      {
        held.release();
        ++trades;
        runner.on_trade(ev);
      }
      void onBookUpdate(const BookUpdateEvent& ev) override
      {
        held.release();
        if (ev.update.type == BookUpdateType::DELTA)
        {
          // A live runner takes whole books and tops; the simulator has
          // applied the delta, the strategies do not see it.
          ++deltas;
          return;
        }
        ++books;
        runner.on_book(ev);
      }
    } feed{*this, held};

    SimulatedExecutor& executor = sim.executor();
    BacktestRunner driver{BacktestConfig{}};
    driver.setSymbolRegistry(executor.symbolRegistry());
    driver.setSimulatedExecutor(&executor, &sim.clock());
    driver.addMarketDataSubscriber(&feed);
    // The driver's order-event callback sits in the simulator until here.
    struct Detach
    {
      SimulatedExecutor& executor;
      Held& held;
      ~Detach()
      {
        executor.setOrderEventCallback({});
        try
        {
          held.release();
        }
        catch (...)
        {
        }
      }
    } detach{executor, held};

    driver.run(reader);

    const BacktestState state = driver.state();
    py::dict out;
    out["events"] = state.eventCount;
    out["trades"] = feed.trades;
    out["books"] = feed.books;
    out["book_deltas_not_delivered"] = feed.deltas;
    out["skipped_option_quotes"] = state.optionQuoteCount;
    out["skipped_pool_states"] = state.poolStateCount;
    return out;
  }

  // One order event a venue reported, in the words a strategy's on_fill and
  // on_order_update read them back in.
  void on_order_event(uint64_t order_id, uint32_t symbol, const std::string& side,
                      const std::string& status, const std::string& order_type, double fill_qty,
                      double fill_price, int64_t ts_ns, const std::string& reject_reason,
                      bool is_maker, double base_fee)
  {
    requireFinite("Runner.on_order_event",
                  {{"fill_qty", fill_qty}, {"fill_price", fill_price}, {"base_fee", base_fee}});
    OrderEvent event;
    event.order.id = order_id;
    event.order.symbol = symbol;
    event.order.side = parseSide(side);
    uint8_t code = 0;
    if (!orderTypeCodeFromName(order_type, &code))
    {
      throw py::value_error("Runner.on_order_event: " + unknownOrderTypeMessage(order_type));
    }
    event.order.type = static_cast<OrderType>(code);
    if (!orderEventStatusCodeFromName(status, &code))
    {
      throw py::value_error("Runner.on_order_event: " + unknownOrderEventStatusMessage(status));
    }
    event.status = static_cast<OrderEventStatus>(code);
    event.fillQty = Quantity::fromDouble(fill_qty);
    event.fillPrice = Price::fromDouble(fill_price);
    event.exchangeTsNs = UnixNanos{ts_ns};
    event.rejectReason = reject_reason;
    event.isMaker = is_maker;
    event.baseFee = Quantity::fromDouble(base_fee);
    if (event.status == OrderEventStatus::FILLED ||
        event.status == OrderEventStatus::PARTIALLY_FILLED)
    {
      event.timestamps.lastFillAtNs = UnixNanos{ts_ns};
    }
    else if (base_fee != 0.0)
    {
      throw py::value_error("Runner.on_order_event: base_fee is the fee of a fill, and " + status +
                            " is none");
    }
    try
    {
      if (_live)
      {
        const py::gil_scoped_release nogil;
        _live->reportOrderEvent(event);
      }
      else
      {
        _sync->onOrderEvent(event);
      }
    }
    catch (const std::exception& e)
    {
      throw std::runtime_error(std::string("Runner.on_order_event: ") + e.what());
    }
  }

  // The threaded runner is fed without the GIL, as it is stopped. Publishing
  // waits for the consumer once the ring is full (event_bus.h), and the
  // consumer needs the GIL to finish the Python callback that would drain it.
  // Nothing published is a Python object.
  void on_trade(const TradeEvent& event)
  {
    if (_live)
    {
      const py::gil_scoped_release nogil;
      _live->publishTrade(event);
    }
    else
    {
      _sync->onTrade(event);
    }
  }

  void on_trade(uint32_t symbol, double price, double qty, bool is_buy, int64_t ts_ns)
  {
    requireFinite("Runner.on_trade", {{"price", price}, {"qty", qty}});
    TradeEvent event;
    event.trade.symbol = symbol;
    event.trade.price = Price::fromDouble(price);
    event.trade.quantity = Quantity::fromDouble(qty);
    event.trade.isBuy = is_buy;
    event.trade.exchangeTsNs = UnixNanos{ts_ns};
    on_trade(event);
  }

  void on_book_snapshot(uint32_t symbol, const std::vector<double>& bid_prices,
                        const std::vector<double>& bid_qtys,
                        const std::vector<double>& ask_prices,
                        const std::vector<double>& ask_qtys, int64_t ts_ns)
  {
    requireSameLength("bid", bid_prices, bid_qtys);
    requireSameLength("ask", ask_prices, ask_qtys);
    requireFiniteRows("Runner.on_book_snapshot", bid_prices.size(),
                      {{"bid_prices", bid_prices.data()}, {"bid_qtys", bid_qtys.data()}});
    requireFiniteRows("Runner.on_book_snapshot", ask_prices.size(),
                      {{"ask_prices", ask_prices.data()}, {"ask_qtys", ask_qtys.data()}});
    onBook([&](BookUpdate& book)
           {
      book.symbol = symbol;
      book.type = BookUpdateType::SNAPSHOT;
      book.exchangeTsNs = UnixNanos{ts_ns};
      fillSide(book.bids, bid_prices, bid_qtys);
      fillSide(book.asks, ask_prices, ask_qtys); });
  }

  // Touch only: the depth book is not touched, on_touch fires.
  void on_book_top(uint32_t symbol, const std::optional<std::pair<double, double>>& bid,
                   const std::optional<std::pair<double, double>>& ask, int64_t ts_ns)
  {
    requireFiniteTouch("Runner.on_book_top", bid, ask);
    onBook([&](BookUpdate& book)
           {
      book.symbol = symbol;
      book.type = BookUpdateType::TOP_OF_BOOK;
      book.exchangeTsNs = UnixNanos{ts_ns};
      if (bid)
      {
        book.bids.push_back(level(bid->first, bid->second));
      }
      if (ask)
      {
        book.asks.push_back(level(ask->first, ask->second));
      } });
  }

  // A copy of `event`, for a book that belongs to somebody else.
  void on_book(const BookUpdateEvent& event)
  {
    if (_live)
    {
      onBook([&](BookUpdate& book)
             { book = event.update; });
    }
    else
    {
      _sync->onBookUpdate(event);
    }
  }

  void on_bar(uint32_t symbol, double open, double high, double low, double close, double volume,
              double buy_volume, int64_t start_time_ns, int64_t end_time_ns, uint8_t bar_type,
              uint64_t bar_type_param, uint8_t close_reason)
  {
    requireFinite("Runner.on_bar", {{"open", open},
                                    {"high", high},
                                    {"low", low},
                                    {"close", close},
                                    {"volume", volume},
                                    {"buy_volume", buy_volume}});
    BarEvent event;
    event.symbol = symbol;
    event.barType = static_cast<BarType>(bar_type);
    event.barTypeParam = bar_type_param;
    event.bar.open = Price::fromDouble(open);
    event.bar.high = Price::fromDouble(high);
    event.bar.low = Price::fromDouble(low);
    event.bar.close = Price::fromDouble(close);
    event.bar.volume = Volume::fromDouble(volume);
    event.bar.buyVolume = Volume::fromDouble(buy_volume);
    event.bar.startTime = TimePoint{std::chrono::nanoseconds{start_time_ns}};
    event.bar.endTime = TimePoint{std::chrono::nanoseconds{end_time_ns}};
    event.bar.reason = static_cast<BarCloseReason>(close_reason);
    if (_live)
    {
      const py::gil_scoped_release nogil;
      _live->publishBar(event);
    }
    else
    {
      _sync->onBar(event);
    }
  }

 private:
  // Throws ValueError for a strategy that `method` of this runner cannot serve.
  const IStrategy& hostOf(const PyStrategyBase* strat, const char* method) const
  {
    const auto host = std::find_if(_hosts.begin(), _hosts.end(),
                                   [strat](const auto& h)
                                   { return h->strategy.load(std::memory_order_acquire) == strat; });
    if (host == _hosts.end())
    {
      throw py::value_error(std::string("Runner.") + method +
                            ": the strategy is not attached to this runner");
    }
    return **host;
  }

  LiveHost& liveHost() { return _live ? static_cast<LiveHost&>(*_live) : *_sync; }
  SignalPath& signals() { return liveHost().signals(); }

  // on_signal only watches: what it raises goes to the log, and the order on
  // to the executor. Empty when Python gave None.
  SignalPath::Observer onSignal()
  {
    if (_on_signal.is_none())
    {
      return {};
    }
    const auto show = [this](const Signal& signal)
    { _on_signal(pySignalFromCxx(signal)); };
    if (_live)
    {
      return [show](const Signal& signal)
      { invokeUnderGil([&]
                       { show(signal); },
                       "on_signal"); };
    }
    return [show](const Signal& signal)
    { guardCallback([&]
                    { show(signal); },
                    "on_signal"); };
  }

  template <typename Adapter, typename Hook, typename... Args>
  void attachRecorder(std::shared_ptr<Hook> hook, const Args&... args)
  {
    if (hook != nullptr && hook == _recorder)
    {
      return;
    }
    liveHost().setMarketDataRecorder(hook ? std::make_shared<Adapter>(hook, args...) : nullptr);
    _recorder = std::move(hook);
  }

  static void requireSameLength(const char* side, const std::vector<double>& prices,
                                const std::vector<double>& qtys)
  {
    if (prices.size() != qtys.size())
    {
      throw py::value_error(std::string("Runner.on_book_snapshot: ") + side + "_prices has " +
                            std::to_string(prices.size()) + " levels and " + side + "_qtys " +
                            std::to_string(qtys.size()));
    }
  }

  static lrvx::BookLevel level(double price, double qty)
  {
    return {Price::fromDouble(price), Quantity::fromDouble(qty)};
  }

  static void fillSide(std::pmr::vector<lrvx::BookLevel>& side, const std::vector<double>& prices,
                       const std::vector<double>& qtys)
  {
    side.reserve(prices.size());
    for (size_t i = 0; i < prices.size(); ++i)
    {
      side.push_back(level(prices[i], qtys[i]));
    }
  }

  // Has `fill` write a book and hands it to the strategies. A threaded runner
  // whose books are all still on the bus drops it.
  template <typename Fill>
  void onBook(Fill&& fill)
  {
    if (!_live)
    {
      BookUpdateEvent event(&_bookMemory);
      fill(event.update);
      _sync->onBookUpdate(event);
      return;
    }
    const py::gil_scoped_release nogil;
    if (auto event = _live->acquireBook())
    {
      fill((*event)->update);
      _live->publishBook(std::move(*event));
    }
  }

  static int64_t wallClockNs()
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  SymbolRegistry* _reg;
  py::object _on_signal;
  std::shared_ptr<PyExecutor> _executor;
  std::shared_ptr<void> _recorder;
  std::pmr::unsynchronized_pool_resource _bookMemory;
  // Outlive the engine, which calls them until it is gone.
  std::vector<HostPtr> _hosts;
  std::unique_ptr<Runner> _sync;
  std::unique_ptr<LiveEngine> _live;
};

// ──────────────────────────────────────────────────────────────────────
// OhlcvBacktestReader — feeds OHLCV bars into BacktestRunner as trades.
// ──────────────────────────────────────────────────────────────────────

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
    for (const auto& bar : _bars)
    {
      if (!cb(makeEvent(bar)))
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
    for (const auto& bar : _bars)
    {
      if (bar.ts_ns < start_ns)
      {
        continue;
      }
      if (!cb(makeEvent(bar)))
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
  static replay::ReplayEvent makeEvent(const Bar& bar)
  {
    replay::ReplayEvent ev{};
    ev.type = replay::EventType::Trade;
    ev.timestamp_ns = bar.ts_ns;
    ev.trade.exchange_ts_ns = bar.ts_ns;
    ev.trade.price_raw = bar.price_raw;
    ev.trade.qty_raw = Quantity::fromDouble(1.0).raw();  // synthetic qty
    ev.trade.symbol_id = bar.symbol_id;
    ev.trade.side = 0;  // buy, in the tape's encoding
    return ev;
  }

  std::vector<Bar> _bars;
  std::vector<replay::SegmentInfo> _segs;
};

// ──────────────────────────────────────────────────────────────────────
// PyBacktestRunner — same Strategy class as StrategyRunner / LiveEngine,
// but replays historical OHLCV data through it and returns stats.
// ──────────────────────────────────────────────────────────────────────

// slippage_model as the Python keyword spells it.
inline lrvx::SlippageModel pySlippageModel(const std::string& name)
{
  if (const auto m = lrvx::slippageModelFromName(name))
  {
    return *m;
  }
  throw lrvx::LrvxError("E_VAL_002", "BacktestRunner: slippage_model must be one of " +
                                         lrvx::slippageModelNameList() + "; got '" + name +
                                         "'");
}

// strategy_time as the Python keyword spells it.
inline lrvx::StrategyTime pyStrategyTime(const std::string& name)
{
  if (name == "exchange")
  {
    return lrvx::StrategyTime::Exchange;
  }
  if (name == "receive")
  {
    return lrvx::StrategyTime::Receive;
  }
  throw lrvx::LrvxError("E_VAL_002",
                        "BacktestRunner: strategy_time must be 'exchange' or 'receive'; got '" +
                            name + "'");
}

// The `latency` keyword: one model for every exchange, or a dict with a model for
// each.
struct PyLatencyArg
{
  std::shared_ptr<lrvx::LatencyModel> one;
  std::map<std::string, std::shared_ptr<lrvx::LatencyModel>> byExchange;
  // Keeps the Python side of a model alive for as long as the engine holds the
  // C++ side of it.
  std::vector<py::object> owners;

  static PyLatencyArg of(const py::object& latency, lrvx::StrategyTime strategyTime)
  {
    const bool receives = strategyTime == lrvx::StrategyTime::Receive;
    const auto refuse = [](const char* why)
    {
      throw lrvx::LrvxError("E_VAL_002", std::string("BacktestRunner: ") + why);
    };
    PyLatencyArg arg;
    const auto take = [&](const py::handle& model, const std::string& what)
    {
      if (!py::isinstance<lrvx::LatencyModel>(model))
      {
        throw py::type_error(
            "BacktestRunner: " + what +
            " must be a lrvx.LatencyModel (ConstantLatency, GaussianLatency, "
            "ExponentialLatency, EmpiricalLatency, RecordedLatency or a subclass)" +
            (what == "latency" ? ", a dict of them by exchange or None" : ""));
      }
      if (!receives && py::isinstance<lrvx::RecordedLatency>(model))
      {
        refuse(
            "RecordedLatency reads the delay of each record from the tape, which takes "
            "strategy_time='receive'");
      }
      arg.owners.push_back(py::reinterpret_borrow<py::object>(model));
      lrvx::requirePythonLatencyOverrides(arg.owners.back());
      return model.cast<std::shared_ptr<lrvx::LatencyModel>>();
    };
    if (py::isinstance<py::dict>(latency))
    {
      if (!receives)
      {
        refuse(
            "a dict of latency models takes strategy_time='receive'; without it give one model "
            "for every exchange");
      }
      for (const auto& [exchange, model] : latency.cast<py::dict>())
      {
        if (!py::isinstance<py::str>(exchange))
        {
          throw py::type_error("BacktestRunner: the keys of latency are the names of exchanges");
        }
        const auto name = exchange.cast<std::string>();
        arg.byExchange[name] = take(model, "latency['" + name + "']");
      }
    }
    else if (!latency.is_none())
    {
      arg.one = take(latency, "latency");
    }
    if (receives && arg.owners.empty())
    {
      refuse(
          "strategy_time='receive' needs latency: how long records, requests and reports are on "
          "their way");
    }
    return arg;
  }
};

class PyBacktestRunner
{
 public:
  PyBacktestRunner(SymbolRegistry* reg, double fee_rate, std::optional<double> initial_capital,
                   lrvx::RunnerFillSettings fill = {}, PyLatencyArg latency = {},
                   lrvx::StrategyTime strategyTime = lrvx::StrategyTime::Exchange)
      : _reg(reg),
        _initialCapital(initial_capital),
        _fill(std::move(fill)),
        _latencyOwners(std::move(latency.owners))
  {
    _fill.latency = std::move(latency.one);
    BacktestConfig cfg{};
    cfg.feeRate = fee_rate;
    cfg.initialCapital = initial_capital.value_or(cfg.initialCapital);
    cfg.usePercentageFee = true;
    cfg.strategyTime = strategyTime;
    cfg.latencyByExchange = std::move(latency.byExchange);
    try
    {
      _fill.applyTo(cfg);
    }
    catch (const std::invalid_argument& e)
    {
      throw lrvx::LrvxError("E_VAL_002", std::string("BacktestRunner: ") + e.what());
    }
    _runner.set(std::make_unique<BacktestRunner>(cfg), _lease);
    _runner->setSymbolRegistry(reg);
    // The reason for a drop goes where a live Runner leaves it.
    _runner->setSignalDropHandler(
        [](const BacktestRunner::SignalDrop& drop)
        {
          noteDroppedSignal(drop.token,
                            droppedSignalReason(drop.signal, drop.gate, drop.token, drop.detail,
                                                "it reached no executor"));
        });
  }

  // The venue stack can live on, and is still alive here: set_venue_stack()
  // ties it to this object.
  ~PyBacktestRunner() { _runner->releaseSimulatedExecutor(); }

  void set_strategy(PyStrategyBase* strat)
  {
    const lrvx::RunVisit visit = _runner.visit();
    uint32_t id = 1;
    // with_gil = false: backtest runs on caller's thread, GIL already held,
    // except where the lease says that the run has released it.
    _host.set(attach(strat, _reg, id, false, _lease), _lease);
    // BacktestRunner sets itself as ISignalHandler on the strategy, so its
    // orders go straight to SimulatedExecutor.
    _runner->setStrategy(_host.get());
  }

  void set_executor(std::shared_ptr<lrvx::PyExecutor> exec)
  {
    const lrvx::RunVisit visit = _runner.visit();
    if (exec)
    {
      if (receives())
      {
        throw lrvx::LrvxError(
            "E_VAL_002",
            "BacktestRunner.set_executor: strategy_time='receive' is for the built-in executor "
            "and for set_venue_stack(): an executor of your own reports to the strategy itself, "
            "and nothing would delay that.");
      }
      refuseExternalExecutor("set_executor");
      _executor_adapter =
          std::make_unique<lrvx::cxx_adapters::PyExecutorCxxAdapter>(std::move(exec));
      _runner->setExecutor(_executor_adapter.get());
    }
    else
    {
      _runner->setExecutor(nullptr);
      _executor_adapter.reset();
    }
  }

  // A VenueStack executor cannot drive a BacktestRunner today, and
  // silently accepting it is worse than refusing: setExecutor() routes
  // signals to the custom executor but keeps feeding market data only to
  // the built-in simulator, and the contract puts fill reporting on the
  // custom executor. The run completes with zero trades and a flat
  // equity curve, which reads like a broken strategy. Refuse loudly and
  // name the supported pattern instead.
  // Run against a venue stack: the runner feeds the stack's executor
  // market data and harvests its fills, so the run uses that venue's
  // FILL MECHANICS -- queue model and depth, iceberg refresh latency,
  // venue availability and rate limits -- and that venue's FEE LADDER:
  // the stack's FeeSchedule prices every fill at the tier its 30-day
  // notional resolves to, with Fill::isMaker picking the side. With
  // track_account the run also keeps the stack's account: it starts with the
  // account's equity, books fills, fees and funding into it and liquidates it.
  // Takes the whole stack because the executor alone does not expose the
  // clock, and without advancing it ack latency and queue timing would
  // never progress. Pass None to revert to the built-in executor.
  void set_venue_stack(lrvx::VenueStack* stack, bool track_account)
  {
    if (stack == nullptr)
    {
      _runner->releaseSimulatedExecutor();
      _stack = nullptr;
      return;
    }
    // With strategy_time='receive' the model is of the way to the stack.
    refuseExternalExecutor("set_venue_stack", /*takesLatency=*/receives());
    _runner->releaseSimulatedExecutor();
    _runner->setVenueStack(stack, track_account);
    _stack = stack;
    _lease->holdGil();
  }

  // A bare VenueExecutor cannot be wired correctly: SimulatedExecutor
  // does not expose the clock it was built with, so the runner could not
  // advance it. Point the caller at set_venue_stack instead of accepting
  // a half-wired run.
  [[noreturn]] void set_venue_executor(lrvx::SimulatedExecutor*)
  {
    throw std::invalid_argument(
        "BacktestRunner.set_executor() does not take a VenueStack executor "
        "(lrvx.VenueExecutor) — the executor alone does not carry the clock "
        "the runner has to advance. Pass the stack itself: "
        "runner.set_venue_stack(stack). See docs/how-to/realistic-backtest.md.");
  }

  void add_execution_listener(std::shared_ptr<lrvx::PyExecutionListener> listener)
  {
    if (!listener)
    {
      return;
    }
    auto id = static_cast<lrvx::SubscriberId>(_listener_adapters.size() + 1);
    auto adapter = std::make_unique<lrvx::cxx_adapters::PyExecutionListenerCxxAdapter>(
        id, std::move(listener));
    _runner->addExecutionListener(adapter.get());
    _listener_adapters.push_back(std::move(adapter));
  }

  // Pre-trade gate parity with the live Runner. None on entry; pass an
  // instance of PyRiskManager / PyKillSwitch / PyOrderValidator /
  // PyPnLTracker to attach, None to detach. Reduce-only orders bypass
  // the gate by design (see lookup_symbol gotcha) so tightening caps
  // does not strand a strategy in a position; a modify that can add risk
  // is put to it as the order it would become.
  void set_risk_manager(std::shared_ptr<lrvx::PyRiskManager> rm)
  {
    const lrvx::RunVisit visit = _runner.visit();
    if (rm)
    {
      _risk_adapter = std::make_unique<lrvx::cxx_adapters::PyRiskManagerCxxAdapter>(
          std::move(rm));
      _runner->setRiskManager(_risk_adapter.get());
    }
    else
    {
      _runner->setRiskManager(nullptr);
      _risk_adapter.reset();
    }
  }

  void set_kill_switch(std::shared_ptr<lrvx::PyKillSwitch> ks)
  {
    const lrvx::RunVisit visit = _runner.visit();
    if (ks)
    {
      _kill_adapter = std::make_unique<lrvx::cxx_adapters::PyKillSwitchCxxAdapter>(
          std::move(ks));
      _runner->setKillSwitch(_kill_adapter.get());
    }
    else
    {
      _runner->setKillSwitch(nullptr);
      _kill_adapter.reset();
    }
  }

  void set_order_validator(std::shared_ptr<lrvx::PyOrderValidator> ov)
  {
    const lrvx::RunVisit visit = _runner.visit();
    if (ov)
    {
      _validator_adapter =
          std::make_unique<lrvx::cxx_adapters::PyOrderValidatorCxxAdapter>(
              std::move(ov));
      _runner->setOrderValidator(_validator_adapter.get());
    }
    else
    {
      _runner->setOrderValidator(nullptr);
      _validator_adapter.reset();
    }
  }

  void set_pnl_tracker(std::shared_ptr<lrvx::PyPnLTracker> tracker)
  {
    const lrvx::RunVisit visit = _runner.visit();
    if (tracker)
    {
      _pnl_adapter = std::make_unique<lrvx::cxx_adapters::PyPnLTrackerCxxAdapter>(
          std::move(tracker));
      _runner->setPnLTracker(_pnl_adapter.get());
    }
    else
    {
      _runner->setPnLTracker(nullptr);
      _pnl_adapter.reset();
    }
  }

  py::object run_csv(const std::string& path, const SymbolArg& symbol = "")
  {
    refuseWithoutDepth("run_csv");
    refuseReceive("run_csv");
    const auto id = registeredSymbol(*_reg, unnamed(symbol) ? SymbolArg(inferSymbol(path)) : symbol);
    auto bars = loadCsv(path, id);
    return runBars(std::move(bars));
  }

  py::object run_tape(const std::string& path)
  {
    if (!_host)
    {
      throw lrvx::LrvxError(
          "E_RUN_001",
          "BacktestRunner.run_tape() called before set_strategy(). "
          "Attach a strategy with set_strategy(MyStrategy()) first.");
    }
    refuseAccount();
    BacktestResult result = runWithoutGil([&](BacktestRunner& r)
                                          { return r.runTape(path); });
    return withSkippedRecords(statsToDict(std::move(result)));
  }

  // The tape aggregated into time bars inside the call and replayed with
  // run_bars' rules. The trades stay on the C++ side: the reader streams them
  // into the aggregator, and only closed bars reach the strategy.
  py::object run_tape_bars(const std::string& path, double interval_seconds,
                           const SymbolArg& symbol = "")
  {
    if (!_host)
    {
      throw lrvx::LrvxError(
          "E_RUN_001",
          "BacktestRunner.run_tape_bars() called before set_strategy(). "
          "Attach a strategy with set_strategy(MyStrategy()) first.");
    }
    // Converted the way aggregate_time_bars converts it, so the same
    // interval_seconds lands on the same buckets.
    const bool finite = std::isfinite(interval_seconds);
    const auto interval = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(finite ? interval_seconds : 0.0));
    if (!finite || interval.count() <= 0)
    {
      throw lrvx::LrvxError(
          "E_VAL_002",
          "BacktestRunner.run_tape_bars: interval_seconds must be a finite number of seconds "
          "of at least one nanosecond, got " +
              std::to_string(interval_seconds));
    }
    refuseWithoutDepth("run_tape_bars");
    refuseReceive("run_tape_bars");
    std::optional<SymbolId> sid;
    if (!unnamed(symbol))
    {
      sid = registeredSymbol(*_reg, symbol);
    }
    refuseAccount();
    BacktestResult result;
    try
    {
      result = runWithoutGil([&](BacktestRunner& r)
                             { return r.runTapeBars(path, interval, sid); });
    }
    catch (const std::invalid_argument& e)
    {
      if (sid)
      {
        throw lrvx::LrvxError("E_VAL_002",
                              "BacktestRunner.run_tape_bars: the tape has no trade for symbol '" +
                                  _reg->getSymbolInfo(*sid)->symbol + "' (id " + std::to_string(*sid) +
                                  "); the registry id has to be the tape's symbol id");
      }
      throw lrvx::LrvxError("E_VAL_002", std::string(e.what()) + " as symbol=<name>");
    }
    return statsToDict(std::move(result));
  }

  // Bars for the strategy, the tape's records for the executor: on_bar sees
  // the bars run_tape_bars builds, and the orders it sends are matched by
  // run_tape's rules from the first trade at or after the bar's end.
  py::object run_tape_bars_on_ticks(const std::string& path, double interval_seconds,
                                    const SymbolArg& symbol = "")
  {
    if (!_host)
    {
      throw lrvx::LrvxError(
          "E_RUN_001",
          "BacktestRunner.run_tape_bars_on_ticks() called before set_strategy(). "
          "Attach a strategy with set_strategy(MyStrategy()) first.");
    }
    refuseReceive("run_tape_bars_on_ticks");
    const bool finite = std::isfinite(interval_seconds);
    const auto interval = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(finite ? interval_seconds : 0.0));
    if (!finite || interval.count() <= 0)
    {
      throw lrvx::LrvxError(
          "E_VAL_002",
          "BacktestRunner.run_tape_bars_on_ticks: interval_seconds must be a finite number of "
          "seconds of at least one nanosecond, got " +
              std::to_string(interval_seconds));
    }
    std::optional<SymbolId> sid;
    if (!unnamed(symbol))
    {
      sid = registeredSymbol(*_reg, symbol);
    }
    refuseAccount();
    BacktestResult result;
    try
    {
      result = runWithoutGil([&](BacktestRunner& r)
                             { return r.runTapeBarsOnTicks(path, interval, sid); });
    }
    catch (const std::invalid_argument& e)
    {
      if (sid)
      {
        throw lrvx::LrvxError("E_VAL_002",
                              "BacktestRunner.run_tape_bars_on_ticks: the tape has no trade for "
                              "symbol '" +
                                  _reg->getSymbolInfo(*sid)->symbol + "' (id " + std::to_string(*sid) +
                                  "); the registry id has to be the tape's symbol id");
      }
      throw lrvx::LrvxError("E_VAL_002", std::string(e.what()) + " as symbol=<name>");
    }
    return withSkippedRecords(statsToDict(std::move(result)));
  }

  py::object run_tapes(const std::vector<std::string>& paths)
  {
    if (!_host)
    {
      throw lrvx::LrvxError(
          "E_RUN_001",
          "BacktestRunner.run_tapes() called before set_strategy(). "
          "Attach a strategy with set_strategy(MyStrategy()) first.");
    }
    std::vector<std::filesystem::path> ps;
    ps.reserve(paths.size());
    for (const auto& p : paths)
    {
      ps.emplace_back(p);
    }
    refuseAccount();
    BacktestResult result = runWithoutGil([&](BacktestRunner& r)
                                          { return r.runTapes(ps); });
    return withSkippedRecords(statsToDict(std::move(result)));
  }

 private:
  // Before a run on an account it keeps: what the run itself would refuse, and
  // a capital that is not the account's.
  void refuseAccount()
  {
    const std::optional<lrvx::Volume> equity = _runner->trackedEquity();
    if (!equity || !_initialCapital || lrvx::Volume::fromDouble(*_initialCapital) == *equity)
    {
      return;
    }
    char text[320];
    std::snprintf(text, sizeof text,
                  "BacktestRunner: initial_capital is %.15g, but the account of the venue stack "
                  "holds %.15g and a run that keeps the account starts with that. Leave "
                  "initial_capital out, or pass track_account=False to set_venue_stack().",
                  *_initialCapital, equity->toDouble());
    throw std::invalid_argument(text);
  }

  // Runs the engine without the GIL. RunLease decides how long: a run that
  // calls Python too often takes the GIL back and keeps it.
  template <typename Fn>
  BacktestResult runWithoutGil(Fn&& run)
  {
    // A venue stack and a latency model are objects other Python threads can
    // use at the same time, and nothing but the GIL keeps them apart.
    const bool holdGil =
        _runner->simulatedExecutorOverride() != nullptr || !_latencyOwners.empty();
    std::vector<lrvx::LatencyFailure*> models;
    for (const py::object& owner : _latencyOwners)
    {
      if (auto* model = dynamic_cast<lrvx::LatencyFailure*>(owner.cast<lrvx::LatencyModel*>()))
      {
        model->forget();
        models.push_back(model);
      }
    }
    std::vector<const void*> exchange;
    if (receives())
    {
      exchange.push_back(&_runner->executor());
      if (_stack != nullptr && _runner->simulatedExecutorOverride() != nullptr)
      {
        exchange.insert(exchange.end(), std::initializer_list<const void*>{
                                            &_stack->executor(), &_stack->account(),
                                            &_stack->liquidation(), &_stack->fees()});
      }
    }
    const lrvx::AheadOfStrategy ahead(std::move(exchange));
    const lrvx::RunScope scope(_lease, holdGil);
    BacktestResult result = run(*_runner.get());
    std::ranges::for_each(models, &lrvx::LatencyFailure::raise);
    return result;
  }

  // A tape can carry option-quote and pool-state records, which no strategy
  // callback or the simulated executor consumes. They are skipped, never
  // silently: the stats of a tape run say how many of each it read.
  py::object withSkippedRecords(py::object stats)
  {
    const lrvx::BacktestState st = _runner->state();
    py::dict d = stats.cast<py::dict>();
    d["skipped_option_quotes"] = st.optionQuoteCount;
    d["skipped_pool_states"] = st.poolStateCount;
    if (receives())
    {
      py::dict exchanges;
      for (const lrvx::ReceiveStats& of : _runner->receiveStats())
      {
        py::dict one;
        one["records"] = of.records;
        one["typical_delay_ns"] = of.typicalDelayNs;
        one["worst_1pct_delay_ns"] = of.worst1PctDelayNs;
        one["smallest_delay_ns"] = of.smallestDelayNs;
        one["early_records"] = of.earlyRecords;
        one["fills_during_cancel"] = of.fillsDuringCancel;
        exchanges[py::str(of.exchange)] = one;
      }
      d["delays"] = exchanges;
    }
    return d;
  }

  py::object statsToDict(BacktestResult result)
  {
    BacktestStats stats = result.computeStats();
    py::dict d;
    d["total_trades"] = stats.totalTrades;
    d["winning_trades"] = stats.winningTrades;
    d["losing_trades"] = stats.losingTrades;
    d["initial_capital"] = stats.initialCapital;
    d["final_capital"] = stats.finalCapital;
    d["total_pnl"] = stats.totalPnl;
    d["total_fees"] = stats.totalFees;
    d["net_pnl"] = stats.netPnl;
    d["gross_profit"] = stats.grossProfit;
    d["gross_loss"] = stats.grossLoss;
    d["max_drawdown"] = stats.maxDrawdown;
    d["max_drawdown_pct"] = stats.maxDrawdownPct;
    d["win_rate"] = stats.winRate;
    d["profit_factor"] = stats.profitFactor;
    d["sharpe_ratio"] = stats.sharpeRatio;
    d["sortino_ratio"] = stats.sortinoRatio;
    d["calmar_ratio"] = stats.calmarRatio;
    d["return_pct"] = stats.returnPct;
    d["unrealized_pnl"] = stats.unrealizedPnl;
    d["final_equity"] = stats.finalEquity;
    d["total_funding"] = stats.totalFunding;
    d["covered_loss"] = stats.coveredLoss;
    d["liquidations"] = stats.liquidations;
    _lastResult = std::move(result);
    return d;
  }

 public:
  // ts is nanoseconds by contract, not a magnitude-guessed unit. This used to
  // run every value through the CSV reader's
  // seconds/ms/us/ns magnitude guess -- see run_bars's identical fix a few
  // lines below for the exact hazard (a legitimate sub-1e12ns value read as
  // seconds and rescaled by another 1e9, overflowing int64_t).
  py::object run_ohlcv(py::array_t<int64_t, py::array::c_style | py::array::forcecast> ts,
                       py::array_t<double, py::array::c_style | py::array::forcecast> close,
                       const SymbolArg& symbol = "")
  {
    refuseWithoutDepth("run_ohlcv");
    refuseReceive("run_ohlcv");
    auto id = resolveRunSymbol(symbol);
    auto n = ts.size();
    if (close.size() != n)
    {
      throw lrvx::LrvxError("E_LEN_001", "run_ohlcv: ts and close must have the same length, got " +
                                             std::to_string(n) + " and " +
                                             std::to_string(close.size()));
    }
    requireFiniteRows("run_ohlcv", static_cast<size_t>(n), {{"close", close.data()}});
    std::vector<OhlcvBacktestReader::Bar> bars;
    bars.reserve(n);
    auto pts = ts.unchecked<1>();
    auto pc = close.unchecked<1>();
    for (py::ssize_t i = 0; i < n; ++i)
    {
      bars.push_back({pts(i), Price::fromDouble(pc(i)).raw(), id});
    }
    return runBars(std::move(bars));
  }

  // Replay full OHLCV bars. Strategy.on_bar fires; on_trade does NOT.
  // bar_type: 0=Time (default), 1=Tick, 2=Volume, 3=Renko, 4=Range, 5=HeikinAshi.
  py::object run_bars(
      py::array_t<int64_t, py::array::c_style | py::array::forcecast> start_ns,
      py::array_t<int64_t, py::array::c_style | py::array::forcecast> end_ns,
      py::array_t<double, py::array::c_style | py::array::forcecast> open,
      py::array_t<double, py::array::c_style | py::array::forcecast> high,
      py::array_t<double, py::array::c_style | py::array::forcecast> low,
      py::array_t<double, py::array::c_style | py::array::forcecast> close,
      py::array_t<double, py::array::c_style | py::array::forcecast> volume,
      const SymbolArg& symbol = "",
      uint8_t bar_type = 0,
      uint64_t bar_type_param = 0)
  {
    if (!_host)
    {
      throw lrvx::LrvxError(
          "E_RUN_001",
          "BacktestRunner.run_bars() called before set_strategy(). "
          "Attach a strategy with set_strategy(MyStrategy()) first.");
    }
    refuseWithoutDepth("run_bars");
    refuseReceive("run_bars");
    auto id = resolveRunSymbol(symbol);
    const auto n = start_ns.size();
    if (end_ns.size() != n || open.size() != n || high.size() != n || low.size() != n || close.size() != n || volume.size() != n)
    {
      throw lrvx::LrvxError(
          "E_LEN_001",
          "run_bars: all arrays (start_time_ns, end_time_ns, open, high, "
          "low, close, volume) must have the same length.");
    }
    auto ps = start_ns.unchecked<1>();
    auto pe = end_ns.unchecked<1>();
    auto po = open.unchecked<1>();
    auto ph = high.unchecked<1>();
    auto pl = low.unchecked<1>();
    auto pc = close.unchecked<1>();
    auto pv = volume.unchecked<1>();
    requireFiniteRows("run_bars", static_cast<size_t>(n),
                      {{"open", open.data()},
                       {"high", high.data()},
                       {"low", low.data()},
                       {"close", close.data()},
                       {"volume", volume.data()}});
    std::vector<BarEvent> events;
    events.reserve(n);
    for (py::ssize_t i = 0; i < n; ++i)
    {
      BarEvent ev{};
      ev.symbol = id;
      ev.barType = static_cast<BarType>(bar_type);
      ev.barTypeParam = bar_type_param;
      ev.bar.open = Price::fromDouble(po(i));
      ev.bar.high = Price::fromDouble(ph(i));
      ev.bar.low = Price::fromDouble(pl(i));
      ev.bar.close = Price::fromDouble(pc(i));
      ev.bar.volume = Volume::fromDouble(pv(i));
      // start_time_ns / end_time_ns are already nanoseconds by contract
      // (the Python-facing kwarg names say so, and the docs example builds
      // them from a prior run's own nanosecond output). Passing them through
      // the CSV unit guesser reinterpreted their magnitude and silently
      // rescaled legitimate small values -- e.g. bar 2 of a 1-minute series
      // starts at 60_000_000_000ns, which it mistook for seconds
      // and multiplied by 1e9 again, overflowing int64. Use them as-is.
      ev.bar.startTime = TimePoint{std::chrono::nanoseconds{ps(i)}};
      ev.bar.endTime = TimePoint{std::chrono::nanoseconds{pe(i)}};
      ev.bar.reason = BarCloseReason::Threshold;
      events.push_back(ev);
    }
    refuseAccount();
    BacktestResult result = runWithoutGil([&](BacktestRunner& r)
                                          { return r.runBars(events); });
    return statsToDict(std::move(result));
  }

 public:
  // Most recent BacktestResult, kept after each run_* call so equity
  // curve / trades stay accessible without re-running. Replaced on
  // every run; cleared if no run has happened.
  py::object equity_curve()
  {
    if (!_lastResult.has_value())
    {
      throw lrvx::LrvxError(
          "E_RUN_002",
          "BacktestRunner.equity_curve() called before any run_* completed.");
    }
    const auto& curve = _lastResult->equityCurve();
    py::array_t<int64_t> ts(curve.size());
    py::array_t<double> eq(curve.size());
    py::array_t<double> dd(curve.size());
    auto pts = ts.mutable_unchecked<1>();
    auto peq = eq.mutable_unchecked<1>();
    auto pdd = dd.mutable_unchecked<1>();
    for (size_t i = 0; i < curve.size(); ++i)
    {
      pts(i) = curve[i].timestampNs.raw();
      peq(i) = curve[i].equity;
      pdd(i) = curve[i].drawdownPct;
    }
    py::dict d;
    d["timestamp_ns"] = ts;
    d["equity"] = eq;
    d["drawdown_pct"] = dd;
    return d;
  }

  py::object trades()
  {
    if (!_lastResult.has_value())
    {
      throw lrvx::LrvxError(
          "E_RUN_002",
          "BacktestRunner.trades() called before any run_* completed.");
    }
    const auto& tr = _lastResult->trades();
    const size_t n = tr.size();
    py::array_t<uint32_t> sym(n);
    py::array_t<uint8_t> side(n);
    py::array_t<double> ep(n), xp(n), qty(n), pnl(n), fee(n);
    py::array_t<int64_t> ets(n), xts(n);
    auto a_sym = sym.mutable_unchecked<1>();
    auto a_side = side.mutable_unchecked<1>();
    auto a_ep = ep.mutable_unchecked<1>();
    auto a_xp = xp.mutable_unchecked<1>();
    auto a_qty = qty.mutable_unchecked<1>();
    auto a_pnl = pnl.mutable_unchecked<1>();
    auto a_fee = fee.mutable_unchecked<1>();
    auto a_ets = ets.mutable_unchecked<1>();
    auto a_xts = xts.mutable_unchecked<1>();
    for (size_t i = 0; i < n; ++i)
    {
      a_sym(i) = static_cast<uint32_t>(tr[i].symbol);
      a_side(i) = static_cast<uint8_t>(tr[i].side);
      a_ep(i) = tr[i].entryPrice.toDouble();
      a_xp(i) = tr[i].exitPrice.toDouble();
      a_qty(i) = tr[i].quantity.toDouble();
      a_pnl(i) = tr[i].pnl.toDouble();
      a_fee(i) = tr[i].fee.toDouble();
      a_ets(i) = tr[i].entryTimeNs.raw();
      a_xts(i) = tr[i].exitTimeNs.raw();
    }
    py::dict d;
    d["symbol"] = sym;
    d["side"] = side;
    d["entry_price"] = ep;
    d["exit_price"] = xp;
    d["quantity"] = qty;
    d["pnl"] = pnl;
    d["fee"] = fee;
    d["entry_time_ns"] = ets;
    d["exit_time_ns"] = xts;
    return d;
  }

  py::object funding_payments()
  {
    if (!_lastResult.has_value())
    {
      throw lrvx::LrvxError(
          "E_RUN_002",
          "BacktestRunner.funding_payments() called before any run_* completed.");
    }
    const auto& payments = _lastResult->fundingPayments();
    const size_t n = payments.size();
    py::array_t<int64_t> ts(n);
    py::array_t<uint32_t> sym(n);
    py::array_t<double> rate(n), mark(n), position(n), amount(n);
    auto a_ts = ts.mutable_unchecked<1>();
    auto a_sym = sym.mutable_unchecked<1>();
    auto a_rate = rate.mutable_unchecked<1>();
    auto a_mark = mark.mutable_unchecked<1>();
    auto a_position = position.mutable_unchecked<1>();
    auto a_amount = amount.mutable_unchecked<1>();
    for (size_t i = 0; i < n; ++i)
    {
      a_ts(i) = payments[i].timestampNs.raw();
      a_sym(i) = static_cast<uint32_t>(payments[i].symbol);
      a_rate(i) = payments[i].rate;
      a_mark(i) = payments[i].markPrice;
      a_position(i) = payments[i].positionSigned;
      a_amount(i) = payments[i].amount;
    }
    py::dict d;
    d["timestamp_ns"] = ts;
    d["symbol"] = sym;
    d["rate"] = rate;
    d["mark_price"] = mark;
    d["position_signed"] = position;
    d["amount"] = amount;
    return d;
  }

  py::object open_positions()
  {
    if (!_lastResult.has_value())
    {
      throw lrvx::LrvxError(
          "E_RUN_002",
          "BacktestRunner.open_positions() called before any run_* completed.");
    }
    const auto open = _lastResult->openPositions();
    const size_t n = open.size();
    py::array_t<uint32_t> sym(n);
    py::array_t<uint8_t> side(n);
    py::array_t<double> qty(n), entry(n), mark(n), upnl(n);
    auto a_sym = sym.mutable_unchecked<1>();
    auto a_side = side.mutable_unchecked<1>();
    auto a_qty = qty.mutable_unchecked<1>();
    auto a_entry = entry.mutable_unchecked<1>();
    auto a_mark = mark.mutable_unchecked<1>();
    auto a_upnl = upnl.mutable_unchecked<1>();
    for (size_t i = 0; i < n; ++i)
    {
      a_sym(i) = static_cast<uint32_t>(open[i].symbol);
      a_side(i) = static_cast<uint8_t>(open[i].side);
      a_qty(i) = open[i].quantity.toDouble();
      a_entry(i) = open[i].entryPrice.toDouble();
      a_mark(i) = open[i].markPrice.toDouble();
      a_upnl(i) = open[i].unrealizedPnl.toDouble();
    }
    py::dict d;
    d["symbol"] = sym;
    d["side"] = side;
    d["quantity"] = qty;
    d["entry_price"] = entry;
    d["mark_price"] = mark;
    d["unrealized_pnl"] = upnl;
    return d;
  }

 public:
  // ── Live session ────────────────────────────────────────────────────
  //
  // The same runner, fed one market event at a time by the caller instead
  // of by a replay. Every event goes where a tick replay sends it: the
  // runner's clock is moved to the event's time, the built-in simulator
  // sees it first, then the strategy. A signal the strategy emits reaches
  // BacktestRunner::onSignal, so it is routed, gated and turned into an
  // order exactly as in a backtest (every order type the simulator takes),
  // and every order event comes back through the runner's own listener
  // chain: the position tracker first, then the attached listeners, then
  // the strategy's on_fill / on_order_update -- the same events, fields and
  // order as a run_tape over the same trades, and the same ctx.position.
  // The registry's ticks are applied as in a backtest. PaperBroker is built
  // on this.
  void begin_session(py::object on_signal)
  {
    if (!_host)
    {
      throw lrvx::LrvxError("E_RUN_001",
                            "BacktestRunner.begin_session() called before set_strategy().");
    }
    refuseReceive("begin_session");
    if (_sessionOpen)
    {
      throw lrvx::LrvxError("E_RUN_001", "BacktestRunner.begin_session(): a session is open.");
    }
    if (_runner->customExecutor() != nullptr || _runner->simulatedExecutorOverride() != nullptr)
    {
      throw lrvx::LrvxError(
          "E_VAL_002",
          "BacktestRunner.begin_session(): a session drives the built-in simulator; detach "
          "set_executor / set_venue_stack first.");
    }
    if (_sessionUsed || _lastResult.has_value())
    {
      throw lrvx::LrvxError(
          "E_RUN_001",
          "BacktestRunner.begin_session(): this runner already ran; a session starts from a "
          "fresh runner, so its fills and positions are its own.");
    }
    _sessionTee.runner = _runner.get();
    _sessionTee.callback = std::move(on_signal);
    // After set_strategy made the runner the strategy's signal handler: the
    // tee hands every signal to the runner first, then to the callback.
    _host->setSignalHandler(&_sessionTee);
    _sessionOpen = true;
    _sessionUsed = true;
    _host->start();
    _runner->tellRefused();
  }

  const SymbolRegistry& registry() const { return *_reg; }

  void session_trade(uint32_t symbol, double price, double qty, bool is_buy, int64_t ts_ns)
  {
    requireSession("session_trade");
    requireFinite("session_trade", {{"price", price}, {"qty", qty}});
    const UnixNanos ts = UnixNanos::fromRaw(ts_ns);
    _runner->clock().advanceTo(ts);

    TradeEvent ev;
    ev.trade.symbol = symbol;
    ev.trade.price = Price::fromDouble(price);
    ev.trade.quantity = Quantity::fromDouble(qty);
    ev.trade.isBuy = is_buy;
    ev.trade.exchangeTsNs = ts;
    if (auto info = _reg->getSymbolInfo(symbol))
    {
      ev.trade.instrument = info->type;
    }
    ev.exchangeMsgTsNs = ts;

    _runner->executor().onTrade(symbol, ev.trade.price, ev.trade.quantity, is_buy);
    _runner->noteLastPrice(symbol, ev.trade.price);
    _host->onTrade(ev);
    _runner->tellRefused();
  }

  void session_book_snapshot(uint32_t symbol, const std::vector<std::pair<double, double>>& bids,
                             const std::vector<std::pair<double, double>>& asks, int64_t ts_ns)
  {
    requireSession("session_book_snapshot");
    requireFiniteLevels("session_book_snapshot", bids, asks);
    const UnixNanos ts = UnixNanos::fromRaw(ts_ns);
    _runner->clock().advanceTo(ts);

    std::pmr::monotonic_buffer_resource pool(4096);
    BookUpdateEvent ev(&pool);
    ev.update.symbol = symbol;
    ev.update.type = BookUpdateType::SNAPSHOT;
    ev.update.exchangeTsNs = ts;
    if (auto info = _reg->getSymbolInfo(symbol))
    {
      ev.update.instrument = info->type;
    }
    ev.update.bids.reserve(bids.size());
    ev.update.asks.reserve(asks.size());
    for (const auto& [p, q] : bids)
    {
      ev.update.bids.emplace_back(Price::fromDouble(p), Quantity::fromDouble(q));
    }
    for (const auto& [p, q] : asks)
    {
      ev.update.asks.emplace_back(Price::fromDouble(p), Quantity::fromDouble(q));
    }
    _runner->executor().onBookUpdate(symbol, ev.update.bids, ev.update.asks);
    _host->onBookUpdate(ev);
    _runner->tellRefused();
  }

  // Ends the session: the strategy's on_stop, the signal handler back to the
  // runner, and the run's stats in the shape run_tape returns (equity_curve()
  // and trades() then read this session).
  py::object end_session()
  {
    requireSession("end_session");
    _host->stop();
    _runner->tellRefused();
    _host->setSignalHandler(_runner.get());
    _sessionOpen = false;
    _sessionTee.callback = py::none();
    return statsToDict(_runner->result());
  }

  bool session_open() const noexcept { return _sessionOpen; }

  // The built-in simulator's fills so far, in the shapes
  // SimulatedExecutor.fills() / fills_list() return.
  py::array_t<PyFill> session_fills() const
  {
    lrvx::AheadOfStrategy::refuse(&_runner->executor(), "BacktestRunner.session_fills");
    const auto& f = _runner->executor().fills();
    py::array_t<PyFill> result(f.size());
    auto* out = result.mutable_data();
    for (size_t i = 0; i < f.size(); ++i)
    {
      out[i] = fillToPyFill(f[i]);
    }
    return result;
  }

  py::list session_fills_list() const
  {
    lrvx::AheadOfStrategy::refuse(&_runner->executor(), "BacktestRunner.session_fills_list");
    py::list result;
    for (const auto& f : _runner->executor().fills())
    {
      py::dict d;
      d["order_id"] = f.orderId;
      d["symbol"] = f.symbol;
      d["side"] = (f.side == Side::BUY) ? "buy" : "sell";
      d["price"] = f.price.toDouble();
      d["quantity"] = f.quantity.toDouble();
      d["timestamp_ns"] = f.timestampNs.raw();
      d["is_maker"] = f.isMaker;
      result.append(d);
    }
    return result;
  }

  // Per-symbol slippage on the built-in simulator, the counterpart of
  // SimulatedExecutor.set_symbol_slippage, with the checks of the constructor's
  // slippage arguments. The default model is the constructor's slippage_model.
  void set_symbol_slippage(uint32_t symbol, const std::string& model, int32_t ticks,
                           double tick_size, double bps, double impact)
  {
    const char* const where = "BacktestRunner.set_symbol_slippage";
    const SlippageModel parsed =
        makePyProfile(where, model, ticks, tick_size, bps, impact).model;
    SlippageProfile profile;
    try
    {
      profile = lrvx::checkedSlippageProfile(parsed, ticks, tick_size, bps, impact);
    }
    catch (const std::invalid_argument& e)
    {
      throw lrvx::LrvxError("E_VAL_002", std::string(where) + ": " + e.what());
    }
    _runner->executor().setSymbolSlippage(symbol, profile);
  }

 private:
  // Forwards every signal to the runner, then hands a copy to the session's
  // Python callback. The runner routes first, so by the time the callback
  // sees a signal the simulator has already taken the order.
  struct SessionSignalTee final : public lrvx::ISignalHandler
  {
    BacktestRunner* runner{nullptr};
    py::object callback = py::none();

    void onSignal(const Signal& sig) override
    {
      runner->onSignal(sig);
      if (!callback.is_none())
      {
        lrvx::guardCallback([&]
                            { callback(pySignalFromCxx(sig)); },
                            "on_signal");
      }
    }
  };

  void requireSession(const char* method) const
  {
    if (!_sessionOpen)
    {
      throw lrvx::LrvxError("E_RUN_001", std::string("BacktestRunner.") + method +
                                             "() called outside begin_session() / "
                                             "end_session().");
    }
  }

  SessionSignalTee _sessionTee;
  bool _sessionOpen{false};
  bool _sessionUsed{false};

  SymbolRegistry* _reg;
  std::shared_ptr<lrvx::RunLease> _lease = std::make_shared<lrvx::RunLease>();
  lrvx::Leased<std::unique_ptr<BacktestRunner>> _runner;
  lrvx::Leased<HostPtr> _host;
  std::optional<BacktestResult> _lastResult;
  // C++ adapters bridging Python hooks → lrvx::IOrderExecutor /
  // IOrderExecutionListener used by BacktestRunner.
  std::unique_ptr<lrvx::cxx_adapters::PyExecutorCxxAdapter> _executor_adapter;
  std::vector<std::unique_ptr<lrvx::cxx_adapters::PyExecutionListenerCxxAdapter>>
      _listener_adapters;
  // Pre-trade gate adapters. Owned so they outlive the
  // runner's non-owning IRiskManager / IKillSwitch / IOrderValidator
  // / IPnLTracker pointers. Replaced on every set_* call.
  std::unique_ptr<lrvx::cxx_adapters::PyRiskManagerCxxAdapter> _risk_adapter;
  std::unique_ptr<lrvx::cxx_adapters::PyKillSwitchCxxAdapter> _kill_adapter;
  std::unique_ptr<lrvx::cxx_adapters::PyOrderValidatorCxxAdapter> _validator_adapter;
  std::unique_ptr<lrvx::cxx_adapters::PyPnLTrackerCxxAdapter> _pnl_adapter;

  std::optional<double> _initialCapital;
  lrvx::RunnerFillSettings _fill;
  std::vector<py::object> _latencyOwners;
  // Kept alive by set_venue_stack().
  lrvx::VenueStack* _stack{nullptr};

  // set_executor / set_venue_stack route orders to an executor this runner
  // did not configure, so slippage and latency given to the constructor would
  // silently stop applying. Refuse the combination instead.
  void refuseExternalExecutor(const char* method, bool takesLatency = false) const
  {
    lrvx::RunnerFillSettings unused = _fill;
    if (takesLatency)
    {
      unused.latency = nullptr;
    }
    if (unused.customized())
    {
      throw lrvx::LrvxError(
          "E_VAL_002",
          std::string("BacktestRunner.") + method +
              ": this runner was built with slippage or latency settings, which apply to the "
              "built-in executor only; the attached executor would not use them. Configure "
              "the external executor itself and build the runner without those keywords.");
    }
  }

  bool receives() const
  {
    return _runner->config().strategyTime == lrvx::StrategyTime::Receive;
  }

  void refuseReceive(const char* method) const
  {
    if (receives())
    {
      throw lrvx::LrvxError(
          "E_VAL_002",
          std::string("BacktestRunner.") + method +
              ": strategy_time='receive' is for run_tape and run_tapes, which have records that "
              "can be delayed one by one. Build the runner without it here.");
    }
  }

  // VOLUME_IMPACT divides by the visible level size. Bars and trade-only
  // replays carry no book, so the model would produce no slippage at all.
  void refuseWithoutDepth(const char* method) const
  {
    if (_fill.slippageModel == SlippageModel::VOLUME_IMPACT)
    {
      throw lrvx::LrvxError(
          "E_VAL_002",
          std::string("BacktestRunner.") + method +
              ": slippage_model='volume_impact' needs book depth, and this replay has none "
              "(bars and trade-only data report no level sizes), so it would add no slippage. "
              "Use fixed_ticks or fixed_bps here, or volume_impact with run_tape on a tape "
              "that records the book.");
    }
  }

  // Nothing named: the caller's default.
  static bool unnamed(const SymbolArg& symbol)
  {
    const auto* name = std::get_if<std::string>(&symbol);
    return name != nullptr && name->empty();
  }

  // The symbol run_ohlcv and run_bars replay for: the one given, or without
  // one the registry's first symbol.
  uint32_t resolveRunSymbol(const SymbolArg& symbol) const
  {
    if (!unnamed(symbol))
    {
      return registeredSymbol(*_reg, symbol);
    }
    const auto all = _reg->getAllSymbols();
    return all.empty() ? 0 : all.front().id;
  }

  py::object runBars(std::vector<OhlcvBacktestReader::Bar> bars)
  {
    if (!_host)
    {
      throw lrvx::LrvxError(
          "E_RUN_001",
          "BacktestRunner.run_*() called before set_strategy(). "
          "Attach a strategy with set_strategy(MyStrategy()) first.");
    }
    OhlcvBacktestReader reader(std::move(bars));
    refuseAccount();
    BacktestResult result = runWithoutGil([&](BacktestRunner& r)
                                          { return r.run(reader); });
    return statsToDict(std::move(result));
  }

  static std::vector<OhlcvBacktestReader::Bar> loadCsv(const std::string& path, uint32_t id)
  {
    std::vector<OhlcvBacktestReader::Bar> bars;
    util::readOhlcvCsv(path, util::CsvColumns::CloseOnly,
                       [&](const util::OhlcvCsvRow& row)
                       { bars.push_back({row.timestampNs, Price::fromDouble(row.close).raw(), id}); });
    return bars;
  }

  static std::string inferSymbol(const std::string& path)
  {
    auto pos = path.find_last_of('/');
    std::string name = pos != std::string::npos ? path.substr(pos + 1) : path;
    auto dot = name.find('.');
    if (dot != std::string::npos)
    {
      name = name.substr(0, dot);
    }
    for (const char* suf : {"_1m", "_5m", "_15m", "_1h", "_4h", "_1d"})
    {
      size_t sl = std::strlen(suf);
      if (name.size() > sl && name.substr(name.size() - sl) == suf)
      {
        name = name.substr(0, name.size() - sl);
        break;
      }
    }
    for (auto& c : name)
    {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return name;
  }
};

}  // namespace

// Convert a Python value (Symbol or int) to a symbol id.
inline uint32_t symId(const py::object& o)
{
  if (py::hasattr(o, "id"))
  {
    return o.attr("id").cast<uint32_t>();
  }
  return o.cast<uint32_t>();
}

// The same for a call that names a symbol of `registry`: its name works too.
// It is looked up on every call, so a feed passes the Symbol or the id.
inline uint32_t symId(const py::object& o, const SymbolRegistry& registry)
{
  return py::isinstance<py::str>(o) ? registeredSymbol(registry, o.cast<std::string>()) : symId(o);
}

// Convert a list of Python values (Symbol or int) to symbol ids.
inline std::vector<uint32_t> symIds(const py::list& lst)
{
  std::vector<uint32_t> ids;
  ids.reserve(lst.size());
  for (auto item : lst)
  {
    ids.push_back(symId(item.cast<py::object>()));
  }
  return ids;
}

namespace
{

constexpr std::array<std::string_view, 4> kInstrumentTypeNames{"spot", "future", "inverse", "option"};
constexpr std::array<std::string_view, 2> kOptionTypeNames{"call", "put"};
static_assert(kInstrumentTypeNames[static_cast<size_t>(InstrumentType::Spot)] == "spot");
static_assert(kInstrumentTypeNames[static_cast<size_t>(InstrumentType::Future)] == "future");
static_assert(kInstrumentTypeNames[static_cast<size_t>(InstrumentType::Inverse)] == "inverse");
static_assert(kInstrumentTypeNames[static_cast<size_t>(InstrumentType::Option)] == "option");
static_assert(kOptionTypeNames[static_cast<size_t>(OptionType::CALL)] == "call");
static_assert(kOptionTypeNames[static_cast<size_t>(OptionType::PUT)] == "put");

template <typename Enum, size_t N>
Enum parseSymbolType(std::string_view name, const std::array<std::string_view, N>& names,
                     const char* error)
{
  const auto it = std::ranges::find(names, name);
  if (it == names.end())
  {
    throw py::value_error(error);
  }
  return static_cast<Enum>(it - names.begin());
}

InstrumentType parseInstrumentType(std::string_view name)
{
  return parseSymbolType<InstrumentType>(name, kInstrumentTypeNames,
                                         "instrument_type must be one of: spot, future, inverse, option");
}

std::optional<OptionType> parseOptionType(const std::optional<std::string>& name)
{
  if (!name)
  {
    return std::nullopt;
  }
  return parseSymbolType<OptionType>(*name, kOptionTypeNames, "option_type must be one of: call, put");
}

std::optional<Price> symbolStrike(const std::optional<double>& strike, const char* name)
{
  if (!strike)
  {
    return std::nullopt;
  }
  if (!std::isfinite(*strike))
  {
    throw py::value_error(std::string(name) + " must be finite");
  }
  // Both ends of the Price range round outward when expressed as a double.
  constexpr double kStrikeLimit =
      -static_cast<double>(std::numeric_limits<int64_t>::min()) / Price::Scale;
  if (std::abs(*strike) >= kStrikeLimit)
  {
    throw py::value_error(std::string(name) + " is outside the Price range");
  }
  return Price::fromDouble(*strike);
}

std::optional<TimePoint> symbolExpiry(const std::optional<int64_t>& expiryNs)
{
  // The registry persists the Unix nanosecond count directly in its TimePoint.
  return expiryNs ? std::optional{TimePoint(std::chrono::nanoseconds(*expiryNs))} : std::nullopt;
}

struct PySymbol
{
  uint32_t id;
  std::string exchange;
  std::string name;
  double tick_size;
  // The declared quantity step; None when the symbol was registered without.
  std::optional<double> lot_size;
  std::string instrument_type;
  std::optional<std::string> underlying;
  std::optional<double> strike;
  std::optional<int64_t> expiry_ns;
  std::optional<std::string> option_type;

  static PySymbol fromInfo(const lrvx::SymbolInfo& info)
  {
    return {
        info.id,
        info.exchange,
        info.symbol,
        info.tickSize.toDouble(info.priceScale),
        info.lotSize.raw() > 0 ? std::optional{info.lotSize.toDouble(info.qtyScale)} : std::nullopt,
        std::string(kInstrumentTypeNames.at(static_cast<size_t>(info.type))),
        info.underlying,
        info.strike ? std::optional{info.strike->toDouble()} : std::nullopt,
        info.expiry ? std::optional<int64_t>{std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 info.expiry->time_since_epoch())
                                                 .count()}
                    : std::nullopt,
        info.optionType
            ? std::optional<std::string>{kOptionTypeNames.at(static_cast<size_t>(*info.optionType))}
            : std::nullopt,
    };
  }

  std::string repr() const
  {
    return "Symbol(" + exchange + ":" + name +
           ", id=" + std::to_string(id) + ")";
  }
};

// The tick or the lot of a symbol: finite, inside the range of T, and still above
// zero after it is stored as one.
template <typename T>
T symbolStep(double value, const char* argument, const char* kind)
{
  constexpr double kLimit =
      -static_cast<double>(std::numeric_limits<int64_t>::min()) / T::Scale;
  if (std::isfinite(value) && value < kLimit)
  {
    const T step = T::fromDouble(value);
    if (step.raw() > 0)
    {
      return step;
    }
  }
  std::ostringstream message;
  message << "add_symbol: " << argument << " must be a positive " << kind << ", got " << value;
  throw py::value_error(message.str());
}

PySymbol addPySymbol(SymbolRegistry& reg, const std::string& exchange, const std::string& symbol,
                     std::optional<double> tickSize, std::optional<double> lotSize,
                     const std::string& instrumentType, const std::optional<std::string>& underlying,
                     std::optional<double> strike, std::optional<int64_t> expiryNs,
                     const std::optional<std::string>& optionType)
{
  lrvx::SymbolInfo info;
  info.exchange = exchange;
  info.symbol = symbol;
  if (tickSize)
  {
    info.tickSize = symbolStep<Price>(*tickSize, "tick_size", "price");
    info.tickSizeKnown = true;
  }
  if (lotSize)
  {
    info.lotSize = symbolStep<Quantity>(*lotSize, "lot_size", "quantity");
  }
  info.type = parseInstrumentType(instrumentType);
  info.underlying = underlying;
  info.strike = symbolStrike(strike, "strike");
  info.expiry = symbolExpiry(expiryNs);
  info.optionType = parseOptionType(optionType);
  if (info.type == InstrumentType::Option)
  {
    if (!info.strike || !info.expiry || !info.optionType)
    {
      throw py::value_error("add_symbol: an option requires strike, expiry_ns, and option_type");
    }
  }
  else if (info.strike || info.optionType)
  {
    throw py::value_error("add_symbol: strike and option_type are only valid for options");
  }

  info.id = reg.registerSymbol(info);
  auto result = PySymbol::fromInfo(reg.getSymbolInfo(info.id).value_or(info));
  // Keep the original return values for tick and lot when a name is re-added.
  result.tick_size = info.tickSize.toDouble();
  result.lot_size = lotSize ? std::optional{info.lotSize.toDouble()} : std::nullopt;
  return result;
}

std::vector<PySymbol> findPySymbols(
    const SymbolRegistry& reg, std::optional<std::string> exchange,
    std::optional<std::string> underlying, const std::optional<std::string>& instrumentType,
    const std::optional<std::string>& optionType, std::optional<double> strikeMin,
    std::optional<double> strikeMax, std::optional<int64_t> expiryFromNs,
    std::optional<int64_t> expiryToNs)
{
  const SymbolFilter filter{
      .exchange = std::move(exchange),
      .underlying = std::move(underlying),
      .instrumentType = instrumentType ? std::optional{parseInstrumentType(*instrumentType)}
                                       : std::nullopt,
      .optionType = parseOptionType(optionType),
      .strikeMin = symbolStrike(strikeMin, "strike_min"),
      .strikeMax = symbolStrike(strikeMax, "strike_max"),
      .expiryFrom = symbolExpiry(expiryFromNs),
      .expiryTo = symbolExpiry(expiryToNs),
  };
  const auto found = reg.findSymbols(filter);
  std::vector<PySymbol> result;
  result.reserve(found.size());
  for (const auto& info : found)
  {
    result.push_back(PySymbol::fromInfo(info));
  }
  return result;
}

}  // namespace

inline void bindStrategy(py::module_& m)
{
  py::class_<PySymbol>(m, "Symbol")
      .def_readonly("id", &PySymbol::id)
      .def_readonly("exchange", &PySymbol::exchange)
      .def_readonly("name", &PySymbol::name)
      .def_readonly("tick_size", &PySymbol::tick_size)
      .def_readonly("lot_size", &PySymbol::lot_size, "The quantity step the symbol was registered with, or None.")
      .def_readonly("instrument_type", &PySymbol::instrument_type)
      .def_readonly("underlying", &PySymbol::underlying)
      .def_readonly("strike", &PySymbol::strike)
      .def_readonly("expiry_ns", &PySymbol::expiry_ns)
      .def_readonly("option_type", &PySymbol::option_type)
      .def("__repr__", &PySymbol::repr)
      .def("__str__", &PySymbol::repr)
      .def("__int__", [](const PySymbol& s)
           { return static_cast<int>(s.id); })
      .def("__index__", [](const PySymbol& s)
           { return static_cast<int>(s.id); })
      // A symbol equals another one with the same id and an integer with the value
      // of its id. is_operator gives NotImplemented for anything else, so Python
      // asks the other object (a numpy array compares its elements) and then
      // answers False.
      .def("__eq__", [](const PySymbol& a, const PySymbol& b)
           { return a.id == b.id; }, py::is_operator())
      .def("__eq__", [](const PySymbol& a, std::int64_t id)
           { return static_cast<std::int64_t>(a.id) == id; }, py::arg().noconvert(), py::is_operator())
      // The hash of the id as a Python int: a symbol and its id are equal, so
      // they have to find the same entry of a dictionary.
      .def("__hash__", [](const PySymbol& s)
           { return py::hash(py::int_(s.id)); });

  py::class_<SymbolRegistry>(m, "SymbolRegistry")
      .def(py::init<>())
      // tick_size is the venue's price increment; a backtest refuses orders
      // priced off it. Left out, the symbol gets a 0.01 tick for its book and
      // order prices are not checked. lot_size is the venue's quantity step;
      // a backtest refuses an order whose quantity is not a whole number of
      // it. Left out, quantities are not checked.
      .def("add_symbol", &addPySymbol, py::arg("exchange"), py::arg("symbol"),
           py::arg("tick_size") = py::none(), py::arg("lot_size") = py::none(), py::kw_only(),
           py::arg("instrument_type") = "spot", py::arg("underlying") = py::none(),
           py::arg("strike") = py::none(), py::arg("expiry_ns") = py::none(),
           py::arg("option_type") = py::none(),
           "Register a symbol. A backtest rejects orders off a supplied tick_size or lot_size. "
           "An option requires strike, expiry_ns (Unix nanoseconds), and option_type.")
      .def("find_symbols", &findPySymbols, py::kw_only(), py::arg("exchange") = py::none(),
           py::arg("underlying") = py::none(), py::arg("instrument_type") = py::none(),
           py::arg("option_type") = py::none(), py::arg("strike_min") = py::none(),
           py::arg("strike_max") = py::none(), py::arg("expiry_from_ns") = py::none(),
           py::arg("expiry_to_ns") = py::none(),
           "Find symbols matching all supplied filters, with inclusive ranges and exact names. "
           "Sort by expiry, strike, option type (call before put), and id, with missing values first.")
      .def("tick_size", [](const SymbolRegistry& reg, uint32_t symbol) -> double
           {
            const auto info = reg.getSymbolInfo(symbol);
            if (!info)
            {
              throw py::value_error("tick_size: symbol id " + std::to_string(symbol) + " is not registered");
            }
            return info->tickSize.toDouble(); }, py::arg("symbol"), "The price tick the entry holds now: the one given to add_symbol, one a connector read from the venue and applied since, or the 0.01 a symbol registered without a tick gets for its book. See tick_size_declared.")
      .def("tick_size_declared", [](const SymbolRegistry& reg, uint32_t symbol) -> bool
           {
            const auto info = reg.getSymbolInfo(symbol);
            if (!info)
            {
              throw py::value_error("tick_size_declared: symbol id " + std::to_string(symbol) + " is not registered");
            }
            return orderTickRaw(*info) != 0; }, py::arg("symbol"), "True when order prices on the symbol are checked against tick_size: a tick was given at registration or applied from the venue.")
      .def("lot_size", [](const SymbolRegistry& reg, uint32_t symbol) -> std::optional<double>
           {
            const auto info = reg.getSymbolInfo(symbol);
            if (!info)
            {
              throw py::value_error("lot_size: symbol id " + std::to_string(symbol) + " is not registered");
            }
            const int64_t lot = orderLotRaw(*info);
            if (lot == 0)
            {
              return std::nullopt;
            }
            return Quantity::fromRaw(lot).toDouble(); }, py::arg("symbol"), "The quantity step the entry holds now (given to add_symbol or applied from the venue), or None when it declares none and quantities are not checked.")
      .def("symbol_count", &SymbolRegistry::size);

  py::class_<PyTradeData>(m, "TradeData")
      .def(py::init<>())
      .def_readwrite("symbol", &PyTradeData::symbol)
      .def_readwrite("symbol_name", &PyTradeData::symbol_name)
      .def_readwrite("price", &PyTradeData::price)
      .def_readwrite("quantity", &PyTradeData::quantity)
      .def_readwrite("is_buy", &PyTradeData::is_buy)
      .def_readwrite("side", &PyTradeData::side)
      .def_readwrite("timestamp_ns", &PyTradeData::timestamp_ns)
      .def_readwrite("exchange_ts_ns", &PyTradeData::exchange_ts_ns);

  py::class_<PyBarData>(m, "BarData")
      .def(py::init<>())
      .def_readwrite("symbol", &PyBarData::symbol)
      .def_readwrite("symbol_name", &PyBarData::symbol_name)
      .def_readwrite("bar_type", &PyBarData::bar_type)
      .def_readwrite("bar_type_param", &PyBarData::bar_type_param)
      .def_readwrite("open", &PyBarData::open)
      .def_readwrite("high", &PyBarData::high)
      .def_readwrite("low", &PyBarData::low)
      .def_readwrite("close", &PyBarData::close)
      .def_readwrite("volume", &PyBarData::volume)
      .def_readwrite("buy_volume", &PyBarData::buy_volume)
      .def_readwrite("start_time_ns", &PyBarData::start_time_ns)
      .def_readwrite("end_time_ns", &PyBarData::end_time_ns)
      .def_readwrite("close_reason", &PyBarData::close_reason);

  py::class_<PySymbolCtx>(m, "SymbolContext")
      .def(py::init<>())
      .def_readwrite("symbol_id", &PySymbolCtx::symbol_id)
      .def_readwrite("symbol", &PySymbolCtx::symbol)
      .def_readwrite("position", &PySymbolCtx::position)
      .def_readwrite("last_trade_price", &PySymbolCtx::last_trade_price)
      .def_readwrite("best_bid", &PySymbolCtx::best_bid)
      .def_readwrite("best_ask", &PySymbolCtx::best_ask)
      .def_readwrite("mid_price", &PySymbolCtx::mid_price)
      .def_readwrite("unrealized_pnl", &PySymbolCtx::unrealized_pnl)
      .def_readwrite("last_update_ns", &PySymbolCtx::last_update_ns)
      .def_readwrite("last_touch_ns", &PySymbolCtx::last_touch_ns)
      .def_readwrite("entry_price", &PySymbolCtx::entry_price,
                     "Quantity-weighted average entry of the open position: an add moves it, "
                     "a partial close leaves it, a flip sets it to the flipping fill's price. "
                     "None when flat.")
      .def_readwrite("bars_in_position", &PySymbolCtx::bars_in_position,
                     "Bar callbacks received while holding the current position, the bar on "
                     "which it is first seen counting as 1; 0 when flat, 1 again after a flip.")
      .def("book_spread", &PySymbolCtx::book_spread)
      .def("is_long", &PySymbolCtx::is_long)
      .def("is_short", &PySymbolCtx::is_short)
      .def("is_flat", &PySymbolCtx::is_flat);

  py::class_<PyOrderEventData>(m, "OrderEventData")
      .def_readwrite("order_id", &PyOrderEventData::order_id)
      .def_readwrite("symbol_id", &PyOrderEventData::symbol_id)
      .def_readwrite("side", &PyOrderEventData::side)
      .def_readwrite("order_type", &PyOrderEventData::order_type)
      .def_readwrite("status", &PyOrderEventData::status)
      .def_readwrite("fill_qty", &PyOrderEventData::fill_qty)
      .def_readwrite("fill_price", &PyOrderEventData::fill_price)
      .def_readwrite("exchange_ts_ns", &PyOrderEventData::exchange_ts_ns)
      .def_readwrite("reject_reason", &PyOrderEventData::reject_reason)
      .def_readwrite("queue_ahead", &PyOrderEventData::queue_ahead)
      .def_readwrite("queue_total", &PyOrderEventData::queue_total)
      .def_readwrite("submitted_at_ns", &PyOrderEventData::submitted_at_ns)
      .def_readwrite("accepted_at_ns", &PyOrderEventData::accepted_at_ns)
      .def_readwrite("first_fill_at_ns", &PyOrderEventData::first_fill_at_ns)
      .def_readwrite("last_fill_at_ns", &PyOrderEventData::last_fill_at_ns)
      .def_readwrite("canceled_at_ns", &PyOrderEventData::canceled_at_ns)
      .def_readwrite("rejected_at_ns", &PyOrderEventData::rejected_at_ns)
      .def_readwrite("triggered_at_ns", &PyOrderEventData::triggered_at_ns)
      .def_readwrite("expired_at_ns", &PyOrderEventData::expired_at_ns)
      .def_readwrite("is_maker", &PyOrderEventData::is_maker)
      .def_readwrite("fill_role", &PyOrderEventData::fill_role)
      .def_readwrite("market_position", &PyOrderEventData::market_position)
      .def_readwrite("distance_to_best_ticks", &PyOrderEventData::distance_to_best_ticks);

  py::class_<PyStrategyBase>(m, "Strategy")
      .def(py::init([](py::list symbols)
                    { return std::make_unique<PyStrategyBase>(symIds(symbols)); }),
           py::arg("symbols"))
      .def("on_trade", &PyStrategyBase::on_trade, py::arg("ctx"), py::arg("trade"))
      .def("on_book_update", &PyStrategyBase::on_book_update, py::arg("ctx"))
      .def("on_touch", &PyStrategyBase::on_touch, py::arg("ctx"))
      .def("on_bar", &PyStrategyBase::on_bar, py::arg("ctx"), py::arg("bar"))
      .def("on_fill", &PyStrategyBase::on_fill, py::arg("ctx"), py::arg("event"))
      .def("on_order_update", &PyStrategyBase::on_order_update, py::arg("ctx"), py::arg("event"))
      .def("on_queue_position_change", &PyStrategyBase::on_queue_position_change,
           py::arg("ctx"), py::arg("event"))
      .def("on_market_position_change",
           &PyStrategyBase::on_market_position_change,
           py::arg("ctx"), py::arg("event"))
      .def("on_start", &PyStrategyBase::on_start)
      .def("on_stop", &PyStrategyBase::on_stop)
      .def("emit_market_buy", &PyStrategyBase::emit_market_buy, py::arg("symbol"),
           py::arg("quantity"))
      .def("emit_market_sell", &PyStrategyBase::emit_market_sell, py::arg("symbol"),
           py::arg("quantity"))
      .def("emit_limit_buy", &PyStrategyBase::emit_limit_buy, py::arg("symbol"), py::arg("price"),
           py::arg("quantity"))
      .def("emit_limit_sell", &PyStrategyBase::emit_limit_sell, py::arg("symbol"),
           py::arg("price"), py::arg("quantity"))
      .def("emit_cancel", &PyStrategyBase::emit_cancel, py::arg("order_id"))
      .def("emit_cancel_all", &PyStrategyBase::emit_cancel_all, py::arg("symbol"))
      .def("emit_modify", &PyStrategyBase::emit_modify, py::arg("order_id"),
           py::arg("new_price"), py::arg("new_quantity"))
      .def("emit_stop_market", &PyStrategyBase::emit_stop_market, py::arg("symbol"),
           py::arg("side"), py::arg("trigger"), py::arg("quantity"))
      .def("emit_stop_limit", &PyStrategyBase::emit_stop_limit, py::arg("symbol"),
           py::arg("side"), py::arg("trigger"), py::arg("limit_price"), py::arg("quantity"))
      .def("emit_take_profit_market", &PyStrategyBase::emit_take_profit_market,
           py::arg("symbol"), py::arg("side"), py::arg("trigger"), py::arg("quantity"))
      .def("emit_take_profit_limit", &PyStrategyBase::emit_take_profit_limit, py::arg("symbol"),
           py::arg("side"), py::arg("trigger"), py::arg("limit_price"), py::arg("quantity"))
      .def("emit_trailing_stop", &PyStrategyBase::emit_trailing_stop, py::arg("symbol"),
           py::arg("side"), py::arg("offset"), py::arg("quantity"))
      .def("emit_trailing_stop_percent", &PyStrategyBase::emit_trailing_stop_percent,
           py::arg("symbol"), py::arg("side"), py::arg("callback_bps"), py::arg("quantity"))
      .def("emit_provide_liquidity", &PyStrategyBase::emit_provide_liquidity, py::arg("pool"),
           py::arg("price_lower"), py::arg("price_upper"), py::arg("liquidity"))
      .def("emit_withdraw_liquidity", &PyStrategyBase::emit_withdraw_liquidity, py::arg("pool"),
           py::arg("liquidity"))
      .def("emit_limit_buy_tif", &PyStrategyBase::emit_limit_buy_tif, py::arg("symbol"),
           py::arg("price"), py::arg("quantity"), py::arg("tif") = "gtc")
      .def("emit_limit_sell_tif", &PyStrategyBase::emit_limit_sell_tif, py::arg("symbol"),
           py::arg("price"), py::arg("quantity"), py::arg("tif") = "gtc")
      .def("emit_close_position", &PyStrategyBase::emit_close_position, py::arg("symbol"))
      .def("get_order_status", &PyStrategyBase::get_order_status, py::arg("order_id"))
      .def("position", &PyStrategyBase::position, py::arg("symbol") = py::none())
      .def("ctx", &PyStrategyBase::ctx, py::arg("symbol") = py::none())
      .def_property_readonly("symbols", &PyStrategyBase::symbols)
      // Ergonomic API: symbols by name, number or Symbol; kwargs; no emit_ prefix
      .def("market_buy", &PyStrategyBase::market_buy, py::arg("qty"),
           py::arg("symbol") = py::none())
      .def("market_sell", &PyStrategyBase::market_sell, py::arg("qty"),
           py::arg("symbol") = py::none())
      .def("limit_buy", &PyStrategyBase::limit_buy, py::arg("price"), py::arg("qty"),
           py::arg("symbol") = py::none(), py::arg("tif") = "gtc")
      .def("limit_sell", &PyStrategyBase::limit_sell, py::arg("price"), py::arg("qty"),
           py::arg("symbol") = py::none(), py::arg("tif") = "gtc")
      .def("stop_market", &PyStrategyBase::stop_market, py::arg("side"), py::arg("trigger"),
           py::arg("qty"), py::arg("symbol") = py::none())
      .def("stop_limit", &PyStrategyBase::stop_limit, py::arg("side"), py::arg("trigger"),
           py::arg("limit_price"), py::arg("qty"), py::arg("symbol") = py::none())
      .def("take_profit_market", &PyStrategyBase::take_profit_market, py::arg("side"),
           py::arg("trigger"), py::arg("qty"), py::arg("symbol") = py::none())
      .def("take_profit_limit", &PyStrategyBase::take_profit_limit, py::arg("side"),
           py::arg("trigger"), py::arg("limit_price"), py::arg("qty"),
           py::arg("symbol") = py::none())
      .def("trailing_stop", &PyStrategyBase::trailing_stop, py::arg("side"), py::arg("offset"),
           py::arg("qty"), py::arg("symbol") = py::none())
      .def("trailing_stop_percent", &PyStrategyBase::trailing_stop_percent, py::arg("side"),
           py::arg("callback_bps"), py::arg("qty"), py::arg("symbol") = py::none())
      .def("close_position", &PyStrategyBase::close_position, py::arg("symbol") = py::none())
      .def("cancel_order", &PyStrategyBase::cancel_order, py::arg("order_id"))
      .def("cancel_all_orders", &PyStrategyBase::cancel_all_orders,
           py::arg("symbol") = py::none())
      .def("modify_order", &PyStrategyBase::modify_order, py::arg("order_id"),
           py::arg("new_price"), py::arg("new_qty"))
      .def("pos", &PyStrategyBase::pos, py::arg("symbol") = py::none())
      .def("last_price", &PyStrategyBase::last_price, py::arg("symbol") = py::none())
      .def("best_bid", &PyStrategyBase::best_bid, py::arg("symbol") = py::none())
      .def("best_ask", &PyStrategyBase::best_ask, py::arg("symbol") = py::none())
      .def("mid_price", &PyStrategyBase::mid_price, py::arg("symbol") = py::none())
      .def("entry_price", &PyStrategyBase::entry_price, py::arg("symbol") = py::none(),
           "Quantity-weighted average entry of the symbol's open position, as "
           "ctx.entry_price reads it; None when flat.")
      .def("bars_in_position", &PyStrategyBase::bars_in_position,
           py::arg("symbol") = py::none(),
           "Bar callbacks received while holding the symbol's current position, as "
           "ctx.bars_in_position reads it; 0 when flat.")
      .def("order_status", &PyStrategyBase::order_status, py::arg("order_id"))
      .def("last_closed_bar", &PyStrategyBase::last_closed_bar,
           py::arg("symbol_id"), py::arg("bar_type") = int64_t{0}, py::arg("param") = uint64_t{0},
           "Return the last closed bar for (symbol, bar_type, param) or "
           "None if no bar of that timeframe has been emitted yet. "
           "bar_type: 0=Time, 1=Tick, 2=Volume, 3=Renko, 4=Range, "
           "5=HeikinAshi, 6=BpsRange. param: time bar interval in "
           "nanoseconds, the tick count, or for volume, Renko and range "
           "bars the threshold as a raw value (threshold * 10**8), as in "
           "the bar's bar_type_param. A bar_type outside 0..6 raises "
           "LrvxError E_VAL_002.")
      .def("last_n_closed_bars", &PyStrategyBase::last_n_closed_bars,
           py::arg("symbol_id"), py::arg("bar_type"), py::arg("param"), py::arg("n"),
           "Return the most recent up to n closed bars for the given "
           "(symbol, timeframe), oldest first. Returns an empty list "
           "until the aggregator has emitted at least one bar. A bar_type "
           "outside 0..6 raises LrvxError E_VAL_002.")
      .def("bar_ring_capacity", &PyStrategyBase::bar_ring_capacity)
      .def("set_bar_ring_capacity", &PyStrategyBase::set_bar_ring_capacity, py::arg("n"),
           "Set how many closed bars each (symbol, timeframe) ring keeps; "
           "0 is taken as 1. Lowering it trims every ring to its newest "
           "bars at once; raising it keeps the bars held. A capacity above "
           "4294967295 raises LrvxError E_VAL_002 and leaves it unchanged.")
      .def_property_readonly("symbol_names", &PyStrategyBase::symbol_names)
      .def_property_readonly("primary_symbol_name", &PyStrategyBase::primary_symbol_name);

  py::class_<PySignal>(m, "Signal")
      .def(py::init<>())
      .def_readwrite("order_id", &PySignal::order_id)
      .def_readwrite("symbol", &PySignal::symbol)
      .def_readwrite("side", &PySignal::side)
      .def_readwrite("order_type", &PySignal::order_type)
      .def_readwrite("price", &PySignal::price)
      .def_readwrite("quantity", &PySignal::quantity)
      .def_readwrite("trigger_price", &PySignal::trigger_price)
      .def_readwrite("trailing_offset", &PySignal::trailing_offset)
      .def_readwrite("trailing_bps", &PySignal::trailing_bps)
      .def_readwrite("new_price", &PySignal::new_price)
      .def_readwrite("new_quantity", &PySignal::new_quantity)
      .def_readwrite("range_lower", &PySignal::range_lower)
      .def_readwrite("range_upper", &PySignal::range_upper)
      .def_readwrite("liquidity", &PySignal::liquidity)
      .def_readwrite("time_in_force", &PySignal::time_in_force,
                     "\"gtc\", \"ioc\", \"fok\", \"gtd\" or \"post_only\". \"gtc\" on a signal "
                     "that places no order.")
      .def_readwrite("reduce_only", &PySignal::reduce_only,
                     "The order may only make the position smaller. close_position() sets it.")
      .def_readwrite("post_only", &PySignal::post_only,
                     "The order may only rest, never take. True as well when time_in_force is "
                     "\"post_only\".");

  // ── Extension-hook base classes (users subclass these) ──────────────

  py::class_<lrvx::PyPnLTracker,
             std::shared_ptr<lrvx::PyPnLTracker>>(m, "PnLTracker")
      .def(py::init<>())
      .def("on_signal", &lrvx::PyPnLTracker::on_signal, py::arg("signal"));

  py::class_<lrvx::PyStorageSink,
             std::shared_ptr<lrvx::PyStorageSink>>(m, "StorageSink")
      .def(py::init<>())
      .def("store", &lrvx::PyStorageSink::store, py::arg("signal"));

  py::class_<lrvx::PyRiskManager,
             std::shared_ptr<lrvx::PyRiskManager>>(m, "RiskManager")
      .def(py::init<>())
      .def("allow", &lrvx::PyRiskManager::allow, py::arg("signal"));

  py::class_<lrvx::PyKillSwitch,
             std::shared_ptr<lrvx::PyKillSwitch>>(m, "KillSwitch")
      .def(py::init<>())
      .def("check", &lrvx::PyKillSwitch::check, py::arg("signal"));

  py::class_<lrvx::PyOrderValidator,
             std::shared_ptr<lrvx::PyOrderValidator>>(m, "OrderValidator")
      .def(py::init<>())
      .def("validate", &lrvx::PyOrderValidator::validate, py::arg("signal"));

  py::class_<lrvx::PyMarketDataRecorderHook,
             std::shared_ptr<lrvx::PyMarketDataRecorderHook>>(
      m, "MarketDataRecorderHook")
      .def(py::init<>())
      .def("on_trade", &lrvx::PyMarketDataRecorderHook::on_trade)
      .def("on_book_update", &lrvx::PyMarketDataRecorderHook::on_book_update,
           py::arg("symbol"), py::arg("is_snapshot"), py::arg("bids"),
           py::arg("asks"), py::arg("ts_ns"))
      .def("on_book_top", &lrvx::PyMarketDataRecorderHook::on_book_top,
           "A top-of-book frame: bid / ask are (price, qty), or None for an "
           "empty side. Called only when a subclass defines it; snapshots and "
           "deltas keep going to on_book_update.",
           py::arg("symbol"), py::arg("bid"), py::arg("ask"), py::arg("ts_ns"))
      .def("on_start", &lrvx::PyMarketDataRecorderHook::on_start)
      .def("on_stop", &lrvx::PyMarketDataRecorderHook::on_stop);

  py::class_<lrvx::PyOrder>(m, "Order")
      .def(py::init<>())
      .def_readwrite("id", &lrvx::PyOrder::id)
      .def_readwrite("client_order_id", &lrvx::PyOrder::client_order_id)
      .def_readwrite("symbol", &lrvx::PyOrder::symbol)
      .def_readwrite("strategy_id", &lrvx::PyOrder::strategy_id)
      .def_readwrite("order_tag", &lrvx::PyOrder::order_tag)
      .def_readwrite("side", &lrvx::PyOrder::side)
      .def_readwrite("order_type", &lrvx::PyOrder::order_type)
      .def_readwrite("time_in_force", &lrvx::PyOrder::time_in_force)
      .def_readwrite("reduce_only", &lrvx::PyOrder::reduce_only)
      .def_readwrite("post_only", &lrvx::PyOrder::post_only)
      .def_readwrite("close_position", &lrvx::PyOrder::close_position)
      .def_readwrite("price", &lrvx::PyOrder::price)
      .def_readwrite("quantity", &lrvx::PyOrder::quantity)
      .def_readwrite("filled_quantity", &lrvx::PyOrder::filled_quantity)
      .def_readwrite("trigger_price", &lrvx::PyOrder::trigger_price)
      .def_readwrite("trailing_offset", &lrvx::PyOrder::trailing_offset)
      .def_readwrite("trailing_bps", &lrvx::PyOrder::trailing_bps,
                     "Callback rate of a percent trailing stop (trailing_stop_percent), in "
                     "basis points; 0 for a trailing stop with a fixed trailing_offset and for "
                     "every other order.")
      .def_readwrite("created_at_ns", &lrvx::PyOrder::created_at_ns)
      .def_readwrite("exchange_ts_ns", &lrvx::PyOrder::exchange_ts_ns);

  py::class_<lrvx::PyExchangeCapabilities>(m, "ExchangeCapabilities")
      .def(py::init<>())
      .def_readwrite("stop_market", &lrvx::PyExchangeCapabilities::stop_market)
      .def_readwrite("stop_limit", &lrvx::PyExchangeCapabilities::stop_limit)
      .def_readwrite("take_profit_market",
                     &lrvx::PyExchangeCapabilities::take_profit_market)
      .def_readwrite("take_profit_limit",
                     &lrvx::PyExchangeCapabilities::take_profit_limit)
      .def_readwrite("trailing_stop", &lrvx::PyExchangeCapabilities::trailing_stop)
      .def_readwrite("iceberg", &lrvx::PyExchangeCapabilities::iceberg)
      .def_readwrite("oco", &lrvx::PyExchangeCapabilities::oco)
      .def_readwrite("gtc", &lrvx::PyExchangeCapabilities::gtc)
      .def_readwrite("ioc", &lrvx::PyExchangeCapabilities::ioc)
      .def_readwrite("fok", &lrvx::PyExchangeCapabilities::fok)
      .def_readwrite("gtd", &lrvx::PyExchangeCapabilities::gtd)
      .def_readwrite("post_only", &lrvx::PyExchangeCapabilities::post_only)
      .def_readwrite("reduce_only", &lrvx::PyExchangeCapabilities::reduce_only)
      .def_readwrite("close_position", &lrvx::PyExchangeCapabilities::close_position)
      .def_readwrite("batch_submit", &lrvx::PyExchangeCapabilities::batch_submit);

  py::class_<lrvx::PyExecutor,
             std::shared_ptr<lrvx::PyExecutor>>(m, "Executor")
      .def(py::init<>())
      .def("submit", &lrvx::PyExecutor::submit, py::arg("order"))
      .def("cancel", &lrvx::PyExecutor::cancel, py::arg("order_id"))
      .def("cancel_all", &lrvx::PyExecutor::cancel_all, py::arg("symbol"))
      .def("replace", &lrvx::PyExecutor::replace, py::arg("old_order_id"),
           py::arg("new_order"))
      .def("submit_oco", &lrvx::PyExecutor::submit_oco, py::arg("order1"),
           py::arg("order2"))
      .def("capabilities", &lrvx::PyExecutor::capabilities)
      .def("on_start", &lrvx::PyExecutor::on_start)
      .def("on_stop", &lrvx::PyExecutor::on_stop);

  py::class_<lrvx::PyExecutionListener,
             std::shared_ptr<lrvx::PyExecutionListener>>(m, "ExecutionListener")
      .def(py::init<>())
      .def("on_submitted", &lrvx::PyExecutionListener::on_submitted)
      .def("on_accepted", &lrvx::PyExecutionListener::on_accepted)
      .def("on_partially_filled", &lrvx::PyExecutionListener::on_partially_filled,
           py::arg("order"), py::arg("fill_qty"))
      .def("on_filled", &lrvx::PyExecutionListener::on_filled)
      .def("on_pending_cancel", &lrvx::PyExecutionListener::on_pending_cancel)
      .def("on_canceled", &lrvx::PyExecutionListener::on_canceled)
      .def("on_expired", &lrvx::PyExecutionListener::on_expired)
      .def("on_rejected", &lrvx::PyExecutionListener::on_rejected,
           py::arg("order"), py::arg("reason"))
      .def("on_replaced", &lrvx::PyExecutionListener::on_replaced,
           py::arg("old_order"), py::arg("new_order"))
      .def("on_pending_trigger", &lrvx::PyExecutionListener::on_pending_trigger)
      .def("on_triggered", &lrvx::PyExecutionListener::on_triggered)
      .def("on_trailing_stop_updated",
           &lrvx::PyExecutionListener::on_trailing_stop_updated,
           py::arg("order"), py::arg("new_trigger"));

  m.def("set_log_callback", &lrvx::setPythonLogCallback, py::arg("callback"),
        "Install a Python callable as the global log sink. Pass None to "
        "detach. Callable receives (level: int, msg: str); level: 0=info, "
        "1=warn, 2=error. The binding detaches it automatically at "
        "interpreter shutdown.");

  // The sink is a Python callable held for the whole process. Detach it while the interpreter is still up, or shutdown
  // releases it afterwards and the process crashes on exit.
  py::module_::import("atexit").attr("register")(
      py::cpp_function(&lrvx::logCallbackTeardown));

  py::class_<PyRunner>(m, "Runner")
      .def(py::init([](SymbolRegistry* reg, py::object on_signal, bool threaded)
                    { return std::make_unique<PyRunner>(reg, std::move(on_signal), threaded); }),
           py::arg("registry").none(false), py::arg("on_signal"), py::arg("threaded") = false,
           py::keep_alive<1, 2>())
      .def("add_strategy", &PyRunner::add_strategy, py::arg("strategy").none(false),
           py::keep_alive<1, 2>(),
           "Attach a strategy. Before start() or after stop(): LrvxError E_VAL_002 in between.")
      .def("replace_strategy", &PyRunner::replace_strategy,
           py::arg("index"), py::arg("strategy").none(false), py::keep_alive<1, 3>(),
           "Swap the strategy at `index` while the runner goes on: on_stop of the old one, then "
           "on_start of the new one. Subscriptions, orders and positions stay. Market data that "
           "other threads bring in between is kept, and a thread of the runner hands it to the "
           "new strategy after its on_start; order events are delivered at once. Before start() "
           "and after stop() only the object changes and neither is called. LrvxError E_VAL_002 "
           "when the new strategy has other symbols than the old one, or while another thread is "
           "replacing the same strategy.")
      .def("start", &PyRunner::start,
           "Start the runner. Does nothing while it runs. LrvxError E_VAL_002 from the moment "
           "stop() is called until it has returned, also in on_stop.")
      .def("stop", &PyRunner::stop,
           "Stop the runner: wait for the callbacks in progress, then call on_stop, each "
           "strategy's last callback unless another thread goes on reporting order events. A "
           "callback must not wait for on_stop. A threaded runner may drop the market data still "
           "queued; stop the feed and call drain() first to have it delivered. Returns at once "
           "while start() or another stop() is in progress; that start() stops the runner before "
           "it returns.")
      .def("set_pnl_tracker", &PyRunner::set_pnl_tracker, py::arg("tracker"),
           py::keep_alive<1, 2>())
      .def("set_storage_sink", &PyRunner::set_storage_sink, py::arg("sink"),
           py::keep_alive<1, 2>())
      .def("set_risk_manager", &PyRunner::set_risk_manager, py::arg("rm"),
           py::keep_alive<1, 2>())
      .def("set_kill_switch", &PyRunner::set_kill_switch, py::arg("ks"),
           py::keep_alive<1, 2>())
      .def("set_order_validator", &PyRunner::set_order_validator, py::arg("ov"),
           py::keep_alive<1, 2>())
      .def("set_market_data_recorder",
           py::overload_cast<std::shared_ptr<lrvx::PyMarketDataRecorderHook>>(
               &PyRunner::set_market_data_recorder),
           py::arg("recorder"), py::keep_alive<1, 2>())
      .def("set_market_data_recorder",
           py::overload_cast<std::shared_ptr<lrvx::PyBinaryLogRecorderHook>>(
               &PyRunner::set_market_data_recorder),
           py::arg("recorder"), py::keep_alive<1, 2>())
      .def("set_executor", &PyRunner::set_executor, py::arg("executor"),
           py::keep_alive<1, 2>(),
           "Attach an Executor, or detach it with None. TypeError when it does not define "
           "submit(order). A signal that needs a method it does not define is not sent, and "
           "lrvx.last_error() then ends in [unsupported_by_executor].")
      .def("order_closed", &PyRunner::order_closed, py::arg("order_id"),
           "Tell the runner an order has reached a terminal state (filled, cancelled by the "
           "venue, rejected, expired). While an executor or a pre-trade gate is attached the "
           "runner keeps every order that can rest and passed the gates: a modify is judged "
           "against that order and sent as it with its price and quantity changed. Call this "
           "from wherever the host learns the order is finished and the entry is dropped; a "
           "fill reported with on_order_event is counted on it and does not drop it. An id that "
           "is not on record is ignored; market, IOC and FOK orders are never kept. A modify "
           "that names an id not on record is not put to the gates nor sent to the executor, "
           "without an executor on_signal does not see it while a gate is attached, and "
           "lrvx.last_error() then says why, ending in [unknown_order].")
      .def("replay_tape", [](PyRunner& r, const std::string& path, PySimulatedExecutor& simulator, py::object tape_symbol_id, py::object symbol, py::object lock, py::object after_event, py::object on_start)
           { return r.replay_tape(
                 path, simulator,
                 tape_symbol_id.is_none() ? std::nullopt
                                          : std::optional<uint32_t>(tape_symbol_id.cast<uint32_t>()),
                 symbol.is_none() ? std::nullopt : std::optional<uint32_t>(symId(symbol, r.registry())),
                 std::move(lock), std::move(after_event), std::move(on_start)); }, py::arg("path"), py::arg("simulator"), py::kw_only(), py::arg("tape_symbol_id") = py::none(), py::arg("symbol") = py::none(), py::arg("lock") = py::none(), py::arg("after_event") = py::none(), py::arg("on_start") = py::none(),
           "Replay a `.lrvx` tape into this runner's strategies with `simulator` (a "
           "SimulatedExecutor) standing in for the venue, through the loop BacktestRunner.run_tape "
           "uses: every trade, book snapshot, book delta and top-of-book frame, in the tape's time "
           "order, moves the simulator's clock and reaches the simulator before the strategies, "
           "so an order resting in the simulator fills from the books as in a backtest of the "
           "same tape. The simulator is reset first, as at the start of a backtest run. With "
           "tape_symbol_id and symbol, only that tape symbol is replayed and its events are "
           "delivered under the registered `symbol`. `lock` (anything with acquire / release) is "
           "held while the simulator is shown an event and released before the strategies see "
           "it; `after_event()` is called after each event. `on_start()` is called once, after "
           "the simulator has been reset and before it is shown the first event: what is "
           "submitted to the simulator from then on is not wiped by the reset. On a threaded "
           "runner the replay waits, after each event, until the strategies have been handed it "
           "and again after `after_event()`, so an order meets the tape at the same event as on "
           "a synchronous runner. The strategies receive trades, book "
           "snapshots and tops; a live runner has no delta entry, so deltas reach the simulator "
           "only. Returns a dict: events, trades, books, book_deltas_not_delivered, "
           "skipped_option_quotes, skipped_pool_states.")
      .def("on_order_event", [](PyRunner& r, uint64_t order_id, py::object sym, const std::string& side, const std::string& status, const std::string& order_type, double fill_qty, double fill_price, int64_t ts_ns, const std::string& reject_reason, bool is_maker, double base_fee)
           { r.on_order_event(order_id, symId(sym, r.registry()), side, status, order_type, fill_qty,
                              fill_price, ts_ns, reject_reason, is_maker, base_fee); }, py::arg("order_id"), py::arg("symbol"), py::arg("side"), py::arg("status"), py::arg("order_type") = "limit", py::arg("fill_qty") = 0.0, py::arg("fill_price") = 0.0, py::arg("ts_ns") = 0, py::arg("reject_reason") = "", py::arg("is_maker") = false, py::arg("base_fee") = 0.0,
           "Report one order event a venue sent (a broker's order update or fill) to the "
           "strategy that issued the order, through the callbacks a backtest uses: "
           "PARTIALLY_FILLED and FILLED reach Strategy.on_fill(ctx, event) and only on_fill, "
           "every other status reaches Strategy.on_order_update(ctx, event). Each strategy has "
           "a position of its own, as in a backtest: the fill counts in the position of the "
           "strategy that issued the order, before on_fill runs, so ctx.position inside on_fill "
           "counts it. side is 'buy' or 'sell'; status and order_type are the names "
           "OrderEventData carries ('ACCEPTED', 'CANCELED', 'limit', ...); fill_qty and "
           "fill_price are this fill's own, not the order's running totals. base_fee is for a "
           "spot exchange that takes its fee out of the coins bought: how much of the coin it has "
           "kept of this fill, negative for a rebate. The position changes by fill_qty less "
           "base_fee, on_fill still says fill_qty, and the entry price and the realized PnL do "
           "not count the fee. Leave it 0 when the fee is paid in any other currency. What is left "
           "after a sale and is less than the symbol's lot_size counts as 0. A fee told of after "
           "its fill goes in as PARTIALLY_FILLED with fill_qty=0, and on_fill is not called. "
           "An order id no "
           "attached strategy issued goes to every strategy subscribed to the symbol and counts "
           "in no position. On a synchronous runner the callbacks run on the calling thread. On "
           "a threaded runner the event is queued and the callbacks run on the strategy's "
           "order-event consumer thread, after every trade, book and bar published before the "
           "report has been handed to that strategy; before start() and after stop() they run "
           "on the calling thread. ValueError for an unknown side, status or order type, and for "
           "a base_fee with a status that is not a fill.")
      .def("seed_position", [](PyRunner& r, PyStrategyBase* strategy, py::object sym, double position, double avg_entry_price)
           { r.seed_position(strategy, symId(sym, r.registry()), position, avg_entry_price); }, py::arg("strategy"), py::arg("symbol"), py::arg("position"), py::arg("avg_entry_price") = 0.0,
           "Set what `strategy` holds in `symbol` before any fill is reported: the position an "
           "account already has when a host starts or restarts, which no on_order_event will "
           "tell of. `position` is signed (negative for a short) and `avg_entry_price` its "
           "average entry (0.0 when unknown). The strategy then reads it from self.position() "
           "and ctx.position, and the fills reported afterwards add to it. Positions are per "
           "strategy, so name the one the position belongs to. ValueError for a strategy that "
           "is not attached to this runner and for one that already holds a position in the "
           "symbol: a position is seeded once. 0 is accepted and changes nothing.")
      .def("correct_position", [](PyRunner& r, PyStrategyBase* strategy, py::object sym, double position, double avg_entry_price)
           { r.correct_position(strategy, symId(sym, r.registry()), position, avg_entry_price); }, py::arg("strategy"), py::arg("symbol"), py::arg("position"), py::arg("avg_entry_price") = 0.0,
           "Replace what `strategy` holds in `symbol` with the position of the account, after a "
           "time in which fills were not reported to this runner. `position` is signed (negative "
           "for a short) and `avg_entry_price` its average entry; with 0.0, a position of the same "
           "side keeps the entry it had. The realized PnL stays as it is and no callback runs. "
           "ValueError for a strategy that is not attached to this runner and for a position or an "
           "entry price that is not a finite number.")
      .def("drain", &PyRunner::drain,
           "Return once every strategy has been handed everything published so far (trades, "
           "books, bars, order events, the market data kept during a replace_strategy) and "
           "whatever those callbacks published in turn. A synchronous runner has nothing queued "
           "but what a replace_strategy kept, and returns at once otherwise, as does a runner "
           "that is not started. Stop the feed first: while it publishes "
           "faster than the callbacks run, there is always something left to wait for. Never "
           "call it from a strategy callback.")
      .def("attach_trace_recorder", [](PyRunner& r, py::object recorder)
           { r.attach_trace_recorder(recorder.is_none() ? nullptr
                                                        : recorder.cast<run::TraceRecorder*>()); }, py::arg("recorder"), py::keep_alive<1, 2>())
      .def("set_trace_feed_ts_ns", [](PyRunner& r, int64_t ts)
           { r.set_trace_feed_ts_ns(ts); }, py::arg("feed_ts_ns"))
      .def("trace_order_event", [](PyRunner& r, uint64_t order_id, uint64_t parent_signal_id, uint32_t symbol_id, uint8_t event_kind, uint8_t side, uint8_t order_type, double price, double qty, uint32_t flags)
           {
             requireFinite("trace_order_event", {{"price", price}, {"qty", qty}});
             run::OrderEventView event;
             event.order_id = order_id;
             event.parent_signal_id = parent_signal_id;
             event.symbol_id = symbol_id;
             event.event_kind = static_cast<run::OrderEventKind>(event_kind);
             event.side = side;
             event.order_type = order_type;
             event.price_raw = Price::fromDouble(price).raw();
             event.qty_raw = Quantity::fromDouble(qty).raw();
             event.flags = flags;
             r.trace_order_event(event); }, py::arg("order_id"), py::arg("parent_signal_id"), py::arg("symbol_id"), py::arg("event_kind"), py::arg("side"), py::arg("order_type"), py::arg("price"), py::arg("qty"), py::arg("flags") = 0u)
      .def("trace_fill", [](PyRunner& r, uint64_t order_id, uint64_t fill_id, double price, double qty, double fee, uint32_t symbol_id, uint8_t side, uint8_t liquidity)
           {
             requireFinite("trace_fill", {{"price", price}, {"qty", qty}, {"fee", fee}});
             run::FillView fill;
             fill.order_id = order_id;
             fill.fill_id = fill_id;
             fill.price_raw = Price::fromDouble(price).raw();
             fill.qty_raw = Quantity::fromDouble(qty).raw();
             fill.fee_raw = Quantity::fromDouble(fee).raw();
             fill.symbol_id = symbol_id;
             fill.side = side;
             fill.liquidity = static_cast<run::FillLiquidity>(liquidity);
             r.trace_fill(fill); }, py::arg("order_id"), py::arg("fill_id"), py::arg("price"), py::arg("qty"), py::arg("fee"), py::arg("symbol_id"), py::arg("side"), py::arg("liquidity") = 0u)
      .def("on_trade", [](PyRunner& r, py::object sym, double price, double qty, bool is_buy, int64_t ts_ns)
           { r.on_trade(symId(sym, r.registry()), price, qty, is_buy, ts_ns); }, py::arg("symbol"), py::arg("price"), py::arg("qty"), py::arg("is_buy"), py::arg("ts_ns") = 0)
      .def("on_book_snapshot", [](PyRunner& r, py::object sym, const std::vector<double>& bp, const std::vector<double>& bq, const std::vector<double>& ap, const std::vector<double>& aq, int64_t ts_ns)
           { r.on_book_snapshot(symId(sym, r.registry()), bp, bq, ap, aq, ts_ns); }, py::arg("symbol"), py::arg("bid_prices"), py::arg("bid_qtys"), py::arg("ask_prices"), py::arg("ask_qtys"), py::arg("ts_ns") = 0)
      .def("on_book_top", [](PyRunner& r, py::object sym, const std::optional<std::pair<double, double>>& bid, const std::optional<std::pair<double, double>>& ask, int64_t ts_ns)
           { r.on_book_top(symId(sym, r.registry()), bid, ask, ts_ns); }, py::arg("symbol"), py::arg("bid"), py::arg("ask"), py::arg("ts_ns") = 0, "Inject a touch-only frame. bid / ask are (price, qty) tuples; None means that side of the book is empty")
      .def("on_bar", [](PyRunner& r, py::object sym, double o, double h, double l, double c, double v, double bv, int64_t start_ns, int64_t end_ns, uint8_t bar_type, uint64_t bar_type_param, uint8_t close_reason)
           { r.on_bar(symId(sym, r.registry()), o, h, l, c, v, bv, start_ns, end_ns,
                      bar_type, bar_type_param, close_reason); }, py::arg("symbol"), py::arg("open"), py::arg("high"), py::arg("low"), py::arg("close"), py::arg("volume") = 0.0, py::arg("buy_volume") = 0.0, py::arg("start_time_ns") = 0, py::arg("end_time_ns") = 0, py::arg("bar_type") = 0, py::arg("bar_type_param") = 0, py::arg("close_reason") = 0);

  py::class_<PyBacktestRunner>(m, "BacktestRunner")
      .def(py::init(
               [](SymbolRegistry* reg, double fee_rate, std::optional<double> initial_capital,
                  const std::string& slippage_model, int32_t slippage_ticks,
                  double slippage_tick_size, double slippage_bps, double slippage_impact_coeff,
                  int64_t submit_ack_latency_ns, int64_t submit_ack_jitter_ns,
                  int64_t cancel_ack_latency_ns, int64_t cancel_ack_jitter_ns,
                  uint64_t cancel_ack_seed, int64_t replace_ack_latency_ns,
                  int64_t replace_ack_jitter_ns, py::object latency,
                  const std::string& strategy_time)
               {
                 lrvx::RunnerFillSettings fill;
                 fill.slippageModel = pySlippageModel(slippage_model);
                 fill.slippageTicks = slippage_ticks;
                 fill.slippageTickSize = slippage_tick_size;
                 fill.slippageBps = slippage_bps;
                 fill.slippageImpactCoeff = slippage_impact_coeff;
                 fill.submitAckLatencyNs = submit_ack_latency_ns;
                 fill.submitAckJitterNs = submit_ack_jitter_ns;
                 fill.cancelAckLatencyNs = cancel_ack_latency_ns;
                 fill.cancelAckJitterNs = cancel_ack_jitter_ns;
                 fill.cancelAckSeed = cancel_ack_seed;
                 fill.replaceAckLatencyNs = replace_ack_latency_ns;
                 fill.replaceAckJitterNs = replace_ack_jitter_ns;
                 const lrvx::StrategyTime strategyTime = pyStrategyTime(strategy_time);
                 return std::make_unique<PyBacktestRunner>(reg, fee_rate, initial_capital,
                                                           std::move(fill),
                                                           PyLatencyArg::of(latency, strategyTime),
                                                           strategyTime);
               }),
           py::arg("registry").none(false),
           py::arg("fee_rate") = 0.0004,
           py::arg("initial_capital") = py::none(),
           py::kw_only(),
           py::arg("slippage_model") = "none",
           py::arg("slippage_ticks") = 0,
           py::arg("slippage_tick_size") = 0.0,
           py::arg("slippage_bps") = 0.0,
           py::arg("slippage_impact_coeff") = 0.0,
           py::arg("submit_ack_latency_ns") = 0,
           py::arg("submit_ack_jitter_ns") = 0,
           py::arg("cancel_ack_latency_ns") = 0,
           py::arg("cancel_ack_jitter_ns") = 0,
           py::arg("cancel_ack_seed") = 42,
           py::arg("replace_ack_latency_ns") = 0,
           py::arg("replace_ack_jitter_ns") = 0,
           py::arg("latency") = py::none(),
           py::arg("strategy_time") = "exchange",
           py::keep_alive<1, 2>(),
           "Backtest runner over the built-in SimulatedExecutor. initial_capital: 100000 "
           "when it is left out; a run that keeps the account of a venue stack starts "
           "with the account's equity and refuses another number. The keyword-only "
           "arguments are BacktestConfig's executor fields under their snake_case "
           "names. slippage_model: none | fixed_ticks (slippage_ticks x "
           "slippage_tick_size) | fixed_bps (slippage_bps) | volume_impact "
           "(slippage_impact_coeff x order/level size; needs book depth), each "
           "against the taker; a setting the chosen model does not read is refused. "
           "submit/cancel/replace_ack_latency_ns and *_jitter_ns: venue ack delay, "
           "drawn uniformly from [latency - jitter, latency + jitter] floored at 0, "
           "with cancel_ack_seed seeding the draw. latency: a lrvx.LatencyModel "
           "whose order_delay() is added to the delay of every submit, cancel and "
           "replace. On bar replay the clock reads the bar's end, so any positive "
           "submit deferral moves a fill "
           "to a later bar's open (docs/how-to/backtest-with-latency.md). "
           "strategy_time: 'exchange' shows the strategy a record, and tells it of "
           "a fill, at the moment of the exchange. 'receive' puts the strategy "
           "behind it: a record arrives feed_delay() after its exchange time, a "
           "request gets to the exchange order_delay() after it was sent, and the "
           "answer is back fill_delay() later. latency is then one model for every "
           "exchange or a dict with a model for each, {'binance': ..., 'bybit': "
           "...}, and RecordedLatency reads the delays from the tape. It is for "
           "run_tape and run_tapes, whose stats then have 'delays' for each "
           "exchange. The defaults reproduce the instant, slippage-free run.")
      .def("set_strategy", &PyBacktestRunner::set_strategy, py::arg("strategy").none(false),
           py::keep_alive<1, 2>())
      .def("set_executor", &PyBacktestRunner::set_executor, py::arg("executor"),
           py::keep_alive<1, 2>())
      // Overload that exists only to fail with an explanation: passing a
      // VenueStack executor here would run to completion with zero trades.
      .def("set_executor", &PyBacktestRunner::set_venue_executor,
           py::arg("executor"),
           "Refused: pass the stack via set_venue_stack(stack) instead. The "
           "executor alone does not carry the clock the runner must advance.")
      .def("set_venue_stack", &PyBacktestRunner::set_venue_stack,
           py::arg("stack").none(true), py::arg("track_account") = true,
           py::keep_alive<1, 2>(),
           "Run against a VenueStack: the runner feeds the stack executor "
           "market data and harvests its fills, so the run uses the venue's "
           "fill mechanics (queue model, iceberg latency, venue "
           "availability, rate limits) and its fee ladder -- each fill is "
           "billed at the tier the stack's 30-day notional resolves to "
           "instead of the flat fee_rate. The run also keeps the stack's "
           "account: it starts flat with the account's equity, books every fill "
           "and fee, pays funding from the stack's schedule and liquidates the "
           "account when it goes under water, all of it in the stats, the equity "
           "curve and trades(). Each run starts from what the stack was before "
           "the last one. track_account=False uses the fills and fees alone and "
           "leaves account, funding and liquidation to explicit calls. Pass None "
           "to revert to the built-in executor.")
      .def("add_execution_listener", &PyBacktestRunner::add_execution_listener,
           py::arg("listener"), py::keep_alive<1, 2>())
      .def("set_risk_manager", &PyBacktestRunner::set_risk_manager,
           py::arg("rm").none(true), py::keep_alive<1, 2>(),
           "Attach (or detach with None) a pre-trade risk manager. "
           "Reduce-only orders bypass the gate by design. A modify that can "
           "add risk is put to it as the order it would become, under the "
           "order_id the gate was shown before.")
      .def("set_kill_switch", &PyBacktestRunner::set_kill_switch,
           py::arg("ks").none(true), py::keep_alive<1, 2>(),
           "Attach (or detach with None) a kill switch. Reduce-only "
           "orders bypass so tightening caps does not strand a position; a "
           "modify that can add risk does not.")
      .def("set_order_validator", &PyBacktestRunner::set_order_validator,
           py::arg("ov").none(true), py::keep_alive<1, 2>(),
           "Attach (or detach with None) an order validator. Reduce-only "
           "orders bypass. A modify that can add risk is put to it as the "
           "order it would become.")
      .def("set_pnl_tracker", &PyBacktestRunner::set_pnl_tracker,
           py::arg("tracker").none(true), py::keep_alive<1, 2>(),
           "Attach (or detach with None) a PnL tracker. Fires "
           "`on_signal(signal)` for every fill the simulator dispatches.")
      .def("run_csv", &PyBacktestRunner::run_csv,
           py::arg("path"), py::arg("symbol") = "")
      .def("run_tape", &PyBacktestRunner::run_tape, py::arg("path"),
           "Run a backtest off a `.lrvx` tape directory. The tape is "
           "the canonical recorded artifact (`lrvx tape record` writes it). "
           "Returns the same stats dict shape as run_csv / run_bars, plus "
           "skipped_option_quotes and skipped_pool_states: option-quote and "
           "pool-state records on the tape are read but reach no strategy "
           "callback and do not move the simulated executor, and these count them.")
      .def("run_tape_bars", &PyBacktestRunner::run_tape_bars, py::arg("path"),
           py::kw_only(), py::arg("interval_seconds"), py::arg("symbol") = "",
           "Replay a `.lrvx` tape as time bars of interval_seconds: the trades "
           "are aggregated while the tape streams (wall-clock aligned, the last "
           "still-open bar dropped, exactly as aggregate_time_bars does) and every "
           "closed bar goes to Strategy.on_bar with run_bars' fill rules -- an order "
           "sent from on_bar fills at the next bar's open. on_trade does not fire. "
           "symbol names the registry symbol to replay and is required when the "
           "tape holds more than one; its registry id must be the tape's symbol "
           "id. Same result as read_trades -> aggregate_time_bars -> run_bars for "
           "the same interval, without the trade array ever reaching Python.")
      .def("run_tape_bars_on_ticks", &PyBacktestRunner::run_tape_bars_on_ticks,
           py::arg("path"), py::kw_only(), py::arg("interval_seconds"),
           py::arg("symbol") = "",
           "Decide on bars, fill on ticks. Strategy.on_bar receives the same "
           "bars run_tape_bars builds from the tape, while the simulated "
           "executor is fed every trade and book record as run_tape feeds it. "
           "Bar n reaches on_bar when the first trade stamped at or after its "
           "end arrives, before that trade reaches the executor; an order sent "
           "from on_bar is submitted at the bar's end and can first match "
           "against that trade. With a submit latency L it is due at end + L: "
           "it meets the book that stands then, or on a tape without books the "
           "first trade from then on. Working stops and limits fill on the "
           "prints inside the next bars, a stop never better than its trigger. "
           "on_trade and on_book_update do not fire. One symbol per run, as "
           "run_tape_bars. "
           "Stats shape as run_tape, including skipped_option_quotes and "
           "skipped_pool_states.")
      .def("run_tapes", &PyBacktestRunner::run_tapes, py::arg("paths"),
           "Run a backtest off N `.lrvx` tapes merged on read. "
           "Symbols are rekeyed by (metadata.exchange, name) so two "
           "captures of the same venue/symbol collapse, and two "
           "different venues stay distinct. `run_tapes([t])` is "
           "equivalent to `run_tape(t)`. Stats shape mirrors run_tape, "
           "including skipped_option_quotes and skipped_pool_states.")
      .def("run_ohlcv", &PyBacktestRunner::run_ohlcv,
           py::arg("ts"), py::arg("close"), py::arg("symbol") = "")
      .def("run_bars", &PyBacktestRunner::run_bars,
           py::arg("start_time_ns"), py::arg("end_time_ns"),
           py::arg("open"), py::arg("high"), py::arg("low"), py::arg("close"),
           py::arg("volume"),
           py::arg("symbol") = "",
           py::arg("bar_type") = 0,
           py::arg("bar_type_param") = 0)
      .def("begin_session", &PyBacktestRunner::begin_session,
           py::arg("on_signal") = py::none(),
           "Open a live session: market data is then pushed one event at a time with "
           "session_trade / session_book_snapshot instead of replayed, and goes exactly where "
           "a tick replay sends it -- clock, built-in simulator, strategy. Signals are routed "
           "and order events delivered (position tracker, listeners, on_fill / "
           "on_order_update) as in run_tape. on_signal, when given, receives each Signal after "
           "the runner has routed it. Needs set_strategy and a runner that has not run.")
      .def("session_trade", [](PyBacktestRunner& r, py::object sym, double price, double qty, bool is_buy, int64_t ts_ns)
           { r.session_trade(symId(sym, r.registry()), price, qty, is_buy, ts_ns); }, py::arg("symbol"), py::arg("price"), py::arg("qty"), py::arg("is_buy"), py::arg("ts_ns") = 0)
      .def("session_book_snapshot", [](PyBacktestRunner& r, py::object sym, const std::vector<std::pair<double, double>>& bids, const std::vector<std::pair<double, double>>& asks, int64_t ts_ns)
           { r.session_book_snapshot(symId(sym, r.registry()), bids, asks, ts_ns); }, py::arg("symbol"), py::arg("bid_levels"), py::arg("ask_levels"), py::arg("ts_ns") = 0, "bid_levels / ask_levels: sequences of (price, qty), best first.")
      .def("end_session", &PyBacktestRunner::end_session, "Close the session (strategy on_stop) and return its stats dict, with the numbers run_tape has for the same trades. An open position is valued at the last session_trade of its symbol; session_book_snapshot does not move that price.")
      .def_property_readonly("session_open", &PyBacktestRunner::session_open)
      .def("session_fills", &PyBacktestRunner::session_fills, "The built-in simulator's fills, as a numpy structured array. During a run with strategy_time=\"receive\" it raises LrvxError E_RUN_005.")
      .def("session_fills_list", &PyBacktestRunner::session_fills_list, "The built-in simulator's fills, as a list of dicts. During a run with strategy_time=\"receive\" it raises LrvxError E_RUN_005.")
      .def("set_symbol_slippage", [](PyBacktestRunner& r, py::object sym, const std::string& model, int32_t ticks, double tick_size, double bps, double impact)
           { r.set_symbol_slippage(symId(sym, r.registry()), model, ticks, tick_size, bps, impact); }, py::arg("symbol"), py::arg("model"), py::arg("ticks") = 0, py::arg("tick_size") = 0.0, py::arg("bps") = 0.0, py::arg("impact") = 0.0,
           "Per-symbol slippage on the built-in simulator; the constructor's slippage_model "
           "is the default for every other symbol. A model without its own parameter, or with "
           "one it does not read, raises LrvxError E_VAL_002, as in the constructor.")
      .def("equity_curve", &PyBacktestRunner::equity_curve,
           "Return the equity curve from the most recent run as a dict of "
           "numpy arrays (timestamp_ns, equity, drawdown_pct).")
      .def("trades", &PyBacktestRunner::trades,
           "Return closed trades from the most recent run as a dict of numpy "
           "arrays (symbol, side, entry_price, exit_price, quantity, pnl, "
           "fee, entry_time_ns, exit_time_ns).")
      .def("funding_payments", &PyBacktestRunner::funding_payments,
           "Funding the most recent run paid or received on the account of its venue "
           "stack, as a dict of numpy arrays aligned by row (timestamp_ns of the "
           "settlement, symbol, rate, mark_price, position_signed, amount: negative "
           "is paid). Their sum is the stats' total_funding. Empty without such an "
           "account.")
      .def("open_positions", &PyBacktestRunner::open_positions,
           "Positions the most recent run had not closed when it ended, as a\n"
           "dict of numpy arrays aligned by row (symbol, side 0 long / 1 short,\n"
           "quantity, entry_price (average), mark_price, unrealized_pnl),\n"
           "ascending symbol id. The mark is the last price the run replayed\n"
           "for the symbol: a bar's close on bar replay, the last trade on tick\n"
           "replay. Their sum is the stats' unrealized_pnl.");
}

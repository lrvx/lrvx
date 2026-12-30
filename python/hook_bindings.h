/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// pybind11 wrappers for the extension hooks.
//
// Pattern (used for every hook):
//
//   PyXxx           — the base class users subclass, with methods that do
//                     nothing or give the default answer.
//   PyXxxCxxAdapter — the engine interface over a shared_ptr to a PyXxx; calls
//                     the methods of the Python object (callHook), takes the GIL
//                     and contains what Python raises.
//
// A live runner puts its gates and observers to functions of a Signal, not to
// interfaces: gateOf() and observerOf() make those from a hook.

#pragma once

#include <pybind11/functional.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "bindings_common.h"
#include "callback_guard.h"
#include "handler_call.h"
#include "lrvx/common.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/exchange_capabilities.h"
#include "lrvx/execution/order.h"
#include "lrvx/execution/order_type_names.h"
#include "lrvx/killswitch/abstract_killswitch.h"
#include "lrvx/live/market_data_recorder.h"
#include "lrvx/live/signal_path.h"
#include "lrvx/log/console_logger.h"
#include "lrvx/log/log.h"
#include "lrvx/metrics/abstract_pnl_tracker.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/validation/abstract_order_validator.h"
#include "run_lease.h"
#include "types_bindings.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace py = pybind11;

namespace lrvx
{

// ── Shared Py-side mirrors of engine structs ────────────────────────────

struct PyOrder
{
  uint64_t id{0};
  uint64_t client_order_id{0};
  uint32_t symbol{0};
  uint16_t strategy_id{0};
  uint16_t order_tag{0};
  std::string side;        // "buy" / "sell"
  std::string order_type;  // "market", "limit", ...
  std::string time_in_force;
  bool reduce_only{false};
  bool post_only{false};
  bool close_position{false};
  double price{0.0};
  double quantity{0.0};
  double filled_quantity{0.0};
  double trigger_price{0.0};
  double trailing_offset{0.0};
  // The callback rate of a percent trailing stop, in basis points; 0 for an
  // order with a fixed offset and for every other order.
  int32_t trailing_bps{0};
  int64_t created_at_ns{0};
  int64_t exchange_ts_ns{0};
};

struct PyExchangeCapabilities
{
  bool stop_market{false};
  bool stop_limit{false};
  bool take_profit_market{false};
  bool take_profit_limit{false};
  bool trailing_stop{false};
  bool iceberg{false};
  bool oco{false};
  bool gtc{true};
  bool ioc{true};
  bool fok{false};
  bool gtd{false};
  bool post_only{false};
  bool reduce_only{false};
  bool close_position{false};
  bool batch_submit{false};
};

// ── Helper: invoke Python callback under GIL, contain exceptions ────────
//
// Hooks fire from the consumer threads of a live engine or the publisher
// thread (sync runner). Either way we must hold the GIL for the call. An exception from Python is contained here and its text
// is reported through the engine log. callback_guard.h states the whole
// policy. Returns true when the callback completed; `source` names it in the
// report, as it is written in Python.

template <typename Fn>
inline bool invokeUnderGil(Fn fn, const char* source)
{
  const PythonCall call;
  return guardCallback(fn, source);
}

// ── PnLTracker hook ──────────────────────────────────────────────────────

class PyPnLTracker
{
 public:
  void on_signal(const PySignal& /*signal*/) {}
};

// ── StorageSink hook ────────────────────────────────────────────────────

class PyStorageSink
{
 public:
  void store(const PySignal& /*signal*/) {}
};

// ── RiskManager hook ────────────────────────────────────────────────────

class PyRiskManager
{
 public:
  // Return True to allow the signal, False to drop it.
  bool allow(const PySignal& /*signal*/) { return true; }
};

// ── KillSwitch hook ─────────────────────────────────────────────────────

class PyKillSwitch
{
 public:
  // Return True to let the signal through, False to halt trading.
  bool check(const PySignal& /*signal*/) { return true; }
};

// ── OrderValidator hook ─────────────────────────────────────────────────

class PyOrderValidator
{
 public:
  bool validate(const PySignal& /*signal*/) { return true; }
};

// ── MarketDataRecorder hook ─────────────────────────────────────────────

class PyMarketDataRecorderHook
{
 public:
  void on_trade(const PyTradeData& /*trade*/) {}
  void on_book_update(uint32_t /*symbol*/, bool /*is_snapshot*/,
                      const std::vector<std::pair<double, double>>& /*bids*/,
                      const std::vector<std::pair<double, double>>& /*asks*/,
                      int64_t /*ts_ns*/) {}
  // A top-of-book frame: one (price, qty) or None per side, None meaning
  // that side is empty. Snapshots and deltas keep going to on_book_update.
  void on_book_top(uint32_t /*symbol*/,
                   const std::optional<std::pair<double, double>>& /*bid*/,
                   const std::optional<std::pair<double, double>>& /*ask*/,
                   int64_t /*ts_ns*/) {}
  void on_start() {}
  void on_stop() {}
};

// ── ReplaySource hook ───────────────────────────────────────────────────

struct PyReplayEvent
{
  std::string type;  // "trade", "book_snapshot", "book_delta"
  int64_t timestamp_ns{0};
  // Trade
  uint32_t trade_symbol{0};
  bool trade_is_buy{false};
  double trade_price{0.0};
  double trade_quantity{0.0};
  // Book
  uint32_t book_symbol{0};
  std::vector<std::pair<double, double>> bids;
  std::vector<std::pair<double, double>> asks;
};

class PyReplaySource
{
 public:
  void on_start() {}
  void on_stop() {}
  bool seek_to(int64_t /*ts_ns*/) { return false; }
  // Return None to signal end of stream.
  std::optional<PyReplayEvent> next() { return std::nullopt; }
};

// ── ExecutionListener hook ──────────────────────────────────────────────

class PyExecutionListener
{
 public:
  void on_submitted(const PyOrder&) {}
  void on_accepted(const PyOrder&) {}
  void on_partially_filled(const PyOrder&, double /*fill_qty*/) {}
  void on_filled(const PyOrder&) {}
  void on_pending_cancel(const PyOrder&) {}
  void on_canceled(const PyOrder&) {}
  void on_expired(const PyOrder&) {}
  void on_rejected(const PyOrder&, const std::string& /*reason*/) {}
  void on_replaced(const PyOrder&, const PyOrder&) {}
  void on_pending_trigger(const PyOrder&) {}
  void on_triggered(const PyOrder&) {}
  void on_trailing_stop_updated(const PyOrder&, double /*new_trigger*/) {}
};

// ── Executor hook ───────────────────────────────────────────────────────

class PyExecutor
{
 public:
  void submit(const PyOrder&) {}
  void cancel(uint64_t /*order_id*/) {}
  void cancel_all(uint32_t /*symbol*/) {}
  void replace(uint64_t /*old_id*/, const PyOrder&) {}
  void submit_oco(const PyOrder&, const PyOrder&) {}
  PyExchangeCapabilities capabilities() { return {}; }
  void on_start() {}
  void on_stop() {}
};

// ── Logger callback ─────────────────────────────────────────────────────

// Deliberately leaked: the slot holds a Python object, and a static
// destructor runs after the interpreter is gone, where releasing it
// segfaults. logCallbackTeardown() empties it while Python is still up.
inline py::object& globalLogCallback()
{
  static py::object* cb = new py::object();
  return *cb;
}

inline void logToPython(lrvx::LogLevel level, std::string_view msg)
{
  invokeUnderGil([&]
                 {
    // A copy: the callback can be replaced while it runs.
    const py::object cb = globalLogCallback();
    if (cb.is_none())
    {
      lrvx::ConsoleLogger().log(level, msg);
      return;
    }
    cb(static_cast<int32_t>(level), std::string(msg)); },
                 "the log callback");
}

// The logger behind lrvx.set_log_callback. One object is the global logger
// from the first call on and is never freed, so a thread that loaded it just
// before a replacement still calls into live memory; with no callback set it
// writes to the console, as the default logger does. A replacement waits for
// the calls already inside the old callback on other threads to return: once
// set() is back, the old callback is neither running elsewhere nor called
// again.
class PyCallbackLogger : public lrvx::ILogger
{
 public:
  void info(std::string_view msg) override { dispatch(lrvx::LogLevel::Info, msg); }
  void warn(std::string_view msg) override { dispatch(lrvx::LogLevel::Warn, msg); }
  void error(std::string_view msg) override { dispatch(lrvx::LogLevel::Error, msg); }

  // Without the GIL: the calls waited for need it to get out.
  void set(bool toPython)
  {
    std::shared_ptr<Installed> old;
    {
      std::lock_guard<std::mutex> lock(_mutex);
      old = std::exchange(_installed, toPython ? std::make_shared<Installed>() : nullptr);
    }
    if (old == nullptr)
    {
      return;
    }
    // A callback that replaces or removes itself, at any depth of logging
    // from inside itself, has its own calls in flight on this thread; it
    // waits only for the other threads'.
    const auto& frames = threadFrames();
    const auto own = static_cast<int>(std::count(frames.begin(), frames.end(), old.get()));
    while (old->inFlight.load(std::memory_order_acquire) > own)
    {
      std::this_thread::yield();
    }
  }

 private:
  // One callback for as long as it is set.
  struct Installed
  {
    std::atomic<int> inFlight{0};
  };

  // Ends one call into a callback, however it leaves: a call left counted
  // would make every later replacement wait for it forever.
  class Frame
  {
   public:
    explicit Frame(std::shared_ptr<Installed> installed) : _installed(std::move(installed))
    {
      threadFrames().push_back(_installed.get());
    }
    ~Frame()
    {
      threadFrames().pop_back();
      _installed->inFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;

   private:
    std::shared_ptr<Installed> _installed;
  };

  // The callbacks this thread is inside, innermost last.
  static std::vector<const Installed*>& threadFrames()
  {
    static thread_local std::vector<const Installed*> frames;
    return frames;
  }

  void dispatch(lrvx::LogLevel level, std::string_view msg)
  {
    std::shared_ptr<Installed> installed;
    {
      std::lock_guard<std::mutex> lock(_mutex);
      installed = _installed;
      if (installed != nullptr)
      {
        installed->inFlight.fetch_add(1, std::memory_order_acq_rel);
      }
    }
    if (installed == nullptr)
    {
      _console.log(level, msg);
      return;
    }
    const Frame frame(std::move(installed));
    logToPython(level, msg);
  }

  std::mutex _mutex;
  std::shared_ptr<Installed> _installed;
  lrvx::ConsoleLogger _console;
};

inline void setPythonLogCallback(py::object cb)
{
  static auto* logger = new PyCallbackLogger;
  const bool toPython = !cb.is_none();
  globalLogCallback() = std::move(cb);
  py::gil_scoped_release nogil;
  logger->set(toPython);
  lrvx::setGlobalLogger(logger);
}

// Detach the sink before the interpreter tears down. A Python callable
// left installed at that point is released — and can still be called by
// a C++ thread — after finalisation, which crashes the process on exit.
// Registered with atexit at module init.
inline void logCallbackTeardown() { setPythonLogCallback(py::none()); }

// ── The engine's interfaces over the hooks ──────────────────────────────

namespace cxx_adapters
{

inline PyOrder lrvxOrderToPy(const lrvx::Order& o)
{
  PyOrder po{};
  po.id = o.id;
  po.client_order_id = o.clientOrderId;
  po.symbol = o.symbol;
  po.strategy_id = o.strategyId;
  po.order_tag = o.orderTag;
  po.side = (o.side == lrvx::Side::BUY) ? "buy" : "sell";
  po.order_type = lrvx::orderTypeNameLower(static_cast<uint8_t>(o.type));
  po.time_in_force = timeInForceName(static_cast<uint8_t>(o.timeInForce));
  po.reduce_only = o.flags.reduceOnly != 0;
  po.close_position = o.flags.closePosition != 0;
  po.post_only = o.flags.postOnly != 0;
  po.price = o.price.toDouble();
  po.quantity = o.quantity.toDouble();
  po.filled_quantity = o.filledQuantity.toDouble();
  po.trigger_price = o.triggerPrice.toDouble();
  po.trailing_offset = o.trailingOffset.toDouble();
  po.trailing_bps = o.trailingCallbackRate;
  po.created_at_ns = o.createdAt.time_since_epoch().count();
  po.exchange_ts_ns = o.exchangeTimestamp ? o.exchangeTimestamp->time_since_epoch().count() : 0;
  return po;
}

class PyExecutorCxxAdapter : public lrvx::IOrderExecutor
{
 public:
  // Made in a Python set_executor, so the GIL is held. An executor that takes
  // no orders is refused there: every order would be lost.
  explicit PyExecutorCxxAdapter(std::shared_ptr<PyExecutor> delegate)
      : _delegate(std::move(delegate)),
        _cancel(definesHook(_delegate, "cancel")),
        _cancelAll(definesHook(_delegate, "cancel_all")),
        _replace(definesHook(_delegate, "replace")),
        _submitOco(definesHook(_delegate, "submit_oco"))
  {
    if (!definesHook(_delegate, "submit"))
    {
      throw py::type_error("set_executor: the executor has to define submit(order)");
    }
  }
  bool implements(ExecutorCall call) const override
  {
    switch (call)
    {
      case ExecutorCall::Cancel:
        return _cancel;
      case ExecutorCall::CancelAll:
        return _cancelAll;
      case ExecutorCall::Replace:
        return _replace;
      case ExecutorCall::SubmitOco:
        return _submitOco;
    }
    return false;
  }
  void start() override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_start"); },
                   "Executor.on_start");
  }
  void stop() override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_stop"); },
                   "Executor.on_stop");
  }
  void submitOrder(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "submit", lrvxOrderToPy(o)); },
                   "Executor.submit");
  }
  void cancelOrder(lrvx::OrderId id) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "cancel", static_cast<uint64_t>(id)); },
                   "Executor.cancel");
  }
  void cancelAllOrders(lrvx::SymbolId sym) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "cancel_all", static_cast<uint32_t>(sym)); },
                   "Executor.cancel_all");
  }
  void replaceOrder(lrvx::OrderId old_id, const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "replace", static_cast<uint64_t>(old_id), lrvxOrderToPy(o)); },
                   "Executor.replace");
  }
  void submitOCO(const lrvx::OCOParams& p) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "submit_oco", lrvxOrderToPy(p.order1), lrvxOrderToPy(p.order2)); },
                   "Executor.submit_oco");
  }
  lrvx::ExchangeCapabilities capabilities() const override
  {
    // A venue that did not say what it can do is not sent what it may not know.
    auto out = lrvx::ExchangeCapabilities::none();
    invokeUnderGil([&]
                   {
      const auto pc = callHook<PyExchangeCapabilities>(_delegate, "capabilities");
      out.supportsStopMarket = pc.stop_market;
      out.supportsStopLimit = pc.stop_limit;
      out.supportsTakeProfitMarket = pc.take_profit_market;
      out.supportsTakeProfitLimit = pc.take_profit_limit;
      out.supportsTrailingStop = pc.trailing_stop;
      out.supportsIceberg = pc.iceberg;
      out.supportsOCO = pc.oco;
      out.supportsGTC = pc.gtc;
      out.supportsIOC = pc.ioc;
      out.supportsFOK = pc.fok;
      out.supportsGTD = pc.gtd;
      out.supportsPostOnly = pc.post_only;
      out.supportsReduceOnly = pc.reduce_only;
      out.supportsClosePosition = pc.close_position;
      out.supportsBatchSubmit = pc.batch_submit; },
                   "Executor.capabilities");
    return out;
  }

 private:
  std::shared_ptr<PyExecutor> _delegate;
  const bool _cancel;
  const bool _cancelAll;
  const bool _replace;
  const bool _submitOco;
};

class PyExecutionListenerCxxAdapter : public lrvx::IOrderExecutionListener
{
 public:
  PyExecutionListenerCxxAdapter(lrvx::SubscriberId id,
                                std::shared_ptr<PyExecutionListener> delegate)
      : lrvx::IOrderExecutionListener(id), _delegate(std::move(delegate))
  {
  }
  void onOrderSubmitted(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_submitted", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_submitted");
  }
  void onOrderAccepted(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_accepted", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_accepted");
  }
  void onOrderFilled(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_filled", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_filled");
  }
  void onOrderPendingCancel(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_pending_cancel", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_pending_cancel");
  }
  void onOrderCanceled(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_canceled", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_canceled");
  }
  void onOrderExpired(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_expired", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_expired");
  }
  void onOrderPendingTrigger(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_pending_trigger", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_pending_trigger");
  }
  void onOrderTriggered(const lrvx::Order& o) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_triggered", lrvxOrderToPy(o)); },
                   "ExecutionListener.on_triggered");
  }

  void onOrderPartiallyFilled(const lrvx::Order& o, lrvx::Quantity q) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_partially_filled", lrvxOrderToPy(o), q.toDouble()); },
                   "ExecutionListener.on_partially_filled");
  }
  void onOrderRejected(const lrvx::Order& o, const std::string& reason) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_rejected", lrvxOrderToPy(o), reason); },
                   "ExecutionListener.on_rejected");
  }
  void onOrderReplaced(const lrvx::Order& a, const lrvx::Order& b) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_replaced", lrvxOrderToPy(a), lrvxOrderToPy(b)); },
                   "ExecutionListener.on_replaced");
  }
  void onTrailingStopUpdated(const lrvx::Order& o, lrvx::Price t) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_trailing_stop_updated", lrvxOrderToPy(o), t.toDouble()); },
                   "ExecutionListener.on_trailing_stop_updated");
  }

 private:
  std::shared_ptr<PyExecutionListener> _delegate;
};

// ── Pre-trade gate adapters ────────────────────────────────
//
// Bridge the existing PyRiskManager / PyKillSwitch / PyOrderValidator /
// PyPnLTracker (which work on PySignal) into the engine-side
// IRiskManager / IKillSwitch / IOrderValidator / IPnLTracker
// interfaces (which work on Order). Conversion is one-shot per call —
// orders ship the same fields as signals plus side/type as Order
// enums, so we re-emit a PySignal shape so existing user code keeps
// working unchanged.

inline PySignal pySignalFromOrder(const lrvx::Order& o)
{
  PySignal ps{};
  ps.order_id = o.id;
  ps.symbol = o.symbol;
  ps.side = (o.side == lrvx::Side::BUY) ? "buy" : "sell";
  ps.order_type = lrvx::orderTypeNameLower(static_cast<uint8_t>(o.type));
  ps.price = o.price.toDouble();
  ps.quantity = o.quantity.toDouble();
  ps.trigger_price = o.triggerPrice.toDouble();
  ps.trailing_offset = o.trailingOffset.toDouble();
  ps.trailing_bps = o.trailingCallbackRate;
  setOrderFlags(ps, static_cast<uint8_t>(o.timeInForce), o.flags.reduceOnly != 0,
                o.flags.postOnly != 0);
  return ps;
}

class PyRiskManagerCxxAdapter : public lrvx::IRiskManager
{
 public:
  explicit PyRiskManagerCxxAdapter(std::shared_ptr<PyRiskManager> delegate)
      : _delegate(std::move(delegate))
  {
  }
  bool allow(const lrvx::Order& order) const override
  {
    // No answer means deny. See callback_guard.h.
    bool result = false;
    invokeUnderGil([&]
                   { result = callHook<bool>(_delegate, "allow", pySignalFromOrder(order)); },
                   "RiskManager.allow");
    return result;
  }

 private:
  std::shared_ptr<PyRiskManager> _delegate;
};

class PyKillSwitchCxxAdapter : public lrvx::IKillSwitch
{
 public:
  explicit PyKillSwitchCxxAdapter(std::shared_ptr<PyKillSwitch> delegate)
      : _delegate(std::move(delegate))
  {
  }
  // Engine contract: check(order) may flip state; isTriggered() reads
  // it. The Python check() returns True=allow / False=halt, so we
  // store its inverse as `_triggered`.
  void check(const lrvx::Order& order) override
  {
    // A check that raised did not clear trading, so it halts — and this
    // interface latches, so a broken kill switch stops the run rather
    // than being asked again on the next order.
    bool allowed = false;
    invokeUnderGil([&]
                   { allowed = callHook<bool>(_delegate, "check", pySignalFromOrder(order)); },
                   "KillSwitch.check");
    if (!allowed)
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
  std::shared_ptr<PyKillSwitch> _delegate;
  bool _triggered{false};
  std::string _reason;
};

class PyOrderValidatorCxxAdapter : public lrvx::IOrderValidator
{
 public:
  explicit PyOrderValidatorCxxAdapter(std::shared_ptr<PyOrderValidator> delegate)
      : _delegate(std::move(delegate))
  {
  }
  // The Python validator returns True=valid / False=reject. We do not
  // expose a reason channel — bindings that want richer messaging
  // can raise via the engine's REJECTED order event.
  bool validate(const lrvx::Order& order, std::string& /*reason*/) const override
  {
    // No answer means reject. See callback_guard.h.
    bool valid = false;
    invokeUnderGil([&]
                   { valid = callHook<bool>(_delegate, "validate", pySignalFromOrder(order)); },
                   "OrderValidator.validate");
    return valid;
  }

 private:
  std::shared_ptr<PyOrderValidator> _delegate;
};

class PyPnLTrackerCxxAdapter : public lrvx::IPnLTracker
{
 public:
  explicit PyPnLTrackerCxxAdapter(std::shared_ptr<PyPnLTracker> delegate)
      : _delegate(std::move(delegate))
  {
  }
  void onOrderFilled(const lrvx::Order& order) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_signal", pySignalFromOrder(order)); },
                   "PnLTracker.on_signal");
  }

 private:
  std::shared_ptr<PyPnLTracker> _delegate;
};

// ── Hooks of a live runner ─────────────────────────────────

// An empty function, which detaches, for no hook.
template <typename Hook>
SignalPath::Gate gateOf(std::shared_ptr<Hook> hook, const char* method, const char* source)
{
  if (!hook)
  {
    return {};
  }
  return [hook = std::move(hook), method, source](const Signal& signal)
  {
    // Deny unless the callable says otherwise. See callback_guard.h.
    bool allowed = false;
    invokeUnderGil([&]
                   { allowed = callHook<bool>(hook, method, pySignalFromCxx(signal)); },
                   source);
    return allowed;
  };
}

template <typename Hook>
SignalPath::Observer observerOf(std::shared_ptr<Hook> hook, const char* method,
                                const char* source)
{
  if (!hook)
  {
    return {};
  }
  return [hook = std::move(hook), method, source](const Signal& signal)
  {
    invokeUnderGil([&]
                   { callHook(hook, method, pySignalFromCxx(signal)); },
                   source);
  };
}

class PyMarketDataRecorderCxxAdapter : public IMarketDataRecorder
{
 public:
  // Made in Python's set_market_data_recorder, so the GIL is held.
  PyMarketDataRecorderCxxAdapter(std::shared_ptr<PyMarketDataRecorderHook> delegate,
                                 const SymbolRegistry& registry)
      : _delegate(std::move(delegate)),
        _registry(registry),
        _wantsBookTop(definesHook(_delegate, "on_book_top"))
  {
  }
  void start() override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_start"); },
                   "MarketDataRecorderHook.on_start");
  }
  void stop() override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_stop"); },
                   "MarketDataRecorderHook.on_stop");
  }
  void onTrade(const TradeEvent& event) override
  {
    invokeUnderGil([&]
                   { callHook(_delegate, "on_trade", toPyTrade(event, nameOf(event.trade.symbol))); },
                   "MarketDataRecorderHook.on_trade");
  }
  // on_book_update tells a snapshot from a delta and has no room for a third
  // kind, so a top goes to on_book_top, and only when the hook defines it.
  void onBookUpdate(const BookUpdateEvent& event) override
  {
    const BookUpdate& book = event.update;
    if (book.type == BookUpdateType::TOP_OF_BOOK)
    {
      if (!_wantsBookTop)
      {
        return;
      }
      invokeUnderGil([&]
                     { callHook(_delegate, "on_book_top", book.symbol, top(book.bids), top(book.asks),
                                book.exchangeTsNs.raw()); },
                     "MarketDataRecorderHook.on_book_top");
      return;
    }
    invokeUnderGil([&]
                   { callHook(_delegate, "on_book_update", book.symbol, book.type == BookUpdateType::SNAPSHOT,
                              levels(book.bids), levels(book.asks),
                              book.exchangeTsNs.raw()); },
                   "MarketDataRecorderHook.on_book_update");
  }

 private:
  using Level = std::pair<double, double>;

  static Level level(const BookLevel& l) { return {l.price.toDouble(), l.quantity.toDouble()}; }
  static std::optional<Level> top(const std::pmr::vector<BookLevel>& side)
  {
    return side.empty() ? std::nullopt : std::optional<Level>(level(side.front()));
  }
  static std::vector<Level> levels(const std::pmr::vector<BookLevel>& side)
  {
    std::vector<Level> out;
    out.reserve(side.size());
    for (const BookLevel& l : side)
    {
      out.push_back(level(l));
    }
    return out;
  }

  // Called holding the GIL.
  const std::string& nameOf(SymbolId symbol)
  {
    std::string& name = _names[symbol];
    if (name.empty())
    {
      if (const auto info = _registry.getSymbolInfo(symbol))
      {
        name = info->symbol;
      }
    }
    return name;
  }

  std::shared_ptr<PyMarketDataRecorderHook> _delegate;
  const SymbolRegistry& _registry;
  std::unordered_map<SymbolId, std::string> _names;
  // A hook without on_book_top is not called for tops at all, so it pays no
  // GIL round trip per top.
  bool _wantsBookTop;
};

}  // namespace cxx_adapters

}  // namespace lrvx

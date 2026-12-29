"""
python/tests/test_hooks.py — the pybind11 wrappers for the extension
hooks (PnLTracker, StorageSink, RiskManager, KillSwitch, OrderValidator,
MarketDataRecorderHook, ReplaySource, Executor, ExecutionListener,
set_log_callback), plus the fail-closed rule the three pre-trade gates
owe a Python callable that raises.

Every case in this file used to be unfailable under pytest: check() only
counted and printed, and the exit code was read behind
`if __name__ == "__main__"`, which CI never runs. CI runs
`pytest python/tests -q`, so eleven green cases here said nothing about
the binding. check() now asserts on the spot and test_no_failures() is
the file-level backstop, matching test_bindings.py:505 and
test_dataset_export.py:64.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_hooks.py
    PYTHONPATH=build/python python3 python/tests/test_hooks.py
"""

import os
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import lrvx

_passed = 0
_failed = 0


def check(cond, msg):
    global _passed, _failed
    if cond:
        print(f"  ok  {msg}")
        _passed += 1
    else:
        print(f"  FAIL  {msg}")
        _failed += 1
    # The assert is the point: without it every line below was a print
    # and the file passed no matter what the binding did.
    assert cond, msg


def make_runner_with_strategy():
    reg = lrvx.SymbolRegistry()
    sym_id = reg.add_symbol("test", "BTC", 0.01)

    fired_signal = []

    def on_signal(sig):
        fired_signal.append(sig)

    runner = lrvx.Runner(reg, on_signal, threaded=False)

    # Minimal strategy that fires a market buy on first trade.
    fired = [False]

    class S(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            if fired[0]:
                return
            fired[0] = True
            self.emit_market_buy(sym_id, 1.0)

    strat = S(symbols=[sym_id])
    runner.add_strategy(strat)
    return reg, runner, strat, sym_id, fired_signal


def test_pnl_tracker():
    print("test_pnl_tracker")
    reg, runner, strat, sym_id, _ = make_runner_with_strategy()

    seen = []

    class P(lrvx.PnLTracker):
        def on_signal(self, sig):
            seen.append((sig.symbol, sig.side, sig.quantity))

    pnl = P()
    runner.set_pnl_tracker(pnl)
    runner.start()
    runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    runner.stop()
    check(len(seen) == 1, f"PnLTracker.on_signal fired once, got {len(seen)}")
    check(seen[0][1] == "buy", f"side='buy', got {seen[0][1] if seen else 'N/A'}")


def test_storage_sink():
    print("test_storage_sink")
    reg, runner, strat, sym_id, _ = make_runner_with_strategy()
    seen = []

    class Sink(lrvx.StorageSink):
        def store(self, sig):
            seen.append(sig)

    runner.set_storage_sink(Sink())
    runner.start()
    runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    runner.stop()
    check(len(seen) == 1, f"StorageSink.store fired once, got {len(seen)}")


def test_risk_manager_drops_signal():
    print("test_risk_manager_drops_signal")
    reg, runner, strat, sym_id, fired_signal = make_runner_with_strategy()

    class RM(lrvx.RiskManager):
        def allow(self, sig):
            return False  # always deny

    runner.set_risk_manager(RM())
    runner.start()
    runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    runner.stop()
    check(len(fired_signal) == 0,
          f"on_signal callback should NOT fire when RM denies, got {len(fired_signal)}")


def test_kill_switch_drops_signal():
    print("test_kill_switch_drops_signal")
    reg, runner, strat, sym_id, fired_signal = make_runner_with_strategy()

    class KS(lrvx.KillSwitch):
        def check(self, sig):
            return False

    runner.set_kill_switch(KS())
    runner.start()
    runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    runner.stop()
    check(len(fired_signal) == 0, "KillSwitch denies → no on_signal")


def test_order_validator_drops_signal():
    print("test_order_validator_drops_signal")
    reg, runner, strat, sym_id, fired_signal = make_runner_with_strategy()

    class V(lrvx.OrderValidator):
        def validate(self, sig):
            return False

    runner.set_order_validator(V())
    runner.start()
    runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    runner.stop()
    check(len(fired_signal) == 0, "OrderValidator rejects → no on_signal")


def test_executor_receives_signals():
    print("test_executor_receives_signals")
    reg, runner, strat, sym_id, _ = make_runner_with_strategy()
    submits = []
    starts = [0]
    stops = [0]

    class E(lrvx.Executor):
        def submit(self, order):
            submits.append((order.symbol, order.side, order.quantity, order.order_type))

        def on_start(self):
            starts[0] += 1

        def on_stop(self):
            stops[0] += 1

    runner.set_executor(E())
    runner.start()
    check(starts[0] == 1, "Executor.on_start fired on runner.start()")
    runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    runner.stop()
    check(stops[0] == 1, "Executor.on_stop fired on runner.stop()")
    check(len(submits) == 1, f"Executor.submit fired once, got {len(submits)}")
    if submits:
        check(submits[0][3] == "market", f"order_type='market', got {submits[0][3]}")


def test_market_data_recorder():
    print("test_market_data_recorder")
    reg = lrvx.SymbolRegistry()
    sym_id = reg.add_symbol("test", "BTC", 0.01)
    runner = lrvx.Runner(reg, lambda sig: None, threaded=False)

    class S(lrvx.Strategy):
        pass

    runner.add_strategy(S(symbols=[sym_id]))

    trades = []
    book_calls = [0]
    starts = [0]

    class R(lrvx.MarketDataRecorderHook):
        def on_trade(self, t):
            trades.append((t.symbol, t.price, t.is_buy))

        def on_book_update(self, symbol, is_snapshot, bids, asks, ts_ns):
            book_calls[0] += 1

        def on_start(self):
            starts[0] += 1

    runner.set_market_data_recorder(R())
    runner.start()
    check(starts[0] == 1, "MarketDataRecorderHook.on_start fired")
    runner.on_trade(sym_id, 101.5, 0.5, True, 5_000)
    runner.on_book_snapshot(sym_id, [100.0, 99.0], [1.0, 2.0],
                             [102.0, 103.0], [1.0, 2.0], 6_000)
    runner.stop()
    check(len(trades) == 1, f"on_trade fired once, got {len(trades)}")
    check(book_calls[0] == 1, "on_book_update fired once")


def test_execution_listener_with_backtest():
    print("test_execution_listener_with_backtest")
    import numpy as np

    reg = lrvx.SymbolRegistry()
    sym_id = reg.add_symbol("test", "BTC", 0.01)
    btr = lrvx.BacktestRunner(reg, fee_rate=0.0, initial_capital=10_000.0)

    fills = []
    submits = []

    class L(lrvx.ExecutionListener):
        def on_filled(self, order):
            fills.append((order.symbol, order.side, order.price, order.quantity))

        def on_submitted(self, order):
            submits.append(order)

    btr.add_execution_listener(L())

    fired = [False]

    class S(lrvx.Strategy):
        def on_bar(self, ctx, bar):
            if fired[0]:
                return
            fired[0] = True
            self.emit_market_buy(sym_id, 1.0)

    btr.set_strategy(S(symbols=[sym_id]))
    # Two bars: an order emitted inside a bar callback fills at the next
    # bar's open, so a single bar leaves nothing for the listener to see.
    btr.run_bars(
        start_time_ns=np.array([1_000_000_000, 2_000_000_000], dtype=np.int64),
        end_time_ns=np.array([1_999_999_999, 2_999_999_999], dtype=np.int64),
        open=np.array([100.0, 100.5]),
        high=np.array([101.0, 101.5]),
        low=np.array([99.0, 99.5]),
        close=np.array([100.5, 101.0]),
        volume=np.array([10.0, 10.0]),
        symbol="BTC",
    )
    check(len(fills) >= 1, f"ExecutionListener.on_filled fired ≥1×, got {len(fills)}")


def test_executor_with_backtest():
    print("test_executor_with_backtest")
    import numpy as np

    reg = lrvx.SymbolRegistry()
    sym_id = reg.add_symbol("test", "BTC", 0.01)
    btr = lrvx.BacktestRunner(reg, fee_rate=0.0, initial_capital=10_000.0)

    submits = []

    class E(lrvx.Executor):
        def submit(self, order):
            submits.append((order.symbol, order.side, order.quantity, order.order_type))

    btr.set_executor(E())

    fired = [False]

    class S(lrvx.Strategy):
        def on_bar(self, ctx, bar):
            if fired[0]:
                return
            fired[0] = True
            self.emit_market_buy(sym_id, 1.0)

    btr.set_strategy(S(symbols=[sym_id]))
    btr.run_bars(
        start_time_ns=np.array([1_000_000_000], dtype=np.int64),
        end_time_ns=np.array([1_999_999_999], dtype=np.int64),
        open=np.array([100.0]),
        high=np.array([101.0]),
        low=np.array([99.0]),
        close=np.array([100.5]),
        volume=np.array([10.0]),
        symbol="BTC",
    )
    check(len(submits) == 1, f"Custom Executor.submit fired once, got {len(submits)}")
    if submits:
        check(submits[0][3] == "market", f"order_type='market', got {submits[0][3]}")


def test_lp_signal_fields():
    print("test_lp_signal_fields")
    reg = lrvx.SymbolRegistry()
    sym_id = reg.add_symbol("test", "ETH-USDC", 0.01)

    seen = []

    def on_signal(sig):
        seen.append(sig)

    runner = lrvx.Runner(reg, on_signal, threaded=False)

    fired = [False]

    class S(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            if fired[0]:
                return
            fired[0] = True
            self.emit_provide_liquidity(sym_id, 1800.0, 2200.0, 5.0)
            self.emit_withdraw_liquidity(sym_id, 2.5)

    strat = S(symbols=[sym_id])
    runner.add_strategy(strat)
    runner.start()
    runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    runner.stop()

    check(len(seen) == 2, f"both liquidity signals fired, got {len(seen)}")
    provide, withdraw = seen[0], seen[1]
    check(provide.order_type == "provide_liquidity",
          f"first signal is provide_liquidity, got {provide.order_type!r}")
    check(abs(provide.range_lower - 1800.0) < 1e-9,
          f"range_lower crosses the boundary, got {provide.range_lower}")
    check(abs(provide.range_upper - 2200.0) < 1e-9,
          f"range_upper crosses the boundary, got {provide.range_upper}")
    check(abs(provide.liquidity - 5.0) < 1e-9,
          f"liquidity crosses the boundary, got {provide.liquidity}")
    check(withdraw.order_type == "withdraw_liquidity",
          f"second signal is withdraw_liquidity, got {withdraw.order_type!r}")
    check(abs(withdraw.liquidity - 2.5) < 1e-9,
          f"withdraw liquidity crosses the boundary, got {withdraw.liquidity}")


def test_log_callback():
    print("test_log_callback")
    msgs = []

    def cb(level, msg):
        msgs.append((level, msg))

    lrvx.set_log_callback(cb)
    # Emit a log line — for now just detach to prove the wiring doesn't
    # crash. The C ABI lacks a public Python-driven log emitter.
    lrvx.set_log_callback(None)
    check(True, "set_log_callback wires + detaches without crash")


# ── Pre-trade gates must fail closed ─────────────────────────────────
#
# Returning 0 (deny) drops the signal entirely; returning 1 (allow) lets it
# propagate.
# include/lrvx/capi/lrvx_capi.h:47 — a call the engine had to stop
# "returns its failure value and leaves a description behind". A gate
# that raised never answered, so its failure value is deny.
#
# Red today: python/hook_bindings.h:364 (also :420, :475) pre-initialises
# `uint8_t result = 1` and invokeUnderGil (:220) swallows the exception,
# so a broken gate is an open gate.


def _gate_denies_on_raise(name, hook, attach):
    reg, runner, strat, sym_id, fired_signal = make_runner_with_strategy()
    attach(runner, hook)
    runner.start()
    raised = None
    try:
        runner.on_trade(sym_id, 100.0, 1.0, True, 1_000)
    except BaseException as exc:      # re-raising is allowed, silence is not
        raised = exc
    runner.stop()
    check(len(fired_signal) == 0,
          f"{name} that raises must deny the signal, "
          f"{len(fired_signal)} got through")
    return raised


def test_risk_manager_denies_when_it_raises():
    print("test_risk_manager_denies_when_it_raises")

    class RM(lrvx.RiskManager):
        def allow(self, sig):
            raise RuntimeError("risk gate is broken")

    _gate_denies_on_raise("RiskManager.allow", RM(),
                          lambda r, h: r.set_risk_manager(h))


def test_kill_switch_denies_when_it_raises():
    print("test_kill_switch_denies_when_it_raises")

    class KS(lrvx.KillSwitch):
        def check(self, sig):
            raise RuntimeError("kill switch is broken")

    _gate_denies_on_raise("KillSwitch.check", KS(),
                          lambda r, h: r.set_kill_switch(h))


def test_order_validator_denies_when_it_raises():
    print("test_order_validator_denies_when_it_raises")

    class OV(lrvx.OrderValidator):
        def validate(self, sig):
            raise RuntimeError("validator is broken")

    _gate_denies_on_raise("OrderValidator.validate", OV(),
                          lambda r, h: r.set_order_validator(h))


def test_no_failures():
    """File-level backstop.

    Each check() above also asserts on the spot; this reports the whole
    file as one collectable case so a check added later without an
    assertion cannot go unnoticed either.
    """
    assert _failed == 0, f"{_failed} check(s) failed; see output above"


if __name__ == "__main__":
    # check() asserts now, so run each case through a guard or the first
    # failure would cut the summary short.
    def _run(fn):
        try:
            fn()
        except AssertionError:
            pass

    for _case in (test_pnl_tracker,
                  test_storage_sink,
                  test_risk_manager_drops_signal,
                  test_kill_switch_drops_signal,
                  test_order_validator_drops_signal,
                  test_executor_receives_signals,
                  test_market_data_recorder,
                  test_execution_listener_with_backtest,
                  test_executor_with_backtest,
                  test_lp_signal_fields,
                  test_log_callback,
                  test_risk_manager_denies_when_it_raises,
                  test_kill_switch_denies_when_it_raises,
                  test_order_validator_denies_when_it_raises):
        _run(_case)
    print(f"\n{_passed} passed, {_failed} failed")
    sys.exit(0 if _failed == 0 else 1)

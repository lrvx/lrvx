"""The report of an exception names the Python method that raised it.

Each hook below defines every method of its base class, and each of them raises
its own name. The log has to bring them as they are written in Python:
"lrvx: Executor.submit raised: ...".
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC


def registry() -> lrvx.SymbolRegistry:
    r = lrvx.SymbolRegistry()
    r.add_symbol("test", "AAA", tick_size=0.01)
    return r


def methods(base: type) -> set[str]:
    return {name for name in vars(base) if not name.startswith("_")}


def raising(base: type) -> object:
    """A hook whose every method raises an error that says `Base.method`."""

    def raises(name: str):
        def method(self, *args):
            raise LookupError(f"{base.__name__}.{name}")

        return method

    return type("Hook", (base,), {name: raises(name) for name in methods(base)})()


class HookNamesTests(unittest.TestCase):
    def setUp(self) -> None:
        self.log: list[str] = []
        lrvx.set_log_callback(lambda level, message: self.log.append(message))
        self.addCleanup(lrvx.set_log_callback, None)

    def assert_reported(self, base: type, names: set[str]) -> None:
        """The log names every method in `names`, each with the error of that method."""
        first_lines = {message.splitlines()[0] for message in self.log}
        expected = {f"{base.__name__}.{name}" for name in names}
        self.assertEqual(first_lines, {f"lrvx: {name} raised: LookupError: {name}"
                                       for name in expected})

    def live(self, setter: str, base: type) -> tuple[lrvx.Runner, lrvx.Strategy]:
        runner = lrvx.Runner(registry(), None)
        strategy = lrvx.Strategy([1])
        runner.add_strategy(strategy)
        getattr(runner, setter)(raising(base))
        runner.start()
        self.addCleanup(runner.stop)
        return runner, strategy

    def test_executor(self) -> None:
        runner, s = self.live("set_executor", lrvx.Executor)
        order = s.limit_buy(90.0, 1.0)
        s.modify_order(order, 91.0, 1.0)
        s.cancel_order(order)
        s.cancel_all_orders()
        s.stop_market("sell", 80.0, 1.0)
        runner.stop()
        # No Python strategy sends an OCO pair, and a runner does not ask an
        # executor for its capabilities.
        self.assert_reported(lrvx.Executor,
                             methods(lrvx.Executor) - {"submit_oco", "capabilities"})

    def test_market_data_recorder(self) -> None:
        runner, _ = self.live("set_market_data_recorder", lrvx.MarketDataRecorderHook)
        runner.on_trade(1, 100.0, 1.0, True, T0)
        runner.on_book_snapshot(1, [99.0], [1.0], [101.0], [1.0], T0)
        runner.on_book_top(1, (99.0, 1.0), (101.0, 1.0), T0)
        runner.stop()
        self.assert_reported(lrvx.MarketDataRecorderHook, methods(lrvx.MarketDataRecorderHook))

    def test_signal_hooks(self) -> None:
        for setter, base in (("set_pnl_tracker", lrvx.PnLTracker),
                             ("set_storage_sink", lrvx.StorageSink)):
            with self.subTest(setter):
                self.log.clear()
                _, s = self.live(setter, base)
                s.market_buy(1.0)
                self.assert_reported(base, methods(base))

    def test_gates(self) -> None:
        for setter, base in (("set_kill_switch", lrvx.KillSwitch),
                             ("set_risk_manager", lrvx.RiskManager),
                             ("set_order_validator", lrvx.OrderValidator)):
            with self.subTest(setter):
                self.log.clear()
                _, s = self.live(setter, base)
                s.market_buy(1.0)
                self.assert_reported(base, methods(base))

    def backtest(self, attach) -> tuple[lrvx.BacktestRunner, lrvx.Strategy]:
        bt = lrvx.BacktestRunner(registry(), 0.0, 1e6)
        strategy = lrvx.Strategy([1])
        bt.set_strategy(strategy)
        attach(bt)
        bt.begin_session(None)
        bt.session_trade(1, 100.0, 1.0, True, T0)
        return bt, strategy

    def test_execution_listener(self) -> None:
        listener = raising(lrvx.ExecutionListener)
        bt, s = self.backtest(lambda bt: bt.add_execution_listener(listener))
        s.trailing_stop("sell", 5.0, 1.0)
        s.stop_market("sell", 99.0, 1.0)
        order = s.limit_buy(90.0, 1.0)
        s.modify_order(order, 91.0, 1.0)
        s.cancel_all_orders()
        bt.session_book_snapshot(1, [(99.5, 1.0)], [(100.5, 1.0)], T0 + SEC)
        s.limit_buy(100.5, 1.0, tif="post_only")
        s.limit_buy(100.5, 5.0)
        s.trailing_stop("sell", 5.0, 1.0)
        bt.session_trade(1, 110.0, 1.0, True, T0 + 2 * SEC)
        bt.session_trade(1, 98.0, 1.0, True, T0 + 3 * SEC)
        bt.end_session()
        # Without a latency model a cancel is answered at once, and no Python
        # strategy sets when its order expires.
        self.assert_reported(lrvx.ExecutionListener,
                             methods(lrvx.ExecutionListener) - {"on_pending_cancel", "on_expired"})

    def test_pnl_tracker_of_a_backtest(self) -> None:
        tracker = raising(lrvx.PnLTracker)
        bt, s = self.backtest(lambda bt: bt.set_pnl_tracker(tracker))
        s.market_buy(1.0)
        bt.end_session()
        self.assert_reported(lrvx.PnLTracker, {"on_signal"})


if __name__ == "__main__":
    unittest.main()

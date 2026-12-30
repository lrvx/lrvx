"""A strategy the user keeps after its runner is gone, or after the runner took
another one.

What the run left can still be read: the position, the context, the closed
bars, the names of the symbols. An order goes nowhere, so an emit returns 0, as
for a strategy that was never attached.
"""
from __future__ import annotations

import gc
import sys
import tempfile
import threading
import time
import unittest
import weakref
from pathlib import Path

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

SECOND = 10**9
# How long a wait may last before the test fails.
LIMIT = 30.0


class _Buyer(lrvx.Strategy):
    """Buys `qty` once, on its first trade or bar."""

    def __init__(self, symbols, qty: float = 2.0) -> None:
        super().__init__(symbols)
        self.qty = qty
        self.bought = 0

    def on_trade(self, ctx, trade) -> None:
        if not self.bought:
            self.bought = self.market_buy(self.qty)

    def on_bar(self, ctx, bar) -> None:
        self.on_trade(ctx, bar)


def _registry() -> tuple[lrvx.SymbolRegistry, int, int]:
    registry = lrvx.SymbolRegistry()
    btc = int(registry.add_symbol("test", "BTC", tick_size=0.01))
    eth = int(registry.add_symbol("test", "ETH", tick_size=0.01))
    return registry, btc, eth


def _backtest(strategy: lrvx.Strategy, registry: lrvx.SymbolRegistry,
              price: float = 100.0) -> lrvx.BacktestRunner:
    runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
    runner.set_strategy(strategy)
    _run(runner, price)
    return runner


def _run(runner: lrvx.BacktestRunner, price: float = 100.0) -> None:
    runner.run_ohlcv(np.array([1, 2, 3], dtype=np.int64) * SECOND, np.full(3, price), "BTC")


class StrategyOutlivesRunnerTests(unittest.TestCase):
    def assert_sends_nothing(self, strategy: lrvx.Strategy) -> None:
        # Every method that sends something. The first argument is the symbol.
        orders = {
            "emit_market_buy": (1.0,),
            "emit_market_sell": (1.0,),
            "emit_limit_buy": (100.0, 1.0),
            "emit_limit_sell": (100.0, 1.0),
            "emit_limit_buy_tif": (100.0, 1.0, "ioc"),
            "emit_limit_sell_tif": (100.0, 1.0, "ioc"),
            "emit_stop_market": ("sell", 90.0, 1.0),
            "emit_stop_limit": ("sell", 90.0, 89.0, 1.0),
            "emit_take_profit_market": ("sell", 110.0, 1.0),
            "emit_take_profit_limit": ("sell", 110.0, 109.0, 1.0),
            "emit_trailing_stop": ("sell", 1.0, 1.0),
            "emit_trailing_stop_percent": ("sell", 100, 1.0),
            "emit_close_position": (),
            "emit_provide_liquidity": (90.0, 110.0, 1.0),
            "emit_withdraw_liquidity": (1.0,),
        }
        requests = {"emit_cancel", "emit_cancel_all", "emit_modify"}
        self.assertEqual({name for name in dir(lrvx.Strategy) if name.startswith("emit_")},
                         orders.keys() | requests)
        for name, args in orders.items():
            with self.subTest(name=name):
                self.assertEqual(getattr(strategy, name)(1, *args), 0)
        strategy.emit_cancel(1)
        strategy.emit_cancel_all(1)
        strategy.emit_modify(1, 100.0, 1.0)

    def test_after_a_backtest(self) -> None:
        registry, btc, eth = _registry()
        strategy = _Buyer([btc])
        runner = _backtest(strategy, registry)
        kept = weakref.ref(registry)
        del runner, registry
        gc.collect()

        self.assertIsNotNone(kept())
        self.assertEqual(strategy.position(), 2.0)
        self.assertEqual(strategy.position("BTC"), 2.0)
        self.assertEqual(strategy.ctx().position, 2.0)
        self.assertEqual(strategy.ctx().entry_price, 100.0)
        self.assertEqual(strategy.last_price(), 100.0)
        # The name comes from the registry.
        self.assertEqual(strategy.ctx(eth).symbol, "ETH")
        self.assert_sends_nothing(strategy)

    def test_after_a_live_run(self) -> None:
        for threaded in (False, True):
            with self.subTest(threaded=threaded):
                registry, btc, _ = _registry()
                strategy = _Buyer([btc])
                sent = []
                runner = lrvx.Runner(registry, lambda signal, sent=sent: sent.append(signal.order_id),
                                     threaded=threaded)
                runner.add_strategy(strategy)
                runner.seed_position(strategy, btc, 3.0, 100.0)
                runner.start()
                runner.on_trade(btc, 101.0, 1.0, True, SECOND)
                runner.on_bar(btc, 1.0, 4.0, 1.0, 3.0, start_time_ns=SECOND,
                              end_time_ns=2 * SECOND, bar_type=0, bar_type_param=60)
                runner.drain()
                runner.stop()
                self.assertEqual(sent, [strategy.bought])
                del runner, registry
                gc.collect()

                self.assertEqual(strategy.position(), 3.0)
                self.assertEqual(strategy.ctx().position, 3.0)
                self.assertEqual(strategy.last_closed_bar(btc, 0, 60)["close"], 3.0)
                self.assert_sends_nothing(strategy)
                self.assertEqual(sent, [strategy.bought])

    def test_a_runner_gone_without_stop(self) -> None:
        for threaded in (False, True):
            with self.subTest(threaded=threaded):
                registry, btc, _ = _registry()
                strategy = _Buyer([btc])
                runner = lrvx.Runner(registry, None, threaded=threaded)
                runner.add_strategy(strategy)
                runner.start()
                runner.on_trade(btc, 101.0, 1.0, True, SECOND)
                runner.drain()
                del runner
                gc.collect()
                self.assertEqual(strategy.last_price(), 101.0)
                self.assert_sends_nothing(strategy)

    def test_each_strategy_keeps_the_end_of_its_own_backtest(self) -> None:
        registry, btc, _ = _registry()
        first, second = _Buyer([btc], 2.0), _Buyer([btc], 5.0)
        runner = _backtest(first, registry)
        runner.set_strategy(second)
        self.assertEqual(first.position(), 2.0)
        self.assert_sends_nothing(first)
        _run(runner, 200.0)
        self.assertEqual((first.position(), first.last_price()), (2.0, 100.0))
        self.assertEqual((second.position(), second.last_price()), (5.0, 200.0))

    def test_a_symbol_traded_without_a_subscription(self) -> None:
        registry, btc, eth = _registry()

        class BuysEth(lrvx.Strategy):
            wanted = 2.0

            def on_trade(self, ctx, trade) -> None:
                if self.wanted:
                    self.market_buy(self.wanted, eth)
                    self.wanted = 0.0

        def tape(runner) -> None:
            runner.begin_session(None)
            runner.session_trade(eth, 10.0, 5.0, True, 1)
            runner.session_trade(btc, 100.0, 5.0, True, 2)
            runner.end_session()

        strategy = BuysEth([btc])
        for wanted in (2.0, 0.0):
            with self.subTest(wanted=wanted):
                strategy.wanted = wanted
                runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
                runner.set_strategy(strategy)
                tape(runner)
                self.assertEqual(strategy.position(eth), wanted)
                del runner
                gc.collect()
                self.assertEqual(strategy.position(eth), wanted)

    def test_a_second_run_leaves_nothing_of_the_first(self) -> None:
        registry, btc, eth = _registry()

        class BuysOnce(lrvx.Strategy):
            runs = 0

            def on_start(self) -> None:
                self.runs += 1

            def on_trade(self, ctx, trade) -> None:
                if self.runs == 1:
                    self.market_buy(1.0, eth)
                    self.market_buy(1.0, btc)

        strategy = BuysOnce([btc])
        runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
        runner.set_strategy(strategy)
        with tempfile.TemporaryDirectory() as tape:
            writer = lrvx.DataWriter(tape)
            for n, (symbol, price) in enumerate([(eth, 10.0), (btc, 100.0), (eth, 10.0)], 1):
                writer.write_trade(n * SECOND, n * SECOND, price, 5.0, n, symbol, 0)
            writer.close()
            runner.run_tape(tape)
            self.assertEqual((strategy.position(btc), strategy.position(eth)), (1.0, 1.0))
            runner.run_tape(tape)
        del runner
        gc.collect()
        self.assertEqual((strategy.position(btc), strategy.position(eth)), (0.0, 0.0))

    def test_a_replaced_strategy(self) -> None:
        registry, btc, _ = _registry()
        old, new = _Buyer([btc]), _Buyer([btc])
        runner = lrvx.Runner(registry, None)
        runner.add_strategy(old)
        runner.seed_position(old, btc, 3.0, 100.0)
        runner.start()
        runner.replace_strategy(0, new)
        runner.on_trade(btc, 101.0, 1.0, True, SECOND)
        runner.stop()
        del runner, registry
        gc.collect()
        for strategy in (old, new):
            self.assertEqual(strategy.position(), 3.0)
            self.assertEqual(strategy.last_price(), 101.0)
            self.assert_sends_nothing(strategy)

    def test_a_runner_gone_while_a_swap_is_being_delivered(self) -> None:
        for threaded in (False, True):
            with self.subTest(threaded=threaded):
                registry, btc, _ = _registry()
                sent: list[int] = []
                runner = lrvx.Runner(registry, lambda signal, sent=sent: sent.append(signal.order_id),
                                     threaded=threaded)
                kept, inside, go = threading.Event(), threading.Event(), threading.Event()

                class Old(lrvx.Strategy):
                    def on_stop(self, runner=weakref.ref(runner), kept=kept) -> None:
                        feeder = threading.Thread(target=self.feed, args=(runner(),))
                        feeder.start()
                        feeder.join()
                        kept.wait(LIMIT)

                    def feed(self, runner) -> None:
                        for price in (101.0, 102.0, 103.0):
                            runner.on_trade(btc, price, 1.0, True, SECOND)
                        # Comes after the trades, and is not kept.
                        runner.on_order_event(1, btc, "buy", "ACCEPTED")

                    def on_order_update(self, ctx, event, kept=kept) -> None:
                        kept.set()

                class New(lrvx.Strategy):
                    def __init__(self, symbols) -> None:
                        super().__init__(symbols)
                        self.seen: list[tuple[float, int]] = []

                    def on_trade(self, ctx, trade, inside=inside, go=go) -> None:
                        inside.set()
                        go.wait(LIMIT)
                        # Let the runner go on with its end, if it does not wait.
                        time.sleep(0.05)
                        self.seen.append((trade.price, self.market_buy(1.0)))

                runner.add_strategy(Old([btc]))
                runner.start()
                new = New([btc])
                runner.replace_strategy(0, new)
                self.assertTrue(inside.wait(LIMIT))
                go.set()
                del runner
                gc.collect()
                time.sleep(0.05)
                # What was in delivery got through, and nothing came after it.
                self.assertEqual([price for price, _ in new.seen], [101.0])
                self.assertEqual(sent, [order for _, order in new.seen])
                self.assertNotEqual(sent, [0])
                self.assert_sends_nothing(new)

    def test_the_next_runner_starts_it_afresh(self) -> None:
        registry, btc, _ = _registry()
        strategy = _Buyer([btc])
        _backtest(strategy, registry)
        gc.collect()
        strategy.bought = 0
        runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
        runner.set_strategy(strategy)
        self.assertEqual((strategy.position(), strategy.last_price()), (0.0, 0.0))
        _run(runner, 200.0)
        self.assertNotEqual(strategy.bought, 0)
        self.assertEqual((strategy.position(), strategy.last_price()), (2.0, 200.0))

    def test_a_strategy_nobody_keeps_goes_with_its_runner(self) -> None:
        registry, btc, _ = _registry()
        strategy = _Buyer([btc])
        gone = weakref.ref(strategy)
        runner = _backtest(strategy, registry)
        kept_by = weakref.ref(registry)
        del strategy
        gc.collect()
        self.assertIsNotNone(gone())
        del runner, registry
        gc.collect()
        self.assertIsNone(gone())
        self.assertIsNone(kept_by())


class WalkForwardStrategiesTests(unittest.TestCase):
    BARS = 40

    def _folds(self, factory) -> list:
        registry, _, _ = _registry()
        runner = lrvx.WalkForwardRunner(registry, 0.0, 10_000.0, mode="sliding", train_size=10,
                                        test_size=10, step=10)
        runner.set_strategy_factory(factory)
        start = np.arange(self.BARS, dtype=np.int64) * SECOND
        close = np.arange(self.BARS, dtype=np.float64) + 100.0
        return runner.run_bars(start, start + 1, close, close, close, close, close, "BTC")

    def test_every_strategy_can_be_read_from_the_end_of_its_run_on(self) -> None:
        made: list[_Buyer] = []
        seen: list[tuple[float, int]] = []

        def factory(_fold: int) -> _Buyer:
            if made:
                # The run of the last one is over, and its runner is gone.
                seen.append((made[-1].position(), made[-1].market_buy(1.0)))
            made.append(_Buyer([1], qty=float(len(made) + 1)))
            return made[-1]

        folds = self._folds(factory)
        gc.collect()
        self.assertEqual(len(made), 2 * len(folds))
        self.assertEqual(seen, [(float(i + 1), 0) for i in range(len(made) - 1)])
        self.assertEqual([s.position() for s in made], [float(i + 1) for i in range(len(made))])
        # Train and test windows of ten bars, a step apart.
        self.assertEqual([s.last_price() for s in made],
                         [109.0, 119.0, 119.0, 129.0, 129.0, 139.0])

    def test_a_strategy_the_factory_does_not_keep_goes_after_its_run(self) -> None:
        alive: list[weakref.ref] = []

        def factory(_fold: int) -> _Buyer:
            gc.collect()
            strategy = _Buyer([1])
            alive.append(weakref.ref(strategy))
            return strategy

        self._folds(factory)
        gc.collect()
        self.assertGreater(len(alive), 2)
        self.assertEqual([ref() for ref in alive], [None] * len(alive))

    def test_a_factory_that_returns_no_strategy_is_named(self) -> None:
        for wrong in (None, 7, _Buyer):
            with self.subTest(wrong=wrong):
                with self.assertRaisesRegex(TypeError, "factory must return an lrvx.Strategy"):
                    self._folds(lambda _fold, wrong=wrong: wrong)


if __name__ == "__main__":
    unittest.main()

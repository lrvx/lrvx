"""CSV readers keep the fraction of a number under a comma locale.

A program that calls ``locale.setlocale(locale.LC_ALL, "")`` for a German,
French or Russian user switches the C locale to one that writes a comma as
the decimal separator. ``std::stod`` follows it, so ``Engine.load_csv``,
``BacktestRunner.run_csv`` and ``WalkForwardRunner.run_csv`` read ``101.75``
as ``101`` and orders filled at other prices, with no error. They now read a
dot whatever the locale. Each test skips itself on a machine with no such
locale, and puts the old locale back.
"""

from __future__ import annotations

import contextlib
import locale
import os
import tempfile
import unittest

import lrvx

_COMMA_LOCALES = (
    "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8",
    "ru_RU.UTF-8", "ru_RU.utf8", "it_IT.UTF-8", "es_ES.UTF-8",
    "German_Germany.1252", "French_France.1252",
)

_ROWS = [
    # timestamp (ms), open, high, low, close, volume
    ("1700000000000", "100.5", "101.75", "99.25", "100.75", "1.5"),
    ("1700000060000", "+100.75", " 102.5", "100.25", "101.25", "2.25"),
    ("1700000120000", "101.25", "101.5", "1.0025e2", "100.5", "0.0001"),
    ("1700000180000", "100.5", "100.875", "99.5", "99.75", "3"),
    ("1700000240000", "99.75", "100.25", "99.125", "100.125", "0.5"),
    ("1700000300000", "100.125", "100.5", "99.875", "100.375", "1.25"),
]
_CLOSES = [100.75, 101.25, 100.5, 99.75, 100.125, 100.375]


@contextlib.contextmanager
def _comma_locale(test: unittest.TestCase):
    old = locale.setlocale(locale.LC_ALL)
    for name in _COMMA_LOCALES:
        try:
            locale.setlocale(locale.LC_ALL, name)
        except locale.Error:
            continue
        if locale.localeconv()["decimal_point"] == ",":
            break
    else:
        locale.setlocale(locale.LC_ALL, old)
        test.skipTest("no locale with a decimal comma on this machine")
    try:
        yield
    finally:
        locale.setlocale(locale.LC_ALL, old)


class _RecordPrices(lrvx.Strategy):
    def __init__(self, syms, seen):
        super().__init__(syms)
        self.seen = seen

    def on_trade(self, ctx, t):
        self.seen.append(t.price)


class DecimalLocaleTests(unittest.TestCase):
    def setUp(self) -> None:
        fd, self.csv = tempfile.mkstemp(suffix=".csv")
        with os.fdopen(fd, "w") as f:
            f.write("timestamp,open,high,low,close,volume\n")
            for row in _ROWS:
                f.write(",".join(row) + "\n")

    def tearDown(self) -> None:
        os.unlink(self.csv)

    def test_engine_load_csv(self):
        with _comma_locale(self):
            engine = lrvx.Engine(1000.0, 0.0)
            engine.load_csv(self.csv, "BTCUSDT")
        self.assertEqual(engine.open("BTCUSDT").tolist(),
                         [100.5, 100.75, 101.25, 100.5, 99.75, 100.125])
        self.assertEqual(engine.high("BTCUSDT").tolist(),
                         [101.75, 102.5, 101.5, 100.875, 100.25, 100.5])
        self.assertEqual(engine.low("BTCUSDT").tolist(),
                         [99.25, 100.25, 100.25, 99.5, 99.125, 99.875])
        self.assertEqual(engine.close("BTCUSDT").tolist(), _CLOSES)
        self.assertEqual(engine.volume("BTCUSDT").tolist(),
                         [1.5, 2.25, 0.0001, 3.0, 0.5, 1.25])

    def test_backtest_runner_run_csv(self):
        reg = lrvx.SymbolRegistry()
        btc = reg.add_symbol("exchange", "BTCUSDT", 0.001)
        seen: list[float] = []
        runner = lrvx.BacktestRunner(reg, fee_rate=0.0, initial_capital=10_000.0)
        runner.set_strategy(_RecordPrices([btc], seen))
        with _comma_locale(self):
            runner.run_csv(self.csv, "BTCUSDT")
        self.assertEqual(seen, _CLOSES)

    def test_walk_forward_runner_run_csv(self):
        reg = lrvx.SymbolRegistry()
        btc = reg.add_symbol("exchange", "BTCUSDT", 0.001)
        seen: list[float] = []
        wfr = lrvx.WalkForwardRunner(
            reg, mode="sliding", train_size=2, test_size=2, step=2,
            fee_rate=0.0, initial_capital=10_000,
        )
        wfr.set_strategy_factory(lambda _i: _RecordPrices([btc], seen))
        with _comma_locale(self):
            folds = wfr.run_csv(self.csv, "BTCUSDT")
        self.assertGreater(len(folds), 0)
        self.assertTrue(seen)
        self.assertTrue(set(seen) <= set(_CLOSES), seen)
        self.assertIn(100.125, seen)


if __name__ == "__main__":
    unittest.main()

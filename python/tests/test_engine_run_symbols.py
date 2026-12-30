"""``Engine.run``: a signal is sent on the bars of its own symbol.

A signal is sent on the first bar of its own symbol whose time is at or past
the signal's, and a market signal fills at that bar's close. So a symbol
trades the same alone and next to others, whatever order they were loaded
in. Signals of one moment are sent in the order they were added, and a
signal later than the last bar of its symbol is not sent.

The bars: B has one at minutes 1, 3, 5, 7 and 9, each close twice the one
before, so the bar a signal was filled on shows in the PnL. A has a bar every
minute, two of them after B's last one, and C has a few between the minutes.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_engine_run_symbols.py
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import numpy as np  # noqa: E402

import lrvx  # noqa: E402

CAPITAL = 100_000.0
T0 = 1_767_225_600  # seconds; Engine normalises to nanoseconds

BARS = {
    "A": [(m, 100.0 + m) for m in range(12)],
    "B": [(1, 10.0), (3, 20.0), (5, 40.0), (7, 80.0), (9, 160.0)],
    "C": [(0.5, 500.0), (2.5, 530.0), (6.5, 510.0), (10.5, 590.0)],
}
B_LAST_CLOSE = 160.0
B_ALONE_AND_WITH_A = (["B"], ["A", "B"], ["B", "A"])


def _ts(minute):
    return T0 + round(minute * 60)


def _engine(symbols, bars=BARS, fee_rate=0.0):
    engine = lrvx.Engine(CAPITAL, fee_rate)
    for symbol in symbols:
        close = np.array([c for _, c in bars[symbol]])
        engine.load_ohlcv({
            "ts": np.array([_ts(m) for m, _ in bars[symbol]], dtype=np.int64),
            "open": close - 0.5, "high": close + 1.0, "low": close - 1.0,
            "close": close, "volume": np.full(len(close), 10.0),
        }, symbol)
    return engine


def _signals(entries):
    """Entries are (method, minute, qty, symbol) or, for a limit signal,
    (method, minute, price, qty, symbol)."""
    signals = lrvx.SignalBuilder()
    for method, minute, *rest in entries:
        getattr(signals, method)(_ts(minute), *rest)
    return signals


def _run(symbols, entries, default_symbol=0, **engine_args):
    stats = _engine(symbols, **engine_args).run(_signals(entries), default_symbol)
    return stats.total_trades, stats.net_pnl, stats.unrealized_pnl


class SignalsUseTheBarsOfTheirOwnSymbol(unittest.TestCase):

    def test_a_symbol_trades_the_same_alone_and_next_to_another(self):
        # The buy at minute 2 fills on B's bar of minute 3 at 20, the sell on
        # the bar of its own minute, 7, at 80.
        entries = [("buy", 2, 1.0, "B"), ("sell", 7, 1.0, "B")]
        for symbols in B_ALONE_AND_WITH_A:
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, entries), (1, 60.0, 0.0))

    def test_a_market_signal_fills_on_the_first_own_bar_at_or_past_it(self):
        for minute in np.arange(0, 9.5, 0.5):
            entry = next(close for m, close in BARS["B"] if m >= minute)
            for symbols in B_ALONE_AND_WITH_A:
                with self.subTest(minute=minute, loaded=symbols):
                    self.assertEqual(_run(symbols, [("buy", minute, 1.0, "B")]),
                                     (0, 0.0, B_LAST_CLOSE - entry))

    def test_signals_between_two_bars_are_all_sent_on_the_later_one(self):
        # Bought 4 at 40 (minute 5), sold 3 of them at 80 (minute 7).
        entries = [("buy", 3.1, 1.0, "B"), ("buy", 4, 2.0, "B"), ("buy", 4.9, 1.0, "B"),
                   ("sell", 5.5, 1.0, "B"), ("sell", 6, 2.0, "B")]
        for symbols in B_ALONE_AND_WITH_A:
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, entries), (2, 120.0, 120.0))

    def test_signals_may_be_added_out_of_time_order(self):
        entries = [("sell", 7, 1.0, "B"), ("sell", 11, 1.0, "A"), ("buy", 2, 1.0, "B"),
                   ("buy", 4, 1.0, "A")]
        for symbols in (["A", "B"], ["B", "A"]):
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, entries), (2, 60.0 + 7.0, 0.0))
        self.assertEqual(_run(["B"], [("sell", 7, 1.0, "B"), ("buy", 2, 1.0, "B")]), (1, 60.0, 0.0),
                         "the later of two added first")

    def test_bars_may_be_loaded_out_of_time_order(self):
        # Bought at the earlier bar, 10, and valued at the later one, 20.
        bars = {"A": BARS["A"], "D": [(2, 20.0), (1, 10.0)]}
        for symbols in (["D"], ["A", "D"], ["D", "A"]):
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, [("buy", 1, 1.0, "D")], bars=bars), (0, 0.0, 10.0))

    def test_a_limit_signal_is_sent_on_its_own_symbols_bar(self):
        cases = [
            # Sent at 40, below its limit: filled there.
            ("buy filled at once", ("limit_buy", 4, 45.0, 1.0, "B"), 160.0 - 40.0),
            # At minute 4 B still stands at 20, but the signal is sent at 40.
            ("buy that missed its price", ("limit_buy", 4, 30.0, 1.0, "B"), 0.0),
            ("sell filled at once", ("limit_sell", 4, 35.0, 1.0, "B"), 40.0 - 160.0),
            # Rests from minute 3 until B trades at 80; A is above 50 throughout.
            ("resting sell", ("limit_sell", 2, 50.0, 1.0, "B"), 50.0 - 160.0),
        ]
        for name, entry, unrealized in cases:
            for symbols in B_ALONE_AND_WITH_A:
                with self.subTest(name, loaded=symbols):
                    self.assertEqual(_run(symbols, [entry]), (0, 0.0, unrealized))

    def test_symbols_that_all_trade_add_up_to_their_own_runs(self):
        entries = [
            ("buy", 2, 1.0, "B"), ("sell", 2, 3.0, "A"), ("buy", 1, 2.0, "C"),
            ("sell", 4, 0.5, "B"), ("limit_buy", 4, 103.5, 1.0, "A"), ("sell", 4, 1.0, "C"),
            ("limit_sell", 5.5, 100.0, 0.5, "B"), ("buy", 8, 2.0, "A"), ("sell", 9, 3.0, "C"),
            ("sell", 8.5, 2.0, "B"), ("buy", 10, 4.0, "A"),
        ]
        fields = ("total_trades", "winning_trades", "losing_trades", "total_pnl", "total_fees",
                  "net_pnl", "gross_profit", "gross_loss", "unrealized_pnl")

        def run(symbols, signals):
            stats = _engine(symbols, fee_rate=0.001).run(_signals(signals))
            return np.array([getattr(stats, field) for field in fields])

        own = {s: [e for e in entries if e[-1] == s] for s in BARS}
        alone = {s: run([s], own[s]) for s in BARS}
        for s in BARS:
            self.assertGreater(alone[s][0], 0, f"{s} closes trades of its own")
        for symbols in (["A", "B", "C"], ["C", "B", "A"], ["B", "C", "A"]):
            for s in BARS:
                with self.subTest(trading=s, loaded=symbols):
                    np.testing.assert_allclose(run(symbols, own[s]), alone[s], atol=1e-6)
            with self.subTest(trading="all", loaded=symbols):
                np.testing.assert_allclose(run(symbols, entries), sum(alone.values()), atol=1e-6)

    def test_signals_without_a_symbol_follow_the_default_symbols_bars(self):
        entries = [("buy", 2, 1.0), ("sell", 7, 1.0)]
        on_a, on_b = (1, 107.0 - 102.0, 0.0), (1, 60.0, 0.0)
        self.assertEqual(_run(["A", "B"], entries), on_a, "the first loaded symbol")
        self.assertEqual(_run(["B", "A"], entries), on_b, "the first loaded symbol")
        self.assertEqual(_run(["A", "B"], entries, default_symbol=1), on_a)
        self.assertEqual(_run(["A", "B"], entries, default_symbol=2), on_b)
        self.assertEqual(_run(["B", "A"], entries, default_symbol=2), on_a)

    def test_named_and_unnamed_signals_of_one_symbol_share_its_bars(self):
        entries = [("buy", 2, 1.0), ("sell", 7, 1.0, "B"), ("buy", 2, 1.0, "A"),
                   ("sell", 7, 1.0, "A")]
        self.assertEqual(_run(["B", "A"], entries), (2, 60.0 + 5.0, 0.0))
        self.assertEqual(_run(["A", "B"], entries, default_symbol=2), (2, 60.0 + 5.0, 0.0))


class SignalsOfOneMoment(unittest.TestCase):
    # Buying 3 and selling them one by one closes three trades, and so does
    # selling 3 and buying them back. In another order some of the ones open a
    # position instead, and fewer trades close. The three moments are added in
    # turns, 80 signals each.
    ROUNDS = 10
    MOMENTS = (8, 4, 6)
    TRADES = ROUNDS * len(MOMENTS) * 2 * 3

    def _entries(self, symbols):
        entries = []
        for _ in range(self.ROUNDS):
            for minute in self.MOMENTS:
                for first, then in (("buy", "sell"), ("sell", "buy")):
                    entries += [(first, minute, 3.0, s) for s in symbols]
                    entries += [(then, minute, 1.0, s) for s in symbols] * 3
        return entries

    def test_are_sent_in_the_order_they_were_added(self):
        for symbols in B_ALONE_AND_WITH_A:
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, self._entries(["B"])), (self.TRADES, 0.0, 0.0))

    def test_keep_that_order_when_two_symbols_take_turns(self):
        for symbols in (["A", "B"], ["B", "A"]):
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, self._entries(["A", "B"])),
                                 (2 * self.TRADES, 0.0, 0.0))

    def test_bars_of_one_moment_are_replayed_in_the_order_they_were_loaded(self):
        # 40 rows of minute 1 and 40 of minute 2, loaded in turns. A signal is
        # sent on the first row of its moment, and the position is valued at
        # the last row of all.
        rows = [(1 + i % 2, 1000.0 + i) for i in range(80)]
        bars = {"A": BARS["A"], "D": rows}
        for symbols in (["D"], ["A", "D"], ["D", "A"]):
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, [("buy", 1, 1.0, "D")], bars=bars),
                                 (0, 0.0, 1079.0 - 1000.0))
                self.assertEqual(_run(symbols, [("buy", 2, 1.0, "D")], bars=bars),
                                 (0, 0.0, 1079.0 - 1001.0))


class SignalsWithNoBarLeft(unittest.TestCase):

    def test_a_signal_past_the_last_bar_of_its_symbol_is_not_sent(self):
        # B's last bar is at minute 9; A has bars at 10 and 11.
        for late in (9.5, 10, 11, 20):
            entries = [("buy", 3, 1.0, "B"), ("sell", late, 1.0, "B")]
            for symbols in B_ALONE_AND_WITH_A:
                with self.subTest(late=late, loaded=symbols):
                    self.assertEqual(_run(symbols, entries), (0, 0.0, 160.0 - 20.0),
                                     "the position stays open")

    def test_a_symbol_whose_signals_all_come_after_its_bars_does_not_trade(self):
        entries = [("buy", 10, 1.0, "B"), ("limit_buy", 10, 500.0, 1.0, "B"),
                   ("sell", 11, 3.0, "B")]
        for symbols in B_ALONE_AND_WITH_A:
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, entries), (0, 0.0, 0.0))

    def test_an_unsent_signal_does_not_hold_back_another_symbol(self):
        entries = [("buy", 3, 1.0, "A"), ("buy", 10, 1.0, "B"), ("sell", 11, 1.0, "A")]
        for symbols in (["A", "B"], ["B", "A"]):
            with self.subTest(loaded=symbols):
                self.assertEqual(_run(symbols, entries), (1, 111.0 - 103.0, 0.0))

    def test_no_signals_trade_nothing(self):
        for symbols in B_ALONE_AND_WITH_A:
            with self.subTest(loaded=symbols):
                stats = _engine(symbols).run(lrvx.SignalBuilder())
                self.assertEqual((stats.total_trades, stats.total_fees, stats.net_pnl), (0, 0, 0))
                self.assertEqual((stats.final_capital, stats.final_equity), (CAPITAL, CAPITAL))


if __name__ == "__main__":
    unittest.main()

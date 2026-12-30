"""Tests for ``lrvx.report.write_html``.

Render the HTML report with synthetic stats / equity / trades and
assert the file is non-empty, self-contained (no external assets),
and that the key metrics show up where expected.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import lrvx  # noqa: E402
from lrvx.report import render_html, write_html  # noqa: E402


_STATS = {
    "total_trades": 187,
    "winning_trades": 124,
    "losing_trades": 63,
    "initial_capital": 10000.0,
    "final_capital": 9879.0,
    "net_pnl": -121.0,
    "total_fees": 8.4,
    "max_drawdown_pct": 1.503,
    "win_rate": 0.663,
    "sharpe_ratio": -4.5746,
    "profit_factor": 0.92,
    "return_pct": -1.2103,
}

_EQUITY = {
    "timestamp_ns": [1_700_000_000_000_000_000 + i * 60_000_000_000
                     for i in range(200)],
    "equity": [10000.0 - 0.6 * i + (i % 7) * 0.3 for i in range(200)],
    "drawdown_pct": [(0.6 * i / 10000.0) * 100 for i in range(200)],
}

_TRADES = {
    "symbol": [1] * 5,
    "side": [0, 1, 0, 1, 0],
    "entry_price": [100.0, 101.5, 99.0, 100.7, 99.5],
    "exit_price": [100.5, 99.0, 100.0, 99.5, 100.5],
    "quantity": [0.01] * 5,
    "pnl": [0.5, 2.5, 1.0, 1.2, 1.0],
    "fee": [0.04, 0.04, 0.04, 0.04, 0.04],
    "entry_time_ns": [1_700_000_000_000_000_000] * 5,
    "exit_time_ns": [1_700_000_001_000_000_000] * 5,
}


class ReportHtmlTests(unittest.TestCase):

    def test_render_html_is_non_empty(self):
        html = render_html(_STATS, equity_curve=_EQUITY, trades=_TRADES)
        self.assertGreater(len(html), 1000)

    def test_no_external_assets(self):
        # The whole point of self-contained — no CDN, no <script src=...>,
        # no external <link>. Inline styles are the one form of <link rel>
        # that's OK (we don't emit those anyway).
        html = render_html(_STATS, equity_curve=_EQUITY, trades=_TRADES)
        self.assertNotIn("<script src=", html)
        self.assertNotIn("<link rel=\"stylesheet\"", html)
        self.assertNotIn("https://cdn", html)
        self.assertNotIn("http://cdn", html)

    def test_summary_metrics_present(self):
        html = render_html(_STATS, equity_curve=_EQUITY, trades=_TRADES)
        # Return is highlighted; sharpe and trades should be there too.
        self.assertIn("-1.2103", html)  # return_pct
        self.assertIn("-4.5746", html)  # sharpe
        self.assertIn("187", html)      # total_trades
        self.assertIn("66.30%", html)   # win_rate formatted
        # max_drawdown_pct is in percent already, unlike win_rate.
        self.assertRegex(html, r">Max DD</div><div class=\"[^\"]*\">1\.503")

    def test_equity_curve_drawn_as_svg(self):
        html = render_html(_STATS, equity_curve=_EQUITY, trades=_TRADES)
        # Equity polyline + drawdown polyline should both be present.
        self.assertEqual(html.count("<polyline"), 2)
        self.assertIn("Equity over time", html)
        self.assertIn("Drawdown %", html)

    def test_trades_table_rows(self):
        html = render_html(_STATS, equity_curve=_EQUITY, trades=_TRADES)
        # 5 trade rows + 1 header row → 6 <tr>.
        self.assertEqual(html.count("<tr"), 6)
        self.assertIn("long", html)
        self.assertIn("short", html)

    def test_trades_of_a_run_are_labelled_by_their_position(self):
        class LongThenShort(lrvx.Strategy):
            count = 0

            def on_trade(self, ctx, trade):
                self.count += 1
                if self.count in (1, 7):
                    self.market_buy(1.0)
                elif self.count in (3, 5):
                    self.market_sell(1.0)

        registry = lrvx.SymbolRegistry()
        btc = registry.add_symbol("exchange", "BTCUSDT", tick_size=0.01)
        bt = lrvx.BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000)
        bt.set_strategy(LongThenShort([btc]))
        # Bought at 100 and sold at 110, then sold at 120 and bought at 130.
        prices = [100.0, 100.0, 110.0, 110.0, 120.0, 120.0, 130.0, 130.0]
        stats = bt.run_ohlcv([1_700_000_000_000 + i * 60_000 for i in range(8)],
                             prices, "BTCUSDT")
        html = render_html(stats, equity_curve=bt.equity_curve(), trades=bt.trades())
        rows = [re.findall(r"<td>(.*?)</td>", row)
                for row in re.findall(r'<tr class="\w*">(.*?)</tr>', html, re.S)]
        self.assertEqual([row[:6] for row in rows], [
            ["1", "long", "100.0000", "110.0000", "1.0000", "+10.0000"],
            ["2", "short", "120.0000", "130.0000", "1.0000", "-10.0000"],
        ])

    def test_render_without_equity_or_trades_still_produces_summary(self):
        html = render_html(_STATS)
        # Cards still render even without time-series data.
        self.assertIn("-1.2103", html)
        self.assertIn("no equity data", html)
        self.assertIn("no trades data", html)

    def test_write_html_creates_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "report.html"
            write_html(out, stats=_STATS, equity_curve=_EQUITY, trades=_TRADES)
            self.assertTrue(out.exists())
            self.assertGreater(out.stat().st_size, 1000)

    def test_files_are_utf8_whatever_the_system_encoding(self):
        title = "Sharpe \u2014 \u0424"
        code = f"""
import json, sys
from lrvx.cli import main
from lrvx.report import write_heatmap, write_html
title = {ascii(title)}
write_html("report.html", stats={{}}, title=title)
write_heatmap("heatmap.html", [[1.0, 2.0]], title=title)
with open("stats.json", "wb") as f:
    f.write(json.dumps({{"strategy": title}}, ensure_ascii=False).encode("utf-8"))
sys.exit(main(["report", "stats.json", "-o", "cli.html", "--title", title]))
"""
        env = {
            **os.environ,
            "LC_ALL": "C",
            "PYTHONUTF8": "0",
            "PYTHONCOERCECLOCALE": "0",
            "PYTHONPATH": os.pathsep.join(p for p in sys.path if p),
        }
        with tempfile.TemporaryDirectory() as tmp:
            result = subprocess.run(
                [sys.executable, "-c", code], cwd=tmp, env=env, capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            for name in ("report.html", "heatmap.html", "cli.html"):
                self.assertIn(title, (Path(tmp) / name).read_bytes().decode("utf-8"), name)

    def test_html_escape_in_title(self):
        html = render_html(
            _STATS, title="<script>alert(1)</script>",
            subtitle="A & B")
        # Title should be escaped.
        self.assertNotIn("<script>alert(1)</script>", html)
        self.assertIn("&lt;script&gt;", html)
        self.assertIn("A &amp; B", html)


def _card(label: str, value: str) -> str:
    return (f'<div class="label">{label}</div>'
            f'<div class="val">{value}</div>')


class ReportOpenPositionCardsTests(unittest.TestCase):
    """Stats that value a position still open at the end carry
    ``unrealized_pnl`` and ``final_equity``; the report shows each as a
    card. Stats without them (an older dict, a grid-search factory's own
    dict) get no such card, not a card reading 0 or a dash."""

    def test_cards_shown_when_the_stats_carry_them(self):
        stats = dict(_STATS, unrealized_pnl=12.34, final_equity=9891.34)
        html = render_html(stats)
        self.assertIn(_card("Unrealized PnL", "12.3400"), html)
        self.assertIn(_card("Final equity", "9891.3400"), html)
        self.assertIn(_card("Final capital", "9879.0000"), html,
                      "final_capital keeps its own card beside final_equity")

    def test_a_zero_valuation_is_still_shown(self):
        stats = dict(_STATS, unrealized_pnl=0.0, final_equity=9879.0)
        html = render_html(stats)
        self.assertIn(_card("Unrealized PnL", "0.0000"), html)
        self.assertIn(_card("Final equity", "9879.0000"), html)

    def test_cards_omitted_when_the_stats_do_not_carry_them(self):
        html = render_html(_STATS)
        self.assertNotIn("Unrealized PnL", html)
        self.assertNotIn("Final equity", html)
        self.assertIn("Final capital", html)

    def test_engine_run_stats_render_both_cards(self):
        import lrvx  # noqa: PLC0415
        import numpy as np  # noqa: PLC0415

        eng = lrvx.Engine(10_000.0, 0.0)
        closes = np.array([100.0, 102.0, 104.0, 107.0, 110.0])
        ts = np.array([1_767_225_600 + 60 * i for i in range(5)], dtype=np.int64)
        eng.load_ohlcv({"ts": ts, "open": closes, "high": closes, "low": closes,
                        "close": closes, "volume": np.ones(5)}, "BTCUSDT")
        sig = lrvx.SignalBuilder()
        sig.buy(int(ts[0]), 2.0)
        sig.sell(int(ts[2]), 1.0)
        stats = eng.run(sig).to_dict()
        html = render_html(stats)
        self.assertIn(_card("Unrealized PnL", "10.0000"), html)
        self.assertIn(_card("Final equity", "10014.0000"), html)



class ReportFormattingTests(unittest.TestCase):
    """Prices and quantities keep their decimals; PnL and the cards keep four."""

    @staticmethod
    def _cells(html: str) -> list:
        return re.findall(r"<td>(.*?)</td>", html)

    def test_prices_of_a_cheap_coin_keep_their_decimals(self):
        # Price and Quantity resolve to 8 decimals: a coin at 0.00000815 had
        # no price at all in the table when every cell was %.4f.
        trades = dict(symbol=[1], side=[0], entry_price=[0.00000815],
                      exit_price=[0.00000824], quantity=[1_000_000.0],
                      pnl=[0.09], fee=[0.0066])
        html = render_html({"net_pnl": 0.09}, trades=trades)
        self.assertEqual(self._cells(html),
                         ["1", "long", "0.00000815", "0.00000824",
                          "1000000.0000", "+0.0900", "0.0066"])

    def test_a_small_quantity_keeps_its_decimals(self):
        trades = dict(symbol=[1], side=[0], entry_price=[100.0],
                      exit_price=[100.5], quantity=[0.00002],
                      pnl=[0.5], fee=[0.04])
        html = render_html({"net_pnl": 0.5}, trades=trades)
        self.assertEqual(self._cells(html)[4], "0.00002")

    def test_a_pnl_below_a_ten_thousandth_is_not_rounded_away(self):
        trades = dict(symbol=[1, 2], side=[0, 1],
                      entry_price=[100.0, 100.0], exit_price=[100.0, 100.0],
                      quantity=[1.0, 1.0], pnl=[0.000012, -0.00005],
                      fee=[0.04, 0.04])
        html = render_html({"net_pnl": 0.000012}, trades=trades)
        cells = self._cells(html)
        self.assertEqual(cells[5], "+0.000012")
        self.assertEqual(cells[12], "-0.00005")
        self.assertIn(_card("Net PnL", "0.000012"), html)

    def test_a_long_axis_label_gets_the_room_it_needs(self):
        # The chart keeps 54 px for a label, about nine characters. A label
        # that needs more is cut off by the viewBox unless the axis makes room.
        equity = [10000.0 + 0.00005 * i for i in range(10)]
        html = render_html({"net_pnl": 0.0005}, equity_curve={"equity": equity})
        pairs = re.findall(r'<text x="([^"]+)" y="[^"]+" class="ax">([^<]*)</text>',
                           html)
        self.assertEqual(len(pairs), 5)
        for x, label in pairs:
            self.assertGreaterEqual(float(x), 7 * len(label),
                                    f"the label {label} at x={x} has no room")
        # A short label leaves the chart where it was.
        html = render_html({"net_pnl": 0.0}, equity_curve={"equity": [1.0, 2.0, 3.0]})
        pairs = re.findall(r'<text x="([^"]+)" y="[^"]+" class="ax">([^<]*)</text>',
                           html)
        self.assertEqual({x for x, _ in pairs}, {"54"})

    def test_a_price_that_is_not_a_number_is_printed_as_it_is(self):
        trades = dict(symbol=[1], side=[0], entry_price=[float("nan")],
                      exit_price=[100.0], quantity=[float("inf")],
                      pnl=[0.0], fee=[0.04])
        cells = self._cells(render_html({"net_pnl": 0.0}, trades=trades))
        self.assertEqual(cells[2], "nan")
        self.assertEqual(cells[4], "inf")

    def test_a_narrow_equity_curve_labels_its_axis_distinctly(self):
        # Two decimals printed 1.00 five times for a curve from 1.0001 to
        # 1.0003; the axis takes as many decimals as it needs to say more.
        equity = [1.0001 + 0.0002 * i / 9 for i in range(10)]
        html = render_html({"net_pnl": 0.0}, equity_curve={"equity": equity})
        labels = re.findall(r'class="ax">([^<]*)<', html)
        self.assertEqual(labels, ["1.00010", "1.00015", "1.00020",
                                  "1.00025", "1.00030"])


if __name__ == "__main__":
    unittest.main(verbosity=2)

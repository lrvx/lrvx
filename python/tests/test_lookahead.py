"""Tests for ``lrvx.lookahead``."""
from __future__ import annotations

import json
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

from lrvx import lookahead  # noqa: E402


class ShiftNegativeTests(unittest.TestCase):
    def test_negative_shift_is_flagged(self) -> None:
        report = lookahead.analyze_source(
            "df['close'].shift(-1)\n"
        )
        self.assertFalse(report.ok)
        rules = [f.rule for f in report.findings]
        self.assertIn("shift_negative", rules)

    def test_positive_shift_is_clean(self) -> None:
        report = lookahead.analyze_source(
            "df['close'].shift(1)\n"
        )
        self.assertEqual([f.rule for f in report.findings], [])

    def test_zero_shift_is_clean(self) -> None:
        report = lookahead.analyze_source("df.shift(0)\n")
        self.assertTrue(report.ok)


class ForwardIndexTests(unittest.TestCase):
    def test_iloc_plus_one_flagged(self) -> None:
        report = lookahead.analyze_source(
            "x = df.iloc[i + 1]\n"
        )
        self.assertIn(
            "forward_index_add",
            [f.rule for f in report.findings],
        )

    def test_array_plus_offset_flagged(self) -> None:
        report = lookahead.analyze_source("y = arr[idx + 5]\n")
        self.assertIn(
            "forward_index_add",
            [f.rule for f in report.findings],
        )

    def test_minus_offset_clean(self) -> None:
        report = lookahead.analyze_source(
            "x = df.iloc[i - 1]\n"
        )
        self.assertTrue(report.ok)


class OpenUpperSliceTests(unittest.TestCase):
    def test_open_upper_inside_callback_flagged(self) -> None:
        src = (
            "class S:\n"
            "    def on_bar(self, ctx, bar):\n"
            "        future = bar.history[i:]\n"
        )
        report = lookahead.analyze_source(src)
        self.assertIn(
            "open_upper_slice_in_callback",
            [f.rule for f in report.findings],
        )

    def test_open_upper_outside_callback_clean(self) -> None:
        src = (
            "def helper(arr, i):\n"
            "    return arr[i:]\n"
        )
        report = lookahead.analyze_source(src)
        self.assertTrue(report.ok)

    def test_closed_slice_in_callback_clean(self) -> None:
        src = (
            "class S:\n"
            "    def on_bar(self, ctx, bar):\n"
            "        past = bar.history[i - 100:i]\n"
        )
        report = lookahead.analyze_source(src)
        self.assertTrue(report.ok)


class FutureAttrTests(unittest.TestCase):
    def test_next_attr_flagged(self) -> None:
        report = lookahead.analyze_source(
            "x = trade.next_price\n"
        )
        self.assertIn(
            "future_attr_name",
            [f.rule for f in report.findings],
        )

    def test_future_attr_flagged(self) -> None:
        report = lookahead.analyze_source(
            "y = bar.future_close\n"
        )
        self.assertIn(
            "future_attr_name",
            [f.rule for f in report.findings],
        )

    def test_lookahead_attr_flagged(self) -> None:
        report = lookahead.analyze_source(
            "z = ctx.lookahead_bar\n"
        )
        self.assertIn(
            "future_attr_name",
            [f.rule for f in report.findings],
        )

    def test_unrelated_attr_clean(self) -> None:
        report = lookahead.analyze_source(
            "p = trade.price\n"
        )
        self.assertTrue(report.ok)


class CombinedTests(unittest.TestCase):
    def test_realistic_strategy_with_one_bug(self) -> None:
        src = (
            "import lrvx\n"
            "\n"
            "class MyStrategy(lrvx.Strategy):\n"
            "    def on_bar(self, ctx, bar):\n"
            "        # bug: peeking at next bar\n"
            "        if bar.history.iloc[i + 1] > bar.close:\n"
            "            self.market_buy(0.1)\n"
        )
        report = lookahead.analyze_source(src)
        self.assertFalse(report.ok)
        rules = sorted(f.rule for f in report.findings)
        self.assertIn("forward_index_add", rules)

    def test_clean_strategy(self) -> None:
        src = (
            "import lrvx\n"
            "\n"
            "class MyStrategy(lrvx.Strategy):\n"
            "    def __init__(self, symbols):\n"
            "        super().__init__(symbols)\n"
            "        self.fast = lrvx.SMA(10)\n"
            "    def on_bar(self, ctx, bar):\n"
            "        v = self.fast.update(bar.close)\n"
            "        if v is not None and bar.close > v:\n"
            "            self.market_buy(0.1)\n"
        )
        report = lookahead.analyze_source(src)
        self.assertTrue(report.ok, f"unexpected findings: {report.findings}")

    def test_syntax_error_yields_single_finding(self) -> None:
        report = lookahead.analyze_source("def x(:\n  pass\n")
        self.assertFalse(report.ok)
        self.assertEqual([f.rule for f in report.findings], ["syntax_error"])


class MCPEntryPointTests(unittest.TestCase):
    def test_validate_returns_json_with_ok_flag(self) -> None:
        out = lookahead.validate_strategy_no_lookahead(
            "x = df.shift(-1)\n"
        )
        payload = json.loads(out)
        self.assertFalse(payload["ok"])
        self.assertGreaterEqual(len(payload["findings"]), 1)


class AnalyzePathTests(unittest.TestCase):
    def test_analyze_path_reads_file(self) -> None:
        import tempfile
        f = tempfile.NamedTemporaryFile(mode="w", suffix=".py", delete=False)
        f.write("x = df.shift(-1)\n")
        f.close()
        try:
            report = lookahead.analyze_path(f.name)
            self.assertFalse(report.ok)
            self.assertEqual(report.path, f.name)
        finally:
            Path(f.name).unlink()

    def test_analyze_path_on_non_utf8_file_does_not_raise(self) -> None:
        # analyze_source catches a SyntaxError so a lint
        # pipeline over many files does not abort on one bad file;
        # analyze_path used to have no equivalent guard and raised
        # UnicodeDecodeError straight out of the CLI on the first
        # non-UTF-8 strategy file.
        import tempfile
        fd, name = tempfile.mkstemp(suffix=".py")
        try:
            with open(fd, "wb") as f:
                f.write("# coment\xe1rio\nx = 1\n".encode("latin-1"))
            report = lookahead.analyze_path(name)
            self.assertFalse(report.ok)
            self.assertEqual([f.rule for f in report.findings], ["read_error"])
        finally:
            Path(name).unlink()

    def test_analyze_path_on_missing_file_does_not_raise(self) -> None:
        report = lookahead.analyze_path("/nonexistent/path/strategy.py")
        self.assertFalse(report.ok)
        self.assertEqual([f.rule for f in report.findings], ["read_error"])


class MissedFormsTests(unittest.TestCase):
    """forms the detector's report claimed were out of scope
    (or, for `np.roll`, claimed WERE caught) but were actually missed
    entirely."""

    def test_shift_keyword_periods_is_flagged(self) -> None:
        report = lookahead.analyze_source("df['close'].shift(periods=-1)\n")
        self.assertIn("shift_negative", [f.rule for f in report.findings])

    def test_shift_negative_via_literal_starred_dict_is_flagged(self) -> None:
        report = lookahead.analyze_source("df['close'].shift(**{'periods': -1})\n")
        self.assertIn("shift_negative", [f.rule for f in report.findings])

    def test_numpy_roll_negative_is_flagged(self) -> None:
        # docs/how-to/lookahead-detector.md claims this is caught;
        # before the fix it was not.
        report = lookahead.analyze_source("next_close = np.roll(close, -1)\n")
        self.assertIn("shift_negative", [f.rule for f in report.findings])

    def test_numpy_roll_positive_is_clean(self) -> None:
        report = lookahead.analyze_source("prev_close = np.roll(close, 1)\n")
        self.assertEqual([f.rule for f in report.findings], [])

    def test_iloc_literal_on_left_is_flagged(self) -> None:
        report = lookahead.analyze_source("future = df.iloc[1 + i]\n")
        self.assertIn("forward_index_add", [f.rule for f in report.findings])

    def test_iloc_tuple_index_is_flagged(self) -> None:
        report = lookahead.analyze_source("future = df.iloc[i + 1, 0]\n")
        self.assertIn("forward_index_add", [f.rule for f in report.findings])

    def test_forward_slice_close_is_flagged(self) -> None:
        report = lookahead.analyze_source("future_window = close[i:i+3]\n")
        self.assertIn("forward_slice", [f.rule for f in report.findings])

    def test_forward_slice_iloc_is_flagged(self) -> None:
        report = lookahead.analyze_source("future_window = df.iloc[i:i+3]\n")
        self.assertIn("forward_slice", [f.rule for f in report.findings])

    def test_slice_ending_at_the_current_bar_is_not_flagged(self) -> None:
        # The upper bound is exclusive, so `i + 1` stops at the current
        # row: these read nothing from the future (#758).
        for expr in ("close[i-19:i+1]", "close[:i+1]", "close[i-19:1+i]", "close[i:i+1]"):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(close, i):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], [])

    def test_slice_ending_two_or_more_past_the_current_bar_is_flagged(self) -> None:
        for expr in ("close[i:i+3]", "close[i-19:i+2]", "close[i:2+i]"):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(close, i):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], ["forward_slice"])

    def test_loc_slice_ending_at_i_plus_1_is_flagged(self) -> None:
        # A .loc slice includes its upper bound, so i + 1 is a future row.
        for expr in ("df.loc[:i+1]", "df.loc[i-19:i+1]", "df.close.loc[:i+1]",
                     'df.loc[i-19:i+1, "close"]', "df.loc[:1+i]"):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(df, i):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], ["forward_slice"])

    def test_loc_slice_ending_at_the_current_bar_is_not_flagged(self) -> None:
        for expr in ("df.loc[:i]", "df.loc[i-19:i]", 'df.loc[i-19:i, "close"]'):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(df, i):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], [])

    def test_iloc_slice_ending_at_i_plus_1_is_not_flagged(self) -> None:
        # .iloc excludes its upper bound, like a plain array.
        for expr in ("df.iloc[:i+1]", "df.iloc[i-19:i+1]", "df.close.iloc[:i+1]"):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(df, i):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], [])

    def test_slice_inside_a_tuple_index_matches_the_slice_alone(self) -> None:
        cases = {
            "df.iloc[i:i+3, 0]": ["forward_slice"],
            "arr[i:i+3, 0]": ["forward_slice"],
            "arr[0, i:i+3]": ["forward_slice"],
            "df.loc[i-19:i+1, 'close']": ["forward_slice"],
            "df.iloc[i:, 0]": ["open_upper_slice_in_callback"],
            "df.loc[i:, 'close']": ["open_upper_slice_in_callback"],
            "arr[0, i:]": ["open_upper_slice_in_callback"],
            "df.iloc[i-19:i+1, 0]": [],
            "df.iloc[:i, 0]": [],
            "df.iloc[0:, 0]": [],
            "df.iloc[i, j:j+3]": [],
            "df.iloc[i, j:]": [],
        }
        for expr, rules in cases.items():
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def on_bar(df, arr, i, j):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], rules)

    def test_write_to_a_slice_inside_a_tuple_index_is_not_flagged(self) -> None:
        for expr in ("df.iloc[i:i+3, 0]", "arr[0, i:]"):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def on_bar(df, arr, i):\n    {expr} = 0\n")
                self.assertEqual(report.findings, [])

    def test_index_one_past_the_current_bar_is_still_flagged(self) -> None:
        report = lookahead.analyze_source("def signal(close, i):\n    return close[i + 1]\n")
        self.assertEqual([f.rule for f in report.findings], ["forward_index_add"])

    def test_forward_index_write_target_is_not_flagged(self) -> None:
        # A write is not a lookahead read.
        report = lookahead.analyze_source("out[i + 1] = v\n")
        self.assertEqual([f.rule for f in report.findings], [])

    def test_ring_buffer_front_trim_is_not_flagged(self) -> None:
        report = lookahead.analyze_source(
            "def on_trade(self, ctx, trade):\n"
            "    self.buf = self.buf[1:]\n"
        )
        self.assertEqual([f.rule for f in report.findings], [])

    def test_tail_slice_in_callback_is_not_flagged(self) -> None:
        report = lookahead.analyze_source(
            "def on_trade(self, ctx, trade):\n"
            "    last20 = self.buf[-20:]\n"
        )
        self.assertEqual([f.rule for f in report.findings], [])

    def test_open_upper_slice_on_name_index_still_flagged(self) -> None:
        # Regression guard: the false-positive fix (require the lower
        # bound to be a Name) must not silence the true positive it
        # was already catching.
        report = lookahead.analyze_source(
            "def on_bar(self, ctx, bar):\n"
            "    future = bar.history[i:]\n"
        )
        self.assertIn("open_upper_slice_in_callback", [f.rule for f in report.findings])


class PandasFutureCallTests(unittest.TestCase):
    def test_backfill_forms_report_one_rule(self) -> None:
        for expr in (
            "s.bfill()", "s.backfill()", "s.fillna(method='bfill')",
            "s.fillna(method='backfill')", "s.fillna(**{'method': 'bfill'})",
        ):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(s):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], ["backfill_future"])
                self.assertEqual(report.findings[0].line, 2)
                self.assertTrue(report.findings[0].message)

    def test_centered_rolling_forms_report_one_rule(self) -> None:
        for expr in (
            "s.rolling(5, center=True).mean()", "s.rolling(5, None, True)",
            "s.rolling(5, **{'center': True}).mean()",
        ):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(s):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], ["rolling_centered"])
                self.assertEqual(report.findings[0].line, 2)
                self.assertTrue(report.findings[0].message)

    def test_negative_comparison_forms_report_one_rule(self) -> None:
        for expr in (
            "s.diff(-1)", "s.diff(periods=-2)", "s.diff(**{'periods': -3})",
            "s.pct_change(-1)", "s.pct_change(periods=-2)",
            "s.pct_change(**{'periods': -3})",
        ):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(s):\n    return {expr}\n")
                self.assertEqual([f.rule for f in report.findings], ["diff_negative"])
                self.assertEqual(report.findings[0].line, 2)
                self.assertIn("diff" if ".diff(" in expr else "pct_change", report.findings[0].message)

    def test_nonfuture_and_dynamic_calls_stay_clean(self) -> None:
        for expr in (
            "s.ffill()", "s.pad()", "s.fillna(method='ffill')", "s.fillna('bfill')",
            "s.fillna(method=method)", "s.fillna(**options)",
            "s.rolling(5)", "s.rolling(5, center=False)", "s.rolling(5, None, False)",
            "s.rolling(5, center=center)", "s.rolling(*args)", "s.rolling(5, **options)",
            "s.diff()", "s.diff(1)", "s.diff(0)", "s.diff(-0)",
            "s.diff(-n)", "s.diff(periods=-n)", "s.diff(**options)",
            "s.pct_change()", "s.pct_change(periods=1)", "s.pct_change(-n)",
            "s.pct_change(periods=-n)", "s.pct_change(**options)",
            "s.fillna(**{'method': 'bfill', 'method': 'ffill'})",
            "s.rolling(5, **{'center': True, 'center': False})",
            "s.diff(**{'periods': -1, 'periods': 1})",
            "s.diff(**{'periods': -1, **options})",
        ):
            with self.subTest(expr=expr):
                report = lookahead.analyze_source(f"def signal(s):\n    return {expr}\n")
                self.assertTrue(report.ok, f"unexpected findings: {report.findings}")

    def test_nested_calls_retain_independent_findings_and_positions(self) -> None:
        src = ("def signal(s):\n"
               "    return s.bfill().rolling(5, center=True).mean().pct_change(-1)\n")
        report = lookahead.analyze_source(src)
        self.assertCountEqual([f.rule for f in report.findings],
                              ["backfill_future", "rolling_centered", "diff_negative"])
        self.assertTrue(all(f.line == 2 and f.snippet for f in report.findings))
        payload = json.loads(lookahead.validate_strategy_no_lookahead(src))
        self.assertFalse(payload["ok"])
        self.assertCountEqual([f["rule"] for f in payload["findings"]],
                              ["backfill_future", "rolling_centered", "diff_negative"])


class PandasAxisTests(unittest.TestCase):
    calls = (
        ("bfill", "", "backfill_future"),
        ("backfill", "", "backfill_future"),
        ("fillna", "method='bfill', ", "backfill_future"),
        ("fillna", "method='backfill', ", "backfill_future"),
        ("diff", "-1, ", "diff_negative"),
        ("pct_change", "periods=-1, ", "diff_negative"),
        ("shift", "-1, ", "shift_negative"),
    )

    def test_literal_column_axes_are_clean(self) -> None:
        for method, args, _ in self.calls:
            for kw in ("axis=1", "axis='columns'", "**{'axis': 1}",
                       "**{'axis': 'columns'}", "**{'axis': 0, 'axis': 1}"):
                expr = f"df.{method}({args}{kw})"
                with self.subTest(expr=expr):
                    self.assertTrue(lookahead.analyze_source(expr).ok)

    def test_row_and_unresolved_axes_remain_flagged(self) -> None:
        for method, args, rule in self.calls:
            for kw in ("axis=0", "axis='index'", "axis=axis",
                       "**{'axis': 0}", "**{'axis': 'index'}",
                       "**{'axis': 1, 'axis': 0}", "**{'axis': 1, **options}"):
                expr = f"df.{method}({args}{kw})"
                with self.subTest(expr=expr):
                    report = lookahead.analyze_source(expr)
                    self.assertEqual([f.rule for f in report.findings], [rule])

    def test_column_axis_does_not_hide_nested_read_or_numpy_roll(self) -> None:
        report = lookahead.analyze_source("df.shift(-1).bfill(axis=1)")
        self.assertEqual([f.rule for f in report.findings], ["shift_negative"])
        report = lookahead.analyze_source("np.roll(df, -1, axis=1)")
        self.assertEqual([f.rule for f in report.findings], ["shift_negative"])

    def test_all_literal_dict_arguments(self) -> None:
        for expr in ("df.fillna(**{'method': 'bfill', 'axis': 1})",
                     "df.diff(**{'periods': -1, 'axis': 'columns'})",
                     "df.shift(**{'periods': -1, 'axis': 1})"):
            with self.subTest(expr=expr):
                self.assertTrue(lookahead.analyze_source(expr).ok)


if __name__ == "__main__":
    unittest.main()

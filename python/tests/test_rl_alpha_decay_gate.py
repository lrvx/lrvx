"""Tests for scripts/rl_alpha_decay_gate.py: its exit codes and what it
compares.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_rl_alpha_decay_gate.py
"""
from __future__ import annotations

import contextlib
import importlib.util
import io
import sys
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

_spec = importlib.util.spec_from_file_location(
    "rl_alpha_decay_gate", REPO_ROOT / "scripts" / "rl_alpha_decay_gate.py"
)
gate = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(gate)

CAP = 1e-6
FILLS = [{"order_id": 1}]


def quiet(function, *args):
    """The exit code and what was printed."""
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = function(*args)
    return code, out.getvalue()


class DecayTests(unittest.TestCase):
    def test_a_fraction_of_the_larger_change(self) -> None:
        for env, live, expected in (
            (100.0, 100.0, 0.0),
            (100.0, 75.0, 0.25),
            (75.0, 100.0, 0.25),
            (-100.0, -75.0, 0.25),
            (100.0, -100.0, 2.0),
            (0.0, 5.0, 1.0),
            (5.0, 0.0, 1.0),
            (0.0, 0.0, 0.0),
        ):
            with self.subTest(env=env, live=live):
                self.assertAlmostEqual(gate.decay(env, live), expected, places=12)

    def test_small_changes_count_like_large_ones(self) -> None:
        for scale in (1e-9, 1e-3, 1.0, 1e6):
            with self.subTest(scale=scale):
                self.assertAlmostEqual(gate.decay(4.0 * scale, 3.0 * scale), 0.25, places=9)


class CheckTests(unittest.TestCase):
    def test_equal_runs_pass(self) -> None:
        for change in (-120.0, 0.0, 1e-7):
            with self.subTest(change=change):
                code, _ = quiet(gate.check, "x", (change, FILLS), (change, FILLS), CAP)
                self.assertEqual(code, 0)

    def test_the_cap_is_the_border(self) -> None:
        for live, expected in ((75.0, 0), (74.0, 1), (126.0, 0), (140.0, 1)):
            with self.subTest(live=live):
                code, printed = quiet(gate.check, "x", (100.0, FILLS), (live, FILLS), 0.25)
                self.assertEqual(code, expected)
                self.assertEqual("FAIL:" in printed, expected == 1)

    def test_a_difference_between_tiny_changes_fails(self) -> None:
        for env, live in ((2e-6, 1e-6), (1e-6, 2e-6), (0.0, 1e-6), (1e-6, -1e-6)):
            with self.subTest(env=env, live=live):
                code, printed = quiet(gate.check, "x", (env, FILLS), (live, FILLS), CAP)
                self.assertEqual(code, 1)
                self.assertIn("FAIL:", printed)

    def test_only_one_path_traded(self) -> None:
        # Also when both ended with the money they had.
        for change in (0.0, 3.0):
            for env, live, silent in ((FILLS, [], "live"), ([], FILLS, "env")):
                with self.subTest(change=change, silent=silent):
                    code, printed = quiet(gate.check, "x", (change, env), (change, live), CAP)
                    self.assertEqual(code, 1)
                    self.assertIn(f"FAIL: the {silent} path did not trade", printed)

    def test_neither_path_traded(self) -> None:
        code, printed = quiet(gate.check, "x", (0.0, []), (0.0, []), CAP)
        self.assertEqual(code, 2)
        self.assertNotIn("PASS", printed)

    def test_a_change_that_is_not_a_number_fails(self) -> None:
        nan = float("nan")
        for env, live in ((nan, 5.0), (5.0, nan), (nan, nan)):
            with self.subTest(env=env, live=live):
                code, printed = quiet(gate.check, "x", (env, FILLS), (live, FILLS), CAP)
                self.assertNotEqual(code, 0, printed)


class MainTests(unittest.TestCase):
    def test_the_default_tape_passes(self) -> None:
        code, printed = quiet(gate.main, [])
        self.assertEqual(code, 0, printed)
        self.assertIn("PASS:", printed)
        for name in gate.POLICIES:
            self.assertIn(name, printed)

    def test_the_default_tape_is_compared_to_its_end(self) -> None:
        trades = gate._generate_synthetic_tape(42)
        for name, policy in gate.POLICIES.items():
            _, fills = gate._run_env(trades, policy, 0.1, 16)
            with self.subTest(name):
                self.assertGreater(fills[-1]["timestamp_ns"], 0.95 * trades[-1][0])

    def test_a_tape_that_ends_before_a_trade_is_closed(self) -> None:
        for length in range(12, 30):
            for seed in range(5):
                code, printed = quiet(
                    gate.main, ["--n-events", str(length), "--seed", str(seed)])
                self.assertNotEqual(code, 1, printed)

    def test_a_tape_too_short_to_trade(self) -> None:
        code, printed = quiet(gate.main, ["--n-events", "10"])
        self.assertEqual(code, 2, printed)
        self.assertNotIn("PASS:", printed)

    def test_every_policy_has_to_trade(self) -> None:
        run = gate._run_env

        def run_without_resting(trades, policy, qty, window_size):
            if policy is gate.POLICIES["resting orders"]:
                return 0.0, []
            return run(trades, policy, qty, window_size)

        with mock.patch.object(gate, "_run_env", run_without_resting), \
                mock.patch.object(gate, "_run_live", run_without_resting):
            code, printed = quiet(gate.main, ["--n-events", "400"])
        self.assertEqual(code, 2, printed)
        self.assertNotIn("PASS:", printed)

    def test_a_live_path_that_earns_less(self) -> None:
        run = gate._run_live

        def worse(*args):
            change, fills = run(*args)
            return change - 1e-3, fills

        with mock.patch.object(gate, "_run_live", worse):
            code, printed = quiet(gate.main, ["--n-events", "400"])
            self.assertEqual(code, 1, printed)
            self.assertIn("FAIL:", printed)
            self.assertNotIn("PASS:", printed)
            code, printed = quiet(gate.main, ["--n-events", "400", "--max-decay", "0.5"])
            self.assertEqual(code, 0, printed)

    def test_a_live_path_that_does_not_trade(self) -> None:
        with mock.patch.object(gate, "_run_live", lambda *args: (0.0, [])):
            code, printed = quiet(gate.main, ["--n-events", "400"])
        self.assertEqual(code, 1, printed)
        self.assertNotIn("PASS:", printed)

    def test_a_live_policy_that_trades_otherwise(self) -> None:
        # The engine runs for real here, with orders of another size.
        from lrvx import rl_env

        class Half(rl_env.ActionDecoder):
            def __init__(self, *, max_position, **kwargs):
                super().__init__(max_position=max_position / 2, **kwargs)

        with mock.patch.object(rl_env, "ActionDecoder", Half):
            code, printed = quiet(gate.main, ["--n-events", "400"])
        self.assertEqual(code, 1, printed)
        self.assertIn("FAIL:", printed)

    def test_a_failure_wins_over_nothing_to_compare(self) -> None:
        for failing in gate.POLICIES:
            def run(change):
                return lambda trades, policy, *_: (
                    (change, FILLS) if policy is gate.POLICIES[failing] else (0.0, []))

            with self.subTest(failing), mock.patch.object(gate, "_run_env", run(5.0)), \
                    mock.patch.object(gate, "_run_live", run(4.0)):
                code, printed = quiet(gate.main, ["--n-events", "20"])
                self.assertEqual(code, 1, printed)
                self.assertIn("nothing was compared", printed)
                self.assertIn("FAIL:", printed)


if __name__ == "__main__":
    unittest.main()

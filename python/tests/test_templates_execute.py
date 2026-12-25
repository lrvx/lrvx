"""Scaffolded templates must actually trade when run.

test_lrvx_new_cli.py deliberately runs without the compiled extension, so it
asserts on file existence and placeholder substitution only. That left the
generated code itself unverified, and two of the three templates shipped with
an exit branch that could never fire:

    if fv > sv and ctx.is_flat():
        self.market_buy(0.01)
    elif fv < sv and ctx.is_flat():     # after the entry, never flat again
        self.market_sell(0.01)

The position opened once and was never closed, so `total_trades` -- which
counts closed round trips -- stayed at zero and every printed metric read
0.0000. The first thing a new user ran made the library look inert, and no
test noticed because "the file exists and contains the project name" passes
whether or not the strategy works.

These tests execute the scaffold the way a user does.
"""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
PY_PKG = HERE.parent

# Deliberately NOT putting PY_PKG on sys.path: the source tree's lrvx has
# no compiled extension, so importing it here would shadow the installed
# package and skip every test in this file. PY_PKG is used as a filesystem
# path only. The subprocesses below run from a temp dir and resolve the
# installed lrvx, which is what a user has.
try:
    import lrvx  # noqa: F401

    lrvx.SymbolRegistry()
    _HAVE_EXT = True
except Exception:  # pragma: no cover - depends on the local build
    _HAVE_EXT = False


def _trade_count(stdout: str) -> int:
    """Pull N out of the scaffold's `  trades : N  win=..%` line."""
    line = next((ln for ln in stdout.splitlines() if "trades :" in ln), None)
    assert line is not None, f"no trade-count line in output:\n{stdout}"
    return int(line.split("trades :")[1].split()[0])



def _subprocess_env() -> dict:
    """Absolutise PYTHONPATH before spawning with a different cwd.

    CI provides lrvx via `PYTHONPATH=build/python`, a path relative to the
    repo root. Every subprocess here runs with cwd set to a temp directory, so
    a relative entry resolves against that temp dir and the import fails with
    ModuleNotFoundError. Locally this never showed up because lrvx is
    pip-installed at an absolute site-packages path.
    """
    env = dict(os.environ)
    raw = env.get("PYTHONPATH", "")
    if raw:
        env["PYTHONPATH"] = os.pathsep.join(
            str(Path(part).resolve()) if part else part
            for part in raw.split(os.pathsep))
    return env


def _scaffold(tmp: str, name: str, template: str | None = None) -> Path:
    argv = ["-m", "lrvx.cli", "new", name]
    if template:
        argv += ["--template", template]
    r = subprocess.run([sys.executable, *argv], cwd=tmp, env=_subprocess_env(),
                       capture_output=True, text=True)
    assert r.returncode == 0, f"lrvx new failed: {r.stderr}"
    return Path(tmp) / name


@unittest.skipUnless(_HAVE_EXT, "needs the compiled lrvx extension")
class ResearchTemplateRuns(unittest.TestCase):
    def test_scaffolded_project_runs_and_trades(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proj = _scaffold(tmp, "probe")
            r = subprocess.run([sys.executable, "main.py"], cwd=proj,
                               env=_subprocess_env(),
                               capture_output=True, text=True, timeout=300)
            self.assertEqual(r.returncode, 0, r.stderr)

            self.assertGreater(
                _trade_count(r.stdout), 0,
                "the default scaffold closed no trades -- it looks inert to a "
                f"new user. Output was:\n{r.stdout}")

    def test_scaffolded_project_writes_a_non_empty_report(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proj = _scaffold(tmp, "probe")
            subprocess.run([sys.executable, "main.py"], cwd=proj,
                           env=_subprocess_env(),
                           capture_output=True, text=True, timeout=300)
            report = proj / "report.html"
            self.assertTrue(report.exists(), "no report.html was written")
            html = report.read_text()
            # An all-zero run still renders a page, so assert on the trades
            # table having at least one row rather than on the file existing.
            self.assertIn("<tr", html)


@unittest.skipUnless(_HAVE_EXT, "needs the compiled lrvx extension")
class IndicatorLibraryTemplateRuns(unittest.TestCase):
    def test_strategy_example_trades(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proj = _scaffold(tmp, "indlib", template="indicator-library")
            example = proj / "examples" / "use_in_strategy.py"
            self.assertTrue(example.exists())

            # The README's flow is `pip install -e .` then
            # `python examples/use_in_strategy.py` from the project root, so
            # the scaffolded package must be importable. PYTHONPATH stands in
            # for the editable install.
            env = _subprocess_env()
            env["PYTHONPATH"] = os.pathsep.join(
                [str(proj)] + ([env["PYTHONPATH"]] if env.get("PYTHONPATH") else []))
            r = subprocess.run([sys.executable, "examples/use_in_strategy.py"],
                               cwd=proj, env=env,
                               capture_output=True, text=True, timeout=300)
            self.assertEqual(r.returncode, 0, r.stderr)

            self.assertGreater(_trade_count(r.stdout), 0,
                               f"the example closed no trades:\n{r.stdout}")


class EveryTemplateHasAReachableExit(unittest.TestCase):
    """Static guard, so this holds even where the extension is unavailable.

    An entry gated on is_flat() paired with an exit also gated on is_flat()
    is the exact shape of the bug: the second branch is dead code.
    """

    def test_no_template_gates_both_branches_on_is_flat(self) -> None:
        offenders = []
        for path in (PY_PKG / "lrvx" / "templates").rglob("*"):
            if path.suffix not in {".py", ".ipynb", ".md"} or not path.is_file():
                continue
            lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
            for i, line in enumerate(lines):
                stripped = line.strip().lstrip('"').strip()
                # Scanning line by line, not splitting on "if " -- "elif "
                # contains "if ", so a naive split tears the branch apart and
                # the guard silently never fires.
                if not (stripped.startswith("if ") and "ctx.is_flat()" in stripped):
                    continue
                for follow in lines[i + 1:i + 5]:
                    f = follow.strip().lstrip('"').strip()
                    if f.startswith("elif ") and "ctx.is_flat()" in f:
                        offenders.append(str(path.relative_to(PY_PKG)))
                        break
                if offenders and offenders[-1].endswith(path.name):
                    break
        self.assertEqual(
            sorted(set(offenders)), [],
            "template(s) pair an is_flat() entry with an is_flat() exit; the "
            "exit branch can never run: " + ", ".join(sorted(set(offenders))))


@unittest.skipUnless(_HAVE_EXT, "needs the compiled lrvx extension")
class LiveTemplateRuns(unittest.TestCase):
    """The live template strategy must send one order per signal even when the
    exchange takes longer to answer than the gap between incoming trades."""

    @staticmethod
    def _load_live_strategy_class(proj: Path):
        import importlib.util
        import types

        # The scaffold's config.py depends on pydantic, which is not a core
        # test dependency. Stub `config` so main.py's strategy class can be
        # imported in any environment.
        stub_cfg = types.ModuleType("config")
        stub_cfg.LiveConfig = object  # type: ignore[attr-defined]
        stub_cfg.load_config = lambda: None  # type: ignore[attr-defined]
        prev_cfg = sys.modules.get("config")
        sys.modules["config"] = stub_cfg
        try:
            spec = importlib.util.spec_from_file_location("_scaffolded_live_main",
                                                          proj / "main.py")
            assert spec is not None and spec.loader is not None
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            return mod.liveprobe_strategy
        finally:
            if prev_cfg is None:
                sys.modules.pop("config", None)
            else:
                sys.modules["config"] = prev_cfg

    def test_live_template_sends_one_order_in_flight_on_delayed_exchange(self) -> None:
        import asyncio
        from lrvx.ccxt import CcxtBroker

        class _DelayedExchange:
            def __init__(self, answer_delay: float = 0.05) -> None:
                self.markets = {"BTC/USDT": {"precision": {"price": 0.01}}}
                self.precisionMode = None
                self.answer_delay = answer_delay
                self.buys = 0
                self.sells = 0
                self._next_id = 100
                self._last_price = 100.0
                self._trades_q: asyncio.Queue = asyncio.Queue()
                self._orders_q: asyncio.Queue = asyncio.Queue()

            async def load_markets(self):
                return self.markets

            async def fetch_balance(self):
                return {}

            async def fetch_positions(self):
                return []

            async def watch_trades(self, symbol):
                return await self._trades_q.get()

            async def watch_orders(self):
                return await self._orders_q.get()

            async def _fill(self, sym: str, side: str, qty: float):
                if side == "buy":
                    self.buys += 1
                else:
                    self.sells += 1
                oid = str(self._next_id)
                self._next_id += 1
                await asyncio.sleep(self.answer_delay)
                return {
                    "id": oid,
                    "symbol": sym,
                    "type": "market",
                    "side": side,
                    "amount": qty,
                    "filled": qty,
                    "remaining": 0.0,
                    "average": self._last_price,
                    "status": "closed",
                    "timestamp": 1_700_000_000_000,
                }

            async def create_market_buy_order(self, sym: str, qty: float):
                return await self._fill(sym, "buy", qty)

            async def create_market_sell_order(self, sym: str, qty: float):
                return await self._fill(sym, "sell", qty)

            async def close(self):
                pass

            def feed_trade(self, price: float, ts_ms: int) -> None:
                self._last_price = price
                self._trades_q.put_nowait([{
                    "price": price,
                    "amount": 1.0,
                    "side": "buy",
                    "timestamp": ts_ms,
                }])

        with tempfile.TemporaryDirectory() as tmp:
            proj = _scaffold(tmp, "liveprobe", template="live")
            strat_cls = self._load_live_strategy_class(proj)

            async def run_scenario():
                fake = _DelayedExchange(answer_delay=0.05)
                errors = []
                broker = CcxtBroker(
                    "binance",
                    exchange=fake,
                    on_error=lambda where, e: errors.append((where, repr(e))),
                )
                btc = await broker.add_symbol("BTC/USDT")
                strat = strat_cls([btc], fast=3, slow=6, qty=0.001, dry_run=False)
                broker.add_strategy(strat)
                run_task = asyncio.create_task(
                    broker.run(streams=("trades",), reconcile=False))
                await asyncio.sleep(0.01)

                # Warm up flat, then push price up (buy signal) and then down
                # (sell signal) with trades arriving every 5 ms while the
                # exchange takes 50 ms to answer each order.
                prices = (
                    [100.0] * 6
                    + [101.0 + i for i in range(15)]
                    + [115.0 - i * 2.0 for i in range(20)]
                )
                ts_ms = 1_700_000_000_000
                for p in prices:
                    fake.feed_trade(p, ts_ms)
                    ts_ms += 5
                    await asyncio.sleep(0.005)
                await asyncio.sleep(0.08)

                final_pos = strat.position()
                pending = strat.pending_order_id
                await broker.stop()
                try:
                    await run_task
                except asyncio.CancelledError:
                    pass
                return fake, final_pos, pending, errors

            fake, final_pos, pending, errors = asyncio.run(run_scenario())
            self.assertEqual(errors, [])
            self.assertEqual(fake.buys, 1, f"expected 1 buy, got {fake.buys}")
            self.assertEqual(fake.sells, 1, f"expected 1 sell, got {fake.sells}")
            self.assertAlmostEqual(final_pos, 0.0, places=9)
            self.assertIsNone(pending)

    def test_live_template_clears_pending_on_terminal_order_updates(self) -> None:
        from types import SimpleNamespace

        with tempfile.TemporaryDirectory() as tmp:
            proj = _scaffold(tmp, "liveprobe", template="live")
            strat_cls = self._load_live_strategy_class(proj)
            reg = lrvx.SymbolRegistry()
            btc = reg.add_symbol("binance", "BTC/USDT", 0.01)
            strat = strat_cls([btc], fast=3, slow=6, qty=0.001, dry_run=False)
            ctx = SimpleNamespace(position=0.0)

            for status in ("CANCELED", "REJECTED", "EXPIRED"):
                strat.pending_order_id = 42
                strat.on_order_update(ctx, SimpleNamespace(order_id=99, status=status))
                self.assertEqual(strat.pending_order_id, 42)
                strat.on_order_update(ctx, SimpleNamespace(order_id=42, status=status))
                self.assertIsNone(strat.pending_order_id)

            # Partial fill leaves the guard set; full fill clears it.
            strat.pending_order_id = 42
            strat.on_fill(ctx, SimpleNamespace(
                order_id=42, status="PARTIALLY_FILLED", fill_qty=0.0005, fill_price=100.0))
            self.assertEqual(strat.pending_order_id, 42)
            strat.on_fill(ctx, SimpleNamespace(
                order_id=42, status="FILLED", fill_qty=0.0005, fill_price=100.0))
            self.assertIsNone(strat.pending_order_id)


if __name__ == "__main__":
    unittest.main()

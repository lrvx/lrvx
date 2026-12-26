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
import signal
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
    _HARNESS = """
import asyncio
import dataclasses
import importlib.util
import sys
import types
from pathlib import Path

@dataclasses.dataclass
class LiveConfig:
    exchange: str = "binance"
    sandbox: bool = True
    env_prefix: str = "LIVEBOT"
    dry_run: bool = True
    symbols: tuple = ("BTC/USDT",)
    streams: tuple = ("trades", "orders")
    book_depth: int = 20
    reconcile_positions: bool = False
    fast_period: int = 2
    slow_period: int = 4
    order_qty: float = 0.001
    retry_initial_delay: float = 0.01
    retry_max_delay: float = 0.05
    retry_multiplier: float = 2.0
    log_level: str = "INFO"

cfg_mod = types.ModuleType("config")
cfg_mod.LiveConfig = LiveConfig
cfg_mod.load_config = lambda: LiveConfig()
sys.modules["config"] = cfg_mod

mode = sys.argv[1]

class FakeBroker:
    def __init__(self, **kwargs):
        self.kwargs = kwargs

    async def __aenter__(self):
        return self

    async def __aexit__(self, exc_type, exc, tb):
        if mode == "slow_exit":
            print("BROKER_AEXIT_START", flush=True)
            await asyncio.wait_for(asyncio.to_thread(sys.stdin.readline), timeout=10.0)
            print("BROKER_AEXIT_DONE", flush=True)
        return False

    async def add_symbol(self, sym):
        return 1

    def add_strategy(self, strat):
        self.strat = strat

    async def run(self, **kwargs):
        if mode == "raise":
            await asyncio.sleep(0.05)
            raise RuntimeError("broker crashed: bad trade price")
        print("BROKER_READY", flush=True)
        await asyncio.Future()

import lrvx.ccxt as ccxt_mod
ccxt_mod.CcxtBroker = FakeBroker

spec = importlib.util.spec_from_file_location("live_main", Path("main.py"))
assert spec is not None and spec.loader is not None
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
mod.main()
"""

    def test_broker_run_error_exits_nonzero_and_logs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proj = _scaffold(tmp, "livebot", template="live")
            r = subprocess.run(
                [sys.executable, "-c", self._HARNESS, "raise"],
                cwd=proj,
                env=_subprocess_env(),
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertNotEqual(
                r.returncode, 0,
                f"expected non-zero exit when broker.run() raises; stdout:\n{r.stdout}\nstderr:\n{r.stderr}",
            )
            combined = r.stdout + r.stderr
            self.assertIn("ERROR", combined)
            self.assertIn("broker crashed: bad trade price", combined)

    @unittest.skipIf(os.name != "posix", "POSIX signal delivery test")
    def test_sigint_and_sigterm_stop_cleanly(self) -> None:
        for sig in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(sig=sig.name), tempfile.TemporaryDirectory() as tmp:
                proj = _scaffold(tmp, "livebot", template="live")
                proc = subprocess.Popen(
                    [sys.executable, "-c", self._HARNESS, "wait"],
                    cwd=proj,
                    env=_subprocess_env(),
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                try:
                    assert proc.stdout is not None
                    seen = []
                    for line in proc.stdout:
                        seen.append(line)
                        if "BROKER_READY" in line:
                            break
                    self.assertTrue(
                        any("BROKER_READY" in ln for ln in seen),
                        f"broker never became ready: {''.join(seen)}",
                    )
                    proc.send_signal(sig)
                    rest_out, err = proc.communicate(timeout=15)
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
                full_out = "".join(seen) + rest_out
                self.assertEqual(
                    proc.returncode, 0,
                    f"{sig.name} did not exit cleanly (rc={proc.returncode}):\nstdout:\n{full_out}\nstderr:\n{err}",
                )
                self.assertIn("shutdown signal received", full_out)

    @unittest.skipIf(os.name != "posix", "POSIX signal delivery test")
    def test_second_sigterm_during_broker_aexit_finishes_cleanly(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            proj = _scaffold(tmp, "livebot", template="live")
            proc = subprocess.Popen(
                [sys.executable, "-c", self._HARNESS, "slow_exit"],
                cwd=proj,
                env=_subprocess_env(),
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                assert proc.stdout is not None and proc.stdin is not None
                seen = []
                for line in proc.stdout:
                    seen.append(line)
                    if "BROKER_READY" in line:
                        break
                self.assertTrue(
                    any("BROKER_READY" in ln for ln in seen),
                    f"broker never became ready: {''.join(seen)}",
                )
                proc.send_signal(signal.SIGTERM)
                for line in proc.stdout:
                    seen.append(line)
                    if "BROKER_AEXIT_START" in line:
                        break
                self.assertTrue(
                    any("BROKER_AEXIT_START" in ln for ln in seen),
                    f"broker never entered __aexit__: {''.join(seen)}",
                )
                proc.send_signal(signal.SIGTERM)
                for line in proc.stdout:
                    seen.append(line)
                    if sum("shutdown signal received" in ln for ln in seen) >= 2:
                        break
                rest_out, err = proc.communicate(input="done\n", timeout=15)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
            full_out = "".join(seen) + rest_out
            self.assertEqual(
                proc.returncode, 0,
                f"second SIGTERM during __aexit__ killed process (rc={proc.returncode}):\n"
                f"stdout:\n{full_out}\nstderr:\n{err}",
            )
            self.assertIn("BROKER_AEXIT_DONE", full_out)
            self.assertGreaterEqual(full_out.count("shutdown signal received"), 2)


if __name__ == "__main__":
    unittest.main()

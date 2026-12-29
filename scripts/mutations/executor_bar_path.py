#!/usr/bin/env python3
"""Mutation harness for the executor bar path as Python reaches it.

`SimulatedExecutor.on_bar_ohlc` / `begin_bar_callback_window` /
`end_bar_callback_window` / `reset` forward to the core executor, and
`close_reason` travels with every bar Python gets back. This script breaks
that forwarding one piece at a time and checks that the test written for it
goes red.

  c       src/capi/lrvx_capi.cpp
          -> rebuild `lrvx_capi` in build/, run tests/test_capi_bar_close_reason.
  python  python/backtest_bindings.h, python/aggregator_bindings.h
          -> rebuild `_lrvx` in build-py/, run pytest under it.

Every rebuild is honest: the mutated file's hash is printed before and after,
the target's own object files are deleted first so nothing is served from a
stale cache, the rebuild output has to contain "Building CXX" (both the Ninja
and Makefile generators phrase it that way) or the run is refused, and every
test invocation runs under a timeout.

Usage (run from anywhere; paths below are resolved from this file):

    python3 scripts/mutations/executor_bar_path.py             # control, all, control
    python3 scripts/mutations/executor_bar_path.py --list
    python3 scripts/mutations/executor_bar_path.py --only py-reset-noop
    python3 scripts/mutations/executor_bar_path.py --skip-control

Build directories are expected to be configured already:

    cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLRVX_BUILD_TESTS=ON \\
          -DLRVX_BUILD_CAPI=ON -DLRVX_NATIVE=OFF
    cmake -S . -B build-py -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLRVX_BUILD_PYTHON=ON \\
          -DLRVX_BUILD_TESTS=OFF -DLRVX_BUILD_CAPI=OFF \\
          -DLRVX_NATIVE=OFF -Dpybind11_DIR=<pybind11.get_cmake_dir() of .venv-tests>

and a venv at .venv-tests/ with "pybind11<3.1.0" numpy pytest installed.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD_C = REPO / "build"
BUILD_PY = REPO / "build-py"
CMAKE = os.environ.get("CMAKE", shutil.which("cmake") or "/opt/homebrew/bin/cmake")
BUILD_JOBS = os.environ.get("MUTATION_JOBS", "4")
BUILD_TIMEOUT = 900
TEST_TIMEOUT = 180

VENV_PYTHON = REPO / ".venv-tests" / "bin" / "python"
PYTHON = str(VENV_PYTHON) if VENV_PYTHON.is_file() else sys.executable
PY_PYTHONPATH = str(BUILD_PY / "python")

CAPI_CPP = "src/capi/lrvx_capi.cpp"
PY_BACKTEST = "python/backtest_bindings.h"
PY_AGGREGATOR = "python/aggregator_bindings.h"

CAPI_CLOSE_REASON_BIN = BUILD_C / "tests" / "test_capi_bar_close_reason"
PY_TEST_FILE = "python/tests/test_executor_bar_ohlc_parity.py"


@dataclass
class Mutation:
    name: str
    why: str
    system: str  # c | python
    file: str
    old: str
    new: str
    # cmake targets to rebuild
    build_targets: list[str] = field(default_factory=list)
    # substrings of object-file directories to purge before rebuilding
    # (".dir" is appended), so nothing is served from cache.
    purge: list[str] = field(default_factory=list)
    gtest_binary: Path | None = None
    gtest_filter: str | None = None
    pytest_nodeids: list[str] | None = None

    @property
    def build_dir(self) -> Path:
        return BUILD_C if self.system == "c" else BUILD_PY


MUTATIONS: list[Mutation] = [
    Mutation(
        name="c-close-reason-not-written-by-writeLrvxBar",
        why="toLrvxBar, the one helper both the batch aggregation and the callback bar ring "
            "(lrvx_strategy_last_closed_bar / _last_n_closed_bars) go through since the "
            "aggregator refactor, drops close_reason, so every LrvxBar carries its zero-init value",
        system="c", file=CAPI_CPP,
        old="""          static_cast<uint32_t>(bar.tradeCount.raw()),
          static_cast<uint8_t>(bar.reason)};""",
        new="""          static_cast<uint32_t>(bar.tradeCount.raw())};""",
        build_targets=["lrvx_capi"], purge=["lrvx_capi"],
        gtest_binary=CAPI_CLOSE_REASON_BIN,
        gtest_filter="CapiBarCloseReason.AClosedBarReadBackCarriesIt",
    ),
    Mutation(
        name="c-close-reason-wrong-field-doAggregateC",
        why="toLrvxBar writes trade_count's value into close_reason instead of the bar's own reason",
        system="c", file=CAPI_CPP,
        old="""          static_cast<uint32_t>(bar.tradeCount.raw()),
          static_cast<uint8_t>(bar.reason)};""",
        new="""          static_cast<uint32_t>(bar.tradeCount.raw()),
          static_cast<uint8_t>(bar.tradeCount.raw())};""",
        build_targets=["lrvx_capi"], purge=["lrvx_capi"],
        gtest_binary=CAPI_CLOSE_REASON_BIN,
        gtest_filter="CapiBarCloseReason.AggregatedBarsCarryIt",
    ),

    Mutation(
        name="py-on-bar-ohlc-close-as-open",
        why="PySimulatedExecutor::onBarOhlc forwards closePrice where openPrice belongs",
        system="python", file=PY_BACKTEST,
        old="""    _executor.onBar(symbol, Price::fromDouble(openPrice), Price::fromDouble(highPrice),
                    Price::fromDouble(lowPrice), Price::fromDouble(closePrice));""",
        new="""    _executor.onBar(symbol, Price::fromDouble(closePrice), Price::fromDouble(highPrice),
                    Price::fromDouble(lowPrice), Price::fromDouble(openPrice));""",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{PY_TEST_FILE}::test_a_held_order_fills_at_the_open_not_the_close"],
    ),
    Mutation(
        name="py-on-bar-ohlc-high-low-swapped",
        why="PySimulatedExecutor::onBarOhlc forwards highPrice and lowPrice swapped",
        system="python", file=PY_BACKTEST,
        old="""    _executor.onBar(symbol, Price::fromDouble(openPrice), Price::fromDouble(highPrice),
                    Price::fromDouble(lowPrice), Price::fromDouble(closePrice));""",
        new="""    _executor.onBar(symbol, Price::fromDouble(openPrice), Price::fromDouble(lowPrice),
                    Price::fromDouble(highPrice), Price::fromDouble(closePrice));""",
        build_targets=["_lrvx"], purge=["_lrvx"],
        # One resting order cannot tell the two extremes apart, because the bar
        # touches it whichever way round they arrive. The bracket case can: its
        # two children sit on opposite sides of the bar.
        pytest_nodeids=[f"{PY_TEST_FILE}::test_the_walk_reaches_the_low_before_the_high"],
    ),
    Mutation(
        name="py-window-begin-noop",
        why="PySimulatedExecutor::beginBarCallbackWindow is a no-op",
        system="python", file=PY_BACKTEST,
        old="void beginBarCallbackWindow() { _executor.beginBarCallbackWindow(); }",
        new="void beginBarCallbackWindow() { /* mutated: no-op */ }",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{PY_TEST_FILE}::test_hand_driven_bars_match_the_runner"],
    ),
    Mutation(
        name="py-window-end-noop",
        why="PySimulatedExecutor::endBarCallbackWindow is a no-op",
        system="python", file=PY_BACKTEST,
        old="void endBarCallbackWindow() { _executor.endBarCallbackWindow(); }",
        new="void endBarCallbackWindow() { /* mutated: no-op */ }",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{PY_TEST_FILE}::test_hand_driven_bars_match_the_runner"],
    ),
    Mutation(
        name="py-reset-noop",
        why="PySimulatedExecutor::reset is a no-op",
        system="python", file=PY_BACKTEST,
        old="void reset() { _executor.reset(); }",
        new="void reset() { /* mutated: no-op */ }",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{PY_TEST_FILE}::test_reset_makes_a_second_run_report_that_run"],
    ),
    Mutation(
        name="py-extbar-dtype-without-close-reason",
        why="PyExtBar keeps the close_reason field but the PYBIND11_NUMPY_DTYPE "
            "registration drops it, so the numpy dtype aggregate_*_bars returns has no "
            "close_reason column even though the underlying struct carries the byte",
        system="python", file=PY_AGGREGATOR,
        old="""  PYBIND11_NUMPY_DTYPE(PyExtBar, start_time_ns, end_time_ns, open_raw, high_raw, low_raw,
                       close_raw, volume_raw, buy_volume_raw, trade_count, close_reason);""",
        new="""  PYBIND11_NUMPY_DTYPE(PyExtBar, start_time_ns, end_time_ns, open_raw, high_raw, low_raw,
                       close_raw, volume_raw, buy_volume_raw, trade_count);""",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{PY_TEST_FILE}::test_aggregated_bars_carry_a_close_reason"],
    ),
]


# ═══════════════════════════════════════════════════════════════════════
# Build / test plumbing
# ═══════════════════════════════════════════════════════════════════════

def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def replace_once(text: str, old: str, new: str) -> str:
    count = text.count(old)
    if count != 1:
        raise SystemExit(f"mutation anchor found {count} time(s), expected 1:\n  {old!r}")
    return text.replace(old, new)


def object_files(build_dir: Path, target_substr: str) -> list[Path]:
    out = subprocess.run(
        ["find", str(build_dir), "-type", "f", "-name", "*.o",
         "-path", f"*{target_substr}.dir*"],
        capture_output=True, text=True, check=True,
    ).stdout.split()
    return [Path(p) for p in out]


class BuildFailed(Exception):
    def __init__(self, output: str):
        super().__init__("rebuild failed")
        self.output = output


def cmake_build(build_dir: Path, targets: list[str]) -> str:
    result = subprocess.run(
        [CMAKE, "--build", str(build_dir), "--target", *targets, "-j", BUILD_JOBS],
        capture_output=True, text=True, timeout=BUILD_TIMEOUT, cwd=REPO,
    )
    output = result.stdout + result.stderr
    if result.returncode != 0:
        raise BuildFailed(output)
    return output


def require_compiled(output: str, where: str) -> int:
    compiled = sum(1 for line in output.splitlines() if "Building CXX" in line)
    if compiled == 0:
        raise SystemExit(
            f"{where}: rebuild compiled nothing -- the result would have been stale, so "
            f"the run is refused:\n{output[-2000:]}"
        )
    return compiled


def run_gtest(binary: Path, gtest_filter: str | None) -> tuple[int, str]:
    cmd = [str(binary)]
    if gtest_filter:
        cmd.append(f"--gtest_filter={gtest_filter}")
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=TEST_TIMEOUT)
    except subprocess.TimeoutExpired:
        return 124, f"timed out after {TEST_TIMEOUT}s"
    return result.returncode, result.stdout + result.stderr


def run_pytest(nodeids: list[str], cwd: Path = REPO, pythonpath: str | None = None) -> tuple[int, str]:
    env = dict(os.environ)
    if pythonpath is not None:
        env["PYTHONPATH"] = pythonpath
    cmd = [PYTHON, "-m", "pytest", *nodeids, "-q"]
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=TEST_TIMEOUT,
                                cwd=cwd, env=env)
    except subprocess.TimeoutExpired:
        return 124, f"timed out after {TEST_TIMEOUT}s"
    return result.returncode, result.stdout + result.stderr


def summary_line(output: str) -> str:
    tail = [line for line in output.splitlines() if line.strip()]
    return tail[-1].strip() if tail else ""


def gtest_summary(output: str) -> str:
    for line in output.splitlines():
        if line.startswith("[==========] ") and " ran." in line:
            return line.strip()
        if line.startswith("[  FAILED  ]"):
            return line.strip()
    return summary_line(output)


def check(m: Mutation) -> tuple[int, str, str]:
    if m.system == "c":
        code, out = run_gtest(m.gtest_binary, m.gtest_filter)
        return code, f"{m.gtest_binary.name} --gtest_filter={m.gtest_filter}", gtest_summary(out)
    code, out = run_pytest(m.pytest_nodeids, pythonpath=PY_PYTHONPATH)
    return code, " ".join(m.pytest_nodeids), summary_line(out)


def rebuild(m: Mutation) -> str:
    for target in m.purge:
        for obj in object_files(m.build_dir, target):
            obj.unlink()
    out = cmake_build(m.build_dir, m.build_targets)
    require_compiled(out, f"{m.build_dir.name}/ ({', '.join(m.build_targets)})")
    return out


def control_all() -> bool:
    code_c, out = run_gtest(CAPI_CLOSE_REASON_BIN, None)
    print(f"  control  c        exit {code_c}  {gtest_summary(out)}")
    code_py, out = run_pytest([PY_TEST_FILE], pythonpath=PY_PYTHONPATH)
    print(f"  control  python   exit {code_py}  {summary_line(out)}")
    return code_c == 0 and code_py == 0


def run_mutation(m: Mutation) -> str:
    """killed, hole or no-compile."""
    path = REPO / m.file
    original = path.read_text()
    before = sha256(path)
    print(f"\n[{m.name}]  system={m.system}")
    print(f"  {m.why}")
    print(f"  file    {m.file}")
    print(f"  sha256  before  {before}")
    path.write_text(replace_once(original, m.old, m.new))
    print(f"  sha256  mutated {sha256(path)}")
    try:
        try:
            rebuild(m)
        except BuildFailed as e:
            print("  DID NOT COMPILE -- not a mutation")
            print("\n".join(e.output.splitlines()[-25:]))
            return "no-compile"
        code, label, summary = check(m)
        print(f"  {label} -> exit {code} ({'RED, mutation killed' if code else 'GREEN, hole'})   {summary}")
        return "killed" if code else "hole"
    finally:
        path.write_text(original)
        after = sha256(path)
        print(f"  sha256  after   {after}")
        if after != before:
            raise SystemExit(f"restore failed: {m.file} does not hash back to its original")
        try:
            rebuild(m)
        except BuildFailed as e:
            raise SystemExit(f"restore rebuild failed for {m.name}:\n{e.output[-2000:]}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--list", action="store_true", help="print the mutations and exit")
    parser.add_argument("--only", action="append", default=[], help="run only these mutations")
    parser.add_argument("--skip-control", action="store_true",
                        help="skip the control runs before/after")
    args = parser.parse_args()

    if args.list:
        for m in MUTATIONS:
            print(f"{m.name:<42} {m.system:<8} {m.file}")
        return 0

    selected = [m for m in MUTATIONS if not args.only or m.name in args.only]
    if not selected:
        raise SystemExit(f"no mutation matches {args.only}")
    for build_dir in {m.build_dir for m in selected}:
        if not (build_dir / "CMakeCache.txt").is_file():
            raise SystemExit(f"{build_dir} is not configured; see the module docstring")

    if not args.skip_control and not control_all():
        raise SystemExit("the unmutated tree is not green; nothing below would mean anything")

    results = [(m, run_mutation(m)) for m in selected]
    restored = args.skip_control or control_all()

    print("\nsummary")
    label = {"killed": "RED", "hole": "HOLE", "no-compile": "NOBUILD"}
    for m, verdict in results:
        print(f"  {label[verdict]:<8} {m.name:<42} {m.system}")
    if not restored:
        print("\nthe tree did not come back green after the run")
    return 0 if restored and all(v == "killed" for _, v in results) else 1


if __name__ == "__main__":
    sys.exit(main())

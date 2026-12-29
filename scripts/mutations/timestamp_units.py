#!/usr/bin/env python3
"""Mutation harness for nanosecond timestamps and best-level sizes.

A CSV timestamp is scaled to nanoseconds by its magnitude, `Engine.ts()`
returns int64, and the C layer fills bid_qty_raw / ask_qty_raw from the touch
in two places: the snapshot a callback gets (toBookSnapshot) and the query
outside a callback (lrvx_get_symbol_context). This script breaks each piece
one at a time and checks that the test written for it goes red.

  c       include/lrvx/capi/bridge_strategy.h, src/capi/lrvx_capi.cpp
          -> rebuild tests/test_capi_book_snapshot in build/ and run it.
  python  include/lrvx/util/ohlcv_csv.h, python/lrvx.cpp
          -> rebuild `_lrvx` in build-py/, run pytest under it.

Every rebuild is honest: the mutated file's hash is printed before and after,
the target's own object files are deleted first so nothing is served from a
stale cache, the rebuild output has to contain "Building CXX" (both the Ninja
and Makefile generators phrase it that way) or the run is refused, and every
test invocation runs under a timeout.

Usage (run from anywhere; paths below are resolved from this file):

    python3 scripts/mutations/timestamp_units.py             # control, all, control
    python3 scripts/mutations/timestamp_units.py --list
    python3 scripts/mutations/timestamp_units.py --only engine-ts-back-to-float64
    python3 scripts/mutations/timestamp_units.py --skip-control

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
BRIDGE_STRATEGY = "include/lrvx/capi/bridge_strategy.h"
CSV_READER = "include/lrvx/util/ohlcv_csv.h"
LRVX_PY_CPP = "python/lrvx.cpp"

BOOK_SNAPSHOT_BIN = BUILD_C / "tests" / "test_capi_book_snapshot"
CSV_TEST = "python/tests/test_ohlcv_csv.py"
ENGINE_TS_TEST = "python/tests/test_engine_ts_dtype.py"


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
        name="csv-ts-already-ns-divided",
        why="a timestamp that is nanoseconds already comes back divided by 1000",
        system="python", file=CSV_READER,
        old="  return t * scale;",
        new="  return scale == 1 ? t / 1000 : t * scale;",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{CSV_TEST}::test_csv_timestamp_unit_follows_the_magnitude"],
    ),
    Mutation(
        name="csv-ts-seconds-get-the-microsecond-multiplier",
        why="seconds are scaled by 1000 instead of 1e9",
        system="python", file=CSV_READER,
        old="  return t * scale;",
        new="  return t * (scale == 1000000000 ? 1000 : scale);",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{CSV_TEST}::test_csv_timestamp_unit_follows_the_magnitude"],
    ),
    Mutation(
        name="engine-ts-back-to-float64",
        why="Engine::timestamps goes back to py::array_t<double>, rounding every nanosecond "
            "value above 2^53 the same way the original bug did",
        system="python", file=LRVX_PY_CPP,
        old="""  py::array_t<int64_t> timestamps(const std::string& symbol = "") const
  {
    auto& bars = resolve(symbol).bars;
    py::array_t<int64_t> out(bars.size());
    auto* p = out.mutable_data();
    for (size_t i = 0; i < bars.size(); ++i)
    {
      p[i] = bars[i].timestamp_ns;
    }
    return out;
  }""",
        new="""  py::array_t<double> timestamps(const std::string& symbol = "") const
  {
    auto& bars = resolve(symbol).bars;
    py::array_t<double> out(bars.size());
    auto* p = out.mutable_data();
    for (size_t i = 0; i < bars.size(); ++i)
    {
      p[i] = static_cast<double>(bars[i].timestamp_ns);
    }
    return out;
  }""",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{ENGINE_TS_TEST}::EngineTimestampDtype"],
    ),
    Mutation(
        name="snapshot-bid-size-from-the-ask",
        why="toBookSnapshot fills bid_qty_raw from the ask side",
        system="c", file=BRIDGE_STRATEGY,
        old="snap.bid_qty_raw = c.touchBid->quantity.raw();",
        new="snap.bid_qty_raw = c.touchAsk ? c.touchAsk->quantity.raw() : 0;",
        build_targets=["test_capi_book_snapshot"], purge=["lrvx_capi", "test_capi_book_snapshot"],
        gtest_binary=BOOK_SNAPSHOT_BIN,
        gtest_filter="CApiBookSnapshot.BestLevelSizesReachTheCConsumer",
    ),
    Mutation(
        name="snapshot-bid-size-zero",
        why="toBookSnapshot leaves bid_qty_raw at 0, the value reserved for an empty side",
        system="c", file=BRIDGE_STRATEGY,
        old="snap.bid_qty_raw = c.touchBid->quantity.raw();",
        new="snap.bid_qty_raw = 0;",
        build_targets=["test_capi_book_snapshot"], purge=["lrvx_capi", "test_capi_book_snapshot"],
        gtest_binary=BOOK_SNAPSHOT_BIN,
        gtest_filter="CApiBookSnapshot.BestLevelSizesReachTheCConsumer",
    ),
    Mutation(
        name="snapshot-size-on-an-empty-side",
        why="an empty ask side reports a size of 1, so it reads like a quoted one",
        system="c", file=BRIDGE_STRATEGY,
        old="""      snap.ask_qty_raw = c.touchAsk->quantity.raw();
    }""",
        new="""      snap.ask_qty_raw = c.touchAsk->quantity.raw();
    }
    else
    {
      snap.ask_qty_raw = 1;
    }""",
        build_targets=["test_capi_book_snapshot"], purge=["lrvx_capi", "test_capi_book_snapshot"],
        gtest_binary=BOOK_SNAPSHOT_BIN,
        gtest_filter="CApiBookSnapshot.EmptySideReportsZeroPriceAndZeroSize",
    ),
    Mutation(
        name="symbol-context-bid-size-zero",
        why="lrvx_get_symbol_context leaves bid_qty_raw at 0",
        system="c", file=CAPI_CPP,
        old="out->book.bid_qty_raw = c.touchBid ? c.touchBid->quantity.raw() : 0;",
        new="out->book.bid_qty_raw = 0;",
        build_targets=["test_capi_book_snapshot"], purge=["lrvx_capi"],
        gtest_binary=BOOK_SNAPSHOT_BIN,
        gtest_filter="CApiBookSnapshot.SymbolContextQueryReportsTheBestLevelSizes",
    ),
    Mutation(
        name="symbol-context-ask-size-zero",
        why="lrvx_get_symbol_context leaves ask_qty_raw at 0",
        system="c", file=CAPI_CPP,
        old="out->book.ask_qty_raw = c.touchAsk ? c.touchAsk->quantity.raw() : 0;",
        new="out->book.ask_qty_raw = 0;",
        build_targets=["test_capi_book_snapshot"], purge=["lrvx_capi"],
        gtest_binary=BOOK_SNAPSHOT_BIN,
        gtest_filter="CApiBookSnapshot.SymbolContextQueryReportsTheBestLevelSizes",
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
    code_c, out = run_gtest(BOOK_SNAPSHOT_BIN, None)
    print(f"  control  c        exit {code_c}  {gtest_summary(out)}")
    code_py, out = run_pytest([CSV_TEST, ENGINE_TS_TEST], pythonpath=PY_PYTHONPATH)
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
            print(f"{m.name:<48} {m.system:<8} {m.file}")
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
        print(f"  {label[verdict]:<8} {m.name:<48} {m.system}")
    if not restored:
        print("\nthe tree did not come back green after the run")
    return 0 if restored and all(v == "killed" for _, v in results) else 1


if __name__ == "__main__":
    sys.exit(main())

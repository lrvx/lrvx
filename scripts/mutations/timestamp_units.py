#!/usr/bin/env python3
"""Mutation harness for nanosecond timestamps.

A CSV timestamp is scaled to nanoseconds by its magnitude, and `Engine.ts()`
returns int64. This script breaks each piece one at a time and checks that the
test written for it goes red.

The files broken are include/lrvx/util/ohlcv_csv.h and python/lrvx.cpp;
`_lrvx` is rebuilt in build-py/ and pytest runs against it.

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

The build directory is expected to be configured already:

    cmake -S . -B build-py -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLRVX_BUILD_PYTHON=ON \\
          -DLRVX_BUILD_TESTS=OFF \\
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
BUILD_PY = REPO / "build-py"
CMAKE = os.environ.get("CMAKE", shutil.which("cmake") or "/opt/homebrew/bin/cmake")
BUILD_JOBS = os.environ.get("MUTATION_JOBS", "4")
BUILD_TIMEOUT = 900
TEST_TIMEOUT = 180

VENV_PYTHON = REPO / ".venv-tests" / "bin" / "python"
PYTHON = str(VENV_PYTHON) if VENV_PYTHON.is_file() else sys.executable
PY_PYTHONPATH = str(BUILD_PY / "python")

CSV_READER = "include/lrvx/util/ohlcv_csv.h"
LRVX_PY_CPP = "python/lrvx.cpp"

CSV_TEST = "python/tests/test_ohlcv_csv.py"
ENGINE_TS_TEST = "python/tests/test_engine_ts_dtype.py"


@dataclass
class Mutation:
    name: str
    why: str
    file: str
    old: str
    new: str
    # cmake targets to rebuild
    build_targets: list[str] = field(default_factory=list)
    # substrings of object-file directories to purge before rebuilding
    # (".dir" is appended), so nothing is served from cache.
    purge: list[str] = field(default_factory=list)
    pytest_nodeids: list[str] = field(default_factory=list)


MUTATIONS: list[Mutation] = [
    Mutation(
        name="csv-ts-already-ns-divided",
        why="a timestamp that is nanoseconds already comes back divided by 1000",
        file=CSV_READER,
        old="  return t * scale;",
        new="  return scale == 1 ? t / 1000 : t * scale;",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{CSV_TEST}::test_csv_timestamp_unit_follows_the_magnitude"],
    ),
    Mutation(
        name="csv-ts-seconds-get-the-microsecond-multiplier",
        why="seconds are scaled by 1000 instead of 1e9",
        file=CSV_READER,
        old="  return t * scale;",
        new="  return t * (scale == 1000000000 ? 1000 : scale);",
        build_targets=["_lrvx"], purge=["_lrvx"],
        pytest_nodeids=[f"{CSV_TEST}::test_csv_timestamp_unit_follows_the_magnitude"],
    ),
    Mutation(
        name="engine-ts-back-to-float64",
        why="Engine::timestamps goes back to py::array_t<double>, rounding every nanosecond "
            "value above 2^53 the same way the original bug did",
        file=LRVX_PY_CPP,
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


def object_files(target_substr: str) -> list[Path]:
    out = subprocess.run(
        ["find", str(BUILD_PY), "-type", "f", "-name", "*.o",
         "-path", f"*{target_substr}.dir*"],
        capture_output=True, text=True, check=True,
    ).stdout.split()
    return [Path(p) for p in out]


class BuildFailed(Exception):
    def __init__(self, output: str):
        super().__init__("rebuild failed")
        self.output = output


def cmake_build(targets: list[str]) -> str:
    result = subprocess.run(
        [CMAKE, "--build", str(BUILD_PY), "--target", *targets, "-j", BUILD_JOBS],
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


def check(m: Mutation) -> tuple[int, str, str]:
    code, out = run_pytest(m.pytest_nodeids, pythonpath=PY_PYTHONPATH)
    return code, " ".join(m.pytest_nodeids), summary_line(out)


def rebuild(m: Mutation) -> str:
    for target in m.purge:
        for obj in object_files(target):
            obj.unlink()
    out = cmake_build(m.build_targets)
    require_compiled(out, f"{BUILD_PY.name}/ ({', '.join(m.build_targets)})")
    return out


def control_all() -> bool:
    code_py, out = run_pytest([CSV_TEST, ENGINE_TS_TEST], pythonpath=PY_PYTHONPATH)
    print(f"  control  exit {code_py}  {summary_line(out)}")
    return code_py == 0


def run_mutation(m: Mutation) -> str:
    """killed, hole or no-compile."""
    path = REPO / m.file
    original = path.read_text()
    before = sha256(path)
    print(f"\n[{m.name}]")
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
            print(f"{m.name:<48} {m.file}")
        return 0

    selected = [m for m in MUTATIONS if not args.only or m.name in args.only]
    if not selected:
        raise SystemExit(f"no mutation matches {args.only}")
    if not (BUILD_PY / "CMakeCache.txt").is_file():
        raise SystemExit(f"{BUILD_PY} is not configured; see the module docstring")

    if not args.skip_control and not control_all():
        raise SystemExit("the unmutated tree is not green; nothing below would mean anything")

    results = [(m, run_mutation(m)) for m in selected]
    restored = args.skip_control or control_all()

    print("\nsummary")
    label = {"killed": "RED", "hole": "HOLE", "no-compile": "NOBUILD"}
    for m, verdict in results:
        print(f"  {label[verdict]:<8} {m.name:<48}")
    if not restored:
        print("\nthe tree did not come back green after the run")
    return 0 if restored and all(v == "killed" for _, v in results) else 1


if __name__ == "__main__":
    sys.exit(main())

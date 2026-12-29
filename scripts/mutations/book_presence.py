#!/usr/bin/env python3
"""Mutation harness for the presence flags on LrvxBookSnapshot.

`has_bid` and `has_ask` say whether a side of the book has a best level; the
price fields cannot, because a book may be quoted at exactly zero. The flags
are written in two places, `BridgeStrategy::toBookSnapshot` (the book event
and the context handed to callbacks) and `lrvx_get_symbol_context` (the query
outside a callback).

Each mutation below breaks one of those writes, or the Python binding that
turns the flags into None, rebuilds what reads it, and requires the tests to
go red. A test that passes proves nothing on its own; what it has
to do is fail when the code under it is wrong.

Run from the repository root with a configured `build/` (LRVX_BUILD_CAPI=ON,
LRVX_BUILD_TESTS=ON) and a `build-py/` with LRVX_BUILD_PYTHON=ON:

    python3 scripts/mutations/book_presence.py
"""

from __future__ import annotations

import glob
import hashlib
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD = REPO / "build"

BRIDGE = "include/lrvx/capi/bridge_strategy.h"
SHIM = "src/capi/lrvx_capi.cpp"

PY_BINDING = "python/strategy_bindings.h"

TARGETS = ["test_capi_book_snapshot", "test_capi_negative_book"]

# (kind, target): "gtest" is a target under build/tests, "py" a pytest file
# run against build-py.
PY_TEST = ("py", "python/tests/test_symbol_context_quotes.py")

MUTATIONS = [
    (
        "bridge: has_bid never set",
        BRIDGE,
        "      snap.has_bid = 1;\n",
        "      snap.has_bid = 0;\n",
        ["test_capi_book_snapshot"],
    ),
    (
        "bridge: has_ask never set",
        BRIDGE,
        "      snap.has_ask = 1;\n",
        "      snap.has_ask = 0;\n",
        ["test_capi_book_snapshot"],
    ),
    (
        "bridge: has_ask reports the bid side",
        BRIDGE,
        "    if (ask)\n    {\n      snap.has_ask = 1;\n",
        "    if (ask)\n    {\n      snap.has_ask = bid ? 1 : 0;\n",
        ["test_capi_book_snapshot"],
    ),
    (
        "shim: has_bid from the price, so a bid at zero reads as absent",
        SHIM,
        "  out->book.has_bid = bid ? 1u : 0u;\n",
        "  out->book.has_bid = (bid && bid->raw() != 0) ? 1u : 0u;\n",
        ["test_capi_negative_book"],
    ),
    (
        "shim: has_ask always set",
        SHIM,
        "  out->book.has_ask = ask ? 1u : 0u;\n",
        "  out->book.has_ask = 1u;\n",
        ["test_capi_book_snapshot", "test_capi_negative_book"],
    ),
    (
        "shim: the flags swap sides",
        SHIM,
        "  out->book.has_bid = bid ? 1u : 0u;\n  out->book.has_ask = ask ? 1u : 0u;\n",
        "  out->book.has_bid = ask ? 1u : 0u;\n  out->book.has_ask = bid ? 1u : 0u;\n",
        ["test_capi_negative_book"],
    ),
    (
        "python: a bid at zero reads as no quote",
        PY_BINDING,
        "  if (book.has_bid)\n  {\n    pc.best_bid = lrvx_price_to_double(book.bid_price_raw);\n",
        "  if (book.has_bid && book.bid_price_raw != 0)\n  {\n    pc.best_bid = lrvx_price_to_double(book.bid_price_raw);\n",
        [PY_TEST],
    ),
    (
        "python: the mid needs only a bid",
        PY_BINDING,
        "  if (book.has_bid && book.has_ask)\n  {\n    pc.mid_price = lrvx_price_to_double(book.mid_raw);\n",
        "  if (book.has_bid)\n  {\n    pc.mid_price = lrvx_price_to_double(book.mid_raw);\n",
        [PY_TEST],
    ),
    (
        "python: the spread answers 0.0 for a missing side",
        PY_BINDING,
        "      return *best_ask - *best_bid;\n    }\n    return std::nullopt;\n",
        "      return *best_ask - *best_bid;\n    }\n    return 0.0;\n",
        [PY_TEST],
    ),
    (
        "python: the strategy accessor reads the price, not the flag",
        PY_BINDING,
        "    return bid ? std::optional<double>(bid->toDouble()) : std::nullopt;\n",
        "    return (bid && bid->raw() != 0) ? std::optional<double>(bid->toDouble()) : std::nullopt;\n",
        [PY_TEST],
    ),
]


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def as_pair(t):
    return t if isinstance(t, tuple) else ("gtest", t)


def rebuild(targets: list) -> tuple[bool, bool]:
    ok, built = True, False
    kinds = {k for k, _ in map(as_pair, targets)}
    gtests = [t for k, t in map(as_pair, targets) if k == "gtest"]
    if gtests:
        for t in gtests:
            for o in glob.glob(str(BUILD / "**" / "CMakeFiles" / f"{t}.dir" / "**" / "*.o"), recursive=True):
                os.remove(o)
        r = subprocess.run(
            ["cmake", "--build", str(BUILD), "-j4", "--target", "lrvx_capi", *gtests],
            cwd=REPO, capture_output=True, text=True, timeout=3600,
        )
        ok &= r.returncode == 0
        built |= "Building CXX" in r.stdout
    if "py" in kinds:
        for o in glob.glob(str(REPO / "build-py" / "**" / "lrvx.cpp.o"), recursive=True):
            os.remove(o)
        r = subprocess.run(
            ["cmake", "--build", str(REPO / "build-py"), "-j4", "--target", "_lrvx"],
            cwd=REPO, capture_output=True, text=True, timeout=3600,
        )
        ok &= r.returncode == 0
        built |= "Building CXX" in r.stdout
    return ok, built


def run(target) -> str:
    kind, name = as_pair(target)
    env = dict(os.environ, LRVX_REPO_ROOT=str(REPO))
    if kind == "gtest":
        exe = BUILD / "tests" / name
        if not exe.exists():
            return "NOBIN"
        cmd, cwd = [str(exe)], REPO
    else:
        env["PYTHONPATH"] = str(REPO / "build-py" / "python")
        cmd, cwd = [sys.executable, "-m", "pytest", name, "-q", "-p", "no:cacheprovider"], REPO
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=900, env=env)
    return "GREEN" if r.returncode == 0 else "RED"


def main() -> int:
    rows = []
    for name, rel, old, new, targets in MUTATIONS:
        path = REPO / rel
        src = path.read_text()
        before = sha(path)
        if src.count(old) != 1:
            rows.append((name, f"ANCHOR x{src.count(old)}"))
            print(rows[-1], flush=True)
            continue
        path.write_text(src.replace(old, new))
        try:
            ok, built = rebuild(targets)
            if not ok:
                result = "NOCOMPILE"
            else:
                result = " / ".join(f"{as_pair(t)[1]}:{run(t)}" for t in targets)
                if not built:
                    result += " (not rebuilt)"
        finally:
            path.write_text(src)
            assert sha(path) == before
        rows.append((name, result))
        print(f"{name:<64} {result}", flush=True)

    controls = [*TARGETS, PY_TEST]
    ok, _ = rebuild(controls)
    control = " / ".join(f"{as_pair(t)[1]}:{run(t)}" for t in controls) if ok else "NOCOMPILE"
    rows.append(("control (restored)", control))

    print("\n=== TABLE ===")
    for name, result in rows:
        print(f"{name:<64} {result}")
    killed = sum(1 for _, r in rows[:-1] if "RED" in r)
    print(f"\n{killed}/{len(MUTATIONS)} mutations red; control: {control}")
    return 0 if killed == len(MUTATIONS) and "RED" not in control else 1


if __name__ == "__main__":
    sys.exit(main())

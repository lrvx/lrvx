#!/usr/bin/env python3
"""Mutation harness for a missing side of the book in Python.

A book may be quoted at exactly zero, so a missing bid or ask has to read as
None and never as 0.0. `SymbolContext.touchBid` and `touchAsk` say whether a
side is there; python/strategy_bindings.h turns them into the fields of
`lrvx.SymbolContext` and into the answers of `Strategy.best_bid()` and the
like.

Each mutation below breaks one of those reads, rebuilds the module, and
requires python/tests/test_symbol_context_quotes.py to go red. A test that
passes proves nothing on its own; what it has to do is fail when the code
under it is wrong.

Run from the repository root with a configured `build/` (LRVX_BUILD_PYTHON=ON)
and pytest and numpy in the Python that runs this script:

    python3 scripts/mutations/book_presence.py
"""

from __future__ import annotations

import hashlib
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD = REPO / "build"

CONTEXT = "include/lrvx/strategy/symbol_context.h"
BINDING = "python/strategy_bindings.h"
TEST = "python/tests/test_symbol_context_quotes.py"

# (name, file, old, new)
MUTATIONS = [
    (
        "a bid at zero reads as no quote",
        BINDING,
        "  if (c.touchBid)\n  {\n    pc.best_bid = c.touchBid->price.toDouble();\n",
        "  if (c.touchBid && c.touchBid->price.raw() != 0)\n  {\n"
        "    pc.best_bid = c.touchBid->price.toDouble();\n",
    ),
    (
        "the mid needs only a bid",
        CONTEXT,
        "    if (!touchBid || !touchAsk)\n    {\n      return std::nullopt;\n    }\n"
        "    return Price::fromRaw((touchBid->price.raw() + touchAsk->price.raw()) / 2);\n",
        "    if (!touchBid)\n    {\n      return std::nullopt;\n    }\n"
        "    const auto& ask = touchAsk ? touchAsk : touchBid;\n"
        "    return Price::fromRaw((touchBid->price.raw() + ask->price.raw()) / 2);\n",
    ),
    (
        "the spread answers 0.0 for a missing side",
        BINDING,
        "      return *best_ask - *best_bid;\n    }\n    return std::nullopt;\n",
        "      return *best_ask - *best_bid;\n    }\n    return 0.0;\n",
    ),
    (
        "Strategy.best_bid() reads the price, not whether there is one",
        BINDING,
        "    return bid ? std::optional<double>(bid->price.toDouble()) : std::nullopt;\n",
        "    return (bid && bid->price.raw() != 0) ? std::optional<double>(bid->price.toDouble())\n"
        "                                          : std::nullopt;\n",
    ),
]


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def rebuild() -> tuple[bool, bool]:
    """(it compiled, it recompiled something)."""
    for obj in BUILD.glob("**/CMakeFiles/_lrvx.dir/**/*.o"):
        obj.unlink()
    r = subprocess.run(
        ["cmake", "--build", str(BUILD), "-j4", "--target", "lrvx_py_sync"],
        cwd=REPO, capture_output=True, text=True, timeout=3600,
    )
    return r.returncode == 0, "Building CXX" in r.stdout


def run() -> str:
    env = dict(os.environ, PYTHONPATH=str(BUILD / "python"))
    cmd = [sys.executable, "-m", "pytest", TEST, "-q", "-p", "no:cacheprovider"]
    r = subprocess.run(cmd, cwd=REPO, capture_output=True, text=True, timeout=900, env=env)
    # 1 is "a test failed"; anything else is pytest unable to run them.
    return {0: "GREEN", 1: "RED"}.get(r.returncode, f"PYTEST EXIT {r.returncode}")


def main() -> int:
    rows = []
    for name, rel, old, new in MUTATIONS:
        path = REPO / rel
        src = path.read_text()
        before = sha(path)
        if src.count(old) != 1:
            result = f"ANCHOR x{src.count(old)}"
        else:
            path.write_text(src.replace(old, new))
            try:
                ok, built = rebuild()
                result = run() if ok and built else "NOT REBUILT" if ok else "NOCOMPILE"
            finally:
                path.write_text(src)
                assert sha(path) == before
        rows.append((name, result))
        print(f"{name:<64} {result}", flush=True)

    ok, _ = rebuild()
    control = run() if ok else "NOCOMPILE"
    print(f"{'control (restored)':<64} {control}")

    killed = sum(1 for _, r in rows if r == "RED")
    print(f"\n{killed}/{len(MUTATIONS)} mutations red; control: {control}")
    return 0 if killed == len(MUTATIONS) and control == "GREEN" else 1


if __name__ == "__main__":
    sys.exit(main())

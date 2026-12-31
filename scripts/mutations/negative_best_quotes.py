#!/usr/bin/env python3
"""Mutation harness for the best quotes of the order book at any price (an empty
side is told by its levels and not by the sign of a tick; the window that
follows the price keeps every level).

A test that passes proves nothing on its own; what it has to do is fail when
the code it covers is wrong. This script breaks the fix one piece at a time,
in the source, and checks that a test goes red.

The file broken is include/lrvx/book/nlevel_order_book.h, and the primary
target is test_nlevel_order_book_negative_prices.

Every mutation runs its primary target first: a narrow gtest filter naming
the test expected to catch it, falling back to the whole binary if the
filter stays green (in case some other test in the same file happens to
catch it instead). A mutation that survives its primary target is then
swept across the other binaries that can actually observe the mutated file
(a binary that does not link or include the mutated file is not swept --
rebuilding it recompiles nothing, so running it again would not be a real
check, only a repeat of the control run):

    test_nlevel_order_book, test_nlevel_order_book_parts,
    test_nlevel_order_book_window, test_nlevel_order_book_model,
    test_nlevel_tick_rounding, test_hot_path_allocation

Every run is honest about the build: the mutated file's hash is printed
before and after, the primary target's own object files are deleted so
nothing can be served from cache, the rebuild output has to contain
"Building CXX" or the run is refused, and each binary runs under a timeout.
A mutation that does not compile is not a mutation and is reported as such.

A mutation may carry `equivalent_reason`: still run and still reported, but
does not fail the overall exit code -- the reason is printed next to the
verdict either way. None of the mutations below claim one; every survivor
here is reported as a real hole instead (see the task note).

Usage:

    python3 scripts/mutations/negative_best_quotes.py            # everything
    python3 scripts/mutations/negative_best_quotes.py --list
    python3 scripts/mutations/negative_best_quotes.py --only bestbid-reads-the-ask-side

The build directory is expected to be configured already:

    cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLRVX_BUILD_TESTS=ON \
          -DLRVX_NATIVE=OFF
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
BUILD = REPO / "build"
BIN_DIR = BUILD / "tests"
CMAKE = os.environ.get("CMAKE", shutil.which("cmake") or "/opt/homebrew/bin/cmake")
BUILD_JOBS = os.environ.get("MUTATION_JOBS", "4")
BUILD_TIMEOUT = 300
TEST_TIMEOUT = 60

BOOK = "include/lrvx/book/nlevel_order_book.h"

NLEVEL_NEG = "test_nlevel_order_book_negative_prices"

# The sweep: the other binaries that test nlevel_order_book.h.
BOOK_SWEEP = [
    "test_nlevel_order_book",
    "test_nlevel_order_book_parts",
    "test_nlevel_order_book_window",
    "test_nlevel_order_book_model",
    "test_nlevel_tick_rounding",
    "test_hot_path_allocation",
]


@dataclass
class Mutation:
    name: str
    why: str
    file: str
    old: str
    new: str
    primary: str
    gtest_filter: str | None = None
    occurrence: int = 1
    expected_occurrences: int = 1
    sweep: list[str] = field(default_factory=list)
    equivalent_reason: str | None = None


MUTATIONS: list[Mutation] = [
    # ========================================================================
    # nlevel_order_book.h
    # ========================================================================
    Mutation(
        name="bestbid-reads-the-ask-side",
        why="bestBid() reports the best price of the asks",
        file=BOOK,
        old="    return bidPrice(_bids.best());",
        new="    return askPrice(_asks.best());",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.BestQuotesReportTheStoredNegativeLevels",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="bestask-reads-the-bid-side",
        why="bestAsk() reports the best price of the bids, the mirror of the mutation "
            "above",
        file=BOOK,
        old="    return askPrice(_asks.best());",
        new="    return bidPrice(_bids.best());",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.BestQuotesReportTheStoredNegativeLevels",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="bestbid-of-an-empty-side",
        why="bestBid() does not ask whether the side has a level, so an empty book has a "
            "phantom bid",
        file=BOOK,
        old="    if (_bids.empty()) [[unlikely]]",
        new="    if (false)",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.AnEmptySideStillReportsNoQuote",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="bestask-of-an-empty-side",
        why="the ask side of the mutation above",
        file=BOOK,
        old="    if (_asks.empty()) [[unlikely]]",
        new="    if (false)",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.AnEmptySideStillReportsNoQuote",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="mid-uses-bid-twice",
        why="mid() reads the best bid for both sides -- the ask side vanishes from the "
            "average entirely",
        file=BOOK,
        old="    const int64_t ask = askPrice(_asks.best()).raw();",
        new="    const int64_t ask = bidPrice(_bids.best()).raw();",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.MidAndSpreadAreReportedAtNegativePrices",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="spread-sign-flipped",
        why="spread() computes bid-minus-ask instead of ask-minus-bid, so an ordinary "
            "(non-crossed) book reports a negative spread",
        file=BOOK,
        old="    return askPrice(_asks.best()) - bidPrice(_bids.best());",
        new="    return bidPrice(_bids.best()) - askPrice(_asks.best());",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.MidAndSpreadAreReportedAtNegativePrices",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="iscrossed-strict-inequality",
        why="isCrossed() uses > instead of >=, so a book touching exactly (bid tick == "
            "ask tick) reports clean instead of crossed",
        file=BOOK,
        old="bidPrice(_bids.best()) >= askPrice(_asks.best());",
        new="bidPrice(_bids.best()) > askPrice(_asks.best());",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.ALockedBookIsReportedCrossed",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="bid-price-one-tick-off",
        why="the price of a bid is one tick above the tick it is stored at",
        file=BOOK,
        old="    return Bid ? key - _zero : _zero - 1 - key;",
        new="    return Bid ? key - _zero + 1 : _zero - 1 - key;",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.BestQuotesReportTheStoredNegativeLevels",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="bestbid-tests-the-sign",
        why="bestBid() takes a negative tick for an absent quote, although the side has a "
            "level there",
        file=BOOK,
        old="    if (_bids.empty()) [[unlikely]]",
        new="    if (_bids.empty() || bidPrice(_bids.best()).raw() < 0)",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.NegativeBidIsNotTheSameAsAnAbsentBid",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="clear-keeps-the-bids",
        why="clear() empties one side only",
        file=BOOK,
        old="""    _bids.clear();
    _asks.clear();""",
        new="    _asks.clear();",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.AnEmptySideStillReportsNoQuote",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="best-is-the-last-level-written",
        why="the best level of a side becomes the last one that an update writes in the "
            "window, not the highest",
        file=BOOK,
        old="      best = std::max(best, std::max(key, key2));",
        new="      best = key2;",
        primary=NLEVEL_NEG,
        gtest_filter="NLevelOrderBookNegativePrices.PositiveQuotesAreUnchanged",
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="window-returns-to-any-far-level",
        why="a window without levels goes to the last level of the table instead of the "
            "best one, so the next best price is wrong once the touch is gone",
        file=BOOK,
        old="{ best = std::max(best, level.key); });",
        new="{ best = level.key; });",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="raise-drops-levels",
        why="the window rises over levels that the table has no room for, and they are lost",
        file=BOOK,
        old="if (held != 0 && !_far.hasRoomFor(static_cast<size_t>(held)))",
        new="if (false)",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="full-group-gets-a-free-place",
        why="a removal from a full group of the table frees its place, and a search for a "
            "level that went past the group ends there",
        file=BOOK,
        old="const bool takes = isLevel || freeIn(tags) == 0;",
        new="const bool takes = isLevel;",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="same-tag-is-the-same-level",
        why="a place of the table whose tag matches is taken for the level without a look "
            "at its key, so a level is written over another",
        file=BOOK,
        old="if ((free == 0) | ((same != 0 ? there : key) != key)) [[unlikely]]",
        new="if (free == 0) [[unlikely]]",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="dead-places-are-not-counted",
        why="places of removed levels do not count for the room in the table, which then "
            "fills up until a search in it has no end",
        file=BOOK,
        old="    _dead += static_cast<size_t>(takes && !isLevel) - static_cast<size_t>(place.isTaken && !wasLevel);\n",
        new="",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="freed-places-hide-levels",
        why="the dead places of a full group are freed and the levels that went past it stay "
            "where they are, behind a group where a search ends",
        file=BOOK,
        old="if (!isLevel || topOf(level.key, _shift) >> kTagShare != group)",
        new="if (!isLevel)",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="second-level-of-a-pair-is-not-marked",
        why="a block that has only the second level of a pair looks empty, and a search for "
            "the best price passes it",
        file=BOOK,
        old="      mark[at2 >> kBlockShift] = 1;\n",
        new="",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="block-with-both-ends-loses-its-mark",
        why="a window that starts inside a block has its highest and lowest keys in one "
            "block; the highest are empty and the mark goes, with levels still at the lowest",
        file=BOOK,
        old="marked = blockOf(key) + static_cast<int64_t>(kBlock - 1) > last();",
        new="marked = 0;",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="quick-keys-at-any-price",
        why="the quick way from a price to its key is used where it is not exact",
        file=BOOK,
        old="return key < _limit || _tick == 1;",
        new="return true;",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="lowered-window-leaves-far-levels",
        why="the window steps down over levels that stay in the table, where a reader "
            "does not look for a price of the window",
        file=BOOK,
        old="      lowerTo(std::max(_base, kMinKey + step()) - step());",
        new="      _base = std::max(_base, kMinKey + step()) - step();",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="level-at-the-far-end-takes-memory",
        why="a level that needs the whole window counts as far, and a book that fits its "
            "window takes memory",
        file=BOOK,
        old="if (base <= key)",
        new="if (base < key)",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
    Mutation(
        name="moved-from-side-keeps-its-width",
        why="a side can be moved from: it gives its slots away and keeps the width it had",
        file=BOOK,
        old="BookLadder& operator=(const BookLadder&) = default;",
        new="""BookLadder& operator=(const BookLadder&) = default;
  BookLadder(BookLadder&&) = default;
  BookLadder& operator=(BookLadder&&) = default;""",
        primary=NLEVEL_NEG,
        sweep=BOOK_SWEEP,
    ),
]


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def replace_occurrence(text: str, old: str, new: str, occurrence: int, expected: int) -> str:
    count = text.count(old)
    if count != expected:
        raise SystemExit(
            f"mutation anchor found {count} time(s), expected {expected}:\n  {old!r}"
        )
    start = -1
    for _ in range(occurrence):
        start = text.index(old, start + 1)
    return text[:start] + new + text[start + len(old):]


def object_files(target: str) -> list[Path]:
    """The target's own object files, located the way `find` would."""
    out = subprocess.run(
        ["find", str(BUILD), "-type", "f", "-name", "*.o", "-path", f"*{target}.dir*"],
        capture_output=True, text=True, check=True,
    ).stdout.split()
    return [Path(p) for p in out]


class BuildFailed(Exception):
    def __init__(self, target: str, output: str):
        super().__init__(f"rebuild of {target} failed")
        self.target = target
        self.output = output


def rebuild(target: str) -> str:
    result = subprocess.run(
        [CMAKE, "--build", str(BUILD), "--target", target, "-j", BUILD_JOBS],
        capture_output=True, text=True, timeout=BUILD_TIMEOUT, cwd=REPO,
    )
    output = result.stdout + result.stderr
    if result.returncode != 0:
        raise BuildFailed(target, output)
    if "Building CXX" not in output:
        raise SystemExit(
            f"rebuild of {target} compiled nothing -- the result would have been "
            f"a stale binary, so the run is refused:\n{output[-2000:]}"
        )
    return output


def run_test(target: str, gtest_filter: str | None) -> tuple[int, str]:
    binary = BIN_DIR / target
    cmd = [str(binary)]
    if gtest_filter:
        cmd.append(f"--gtest_filter={gtest_filter}")
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=TEST_TIMEOUT)
    except subprocess.TimeoutExpired:
        return 124, f"timed out after {TEST_TIMEOUT}s"
    return result.returncode, result.stdout + result.stderr


def summary_line(output: str) -> str:
    return next((line for line in output.splitlines()
                if line.startswith("[==========] ") and " ran." in line), "")


def control(targets: list[str]) -> bool:
    ok = True
    for target in targets:
        for obj in object_files(target):
            obj.unlink()
        rebuild(target)
        code, output = run_test(target, None)
        state = "green" if code == 0 else "RED"
        print(f"  control {target:<34} {state}   {summary_line(output).strip()}")
        ok = ok and code == 0
    return ok


def run_mutation(m: Mutation) -> str:
    """'killed', 'alive', 'no-compile', or 'skipped' (optional binary missing)."""
    path = REPO / m.file
    original = path.read_text()
    before = sha256(path)
    print(f"\n[{m.name}]")
    print(f"  {m.why}")
    print(f"  file    {m.file}")
    print(f"  sha256  before  {before}")

    mutated = replace_occurrence(original, m.old, m.new, m.occurrence, m.expected_occurrences)
    if mutated == original:
        raise SystemExit("mutation changed nothing")
    path.write_text(mutated)
    print(f"  sha256  mutated {sha256(path)}")

    verdict = "alive"
    try:
        removed = object_files(m.primary)
        for obj in removed:
            obj.unlink()
        print(f"  removed {len(removed)} object file(s) for {m.primary}")

        try:
            output = rebuild(m.primary)
        except BuildFailed as e:
            print(f"  {e.target} DID NOT COMPILE -- not a mutation")
            print("\n".join(e.output.splitlines()[-20:]))
            return "no-compile"
        compiled = sum(1 for line in output.splitlines() if "Building CXX" in line)
        print(f"  rebuilt {m.primary}: {compiled} 'Building CXX' line(s)")

        code, test_output = run_test(m.primary, m.gtest_filter)
        red = code != 0
        flt = f" --gtest_filter={m.gtest_filter}" if m.gtest_filter else ""
        print(f"  {m.primary}{flt} -> exit {code} "
              f"({'RED, mutation killed' if red else 'green'})")
        if red:
            verdict = "killed"
            failed = [line for line in test_output.splitlines()
                      if line.startswith("[  FAILED  ]")]
            for line in failed[:6]:
                print(f"    {line}")
        elif m.gtest_filter:
            code2, test_output2 = run_test(m.primary, None)
            red2 = code2 != 0
            print(f"  {m.primary} (whole binary fallback) -> exit {code2} "
                  f"({'RED, mutation killed' if red2 else 'green'})")
            if red2:
                verdict = "killed"
                failed = [line for line in test_output2.splitlines()
                          if line.startswith("[  FAILED  ]")]
                for line in failed[:6]:
                    print(f"    {line}")

        if verdict == "alive" and m.sweep:
            print(f"  primary target survived -- sweeping {len(m.sweep)} related binary(ies)")
            for target in m.sweep:
                for obj in object_files(target):
                    obj.unlink()
                sweep_output = rebuild(target)
                sweep_compiled = sum(1 for line in sweep_output.splitlines()
                                     if "Building CXX" in line)
                scode, soutput = run_test(target, None)
                sred = scode != 0
                print(f"  sweep {target:<26} {sweep_compiled} 'Building CXX' line(s), "
                      f"exit {scode} ({'RED, caught here' if sred else 'green'})")
                if sred:
                    verdict = "killed"
                    failed = [line for line in soutput.splitlines()
                              if line.startswith("[  FAILED  ]")]
                    for line in failed[:6]:
                        print(f"    {line}")

        if verdict == "alive":
            if m.equivalent_reason:
                print("  GREEN, MUTATION SURVIVED -- claimed equivalent (see reason above)")
            else:
                print("  GREEN, MUTATION SURVIVED every binary asked")
    finally:
        path.write_text(original)
        after = sha256(path)
        print(f"  sha256  after   {after}")
        if after != before:
            raise SystemExit("restore failed: the file does not hash back to its original")
        for target in [m.primary] + m.sweep:
            for obj in object_files(target):
                obj.unlink()

    return verdict


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--list", action="store_true", help="print the mutations and exit")
    parser.add_argument("--only", action="append", default=[], help="run only these mutations")
    args = parser.parse_args()

    if args.list:
        for m in MUTATIONS:
            eq = "  [equivalence claimed]" if m.equivalent_reason else ""
            print(f"{m.name:<42} {m.file}  ->  {m.primary}{eq}")
        return 0

    if not (BUILD / "CMakeCache.txt").is_file():
        raise SystemExit(
            f"{BUILD} is not configured; run\n"
            "  cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLRVX_BUILD_TESTS=ON "
            "-DLRVX_NATIVE=OFF"
        )

    selected = [m for m in MUTATIONS if not args.only or m.name in args.only]
    if not selected:
        raise SystemExit(f"no mutation matches {args.only}")

    targets = sorted({m.primary for m in selected} | {t for m in selected for t in m.sweep})

    print("control run before the mutations")
    if not control(targets):
        raise SystemExit("the unmutated tree is not green; nothing below would mean anything")

    results = [(m, run_mutation(m)) for m in selected]

    print("\ncontrol run after the mutations")
    restored = control(targets)

    print("\nsummary")
    label = {"killed": "RED  ", "alive": "ALIVE", "no-compile": "NOBLD"}
    for m, verdict in results:
        eq = "  (claimed equivalent)" if (verdict == "alive" and m.equivalent_reason) else ""
        print(f"  {label[verdict]}  {m.name:<42} {m.primary}{eq}")

    survived = [m.name for m, v in results if v == "alive" and not m.equivalent_reason]
    equivalent = [m.name for m, v in results if v == "alive" and m.equivalent_reason]
    nobuild = [m.name for m, v in results if v == "no-compile"]
    if survived:
        print(f"\n{len(survived)} mutation(s) survived: {', '.join(survived)}")
    if equivalent:
        print(f"{len(equivalent)} mutation(s) survived but are claimed equivalent: "
              f"{', '.join(equivalent)}")
    if nobuild:
        print(f"{len(nobuild)} mutation(s) did not compile: {', '.join(nobuild)}")
    if not restored:
        print("\nthe tree did not come back green after the run")
    return 0 if not survived and restored else 1


if __name__ == "__main__":
    sys.exit(main())

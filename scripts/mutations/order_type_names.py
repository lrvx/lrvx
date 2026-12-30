#!/usr/bin/env python3
"""Mutation harness for order types: the one table of their names
(include/lrvx/execution/order_type_names.h, python/order_type_bindings.h) and
the callers that parse through it, the trigger VenueExecutor puts on a
conditional order (python/bare_executor_bindings.h), and the simulated
executor filling a fired conditional order without rewriting its type
(src/backtest/simulated_executor.cpp).

A test that passes proves nothing on its own; what it has to do is fail when
the code it covers is wrong. This script breaks each piece one at a time and
checks that the test written for it goes red, and that an unmutated tree is
green before and after.

Every rebuild is honest: the mutated file's hash is printed before and after,
the object files of the rebuilt targets are deleted first so nothing is served
from cache, a C++ rebuild has to contain "Building CXX" or the run is refused,
and every test run is under a timeout. A mutation that does not compile is not
a mutation.

Usage:

    python3 scripts/mutations/order_type_names.py            # control, all mutations, control
    python3 scripts/mutations/order_type_names.py --list
    python3 scripts/mutations/order_type_names.py --only ordertype-iceberg-missing-from-table
    python3 scripts/mutations/order_type_names.py --skip-control

One build directory with the tests and the Python module, configured already:

    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DLRVX_BUILD_TESTS=ON \\
          -DLRVX_BUILD_PYTHON=ON -DLRVX_ENABLE_BACKTEST=ON

and pytest and numpy in .venv-tests/ or in the Python that runs this script.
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
CMAKE = os.environ.get("CMAKE", shutil.which("cmake") or "/opt/homebrew/bin/cmake")
BUILD_JOBS = os.environ.get("MUTATION_JOBS", "4")
BUILD_TIMEOUT = 1800
TEST_TIMEOUT = 180

VENV_PYTHON = REPO / ".venv-tests" / "bin" / "python"
PYTHON = str(VENV_PYTHON) if VENV_PYTHON.is_file() else sys.executable

NAMES_H = "include/lrvx/execution/order_type_names.h"
NAMES_BINDINGS_H = "python/order_type_bindings.h"
BACKTEST_BINDINGS_H = "python/backtest_bindings.h"
BARE_EXECUTOR_BINDINGS_H = "python/bare_executor_bindings.h"
BUNDLE_PY = "python/lrvx/bundle.py"
SIMULATED_EXECUTOR_CPP = "src/backtest/simulated_executor.cpp"
SIGNAL_H = "include/lrvx/strategy/signal.h"

NAMES_PY = "python/tests/test_order_type_names.py"
CONDITIONAL_PY = "python/tests/test_conditional_orders.py"
TRIGGER_PY = "python/tests/test_venue_executor_trigger.py"
BUNDLE_TEST_PY = "python/tests/test_bundle.py"
NAMES_CPP = "test_order_type_names"
MARKET_POSITION_CPP = "test_market_position"
FILL_REALISM_CPP = "test_backtest_fill_realism"


@dataclass
class Edit:
    file: str
    old: str
    new: str


@dataclass
class Mutation:
    name: str
    why: str
    edits: list[Edit]
    # Any one of these going red kills the mutation.
    pytests: list[str] = field(default_factory=list)
    gtests: list[str] = field(default_factory=list)

    def files(self) -> list[str]:
        return list(dict.fromkeys(e.file for e in self.edits))


TABLE = """inline constexpr const char* kOrderTypeNamesLower[] = {
    "limit",
    "market",
    "stop_market",
    "stop_limit",
    "tp_market",
    "tp_limit",
    "trailing_stop",
    "iceberg",
};"""

MUTATIONS: list[Mutation] = [
    # ---- the callers of the strict parser, and the parser ------------------
    Mutation(
        name="ordertype-unknown-to-market-backtest-bindings",
        why="SimulatedExecutor.submit_order swallows the parser's ValueError and sends an "
            "order of an unknown type as a market order",
        edits=[Edit(
            BACKTEST_BINDINGS_H,
            """  static OrderType parseOrderType(const std::string& s)
  {
    return lrvx::parseOrderTypeStrict(s);
  }""",
            """  static OrderType parseOrderType(const std::string& s)
  {
    try
    {
      return lrvx::parseOrderTypeStrict(s);
    }
    catch (const std::invalid_argument&)
    {
      return OrderType::MARKET;
    }
  }""",
        )],
        pytests=[NAMES_PY],
    ),
    Mutation(
        name="ordertype-unknown-to-market-bare-executor",
        why="VenueExecutor.submit_order swallows the parser's ValueError and sends an order of "
            "an unknown type as a market order",
        edits=[Edit(
            BARE_EXECUTOR_BINDINGS_H,
            """  auto parseOrderType = [](const std::string& s) -> OrderType
  { return lrvx::parseOrderTypeStrict(s); };""",
            """  auto parseOrderType = [](const std::string& s) -> OrderType
  {
    try
    {
      return lrvx::parseOrderTypeStrict(s);
    }
    catch (const std::invalid_argument&)
    {
      return OrderType::MARKET;
    }
  };""",
        )],
        pytests=[NAMES_PY],
    ),
    Mutation(
        name="ordertype-unknown-to-market-shared-strict",
        why="parseOrderTypeStrict itself answers MARKET for a name it does not know",
        edits=[Edit(
            NAMES_BINDINGS_H,
            """    throw std::invalid_argument(lrvx::unknownOrderTypeMessage(name));
  }
  return static_cast<lrvx::OrderType>(code);""",
            """    return lrvx::OrderType::MARKET;
  }
  return static_cast<lrvx::OrderType>(code);""",
        )],
        pytests=[NAMES_PY],
    ),

    # ---- the table ---------------------------------------------------------
    Mutation(
        name="ordertype-legacy-long-names-accepted",
        why="codes 4 and 5 are named take_profit_market and take_profit_limit instead of "
            "tp_market and tp_limit",
        edits=[Edit(
            NAMES_H,
            TABLE,
            TABLE.replace('"tp_market"', '"take_profit_market"')
                 .replace('"tp_limit"', '"take_profit_limit"'),
        )],
        pytests=[NAMES_PY],
    ),
    Mutation(
        name="ordertype-iceberg-missing-from-table",
        why="the table loses iceberg, so its count drops to 7",
        edits=[Edit(NAMES_H, TABLE, TABLE.replace('    "iceberg",\n', ""))],
        pytests=[NAMES_PY],
    ),
    Mutation(
        name="ordertype-code-from-name-off-by-one",
        why="orderTypeCodeFromName answers the next type's code for every name",
        edits=[Edit(
            NAMES_H,
            "      *out = static_cast<uint8_t>(i);",
            "      *out = static_cast<uint8_t>(i + 1);",
        )],
        pytests=[NAMES_PY],
    ),
    Mutation(
        name="ordertype-valueerror-message-no-accepted-set",
        why="the ValueError names what was rejected but not what would have been accepted",
        edits=[Edit(
            NAMES_H,
            """  return "unknown order type '" + name + "'; expected one of: " + orderTypeNameList();""",
            """  return "unknown order type '" + name + "'";""",
        )],
        pytests=[NAMES_PY],
    ),
    Mutation(
        name="ordertype-name-off-by-one",
        why="lrvx.order_type_name(4) answers tp_limit instead of tp_market",
        edits=[Edit(
            NAMES_BINDINGS_H,
            "        return std::string(lrvx::kOrderTypeNamesLower[code]);",
            "        return std::string(\n"
            "            lrvx::kOrderTypeNamesLower[(code + 1) % lrvx::kOrderTypeNameCount]);",
        )],
        pytests=[NAMES_PY],
    ),
    Mutation(
        name="ordertype-names-tuple-drops-entry",
        why="lrvx.ORDER_TYPE_NAMES is one short, while order_type_name(7) and "
            "order_type_code('iceberg') still work",
        edits=[Edit(
            NAMES_BINDINGS_H,
            """  py::tuple names(lrvx::kOrderTypeNameCount);
  for (std::size_t i = 0; i < lrvx::kOrderTypeNameCount; ++i)""",
            """  py::tuple names(lrvx::kOrderTypeNameCount - 1);
  for (std::size_t i = 0; i < lrvx::kOrderTypeNameCount - 1; ++i)""",
        )],
        pytests=[NAMES_PY],
    ),

    # ---- the trigger of a conditional order sent to VenueExecutor -----------
    Mutation(
        name="venue-executor-trigger-not-set",
        why="a stop or take-profit submitted through VenueExecutor carries a zero trigger and "
            "fires on the first print",
        edits=[Edit(
            BARE_EXECUTOR_BINDINGS_H,
            """              order.triggerPrice =
                  Price::fromDouble(trigger > 0.0 ? trigger : price);""",
            """              (void)trigger;""",
        )],
        pytests=[TRIGGER_PY],
    ),
    Mutation(
        name="venue-executor-trigger-from-limit-price-only",
        why="the explicit trigger argument is ignored, so a tp_limit with a trigger apart from "
            "its limit price arms at the wrong level",
        edits=[Edit(
            BARE_EXECUTOR_BINDINGS_H,
            """              order.triggerPrice =
                  Price::fromDouble(trigger > 0.0 ? trigger : price);""",
            """              order.triggerPrice = Price::fromDouble(price);""",
        )],
        pytests=[TRIGGER_PY],
    ),

    # ---- a fired conditional order in the simulated executor -----------------
    Mutation(
        name="simulated-executor-trigger-rewrites-type-again",
        why="firing overwrites order.type with MARKET or LIMIT, so the events of a fired "
            "take-profit no longer say tp_market or tp_limit",
        edits=[Edit(
            SIMULATED_EXECUTOR_CPP,
            "  enterBook(order, Arrival::TRIGGERED, order.triggerPrice.raw());",
            """  if (order.type == OrderType::STOP_MARKET || order.type == OrderType::TAKE_PROFIT_MARKET ||
      order.type == OrderType::TRAILING_STOP)
  {
    order.type = OrderType::MARKET;
  }
  else if (order.type == OrderType::STOP_LIMIT || order.type == OrderType::TAKE_PROFIT_LIMIT)
  {
    order.type = OrderType::LIMIT;
  }
  enterBook(order, Arrival::TRIGGERED, order.triggerPrice.raw());""",
        )],
        pytests=[NAMES_PY, CONDITIONAL_PY],
    ),
    Mutation(
        name="simulated-executor-fillsasmarket-false-for-tp-market",
        why="a fired take-profit market order walks the fill path of the limit types: with no "
            "limit price a buy never crosses, and no slippage is applied",
        edits=[Edit(
            SIMULATED_EXECUTOR_CPP,
            """         type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TRAILING_STOP;""",
            """         type == OrderType::TRAILING_STOP;""",
        )],
        gtests=[FILL_REALISM_CPP],
    ),
    Mutation(
        name="simulated-executor-fillsaslimit-false-for-tp-limit",
        why="a fired take-profit limit order is not registered with the queue tracker, so its "
            "own level looks empty. Only C++ can put a queue model in front of a strategy, so "
            "the C++ test is the one that notices",
        edits=[Edit(
            SIMULATED_EXECUTOR_CPP,
            """  return type == OrderType::LIMIT || type == OrderType::STOP_LIMIT ||
         type == OrderType::TAKE_PROFIT_LIMIT;""",
            """  return type == OrderType::LIMIT || type == OrderType::STOP_LIMIT;""",
        )],
        gtests=[MARKET_POSITION_CPP],
    ),

    # ---- bundles and the names of signals ------------------------------------
    Mutation(
        name="bundle-translates-tp-market-to-long-name",
        why="the bundle runner hands submit_order the long name of a take-profit, which "
            "submit_order refuses",
        edits=[Edit(
            BUNDLE_PY,
            """            type=order_type, symbol=int(sym),""",
            """            type={"tp_market": "take_profit_market",
                  "tp_limit": "take_profit_limit"}.get(order_type, order_type),
            symbol=int(sym),""",
        )],
        pytests=[BUNDLE_TEST_PY],
    ),
    Mutation(
        name="signal-type-name-tp-market-tp-limit-swapped",
        why="signalTypeName, which names a signal in a captured trace and in the reason for a "
            "refusal, has the two take-profit names swapped",
        edits=[Edit(
            SIGNAL_H,
            """      return "take_profit_market";
    case SignalType::TakeProfitLimit:
      return "take_profit_limit";""",
            """      return "take_profit_limit";
    case SignalType::TakeProfitLimit:
      return "take_profit_market";""",
        )],
        gtests=[NAMES_CPP],
    ),
]


# ── build and test plumbing ──────────────────────────────────────────────


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def replace_once(text: str, old: str, new: str) -> str:
    count = text.count(old)
    if count != 1:
        raise SystemExit(f"mutation anchor found {count} time(s), expected 1:\n  {old!r}")
    return text.replace(old, new)


class BuildFailed(Exception):
    def __init__(self, output: str):
        super().__init__("rebuild failed")
        self.output = output


def rebuild(pytests: list[str], gtests: list[str], expect_cxx: bool) -> None:
    targets = list(gtests)
    if pytests:
        # Builds the module and copies the Python sources next to it.
        targets.append("lrvx_py_sync")
    if expect_cxx:
        for name in [*gtests, *(["_lrvx"] if pytests else [])]:
            for obj in BUILD.glob(f"**/CMakeFiles/{name}.dir/**/*.o"):
                obj.unlink()
    result = subprocess.run(
        [CMAKE, "--build", str(BUILD), "--target", *targets, "-j", BUILD_JOBS],
        capture_output=True, text=True, timeout=BUILD_TIMEOUT, cwd=REPO,
    )
    output = result.stdout + result.stderr
    if result.returncode != 0:
        raise BuildFailed(output)
    if expect_cxx and "Building CXX" not in output:
        raise SystemExit(f"the rebuild compiled nothing, so its result would be stale:\n"
                         f"{output[-2000:]}")


def run(cmd: list[str], env: dict[str, str]) -> tuple[int, str]:
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=TEST_TIMEOUT,
                                cwd=REPO, env=env)
    except subprocess.TimeoutExpired:
        return 124, f"timed out after {TEST_TIMEOUT}s"
    lines = [line for line in (result.stdout or result.stderr).splitlines() if line.strip()]
    return result.returncode, lines[-1].strip() if lines else ""


def run_tests(pytests: list[str], gtests: list[str]) -> bool:
    """True when every test is green."""
    green = True
    env = dict(os.environ, PYTHONPATH=str(BUILD / "python"))
    runs = [(t, [str(BUILD / "tests" / t)]) for t in gtests]
    if pytests:
        runs.append((" ".join(pytests), [PYTHON, "-m", "pytest", "-q", *pytests]))
    for label, cmd in runs:
        code, summary = run(cmd, env)
        print(f"  {label} -> exit {code}   {summary}", flush=True)
        if cmd[0] == PYTHON and code in (2, 3, 4, 5):
            raise SystemExit("pytest could not run the tests, which says nothing about them")
        green = green and code == 0
    return green


def control() -> bool:
    pytests = sorted({t for m in MUTATIONS for t in m.pytests})
    gtests = sorted({t for m in MUTATIONS for t in m.gtests})
    print("\n[control]")
    rebuild(pytests, gtests, expect_cxx=True)
    return run_tests(pytests, gtests)


def run_mutation(m: Mutation) -> str:
    """killed, hole or no-compile."""
    originals = {f: (REPO / f).read_text() for f in m.files()}
    before = {f: sha256(REPO / f) for f in m.files()}
    print(f"\n[{m.name}]\n  {m.why}")
    texts = dict(originals)
    for e in m.edits:
        texts[e.file] = replace_once(texts[e.file], e.old, e.new)
    try:
        for f, text in texts.items():
            (REPO / f).write_text(text)
            print(f"  {f}\n  sha256  before  {before[f]}\n  sha256  mutated {sha256(REPO / f)}")
        try:
            rebuild(m.pytests, m.gtests, expect_cxx=any(not f.endswith(".py") for f in texts))
        except BuildFailed as e:
            print("  DID NOT COMPILE -- not a mutation")
            print("\n".join(e.output.splitlines()[-25:]))
            return "no-compile"
        return "hole" if run_tests(m.pytests, m.gtests) else "killed"
    finally:
        for f, text in originals.items():
            (REPO / f).write_text(text)
            if sha256(REPO / f) != before[f]:
                raise SystemExit(f"restore failed: {f} does not hash back to its original")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--list", action="store_true", help="print the mutations and exit")
    parser.add_argument("--only", action="append", default=[], help="run only these mutations")
    parser.add_argument("--skip-control", action="store_true",
                        help="skip the control runs before and after")
    args = parser.parse_args()

    if args.list:
        for m in MUTATIONS:
            print(f"{m.name:<56} {', '.join(m.files())}")
        return 0

    selected = [m for m in MUTATIONS if not args.only or m.name in args.only]
    if not selected:
        raise SystemExit(f"no mutation matches {args.only}")
    if not (BUILD / "CMakeCache.txt").is_file():
        raise SystemExit(f"{BUILD} is not configured; see the module docstring")

    if not args.skip_control and not control():
        raise SystemExit("the unmutated tree is not green; nothing below would mean anything")

    results = [(m, run_mutation(m)) for m in selected]
    restored = args.skip_control or control()

    print("\nsummary")
    label = {"killed": "RED", "hole": "HOLE", "no-compile": "NOBUILD"}
    for m, verdict in results:
        print(f"  {label[verdict]:<8} {m.name}")
    if not restored:
        print("\nthe tree did not come back green after the run")
    return 0 if restored and all(v == "killed" for _, v in results) else 1


if __name__ == "__main__":
    sys.exit(main())

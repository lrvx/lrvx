"""Unit tests for the framework-agnostic tool functions."""
from __future__ import annotations

import ast
import re
import sys
from pathlib import Path

import pytest

# Make `lrvx_mcp` importable when running pytest from the repo root.
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from lrvx_mcp.tools import capi, errors, events, indicators, strategy


# ── lookup_error_code ─────────────────────────────────────────────────


def test_lookup_error_code_known():
    out = errors.lookup_error_code("E_SYM_001")
    assert "E_SYM_001" in out
    assert "Symbol" in out
    assert "is not registered" in out


def test_lookup_error_code_unknown():
    out = errors.lookup_error_code("E_DOES_NOT_EXIST_999")
    assert "No page" in out or "Unknown" in out or "Invalid" in out


def test_lookup_error_code_invalid_format():
    out = errors.lookup_error_code("not-a-code")
    assert "Invalid" in out


# ── list_capi_functions ───────────────────────────────────────────────


def test_list_capi_functions_default():
    out = capi.list_capi_functions(limit=5)
    assert "C-API functions" in out
    # First 5 listed entries should appear as table rows.
    rows = [l for l in out.splitlines() if l.startswith("| `lrvx_")]
    assert 1 <= len(rows) <= 5


def test_list_capi_functions_with_filter():
    out = capi.list_capi_functions(filter="indicator_ema")
    assert "lrvx_indicator_ema" in out


def test_list_capi_functions_no_match():
    out = capi.list_capi_functions(filter="absolutely_nothing_matches_this")
    # Header still present; no rows.
    rows = [l for l in out.splitlines() if l.startswith("| `lrvx_")]
    assert rows == []


# ── validate_strategy ─────────────────────────────────────────────────


def test_validate_strategy_ok():
    code = (
        "import lrvx\n"
        "class S:\n"
        "    def on_trade(self, ctx, trade):\n"
        "        pass\n"
    )
    out = strategy.validate_strategy(code)
    assert "OK" in out
    assert "on_trade" in out


def test_validate_strategy_missing_hook():
    code = "import lrvx\nx = 1\n"
    out = strategy.validate_strategy(code)
    assert "REVIEW" in out or "WARN" in out


def test_validate_strategy_forbidden_eval():
    code = "import lrvx\ndef on_trade(ctx, t):\n    eval('1+1')\n"
    out = strategy.validate_strategy(code)
    assert "REJECT" in out
    assert "eval" in out


@pytest.mark.parametrize(
    "line",
    [
        're.compile("BTC.*")',
        'df.eval("a + b")',
        "self.position.open()",
    ],
)
def test_validate_strategy_method_with_a_builtin_name(line):
    code = f"import lrvx\ndef on_trade(ctx, t):\n    {line}\n"
    assert "validate_strategy: OK" in strategy.validate_strategy(code)


def test_validate_strategy_imported_name_is_not_the_builtin():
    code = (
        "import lrvx\nfrom re import compile\n"
        "def on_trade(ctx, t):\n    compile('BTC.*')\n"
    )
    assert "validate_strategy: OK" in strategy.validate_strategy(code)


@pytest.mark.parametrize(
    "line",
    [
        "eval('1+1')",
        "builtins.exec('x = 1')",
        "builtins.eval('1+1')",
        "b.exec('x = 1')",
    ],
)
def test_validate_strategy_builtin_is_refused(line):
    code = (
        "import lrvx\nimport builtins\nimport builtins as b\n"
        f"def on_trade(ctx, t):\n    {line}\n"
    )
    out = strategy.validate_strategy(code)
    assert "validate_strategy: REJECT" in out
    assert "DENY at line 5" in out


def _stub_callbacks():
    """The `on_*` methods of `class Strategy` in the binding stubs."""
    pyi = Path(__file__).resolve().parents[2] / "python/lrvx/_lrvx/__init__.pyi"
    cls = next(
        n for n in ast.parse(pyi.read_text()).body
        if isinstance(n, ast.ClassDef) and n.name == "Strategy"
    )
    return sorted(
        {f.name for f in cls.body
         if isinstance(f, ast.FunctionDef) and f.name.startswith("on_")}
    )


@pytest.mark.parametrize("hook", _stub_callbacks())
def test_validate_strategy_knows_every_callback(hook):
    code = f"import lrvx\nclass S(lrvx.Strategy):\n    def {hook}(self, *a):\n        pass\n"
    out = strategy.validate_strategy(code)
    assert "validate_strategy: OK" in out
    assert f"hooks defined: {hook}" in out


def test_validate_strategy_misspelled_callback():
    code = (
        "import lrvx\nclass S(lrvx.Strategy):\n"
        "    def on_trades(self, ctx, trade):\n        pass\n"
        "    def on_start(self):\n        pass\n"
    )
    out = strategy.validate_strategy(code)
    assert "validate_strategy: REVIEW" in out
    assert "`on_trades`" in out
    assert "Did you mean `on_trade`?" in out


def test_validate_strategy_callbacks_without_stubs(monkeypatch):
    """Without the binding, the bundled manifest names the callbacks."""
    monkeypatch.setattr(indicators, "_find_pyi", lambda: None)
    assert sorted(strategy._strategy_hooks()) == _stub_callbacks()


def test_validate_strategy_syntax_error():
    out = strategy.validate_strategy("def on_trade(\n")
    assert "SyntaxError" in out


# ── explain_event ─────────────────────────────────────────────────────


def test_explain_event_by_type_name():
    out = events.explain_event(type_name="LrvxTradeData")
    assert "LrvxTradeData" in out
    assert "price_raw" in out
    assert "is_buy" in out


def test_explain_event_unknown_type():
    out = events.explain_event(type_name="NotAStruct")
    assert "Unknown" in out


def test_explain_event_dict_shape_match():
    # Keys uniquely identify LrvxBarData
    e = {"open_raw": 0, "high_raw": 0, "low_raw": 0, "close_raw": 0,
         "bar_type": 0, "bar_type_param": 60_000_000_000}
    out = events.explain_event(event=e)
    assert "LrvxBarData" in out


def test_explain_event_no_args():
    out = events.explain_event()
    assert "Pass either" in out


# ── list_indicators ───────────────────────────────────────────────────


def test_list_indicators():
    out = indicators.list_indicators()
    # When the .pyi is present in the repo we should at least see one
    # known indicator like SMA or EMA.
    assert "indicators" in out.lower()
    if "Could not locate" not in out:
        assert "SMA" in out or "EMA" in out


def test_list_indicators_filter():
    out = indicators.list_indicators(filter="ema")
    if "Could not locate" not in out:
        # filter='ema' should keep EMA, drop SMA
        assert "EMA" in out


def _listed_batch_functions(out: str) -> set[str]:
    """The names in the "Batch fn" column."""
    return set(re.findall(r"\| `(\w+)` \| \w+ \|$", out, re.M))


def test_list_indicators_matches_the_module():
    lrvx = pytest.importorskip("lrvx")
    # Every indicator function of the module is bound in this header, next to
    # a few functions that are not indicators.
    header = Path(__file__).resolve().parents[2] / "python" / "indicator_bindings.h"
    bound = set(re.findall(r'\bm\.def\(\s*"(\w+)"', header.read_text(encoding="utf-8")))
    bound -= {"bar_returns", "list_indicators", "profit_factor", "trade_pnl", "win_rate"}

    assert _listed_batch_functions(indicators.list_indicators()) == bound
    assert {name for name in bound if not callable(getattr(lrvx, name, None))} == set()


@pytest.mark.parametrize("filter, function", [
    ("adx", "adx"),
    ("obv", "obv"),
    ("vwap", "vwap"),
    ("zscore", "rolling_zscore"),
    ("ParkinsonVol", "parkinson_vol"),
    ("Correlation", "rolling_correlation"),
])
def test_list_indicators_finds_the_batch_function(filter, function):
    out = indicators.list_indicators(filter=filter)
    assert function in _listed_batch_functions(out)

"""Unit tests for the framework-agnostic tool functions."""
from __future__ import annotations

import ast
import re
import sys
import types
from pathlib import Path

import pytest

# Make `lrvx_mcp` importable when running pytest from the repo root.
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from lrvx_mcp.tools import errors, events, indicators, strategy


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
    """Without the binding, the bundled symbols name the callbacks."""
    monkeypatch.setattr(indicators, "_find_pyi", lambda: None)
    assert sorted(strategy._strategy_hooks()) == _stub_callbacks()


def test_validate_strategy_syntax_error():
    out = strategy.validate_strategy("def on_trade(\n")
    assert "SyntaxError" in out


# ── explain_event ─────────────────────────────────────────────────────


def test_explain_event_by_type_name():
    out = events.explain_event(type_name="TradeData")
    assert out.splitlines()[0] == "# TradeData"
    assert "| `price` | `float` | price | Trade price. |" in out
    assert "is_buy" in out


def test_explain_event_unknown_type():
    out = events.explain_event(type_name="NotAClass")
    assert "Unknown" in out
    assert "BarData, OrderEventData, Signal, SymbolContext, TradeData" in out


@pytest.mark.parametrize("event, name", [
    ({"symbol": 1, "price": 100.0, "quantity": 2.0}, "TradeData"),
    ({"symbol": 1, "open": 1.0, "high": 2.0, "low": 1.0, "close": 2.0, "volume": 5.0}, "BarData"),
    ({"symbol": "BTCUSDT", "position": 1.0, "best_bid": 99.0}, "SymbolContext"),
    ({"order_id": 1, "status": "FILLED", "symbol_id": 1}, "OrderEventData"),
    ({"order_id": 1, "symbol": 1, "side": "buy", "price": 1.0}, "Signal"),
])
def test_explain_event_matches_a_dict(event, name):
    out = events.explain_event(event=event)
    assert out.splitlines()[0] == f"# {name}"
    assert "It does not have" not in out


def test_explain_event_lists_every_class_that_fits():
    out = events.explain_event(event={"symbol": 1, "price": 100.0})
    assert out.splitlines()[0] == "# TradeData"
    assert "is a guess" in out
    assert "These classes fit too, but have more fields that the event lacks: Signal." in out


def test_explain_event_says_when_classes_fit_equally_well(monkeypatch):
    twin = {"python": [{"name": "symbol", "kind": "property", "parent": name, "type": "int"}
                       for name in ("TradeData", "BarData")]}
    monkeypatch.setattr(events._data, "load_symbols", lambda: twin)
    out = events.explain_event(event={"symbol": 1})
    assert "These classes fit equally well: BarData." in out


def test_explain_event_names_the_fields_the_class_does_not_have():
    out = events.explain_event(event={"symbol": 1, "price": 1.0, "is_buy": True, "venue": "x"})
    assert out.splitlines()[0] == "# TradeData"
    assert "It does not have these fields of the event: `venue`." in out


def test_explain_event_without_a_match():
    out = events.explain_event(event={"venue": "x"})
    assert "Could not match" in out


def test_explain_event_describes_every_field_of_the_stubs():
    classes = events._class_fields()
    assert set(classes) == set(events._DESCRIPTIONS)
    for name, described in events._DESCRIPTIONS.items():
        assert sorted(classes[name]) == sorted(row[0] for row in described), name
        assert all(classes[name].values()), name
        assert all(units and text for _, units, text in described), name


@pytest.mark.parametrize("name, field, header, table", [
    ("Signal", "order_type", "order_type_names.hpp", "kSignalTypeNames"),
    ("OrderEventData", "order_type", "order_type_names.hpp", "kOrderTypeNamesLower"),
    ("OrderEventData", "status", "order_status_names.hpp", "kOrderEventStatusNames"),
])
def test_explain_event_lists_every_name_of_the_table(name, field, header, table):
    """The strings a field takes come from a table of the C++ sources."""
    source = (Path(__file__).resolve().parents[2] / "include/lrvx/capi" / header).read_text()
    body = source.split(f"{table}[] = {{", 1)[1].split("}", 1)[0]
    text = next(row[2] for row in events._DESCRIPTIONS[name] if row[0] == field)
    assert text == ", ".join(re.findall(r'"(\w+)"', body)) + "."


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


def _indicator_rows(filter: str | None = None) -> list[tuple[str, str]]:
    """The class and the batch function of every row, "—" where there is none."""
    rows = [r.split("|") for r in indicators.list_indicators(filter).splitlines()
            if r.startswith("| `") or r.startswith("| —")]
    # A constructor can hold a "|" of its own, so the last cells count from the end.
    return [(r[1].strip(" `"), r[-3].strip(" `")) for r in rows]


@pytest.mark.parametrize("filter,row", [
    ("adx", ("—", "adx")),
    ("OBV", ("—", "obv")),
    ("vwap", ("—", "vwap")),
    ("zscore", ("RollingZScore", "rolling_zscore")),
    ("rolling_zscore", ("RollingZScore", "rolling_zscore")),
    ("RollingZScore", ("RollingZScore", "rolling_zscore")),
])
def test_list_indicators_finds_batch_functions(filter: str, row: tuple[str, str]):
    assert _indicator_rows(filter) == [row]


def test_list_indicators_pairs_correlation_with_its_rolling_function():
    # lrvx.correlation is the single-number coefficient, not an indicator.
    assert ("Correlation", "rolling_correlation") in _indicator_rows()
    assert "correlation" not in [batch for _, batch in _indicator_rows()]


# Module functions that take arrays and are not indicators. A new function has
# to be in this set or in the list.
_NOT_INDICATORS = {
    "aggregate_heikin_ashi_bars", "aggregate_range_bars", "aggregate_renko_bars",
    "aggregate_tick_bars", "aggregate_time_bars", "aggregate_volume_bars",
    "bar_returns", "bootstrap_ci", "correlation", "deflated_sharpe",
    "grid_neighborhood", "pbo_cscv", "permutation_test", "prices_to_double",
    "profit_factor", "quantities_to_double", "trade_pnl", "volumes_to_double",
    "whites_reality_check", "win_rate",
}


def test_list_indicators_matches_the_module():
    lrvx = pytest.importorskip("lrvx")
    takes_arrays = {
        name for name, obj in vars(lrvx).items()
        if isinstance(obj, types.BuiltinFunctionType)
        and re.search(r"numpy\.typing\.ArrayLike|numpy\.ndarray", (obj.__doc__ or "").partition("->")[0])
    }
    rows = _indicator_rows()
    listed = [batch for _, batch in rows if batch != "—"]
    assert len(listed) == len(set(listed))
    assert set(listed) == takes_arrays - _NOT_INDICATORS
    assert {cls for cls, _ in rows if cls != "—"} == set(lrvx.list_indicators())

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


@pytest.mark.parametrize("event, struct", [
    ({"symbol": 1, "price": 100.0, "quantity": 2.0}, "LrvxTradeData"),
    ({"symbol": 1, "open": 1.0, "high": 2.0, "low": 1.0, "close": 2.0, "volume": 5.0}, "LrvxBarData"),
    ({"symbol": 1, "bid_price": 99.0, "ask_price": 101.0}, "LrvxBookData"),
    ({"order_id": 1, "status": 3, "symbol": 1}, "LrvxOrderEventData"),
    ({"orderId": 1, "symbolId": 1, "fillQty": 1.0, "fillRole": "maker"}, "LrvxOrderEventData"),
    ({"symbol": 1, "qty": 2.0, "isBuy": True, "timestampNs": 5}, "LrvxTradeData"),
])
def test_explain_event_knows_python_and_node_names(event, struct):
    out = events.explain_event(event=event)
    assert out.splitlines()[0] == f"# {struct}"
    assert "It does not have" not in out


def test_explain_event_lists_every_struct_that_fits():
    out = events.explain_event(event={"symbol": 1, "price": 100.0})
    assert out.splitlines()[0] == "# LrvxTradeData"
    assert "is a guess" in out
    assert "These structs fit too, but have more fields that the event lacks: LrvxSignal." in out


def test_explain_event_says_when_structs_fit_equally_well(monkeypatch):
    twin = {"structs": [{"name": name, "fields": [{"name": "symbol", "type": "uint32_t"}]}
                        for name in ("LrvxTradeData", "LrvxBookData")]}
    monkeypatch.setattr(events._data, "load_ir_snapshot", lambda: twin)
    out = events.explain_event(event={"symbol": 1})
    assert "These structs fit equally well: LrvxBookData." in out


def test_explain_event_names_the_fields_the_struct_does_not_have():
    out = events.explain_event(event={"symbol": 1, "price": 1.0, "is_buy": True, "venue": "x"})
    assert out.splitlines()[0] == "# LrvxTradeData"
    assert "It does not have these fields of the event: `venue`." in out


def test_explain_event_maps_binding_names_to_the_c_fields():
    out = events.explain_event(event={"symbol": 1, "price": 1.0, "qty": 2.0, "is_buy": True})
    assert out.splitlines()[0] == "# LrvxTradeData"
    assert "`qty` is `quantity_raw`" in out
    out = events.explain_event(event={"position": 1.0, "best_bid": 99.0, "unrealized_pnl": 5.0})
    assert out.splitlines()[0] == "# LrvxSymbolContext"
    assert "`best_bid` is in `book`" in out
    assert "`unrealized_pnl` is computed by the binding" in out
    out = events.explain_event(event={"symbol": 1, "price_raw": 1, "quantity_raw": 1, "is_buy": 1})
    assert "Python and Node use other names" not in out


def test_explain_event_describes_every_field_of_the_snapshot():
    structs = events._struct_fields()
    for struct, described in events._DESCRIPTIONS.items():
        assert sorted(name for name, _ in structs[struct]) == sorted(row[0] for row in described), struct
        assert all(units and text for _, units, text in described), struct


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

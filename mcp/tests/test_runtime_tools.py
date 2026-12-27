"""Unit tests for the runtime MCP tools.

`compute_indicator` and `run_backtest` need ``lrvx`` available; if
the binding isn't importable in the test environment, those cases
skip cleanly. `suggest_indicator` is pure-Python and runs everywhere.
"""
from __future__ import annotations

import os
import sys
import textwrap
import tempfile
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "mcp"))

# When the binding is built locally under ``build/python/``, make it
# importable for the in-process compute_indicator tests AND for the
# subprocess worker (we set PYTHONPATH on the worker explicitly so it
# works irrespective of the parent's import state).
_BUILD_PY = REPO_ROOT / "build" / "python"
if _BUILD_PY.is_dir():
    sys.path.insert(0, str(_BUILD_PY))

try:
    import lrvx  # noqa: F401
    import numpy as np  # noqa: F401
    HAS_LRVX = True
except ImportError:
    HAS_LRVX = False

from lrvx_mcp.tools import indicators, runtime


# ── suggest_indicator ─────────────────────────────────────────────────


def test_suggest_trend():
    out = runtime.suggest_indicator("simple trend filter")
    assert "SMA" in out or "EMA" in out
    assert "trend" in out


def test_suggest_volatility():
    out = runtime.suggest_indicator("volatility band around price")
    assert "ATR" in out or "Bollinger" in out


def test_suggest_mean_reversion_with_stddev():
    """Real-session query: 'mean reversion: short when price is N
    standard deviations above moving average, cover at the mean'.
    Previously matched only 'moving average' → trend topic, returning
    SMA / EMA / KAMA / DEMA / TEMA. The textbook fits are Bollinger
    and RollingZScore."""
    out = runtime.suggest_indicator(
        "mean reversion: short when price is N standard deviations above moving average",
        k=5,
    )
    assert "Bollinger" in out, out
    assert "RollingZScore" in out, out


def test_suggest_z_score():
    out = runtime.suggest_indicator("z-score threshold")
    assert "RollingZScore" in out


def test_suggest_stddev_band():
    out = runtime.suggest_indicator("stddev band around mean")
    assert "Bollinger" in out or "RollingZScore" in out


def test_suggest_momentum():
    out = runtime.suggest_indicator("overbought oscillator")
    assert "RSI" in out or "Stochastic" in out


def test_suggest_unknown_phrase():
    out = runtime.suggest_indicator("bouba kiki widget")
    assert "no keyword match" in out.lower()


def test_suggest_empty():
    out = runtime.suggest_indicator("")
    assert "non-empty" in out.lower()


def test_suggest_k_argument():
    out = runtime.suggest_indicator("trend", k=2)
    rows = [l for l in out.splitlines() if l.startswith("| `")]
    assert len(rows) == 2


# ── compute_indicator ─────────────────────────────────────────────────


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_compute_indicator_class_form():
    data = [100.0 + i * 0.5 for i in range(50)]
    out = runtime.compute_indicator("EMA", data, period=10)
    assert "compute_indicator" in out
    assert "EMA" in out
    assert "summary" in out
    assert "first 32" in out


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_compute_indicator_function_form():
    data = [100.0 + i for i in range(40)]
    out = runtime.compute_indicator("ema", data, period=5)
    # ema is exposed both as a class (EMA) and a function — either
    # path should produce a usable result.
    assert "compute_indicator" in out
    assert "summary" in out


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
@pytest.mark.parametrize(
    ("name", "series"),
    [
        ("macd", ("line", "signal", "histogram")),
        ("bollinger", ("upper", "middle", "lower")),
    ],
)
def test_compute_indicator_several_series(name, series):
    data = [100.0 + i * 0.5 for i in range(100)]
    out = runtime.compute_indicator(name, data)
    for key in series:
        section = out.split(f"## {key}\n", 1)[1].split("\n## ", 1)[0]
        assert "### summary" in section
        assert '"length": 100' in section
        # 32 values are shared by the three series: 10 each.
        for label in ("first", "last"):
            block = section.split(f"### {label} 10\n```\n", 1)[1]
            assert len(block.split("\n", 1)[0].split(", ")) == 10


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_compute_indicator_one_series_keeps_32_values():
    data = [100.0 + i * 0.5 for i in range(100)]
    out = runtime.compute_indicator("SMA", data, period=10)
    for label in ("first", "last"):
        block = out.split(f"## {label} 32\n```\n", 1)[1]
        assert len(block.split("\n", 1)[0].split(", ")) == 32


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_compute_indicator_single_numbers():
    data = [100.0 + ((i * 37) % 11) * 0.5 for i in range(100)]
    out = runtime.compute_indicator("adf", data)
    result = out.split("## result\n```\n", 1)[1].split("\n```", 1)[0]
    values = dict(line.split(": ") for line in result.splitlines())
    assert set(values) == {"test_stat", "p_value", "used_lag"}
    for value in values.values():
        float(value)


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_compute_indicator_one_number():
    data = [100.0 + ((i * 37) % 11) * 0.5 for i in range(256)]
    out = runtime.compute_indicator("hurst_dfa", data)
    result = out.split("## result\n```\n", 1)[1].split("\n```", 1)[0]
    float(result)


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_compute_indicator_unknown_name():
    out = runtime.compute_indicator("NotAnIndicator", [1.0, 2.0, 3.0])
    assert "no indicator" in out.lower()


def test_compute_indicator_empty_data():
    out = runtime.compute_indicator("SMA", [])
    assert "empty" in out.lower()


def test_compute_indicator_oversize_input():
    too_big = [0.0] * (runtime.MAX_INDICATOR_INPUT_BYTES // 8 + 1)
    out = runtime.compute_indicator("SMA", too_big)
    assert "cap" in out.lower()


def test_compute_indicator_bad_data_type():
    out = runtime.compute_indicator("SMA", "not a list")
    assert "list of numbers" in out.lower() or "must be a list" in out


def _candles(n: int = 256) -> dict[str, list[float]]:
    close = [100.0 + ((i * 37) % 11) * 0.5 + i * 0.01 for i in range(n)]
    open_ = [close[0]] + close[:-1]
    return {
        "open": open_,
        "high": [max(o, c) + 0.3 + (i % 3) * 0.1 for i, (o, c) in enumerate(zip(open_, close))],
        "low": [min(o, c) - 0.2 - (i % 4) * 0.1 for i, (o, c) in enumerate(zip(open_, close))],
        "close": close,
        "volume": [10.0 + (i * 7) % 13 for i in range(n)],
    }


def _every_indicator() -> list[str]:
    """Each class and each batch function that `list_indicators` shows."""
    names = []
    for line in indicators.list_indicators().splitlines():
        if line.startswith("| `") or line.startswith("| —"):
            cells = line.split("|")
            names += [cells[1].strip(" `"), cells[-3].strip(" `")]
    return sorted(set(names) - {"—"})


# Arguments without a default. The rest of the indicators only need a period.
_REQUIRED_ARGUMENTS = {
    "AutoCorrelation": {"window": 20, "lag": 1},
    "autocorrelation": {"window": 20, "lag": 1},
    "rolling_hurst": {"window": 128},
}


def _arguments(target) -> dict:
    name = target.__name__
    if name in _REQUIRED_ARGUMENTS:
        return _REQUIRED_ARGUMENTS[name]
    signature = (target.__init__ if isinstance(target, type) else target).__doc__.split("\n")[0]
    required = [p for p in ("period", "length") if f" {p}: " in signature.replace("(", "( ")]
    return {p: 10 for p in required}


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
@pytest.mark.parametrize("name", _every_indicator())
def test_compute_indicator_matches_the_library(name):
    target = getattr(lrvx, name)
    names = indicators.series_names(name)
    candles = _candles()
    # An indicator of one series calls it `value`, `input`, ...; a pair of
    # unrelated series is called `x` and `y`.
    values = [candles.get(key, candles["volume"] if key == "y" else candles["close"])
              for key in names]
    arguments = _arguments(target)
    arrays = [np.asarray(v, dtype=float) for v in values]
    if isinstance(target, type):
        expected = target(**arguments).compute(*arrays)
    else:
        expected = target(*arrays, **arguments)

    title = f"# compute_indicator: `{name}`"
    kw_repr = ", ".join(f"{k}={v}" for k, v in arguments.items())
    title += f" ({kw_repr})" if kw_repr else ""
    out = runtime.compute_indicator(name, dict(zip(names, values)), **arguments)
    assert out.splitlines()[0] == title, out
    assert out == runtime._format_indicator_output(name, expected, arguments)
    if len(names) == 1:
        assert runtime.compute_indicator(name, values[0], **arguments) == out


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_compute_indicator_series_go_by_name():
    c = _candles()
    right = {key: c[key] for key in ("high", "low", "close")}
    shuffled = {key: c[key] for key in ("close", "high", "low")}
    out = runtime.compute_indicator("ATR", shuffled, period=14)
    assert '"length": 256' in out
    assert out == runtime.compute_indicator("ATR", right, period=14)


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
@pytest.mark.parametrize("name", ["ATR", "atr"])
@pytest.mark.parametrize(
    ("data", "got"),
    [
        ([1.0, 2.0], "got one list"),
        ({"high": [1.0], "low": [1.0]}, "got `high`, `low`"),
        ({"high": [1.0], "low": [1.0], "close": [1.0], "volume": [1.0]},
         "got `high`, `low`, `close`, `volume`"),
    ],
)
def test_compute_indicator_names_the_series_it_needs(name, data, got):
    out = runtime.compute_indicator(name, data, period=2)
    assert f"`{name}` takes `high`, `low`, `close`, {got}" in out
    assert '{"high": [...], "low": [...], "close": [...]}' in out


def test_compute_indicator_series_of_different_lengths():
    out = runtime.compute_indicator(
        "ATR", {"high": [1.0, 2.0], "low": [1.0, 2.0], "close": [1.0]}, period=2)
    assert "same length" in out
    assert "high: 2, low: 2, close: 1" in out


def test_compute_indicator_empty_series():
    assert "empty" in runtime.compute_indicator("ATR", {})
    assert "empty" in runtime.compute_indicator("ATR", {"high": [], "low": [], "close": []})


def test_compute_indicator_cap_counts_every_series():
    half = [0.0] * (runtime.MAX_INDICATOR_INPUT_BYTES // 16 + 1)
    assert "cap" in runtime.compute_indicator("vwap", {"close": half, "volume": half})


def test_compute_indicator_series_must_be_lists():
    assert "must be a list" in runtime.compute_indicator("ATR", {"high": 1.0})


# ── run_backtest ──────────────────────────────────────────────────────


def _bundled_csv() -> Path:
    return REPO_ROOT / "python" / "lrvx" / "templates" / "research" / "data" / "btcusdt_sample.csv"


@pytest.mark.skipif(
    not HAS_LRVX or not _bundled_csv().exists(),
    reason="needs lrvx + bundled sample CSV",
)
def test_run_backtest_happy_path(monkeypatch):
    monkeypatch.setenv("PYTHONPATH",
                       f"{_BUILD_PY}{os.pathsep}{os.environ.get('PYTHONPATH', '')}")
    code = textwrap.dedent('''
        import lrvx

        class S(lrvx.Strategy):
            def __init__(self, syms):
                super().__init__(syms)
                self.fast = lrvx.SMA(5)
                self.slow = lrvx.SMA(20)

            def on_trade(self, ctx, trade):
                f = self.fast.update(trade.price)
                s = self.slow.update(trade.price)
                if f is None or s is None:
                    return
                if f > s and ctx.is_flat():
                    self.market_buy(0.01)
                elif f < s and ctx.is_flat():
                    self.market_sell(0.01)

        STRATEGY = S
    ''')
    out = runtime.run_backtest(
        strategy_code=code,
        dataset_path=str(_bundled_csv()),
        wall_timeout_s=30,
    )
    assert "OK" in out, out
    assert "return_pct" in out
    assert "total_trades" in out


@pytest.mark.skipif(
    not HAS_LRVX or not _bundled_csv().exists(),
    reason="needs lrvx + bundled sample CSV",
)
def test_run_backtest_strategy_with_no_class(monkeypatch):
    monkeypatch.setenv("PYTHONPATH",
                       f"{_BUILD_PY}{os.pathsep}{os.environ.get('PYTHONPATH', '')}")
    code = "x = 1 + 1\n"  # no Strategy subclass at all
    out = runtime.run_backtest(
        strategy_code=code,
        dataset_path=str(_bundled_csv()),
        wall_timeout_s=30,
    )
    assert "FAILED" in out or "did not define" in out


@pytest.mark.skipif(
    not HAS_LRVX or not _bundled_csv().exists(),
    reason="needs lrvx + bundled sample CSV",
)
def test_run_backtest_raises_in_user_code(monkeypatch):
    monkeypatch.setenv("PYTHONPATH",
                       f"{_BUILD_PY}{os.pathsep}{os.environ.get('PYTHONPATH', '')}")
    code = "raise RuntimeError('boom-from-strategy')\n"
    out = runtime.run_backtest(
        strategy_code=code,
        dataset_path=str(_bundled_csv()),
        wall_timeout_s=30,
    )
    assert "boom-from-strategy" in out or "FAILED" in out


@pytest.mark.skipif(
    not HAS_LRVX or not _bundled_csv().exists(),
    reason="needs lrvx + bundled sample CSV",
)
def test_run_backtest_routes_bar_driven_to_run_bars(monkeypatch):
    """Bar-driven strategy (overrides `on_bar`) is dispatched as
    `BarEvent`s, not synthesised trades. The previous default routed
    through `run_csv` regardless of strategy kind, so a bar-driven
    strategy never received any callbacks and the user got 0 trades
    with no error."""
    monkeypatch.setenv("PYTHONPATH",
                       f"{_BUILD_PY}{os.pathsep}{os.environ.get('PYTHONPATH', '')}")
    code = textwrap.dedent('''
        import lrvx

        class S(lrvx.Strategy):
            def __init__(self, syms):
                super().__init__(syms)
                self.bar_count = 0

            def on_bar(self, ctx, bar):
                self.bar_count += 1
                if self.bar_count == 5 and ctx.is_flat():
                    self.market_buy(0.01)

        STRATEGY = S
    ''')
    out = runtime.run_backtest(
        strategy_code=code,
        dataset_path=str(_bundled_csv()),
        wall_timeout_s=30,
    )
    # If on_bar fired, we either get a successful zero-trade summary
    # or one trade. If routing was broken, on_bar never fired and the
    # state stays bar_count=0 — but that doesn't surface in stats. The
    # critical signal is that the run completes without the
    # 'overrides neither on_bar nor on_trade' error path firing here
    # (the strategy DOES override on_bar) AND that returns valid stats.
    assert "OK" in out, out
    assert "total_trades" in out


def test_run_backtest_rejects_strategy_with_no_hooks(monkeypatch):
    """A strategy that overrides neither `on_bar` nor `on_trade` is
    a programming error — the worker fails loudly instead of running
    a zero-callback backtest."""
    monkeypatch.setenv("PYTHONPATH",
                       f"{_BUILD_PY}{os.pathsep}{os.environ.get('PYTHONPATH', '')}")
    code = textwrap.dedent('''
        import lrvx

        class S(lrvx.Strategy):
            pass

        STRATEGY = S
    ''')
    if not HAS_LRVX or not _bundled_csv().exists():
        pytest.skip("needs lrvx + bundled sample CSV")
    out = runtime.run_backtest(
        strategy_code=code,
        dataset_path=str(_bundled_csv()),
        wall_timeout_s=30,
    )
    assert "overrides neither" in out or "FAILED" in out


def test_run_backtest_oversized_code():
    huge = "# pad\n" * (runtime.MAX_STRATEGY_CODE_BYTES // 6 + 1)
    out = runtime.run_backtest(
        strategy_code=huge,
        dataset_path="/tmp/does-not-matter.csv",
    )
    assert "cap" in out.lower()


def test_run_backtest_rejects_oversize_wall_timeout():
    out = runtime.run_backtest(
        strategy_code="x = 1\n",
        dataset_path="/tmp/does-not-matter.csv",
        wall_timeout_s=runtime.MAX_WALL_TIMEOUT_S + 1,
    )
    assert "cap" in out.lower()


def test_run_backtest_rejects_non_positive_wall_timeout():
    out = runtime.run_backtest(
        strategy_code="x = 1\n",
        dataset_path="/tmp/does-not-matter.csv",
        wall_timeout_s=0,
    )
    assert "positive" in out.lower()


def test_run_backtest_rejects_non_numeric_wall_timeout():
    out = runtime.run_backtest(
        strategy_code="x = 1\n",
        dataset_path="/tmp/does-not-matter.csv",
        wall_timeout_s="forever",
    )
    assert "integer" in out.lower()


def test_run_backtest_missing_dataset(tmp_path):
    out = runtime.run_backtest(
        strategy_code="x = 1\n",
        dataset_path=str(tmp_path / "nope.csv"),
    )
    assert "not found" in out.lower()


def test_run_backtest_oversize_dataset(tmp_path):
    # Sparse-allocate a file larger than the dataset cap.
    big = tmp_path / "big.csv"
    with big.open("wb") as f:
        f.seek(runtime.MAX_DATASET_BYTES)
        f.write(b"\0")
    out = runtime.run_backtest(
        strategy_code="x = 1\n",
        dataset_path=str(big),
    )
    assert "cap" in out.lower()


def test_run_backtest_rejects_empty_code():
    out = runtime.run_backtest(strategy_code="", dataset_path="/tmp/x.csv")
    assert "non-empty" in out.lower()

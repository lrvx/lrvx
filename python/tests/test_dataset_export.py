"""python/tests/test_dataset_export.py — point-in-time dataset export contract.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_dataset_export.py

Two contracts under test:
  1. Point-in-time: row t of the dataset depends only on bars 0..t —
     recomputing on a truncated input yields identical rows (no lookahead).
  2. Online/offline parity: the batch column equals the streaming update()
     path value for value, because it IS the same code.
"""

import os
import sys
import tempfile

build_dir = os.path.join(os.path.dirname(__file__), '..', '..', 'build', 'python')
sys.path.insert(0, os.path.abspath(build_dir))
# Do NOT also add the `python/` source tree to sys.path here. `lrvx`
# is a regular (non-namespace) package, so once import machinery commits
# to a `lrvx` found under the source tree, it never falls back to the
# one under build_dir for submodules -- and `python/lrvx/_lrvx/`
# in the source tree holds only `.pyi` stubs, no compiled extension. The
# previous second `insert(0, ...)` put the source tree ahead of
# build_dir (each insert(0, ...) wins over the last), so `lrvx`
# resolved to the source tree and `lrvx._lrvx` resolved to that
# stub-only namespace package instead of the real `_lrvx*.so` sitting
# right next to it in build_dir -- every attribute lookup on `_core`
# then failed with AttributeError. build_dir alone is already a
# complete copy of the package (CMake copies every `lrvx/*.py` file
# there alongside the compiled extension), so it is sufficient on its
# own.

import numpy as np

import lrvx
from lrvx.dataset import build_dataset, _register_feature

try:  # pragma: no cover - environment guard
    import pytest
except ImportError:  # running as a plain script
    pytest = None

# The dataset builder needs the indicator-graph binding. Skip (do not error)
# when the built module predates it, so a stale local build stays green while
# a fresh CI build runs the real assertions below.
from lrvx import _lrvx as _core
_HAS_GRAPH = hasattr(_core, "IndicatorGraph")
if pytest is not None:
    pytestmark = pytest.mark.skipif(
        not _HAS_GRAPH, reason="built lrvx has no IndicatorGraph (rebuild the binding)")

_passed = 0
_failed = 0


def check(condition, msg):
    global _passed, _failed
    if condition:
        print(f"  ok  {msg}")
        _passed += 1
    else:
        print(f"  FAIL  {msg}")
        _failed += 1
    # A real assertion so `pytest` actually fails on regression -- previously
    # this only counted and the counter was inspected only under __main__, so
    # the point-in-time / no-lookahead tests always passed under the CI runner.
    assert condition, msg


def synthetic_bars(n=300, seed=7):
    rng = np.random.default_rng(seed)
    close = 100.0 + np.cumsum(rng.normal(0, 0.5, n))
    high = close + rng.uniform(0.0, 0.4, n)
    low = close - rng.uniform(0.0, 0.4, n)
    volume = rng.uniform(1.0, 10.0, n)
    ts = np.arange(n, dtype=np.int64) * 60_000_000_000
    return {"ts_ns": ts, "close": close, "high": high, "low": low, "volume": volume}


def test_basic_shape():
    bars = synthetic_bars()
    ds = build_dataset(bars=bars, features=["sma_20", "rsi_14"])
    check(ds["X"].shape[1] == 2, "two feature columns")
    check(len(ds["ts_ns"]) == len(ds["X"]), "timestamps aligned with X")
    check(not np.isnan(ds["X"]).any(), "warmup rows dropped")
    check(ds["feature_names"] == ["sma_20", "rsi_14"], "feature names preserved")


def test_point_in_time_no_lookahead():
    bars = synthetic_bars()
    full = build_dataset(bars=bars, features=["sma_20"], drop_warmup=False)

    cut = 200
    truncated_bars = {k: v[:cut] for k, v in bars.items()}
    trunc = build_dataset(bars=truncated_bars, features=["sma_20"], drop_warmup=False)

    same = np.allclose(
        full["X"][:cut], trunc["X"], equal_nan=True
    )
    check(same, "rows 0..cut identical on truncated input (no lookahead)")


def test_online_offline_parity():
    bars = synthetic_bars()
    ds = build_dataset(bars=bars, features=["sma_20"], drop_warmup=False)

    # Stream the same bars through the same graph type, step by step.
    g = lrvx.IndicatorGraph()
    _register_feature(g, 0, "sma_20")
    streamed = []
    for i in range(len(bars["close"])):
        g.step(0, bars["close"][i], bars["high"][i], bars["low"][i], bars["volume"][i])
        streamed.append(g.current(0, "sma_20"))
    streamed = np.array(streamed)

    same = np.allclose(ds["X"][:, 0], streamed, equal_nan=True)
    check(same, "batch dataset column == streaming path value for value")


def test_labels_are_forward_returns():
    bars = synthetic_bars()
    h = 5
    ds = build_dataset(
        bars=bars, features=["sma_20"], label_horizon_bars=h, drop_warmup=False
    )
    close = bars["close"]
    expected = np.log(close[h:] / close[:-h])
    check(len(ds["y"]) == len(ds["X"]), "labels aligned with X")
    check(np.allclose(ds["y"], expected), "y[t] = log(close[t+h]/close[t])")
    check(len(ds["X"]) == len(close) - h, "last h rows dropped")


def test_input_validation():
    bars = synthetic_bars(50)
    try:
        build_dataset(bars=bars, features=[])
        check(False, "empty features rejected")
    except ValueError:
        check(True, "empty features rejected")
    try:
        build_dataset(features=["sma_20"])
        check(False, "missing source rejected")
    except ValueError:
        check(True, "missing source rejected")
    try:
        build_dataset(bars=bars, features=["sma_20"], label_horizon_bars=100)
        check(False, "oversized horizon rejected")
    except ValueError:
        check(True, "oversized horizon rejected")


def _write_tape(tape_dir, symbol_prices, n_minutes=8):
    """Write synthetic trades for each (symbol_id, base_price) pair."""
    writer = lrvx.DataWriter(str(tape_dir))
    trade_id = 1
    for minute in range(n_minutes):
        for offset_sec in (5, 35):
            ts = (minute * 60 + offset_sec) * 1_000_000_000
            for sym_id, base_price in symbol_prices:
                price = base_price + minute * 0.5 + (0.1 if offset_sec == 35 else 0.0)
                writer.write_trade(ts, ts, price, 1.0, trade_id, sym_id, 0)
                trade_id += 1
    writer.flush()
    del writer


def test_multi_symbol_requires_symbol_for_data_dir_and_trades():
    with tempfile.TemporaryDirectory() as tmp:
        _write_tape(tmp, [(1, 60_000.0), (2, 3_000.0)])
        trades = lrvx.DataReader(tmp).read_trades()

        for label, kwargs in (
            ("data_dir", {"data_dir": tmp}),
            ("trades", {"trades": trades}),
        ):
            try:
                build_dataset(
                    interval_seconds=60,
                    features=["atr_3"],
                    **kwargs,
                )
                check(False, f"{label}: multi-symbol without symbol= must raise")
            except ValueError as exc:
                msg = str(exc)
                check(
                    "1" in msg and "2" in msg and "symbol=" in msg,
                    f"{label}: ValueError lists symbol ids and mentions symbol=: {msg}",
                )

            ds_sym2 = build_dataset(
                interval_seconds=60,
                features=["atr_3"],
                symbol=2,
                **kwargs,
            )
            check(len(ds_sym2["close"]) > 0, f"{label}: two symbols with symbol=2 produces rows")
            check(
                np.all(ds_sym2["close"] < 4_000.0),
                f"{label}: symbol=2 close stays near 3000",
            )
            check(
                np.all(ds_sym2["X"][:, 0] < 10.0),
                f"{label}: symbol=2 atr_3 is not polluted by symbol 1",
            )

            ds_sym1 = build_dataset(
                interval_seconds=60,
                features=["atr_3"],
                symbol=1,
                **kwargs,
            )
            check(
                np.all(ds_sym1["close"] > 50_000.0),
                f"{label}: symbol=1 close stays near 60000",
            )
            check(
                np.all(ds_sym1["X"][:, 0] < 10.0),
                f"{label}: symbol=1 atr_3 is not polluted by symbol 2",
            )


def test_single_symbol_does_not_require_symbol_for_data_dir_and_trades():
    with tempfile.TemporaryDirectory() as tmp:
        _write_tape(tmp, [(7, 3_000.0)])
        trades = lrvx.DataReader(tmp).read_trades()

        for label, kwargs in (
            ("data_dir", {"data_dir": tmp}),
            ("trades", {"trades": trades}),
        ):
            ds = build_dataset(
                interval_seconds=60,
                features=["atr_3"],
                **kwargs,
            )
            check(len(ds["close"]) > 0, f"{label}: single symbol without symbol= succeeds")
            check(
                np.all(ds["close"] < 4_000.0) and np.all(ds["close"] > 2_000.0),
                f"{label}: single symbol close matches trade prices",
            )



def _dataset_error(bars, features):
    try:
        build_dataset(bars=bars, features=features)
    except ValueError as e:
        return str(e)
    return None


def test_high_low_features_need_the_columns():
    # Without high and low the function used close for both, so the
    # high-low range was zero: parkinson_vol was a column of zeros and atr,
    # cci and chop were numbers that only looked like the indicator (#795).
    full = synthetic_bars()
    close_only = {"ts_ns": full["ts_ns"], "close": full["close"]}
    for feature in ("parkinson_vol_10", "atr_14", "cci_20", "chop_14"):
        message = _dataset_error(close_only, [feature])
        check(message is not None and feature in message and "'high'" in message
              and "'low'" in message,
              f"{feature} without high and low raises, naming both columns")
    no_low = {"ts_ns": full["ts_ns"], "close": full["close"], "high": full["high"]}
    message = _dataset_error(no_low, ["atr_14"])
    check(message is not None and "'low'" in message and "'high'" not in message,
          "a missing low alone is named")
    ds = build_dataset(bars=close_only, features=["sma_10"])
    check(ds["X"].shape[1] == 1 and not np.isnan(ds["X"]).any(),
          "sma works without high and low")
    ds = build_dataset(bars=full, features=["parkinson_vol_10"])
    check(np.unique(ds["X"]).size > 1, "parkinson_vol with high and low is not constant")

if __name__ == "__main__":
    test_basic_shape()
    test_point_in_time_no_lookahead()
    test_online_offline_parity()
    test_labels_are_forward_returns()
    test_input_validation()
    test_multi_symbol_requires_symbol_for_data_dir_and_trades()
    test_single_symbol_does_not_require_symbol_for_data_dir_and_trades()
    test_high_low_features_need_the_columns()
    print(f"\n{_passed} passed, {_failed} failed")
    sys.exit(1 if _failed else 0)

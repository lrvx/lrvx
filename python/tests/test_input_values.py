"""python/tests/test_input_values.py

add_symbol, Engine.resample and DataWriter refuse values that make no sense,
and leave nothing behind when they do (#1120).
"""

import math

import numpy as np
import pytest

import lrvx

NAN = float("nan")
INF = float("inf")
T0 = 1_700_000_000_000_000_000


# ── SymbolRegistry.add_symbol ────────────────────────────────────────


@pytest.mark.parametrize("argument", ["tick_size", "lot_size"])
@pytest.mark.parametrize("value", [0.0, -1.0, NAN, INF, -INF, 1e-9, 1e12])
def test_add_symbol_refuses_a_step_that_is_no_positive_number(argument, value):
    registry = lrvx.SymbolRegistry()
    with pytest.raises(ValueError, match=f"{argument} must be a positive") as error:
        registry.add_symbol("x", "A", **{argument: value})
    assert str(error.value).endswith(f"got {value:g}")
    assert registry.symbol_count() == 0


def test_add_symbol_takes_a_good_step_or_none():
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("x", "A", tick_size=1e-8, lot_size=1e-8)
    assert symbol.tick_size == 1e-8 and symbol.lot_size == 1e-8
    assert registry.add_symbol("x", "B", tick_size=2.5).tick_size == 2.5
    plain = registry.add_symbol("x", "C", tick_size=None, lot_size=None)
    assert plain.tick_size == 0.01 and plain.lot_size is None
    assert not registry.tick_size_declared(plain)


# ── Engine.resample ──────────────────────────────────────────────────


def _bars(count, value):
    prices = np.full(count, value)
    return {"ts": T0 + np.arange(count) * 60_000_000_000, "open": prices, "high": prices,
            "low": prices, "close": prices, "volume": np.ones(count)}


@pytest.mark.parametrize("interval", [
    "", "m", "0m", "-1h", "-0s", "5x", "5", "200000d", "99999999999999999999m",
    "-99999999999999999999m",
])
def test_resample_refuses_the_interval_and_changes_nothing(interval):
    engine = lrvx.Engine()
    engine.load_ohlcv(_bars(10, 100.0), symbol="A")
    engine.load_ohlcv(_bars(3, 50.0), symbol="B")
    before = engine.symbols
    for target in ("B", "NEW"):
        with pytest.raises(lrvx.LrvxError) as error:
            engine.resample("A", target, interval)
        assert error.value.code == "E_TIME_001"
        assert f"'{interval}'" in str(error.value)
    assert engine.symbols == before
    assert engine.bar_count("B") == 3


@pytest.mark.parametrize("interval, bars", [("60s", 10), ("5m", 3), ("1h", 1), ("106751d", 1)])
def test_resample_takes_a_good_interval(interval, bars):
    engine = lrvx.Engine()
    engine.load_ohlcv(_bars(10, 100.0), symbol="A")
    engine.resample("A", "B", interval)
    assert engine.bar_count("B") == bars


# ── DataWriter ───────────────────────────────────────────────────────

BAD_TRADES = [
    ("price", NAN), ("price", INF), ("price", -INF), ("price", 1e11),
    ("quantity", NAN), ("quantity", INF), ("quantity", 1e11),
    ("side", 2), ("side", 77), ("side", 256), ("side", -1),
]


def _read(folder):
    return lrvx.DataReader(str(folder)).read_trades()


@pytest.mark.parametrize("field, value", BAD_TRADES)
def test_write_trade_refuses_the_value(tmp_path, field, value):
    good = {"price": 100.0, "quantity": 1.0, "side": 1}
    writer = lrvx.DataWriter(str(tmp_path))

    def write(trade):
        return writer.write_trade(T0, T0, trade["price"], trade["quantity"], 1, 1, trade["side"])

    with pytest.raises(ValueError, match=f"write_trade: the {field} must .*got") as error:
        write({**good, field: value})
    assert str(error.value).endswith(f"{value:g}")
    assert write(good)
    writer.close()
    assert len(_read(tmp_path)) == 1


@pytest.mark.parametrize("field, value", BAD_TRADES)
def test_write_trades_names_the_row_and_writes_nothing(tmp_path, field, value):
    n = 5
    rows = {"price": np.full(n, 100.0), "quantity": np.ones(n), "side": np.zeros(n, dtype=np.int64)}
    rows[field][3] = value
    ts = T0 + np.arange(n)
    ids = np.arange(n, dtype=np.uint64)
    symbols = np.ones(n, dtype=np.uint32)
    writer = lrvx.DataWriter(str(tmp_path))
    with pytest.raises(ValueError, match=f"write_trades: the {field} must .*in row 3"):
        writer.write_trades(ts, ts, rows["price"], rows["quantity"], ids, symbols, rows["side"])
    assert writer.write_trade(T0, T0, 1.0, 1.0, 1, 1, 0)
    writer.close()
    assert len(_read(tmp_path)) == 1


@pytest.mark.parametrize("dtype", [np.uint8, np.int64, np.float64, bool])
def test_good_trades_are_written_as_before(tmp_path, dtype):
    prices = np.array([100.5, -3.25, 0.0])
    sides = np.array([0, 1, 1], dtype=dtype)
    ts = T0 + np.arange(3)
    writer = lrvx.DataWriter(str(tmp_path))
    assert writer.write_trades(ts, ts, prices, np.array([1.0, 2.0, 0.5]),
                               np.arange(3, dtype=np.uint64), np.ones(3, dtype=np.uint32), sides) == 3
    assert writer.write_trade(T0 + 3, T0 + 3, -1.5, 1.0, 4, 1, 1)
    writer.close()
    trades = _read(tmp_path)
    assert trades["price_raw"].tolist() == [10_050_000_000, -325_000_000, 0, -150_000_000]
    assert trades["side"].tolist() == [0, 1, 1, 1]
    assert not math.isnan(trades["qty_raw"].sum())

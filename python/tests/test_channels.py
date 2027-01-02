"""Donchian and Keltner channels (#1058), against max/min and against ema and atr."""

import math
import os
import random
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import numpy as np  # noqa: E402
import pytest  # noqa: E402

import lrvx  # noqa: E402

LINES = ("upper", "middle", "lower")


def random_bars(seed, n=300):
    rng = random.Random(seed)
    close = [100 + rng.gauss(0, 5) for _ in range(n)]
    high = [c + rng.uniform(0, 3) for c in close]
    low = [c - rng.uniform(0, 3) for c in close]
    return np.array(high), np.array(low), np.array(close)


def donchian_by_hand(high, low, period):
    out = {name: [] for name in LINES}
    for i in range(len(high)):
        h = high[max(0, i - period + 1) : i + 1]
        lo = low[max(0, i - period + 1) : i + 1]
        if i < period - 1 or np.isnan(h).any() or np.isnan(lo).any():
            row = (math.nan,) * 3
        else:
            row = (max(h), (max(h) + min(lo)) / 2, min(lo))
        for name, value in zip(LINES, row):
            out[name].append(value)
    return out


def assert_same(got, want):
    for name in LINES:
        np.testing.assert_array_equal(got[name], want[name], err_msg=name)


@pytest.mark.parametrize("period", [1, 2, 5, 20])
def test_donchian_is_the_max_and_the_min_of_the_window(period):
    high, low, _ = random_bars(period)
    assert_same(lrvx.donchian(high, low, period), donchian_by_hand(high, low, period))


@pytest.mark.parametrize("period", [1, 5, 20])
def test_donchian_with_a_nan_in_either_series(period):
    high, low, _ = random_bars(50 + period)
    high[60] = np.nan
    low[120:122] = np.nan
    got = lrvx.donchian(high, low, period)
    assert_same(got, donchian_by_hand(high, low, period))
    for name in LINES:
        assert np.isnan(got[name][60 : 60 + period]).all()


def keltner_from_parts(high, low, close, period, atr_period, multiplier):
    middle = lrvx.ema(close, period)
    atr = lrvx.atr(high, low, close, atr_period)
    middle = np.where(np.isnan(atr), np.nan, middle)
    return {"upper": middle + multiplier * atr, "middle": middle, "lower": middle - multiplier * atr}


@pytest.mark.parametrize("nans", [False, True])
@pytest.mark.parametrize("period, atr_period, multiplier", [(20, 10, 2.0), (3, 14, 1.5), (1, 1, 0.0)])
def test_keltner_is_ema_and_atr(period, atr_period, multiplier, nans):
    high, low, close = random_bars(period + atr_period)
    if nans:
        # One in the warm-up, and one of each later.
        close[4] = close[100] = high[150] = low[200] = np.nan
    got = lrvx.keltner(high, low, close, period, atr_period, multiplier)
    want = keltner_from_parts(high, low, close, period, atr_period, multiplier)
    for name in LINES:
        np.testing.assert_allclose(got[name], want[name], rtol=1e-13, err_msg=name)
    first = {name: int(np.argmax(~np.isnan(got[name]))) for name in LINES}
    assert len(set(first.values())) == 1, first
    if not nans:
        # The EMA starts at period - 1, the ATR at atr_period.
        assert first["middle"] == max(period - 1, atr_period)


@pytest.mark.parametrize("make, columns", [
    (lambda: lrvx.Donchian(7), 2),
    (lambda: lrvx.Keltner(7, 5, 1.5), 3),
])
def test_update_and_compute_agree_bit_for_bit(make, columns):
    bars = random_bars(3)[:columns]
    bars[0][50] = np.nan
    bars[-1][90] = np.nan
    batch = make().compute(*bars)
    s = make()
    for _ in range(2):
        for i, bar in enumerate(zip(*bars)):
            returned = s.update(*map(float, bar))
            assert returned == s.value == s.middle
            assert s.ready == (not math.isnan(batch["middle"][i]))
            for name in LINES:
                value = getattr(s, name)
                if s.ready:
                    assert value.hex() == float(batch[name][i]).hex()
                else:
                    assert value is None
        assert s.count == len(bars[0])
        s.reset()
        assert s.count == 0 and not s.ready and s.upper is None


def test_the_defaults():
    high, low, close = random_bars(8)
    assert_same(lrvx.donchian(high, low), lrvx.donchian(high, low, period=20))
    assert_same(lrvx.Donchian().compute(high, low), lrvx.donchian(high, low, period=20))
    want = lrvx.keltner(high, low, close, period=20, atr_period=10, multiplier=2.0)
    assert_same(lrvx.keltner(high, low, close), want)
    assert_same(lrvx.Keltner().compute(high, low, close), want)


def test_different_lengths_are_refused():
    for call in (
        lambda: lrvx.donchian(np.ones(3), np.ones(2)),
        lambda: lrvx.Donchian().compute(np.ones(3), np.ones(2)),
        lambda: lrvx.keltner(np.ones(3), np.ones(3), np.ones(2)),
        lambda: lrvx.Keltner().compute(np.ones(3), np.ones(2), np.ones(3)),
    ):
        with pytest.raises(lrvx.LrvxError) as caught:
            call()
        assert caught.value.code == "E_LEN_001"


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-v"]))

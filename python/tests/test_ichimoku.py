"""Ichimoku (#1108), against max and min over each window."""

import math
import os
import random
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import numpy as np  # noqa: E402
import pytest  # noqa: E402

import lrvx  # noqa: E402

LINES = ("tenkan", "kijun", "span_a", "span_b")
PERIODS = [(9, 26, 52), (2, 3, 4), (1, 1, 1), (12, 5, 7), (4, 30, 10)]


def ichimoku_by_hand(high, low, periods):
    longest = max(periods)
    out = {name: [] for name in LINES}
    for i in range(len(high)):
        window = high[max(0, i - longest + 1) : i + 1] + low[max(0, i - longest + 1) : i + 1]
        if i < longest - 1 or any(math.isnan(v) for v in window):
            for name in LINES:
                out[name].append(math.nan)
            continue
        tenkan, kijun, span_b = (
            (max(high[i - p + 1 : i + 1]) + min(low[i - p + 1 : i + 1])) / 2 for p in periods
        )
        for name, value in zip(LINES, (tenkan, kijun, (tenkan + kijun) / 2, span_b)):
            out[name].append(value)
    return out


def random_bars(seed, n=300):
    rng = random.Random(seed)
    low = [100 + rng.gauss(0, 5) for _ in range(n)]
    high = [v + rng.uniform(0, 4) for v in low]
    return high, low


def check(high, low, periods):
    got = lrvx.ichimoku(np.array(high), np.array(low), *periods)
    want = ichimoku_by_hand(high, low, periods)
    for name in LINES:
        np.testing.assert_array_equal(got[name], np.array(want[name]), err_msg=name)
    return got


def test_the_example_of_the_issue():
    high = np.array([10, 12, 11, 13, 14, 13, 15], dtype=float)
    low = np.array([8, 9, 10, 11, 12, 10, 12], dtype=float)
    r = lrvx.ichimoku(high, low, tenkan_period=2, kijun_period=3, senkou_b_period=4)
    nan = math.nan
    np.testing.assert_array_equal(r["tenkan"], [nan, nan, nan, 11.5, 12.5, 12.0, 12.5])
    np.testing.assert_array_equal(r["kijun"], [nan, nan, nan, 11.0, 12.0, 12.0, 12.5])
    np.testing.assert_array_equal(r["span_a"], [nan, nan, nan, 11.25, 12.25, 12.0, 12.5])
    np.testing.assert_array_equal(r["span_b"], [nan, nan, nan, 10.5, 11.5, 12.0, 12.5])


# First 56 rows of TA-Lib's reference test for ICHIMOKU, daily bars from
# 1999-01-04 (https://ta-lib.org/functions/ichimoku.csv), and the values that
# TA-Lib gives for the last five of them. The defaults of TA-Lib are 9, 26, 52.
TALIB_HIGH = [
    93.25, 94.94, 96.375, 96.19, 96, 94.72, 95, 93.72, 92.47, 92.75, 96.25, 99.625,
    99.125, 92.75, 91.315, 93.25, 93.405, 90.655, 91.97, 92.25, 90.345, 88.5, 88.25, 85.5,
    84.44, 84.75, 84.44, 89.405, 88.125, 89.125, 87.155, 87.25, 87.375, 88.97, 90, 89.845,
    86.97, 85.94, 84.75, 85.47, 84.47, 88.5, 89.47, 90, 92.44, 91.44, 92.97, 91.72,
    91.155, 91.75, 90, 88.875, 89, 85.25, 83.815, 85.25,
]
TALIB_LOW = [
    90.75, 91.405, 94.25, 93.5, 92.815, 93.5, 92, 89.75, 89.44, 90.625, 92.75, 96.315,
    96.03, 88.815, 86.75, 90.94, 88.905, 88.78, 89.25, 89.75, 87.5, 86.53, 84.625, 82.28,
    81.565, 80.875, 81.25, 84.065, 85.595, 85.97, 84.405, 85.095, 85.5, 85.53, 87.875,
    86.565, 84.655, 83.25, 82.565, 83.44, 82.53, 85.065, 86.875, 88.53, 89.28, 90.125,
    90.75, 89, 88.565, 90.095, 89, 86.47, 84, 83.315, 82, 83.25,
]
TALIB_LINES = {
    "tenkan": [89.72, 88.485, 88.1425, 87.485, 86.875],
    "kijun": [87.11, 87.75, 87.75, 87.485, 87.485],
    "span_a": [88.415, 88.1175, 87.94625, 87.485, 87.18],
    "span_b": [90.25, 90.25, 90.25, 90.25, 90.25],
}


def test_the_reference_values_of_talib():
    r = lrvx.ichimoku(np.array(TALIB_HIGH), np.array(TALIB_LOW))
    for name in LINES:
        assert np.isnan(r[name][:51]).all()
        np.testing.assert_allclose(r[name][51:], TALIB_LINES[name], rtol=1e-12)


@pytest.mark.parametrize("periods", PERIODS)
def test_random_data(periods):
    high, low = random_bars(sum(periods))
    got = check(high, low, periods)
    first = max(periods) - 1
    for name in LINES:
        assert np.isnan(got[name][:first]).all()
        assert np.isfinite(got[name][first:]).all()


@pytest.mark.parametrize("periods", PERIODS)
def test_a_nan_in_the_middle(periods):
    high, low = random_bars(1 + sum(periods))
    high[100] = math.nan
    low[170] = math.nan
    got = check(high, low, periods)
    clean = check(*random_bars(1 + sum(periods)), periods)
    longest = max(periods)
    for name in LINES:
        assert np.isnan(got[name][100 : 100 + longest]).all()
        after = 170 + longest
        np.testing.assert_array_equal(got[name][after:], clean[name][after:])


@pytest.mark.parametrize("periods", PERIODS)
def test_update_and_compute_agree_bit_for_bit(periods):
    high, low = random_bars(5)
    high[60] = math.nan
    batch = lrvx.Ichimoku(*periods).compute(np.array(high), np.array(low))
    s = lrvx.Ichimoku(*periods)
    for _ in range(2):
        for i, (h, lo) in enumerate(zip(high, low)):
            returned = s.update(h, lo)
            assert returned == s.value == s.span_b
            assert s.ready == (not math.isnan(batch["span_b"][i]))
            for name in LINES:
                value = getattr(s, name)
                if s.ready:
                    assert value.hex() == float(batch[name][i]).hex()
                else:
                    assert value is None
        assert s.count == len(high)
        s.reset()
        assert s.count == 0 and not s.ready and s.tenkan is None


def test_the_defaults_are_9_26_and_52():
    high, low = (np.array(v) for v in random_bars(8))
    want = lrvx.ichimoku(high, low, 9, 26, 52)
    for got in (lrvx.ichimoku(high, low), lrvx.Ichimoku().compute(high, low)):
        for name in LINES:
            np.testing.assert_array_equal(got[name], want[name])


def test_different_lengths_are_refused():
    for call in (
        lambda: lrvx.ichimoku(np.ones(3), np.ones(2)),
        lambda: lrvx.Ichimoku().compute(np.ones(3), np.ones(2)),
    ):
        with pytest.raises(lrvx.LrvxError) as caught:
            call()
        assert caught.value.code == "E_LEN_001"


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-v"]))

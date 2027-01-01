"""Aroon (#1106), against a plain search over each window."""

import math
import os
import random
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import numpy as np  # noqa: E402
import pytest  # noqa: E402

import lrvx  # noqa: E402

LINES = ("up", "down", "oscillator")


def aroon_by_hand(high, low, period):
    out = {name: [] for name in LINES}
    for i in range(len(high)):
        h = high[max(0, i - period) : i + 1]
        lo = low[max(0, i - period) : i + 1]
        if i < period or any(math.isnan(v) for v in h + lo):
            for name in LINES:
                out[name].append(math.nan)
            continue
        # Read backwards, so the latest of equal values is found first.
        up = 100 * (period - h[::-1].index(max(h))) / period
        down = 100 * (period - lo[::-1].index(min(lo))) / period
        for name, value in zip(LINES, (up, down, up - down)):
            out[name].append(value)
    return out


def noisy_bars(seed, n=400):
    """Few distinct prices, so the highs and the lows repeat often."""
    rng = random.Random(seed)
    low = [float(rng.randint(1, 6)) for _ in range(n)]
    high = [v + rng.randint(0, 3) for v in low]
    return high, low


def check(high, low, period):
    got = lrvx.aroon(np.array(high), np.array(low), period)
    want = aroon_by_hand(high, low, period)
    for name in LINES:
        np.testing.assert_array_equal(got[name], np.array(want[name]), err_msg=name)


def test_the_example_of_the_issue():
    high = np.array([10, 12, 11, 12, 11, 10, 9], dtype=float)
    low = np.array([8, 9, 7, 9, 8, 7.5, 6], dtype=float)
    a = lrvx.aroon(high, low, period=4)
    nan = math.nan
    np.testing.assert_array_equal(a["up"], [nan, nan, nan, nan, 75.0, 50.0, 25.0])
    np.testing.assert_array_equal(a["down"], [nan, nan, nan, nan, 50.0, 25.0, 100.0])
    np.testing.assert_array_equal(a["oscillator"], [nan, nan, nan, nan, 25.0, 25.0, -75.0])


@pytest.mark.parametrize("period", [1, 2, 5, 14, 25])
def test_random_data_with_many_equal_highs_and_lows(period):
    high, low = noisy_bars(period)
    check(high, low, period)


@pytest.mark.parametrize("period", [1, 5, 14])
def test_a_nan_in_the_highs_or_the_lows(period):
    high, low = noisy_bars(100 + period)
    high[50] = math.nan
    low[120] = math.nan
    low[121] = math.nan
    high[200] = low[200] = math.nan
    check(high, low, period)


def test_fewer_bars_than_the_window():
    for n in (0, 1, 4):
        a = lrvx.aroon(np.ones(n), np.ones(n), period=4)
        for name in LINES:
            assert len(a[name]) == n
            assert np.isnan(a[name]).all()


@pytest.mark.parametrize("period", [1, 7])
def test_update_and_compute_agree_bit_for_bit(period):
    high, low = noisy_bars(3)
    high[50] = math.nan
    low[90] = math.nan
    batch = lrvx.Aroon(period).compute(np.array(high), np.array(low))
    s = lrvx.Aroon(period)
    for _ in range(2):
        for i, (h, lo) in enumerate(zip(high, low)):
            returned = s.update(h, lo)
            ready = not math.isnan(batch["oscillator"][i])
            assert s.ready == ready
            assert returned == s.value == s.oscillator
            for name in LINES:
                got = getattr(s, name)
                if ready:
                    assert got.hex() == float(batch[name][i]).hex()
                else:
                    assert got is None
        assert s.count == len(high)
        s.reset()
        assert s.count == 0 and not s.ready and s.up is None


def test_different_lengths_are_refused():
    for call in (
        lambda: lrvx.aroon(np.ones(3), np.ones(2), period=1),
        lambda: lrvx.Aroon(1).compute(np.ones(3), np.ones(2)),
    ):
        with pytest.raises(lrvx.LrvxError) as caught:
            call()
        assert caught.value.code == "E_LEN_001"


def test_the_smallest_period_is_1():
    assert lrvx.Aroon(1) is not None
    with pytest.raises(lrvx.LrvxError) as caught:
        lrvx.Aroon(0)
    assert caught.value.code == "E_IND_001"
    with pytest.raises(lrvx.LrvxError):
        lrvx.aroon(np.ones(2), np.ones(2), period=0)

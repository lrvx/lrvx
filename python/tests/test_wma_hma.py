"""lrvx.WMA / lrvx.HMA and lrvx.wma / lrvx.hma against their formulas written out
in plain Python, on random data and around a NaN or an infinite value."""

from __future__ import annotations

import math

import numpy as np
import pytest

import lrvx

NAN = math.nan
PERIODS = [1, 2, 3, 4, 5, 9, 14, 15, 16, 17, 50]


def plain_wma(x, period):
    out = []
    for i in range(len(x)):
        window = x[i - period + 1:i + 1] if i >= period - 1 else []
        if not window or not all(math.isfinite(v) for v in window):
            out.append(NAN)
            continue
        total = sum((k + 1) * v for k, v in enumerate(window))
        out.append(total / (period * (period + 1) / 2))
    return out


def plain_hma(x, period):
    half, full = plain_wma(x, period // 2), plain_wma(x, period)
    return plain_wma([2 * a - b for a, b in zip(half, full)], math.isqrt(period))


INDICATORS = [
    pytest.param(lrvx.WMA, lrvx.wma, plain_wma, lambda n: n, id="WMA"),
    pytest.param(lrvx.HMA, lrvx.hma, plain_hma, lambda n: n + math.isqrt(n) - 1, id="HMA"),
]


def series(n=300, seed=1):
    return 100 + np.cumsum(np.random.default_rng(seed).normal(size=n))


def stream(cls, x, period):
    """update() over x, checking value and ready on the way; NaN where it gave None."""
    ind, out = cls(period), []
    for v in x:
        got = ind.update(float(v))
        assert ind.value == got
        out.append(NAN if got is None else got)
    return np.array(out)


def test_the_example_of_the_formulas():
    x = np.array([1, 2, 4, 8, 16, 32, 64], dtype=float)
    np.testing.assert_allclose(lrvx.wma(x, 3), [NAN, NAN, 17 / 6, 17 / 3, 34 / 3, 68 / 3, 136 / 3])
    np.testing.assert_allclose(lrvx.hma(x, 4), [NAN] * 4 + [14.05555556, 28.11111111, 56.22222222])


@pytest.mark.parametrize("cls,batch,plain,warm_up", INDICATORS)
@pytest.mark.parametrize("period", PERIODS)
def test_formula_warm_up_and_streaming(cls, batch, plain, warm_up, period):
    if cls is lrvx.HMA and period < 2:
        pytest.skip("the smallest period of HMA is 2")
    x = series()
    got = batch(x, period)
    np.testing.assert_allclose(got, plain(x.tolist(), period), rtol=1e-12)
    assert np.flatnonzero(~np.isnan(got))[0] == warm_up(period) - 1
    np.testing.assert_array_equal(cls(period).compute(x), got)
    np.testing.assert_array_equal(stream(cls, x, period), got)

    ind = cls(period)
    for i, v in enumerate(x[:warm_up(period)], 1):
        ind.update(float(v))
        assert ind.ready == (i == warm_up(period))
    ind.reset()
    assert not ind.ready and ind.value is None and ind.count == 0


@pytest.mark.parametrize("cls,batch,plain,warm_up", INDICATORS)
@pytest.mark.parametrize("bad", [NAN, math.inf, -math.inf])
@pytest.mark.parametrize("period", [2, 5, 16])
def test_a_bad_value_leaves_no_trace(cls, batch, plain, warm_up, bad, period):
    clean = series()
    x = clean.copy()
    at = [3, 120, 121, 200]
    x[at] = bad
    got = batch(x, period)
    np.testing.assert_allclose(got, plain(x.tolist(), period), rtol=1e-12)
    np.testing.assert_array_equal(stream(cls, x, period), got)

    want = batch(clean, period)
    for i in at:  # NaN while the value is in reach, then the clean result bit for bit
        want[i:i + warm_up(period)] = NAN
    np.testing.assert_array_equal(got, want)


def test_a_large_value_leaves_no_rounding_error():
    x = series()
    spiked = x.copy()
    spiked[50] = 1e17
    np.testing.assert_array_equal(lrvx.wma(spiked, 10)[60:], lrvx.wma(x, 10)[60:])
    np.testing.assert_array_equal(lrvx.hma(spiked, 9)[61:], lrvx.hma(x, 9)[61:])


@pytest.mark.parametrize("cls,batch,floor", [(lrvx.WMA, lrvx.wma, 1), (lrvx.HMA, lrvx.hma, 2)],
                         ids=["WMA", "HMA"])
def test_smallest_period(cls, batch, floor):
    x = series(20)
    assert not np.isnan(batch(x, floor)).all()
    for call in (lambda: cls(floor - 1), lambda: batch(x, floor - 1)):
        with pytest.raises(lrvx.LrvxError) as caught:
            call()
        assert caught.value.code == "E_IND_001"

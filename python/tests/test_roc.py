"""ROC, the rate of change (#1105), against the formula written out in plain Python."""

import math
import os
import random
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import numpy as np  # noqa: E402
import pytest  # noqa: E402

import lrvx  # noqa: E402


def roc_by_hand(x, period):
    out = []
    for i, now in enumerate(x):
        if i < period:
            out.append(math.nan)
            continue
        old = x[i - period]
        if not (math.isfinite(old) and math.isfinite(now)) or old == 0:
            out.append(math.nan)
        else:
            out.append(100 * (now - old) / old)
    return out


def same(a, b):
    assert len(a) == len(b)
    for i, (u, v) in enumerate(zip(a, b)):
        assert (math.isnan(u) and math.isnan(v)) or u == pytest.approx(v, rel=1e-12, abs=0), (i, u, v)


def test_the_example_of_the_issue():
    x = np.array([10, 11, 12, 11, 13, 13, 12, 15], dtype=float)
    out = lrvx.roc(x, 3)
    assert np.isnan(out[:3]).all()
    assert out[3:] == pytest.approx([10.0, 18.18181818, 8.33333333, 9.09090909, 15.38461538])


@pytest.mark.parametrize("period", [1, 2, 5, 14])
def test_random_data(period):
    rng = random.Random(period)
    x = [100 + rng.gauss(0, 5) for _ in range(300)]
    same(list(lrvx.roc(np.array(x), period)), roc_by_hand(x, period))


def test_a_nan_an_infinity_and_a_zero_only_touch_their_own_results():
    rng = random.Random(7)
    x = [100 + rng.gauss(0, 5) for _ in range(60)]
    x[20] = math.nan
    x[35] = math.inf
    x[45] = 0.0
    out = list(lrvx.roc(np.array(x), 5))
    same(out, roc_by_hand(x, 5))
    for bad in (20, 35, 45):
        assert math.isnan(out[bad + 5])  # the bad value is the old one
    assert math.isfinite(out[26]) and math.isfinite(out[41])  # carries on after the gap
    assert out[45] == -100.0  # a zero now is fine: the value fell by 100%


def test_update_and_compute_agree_bit_for_bit():
    rng = random.Random(3)
    x = np.array([100 + rng.gauss(0, 5) for _ in range(200)])
    x[50] = np.nan
    r = lrvx.ROC(7)
    streamed = []
    for v in x:
        got = r.update(float(v))
        streamed.append(math.nan if got is None else got)
    batch = lrvx.roc(x, 7)
    for s, b in zip(streamed, batch):
        assert (math.isnan(s) and math.isnan(b)) or s == b
    assert r.ready


def test_the_smallest_period_is_1():
    assert lrvx.ROC(1) is not None
    with pytest.raises(lrvx.LrvxError) as caught:
        lrvx.ROC(0)
    assert caught.value.code == "E_IND_001"
    with pytest.raises(lrvx.LrvxError):
        lrvx.roc(np.array([1.0, 2.0]), 0)

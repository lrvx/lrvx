"""CMO, the Chande momentum oscillator (#1105), against the formula in plain Python."""

import math
import os
import random
import sys

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import numpy as np  # noqa: E402
import pytest  # noqa: E402

import lrvx  # noqa: E402


def cmo_by_hand(x, period):
    out = []
    for i in range(len(x)):
        window = x[max(0, i - period) : i + 1]
        if i < period or not all(math.isfinite(v) for v in window):
            out.append(math.nan)
            continue
        changes = [b - a for a, b in zip(window, window[1:])]
        up = sum(c for c in changes if c > 0)
        down = sum(-c for c in changes if c < 0)
        out.append(100 * (up - down) / (up + down) if up + down else 0.0)
    return out


def check(x, period):
    got = lrvx.cmo(np.array(x), period)
    np.testing.assert_allclose(got, cmo_by_hand(x, period), rtol=1e-12, atol=1e-10)
    return got


def walk(seed, n=300):
    rng = random.Random(seed)
    return [100 + rng.gauss(0, 5) for _ in range(n)]


def test_the_example_of_the_issue():
    x = np.array([10, 11, 12, 11, 13, 13, 12, 15], dtype=float)
    out = lrvx.cmo(x, 3)
    assert np.isnan(out[:3]).all()
    assert out[3:] == pytest.approx([33.33333333, 50.0, 33.33333333, 33.33333333, 50.0])


@pytest.mark.parametrize("period", [1, 2, 5, 14])
def test_random_data(period):
    check(walk(period), period)


@pytest.mark.parametrize("period", [1, 5, 14])
@pytest.mark.parametrize("bad", [math.nan, math.inf, -math.inf])
def test_a_bad_value_leaves_nothing_behind(period, bad):
    clean = walk(40 + period)
    x = list(clean)
    x[100] = bad
    got = check(x, period)
    assert np.isnan(got[100 : 101 + period]).all()
    np.testing.assert_array_equal(got[101 + period :], lrvx.cmo(np.array(clean), period)[101 + period :])


def test_a_large_value_leaves_no_rounding_error_behind():
    x = walk(9)
    x[100] = 1e18
    clean = lrvx.cmo(np.array(walk(9)), 5)
    np.testing.assert_array_equal(lrvx.cmo(np.array(x), 5)[106:], clean[106:])


def test_only_up_only_down_and_flat():
    x = np.arange(1.0, 9.0)
    assert (lrvx.cmo(x, 3)[3:] == 100.0).all()
    assert (lrvx.cmo(x[::-1].copy(), 3)[3:] == -100.0).all()
    assert (lrvx.cmo(np.full(8, 7.0), 3)[3:] == 0.0).all()


def test_update_and_compute_agree_bit_for_bit():
    x = np.array(walk(3))
    x[50] = np.nan
    batch = lrvx.CMO(7).compute(x)
    s = lrvx.CMO(7)
    for _ in range(2):
        for v, want in zip(x, batch):
            got = s.update(float(v))
            assert got == s.value
            if math.isnan(want):
                assert got is None and not s.ready
            else:
                assert s.ready and got.hex() == float(want).hex()
        s.reset()
        assert not s.ready


def test_the_smallest_period_is_1():
    assert lrvx.CMO(1) is not None
    for call in (lambda: lrvx.CMO(0), lambda: lrvx.cmo(np.ones(3), 0)):
        with pytest.raises(lrvx.LrvxError) as caught:
            call()
        assert caught.value.code == "E_IND_001"


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-v"]))

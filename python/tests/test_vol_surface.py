"""The SVI surface from Python: the examples of docs/how-to/options-pricing.md
and the rules that page gives for add_slice and build_surface_as_of."""

from __future__ import annotations

import math
import random
import re
from pathlib import Path

import pytest

import lrvx

PAGE = Path(__file__).resolve().parents[2] / "docs" / "how-to" / "options-pricing.md"

SECOND = 10**9
DAY = 86400 * SECOND
YEAR = 365 * DAY
CUTOFF = 1_700_000_000 * SECOND
STRIKES = [-0.4, -0.3, -0.2, -0.1, 0.0, 0.1, 0.2, 0.3, 0.4]
SMILE = {"a": 0.04, "b": 0.10, "rho": -0.30, "m": 0.0, "sigma": 0.20}


def smile_vol(k: float, level: float) -> float:
    """A smile that raw SVI fits exactly at any expiry."""
    return level * math.sqrt(0.9 + 0.5 * (-0.3 * k + math.sqrt(k * k + 0.09)))


def chain(ts_ns, expiry_ns, level, strikes=STRIKES):
    t = (expiry_ns - ts_ns) / YEAR
    return [(ts_ns, t, k, smile_vol(k, level)) for k in strikes]


def check_smile(surface, expiry_ns, asof_ns, level):
    t = (expiry_ns - asof_ns) / (365 * 86400 * 10**9)
    for k in STRIKES:
        assert surface.implied_vol(k, t) == pytest.approx(smile_vol(k, level), abs=1e-4)


def page_examples() -> list[str]:
    section = PAGE.read_text().split("## Volatility surface (SVI)\n")[1].split("\n## ")[0]
    return re.findall(r"^```python\n(.*?)^```", section, re.M | re.S)


def test_page_examples_run_as_written_and_give_the_quoted_vols() -> None:
    calibrate, stack, as_of = page_examples()

    names: dict = {"lrvx": lrvx}
    exec(calibrate, names)
    assert set(names["params"]) == {"a", "b", "rho", "m", "sigma"}

    exec(stack, names)
    surf = names["surf"]
    assert surf.slice_count() == 2
    for k, w in zip([-0.4, -0.2, 0.0, 0.2, 0.4], [0.055, 0.050, 0.048, 0.051, 0.058]):
        assert surf.implied_vol(k, 0.25) == pytest.approx(math.sqrt(w / 0.25), abs=1e-4)
    # A third of the way from the variance at 0.25 to the one at 1.00.
    halfway = 0.048 + (0.06 + 0.10 * 0.2 - 0.048) / 3
    assert surf.implied_vol(0.0, 0.5) == pytest.approx(math.sqrt(halfway / 0.5), abs=1e-4)
    assert surf.is_calendar_free() is True

    near, far = CUTOFF + 7 * DAY, CUTOFF + 90 * DAY
    snapshot = CUTOFF - 5 * 60 * SECOND
    names["cutoff"] = CUTOFF
    names["quotes"] = (
        chain(snapshot - DAY, near, 1.1)
        + chain(snapshot - 60 * SECOND, near, 0.7)
        + chain(snapshot, far, 0.6)
        + chain(CUTOFF + 1, near, 0.2)
    )
    exec(as_of, names)
    surf = names["surf"]
    assert surf.slice_count() == 2
    check_smile(surf, near, CUTOFF, 0.7)
    check_smile(surf, far, CUTOFF, 0.6)


def test_window_ns_is_required_and_keyword_only() -> None:
    quotes = chain(CUTOFF, CUTOFF + 30 * DAY, 0.6)
    with pytest.raises(TypeError):
        lrvx.build_surface_as_of(quotes, CUTOFF)
    with pytest.raises(TypeError):
        lrvx.build_surface_as_of(quotes, CUTOFF, 0)
    assert lrvx.build_surface_as_of(quotes, CUTOFF, window_ns=0).slice_count() == 1
    assert lrvx.build_surface_as_of(quotes=quotes, asof_ns=CUTOFF, window_ns=0).slice_count() == 1


@pytest.mark.parametrize(
    "change, expected",
    [
        ({"t": 0.0}, "got 0"),
        ({"t": -0.5}, "got -0.5"),
        ({"t": math.nan}, "got nan"),
        ({"a": math.inf}, "a=inf"),
        ({"a": -0.05}, "falls to -0.0309"),
        ({"b": -0.1}, "b=-0.1"),
        ({"rho": 1.0}, "rho=1"),
        ({"rho": -1.0}, "rho=-1"),
        ({"m": math.nan}, "m=nan"),
        ({"sigma": 0.0}, "sigma=0"),
        ({"sigma": -0.2}, "sigma=-0.2"),
    ],
)
def test_add_slice_refuses_what_is_not_a_smile_and_keeps_the_surface(change, expected) -> None:
    surface = lrvx.VolSurface()
    surface.add_slice(t=0.5, **SMILE)
    before = [surface.implied_vol(k, t) for k in STRIKES for t in (0.1, 0.5, 2.0)]
    with pytest.raises(ValueError, match=re.escape(expected)):
        surface.add_slice(**{"t": 1.0, **SMILE, **change})
    assert surface.slice_count() == 1
    assert [surface.implied_vol(k, t) for k in STRIKES for t in (0.1, 0.5, 2.0)] == before


@pytest.mark.parametrize(
    "variance",
    [
        lambda k: 0.05 + 0.1 * k,
        lambda k: 0.05 - 0.1 * k,
        lambda k: 0.1 * abs(k),
        lambda k: 0.05 - 0.1 * k * k,
        lambda k: 0.05,
        lambda k: 0.0,
    ],
    ids=["rising line", "falling line", "V touching zero", "concave", "constant", "all zero"],
)
def test_add_slice_takes_whatever_calibrate_svi_returns(variance) -> None:
    for strikes in (STRIKES, STRIKES[2:7], [0.1] * 5, STRIKES + STRIKES):
        params = lrvx.calibrate_svi(strikes, [variance(k) for k in strikes])
        surface = lrvx.VolSurface()
        surface.add_slice(t=0.25, **params)
        assert all(math.isfinite(surface.implied_vol(k, 0.25)) for k in strikes)


def test_build_surface_as_of_refuses_bad_values_with_value_error() -> None:
    quotes = chain(CUTOFF, CUTOFF + 30 * DAY, 0.6)
    with pytest.raises(ValueError, match="window_ns must not be negative, got -1"):
        lrvx.build_surface_as_of(quotes, CUTOFF, window_ns=-1)
    for field in (1, 2, 3):
        for bad in (math.nan, math.inf, -math.inf):
            for age in (0, 400 * DAY):
                broken = [CUTOFF - age, 0.5, 0.0, 0.5]
                broken[field] = bad
                with pytest.raises(ValueError, match=re.escape("quotes[4]")):
                    lrvx.build_surface_as_of(
                        quotes[:4] + [tuple(broken)] + quotes[4:], CUTOFF, window_ns=0
                    )
                broken[0] = CUTOFF + 1
                later = lrvx.build_surface_as_of([tuple(broken)] + quotes, CUTOFF, window_ns=0)
                check_smile(later, CUTOFF + 30 * DAY, CUTOFF, 0.6)


def test_the_market_moves_with_the_cutoff() -> None:
    expiry = CUTOFF + 30 * DAY
    quotes = []
    for day in range(5):
        quotes += chain(CUTOFF + day * DAY, expiry, 0.5 + 0.1 * day)
    random.Random(1).shuffle(quotes)
    assert lrvx.build_surface_as_of(quotes, CUTOFF - 1, window_ns=0).slice_count() == 0
    for day in range(5):
        for later in (0, 3600 * SECOND, DAY - 1):
            asof = CUTOFF + day * DAY + later
            surface = lrvx.build_surface_as_of(quotes, asof, window_ns=60 * SECOND)
            assert surface.slice_count() == 1
            check_smile(surface, expiry, asof, 0.5 + 0.1 * day)


def test_a_quote_replaces_the_earlier_ones_of_its_strike_within_the_window() -> None:
    expiry = CUTOFF + 30 * DAY
    window = 60 * SECOND
    first = chain(CUTOFF - window, expiry, 0.9)
    again = chain(CUTOFF, expiry, 0.6)
    check_smile(
        lrvx.build_surface_as_of(again + first, CUTOFF, window_ns=window), expiry, CUTOFF, 0.6
    )

    # The strikes that were not quoted again stay, as long as the window reaches them.
    first = chain(CUTOFF - window, expiry, 0.6)
    surface = lrvx.build_surface_as_of(first + again[:2], CUTOFF, window_ns=window)
    check_smile(surface, expiry, CUTOFF, 0.6)
    surface = lrvx.build_surface_as_of(first + again[:2], CUTOFF, window_ns=window - 1)
    assert surface.slice_count() == 0


def test_passed_and_thin_expiries_are_left_out() -> None:
    live, passed = CUTOFF + 30 * DAY, CUTOFF - 3600 * SECOND
    quotes = chain(CUTOFF - 3 * 3600 * SECOND, live, 0.6)
    # Quoted last, but gone by the cutoff.
    quotes += chain(CUTOFF - 2 * 3600 * SECOND, passed, 1.0)
    surface = lrvx.build_surface_as_of(quotes, CUTOFF, window_ns=0)
    assert surface.slice_count() == 1
    check_smile(surface, live, CUTOFF, 0.6)

    four = STRIKES[:4]
    thin = chain(CUTOFF, live, 0.6, four) + chain(CUTOFF, live, 0.61, four)
    assert lrvx.build_surface_as_of(thin, CUTOFF, window_ns=0).slice_count() == 0
    five = thin + chain(CUTOFF, live, 0.6, [0.3])
    assert lrvx.build_surface_as_of(five, CUTOFF, window_ns=0).slice_count() == 1


def test_quotes_without_vol_or_time_are_skipped() -> None:
    expiry = CUTOFF + 30 * DAY
    quotes = chain(CUTOFF - DAY, expiry, 0.6)
    for bad in (0.0, -0.5):
        quotes += [(CUTOFF, 0.5, 0.0, bad), (CUTOFF, bad, 0.0, 0.5)]
    surface = lrvx.build_surface_as_of(quotes, CUTOFF, window_ns=0)
    assert surface.slice_count() == 1
    check_smile(surface, expiry, CUTOFF, 0.6)


def test_stamps_and_windows_at_the_ends_of_int64() -> None:
    first, last = -(2**63), 2**63 - 1
    # The two ends are 584.9 years apart.
    old = [(first, 600.0, k, smile_vol(k, 0.6)) for k in STRIKES]
    new = [(last, 1.0, k, smile_vol(k, 0.5)) for k in STRIKES]
    surface = lrvx.build_surface_as_of(old, last, window_ns=0)
    assert surface.slice_count() == 1
    left = 600.0 - 2**64 / YEAR
    assert surface.implied_vol(0.0, left) == pytest.approx(smile_vol(0.0, 0.6), abs=1e-4)
    surface = lrvx.build_surface_as_of(old + new, last, window_ns=last)
    assert surface.slice_count() == 1
    assert surface.implied_vol(0.0, 1.0) == pytest.approx(smile_vol(0.0, 0.5), abs=1e-4)
    assert lrvx.build_surface_as_of(old + new, first, window_ns=last).slice_count() == 1

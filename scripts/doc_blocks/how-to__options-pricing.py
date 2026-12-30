prices = given_closes(400)
cutoff = T0 + 10 * MINUTE


def smile(ts, level):
    return [(ts, t, k, level + 0.1 * k * k) for t in (0.25, 1.0) for k in (-0.4, -0.2, 0.0, 0.2, 0.4)]


quotes = smile(T0, 0.40) + smile(cutoff, 0.60) + smile(cutoff + 1, 0.90)


def near(name, want):
    def check():
        value = eval(name)
        assert abs(value - want) < 1e-3, f"{name} is {value}, the page says {want}"
    return check


def early_exercise_is_worth_more():
    assert amer > euro


def surface_has_no_calendar_arbitrage():
    assert surf.is_calendar_free() and surf.implied_vol(log_moneyness=0.0, t=0.5) > 0


def samples_match_the_cone():
    assert len(samples) == cone[1]["samples"], (len(samples), [c["samples"] for c in cone])
    assert (min(samples), max(samples)) == (cone[1]["min"], cone[1]["max"])
    assert 0 <= rich <= 1


AFTER = {
    "# 10.4506": near("call", 10.4506),
    "b = lrvx.cost_of_carry(rate=0.05, dividend_yield=0.02, borrow_rate=0.01)  # 0.02":
        near("b", 0.02),
    'result["vol"]        # 0.20': near('result["vol"]', 0.20),
    "amer > euro  # True: the right to exercise early is worth more": early_exercise_is_worth_more,
    "surf = lrvx.VolSurface()": surface_has_no_calendar_arbitrage,
    "surf = lrvx.build_surface_as_of(quotes, asof_ns=cutoff, window_ns=60 * 10**9)":
        near("surf.implied_vol(log_moneyness=0.0, t=0.5)", 0.60),
    "samples = [lrvx.realized_vol(rets[i - horizon:i], 365)": samples_match_the_cone,
}

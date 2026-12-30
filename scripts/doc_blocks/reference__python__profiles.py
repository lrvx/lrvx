start_ns = T0


def footprint_adds_up():
    assert (fp.num_levels(), fp.total_volume(), fp.total_delta()) == (2, 10.0, 4.0)


def profiles_count():
    ts = T0 + np.arange(600) * MINUTE
    prices, ones = given_closes(), np.ones(600)
    sides = np.ones(600, dtype=np.uint8)
    vp.add_trades(prices, ones, sides)
    mp.add_trades(ts, prices, ones, sides)
    assert abs(vp.total_volume() / prices.sum() - 1) < 1e-9
    assert mp.current_period() == 599 // 30
    assert mp.initial_balance_high() == prices[:60].max()
    assert mp.value_area_low() <= mp.poc() <= mp.value_area_high()


AFTER = {
    "fp.add_trades(": footprint_adds_up,
    "mp = lrvx.MarketProfile(tick_size=0.01, period_minutes=30, session_start_ns=start_ns)":
        profiles_count,
}

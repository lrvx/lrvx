symbol_id = 0
_, _, high, low, close, volume = given_bars()
new_close = btc_close = given_closes(seed=2)
eth_close = given_closes(seed=3)


def computed():
    assert np.isfinite(out[60:]).all() and out[60:].any() and cached is not None


def streams_as_on_the_page():
    assert sg.bar_count(0) == 0 and np.isnan(sg.current(0, "double_close"))
    for c in [10.0, 20.0, 30.0, 40.0, 50.0]:
        sg.step(0, c)
    assert sg.current(0, "double_close") == 100.0 and sg.bar_count(0) == 5


def symbols_differ():
    assert not np.array_equal(btc_slope, eth_slope, equal_nan=True)


AFTER = {
    'out = g.require(symbol_id, "norm_slope")    # ema50 + atr14 computed first': computed,
    "sg = lrvx.StreamingIndicatorGraph()": streams_as_on_the_page,
    "g.set_bars(0, btc_close)": symbols_differ,
}

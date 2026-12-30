noise = np.random.default_rng(3).normal(0.0, 0.01, (3, 500))
strat_a_excess_returns, strat_b_excess_returns, strat_c_excess_returns = noise
strat_b_excess_returns += 0.003       # the only one with an edge


def cell(params):
    closes = given_closes()
    long = lrvx.ema(closes, int(params[0])) > lrvx.ema(closes, 50)
    steps = np.where(long[:-1], np.diff(np.log(closes)), 0.0)
    return {"bar_returns": np.nan_to_num(steps)}


grid = lrvx.GridSearch()
grid.add_axis([5.0, 10.0, 20.0])
grid.set_factory(cell)


def the_edge_is_found():
    assert result["best_index"] == 1 and result["p_value"] < 0.05


def every_cell_counted():
    assert returns.shape == (3, 599) and 0 < out["p_value"] <= 1


AFTER = {
    "result = lrvx.whites_reality_check(": the_edge_is_found,
    "results = grid.run()": every_cell_counted,
}

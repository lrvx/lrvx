reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)
given_csv("data.csv")


def grid_takes_both_results():
    grid = lrvx.GridSearch()
    grid.add_axis([5, 20])
    grid.add_axis([10])
    grid.set_factory(factory)
    assert len(grid.run()) == 2


AFTER = {"class MyStrategy(lrvx.Strategy):": grid_takes_both_results}

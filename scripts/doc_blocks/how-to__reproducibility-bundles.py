def buys_once():
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry)
    runner.set_strategy(MyStrategy([btc]))
    runner.run_tape(given_tape("tape", symbols=(btc.id,)))
    assert list(runner.open_positions()["quantity"]) == [0.01]


AFTER = {"class MyStrategy(lrvx.Strategy):": buys_once}

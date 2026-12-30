def crossover_trades():
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry)
    runner.set_strategy(SmaCrossover([btc]))
    ts = T0 + np.arange(600) * MINUTE
    assert runner.run_ohlcv(ts, given_closes(), symbol="BTCUSDT")["total_trades"] > 4


AFTER = {"class SmaCrossover(lrvx.Strategy):": crossover_trades}

def template_class_trades():
    class WithAverages(my_strategy_strategy):       # main.py makes them in __init__
        fast, slow = lrvx.SMA(10), lrvx.SMA(30)

    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry)
    runner.set_strategy(WithAverages([btc]))
    ts = T0 + np.arange(600) * MINUTE
    assert runner.run_ohlcv(ts, given_closes(), symbol="BTCUSDT")["total_trades"] > 4


AFTER = {"class my_strategy_strategy(lrvx.Strategy):": template_class_trades}

def handler_sends_the_queued_orders():
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    strategy = MyStrategy([btc])
    strategy.wanted.put(("buy", 3.0))
    strategy.wanted.put(("sell", 1.0))
    runner = lrvx.BacktestRunner(registry)
    runner.set_strategy(strategy)
    runner.run_tape(given_tape("tape", symbols=(btc.id,)))
    assert list(runner.open_positions()["quantity"]) == [2.0]


AFTER = {"class MyStrategy(lrvx.Strategy):": handler_sends_the_queued_orders}

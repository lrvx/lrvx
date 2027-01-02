def the_position_is_its_own():
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    stack = lrvx.VenueStack.binance_um_futures(account_id=1, equity=10_000.0)
    runner = lrvx.BacktestRunner(registry, strategy_time="receive",
                                 latency=lrvx.ConstantLatency(1_000_000, 1_000_000, 1_000_000))
    runner.set_strategy(MyStrategy([btc]))
    runner.set_venue_stack(stack)
    runner.run_tape(given_tape("tape", symbols=(btc.id,)))
    assert list(runner.open_positions()["quantity"]) == [1.0]


AFTER = {"class MyStrategy(lrvx.Strategy):": the_position_is_its_own}

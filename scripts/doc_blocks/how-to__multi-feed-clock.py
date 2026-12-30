registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
eth = registry.add_symbol("binance", "ETHUSDT", tick_size=0.01)


def fires_when_both_feeds_have_traded():
    fired = []
    strategy = PairTrade([btc, eth])
    strategy.evaluate = fired.append
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.add_strategy(strategy)
    runner.start()
    for i, symbol in enumerate((btc, btc, eth, btc)):
        runner.on_trade(symbol, 100.0, 1.0, True, T0 + i * 1_000_000)
    runner.stop()
    assert len(fired) == 1


AFTER = {"clock = lrvx.MultiFeedClock(": fires_when_both_feeds_have_traded}

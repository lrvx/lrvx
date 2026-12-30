NAMES = ("ts", "open", "high", "low", "close", "volume")
btc_bars = dict(zip(NAMES, given_bars(seed=1)))
eth_bars = dict(zip(NAMES, given_bars(seed=2)))


def window_is_filled():
    assert np.isnan(out[:29]).all() and np.isfinite(out[29:]).all()


def buys_when_decorrelated():
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    eth = registry.add_symbol("binance", "ETHUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry)
    runner.set_strategy(CorrelatedPair([btc.id, eth.id]))
    runner.run_tape(given_tape("tape", symbols=(btc.id, eth.id)))
    assert list(runner.open_positions()["symbol"]) == [btc.id]


AFTER = {
    "btc_close = btc_bars[\"close\"]": window_is_filled,
    "class CorrelatedPair(lrvx.Strategy):": buys_when_decorrelated,
}
SKIP = {"import pandas as pd": "pandas is not installed in CI"}

H1_NS = 3600 * 1_000_000_000
registry = lrvx.SymbolRegistry()
btc_id = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01).id
eth_id = registry.add_symbol("binance", "ETHUSDT", tick_size=0.01).id
sent = []
runners = []    # a strategy whose runner is gone reads freed memory


def feed(strategy, closes):
    """Run the strategy over {(symbol, interval): closes}."""
    runner = lrvx.Runner(registry, sent.append)
    runner.add_strategy(strategy)
    runner.start()
    for (symbol, interval), prices in closes.items():
        for i, p in enumerate(prices):
            runner.on_bar(symbol, p, p, p, p, 1.0, start_time_ns=i * interval,
                          end_time_ns=(i + 1) * interval, bar_type_param=interval)
    runner.stop()
    runners.append(runner)


def buys_the_dip_of_an_uptrend():
    feed(TrendFollow([btc_id]), {(btc_id, H4_NS): 100.0 + np.arange(200),
                                 (btc_id, M5_NS): 400.0 - np.arange(20)})
    assert sent and sent[0].side == "buy"


class Pair(lrvx.Strategy):
    pass


self = Pair([btc_id, eth_id])


def spread_is_seen():
    assert not spread_short(self)
    feed(self, {(btc_id, H1_NS): [110.0] * 20, (eth_id, H1_NS): [100.0] * 20})
    assert spread_short(self)


def cells_become_ready():
    feed(self, {(btc_id, H4): given_closes(50)})
    assert np.isfinite(self.ema50[(btc_id, H4)].value())
    assert [ind.is_ready() for _, ind in self.ema50].count(True) == 1


AFTER = {
    "class TrendFollow(Strategy):": buys_the_dip_of_an_uptrend,
    "def spread_short(self) -> bool:": spread_is_seen,
    "from lrvx.composite import grid, TIME_BARS": cells_become_ready,
}

qty, price = 1.0, 99.0
registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
sent = []
runner = lrvx.Runner(registry, lambda signal: sent.append(signal.order_type))
self = lrvx.Strategy([btc])
runner.add_strategy(self)
runner.start()
runner.seed_position(self, btc, 1.0, 100.0)


class Exchange(lrvx.Executor):
    def capabilities(self):
        out = lrvx.ExchangeCapabilities()
        out.trailing_stop = True
        return out


executor = Exchange()


def sends(*order_types):
    def check():
        assert sent == list(order_types), sent
        sent.clear()
    return check


def flags_are_read():
    assert has_trailing and not has_oco


AFTER = {
    "# Stop limit": sends("stop_market", "stop_limit"),
    'self.take_profit_market(side="sell", trigger=110.0, qty=qty)':
        sends("tp_market", "tp_limit"),
    'self.trailing_stop(side="sell", offset=5.0, qty=qty)':
        sends("trailing_stop", "trailing_stop"),
    'self.limit_buy(price, qty, tif="ioc")': sends("limit", "limit", "limit"),
    'self.close_position("BTCUSDT")': sends("market", "market"),
    "has_trailing = caps.trailing_stop": flags_are_read,
}

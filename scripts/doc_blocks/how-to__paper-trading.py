import asyncio
import sys
import types


def your_live_feed():
    for i, price in enumerate(given_closes(300)):
        yield T0 + i * 1_000_000_000, price, 1.0, i % 2 == 0


class Exchange:
    """Stands in for ccxt.pro, which CI does not have: 300 trades, then the end."""

    def __init__(self):
        self.feed = your_live_feed()

    async def watch_trades(self, symbol):
        for ts, price, amount, is_buy in self.feed:
            return [{"price": price, "amount": amount, "timestamp": ts // 1_000_000,
                     "side": "buy" if is_buy else "sell"}]
        raise asyncio.CancelledError

    async def close(self):
        pass


sys.modules["ccxt"] = types.ModuleType("ccxt")
sys.modules["ccxt"].pro = sys.modules["ccxt.pro"] = types.SimpleNamespace(binance=Exchange)


def strategy_bought_with_slippage():
    fill, = broker.fills_list()
    assert fill["side"] == "buy" and fill["price"] > given_closes(1)[0]


SUBST = {"# ... add_strategy / start as in the quick start ...":
         "broker.set_strategy(MyStrategy([int(btc)]))"}
RAISES = {"asyncio.run(main())": asyncio.CancelledError}
AFTER = {"for ts_ns, price, qty, is_buy in your_live_feed():": strategy_bought_with_slippage}

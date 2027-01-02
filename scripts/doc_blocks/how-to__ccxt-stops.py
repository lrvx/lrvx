import asyncio
import sys
import types


class Exchange:
    """Stands in for ccxt.pro, which CI does not have: 5 trades, then the end."""

    def __init__(self, config):
        self.orders, self.prices = [], iter(given_closes(5))

    async def load_markets(self):
        self.markets = {"BTC/USDT": {"spot": True}}

    async def watch_trades(self, symbol):
        await asyncio.sleep(0.01)
        for self.last in self.prices:
            return [{"price": self.last, "amount": 1.0, "side": "buy", "timestamp": 1}]
        raise asyncio.CancelledError

    async def fetch_ticker(self, symbol):
        return {"last": self.last}

    async def watch_orders(self, *args):
        await asyncio.sleep(3600)

    async def nothing(self):
        return []

    fetch_balance = fetch_positions = close = nothing

    async def create_order(self, symbol, kind, side, amount, price=None, params=None):
        self.orders.append((kind, side, params))
        return {"id": str(len(self.orders)), "symbol": symbol, "side": side,
                "status": "closed", "filled": amount, "average": self.last}

    async def create_market_buy_order(self, symbol, amount, params=None):
        return await self.create_order(symbol, "market", "buy", amount, params=params)

    async def create_market_sell_order(self, symbol, amount, params=None):
        return await self.create_order(symbol, "market", "sell", amount, params=params)


# ccxt has no way to send a stop to it.
sys.modules["ccxt"] = types.ModuleType("ccxt")
sys.modules["ccxt"].pro = sys.modules["ccxt.pro"] = types.SimpleNamespace(upbit=Exchange)


def sent_with(broker_class):
    """What goes out when a strategy buys and protects the position."""
    class Buys(Protected):
        def on_trade(self, ctx, trade):
            if self.stop_id is None and ctx.is_flat():
                self.market_buy(0.5)

        def on_fill(self, ctx, event):
            if self.stop_id is None:
                self.protect(1.0, 0.5)

    async def run():
        async with broker_class("upbit") as broker:
            broker.add_strategy(Buys([await broker.add_symbol("BTC/USDT")]))
            try:
                await broker.run(streams=("trades",))
            except asyncio.CancelledError:
                pass
            return broker.exchange.orders

    return asyncio.run(run())


def a_refused_stop_ends_in_a_market_order():
    from lrvx.ccxt import CcxtBroker
    assert [order[:2] for order in sent_with(CcxtBroker)] == [("market", "buy"), ("market", "sell")]


def the_override_sends_its_own_trigger():
    _, stop = sent_with(MyBroker)
    assert (stop[1], stop[2]["myExchangeTrigger"], "stopPrice" in stop[2]) == ("sell", 1.0, False)


AFTER = {
    "class Protected(lrvx.Strategy):": a_refused_stop_ends_in_a_market_order,
    "class MyBroker(CcxtBroker):": the_override_sends_its_own_trigger,
}

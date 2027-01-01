import asyncio
import sys
import types


class Exchange:
    """Stands in for ccxt.pro, which CI does not have: 300 trades, then the end."""
    orders = []

    def __init__(self, config):
        self.prices = iter(given_closes(300))

    def set_sandbox_mode(self, enabled):
        pass

    async def load_markets(self):
        self.markets = {"BTC/USDT": {"precision": {"price": 0.01}}}

    async def watch_trades(self, symbol):
        await asyncio.sleep(0)
        for self.last in self.prices:
            return [{"price": self.last, "amount": 1.0, "side": "buy", "timestamp": 1}]
        raise asyncio.CancelledError

    async def wait(self, *args):
        await asyncio.sleep(3600)

    watch_order_book = watch_orders = wait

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


sys.modules["ccxt"] = types.ModuleType("ccxt")
sys.modules["ccxt"].pro = sys.modules["ccxt.pro"] = types.SimpleNamespace(
    binance=Exchange, bybit=Exchange)


def strategy_bought_and_sold():
    # It sells only from a long position, so the fills came back to it.
    assert {"buy", "sell"} == {side for _, side, _ in Exchange.orders}


def stop_has_the_extra_parameter():
    class Stop(lrvx.Strategy):
        sent = False

        def on_trade(self, ctx, trade):
            if not self.sent:
                self.sent = self.stop_market("sell", trade.price - 1, 0.001)

    async def one_stop():
        async with BybitBroker("bybit") as broker:
            broker.add_strategy(Stop([await broker.add_symbol("BTC/USDT")]))
            await broker.run(streams=("trades",))

    try:
        asyncio.run(one_stop())
    except asyncio.CancelledError:
        pass
    kind, side, params = Exchange.orders[-1]
    assert (kind, params["triggerDirection"], params["triggerBy"]) == ("market", "below", "MarkPrice")


# The page: "blocks until cancelled". The stand-in cancels at its end.
RAISES = {"asyncio.run(main())": asyncio.CancelledError}
AFTER = {
    "asyncio.run(main())": strategy_bought_and_sold,
    "class BybitBroker(CcxtBroker):": stop_has_the_extra_parameter,
}
SKIP = {'contract = broker.exchange.market("DOGE/USDT:USDT")["contractSize"]  # 1000.0':
        "needs a connected exchange and a strategy"}

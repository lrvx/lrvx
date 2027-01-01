"""What a quantity of 1 is on the exchange.

An order for 100 DOGE of a strategy went to OKX as 100 contracts of 1000 DOGE, a
thousand times what its backtest had bought, and nothing said so. The broker
still sends the number as it is, and says at the start what it means there.
"""
from __future__ import annotations

import asyncio
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

from lrvx.ccxt import CcxtBroker  # noqa: E402
from test_ccxt_start_stop import Exchange, Session, play  # noqa: E402

DOGE, COIN = "DOGE/USDT:USDT", "BTC/USD:BTC"


def market(symbol, size=1.0, **fields):
    pair, _, settle = symbol.partition(":")
    base, quote = pair.split("/")
    contract = bool(settle)
    return {"precision": {"price": 0.01}, "type": "swap" if contract else "spot",
            "spot": not contract, "swap": contract, "contract": contract, "base": base,
            "quote": quote, "settle": settle or None,
            "contractSize": size if contract else None, **fields}


def exchange_with(**markets):
    x = Exchange(*markets)
    x.markets.update(markets)
    return x


def said_at_the_start(caplog, name, *markets):
    async def script(s):
        pass

    x = exchange_with(**{symbol: market(symbol, *rest, **fields)
                         for symbol, rest, fields in markets})
    play(script, x, exchange_id=name)
    return [r.getMessage() for r in caplog.records if "market_buy(1)" in r.getMessage()]


@pytest.mark.parametrize("name, symbol, size, unit", [
    ("okx", DOGE, 1000.0, "1000 DOGE"),
    ("okx", "BTC/USDT:USDT", 0.01, "0.01 BTC"),
    ("okx", COIN, 100.0, "100 USD"),
    ("gate", "BTC/USDT:USDT", "0.0001", "0.0001 BTC"),
    ("gateio", "BTC/USDT:USDT", 0.0001, "0.0001 BTC"),
    ("mexc", "PEPE/USDT:USDT", 10000000.0, "10000000 PEPE"),
    ("htx", "BTC/USDT:USDT", 0.000001, "0.000001 BTC"),
    ("binance", COIN, 100.0, "100 USD"),
    ("kucoinfutures", COIN, 1.0, "1 USD"),
    # Their contractSize is the smallest order and the contract, and the size is
    # in dollars whatever it says.
    ("bybit", COIN, 10.0, "1 USD"),
    ("deribit", COIN, 10.0, "1 USD")])
def test_the_start_says_what_a_quantity_of_one_is(name, symbol, size, unit, caplog):
    [text] = said_at_the_start(caplog, name, (symbol, [size], {}))
    assert text.startswith(f"ccxt broker: {name} does not count")
    assert f"market_buy(1) buys {unit} on {symbol}. " in text


@pytest.mark.parametrize("name, symbol, size, fields", [
    ("okx", "BTC/USDT", 1.0, {}),
    ("okx", "BTC/USDT", 1.0, {"settle": "USDT", "contractSize": 10.0}),
    ("okx", DOGE, 1.0, {}),
    ("okx", DOGE, None, {}),
    ("okx", COIN, None, {}),
    ("binance", "BTC/USDT:USDT", 1.0, {}),
    ("bybit", "BTC/USDT:USDT", 1.0, {}),
    ("deribit", "BTC/USDC:USDC", 0.001, {}),
    ("bitget", COIN, 1.0, {}),
    ("apex", "BTC/USDT:USDT", 0.001, {}),
    ("weex", "BTC/USDT:USDT", 0.001, {}),
    ("okx", COIN, 0.01, {"option": True}),
    ("gate", "ETH/USD:BTC", 0.001, {})],
    ids=lambda value: str(value) if isinstance(value, (str, float)) else "")
def test_nothing_is_said_where_it_is_a_coin_or_is_not_known(name, symbol, size, fields, caplog):
    assert said_at_the_start(caplog, name, (symbol, [size], fields)) == []


def test_one_message_names_the_symbols_it_is_about(caplog):
    [text] = said_at_the_start(
        caplog, "okx", (DOGE, [1000.0], {}), ("BTC/USDT", [], {}), ("ETH/USDT:USDT", [0.1], {}))
    assert f"buys 1000 DOGE on {DOGE}, 0.1 ETH on ETH/USDT:USDT. Fills" in text


def test_the_number_of_the_strategy_goes_out_as_it_is():
    async def script(s):
        s.strategy.limit_buy(0.1, 100.0)
        await asyncio.sleep(1)
        assert [order["amount"] for order in x.orders.values()] == [100.0]

    x = exchange_with(**{DOGE: market(DOGE, 1000.0)})
    play(script, x, exchange_id="okx")


def test_a_broker_that_only_records_says_nothing(caplog):
    class Recording(Session):
        async def start(self):
            await self.broker.add_symbol(DOGE)
            self.run = asyncio.create_task(self.broker.run(streams=("trades",), reconcile=False))
            await asyncio.sleep(0.01)

    async def script(s):
        pass

    play(script, session=Recording(
        exchange_with(**{DOGE: market(DOGE, 1000.0)}), {}, exchange_id="okx"))
    assert [r for r in caplog.records if "market_buy(1)" in r.getMessage()] == []


# ── XT ───────────────────────────────────────────────────────────────

XT_SWAP, XT_SIZE = "BTC/USDT:USDT", 0.0001


class XT(Exchange):
    """ccxt tells the sizes of an order that it was asked for in coins. It sends
    contracts, and contracts are what its stream tells of."""

    def __init__(self, symbol=XT_SWAP, **options):
        super().__init__(symbol, fill_market_at=None, **options)
        self.markets[symbol] = market(symbol, XT_SIZE)

    def _in_coins(self, o):
        size = self.markets[o["symbol"]]["contractSize"] or 1.0
        # On spot executedQty of a market buy is what it has cost.
        raw = o["filled"] * (1.0 if size != 1.0 else 30000.0)
        return {**o, "amount": o["amount"] * size, "filled": o["filled"] * size,
                "remaining": o["remaining"] * size,
                "info": {"origQty": str(o["amount"]), "executedQty": str(raw)}}

    async def fetch_order(self, oid, sym=None, params=None):
        return self._in_coins(await super().fetch_order(oid, sym, params))

    async def _list(self, *args):
        return [self._in_coins(o) for o in await super()._list(*args)]


@pytest.mark.parametrize("symbol", [XT_SWAP, "BTC/USDT"])
def test_a_fill_is_as_large_whoever_tells_of_it(symbol):
    async def script(s):
        order = s.strategy.limit_buy(30000.0, 100.0)
        await asyncio.sleep(1)
        x.fill_unseen("100", 40.0, 30000.0)
        await asyncio.sleep(100)
        assert x.asked > 0 and s.position == 40.0
        x.fill("100", 60.0, 30000.0)
        await asyncio.sleep(1)
        assert s.strategy.heard == [
            (order, "ACCEPTED"), (order, "PARTIALLY_FILLED", 40.0, 30000.0),
            (order, "FILLED", 60.0, 30000.0)]
        assert s.position == 100.0 and s.errors == []

    x = XT(symbol)
    play(script, x, exchange_id="xt")


@pytest.mark.parametrize("symbol", [XT_SWAP, "BTC/USDT"])
def test_a_lost_order_is_known_by_the_size_that_was_sent(symbol):
    async def script(s):
        x.loses = "the answer"
        order = s.strategy.limit_buy(30000.0, 100.0)
        await asyncio.sleep(5)
        x.loses = None
        assert s.strategy.heard == [(order, "ACCEPTED")]
        x.fill("100", 100.0, 30000.0)
        await asyncio.sleep(1)
        assert s.strategy.heard[1:] == [(order, "FILLED", 100.0, 30000.0)]
        assert s.position == 100.0

    x = XT(symbol)
    session = play(script, x, exchange_id="xt")
    assert session.errors == [(symbol, "RequestTimeout: POST timed out")]


def test_a_lost_order_found_by_cancel_all_has_the_size_that_was_sent():
    class Named(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            return {"clientOrderId": "mine"}

    async def script(s):
        x.loses = "the order"
        order = s.strategy.limit_buy(30000.0, 100.0)
        await asyncio.sleep(100)  # the search has ended
        x.loses = None
        x.fill_unseen(x.arrive(), 40.0, 30000.0)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert s.strategy.heard[0] == (order, "PARTIALLY_FILLED", 40.0, 30000.0)
        assert s.position == 40.0

    x = XT(lists=("fetchOpenOrders",))
    play(script, x, exchange_id="xt", broker=Named)

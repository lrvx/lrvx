"""cancel_all_orders() when the account has open orders the broker has not placed.

After a restart the orders of the run before are still on the exchange.
cancel_all_orders() sent nothing for them and said nothing, so a strategy that
starts with it believed that the book was clean.
"""
from __future__ import annotations

import asyncio
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import ExchangeError, NetworkError, OrderNotFound  # noqa: E402
from test_ccxt_start_stop import BTC, ETH, NEVER, Exchange as AnsweringExchange, play  # noqa: E402

PERP = "BTC/USDT:USDT"
# ccxt is not sure to give back the client order id of an order there.
NAMELESS = "mexc"


class Exchange(AnsweringExchange):
    """An account with orders of somebody else. Each is in one list, and a cancel
    of it has to have the params of that list."""

    def __init__(self, *symbols, **options):
        super().__init__(*symbols, **options)
        self.places = {}
        # call -> how long it takes to answer, if not `latency`.
        self.latencies = {}
        # id -> the error of its cancel.
        self.refuses = {}
        # Every request, in the order they were sent.
        self.log = []
        self.unified = False
        # How long its lists go on showing an order that has been cancelled.
        self.late = 0.0
        self.ended_at = {}
        # Whether its lists have the orders of the other symbols as well.
        self.shows_all = False

    def put(self, sym=BTC, *, where=None, needs=None, **fields):
        oid = self.book(sym, **fields)
        self.places[oid] = where or {}, needs or {}
        return oid

    async def _wait(self, call):
        assert not self.closed, f"{call} after the connection was closed"
        self.running += 1
        try:
            await asyncio.sleep(self.latencies.get(call, self.latency))
        finally:
            self.running -= 1

    async def cancel_order(self, oid, sym=None, params=None):
        self.log.append(("cancel", oid))
        if oid not in self.places:
            answer = await super().cancel_order(oid, sym, params)
            self.ended_at[oid] = asyncio.get_running_loop().time()
            return answer
        await self._wait("cancel")
        if oid in self.refuses:
            raise self.refuses[oid]
        if (params or {}) != self.places[oid][1]:
            raise ExchangeError(f"{oid} is not in {params}")
        self.orders[oid]["status"] = "canceled"
        self.ended_at[oid] = asyncio.get_running_loop().time()
        return dict(self.orders[oid])

    async def edit_order(self, *order):
        await self._wait("edit")
        return await super().edit_order(*order)

    async def _list(self, name, symbol, params):
        self.log.append(("list", symbol, dict(params or {})))
        return await super()._list(name, symbol, params)

    def _is_shown(self, name, symbol, params, order):
        ended = self.ended_at.get(order["id"], -1000.0)
        late = asyncio.get_running_loop().time() < ended + self.late
        if order["id"] not in self.places:
            return not params and (late or super()._is_shown(name, symbol, params, order))
        return ((order["status"] == "open" or late)
                and (self.shows_all or order["symbol"] in (symbol, None))
                and (params or {}) == self.places[order["id"]][0])

    async def is_uta_enabled(self):
        return self.unified

    def left(self):
        return [oid for oid, o in self.orders.items() if o["status"] == "open"]


@pytest.fixture
def said(caplog):
    """What the broker has written of the open orders, each message once."""
    def read():
        found = [r.getMessage() for r in caplog.records if "cancel_all_orders()" in r.getMessage()]
        caplog.clear()
        return found
    return read


def named(ids, sym=BTC, exchange_id="binance"):
    return ("ccxt broker: cancel_all_orders() cancels the orders that this broker has placed. "
            f"{exchange_id} has others open on {sym}, and they stay: {ids}. To cancel every order "
            'of the symbol on the account, pass cancel_all="account" to CcxtBroker')


async def rest(s, *prices, **how):
    """Limit orders to buy 1.0 of the strategy, on the book. Returns their ids."""
    orders = [s.strategy.limit_buy(price, 1.0, **how) for price in prices or (99.0,)]
    # The broker asks about the orders a few times after the stream has opened.
    await asyncio.sleep(100)
    s.exchange.log.clear()
    s.strategy.heard.clear()
    return orders


def heard(s):
    return [(order, status) for order, status, *_ in s.strategy.heard]


# The orders stay, and the log names them.

def test_the_orders_of_an_earlier_run_are_named(said):
    x = Exchange()
    old = [x.put(price=90.0), x.put(side="sell", price=110.0)]

    async def script(s):
        [order] = await rest(s)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.log == [("cancel", "102"), ("list", BTC, {})]
        assert heard(s) == [(order, "CANCELED")]
        assert x.left() == old
        assert said() == [named("100, 101")]
        assert s.errors == []

    play(script, x)


def test_they_are_named_once_for_each_symbol_in_a_run(said):
    x = Exchange(BTC, ETH)
    x.put(), x.put(ETH)

    async def script(s):
        for _ in range(3):
            s.strategy.cancel_all_orders(symbol=BTC)
            await asyncio.sleep(3)
        assert said() == [named("100")]
        s.strategy.cancel_all_orders(symbol=ETH)
        s.strategy.cancel_all_orders(symbol=ETH)
        await asyncio.sleep(3)
        assert said() == [named("101", ETH)]
        assert x.log == [("list", BTC, {}), ("list", ETH, {})]

    session = play(script, x)
    x.log.clear(), x.closed.clear(), x._queues.clear(), x._subscriptions.clear()

    async def again(s):
        s.strategy.cancel_all_orders(symbol=BTC)
        await asyncio.sleep(3)
        assert said() == [named("100")]

    play(again, session=session)


def test_nothing_is_said_of_a_book_with_no_other_orders(said):
    x = Exchange(BTC, ETH)
    x.put(ETH)
    x.shows_all = True

    async def script(s):
        await rest(s, 99.0, 98.0, symbol=BTC)
        s.strategy.cancel_all_orders(symbol=BTC)
        await asyncio.sleep(3)
        assert sorted(x.log[:2]) == [("cancel", "101"), ("cancel", "102")]
        assert x.log[2:] == [("list", BTC, {})]
        assert said() == [] and s.errors == []

    play(script, x)


@pytest.mark.parametrize("count, more", [(10, ""), (11, " and 1 more"), (13, " and 3 more")])
def test_ten_of_many_are_named(count, more, said):
    x = Exchange()
    ids = [x.put(price=90.0 - i) for i in range(count)]

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert said() == [named(", ".join(ids[:10]) + more)]

    play(script, x)


@pytest.mark.parametrize("echoes", [True, False], ids=["named", "nameless"])
def test_an_order_of_the_strategy_is_never_named(echoes, said):
    """One could not be cancelled, one is on its way, one is sent a moment later."""
    x = Exchange()
    x.fail_cancel = {"100"}
    exchange_id = "binance" if echoes else NAMELESS

    async def script(s):
        await rest(s)
        x.latencies["create"] = 5.0
        s.strategy.limit_buy(98.0, 1.0)
        await asyncio.sleep(0.05)
        s.strategy.cancel_all_orders()
        s.strategy.limit_buy(97.0, 1.0)
        await asyncio.sleep(1)
        assert x.log == [("cancel", "100"), ("list", BTC, {})]
        assert sorted(x.left()) == ["100", "101", "102"]
        assert said() == []
        await asyncio.sleep(10)
        assert x.left() == ["100", "102"]
        old = x.put(price=50.0)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        # Where nobody could tell whose they were, the broker asks again.
        assert said() == ([] if echoes else [named(old, exchange_id=NAMELESS)])

    play(script, x, exchange_id=exchange_id)


@pytest.mark.parametrize("error,lists", [(NetworkError("no answer"), 2), (ExchangeError("no"), 1)])
def test_a_failed_list_stops_no_cancel(error, lists, said):
    x = Exchange()
    x.put()
    x.fail_lists["fetchOpenOrders"] = error

    async def script(s):
        [order] = await rest(s)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert heard(s) == [(order, "CANCELED")]
        assert s.errors == [(BTC, "RuntimeError: binance has not shown every open order of BTC/USDT: "
                                  f"{type(error).__name__}: {error}")]
        x.fail_lists.clear()
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.log == [("cancel", "101")] + [("list", BTC, {})] * lists
        assert said() == [named("100")] * (lists - 1)

    play(script, x)


@pytest.mark.parametrize("says", [True, False])
def test_an_exchange_without_the_list_is_not_asked(says, said, monkeypatch):
    x = Exchange(lists=())
    x.put()
    if not says:
        x.has = None
        monkeypatch.delattr(AnsweringExchange.__mro__[1], "fetch_open_orders")

    async def script(s):
        await rest(s)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.log == [("cancel", "101")]
        assert said() == [] and s.errors == []

    play(script, x)


def test_on_stop_names_them_too(said):
    x = Exchange()
    x.put()

    async def script(s):
        await rest(s)

    s = play(script, x, {"on_stop": lambda s: s.cancel_all_orders()})
    assert x.log == [("cancel", "101"), ("list", BTC, {})]
    assert said() == [named("100")] and s.errors == []


def test_close_does_not_wait_for_the_list_for_ever(said):
    x = Exchange()
    x.put()
    x.latencies["list"] = NEVER

    async def script(s):
        await rest(s)

    s = play(script, x, {"on_stop": lambda s: s.cancel_all_orders()})
    assert x.left() == ["100"] and x.closed[0][1] == 0
    assert s.errors == [(BTC, "RuntimeError: the broker has closed before the exchange has shown "
                              "which orders are still open")]


# cancel_all="account": they are cancelled as well.

def test_the_orders_of_an_earlier_run_are_cancelled(said):
    x = Exchange(BTC, ETH)
    x.put(), x.put(side="sell", price=110.0), x.put(ETH)

    async def script(s):
        [order] = await rest(s, symbol=BTC)
        for _ in range(2):
            s.strategy.cancel_all_orders(symbol=BTC)
            await asyncio.sleep(3)
        assert x.log == [("cancel", "103"), ("list", BTC, {}), ("cancel", "100"), ("cancel", "101"),
                         ("list", BTC, {})]
        assert heard(s) == [(order, "CANCELED")]
        assert x.left() == ["102"]
        assert said() == [] and s.errors == []

    play(script, x, cancel_all="account")


def test_one_that_cannot_be_cancelled_does_not_keep_the_rest(said):
    x = Exchange()
    gone, kept, last = x.put(), x.put(), x.put()
    x.refuses = {gone: OrderNotFound("filled meanwhile"), kept: ExchangeError("not now")}

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == [gone, kept]
        assert s.errors == [(BTC, "RuntimeError: CANCEL_ALL: ccxt order 101, which this broker has "
                                  "not placed, is not cancelled: ExchangeError: not now")]

    play(script, x, cancel_all="account")


def test_without_a_list_the_strategy_is_told():
    x = Exchange(lists=())

    async def script(s):
        await rest(s)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.log == [("cancel", "100")]
        assert s.errors == [(BTC, "RuntimeError: CANCEL_ALL: binance has no list of open orders, so "
                                  "only those that this broker has placed are cancelled")]

    play(script, x, cancel_all="account")


@pytest.mark.parametrize("echoes", [True, False], ids=["named", "nameless"])
@pytest.mark.parametrize("create", [0.0, 0.05, 0.15, 0.25, 1.0, 9.0])
@pytest.mark.parametrize("pause", [0.0, 0.05, 0.12, 0.22])
def test_an_order_sent_after_it_stays(create, pause, echoes):
    """Whenever the exchange answers the placement and the list."""
    x = Exchange()
    x.put(price=90.0)
    x.latencies["create"] = create

    async def script(s):
        await rest(s)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(pause)
        new = s.strategy.limit_buy(95.0, 1.0)
        await asyncio.sleep(20)
        assert x.left() == ["102"]
        assert [status for order, status in heard(s) if order == new] == ["ACCEPTED"]
        assert s.errors == []

    play(script, x, cancel_all="account", exchange_id="binance" if echoes else NAMELESS)


@pytest.mark.parametrize("side", ["buy", None])
def test_one_like_an_order_sent_after_it_stays_too(side, said):
    x = Exchange()
    x.latencies["create"] = 5.0
    x.put(price=95.0, age=1.0, side=side)
    x.put(price=90.0)

    async def script(s):
        s.strategy.cancel_all_orders()
        s.strategy.limit_buy(95.0, 1.0)
        await asyncio.sleep(3)
        assert x.left() == ["100", "102"]
        assert said() == [
            "ccxt broker: cancel_all_orders() leaves these orders open on BTC/USDT: 100, 102. The "
            "strategy may have sent them after it"]
        await asyncio.sleep(5)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == [] and said() == []

    play(script, x, cancel_all="account", exchange_id=NAMELESS)


def test_while_an_order_sent_after_it_is_replaced_the_others_stay(said):
    x = Exchange()
    x.put(price=90.0)
    x.latencies.update(list=1.0, edit=5.0)

    async def script(s):
        s.strategy.cancel_all_orders()
        order = s.strategy.limit_buy(95.0, 1.0)
        await asyncio.sleep(0.5)
        s.strategy.modify_order(order, 96.0, 1.0)
        await asyncio.sleep(3)
        assert "100" in x.left() and len(said()) == 1
        await asyncio.sleep(5)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == [] and s.errors == []

    play(script, x, cancel_all="account")


def test_what_a_stop_of_the_strategy_may_have_placed_stays(said):
    """The cancel of the stop has failed: it may have triggered."""
    x = Exchange(PERP)
    x.fail_cancel = {"100"}

    async def script(s):
        s.strategy.stop_limit("sell", 90.0, 89.0, 1.0)
        await asyncio.sleep(100)
        like = x.put(PERP, side="sell", price=89.0)
        other = x.put(PERP, side="sell", price=88.0)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == ["100", like] and other not in x.left()
        assert len(said()) == 1

    play(script, x, cancel_all="account")


@pytest.mark.parametrize("mode", ["own", "account"])
@pytest.mark.parametrize("create", [0.15, 5.0])
def test_an_order_on_its_way_is_cancelled_once(mode, create, said):
    """The exchange lists it before it has answered the placement."""
    x = Exchange()
    x.latencies["create"] = create

    async def script(s):
        order = s.strategy.limit_buy(95.0, 1.0)
        await asyncio.sleep(0.05)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(10)
        assert x.log.count(("cancel", "100")) == 1
        assert heard(s) == [(order, "ACCEPTED"), (order, "CANCELED")]
        assert s.errors == [] and said() == []

    play(script, x, cancel_all=mode)


def test_one_like_an_order_sent_before_it_is_cancelled():
    x = Exchange()
    x.latencies["create"] = 5.0
    x.put(price=95.0)

    async def script(s):
        order = s.strategy.limit_buy(95.0, 1.0)
        await asyncio.sleep(0.05)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert "100" not in x.left()
        await asyncio.sleep(5)
        assert x.left() == []
        assert heard(s)[-1] == (order, "CANCELED")

    play(script, x, cancel_all="account", exchange_id=NAMELESS)


def test_an_order_without_a_symbol_is_of_the_one_it_was_asked_for():
    x = Exchange()
    x.put(None)

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == [] and s.errors == []

    play(script, x, cancel_all="account")


def test_one_that_the_stream_has_told_of_is_still_somebody_elses(said):
    x = Exchange()
    other = x.put(price=90.0)

    async def script(s):
        await rest(s)
        x.push(other)
        await asyncio.sleep(1)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == [other] and said() == [named(other)]

    play(script, x)


@pytest.mark.parametrize("sym, count", [(BTC, 20), (BTC, 45), (BTC, 120), (PERP, 45)])
def test_more_orders_than_the_list_shows_at_once(sym, count):
    """On PERP the list of the stops is asked for as well, and has none."""
    x = Exchange(sym)
    x.page, x.apart["trigger"] = 20, sym == PERP
    ids = [x.put(sym, price=90.0 - i / 8) for i in range(count)]
    x.refuses = {ids[-1]: ExchangeError("not now")}

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(60)
        assert x.left() == ids[-1:]
        assert len(s.errors) == 1

    play(script, x, cancel_all="account")


def test_a_list_that_still_shows_the_cancelled_orders():
    x = Exchange()
    x.page, x.late = 20, 0.5
    ids = [x.put(price=90.0 - i / 8) for i in range(50)]

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(60)
        assert x.left() == []
        assert sorted(oid for call, oid, *_ in x.log if call == "cancel") == sorted(ids)
        assert s.errors == []

    play(script, x, cancel_all="account")


def test_a_list_full_of_what_cannot_be_cancelled():
    x = Exchange()
    x.page = 20
    x.refuses = {x.put(): ExchangeError("not now") for _ in range(25)}

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(60)
        assert len(s.errors) == 20
        assert [entry[0] for entry in x.log].count("list") == 3

    play(script, x, cancel_all="account")


def test_a_list_full_of_the_orders_of_the_strategy():
    """They are cancelled and still shown, and hide the one behind them."""
    x = Exchange()
    x.page, x.late, x.latencies["cancel"] = 20, 0.5, 0.0
    x.put(price=80.0)

    async def script(s):
        await rest(s, *(99.0 - i / 8 for i in range(20)))
        s.strategy.cancel_all_orders()
        await asyncio.sleep(60)
        assert x.left() == []

    play(script, x, cancel_all="account")


def test_it_ends_while_somebody_goes_on_placing_orders():
    x = Exchange()
    cancel_order = x.cancel_order

    async def another(oid, *args):
        x.put()
        return await cancel_order(oid, *args)

    x.cancel_order = another
    for _ in range(20):
        x.put()

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(1000)
        assert s.errors == [(BTC, "RuntimeError: CANCEL_ALL: binance goes on showing orders that "
                                  "this broker has not placed, after 1000 of them")]

    play(script, x, cancel_all="account")


@pytest.mark.parametrize("sym", [BTC, ETH])
def test_a_replace_that_is_cancelled_or_of_another_symbol_keeps_nothing(sym):
    x = Exchange(BTC, ETH)
    x.put()
    x.latencies["edit"] = 60.0

    async def script(s):
        [order] = await rest(s, symbol=sym)
        s.strategy.modify_order(order, 98.0, 1.0)
        await asyncio.sleep(1)
        s.strategy.cancel_all_orders(symbol=BTC)
        await asyncio.sleep(3)
        assert "100" not in x.left() and s.errors == []

    play(script, x, cancel_all="account")


def test_an_order_sent_for_another_symbol_keeps_nothing(said):
    x = Exchange(BTC, ETH)
    x.put(None, price=95.0)
    x.latencies["create"] = 60.0

    async def script(s):
        s.strategy.cancel_all_orders(symbol=BTC)
        s.strategy.limit_buy(95.0, 1.0, symbol=ETH)
        await asyncio.sleep(3)
        assert x.left() == ["101"] and said() == []

    play(script, x, cancel_all="account", exchange_id=NAMELESS)


@pytest.mark.parametrize("state", [
    {"info": {"algoId": "100", "algoStatus": "TRIGGERED"}}, {"status": "canceled"}],
    ids=["triggered", "canceled"])
def test_a_stop_that_is_over_or_to_be_cancelled_keeps_nothing(state, said):
    x = Exchange(PERP)

    async def script(s):
        s.strategy.stop_limit("sell", 90.0, 89.0, 1.0)
        await asyncio.sleep(100)
        x.orders["100"].update(state)
        x.push("100")
        await asyncio.sleep(1)
        like = x.put(PERP, side="sell", price=89.0)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert like not in x.left() and said() == []

    play(script, x, cancel_all="account")


# Waiting stops are in lists of their own on many exchanges.

T, TRAIL, CLOSING = {"trigger": True}, {"trailing": True}, {"stopLossTakeProfit": True}
OKX = [({**T, "ordType": kind}, T) for kind in ("trigger", "conditional", "oco")] + [(TRAIL, TRAIL)]
LISTS = {
    ("okx", BTC): OKX, ("okx", PERP): OKX, ("okxus", BTC): OKX, ("myokx", BTC): OKX,
    ("bitget", BTC): [(T, T)],
    ("bitget", PERP): [(T, T), ({**T, "planType": "profit_loss"}, T), (TRAIL, TRAIL)],
    ("htx", PERP): [(T, T), (CLOSING, CLOSING), (TRAIL, TRAIL)],
    ("xt", PERP): [(T, T), (CLOSING, CLOSING), (TRAIL, TRAIL)],
    ("blofin", PERP): [(T, T), ({"tpsl": True}, {"tpsl": True})],
    ("dydx", PERP): [({"status": "UNTRIGGERED"}, T)],
    ("binance", PERP): [(T, T)], ("gate", BTC): [(T, T)], ("gate", PERP): [(T, T)],
    ("mexc", PERP): [(T, T)], ("woo", BTC): [(T, T)], ("kucoin", BTC): [(T, T)],
    ("bybit", BTC): [(T, T)], ("bybit", PERP): [(T, {})], ("backpack", BTC): [(T, {})],
    ("kucoinfutures", PERP): [(T, {})],
}
NO_LIST_APART = [("binance", BTC), ("htx", BTC), ("xt", BTC), ("kraken", BTC), ("mexc", BTC)]


@pytest.mark.parametrize("mode", ["own", "account"])
@pytest.mark.parametrize("exchange_id,sym", LISTS, ids=" ".join)
def test_stops_are_looked_for_where_they_are(exchange_id, sym, mode, said):
    x = Exchange(sym)
    x.apart["trigger"] = True
    ids = [x.put(sym)] + [x.put(sym, where=where, needs=needs)
                          for where, needs in LISTS[exchange_id, sym]]

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert s.errors == []
        assert x.log[:len(ids)] == [("list", sym, {})] + [
            ("list", sym, where) for where, _ in LISTS[exchange_id, sym]]
        assert x.left() == (ids if mode == "own" else [])
        assert said() == ([named(", ".join(ids), sym, exchange_id)] if mode == "own" else [])

    play(script, x, exchange_id=exchange_id, cancel_all=mode)


@pytest.mark.parametrize("exchange_id,sym", NO_LIST_APART, ids=" ".join)
def test_one_list_is_asked_for_where_there_is_one(exchange_id, sym):
    x = Exchange(sym)

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.log == [("list", sym, {})]

    play(script, x, exchange_id=exchange_id)


def test_a_stop_of_a_position_on_bitget_is_cancelled_by_its_own_name():
    x = Exchange(PERP)
    x.put(PERP, where=T, needs=T, info={"planType": "normal_plan"})
    plans = {**T, "planType": "profit_loss"}
    x.put(PERP, where=plans, needs={**T, "planType": "pos_loss"}, info={"planType": "pos_loss"})

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == [] and s.errors == []

    play(script, x, exchange_id="bitget", cancel_all="account")


@pytest.mark.parametrize("exchange_id,sym", [("kucoin", BTC), ("kucoinfutures", PERP),
                                             ("bitget", PERP)], ids=" ".join)
def test_a_unified_account(exchange_id, sym):
    x = Exchange(sym)
    x.unified, x.apart["trigger"] = True, True
    x.put(sym)
    if exchange_id == "bitget":
        x.options = {"uta": True}
        x.put(sym, where=T, needs=T)

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == [] and s.errors == []
        assert [entry for entry in x.log if entry[0] == "list"] == [("list", sym, {})] + (
            [("list", sym, T)] if exchange_id == "bitget" else [])

    play(script, x, exchange_id=exchange_id, cancel_all="account")


def test_a_list_that_fails_does_not_hide_the_others():
    x = Exchange(PERP)
    x.apart["trigger"] = True
    x.put(PERP)
    stop = x.put(PERP, where=T, needs=T)
    _list = x._list

    async def only_stops(name, symbol, params):
        if not params:
            raise NetworkError("no answer")
        return await _list(name, symbol, params)

    x._list = only_stops

    async def script(s):
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert x.left() == ["100"] and stop not in x.left()
        assert s.errors == [(PERP, "RuntimeError: binance has not shown every open order of "
                                   f"{PERP}: NetworkError: no answer")]

    play(script, x, cancel_all="account")


# An order of this broker whose placement got no answer, found too late.

@pytest.mark.parametrize("mode", ["own", "account"])
def test_a_lost_order_that_turns_up_is_cancelled_as_its_own(mode, said):
    x = Exchange(lists=("fetchOpenOrders",))
    x.loses = "the order"

    async def script(s):
        order = s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(100)  # the search has ended
        assert heard(s) == []
        x.loses = None
        x.arrive()
        s.errors.clear()
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert heard(s) == [(order, "ACCEPTED"), (order, "CANCELED")]
        assert x.left() == [] and said() == [] and s.errors == []

    play(script, x, cancel_all=mode)


@pytest.mark.parametrize("mode", ["own", "account"])
def test_a_lost_order_sent_after_it_stays(mode, said):
    x = Exchange(lists=("fetchOpenOrders",))

    async def script(s):
        await rest(s)
        x.latencies["cancel"] = 60.0
        s.strategy.cancel_all_orders()
        await asyncio.sleep(1)
        x.loses = "the order"
        order = s.strategy.limit_buy(98.0, 1.0)
        await asyncio.sleep(50)
        x.loses, x.latencies["cancel"] = None, 0.1
        x.arrive()
        await asyncio.sleep(20)
        assert heard(s)[-1] == (order, "ACCEPTED")
        assert len(x.left()) == 1 and said() == []

    play(script, x, cancel_all=mode)


@pytest.mark.parametrize("value", ["all", "", None, True])
def test_another_word_is_refused(value):
    with pytest.raises(ValueError, match="cancel_all must be 'own' or 'account'"):
        CcxtBroker("binance", cancel_all=value)

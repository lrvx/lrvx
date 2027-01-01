"""Positions that an exchange does not tell of unless it is asked for them.

fetch_positions() of ccxt without a symbol answers with the contracts margined in
USDT on some exchanges, and on a few it needs more than the symbol to answer with
the others. A strategy that trades one of those started at zero with a position on
the account, and could open a second one.
"""
from __future__ import annotations

import asyncio
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

from support.fake_ccxt import RequestTimeout  # noqa: E402
from test_ccxt_contract_sizes import market  # noqa: E402
from test_ccxt_initial_position import legs, started  # noqa: E402
from test_ccxt_start_stop import Exchange, Trader, play  # noqa: E402

USDT, USDC, COIN = "BTC/USDT:USDT", "BTC/USDC:USDC", "BTC/USD:BTC"
DATED = "BTC/USDT:USDT-270326"
OPTION = "BTC/USDT:USDT-270326-100000-C"
BUILDER = "XYZ-TSLA/USDC:USDC"


def contract(sym):
    settle, _, dated = sym.partition(":")[2].partition("-")
    inverse, option = settle == "BTC", sym.endswith("-C")
    return {**market(sym), "symbol": sym, "settle": settle, "linear": not inverse,
            "inverse": inverse, "swap": not dated, "future": bool(dated) and not option,
            "option": option, "baseName": "xyz:TSLA" if sym == BUILDER else "BTC"}


def by_symbol(market, params):
    return params == {}


def by_sub_type(market, params):
    """The symbol does not choose between linear, inverse and options, as in ccxt."""
    if market["option"] or "method" in params:
        return market["option"] and params == {"method": "option"}
    return (params.get("subType") == "inverse") == market["inverse"]


def by_settle(market, params):
    return params.get("settle") == market["settle"].lower()


# What each needs to tell of a contract that it leaves out, and those it tells of
# unasked.
NEEDS = {
    "binance": (by_sub_type, {USDT, USDC, DATED}),
    "bingx": (by_symbol, {USDT, USDC, DATED}),
    "bitget": (by_symbol, {USDT, DATED}),
    "bybit": (by_symbol, {USDT, DATED}),
    "bybiteu": (by_symbol, {USDT, DATED}),
    "bybitid": (by_symbol, {USDT, DATED}),
    "gate": (by_settle, {USDT}),
    "gateio": (by_settle, {USDT}),
    "gateeu": (by_settle, {USDT}),
    "htx": (by_symbol, {USDT, USDC, DATED}),
    "huobi": (by_symbol, {USDT, USDC, DATED}),
    "phemex": (by_symbol, {USDT, DATED}),
    "xt": (by_sub_type, {USDT, USDC, DATED}),
}
each = pytest.mark.parametrize("name", NEEDS)


class ArgumentsRequired(Exception):
    pass


class Partial(Exchange):
    def __init__(self, name, *symbols):
        super().__init__(*symbols)
        self.markets = {sym: contract(sym) for sym in symbols}
        self.answers_when, self.told_unasked = NEEDS.get(name, (by_symbol, set(symbols)))
        self.asked = []
        self.fail_symbol = None

    async def fetch_positions(self, symbols=None, params={}):
        self.asked.append((symbols, params))
        await self._wait("positions")
        if symbols is None:
            if self.told_unasked is None:
                raise ArgumentsRequired("requires a symbol")
            return [dict(p) for p in self.positions if p["symbol"] in self.told_unasked]
        assert len(symbols) == 1, "Bybit takes one"
        if self.fail_symbol:
            raise self.fail_symbol
        return [dict(p) for p in self.positions if p["symbol"] in symbols
                and self.answers_when(self.markets[p["symbol"]], params)]


def start(name, x, script=started, **options):
    return play(script, x, exchange_id=name, **{"reconcile": True, **options})


def positions(s):
    return [s.strategy.position(sym) for sym in s.strategy.symbols]


@each
@pytest.mark.parametrize("sym", [USDT, USDC, COIN, DATED])
def test_the_strategy_starts_with_the_position_of_the_account(name, sym):
    read = []

    class Reader(Trader):
        def on_start(self):
            read.append(self.position(self.symbols[0]))

    x = Partial(name, sym)
    x.positions = legs(("short", 2.0), sym=sym)
    s = start(name, x, trader=Reader)
    assert (read, positions(s), s.errors) == ([-2.0], [-2.0], [])


@each
def test_each_symbol_that_is_left_out_is_asked_for(name):
    x = Partial(name, USDT, USDC, COIN)
    x.positions = [leg for sym, size in ((USDT, 1.0), (USDC, 2.0), (COIN, 3.0))
                   for leg in legs(("long", size), sym=sym)]
    s = start(name, x)
    assert (positions(s), s.errors) == ([1.0, 2.0, 3.0], [])


@each
@pytest.mark.parametrize("sym", [USDC, COIN])
def test_a_position_that_is_still_there_stays_after_a_second_run(name, sym):
    x = Partial(name, sym)

    async def script(s):
        await asyncio.sleep(1)
        s.strategy.market_buy(1.0)
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", 1.0), sym=sym)
        await s.start()
        await asyncio.sleep(10)
        assert positions(s) == [1.0]

    assert start(name, x, script).errors == []


@each
@pytest.mark.parametrize("sym", [USDC, COIN])
def test_a_position_opened_by_hand_is_seen_at_a_second_run(name, sym):
    x = Partial(name, sym)

    async def script(s):
        await asyncio.sleep(1)
        await s.cancel_run()
        x.positions = legs(("long", 1.0), sym=sym)
        await s.start()
        await asyncio.sleep(10)
        assert positions(s) == [1.0]

    (where, text), = start(name, x, script).errors
    assert where == sym and "the strategy holds 0 in" in text and "there is no on_fill" in text


@each
def test_a_flat_contract_margined_in_usdt_costs_no_request(name):
    x = Partial(name, USDT)
    assert start(name, x).errors == []
    assert x.asked == [(None, {})]


OTHERS = [("hyperliquid", BUILDER, by_symbol, {USDC}), ("hashkey", USDT, by_symbol, None),
          ("binance", OPTION, by_sub_type, {USDT, USDC, DATED}),
          ("bybit", OPTION, by_symbol, {USDT, DATED})]


@pytest.mark.parametrize("name, sym, answers_when, told", OTHERS)
def test_what_a_few_leave_out_besides(monkeypatch, name, sym, answers_when, told):
    """Markets of a builder on Hyperliquid, options, and all there is on HashKey."""
    monkeypatch.setitem(NEEDS, name, (answers_when, told))
    x = Partial(name, sym)
    x.positions = legs(("long", 2.0), sym=sym)

    async def script(s):
        await asyncio.sleep(1)
        assert positions(s) == [2.0]
        await s.cancel_run()
        await s.start()
        await asyncio.sleep(10)
        assert positions(s) == [2.0]

    assert start(name, x, script).errors == []


def test_the_other_markets_of_hyperliquid_are_not_asked_for():
    x = Partial("hyperliquid", USDC)
    assert start("hyperliquid", x).errors == []
    assert x.asked == [(None, {})]


def test_an_exchange_that_tells_of_all_is_asked_once():
    x = Partial("okx", USDT, USDC, COIN)
    assert start("okx", x).errors == []
    assert x.asked == [(None, {})]


def test_a_symbol_the_exchange_does_not_answer_for():
    x = Partial("bybit", USDT, USDC)
    x.positions = legs(("long", 1.0), sym=USDT) + legs(("long", 2.0), sym=USDC)
    x.fail_symbol = RequestTimeout("no answer")
    s = start("bybit", x)
    assert positions(s) == [1.0, 0.0]
    assert s.errors == [("positions", "RequestTimeout: no answer")]

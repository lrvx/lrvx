"""What CcxtBroker sends to place and to change a stop, a take-profit or a trailing order.

ccxt has no one way to ask for them. The same order is ``stopLossPrice`` on one
exchange, ``triggerPrice`` with a direction on another and ``triggerPrice`` alone on
a third, where the exchange guesses the direction from the last price. An exchange
that is asked in the way of another one takes a take-profit for a stop, or drops the
condition and trades at once. So the tables below say for every exchange what
``create_order`` and ``edit_order`` get, and which orders the broker has to refuse
itself, before anything is sent.

The last price is 100 unless a test sets another. An order is named by three words,
as "take limit sell"; it waits for 105.25 if the price has to rise to it, and for
94.75 if it has to fall.
"""
from __future__ import annotations

import asyncio
import itertools
import os
import re
import sys
import time
from collections.abc import Callable
from dataclasses import dataclass, replace
from decimal import Decimal
from types import SimpleNamespace
from typing import NamedTuple
from unittest import mock

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
import test_ccxt_unknown_placement as placement  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support import own_levels  # noqa: E402
from support.fake_ccxt import (  # noqa: E402
    CLIENT_ID_FORMS, ConditionalExchange, NetworkError, flag_of, listing)
from test_ccxt_conditional_orders import Story  # noqa: E402

SPOT, SWAP = "BTC/USDT", "BTC/USDT:USDT"
RISE, FALL = 105.25, 94.75


# ── orders ───────────────────────────────────────────────────────────


@dataclass(frozen=True)
class Order:
    what: str  # "stop" or "take"
    type_: str  # "market" or "limit"
    side: str
    level: float
    limit: float | None
    reduce_only: bool = False

    @property
    def rises(self):
        """Whether the price has to rise to the level."""
        return (self.what == "take") == (self.side == "sell")

    @property
    def words(self):
        return {self.what, self.type_, self.side, "reduce" if self.reduce_only else "open"}

    def __str__(self):
        return f"{self.what} {self.type_} {self.side}" + " reduce" * self.reduce_only

    def beyond(self, distance):
        """The same order with a level further from the last price, or nearer."""
        return replace(self, level=self.level + (distance if self.rises else -distance))


def order(words, reduce_only=False, **prices):
    what, type_, side = words.split()
    level = RISE if (what == "take") == (side == "sell") else FALL
    limit = None if type_ == "market" else level + (0.5 if side == "buy" else -0.5)
    return replace(Order(what, type_, side, level, limit, reduce_only), **prices)


KINDS = [" ".join(words) for words in itertools.product(
    ("stop", "take"), ("market", "limit"), ("buy", "sell"))]


# ── how each exchange is told of the level ───────────────────────────


def by_name(o):
    return {"stopLossPrice" if o.what == "stop" else "takeProfitPrice": o.level}


def trigger(o):
    return {"triggerPrice": o.level}


def above_below(o):
    return {"triggerPrice": o.level, "triggerDirection": "above" if o.rises else "below"}


def up_down(o):
    return {"triggerPrice": o.level, "triggerDirection": "up" if o.rises else "down"}


def stop_up_down(o):
    return {"triggerPrice": o.level, "stop": "up" if o.rises else "down"}


def operator(o):
    return {"stopPrice": o.level, "operator": "gte" if o.rises else "lte"}


def fill_price(o):
    return {"triggerPrice": o.level, "triggerType": "fill_price"}


def condition_of_bitopro(o):
    return {"triggerPrice": o.level, "condition": ">=" if o.rises else "<="}


def entry_loss(o):
    return {"triggerPrice": o.level, "stop": "entry" if o.rises else "loss"}


def ascending_descending(o):
    return {"triggerPrice": o.level, "triggerDirection": "ascending" if o.rises else "descending"}


def condition_of_weex(o):
    """To close a position the exchange has orders of its own; a take-profit that opens
    one is the same order for the other position."""
    if o.reduce_only:
        return by_name(o)
    if o.what == "stop":
        return trigger(o)
    return {**by_name(o), "positionSide": "LONG" if o.side == "buy" else "SHORT"}


def entrust_type(o):
    return {"triggerPrice": o.level, "entrustType": {
        "stop market": "STOP_MARKET", "stop limit": "STOP",
        "take market": "TAKE_PROFIT_MARKET", "take limit": "TAKE_PROFIT"}[f"{o.what} {o.type_}"]}


def condition_of_lighter(o):
    return {**by_name(o), **({"orderExpiry": -1} if o.type_ == "market" else {})}


def condition_of_nado(o):
    return {**by_name(o), **({"timeInForce": "IOC"} if o.type_ == "market" else {})}


def native_type(o):
    return {"triggerPrice": o.level, "type": f"{o.what}_{o.type_}",
            **({"reduce_only": True} if o.reduce_only else {})}


def condition_of_cex(o):
    return {"triggerPrice": o.level, "orderType": {"market": "Stop", "limit": "StopLimit"}[o.type_]}


def aux_price(o):
    if o.type_ == "limit":
        return {"triggerPrice": o.level, "orderType": "STOP_LIMIT", "tif": "GTC"}
    return {"triggerPrice": o.level, "auxPrice": o.level, "tif": "GTC"}


def flags_of_paradex(o):
    side = "STOP_CONDITION_ABOVE_TRIGGER" if o.rises else "STOP_CONDITION_BELOW_TRIGGER"
    return {"triggerPrice": o.level, "flags": ["REDUCE_ONLY", side] if o.reduce_only else [side]}


def also(condition, **more):
    return lambda o: {**condition(o), **more}


# ── the type of the order and the price of a market one ──────────────


def types(**names):
    """The types of the exchange for a stop and for a take-profit: "market limit"."""
    def name(o):
        return names[o.what].split()[o.type_ == "limit"]
    return name


always_limit = types(stop="limit limit", take="limit limit")
stop_types = types(stop="stop_market stop_limit")


def the_level(o):
    """ccxt adds the slippage to it."""
    return o.level


def five_percent_worse(o):
    """A market order that the exchange does not fill at a worse price."""
    return pytest.approx(o.level * (1.05 if o.side == "buy" else 0.95), abs=1e-7)


# ── what an edit gets: type (None for that of the placement), params ─


def as_placed(condition):
    return lambda o: (None, condition(o))


def edit_with(name, **more):
    return lambda o: (None, {name: o.level, **more})


def edit_of_binance(o):
    type_ = {"stop": "stop_loss", "take": "take_profit"}[o.what]
    return type_ + "_limit" * (o.type_ == "limit"), {"stopPrice": o.level}


def edit_of_okx(o):
    price = "newSlOrdPx" if o.what == "stop" else "newTpOrdPx"
    return "conditional", {**by_name(o), price: -1 if o.limit is None else o.limit}


def edit_of_deribit(o):
    """The exchange takes the absence of reduce_only for a no."""
    return None, {"trigger_price": o.level, **({"reduce_only": True} if o.reduce_only else {})}


# ── the tables ───────────────────────────────────────────────────────


class Row(NamedTuple):
    condition: Callable
    # What cannot be placed: an order that all the words of one of these describe.
    # "open" is an order that is not reduce-only.
    refuses: tuple = ()
    # Whether the level is compared with the last price: the request does not say
    # from which side the price comes.
    compares: bool = False
    edit: Callable | None = None
    # What cannot be changed, beside what cannot be placed.
    keeps: tuple = ()
    type: Callable = types(stop="market limit", take="market limit")
    market_price: Callable | None = None

    def takes(self, o):
        return not any(set(words.split()) <= o.words for words in self.refuses)

    def changes(self, o):
        return self.edit is not None and not any(
            set(words.split()) <= o.words for words in self.keeps)

    def asks_last_price(self, o):
        return self.compares

    def price(self, o):
        return self.market_price(o) if o.limit is None and self.market_price else o.limit


OKX, BYBIT = "okx okxus myokx", "bybit bybiteu bybitid"
# The exchange, or ccxt, has a stop there and no take-profit.
STOP_ONLY = Row(trigger, refuses=("take",), compares=True)
STOP_LIMIT_ONLY = STOP_ONLY._replace(refuses=("take", "market"))
OF_GEMINI = STOP_LIMIT_ONLY._replace(edit=as_placed(trigger))
OF_BITFINEX = Row(trigger, refuses=("take",), edit=edit_with("triggerPrice"))
OF_HITBTC = Row(trigger, type=types(stop="market limit", take="takeProfitMarket takeProfitLimit"))
OF_HYPERLIQUID = Row(by_name, edit=as_placed(by_name), market_price=the_level)
OF_DERIBIT = Row(by_name, edit=edit_of_deribit)
OF_BACKPACK = Row(trigger, compares=True, edit=as_placed(trigger))
OF_PARADEX = Row(flags_of_paradex, edit=edit_with("triggerPrice"))
OF_LIGHTER = Row(condition_of_lighter, edit=as_placed(by_name), market_price=five_percent_worse)
OF_NADO = Row(condition_of_nado, type=always_limit, market_price=five_percent_worse)
NEEDS_A_PRICE = Row(by_name, market_price=five_percent_worse)
OF_PACIFICA = STOP_ONLY._replace(type=stop_types)
OF_INTERACTIVE_BROKERS = Row(aux_price, refuses=("take",), compares=True, edit=as_placed(aux_price))
OF_COINBASE_INTERNATIONAL = Row(native_type, edit=edit_of_deribit)

TABLES = {SPOT: {
    "binance binanceus": Row(by_name, edit=edit_of_binance),
    "aster": Row(by_name, edit=as_placed(by_name)),
    "kucoin cryptocom": Row(by_name),
    "kraken": Row(by_name, edit=as_placed(by_name)),
    OKX: Row(also(by_name, tdMode="cash"), edit=edit_of_okx),
    "gate gateeu": Row(by_name, refuses=("market buy",)),
    "coinbase": Row(by_name, refuses=("market",)),
    BYBIT: Row(trigger, compares=True, edit=edit_with("triggerPrice")),
    "bitget": Row(fill_price, refuses=("market buy",), compares=True,
                  edit=edit_with("triggerPrice")),
    "bingx": Row(trigger, refuses=("market buy",), compares=True, edit=as_placed(trigger)),
    "whitebit": Row(trigger, refuses=("take", "market buy"), edit=edit_with("triggerPrice")),
    "woo": STOP_ONLY._replace(edit=edit_with("triggerPrice")),
    "phemex": Row(trigger, edit=edit_with("triggerPrice"),
                  type=types(stop="market limit", take="MarketIfTouched LimitIfTouched")),
    "hyperliquid": OF_HYPERLIQUID,
    "poloniex": STOP_ONLY._replace(refuses=("take", "market buy")),
    "bitfinex": OF_BITFINEX,
    "htx": Row(operator, refuses=("market",)),
    "hitbtc bequant": OF_HITBTC,
    "deepcoin": Row(also(trigger, tdMode="cash"), refuses=("market buy",), compares=True),
    "backpack": OF_BACKPACK,
    "bitvavo": Row(by_name, edit=edit_with("triggerPrice")),
    "bitopro": Row(condition_of_bitopro, refuses=("market",),
                   type=types(stop="- stop_limit", take="- stop_limit")),
    "coinbaseexchange": Row(entry_loss, refuses=("market",), edit=as_placed(entry_loss)),
    "coinbaseinternational": OF_COINBASE_INTERNATIONAL._replace(refuses=("take", "market")),
    "nado": OF_NADO,
    "cex": Row(condition_of_cex, refuses=("take",), compares=True),
    "gemini": OF_GEMINI,
    "deribit": OF_DERIBIT,
    "derive": NEEDS_A_PRICE,
    "lighter": OF_LIGHTER,
    "paradex": OF_PARADEX,
    "interactivebrokers": OF_INTERACTIVE_BROKERS,
    "alpaca": STOP_LIMIT_ONLY._replace(edit=edit_with("triggerPrice")),
    "bit2me bullish": STOP_LIMIT_ONLY,
    "foxbit": STOP_ONLY._replace(type=stop_types),
    "blockchaincom ascendex oxfun": STOP_ONLY,
    "hollaex": STOP_ONLY._replace(edit=as_placed(trigger)),
    "ndax": STOP_ONLY._replace(condition=also(trigger, PegPriceType=1)),
    "pacifica": OF_PACIFICA,
    "exmo": STOP_ONLY._replace(refuses=("take", "limit")),
    "okcoin": Row(by_name),
}, SWAP: {
    "binance binanceusdm binancecoinm cryptocom bydfi": Row(by_name),
    "aster": Row(by_name, edit=as_placed(by_name)),
    OKX: Row(by_name, edit=edit_of_okx),
    "gate gateeu": Row(by_name, edit=edit_with("triggerPrice", trigger=True)),
    "deribit": OF_DERIBIT,
    "hyperliquid": OF_HYPERLIQUID,
    "htx": Row(by_name, refuses=("reduce",)),
    "coinbase": Row(by_name, refuses=("market", "reduce")),
    "krakenfutures": Row(by_name, edit=edit_with("stopPrice")),
    BYBIT: Row(above_below, edit=edit_with("triggerPrice")),
    "mexc": Row(above_below),
    "phemex": Row(up_down, edit=edit_with("triggerPrice")),
    "kucoin kucoinfutures": Row(stop_up_down),
    "weex": Row(condition_of_weex),
    "bingx": Row(trigger, edit=as_placed(trigger),
                 type=types(stop="stop_market stop", take="take_profit_market take_profit")),
    "bitget": Row(fill_price, compares=True,
                  edit=edit_with("triggerPrice", newTriggerType="fill_price")),
    "blofin": Row(trigger, compares=True, edit=edit_with("triggerPrice", trigger=True)),
    "hashkey woofipro modetrade ascendex oxfun": STOP_ONLY,
    "woo": STOP_ONLY._replace(edit=edit_with("triggerPrice")),
    "whitebit": STOP_ONLY._replace(refuses=("take", "limit"), edit=edit_with("triggerPrice"),
                                   keeps=("buy",)),
    "xt": Row(entrust_type, compares=True),
    "bitfinex": OF_BITFINEX,
    "hitbtc": OF_HITBTC,
    "deepcoin": Row(trigger, compares=True),
    "backpack": OF_BACKPACK,
    "grvt": Row(ascending_descending, edit=as_placed(ascending_descending)),
    "paradex": OF_PARADEX,
    "lighter": OF_LIGHTER,
    "extended derive apex dydx": NEEDS_A_PRICE,
    "gemini": OF_GEMINI,
    "interactivebrokers": OF_INTERACTIVE_BROKERS,
    "nado": OF_NADO,
    "pacifica": OF_PACIFICA,
    "coinbaseinternational": OF_COINBASE_INTERNATIONAL,
    "bullish": STOP_LIMIT_ONLY,
}}
ROWS = {(name, symbol): row for symbol, rows in TABLES.items()
        for names, row in rows.items() for name in names.split()}
# Where ccxt changes an order by a cancel and a new one.
REPLACES = {"aster", "backpack", "coinbaseexchange", "gemini", "grvt", "hollaex"}


def request_of(exchange_id, symbol, o):
    """What create_order gets: type, side, quantity, price, params."""
    row = ROWS[exchange_id, symbol]
    if symbol == SPOT:  # there is no position to reduce
        o = replace(o, reduce_only=False)
    params = row.condition(o)
    if exchange_id == "krakenfutures":
        params["reduceOnly"] = o.reduce_only
    elif o.reduce_only and symbol != SPOT:
        params["reduceOnly"] = True
    return row.type(o), o.side, 1.0, row.price(o), params


def edit_of(exchange_id, symbol, o):
    """What edit_order gets: type, side, quantity, price, params."""
    row = ROWS[exchange_id, symbol]
    if symbol == SPOT:
        o = replace(o, reduce_only=False)
    type_, params = row.edit(o)
    return type_ or row.type(o), o.side, 1.0, row.price(o), params


def every(rows):
    ids = [f"{name}-{'spot' if symbol == SPOT else 'swap'}" for name, symbol in rows]
    return pytest.mark.parametrize("exchange_id, symbol", rows, ids=ids)


def on(*rows):
    return pytest.mark.parametrize("exchange_id, symbol", rows)


# ── a broker with one of these exchanges ─────────────────────────────


class Exchange(ConditionalExchange):
    """`last` is the last price. With "ticker" in `hold`, the answer waits for `release`."""

    def __init__(self, exchange_id, symbol):
        super().__init__(exchange_id, symbol)
        self.symbol = symbol
        if exchange_id in REPLACES:
            self.has["editOrder"] = "emulated"
        self.no_ticker = None

    async def fetch_ticker(self, sym, params=None):
        answer = await super().fetch_ticker(sym, params)
        await self._wait("ticker")
        if self.no_ticker is not None:
            raise self.no_ticker
        return answer


def monotonic():
    try:
        return asyncio.get_running_loop().time()
    except RuntimeError:
        return 0.0


def play(script, exchange_id, symbol, *, make=Exchange, broker_class=CcxtBroker):
    """Run `script(session, exchange)`. The answers that nobody has looked at may
    only say that an order is accepted."""
    async def whole(s):
        await script(s, x)
        await s.later(10)
        assert {name for _, name, *_ in s.news()} <= {"ACCEPTED"}

    x = make(exchange_id, symbol)
    with mock.patch("time.monotonic", monotonic):
        placement.play(whole, exchange_id, x, broker_class=broker_class)


METHODS = {"stop market": "stop_market", "stop limit": "stop_limit",
           "take market": "take_profit_market", "take limit": "take_profit_limit"}
BY_HAND = itertools.count(1_000_000)


def emit(s, x, o, qty=1.0, **flags):
    """Let the strategy place the order. Its methods have no argument for the flags of
    a stop, so an order with any of them is a signal made by hand."""
    if o.reduce_only:
        flags["reduce_only"] = True
    method = METHODS[f"{o.what} {o.type_}"]
    if not flags:
        prices = [o.level] if o.limit is None else [o.level, o.limit]
        return getattr(s.strategy, method)(o.side, *prices, qty, symbol=x.symbol)
    signal = lrvx.Signal()
    signal.symbol, signal.order_id = int(s.symbols[x.symbol]), next(BY_HAND)
    signal.order_type, signal.side = method.replace("take_profit", "tp"), o.side
    signal.quantity, signal.trigger_price, signal.price = qty, o.level, o.limit or 0.0
    for name, value in flags.items():
        setattr(signal, name, value)
    s.broker._on_signal(signal)
    return signal.order_id


def trail(measure, value=None, side="sell"):
    """A trailing stop at 1.5 percent, or at 5.25 of the price."""
    if measure == "percent":
        return lambda st: st.trailing_stop_percent(side, 150 if value is None else value, 1.0)
    return lambda st: st.trailing_stop(side, 5.25 if value is None else value, 1.0)


class Placed(NamedTuple):
    id: int
    # What the exchange got: type, side, quantity, price, params. None if nothing.
    request: tuple | None
    # What on_error was told if nothing was sent.
    refusal: str | None


OUR_ID = re.compile("|".join(set(CLIENT_ID_FORMS.values())))


def without_our_id(params):
    """The params less the client order id of the broker: some orders have none, and
    which ones is not the matter here."""
    return {key: value for key, value in (params or {}).items()
            if key not in ("clientOrderId", "client_order_id") or not OUR_ID.fullmatch(value)}


async def place(s, x, what, **how):
    """Place an order, or whatever the function does, and see what comes of it: one
    request, or REJECTED and one error."""
    sent = len(x.calls)
    oid = what(s.strategy) if callable(what) else emit(s, x, what, **how)
    await s.quiet()
    return result_of(s, x, oid, sent)


def result_of(s, x, oid, sent):
    calls, problems = x.calls[sent:], s.problems()
    if [call for call in calls if call[0] == "create"]:
        [(_, _, symbol, *request)] = [call for call in calls if call[0] == "create"]
        s.sent += 1
        assert problems == [] and symbol == x.symbol
        params = [params for call, _, params in x.params if call == "create"][-1]
        return Placed(oid, (*request, without_our_id(params)), None)
    assert calls == []
    [(where, text)] = problems
    assert where == x.symbol
    assert (oid, "REJECTED") in s.news() and s.closed[-1:] == [oid]
    assert s.strategy.reasons[-1] and s.strategy.reasons[-1] in text
    return Placed(oid, None, text)


def is_clear(x, text, kind):
    """An error for a person to read: which order, where, and on what."""
    return x.exchange_id in text and x.symbol in text and re.search(kind, text, re.I)


KIND_IN_WORDS = {"stop": "stop", "take": "take.?profit|tp_"}


def seen_and_wanted(run, exchange_id, symbol, **options):
    """Run `run(session, exchange, note)`; note(what, seen, wanted) is called for each
    order. Everything that differs is told of at once."""
    wrong = []

    def note(what, seen, wanted):
        if seen != wanted:
            wrong.append(f"{what}: seen {seen}, wanted {wanted}")

    async def script(s, x):
        await run(s, x, note)

    play(script, exchange_id, symbol, **options)
    assert not wrong, "\n".join([f"{len(wrong)} orders", *wrong])


# ── placement ────────────────────────────────────────────────────────


@pytest.mark.parametrize("reduce_only", [False, True], ids=["open", "reduce"])
@every(ROWS)
def test_every_order_is_placed_as_the_exchange_understands_it_or_refused(
        exchange_id, symbol, reduce_only):
    row = ROWS[exchange_id, symbol]

    async def run(s, x, note):
        for kind in KINDS:
            o = order(kind, reduce_only)
            x.tickers.clear()
            placed = await place(s, x, o)
            if row.takes(o):
                note(o, placed.request, request_of(exchange_id, symbol, o))
                note(f"{o}, last price", x.tickers, [symbol] * row.asks_last_price(o))
            else:
                note(o, placed.request, None)
                if placed.refusal:
                    note(f"{o}, {placed.refusal}",
                         bool(is_clear(x, placed.refusal, KIND_IN_WORDS[o.what])), True)

    seen_and_wanted(run, exchange_id, symbol)


def with_market(**market):
    """An exchange where the symbol is on another market."""
    def make(exchange_id, symbol):
        x = Exchange(exchange_id, symbol)
        x.markets[symbol].update(market)
        return x
    return make


@pytest.mark.parametrize("symbol, market", [
    ("BTC/USD:BTC", listing("swap", inverse=True)),
    ("BTC/USD:BTC-270326", listing("future", inverse=True)),
    ("BTC/USDT:USDT-270326", listing("future"))], ids=["inverse", "dated inverse", "dated"])
@pytest.mark.parametrize("exchange_id", [
    "okx", "bybit", "binance", "binancecoinm", "deribit", "krakenfutures", "kucoinfutures", "gate"])
def test_every_contract_but_an_option_is_asked_for_as_a_perpetual_one(exchange_id, symbol, market):
    async def run(s, x, note):
        for kind in KINDS:
            placed = await place(s, x, order(kind))
            note(kind, placed.request, request_of(exchange_id, SWAP, order(kind)))

    seen_and_wanted(run, exchange_id, symbol, make=with_market(**market))


async def is_all_refused(s, x, note):
    for kind in KINDS:
        placed = await place(s, x, order(kind))
        note(kind, placed.request, None)
        note(f"{kind}, {placed.refusal}", bool(placed.refusal and is_clear(
            x, placed.refusal, KIND_IN_WORDS[kind[:4]])), True)
    for measure in ("percent", "price"):
        placed = await place(s, x, trail(measure))
        note(measure, placed.request, None)
        note(f"{measure}, {placed.refusal}", bool(placed.refusal and is_clear(
            x, placed.refusal, "trailing")), True)
    note("asked for a price", x.tickers, [])


LOST, NOT_OFFERED, NOT_WRITTEN = "drops the trigger price", "takes no conditional", "no request"
NOT_CHECKED = "has not been checked"
OUT_OF_TABLE = {SPOT: {
    LOST: "coincheck coinone independentreserve luno mexc toobit upbit weex xt",
    NOT_OFFERED: "bithumb bitrue bitstamp lbank onetrading p2b",
    NOT_WRITTEN: "bittrade hashkey",
    NOT_CHECKED: "krakenfutures kucoinfutures binanceusdm blofin woofipro bitmart",
}, SWAP: {
    LOST: "bitrue bitstamp mudrex",
    NOT_OFFERED: "onetrading polymarket",
    NOT_WRITTEN: "poloniex",
    "plain limit order": "toobit",
    NOT_CHECKED: "kraken binanceus bequant bitmart lbank delta",
}}


@pytest.mark.parametrize("exchange_id, symbol, why", [
    *((name, symbol, why) for symbol, reasons in OUT_OF_TABLE.items()
      for why, names in reasons.items() for name in names.split()),
    ("no such exchange", SPOT, NOT_CHECKED), ("no such exchange", SWAP, NOT_CHECKED)])
def test_an_exchange_that_cannot_be_asked_gets_nothing(exchange_id, symbol, why):
    async def run(s, x, note):
        await is_all_refused(s, x, note)
        note("reason", bool(re.search(why, (await place(s, x, order("stop limit sell"))).refusal)),
             True)

    seen_and_wanted(run, exchange_id, symbol)


@pytest.mark.parametrize("exchange_id", [
    "okx", "deribit", "bybit", "binance", "gate", "htx", "bitget", "kucoin"])
def test_an_option_has_no_conditional_orders(exchange_id):
    seen_and_wanted(is_all_refused, exchange_id, "BTC/USD:BTC-270326-100000-C",
                    make=with_market(**listing("option"), option=True))


def test_the_prices_and_the_size_are_sent_as_they_were_given():
    async def run(s, x, note):
        for qty, distance in ((0.12345678, 0.12345678), (1e-8, 0.00000001), (12345.5, 0.5)):
            for kind in KINDS:
                o = order(kind).beyond(distance)
                o = replace(o, limit=o.limit and o.limit + distance)
                placed = await place(s, x, o, qty=qty)
                type_, side, _, price, params = request_of(x.exchange_id, x.symbol, o)
                note(f"{o} of {qty}", placed.request, (type_, side, qty, price, params))

    for exchange_id, symbol in (("okx", SWAP), ("binance", SPOT), ("bybit", SWAP),
                                ("hyperliquid", SWAP), ("bitget", SWAP)):
        seen_and_wanted(run, exchange_id, symbol)


# ── where the exchange compares the level with the last price ────────

COMPARED = [key for key, row in ROWS.items() if row.compares]


def compared(exchange_id, symbol, reduce_only=False):
    """The orders whose level is compared with the last price."""
    row = ROWS[exchange_id, symbol]
    orders = [order(kind, reduce_only) for kind in KINDS]
    return [o for o in orders if row.takes(o) and row.asks_last_price(o)]


_trade_ids = itertools.count()


def tell_trades(x, *prices, age=0.0):
    x.feed_trades([{"id": str(next(_trade_ids)), "symbol": x.symbol, "price": price, "amount": 1.0,
                    "side": "buy", "timestamp": round((time.time() - age) * 1000)}
                   for price in prices])


@pytest.mark.parametrize("source", ["ticker", "trades"])
@every(COMPARED)
def test_a_level_that_the_price_has_reached_is_refused(exchange_id, symbol, source):
    """The exchange would take it for an order of the other kind."""
    async def run(s, x, note):
        for o in compared(exchange_id, symbol):
            for past in (0.0, 0.01, 20.0, -0.01):
                price = o.level + (past if o.rises else -past)
                if source == "trades":
                    tell_trades(x, price)
                    await s.quiet()
                    x.last = 2 * o.level - price  # it would change every outcome but one
                else:
                    x.last = price
                x.tickers.clear()
                placed = await place(s, x, o)
                wanted = None if past >= 0 else request_of(exchange_id, symbol, o)
                note(f"{o} at {price}", placed.request, wanted)
                note(f"{o} at {price}, tickers", x.tickers, [symbol] * (source == "ticker"))
                if placed.refusal:
                    note(f"{o}, {placed.refusal}",
                         bool(is_clear(x, placed.refusal, KIND_IN_WORDS[o.what])), True)

    seen_and_wanted(run, exchange_id, symbol)


compared_twice = on(("bybit", SPOT), ("bitget", SWAP), ("blofin", SWAP))


@compared_twice
@pytest.mark.parametrize("arrives, waits, is_fresh", [
    (0.0, 0.0, True), (0.0, 4.9, True), (0.0, 5.1, False), (4.0, 0.0, True), (6.0, 0.0, False),
    (4.0, 2.0, False)])
def test_a_trade_older_than_five_seconds_is_not_the_last_price(
        exchange_id, symbol, arrives, waits, is_fresh):
    """It may have come late."""
    async def script(s, x):
        o = order("stop market sell")
        x.last = 90.0
        await s.later(arrives)  # a trade made before run() would be left out
        tell_trades(x, 100.0, age=arrives)
        await s.later(waits)
        placed = await place(s, x, o)
        assert x.tickers == ([] if is_fresh else [symbol])
        assert placed.request == (request_of(exchange_id, symbol, o) if is_fresh else None)

    play(script, exchange_id, symbol)


@compared_twice
@pytest.mark.parametrize("ahead", [30.0, 3600.0])
def test_a_trade_from_a_clock_that_is_ahead_grows_old_as_well(exchange_id, symbol, ahead):
    async def script(s, x):
        x.last = 90.0
        tell_trades(x, 100.0, age=-ahead)
        await s.later(5.1)
        placed = await place(s, x, order("stop market sell"))
        assert x.tickers == [symbol] and placed.request is None

    play(script, exchange_id, symbol)


@compared_twice
def test_the_last_of_the_trades_is_the_last_price(exchange_id, symbol):
    async def script(s, x):
        tell_trades(x, 90.0, 100.0)
        await s.quiet()
        assert (await place(s, x, order("stop market sell"))).request
        tell_trades(x, 100.0, 90.0)
        await s.quiet()
        assert (await place(s, x, order("stop market sell"))).refusal
        assert x.tickers == []

    play(script, exchange_id, symbol)


@compared_twice
def test_a_trade_on_another_symbol_is_not_the_last_price(exchange_id, symbol):
    other = symbol.replace("BTC", "ETH")

    def make(exchange_id, symbol):
        x = Exchange(exchange_id, symbol)
        x.markets[other] = dict(x.markets[symbol])
        streams = {name: asyncio.Queue() for name in x.markets}
        x.watch_trades = lambda name: streams[name].get()
        x.feed_trades = lambda trades: streams[trades[0]["symbol"]].put_nowait(trades)
        return x

    async def script(s, x):
        x.symbol = other
        tell_trades(x, 90.0)
        x.symbol = symbol
        await s.quiet()
        assert (await place(s, x, order("stop market sell"))).request
        assert x.tickers == [symbol]

    play(script, exchange_id, symbol, make=make)


def no_price(x, how):
    if how == "error":
        x.no_ticker = NetworkError("GET timed out")
    elif how == "no price":
        x.last = None
    else:
        async def fetch_ticker(sym, params=None):
            x.tickers.append(sym)
            return {"symbol": sym}
        x.fetch_ticker = fetch_ticker


@pytest.mark.parametrize("how", ["error", "no price", "no field"])
@every(COMPARED)
def test_without_a_last_price_nothing_is_sent_and_the_next_order_is(exchange_id, symbol, how):
    async def script(s, x):
        fetch_ticker = x.fetch_ticker
        for o in compared(exchange_id, symbol):
            no_price(x, how)
            placed = await place(s, x, o)
            assert placed.request is None and is_clear(x, placed.refusal, "price|ticker")
            assert "GET timed out" in placed.refusal or how != "error"
            x.last, x.no_ticker, x.fetch_ticker = 100.0, None, fetch_ticker
            placed = await place(s, x, o)
            assert placed.request == request_of(exchange_id, symbol, o)
            assert x.tickers == [symbol, symbol]
            x.tickers.clear()

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("side", ["", "long", "BUY "])
@on(("okx", SWAP), ("bybit", SWAP), ("binance", SPOT))
def test_a_stop_without_a_side_is_not_sent(exchange_id, symbol, side):
    async def script(s, x):
        for o in map(order, KINDS):
            emit(s, x, replace(o, side=side), post_only=False)
            await s.quiet()
            assert x.sent("create") == []
            assert [text for _, text in s.problems() if "unknown side" in text]

    play(script, exchange_id, symbol)


# ── order_params of the user ─────────────────────────────────────────


def returning(change):
    """A broker whose order_params returns `change` of what it is given."""
    class Broker(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            return change(super().order_params(ccxt_sym, sig))
    return Broker


def adding(**more):
    return returning(lambda params: {**params, **more})


def instead(params):
    return returning(lambda _: params)


STOP, STOP_LIMIT = order("stop market sell"), order("stop limit sell")
TAKE, TAKE_LIMIT = order("take market sell"), order("take limit sell")


@pytest.mark.parametrize("exchange_id, symbol, o, level", [
    (*key, o, level) for key in (("okx", SWAP), ("bybit", SWAP), ("bybit", SPOT), ("bitget", SWAP),
                                 ("kucoin", SWAP), ("krakenfutures", SWAP), ("hyperliquid", SWAP))
    for o, level in ((STOP, 90.0), (STOP_LIMIT, 90.0), (TAKE, 110.0), (TAKE_LIMIT, 110.0))],
    ids=str)
def test_another_stop_price_of_the_user_is_the_level(exchange_id, symbol, o, level):
    async def script(s, x):
        placed = await place(s, x, o)
        assert placed.request == request_of(exchange_id, symbol, replace(o, level=level))

    play(script, exchange_id, symbol, broker_class=adding(stopPrice=level))


def test_the_level_of_the_user_is_the_one_compared_with_the_last_price():
    async def script(s, x):
        assert (await place(s, x, STOP)).refusal
        x.last = 111.0
        assert (await place(s, x, STOP)).request[-1] == {"triggerPrice": 110.0}

    play(script, "bybit", SPOT, broker_class=adding(stopPrice=110.0))
    play(script, "bybit", SPOT, broker_class=instead({"triggerPrice": 110.0}))


# What the user returns with one of the names of ccxt, and all that the table wants.
UNIFIED = [
    ("okx", SWAP, STOP, {"stopLossPrice": 90.0}), ("okx", SPOT, TAKE, {"takeProfitPrice": 110.0, "tdMode": "cash"}),
    ("binance", SWAP, STOP_LIMIT, {"stopLossPrice": 90.0}),
    ("bybit", SPOT, STOP, {"triggerPrice": 90.0}), ("woo", SWAP, STOP, {"triggerPrice": 90.0}),
    ("bybit", SWAP, STOP, {"triggerPrice": 90.0, "triggerDirection": "below"}),
    ("bybit", SWAP, STOP, {"triggerPrice": 90.0, "triggerDirection": "descending"}),
    ("phemex", SWAP, STOP_LIMIT, {"triggerPrice": 90.0, "triggerDirection": "down"}),
    ("kucoin", SWAP, TAKE, {"triggerPrice": 110.0, "stop": "up"}),
    ("bitget", SWAP, STOP, {"triggerPrice": 90.0, "triggerType": "mark_price"}),
    ("hitbtc", SPOT, TAKE, {"triggerPrice": 110.0}),
    ("okx", SWAP, STOP, {"stopLossPrice": 90.0, "tdMode": "isolated"})]


@pytest.mark.parametrize("exchange_id, symbol, o, params", UNIFIED, ids=str)
def test_a_trigger_of_ccxt_from_the_user_takes_the_place_of_ours(exchange_id, symbol, o, params):
    async def script(s, x):
        placed = await place(s, x, o)
        type_, side, qty, price, _ = request_of(exchange_id, symbol, o)
        assert placed.request == (type_, side, qty, price, params)

    play(script, exchange_id, symbol, broker_class=instead(params))


AS_BEFORE = {"stop market": "stop_market", "stop limit": "stop_limit",
             "take market": "take_profit_market", "take limit": "take_profit_limit"}
# What the user returns when he speaks the language of the exchange, or names more
# than one level.
OWN_WORDS = [
    *((exchange_id, symbol, params) for params in (
        {"triggerPx": "90"}, {"stop_price": 90.0}, {"activationPrice": 90.0},
        {"trigger": {"price": "90", "rule": 2}}, {"stopPrice": 90.0, "triggerPx": "90"},
        {"stopLossPrice": 90.0, "takeProfitPrice": 110.0},
        {"stopPrice": 90.0, "triggerPrice": 90.0}, {"stopPrice": 90.0, "stopLossPrice": 90.0},
        {"callbackRatio": "0.01"})
      for exchange_id, symbol in (("okx", SWAP), ("bybit", SWAP), ("binance", SPOT))),
    ("okx", SWAP, {"triggerPrice": 90.0}), ("binance", SPOT, {"triggerPrice": 90.0}),
    ("bybit", SWAP, {"triggerPrice": 90.0}), ("kucoin", SWAP, {"triggerPrice": 90.0}),
    ("bybit", SPOT, {"stopLossPrice": 90.0})]


@pytest.mark.parametrize("exchange_id, symbol, params", OWN_WORDS, ids=str)
def test_an_order_in_the_words_of_the_user_goes_out_in_his_words(exchange_id, symbol, params):
    async def script(s, x):
        for o in (STOP, STOP_LIMIT, TAKE, TAKE_LIMIT):
            placed = await place(s, x, o)
            type_ = AS_BEFORE[f"{o.what} {o.type_}"]
            assert placed.request == (type_, "sell", 1.0, o.limit, params)
        assert x.tickers == []

    play(script, exchange_id, symbol, broker_class=instead(params))


@pytest.mark.parametrize("exchange_id, symbol, o, params", [
    ("okx", SWAP, STOP, {"slTriggerPx": "90"}), ("okx", SPOT, TAKE_LIMIT, {"tpTriggerPx": "110"}),
    ("htx", SWAP, STOP, {"sl_trigger_price": 90.0}), ("htx", SWAP, TAKE, {"tp_trigger_price": 110.0}),
    ("phemex", SWAP, STOP, {"stopPxRp": "90"}), ("phemex", SWAP, STOP_LIMIT, {"stopPxEp": 900000}),
    ("gate", SWAP, STOP_LIMIT, {"trigger": {"price": "90", "rule": 2}}),
    ("gate", SPOT, STOP_LIMIT, {"trigger": {"price": "90", "rule": "<="}})], ids=str)
def test_a_level_in_the_words_of_the_exchange_goes_out_as_it_did_before(
        exchange_id, symbol, o, params):
    async def script(s, x):
        placed = await place(s, x, o)
        assert placed.request == (AS_BEFORE[f"{o.what} {o.type_}"], o.side, 1.0, o.limit,
                                  {"stopPrice": o.level, **params})

    play(script, exchange_id, symbol, broker_class=adding(**params))


@pytest.mark.parametrize("exchange_id, symbol, o, params", [
    ("bybit", SWAP, STOP_LIMIT, {"slLimitPrice": 89.0}),
    ("bybit", SWAP, TAKE_LIMIT, {"tpLimitPrice": 111.0}),
    ("okx", SWAP, STOP_LIMIT, {"slOrdPx": "89"}), ("okx", SPOT, TAKE_LIMIT, {"tpOrdPx": "111"}),
    ("bybit", SWAP, STOP, {"trigger": True}), ("okx", SWAP, TAKE, {"trigger": True}),
    ("mexc", SWAP, STOP, {"trigger": False}), ("okx", SWAP, TAKE, {"trigger": None})], ids=str)
def test_what_is_not_a_level_does_not_take_the_place_of_ours(exchange_id, symbol, o, params):
    async def script(s, x):
        *request, ours = request_of(exchange_id, symbol, o)
        assert (await place(s, x, o)).request == (*request, {**ours, **params})

    play(script, exchange_id, symbol, broker_class=adding(**params))


@pytest.mark.parametrize("empty", [None, "", 0, 0.0, "0", "0.0", Decimal(0)], ids=repr)
@pytest.mark.parametrize("names", [
    ("triggerPx",), ("stopLossPrice", "takeProfitPrice"), ("stopPrice",),
    ("stopPrice", "triggerPrice")], ids=str)
@every([key for key in ROWS if key[0] in ("okx", "bybit", "deribit", "gate", "hyperliquid")])
def test_a_price_that_is_empty_is_not_a_level_of_the_user(exchange_id, symbol, names, empty):
    async def run(s, x, note):
        for o in map(order, KINDS):
            if ROWS[exchange_id, symbol].takes(o):
                note(o, (await place(s, x, o)).request, request_of(exchange_id, symbol, o))

    seen_and_wanted(run, exchange_id, symbol, broker_class=adding(**dict.fromkeys(names, empty)))


@pytest.mark.parametrize("params", [
    {}, {"tdMode": "cross"}, {"stopPrice": None}, {"triggerPrice": ""}, {"slTriggerPx": ""},
    {"stopPrice": 0}, {"stopPrice": False}, {"slTriggerPx": "0"}, {"trailingPercent": 0},
    {"trailing": False}, {"trailingType": "last"}, {"trailingTriggerPrice": 101.0},
    {"stopLoss": {"triggerPrice": 80.0}}, {"price": 89.0}, {"type": "STOP"}], ids=str)
@every([key for key in ROWS if key[0] in ("okx", "bybit", "deribit", "gate", "hyperliquid",
                                          "whitebit", "xt")])
def test_params_without_a_condition_get_the_level_of_the_strategy(exchange_id, symbol, params):
    """The same goes out as with order_params() of the broker and these params."""
    seen = {}

    async def run(s, x, note):
        for o in map(order, KINDS):
            placed = await place(s, x, o)
            seen.setdefault(str(o), []).append((placed.request, placed.refusal))

    for broker in (instead(params), adding(**params)):
        seen_and_wanted(run, exchange_id, symbol, broker_class=broker)
    assert seen and [o for o, (got, wanted) in seen.items() if got != wanted] == []


def test_a_number_attached_on_spot_is_not_the_level():
    async def script(s, x):
        placed = await place(s, x, STOP)
        assert placed.request is None and placed.refusal

    play(script, "xt", SPOT, broker_class=instead({"stopLoss": STOP.level}))


@pytest.mark.parametrize("exchange_id, symbol, o, name, more", [
    ("okx", SWAP, STOP, "stopLossPrice", {}), ("okx", SPOT, TAKE_LIMIT, "takeProfitPrice", {}),
    ("binance", SPOT, STOP_LIMIT, "stopLossPrice", {}), ("hitbtc", SPOT, TAKE, "triggerPrice", {}),
    ("bybit", SWAP, STOP, "triggerPrice", {"triggerDirection": "below"}),
    ("bitget", SWAP, STOP, "triggerPrice", {})], ids=str)
def test_the_same_level_under_a_name_of_ccxt_is_sent_once(exchange_id, symbol, o, name, more):
    async def script(s, x):
        placed = await place(s, x, o)
        assert "stopPrice" not in placed.request[-1]
        assert placed.request == request_of(exchange_id, symbol, o)

    play(script, exchange_id, symbol, broker_class=adding(**{name: o.level}, **more))


@pytest.mark.parametrize("exchange_id, symbol, what", [
    ("mexc", SPOT, "stop market sell"), ("upbit", SPOT, "stop limit sell"),
    ("bitrue", SPOT, "stop limit sell"), ("lbank", SWAP, "stop limit sell"),
    ("woo", SWAP, "take market sell"), ("foxbit", SPOT, "take limit sell"),
    ("bitget", SPOT, "stop market buy"),
    ("nobody_has_checked", SWAP, "stop market sell")])
def test_where_the_table_refuses_the_words_of_the_user_are_left_as_they_are(
        exchange_id, symbol, what):
    o = order(what)

    async def script(s, x):
        placed = await place(s, x, o)
        assert placed.request == (AS_BEFORE[f"{o.what} {o.type_}"], o.side, 1.0, o.limit,
                                  {"triggerPrice": o.level})
        assert x.tickers == []

    play(script, exchange_id, symbol, broker_class=instead({"triggerPrice": o.level}))


# What else the rows give: none of it is a level that the user names.
BESIDES = {"stopPrice", "type", "price", "amount", "trigger_offset", "entrustType",
           "order_type", "stopLoss", "takeProfit", "subtype", "stop_direction", "stop_loss_rate",
           "positionId", "position_id", "priceType", "order_configuration", "reduceOnly",
           "initial", "orderType", "price_aux_limit", "timeInForce", "trailingAmount"}
LEVELS = {"stopPrice", "triggerPrice", "stopLossPrice", "takeProfitPrice"}
NO_CONDITIONAL_ORDERS = {(name, SPOT) for name in (
    "bithumb", "bitstamp", "lbank", "onetrading", "p2b")}
# What the exchange understands where the broker has no request for the order.
WORDS_THAT_WORK = {
    ("bitstamp", SWAP): dict.fromkeys(
        ("stop limit", "take limit"), "stop_price, subtype and trigger"),
    ("coincheck", SPOT): {"stop limit": "stop_loss_rate"},
    ("luno", SPOT): dict.fromkeys(("stop limit", "take limit"), "stop_price and stop_direction"),
    ("mudrex", SWAP): {"stop market": "stopLossPrice and positionId",
                       "take market": "takeProfitPrice and positionId"},
    ("toobit", SWAP): {"stop limit": "type STOP next to stopPrice",
                       "stop market": "type STOP and priceType MARKET next to stopPrice"},
}


def takes(exchange_id, symbol, o):
    row = ROWS.get((exchange_id, symbol))
    return bool(row) and row.takes(o)


def advice_for(exchange_id, symbol, o, params):
    method = f"override _place_{'tp' if o.what == 'take' else 'stop'}_{o.type_}()"
    o = replace(o, reduce_only="reduceOnly" in params)
    loses = exchange_id == "bitfinex" and "timeInForce" in params
    if takes(exchange_id, symbol, o) and not loses:
        return f"Name the level stopPrice instead, or {method}"
    if (exchange_id, symbol) in NO_CONDITIONAL_ORDERS:
        return "Watch the price in the strategy and send a market or a limit order instead"
    words = WORDS_THAT_WORK.get((exchange_id, symbol), {}).get(f"{o.what} {o.type_}")
    return ("To send it your own way, "
            + (f"return {words} from order_params(), or " if words else "") + method)


def says_the_level(own, beside, words_of):
    """A broker of a user who names the level as the row does. `words_of` is told
    what the user has returned."""
    class Broker(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            what = "take" if sig.order_type.startswith("t") else "stop"
            o = own_levels.Asked(what, sig.order_type.rsplit("_")[-1], sig.side,
                                 sig.trigger_price, sig.price or None)
            words_of[:] = [own_levels.params_of(own, beside, o)]
            return dict(words_of[0])
    return Broker


@pytest.mark.parametrize("before", [False, True], ids=["new", "old"])
@pytest.mark.parametrize("own, kind, beside", own_levels.CASES,
                         ids=map(own_levels.name_of, own_levels.CASES))
def test_a_level_that_ccxt_would_misread_is_refused_and_no_other(own, kind, beside, before):
    symbol, said = SWAP if kind == "swap" else SPOT, []

    async def run(s, x, note):
        x.markets[symbol]["precision"] = {"price": 0.01}
        for o in map(order, KINDS):
            asked = own_levels.Asked(o.what, o.type_, o.side, o.level, o.limit)
            placed = await place(s, x, o)
            if own.is_ours(asked):
                *request, ours = request_of(own.exchange, symbol, o)
                more = {name: value for name, value in said[0].items() if name not in LEVELS}
                note(o, placed.request, (*request, {**ours, **more}))
                continue
            if own.lets(asked, before):
                note(o, placed.request,
                     (AS_BEFORE[f"{o.what} {o.type_}"], o.side, 1.0, o.limit, said[0]))
                continue
            note(o, placed.request, None)
            names = " and ".join(
                name for name, value in said[0].items() if name not in BESIDES
                and (name != "trigger" or isinstance(value, dict)))
            named = f" with {names} in order_params()" * bool(names)
            advice = advice_for(own.exchange, symbol, o, said[0])
            note(f"{o}: {placed.refusal}", bool(
                placed.refusal and is_clear(x, placed.refusal, KIND_IN_WORDS[o.what])
                and f"cannot be placed{named}: " in placed.refusal
                and placed.refusal.endswith(f". {advice}")), True)
        if not own.ours:
            note("tickers", x.tickers, [])

    with with_ccxt("4.5.99" if before else "4.6.0"):
        seen_and_wanted(run, own.exchange, symbol, make=of_ccxt,
                        broker_class=says_the_level(own, beside, said))


@pytest.mark.parametrize("old, new, symbol, o, params", [
    ("gateio", "gate", SWAP, STOP, {"triggerPrice": 90.0, "stopLossPrice": 90.0}),
    ("coinbaseadvanced", "coinbase", SPOT, STOP_LIMIT, {"trigger_price": 90.0})])
def test_a_level_is_misread_under_the_name_of_an_older_ccxt_as_well(old, new, symbol, o, params):
    async def script(s, x):
        placed = await place(s, x, o)
        assert placed.request is None
        assert f"cannot be placed with {' and '.join(params)} in order_params()" in placed.refusal

    for exchange_id in (old, new):
        play(script, exchange_id, symbol, broker_class=instead(params))


@pytest.mark.parametrize("exchange_id, symbol, o, params", [
    ("deribit", SWAP, STOP, {"triggerPrice": 90.0, "trailingAmount": 5.0}),
    ("deribit", SWAP, TAKE, {"stopLossPrice": 90.0, "takeProfitPrice": 110.0}),
    ("toobit", SWAP, STOP_LIMIT, {"triggerPrice": 90.0, "type": "stop"}),
    ("hashkey", SWAP, TAKE_LIMIT, {"triggerPrice": 110.0, "type": "stop"}),
    ("bitfinex", SWAP, TAKE, {"trigger_price": 110.0, "price_trailing": 5.0}),
    ("bitfinex", SWAP, TAKE, {"triggerPrice": 110.0, "type": "LIMIT"}),
    ("poloniex", SPOT, STOP_LIMIT, {"triggerPrice": 90.0, "stopLossPrice": 90.0})], ids=str)
def test_what_is_not_known_to_be_misread_goes_out(exchange_id, symbol, o, params):
    async def script(s, x):
        placed = await place(s, x, o)
        assert placed.request == (AS_BEFORE[f"{o.what} {o.type_}"], "sell", 1.0, o.limit, params)

    play(script, exchange_id, symbol, broker_class=instead(params))


@pytest.mark.parametrize("exchange_id, symbol, o, params, reason", [
    ("pacifica", SWAP, STOP_LIMIT, {"stop_price": 90.0}, "ccxt drops the level"),
    ("pacifica", SWAP, STOP_LIMIT, {"stop_price": 90.0, "stopLossPrice": 90.0},
     "a plain limit order with the level attached to it"),
    ("bitstamp", SWAP, STOP_LIMIT, {"stop_price": 90.0, "subtype": "take_profit_limit"},
     "subtype take_profit_limit is the opposite order"),
    ("bitfinex", SWAP, TAKE, {"triggerPrice": 110.0, "type": "stop"},
     "ccxt sends a stop in its place"),
    ("bitfinex", SWAP, TAKE, {"trigger_price": 110.0, "type": "LIMIT"},
     "ccxt does not read the level there"),
    ("cryptocom", SPOT, STOP, {"takeProfitPrice": 90.0}, "ccxt sends a take-profit in its place"),
    ("cryptocom", SPOT, TAKE, {"stopLossPrice": 110.0}, "ccxt sends a stop in its place"),
    ("dydx", SWAP, STOP_LIMIT, {"takeProfitPrice": 90.0}, "ccxt sends a take-profit in its place"),
    ("dydx", SWAP, TAKE_LIMIT, {"stopLossPrice": 110.0}, "ccxt sends a stop in its place"),
    ("dydx", SWAP, STOP_LIMIT, {"trigger_price": 90.0}, "ccxt does not read the level there")],
    ids=str)
def test_a_refusal_says_what_would_become_of_the_order(exchange_id, symbol, o, params, reason):
    async def script(s, x):
        placed = await place(s, x, o)
        assert placed.request is None and reason in placed.refusal

    play(script, exchange_id, symbol, broker_class=instead(params))


@pytest.mark.parametrize("price_type", ["", "INPUT", None])
def test_a_stop_of_toobit_is_no_market_order_without_a_word_for_it(price_type):
    async def script(s, x):
        assert "a limit order without a price" in (await place(s, x, STOP)).refusal

    play(script, "toobit", SWAP, broker_class=instead(
        {"triggerPrice": 90.0, "type": "STOP", "priceType": price_type}))


def test_a_refusal_names_every_level_of_the_user():
    async def script(s, x):
        assert "with stop_price and takeProfitPrice and triggerPx in order_params()" in (
            await place(s, x, STOP)).refusal

    # An empty name is no level.
    play(script, "pacifica", SWAP, broker_class=instead({
        "stop_price": 90.0, "stopLossPrice": "", "takeProfitPrice": 90.0, "triggerPx": 90.0}))


@every([key for key in ROWS if key[0] in {own.exchange for own in own_levels.OWN_LEVELS}])
def test_the_level_that_a_refusal_asks_for_is_understood(exchange_id, symbol):
    async def run(s, x, note):
        for o in map(order, KINDS):
            if ROWS[exchange_id, symbol].takes(o):
                note(o, (await place(s, x, o)).request, request_of(exchange_id, symbol, o))

    seen_and_wanted(run, exchange_id, symbol, broker_class=returning(
        lambda params: {"stopPrice": params["stopPrice"]}))


DIGITS, STEP = 2, 4  # ccxt.DECIMAL_PLACES and ccxt.TICK_SIZE


@pytest.mark.parametrize("mode, precision, level, goes", [
    (STEP, {"price": 0.01}, 9475, True), (STEP, {"price": 0.01}, "9475", True),
    (STEP, {"price": 0.01}, 95.0, False), (STEP, {"price": 0.01}, "94.75", False),
    (STEP, {"price": 0.05}, 100, True),
    (STEP, {"price": 1.0}, 95, True), (STEP, {"price": 10.0}, 95, True),
    (DIGITS, {"price": 2}, 95, False), (DIGITS, {"price": 0}, 95, True),
    (STEP, {"price": None}, 94.75, True), (STEP, {}, 94.75, True), (STEP, None, 94.75, True)],
    ids=str)
def test_lighter_is_told_the_level_in_steps_of_the_price(mode, precision, level, goes):
    params = {"stopPrice": STOP_LIMIT.level, "trigger_price": level}

    def make(exchange_id, symbol):
        x = with_market(precision=precision)(exchange_id, symbol)
        x.precisionMode = mode
        return x

    async def script(s, x):
        placed = await place(s, x, STOP_LIMIT)
        if goes:
            assert placed.request == ("stop_limit", "sell", 1.0, STOP_LIMIT.limit, params)
        else:
            assert "steps of the price" in placed.refusal and "is 0.9" in placed.refusal

    play(script, "lighter", SWAP, make=make, broker_class=instead(params))


def test_the_trigger_of_the_other_kind_is_in_the_words_of_the_user():
    async def script(s, x):
        assert (await place(s, x, TAKE)).request == (
            "take_profit_market", "sell", 1.0, None, {"stopLossPrice": 90.0})

    play(script, "okx", SWAP, broker_class=instead({"stopLossPrice": 90.0}))


def test_an_order_params_without_a_return_leaves_the_order_to_the_strategy():
    async def script(s, x):
        assert (await place(s, x, STOP)).request == request_of("okx", SWAP, STOP)
        assert (await place(s, x, trail("percent"))).request == (
            "market", "sell", 1.0, None, {"trailingPercent": 1.5})

    play(script, "okx", SWAP, broker_class=instead(None))


@every(ROWS)
def test_what_else_the_user_asks_for_is_sent_with_it(exchange_id, symbol):
    more = {"tdMode": "cross", "strategyId": 7, "nested": {"a": [1]}}

    async def run(s, x, note):
        for o in map(order, KINDS):
            if ROWS[exchange_id, symbol].takes(o):
                *request, params = request_of(exchange_id, symbol, o)
                note(o, (await place(s, x, o)).request, (*request, {**params, **more}))

    seen_and_wanted(run, exchange_id, symbol, broker_class=adding(**more))


class WritesIntoParams(Exchange):
    """As some methods of ccxt do."""

    async def create_order(self, sym, type_, side, qty, price=None, params=None):
        answer = await super().create_order(sym, type_, side, qty, price, dict(params or {}))
        self._spoil(params)
        return answer

    async def edit_order(self, oid, sym, type_, side, qty, price=None, params=None):
        answer = await super().edit_order(oid, sym, type_, side, qty, price, dict(params or {}))
        self._spoil(params)
        return answer

    @staticmethod
    def _spoil(params):
        if params is not None:
            params.clear()
            params["ofAnotherOrder"] = True


@pytest.mark.parametrize("params", [
    {"stopPrice": 90.0}, {"stopPrice": 90.0, "tdMode": "cross"}, {"stopLossPrice": 90.0},
    {"triggerPrice": 90.0}, {"triggerPrice": 90.0, "triggerDirection": "below"}, {"slTriggerPx": 1},
    {}], ids=str)
@on(("okx", SWAP), ("bybit", SWAP), ("bybit", SPOT))
def test_the_dict_of_the_user_stays_as_it_was(exchange_id, symbol, params):
    mine = dict(params)

    async def script(s, x):
        first, second = [await place(s, x, STOP) for _ in range(2)]
        assert first.request == second.request and "ofAnotherOrder" not in first.request[-1]
        assert mine == params
        await s.act(lambda st: st.modify_order(first.id, 89.0, 1.0))
        await s.act(lambda st: st.modify_order(first.id, 88.0, 1.0))
        assert "ofAnotherOrder" not in str(x.params)
        assert mine == params
        s.problems()

    play(script, exchange_id, symbol, make=WritesIntoParams, broker_class=instead(mine))


# ── post-only, IOC and FOK ───────────────────────────────────────────

FLAGS = {"post-only": ({"post_only": True}, {"postOnly": True}),
         "tif post_only": ({"time_in_force": "post_only"}, {"postOnly": True}),
         "ioc": ({"time_in_force": "ioc"}, {"timeInForce": "IOC"}),
         "fok": ({"time_in_force": "fok"}, {"timeInForce": "FOK"})}
# Where ccxt or the exchange would drop the condition of such an order.
LOSES = {("binance", SPOT): "post", ("binanceus", SPOT): "post",
         ("bitfinex", SPOT): "ioc fok", ("bitfinex", SWAP): "ioc fok",
         ("htx", SPOT): "post ioc fok", ("okcoin", SPOT): "post ioc fok"}


@every(ROWS)
def test_a_flag_that_would_cost_the_order_its_condition_is_refused(exchange_id, symbol):
    async def run(s, x, note):
        for o in map(order, KINDS):
            if o.type_ == "market" or not ROWS[exchange_id, symbol].takes(o):
                continue
            for name, (flags, sent) in FLAGS.items():
                placed = await place(s, x, o, **flags)
                *request, params = request_of(exchange_id, symbol, o)
                if "timeInForce" in sent:
                    params.pop("tif", None)  # the word of the strategy instead of ours
                refused = any(word in name for word in LOSES.get((exchange_id, symbol), "").split())
                note(f"{o} {name}", placed.request,
                     None if refused else (*request, {**params, **sent}))
                if placed.refusal:
                    note(placed.refusal, bool(is_clear(x, placed.refusal, "post|ioc|fok|force")),
                         True)

    seen_and_wanted(run, exchange_id, symbol)


@pytest.mark.parametrize("exchange_id, symbol, params", [
    ("binance", SPOT, {"timeInForce": "GTX"}), ("binance", SPOT, {"timeInForce": "PO"}),
    ("binanceus", SPOT, {"timeInForce": "GTX"}), ("binanceus", SPOT, {"timeInForce": "PO"}),
    ("binance", SPOT, {"postOnly": True}), ("htx", SPOT, {"postOnly": True}),
    ("binance", SPOT, {"post_only": True}), ("binanceus", SPOT, {"post_only": True}),
    ("binance", SPOT, {"postOnly": 1}), ("binanceus", SPOT, {"postOnly": "true"}),
    *((key, SPOT, {"timeInForce": "po"}) for key in ("binance", "binanceus", "htx", "okcoin")),
    *((*key, {"timeInForce": tif}) for tif in ("IOC", "FOK")
      for key in (("bitfinex", SPOT), ("bitfinex", SWAP), ("htx", SPOT), ("okcoin", SPOT)))],
    ids=str)
def test_such_a_flag_from_the_user_is_refused_as_well(exchange_id, symbol, params):
    async def script(s, x):
        assert (await place(s, x, STOP_LIMIT)).refusal

    play(script, exchange_id, symbol, broker_class=adding(**params))


# ── the unified account of KuCoin and of Bitget ──────────────────────


def with_account(unified):
    """An exchange that is asked for the type of the account. x.unified is the answer,
    or the error instead of it."""
    def make(exchange_id, symbol):
        x = Exchange(exchange_id, symbol)
        x.unified, x.questions = unified, []

        async def answer(*question):
            x.questions.append(question)
            await x._wait("account")
            if isinstance(x.unified, Exception):
                raise x.unified
            return x.unified

        async def handle_uta_and_params(params, method, *default):
            return [await answer(params, method), params]

        if exchange_id == "bitget":
            x.handle_uta_and_params = handle_uta_and_params
        else:
            x.is_uta_enabled = answer
            if unified is True:  # a stop is found there with no parameter
                x._place_of = lambda sym, kind, params: None
        return x
    return make


QUESTION = {"bitget": ({}, "createOrder")}
either_account = on(("kucoin", SPOT), ("kucoin", SWAP), ("kucoinfutures", SWAP), ("bitget", SPOT),
                    ("bitget", SWAP))
of_kucoin = on(("kucoin", SPOT), ("kucoin", SWAP), ("kucoinfutures", SWAP))
USUAL = {"market": lambda st: st.market_buy(1.0), "limit": lambda st: st.limit_buy(99.0, 1.0)}


@either_account
def test_the_type_of_the_account_is_asked_for_once(exchange_id, symbol):
    async def run(s, x, note):
        for usual in USUAL.values():
            note("usual", bool((await place(s, x, usual)).request), True)
        # The size of a market buy on Bitget spot is money or not by the account.
        asked = [QUESTION["bitget"]] if (exchange_id, symbol) == ("bitget", SPOT) else []
        note("questions about the usual orders", x.questions, asked)
        for o in map(order, KINDS):
            if ROWS[exchange_id, symbol].takes(o):
                note(o, (await place(s, x, o)).request, request_of(exchange_id, symbol, o))
        note("questions", x.questions, [QUESTION.get(exchange_id, ())])

    seen_and_wanted(run, exchange_id, symbol, make=with_account(False))


@either_account
def test_two_orders_at_once_ask_for_the_account_once(exchange_id, symbol):
    async def script(s, x):
        x.hold = {"account"}
        orders = [emit(s, x, o) for o in (STOP, STOP_LIMIT)]
        await s.quiet()
        assert len(x.questions) == 1 and x.sent("create") == []
        x.release("account")
        await s.quiet()
        s.sent += 2
        assert [c[2] for c in x.sent("create")] == ["market", "limit"]
        assert len(x.questions) == 1 and len(set(orders)) == 2

    play(script, exchange_id, symbol, make=with_account(False))


@either_account
def test_without_an_answer_about_the_account_nothing_is_sent(exchange_id, symbol):
    async def script(s, x):
        placed = await place(s, x, STOP)
        for part in (exchange_id, "account", "GET timed out"):
            assert part in placed.refusal
        x.unified = False
        for _ in range(2):
            placed = await place(s, x, STOP)
            assert placed.request == request_of(exchange_id, symbol, STOP)
        assert len(x.questions) == 2, "the next order asks again, and then nobody does"

    play(script, exchange_id, symbol, make=with_account(NetworkError("GET timed out")))


@of_kucoin
def test_a_unified_account_of_kucoin_is_told_of_the_level_by_name(exchange_id, symbol):
    async def run(s, x, note):
        for reduce_only in (False, True):
            for kind in KINDS:
                o = order(kind, reduce_only)
                params = by_name(o)
                if reduce_only and symbol != SPOT:
                    params["reduceOnly"] = True
                note(o, (await place(s, x, o)).request, (o.type_, o.side, 1.0, o.limit, params))
        note("questions", x.questions, [()])
        note("last price", x.tickers, [])

    seen_and_wanted(run, exchange_id, symbol, make=with_account(True))


@pytest.mark.parametrize("cancel", ["cancel", "cancel all"])
@of_kucoin
def test_a_unified_account_of_kucoin_has_its_stops_among_the_other_orders(
        exchange_id, symbol, cancel):
    async def script(s, x):
        placed = await place(s, x, STOP_LIMIT)
        x._send_orders([x.says("100")])
        await s.later(10)
        x.drop_orders_stream()
        await s.later(10)
        s.problems()
        assert {(call, str(params)) for call, _, params in x.asked()} <= {("fetch", "{}")}
        assert [w for w in x.watches if "trigger" in w[-1]] == []

        await s.act(lambda st: st.modify_order(placed.id, 90.0, 1.0))
        [(_, text)] = s.problems()
        assert x.sent("edit") == [] and is_clear(x, text, "cancel")
        await s.act(lambda st: st.cancel_order(placed.id) if cancel == "cancel"
                    else st.cancel_all_orders())
        assert x.asked("cancel") == [("cancel", "100", {})]
        assert s.news()[-1] == (placed.id, "CANCELED")

    play(script, exchange_id, symbol, make=with_account(True))


async def refuses_a_unified_account(s, x, note):
    for o in map(order, KINDS):
        placed = await place(s, x, o)
        note(o, placed.request, None)
        note(f"{o}, {placed.refusal}", bool(placed.refusal and is_clear(
            x, placed.refusal, "account|uta")), True)
    for usual in USUAL.values():
        note("usual", bool((await place(s, x, usual)).request), True)


@on(("bitget", SPOT), ("bitget", SWAP))
def test_a_unified_account_of_bitget_has_no_conditional_orders(exchange_id, symbol):
    seen_and_wanted(refuses_a_unified_account, exchange_id, symbol, make=with_account(True))


@pytest.mark.parametrize("options, unified", [
    ({"uta": True}, True), ({"createOrder": {"uta": True}}, True),
    ({"uta": False, "createOrder": {"uta": True}}, True), ({}, False), ({"uta": False}, False),
    ({"createOrder": {}}, False), ({"createOrder": {"uta": False}}, False),
    ({"uta": True, "createOrder": {"uta": False}}, False), ({"defaultUta": True}, True),
    ({"uta": False, "defaultUta": True}, False), ({"createOrder": {"defaultUta": True}}, True),
    ({"uta": True, "createOrder": {"defaultUta": False}}, False)], ids=str)
@on(("bitget", SPOT), ("bitget", SWAP))
def test_an_older_ccxt_has_the_account_of_bitget_in_its_options(
        exchange_id, symbol, options, unified):
    def make(exchange_id, symbol):
        x = Exchange(exchange_id, symbol)
        x.options = options
        return x

    async def is_usual(s, x, note):
        note("stop", (await place(s, x, STOP)).request, request_of(exchange_id, symbol, STOP))

    seen_and_wanted(refuses_a_unified_account if unified else is_usual, exchange_id, symbol,
                    make=make)


@pytest.mark.parametrize("said, unified", [
    ({"uta": True}, True), ({"defaultUta": True}, True), ({"uta": True, "defaultUta": False}, True),
    ({"uta": False}, False), ({"defaultUta": False}, False),
    ({"uta": False, "defaultUta": True}, False), ({"uta": None}, None)], ids=str)
@pytest.mark.parametrize("account", [True, False], ids=["unified", "usual"])
@on(("bitget", SPOT), ("bitget", SWAP))
def test_ccxt_believes_an_order_about_the_account_of_bitget(
        exchange_id, symbol, account, said, unified):
    async def run(s, x, note):
        if account if unified is None else unified:
            await refuses_a_unified_account(s, x, note)
        else:
            for o in (STOP, STOP_LIMIT, TAKE, TAKE_LIMIT):
                *request, params = request_of(exchange_id, symbol, o)
                note(o, (await place(s, x, o)).request, (*request, {**params, **said}))

    seen_and_wanted(run, exchange_id, symbol, make=with_account(account),
                    broker_class=adding(**said))


@pytest.mark.parametrize("said, options, unified", [
    ({"uta": True}, {}, True), ({"uta": False}, {}, False), ({"defaultUta": True}, {}, True),
    ({"defaultUta": False}, {}, False), ({"uta": None}, {}, None),
    ({}, {"uta": True}, True), ({}, {"uta": False}, False), ({}, {"defaultUta": True}, True),
    ({"uta": False}, {"uta": True}, False), ({"uta": True}, {"uta": False}, True)], ids=str)
@pytest.mark.parametrize("account", [True, False], ids=["unified", "usual"])
@of_kucoin
def test_ccxt_believes_an_order_about_the_account_of_kucoin(
        exchange_id, symbol, account, said, options, unified):
    def make(exchange_id, symbol):
        x = with_account(account)(exchange_id, symbol)
        x.options = {"createOrder": options}
        return x

    async def run(s, x, note):
        for o in (order(kind, reduce_only) for kind in KINDS for reduce_only in (False, True)):
            *request, params = request_of(exchange_id, symbol, o)
            if account if unified is None else unified:
                params = {**by_name(o), **({"reduceOnly": True} if "reduceOnly" in params else {})}
                request = [o.type_, o.side, 1.0, o.limit]
            note(o, (await place(s, x, o)).request, (*request, {**params, **said}))

    seen_and_wanted(run, exchange_id, symbol, make=make, broker_class=adding(**said))


@of_kucoin
def test_an_older_ccxt_knows_no_unified_account_of_kucoin(exchange_id, symbol):
    async def run(s, x, note):
        for o in (STOP, STOP_LIMIT, TAKE, TAKE_LIMIT):
            *request, params = request_of(exchange_id, symbol, o)
            note(o, (await place(s, x, o)).request, (*request, {**params, "uta": True}))

    seen_and_wanted(run, exchange_id, symbol, broker_class=adding(uta=True))


# ── changes ──────────────────────────────────────────────────────────


async def change(s, x, placed, price, qty=1.0):
    """Change the order. Returns what the exchange got: type, side, quantity, price,
    params; and what on_error was told."""
    sent = len(x.sent("edit"))
    await s.act(lambda st: st.modify_order(placed.id, price, qty))
    requests = [(*request[2:], without_our_id(params)) for request, params in zip(
        x.sent("edit"), [params for call, _, params in x.params if call == "edit"])]
    return requests[sent:], s.problems()


async def is_still_there(s, x, placed, note, what):
    """Nothing has happened to the order, and it can be cancelled."""
    oid = next(oid for call, oid, _ in reversed(x.params) if call == "create")
    note(f"{what}, news", {name for _, name, *_ in s.news()} <= {"ACCEPTED"}, True)
    x.asked()
    s.closed.clear()
    await s.act(lambda st: st.cancel_order(placed.id))
    flag = x.waiting[oid][0] if oid in x.waiting else None
    note(f"{what}, cancel", x.asked("cancel"), [("cancel", oid, {flag: True} if flag else {})])
    note(f"{what}, end", (s.news(), s.closed), ([(placed.id, "CANCELED")], [placed.id]))


# Where a change says again that the order is reduce-only. For the others the test
# does not look at whether it does.
TOLD_AGAIN = [("aster", SWAP), ("hyperliquid", SWAP), ("bingx", SWAP), ("bitfinex", SWAP)]


@pytest.mark.parametrize("reduce_only", [False, True], ids=["open", "reduce"])
@every(ROWS)
def test_a_waiting_order_is_changed_as_the_exchange_understands_it_or_left_alone(
        exchange_id, symbol, reduce_only):
    """A new price is the level of a market order, and the limit price of a limit one."""
    row = ROWS[exchange_id, symbol]

    async def run(s, x, note):
        for kind in KINDS:
            o = order(kind, reduce_only)
            if not row.takes(o):
                continue
            placed = await place(s, x, o)
            for distance, qty in ((2.0, 1.0), (3.5, 0.25)):
                changed = o.beyond(distance) if o.limit is None else replace(
                    o, limit=o.limit + distance)
                price = changed.level if o.limit is None else changed.limit
                x.tickers.clear()
                requests, problems = await change(s, x, placed, price, qty)
                what = f"{o} to {price}"
                if row.changes(o):
                    type_, side, _, price, params = edit_of(exchange_id, symbol, changed)
                    if reduce_only and (exchange_id, symbol) in TOLD_AGAIN:
                        params["reduceOnly"] = True
                    elif reduce_only:
                        for request in requests:
                            request[-1].pop("reduceOnly", None)
                    note(what, requests, [(type_, side, qty, price, params)])
                    note(f"{what}, errors", problems, [])
                    note(f"{what}, last price", x.tickers, [symbol] * row.asks_last_price(o))
                else:
                    note(what, requests, [])
                    note(f"{what}, {problems}", [
                        bool(is_clear(x, text, KIND_IN_WORDS[o.what]))
                        and "cancel" in text.lower() for _, text in problems], [True])
            await is_still_there(s, x, placed, note, o)

    seen_and_wanted(run, exchange_id, symbol)


@pytest.mark.parametrize("old, new", [
    ("gateio", "gate"), ("huobi", "htx"), ("coinbaseadvanced", "coinbase")])
@pytest.mark.parametrize("symbol", [SPOT, SWAP])
def test_an_exchange_is_the_same_under_the_name_an_older_ccxt_has_for_it(old, new, symbol):
    row = ROWS[new, symbol]

    async def run(s, x, note):
        for o in map(order, KINDS):
            placed = await place(s, x, o)
            note(o, placed.request, request_of(new, symbol, o) if row.takes(o) else None)
            if placed.refusal:
                note(placed.refusal, bool(is_clear(x, placed.refusal, KIND_IN_WORDS[o.what])), True)
                continue
            requests, problems = await change(s, x, placed, o.limit or o.level)
            note(f"{o}, change", requests, [edit_of(new, symbol, o)] if row.changes(o) else [])
            note(f"{o}, {problems}", len(problems), 0 if row.changes(o) else 1)
            await is_still_there(s, x, placed, note, o)

    seen_and_wanted(run, old, symbol)


@on(("okx", SWAP), ("binance", SPOT), ("bybit", SPOT), ("gate", SWAP), ("hyperliquid", SWAP),
    ("kraken", SPOT))
def test_a_change_of_the_size_alone_repeats_the_prices(exchange_id, symbol):
    """A price of 0 leaves the price as it was."""
    async def script(s, x):
        for o in (STOP, TAKE_LIMIT):
            placed = await place(s, x, o)
            requests, problems = await change(s, x, placed, 0.0, 0.5)
            type_, side, _, price, params = edit_of(exchange_id, symbol, o)
            assert (requests, problems) == ([(type_, side, 0.5, price, params)], [])

    play(script, exchange_id, symbol)


CHANGED_BY_LEVEL = [key for key in COMPARED if ROWS[key].edit]


@every(CHANGED_BY_LEVEL)
def test_a_change_to_a_level_that_the_price_has_reached_is_refused(exchange_id, symbol):
    async def run(s, x, note):
        for o in compared(exchange_id, symbol):
            if not ROWS[exchange_id, symbol].changes(o):
                continue
            x.last = 100.0
            placed = await place(s, x, o)
            for past in (0.0, 1.0):
                price = o.limit
                if price is None:
                    price = 100.0 + (-past if o.rises else past)
                else:
                    x.last = o.level + (past if o.rises else -past)
                requests, problems = await change(s, x, placed, price)
                note(f"{o}, passed by {past}", requests, [])
                note(f"{o}, passed by {past}, {problems}", [
                    bool(is_clear(x, text, KIND_IN_WORDS[o.what])) for _, text in problems], [True])
            x.last = 100.0
            x.no_ticker = NetworkError("GET timed out")
            requests, problems = await change(s, x, placed, o.limit or o.level)
            note(f"{o}, no price", requests, [])
            note(f"{o}, no price, {problems}", len(problems), 1)
            x.no_ticker = None
            requests, problems = await change(s, x, placed, o.limit or o.level)
            note(f"{o}, after all", (requests, problems), ([edit_of(exchange_id, symbol, o)], []))
            await is_still_there(s, x, placed, note, o)

    seen_and_wanted(run, exchange_id, symbol)


@on(("bybit", SPOT), ("bitget", SWAP))
def test_a_change_takes_the_last_price_from_a_fresh_trade(exchange_id, symbol):
    async def script(s, x):
        placed = await place(s, x, STOP)
        x.tickers.clear()
        tell_trades(x, 90.0)
        await s.quiet()
        requests, problems = await change(s, x, placed, 92.0)
        assert requests == [] and len(problems) == 1
        requests, problems = await change(s, x, placed, 88.0)
        assert len(requests) == 1 and problems == [] and x.tickers == []

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("params", [{"stopPrice": 90.0}, {"stopLossPrice": 90.0}], ids=str)
@on(("okx", SWAP), ("okx", SPOT), ("binance", SPOT), ("gate", SWAP), ("hyperliquid", SWAP))
def test_a_change_of_the_limit_price_repeats_the_level_of_the_user(exchange_id, symbol, params):
    async def script(s, x):
        placed = await place(s, x, STOP_LIMIT)
        for limit in (93.0, 92.5):
            changed = replace(STOP_LIMIT, level=90.0, limit=limit)
            requests, problems = await change(s, x, placed, limit)
            assert (requests, problems) == ([edit_of(exchange_id, symbol, changed)], [])

    play(script, exchange_id, symbol, broker_class=instead(params))


# The price that the user wants the exchange to look at, and the name that ccxt has
# for it in an edit.
SOURCES = [
    ("bybit", SWAP, STOP, {"triggerBy": "MarkPrice"}, {"triggerBy": "MarkPrice"}),
    ("okx", SWAP, STOP, {"slTriggerPxType": "mark"}, {"newSlTriggerPxType": "mark"}),
    ("okx", SWAP, TAKE_LIMIT, {"tpTriggerPxType": "index"}, {"newTpTriggerPxType": "index"}),
    ("bitget", SWAP, STOP_LIMIT, {"triggerType": "mark_price"}, {"newTriggerType": "mark_price"}),
    ("bingx", SWAP, STOP, {"workingType": "MARK_PRICE"}, {"workingType": "MARK_PRICE"})]


@pytest.mark.parametrize("exchange_id, symbol, o, asked, again", SOURCES, ids=str)
def test_a_change_repeats_which_price_the_user_wants_looked_at(
        exchange_id, symbol, o, asked, again):
    async def script(s, x):
        placed = await place(s, x, o)
        *request, params = request_of(exchange_id, symbol, o)
        assert placed.request == (*request, {**params, **asked})
        for _ in range(2):
            requests, problems = await change(s, x, placed, o.limit or o.level)
            *request, params = edit_of(exchange_id, symbol, o)
            assert problems == [] and requests == [(*request, {**params, **again})]

    play(script, exchange_id, symbol, broker_class=adding(**asked))


@pytest.mark.parametrize("name", ["triggerType", "triggerPriceType"])
@pytest.mark.parametrize("o", [STOP, STOP_LIMIT], ids=str)
def test_a_change_of_bitget_keeps_the_price_named_by_either_name(o, name):
    """ccxt reads both in create_order, and neither in edit_order."""
    async def script(s, x):
        placed = await place(s, x, o)
        params = placed.request[-1]
        assert {key: params[key] for key in params if "Type" in key} == {name: "mark_price"}
        [(*_, params)], problems = await change(s, x, placed, o.limit or o.level)
        assert problems == [] and params["newTriggerType"] == "mark_price"

    play(script, "bitget", SWAP, broker_class=adding(**{name: "mark_price"}))


@pytest.mark.parametrize("name", ["tif", "timeInForce"])
@pytest.mark.parametrize("o", [STOP, STOP_LIMIT], ids=str)
def test_a_change_at_interactive_brokers_keeps_the_time_the_user_gave(o, name):
    async def script(s, x):
        placed = await place(s, x, o)
        assert placed.request[-1][name] == "OPG"
        [(*_, params)], problems = await change(s, x, placed, o.limit or o.level)
        assert problems == [] and params[name] == "OPG"
        assert {"tif", "timeInForce"} & set(params) == {name}

    play(script, "interactivebrokers", SWAP, broker_class=adding(**{name: "OPG"}))


@pytest.mark.parametrize("exchange_id, symbol", [
    *((name, SWAP) for name in ("binance", "okx", "gate", "bitget", "weex")), ("okx", SPOT),
    ("bybit", SPOT)])
def test_a_limit_order_that_has_been_triggered_is_changed_as_any_other(exchange_id, symbol):
    async def script(s, x):
        placed = await place(s, x, STOP_LIMIT)
        story = Story(x, "100")
        await story.happen(s)
        x.tickers.clear()
        x.no_ticker = NetworkError("GET timed out")  # nobody needs it any more
        requests, problems = await change(s, x, placed, 93.0, 0.5)
        assert (requests, problems) == ([("limit", "sell", 0.5, 93.0, {})], [])
        assert x.sent("edit")[0][0] == story.sent and x.tickers == []
        s.news()

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("cancel", ["cancel", "cancel all"])
@on(("bybit", SPOT), ("bitget", SWAP), ("woo", SWAP))
def test_an_order_cancelled_while_a_change_waits_for_the_price_is_not_changed(
        exchange_id, symbol, cancel):
    async def script(s, x):
        placed = await place(s, x, STOP)
        s.news()
        x.asked()
        x.hold = {"ticker"}
        await s.act(lambda st: st.modify_order(placed.id, 90.0, 1.0))
        assert len(x.held("ticker")) == 1
        await s.act(lambda st: st.cancel_order(placed.id) if cancel == "cancel"
                    else st.cancel_all_orders())
        x.release("ticker")
        await s.later(1)
        flag = flag_of(exchange_id, symbol, "stop_market")
        assert x.asked("cancel", "edit") == [("cancel", "100", {flag: True} if flag else {})]
        assert s.news() == [(placed.id, "CANCELED")] and s.closed == [placed.id]
        s.problems()

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("cancel", ["cancel", "cancel all"])
@on(("bybit", SPOT), ("bitget", SWAP), ("woo", SWAP), ("backpack", SWAP))
def test_a_change_that_waits_for_the_price_is_not_sent_after_a_cancel_nobody_has_answered(
        exchange_id, symbol, cancel):
    async def script(s, x):
        placed = await place(s, x, STOP)
        s.news()
        x.hold = {"ticker", "cancel"}
        await s.act(lambda st: st.modify_order(placed.id, 90.0, 1.0))
        await s.act(lambda st: st.cancel_order(placed.id) if cancel == "cancel"
                    else st.cancel_all_orders())
        assert len(x.held("ticker")) == len(x.held("cancel")) == 1
        x.release("ticker")
        await s.later(1)
        assert x.sent("edit") == []
        x.release("cancel")
        await s.later(1)
        assert x.sent("edit") == [] and s.closed == [placed.id]
        assert s.news() == [(placed.id, "CANCELED")]
        assert [o for o in x.orders.values() if o["status"] == "open"] == []
        s.problems()

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("cancel", ["cancel", "cancel all"])
@on(("bybit", SPOT), ("bitget", SWAP), ("woo", SWAP))
def test_an_order_cancelled_before_it_is_sent_does_not_stay_on_the_exchange(
        exchange_id, symbol, cancel):
    async def script(s, x):
        x.hold = {"ticker"}
        oid = emit(s, x, STOP)
        await s.quiet()
        await s.act(lambda st: st.cancel_order(oid) if cancel == "cancel"
                    else st.cancel_all_orders())
        x.release("ticker")
        await s.later(1)
        assert [o for o in x.orders.values() if o["status"] == "open"] == []
        assert s.news()[-1][1] in ("CANCELED", "REJECTED") and s.closed == [oid]
        s.sent = len(x.sent("create"))
        s.problems()

    play(script, exchange_id, symbol)


def with_edit(of_its_own):
    """An exchange whose class in ccxt has an edit of its own, or that of the base
    class, which cancels the order and places another one."""
    def make(exchange_id, symbol):
        async def edit_order(self, *args):
            return await Exchange.edit_order(self, *args)

        module = f"ccxt.pro.{exchange_id}"
        base = type("Base", (Exchange,), {
            "__module__": module if of_its_own else "ccxt.async_support.base.exchange",
            "edit_order": edit_order})
        return type("Theirs", (base,), {"__module__": module})(exchange_id, symbol)
    return make


@pytest.mark.parametrize("exchange_id, symbol, of_its_own", [
    ("aster", SWAP, True), ("backpack", SWAP, True), ("grvt", SWAP, True), ("gemini", SPOT, True),
    ("bybit", SWAP, False), ("okx", SPOT, False), ("kraken", SPOT, False)])
def test_a_change_is_refused_where_ccxt_has_another_edit_than_was_checked(
        exchange_id, symbol, of_its_own):
    async def run(s, x, note):
        placed = await place(s, x, STOP_LIMIT)
        note("placed", bool(placed.request), True)
        requests, problems = await change(s, x, placed, 88.0)
        note("changed", requests, [])
        [(_, text)] = problems
        note(text, bool(is_clear(x, text, "another edit")), True)
        await is_still_there(s, x, placed, note, "after the change")

    seen_and_wanted(run, exchange_id, symbol, make=with_edit(of_its_own))


# ── trailing stops ───────────────────────────────────────────────────

PERCENT = {SPOT: "okx okxus myokx kraken",
           SWAP: "aster binance binanceusdm binancecoinm bydfi okx okxus myokx htx bingx hyperliquid "
                 "xt"}
AMOUNT = {SPOT: "okx okxus myokx kraken bitfinex",
          SWAP: "okx okxus myokx bingx hyperliquid xt bitfinex deribit"}
TRAILS = {"percent": PERCENT, "price": AMOUNT}
# The user has to say from what price an order of HTX goes along with the market.
FROM = {"trailingTriggerPrice": 101.0}


# ccxt leaves the size out of a trailing order of Aster.
WITH_SIZE = {("aster", SWAP): {"quantity": "1.0"}}


def can_trail(measure, exchange_id, symbol):
    return exchange_id in TRAILS[measure][symbol].split()


@pytest.mark.parametrize("measure, other, params, hint", [
    ("percent", "price", {"trailingPercent": 1.5}, r"\btrailing_stop\b"),
    ("price", "percent", {"trailingAmount": 5.25}, r"\btrailing_stop_percent\b")])
@every([*ROWS, ("bitmart", SPOT), ("bitmart", SWAP), ("delta", SWAP), ("upbit", SPOT)])
def test_a_trailing_stop_is_placed_where_the_exchange_has_one(
        exchange_id, symbol, measure, other, params, hint):
    """And where it has only the other way to say how far, the error names the method."""
    options = {"broker_class": adding(**FROM)} if exchange_id == "htx" else {}

    async def run(s, x, note):
        for side in ("buy", "sell"):
            placed = await place(s, x, trail(measure, side=side))
            if can_trail(measure, exchange_id, symbol):
                sent = {**params, **(FROM if options else {}),
                        **WITH_SIZE.get((exchange_id, symbol), {})}
                note(side, placed.request, ("market", side, 1.0, None, sent))
                continue
            note(side, placed.request, None)
            if placed.refusal:
                note(f"{side}, {placed.refusal}", bool(is_clear(x, placed.refusal, "trailing")),
                     True)
                if can_trail(other, exchange_id, symbol):
                    note(f"hint, {placed.refusal}", bool(re.search(hint, placed.refusal)), True)
                elif measure == "price":
                    note(f"hint, {placed.refusal}", bool(re.search(hint, placed.refusal)), False)
        note("last price", x.tickers, [])

    seen_and_wanted(run, exchange_id, symbol, **options)


@pytest.mark.parametrize("params", [{}, {"trailingTriggerPrice": ""}], ids=str)
def test_a_trailing_stop_of_htx_needs_the_price_to_start_from(params):
    async def script(s, x):
        placed = await place(s, x, trail("percent"))
        assert is_clear(x, placed.refusal, "trailingTriggerPrice")

    play(script, "htx", SWAP, broker_class=adding(**params))


def reduce_only_trail(s, x, measure):
    signal = lrvx.Signal()
    signal.symbol, signal.order_id = int(s.symbols[x.symbol]), next(BY_HAND)
    signal.order_type, signal.side, signal.quantity = "trailing_stop", "sell", 1.0
    signal.reduce_only = True
    if measure == "percent":
        signal.trailing_bps = 150
    else:
        signal.trailing_offset = 5.25
    s.broker._on_signal(signal)
    return signal.order_id


@pytest.mark.parametrize("measure, params", [
    ("percent", {"trailingPercent": 1.5}), ("price", {"trailingAmount": 5.25})])
@every([key for key in ROWS if key[0] != "htx"])
def test_a_trailing_stop_may_be_reduce_only(exchange_id, symbol, measure, params):
    async def script(s, x):
        placed = await place(s, x, lambda st: reduce_only_trail(s, x, measure))
        if can_trail(measure, exchange_id, symbol):
            told = {**({"reduceOnly": True} if symbol == SWAP else {}),
                    **WITH_SIZE.get((exchange_id, symbol), {})}
            assert placed.request == ("market", "sell", 1.0, None, {**params, **told})
        else:
            assert placed.request is None

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("params, request_", [
    ({"callbackRate": 2.5}, ("market", {"trailingPercent": 2.5})),
    ({"trailingDelta": 7.25}, ("market", {"trailingAmount": 7.25})),
    ({"callbackRate": 2.5, "tdMode": "cross"}, ("market", {"trailingPercent": 2.5,
                                                           "tdMode": "cross"})),
    ({"callbackRatio": "0.02"}, ("trailing_stop_market", {"callbackRatio": "0.02"})),
    ({"stopPrice": 90.0}, ("trailing_stop_market", {"stopPrice": 90.0})),
    ({"slTriggerPx": "90"}, ("trailing_stop_market", {"slTriggerPx": "90"}))], ids=str)
@pytest.mark.parametrize("measure", ["percent", "price"])
def test_the_user_has_the_last_word_on_a_trailing_stop(measure, params, request_):
    mine = dict(params)

    async def script(s, x):
        for _ in range(2):
            placed = await place(s, x, trail(measure))
            type_, sent = request_
            assert placed.request == (type_, "sell", 1.0, None, sent)
            assert mine == params

    play(script, "okx", SWAP, make=WritesIntoParams, broker_class=instead(mine))


@pytest.mark.parametrize("params", [
    {}, {"tdMode": "cross"}, {"callbackRate": ""}, {"trailingDelta": None},
    {"trailingPercent": ""}, {"trailingAmount": None, "callbackRatio": ""}, {"trailing": True},
    {"trailingTriggerPrice": 101.0}, {"trailingType": "last"}, {"callbackType": "rate"},
    {"activePx": "101"}], ids=str)
@pytest.mark.parametrize("measure, ours", [
    ("percent", {"trailingPercent": 1.5}), ("price", {"trailingAmount": 5.25})])
def test_params_without_a_distance_get_that_of_the_strategy(measure, ours, params):
    mine, left = dict(params), {name: value for name, value in params.items() if value}

    async def script(s, x):
        placed = await place(s, x, trail(measure))
        assert placed.request == ("market", "sell", 1.0, None, {**ours, **left})
        assert mine == params

    play(script, "okx", SWAP, make=WritesIntoParams, broker_class=instead(mine))


BEFORE = "trailing_stop_market"


@pytest.mark.parametrize("exchange_id, symbol, measure, params, sent", [
    ("okx", SWAP, "percent", {"callbackRatio": "0.02"},
     (BEFORE, {"callbackRate": 1.5, "callbackRatio": "0.02"})),
    ("okx", SPOT, "price", {"callbackSpread": "7"},
     (BEFORE, {"trailingDelta": 5.25, "callbackSpread": "7"})),
    ("bitfinex", SWAP, "price", {"price_trailing": "7"},
     (BEFORE, {"trailingDelta": 5.25, "price_trailing": "7"})),
    *[("okx", SWAP, "percent", {name: empty}, ("market", {"trailingPercent": 1.5}))
      for name in ("callbackRatio", "callbackRate", "trailingPercent", "trailingAmount")
      for empty in (None, "")],
    ("okx", SWAP, "percent", {"stopPrice": 0, "trailingDelta": "0.0", "activationPrice": 0},
     ("market", {"trailingPercent": 1.5})),
    ("okx", SWAP, "percent", {"trailingLimitPercent": 0, "trailingType": 0},
     ("market", {"trailingPercent": 1.5, "trailingLimitPercent": 0, "trailingType": 0})),
    ("okx", SWAP, "percent", {"trailingDelta": 7.25},
     (BEFORE, {"callbackRate": 1.5, "trailingDelta": 7.25})),
    ("bingx", SWAP, "price", {"callbackRate": 2.5},
     (BEFORE, {"trailingDelta": 5.25, "callbackRate": 2.5})),
    ("okx", SWAP, "percent", {"trailingPercent": 2.0}, ("market", {"trailingPercent": 2.0})),
    ("okx", SWAP, "percent", {"trailingAmount": 7.25}, ("market", {"trailingAmount": 7.25})),
    ("okx", SWAP, "percent", {"callbackRate": 2.5, "trailingPercent": 2.0},
     (BEFORE, {"callbackRate": 2.5, "trailingPercent": 2.0})),
    ("bybit", SWAP, "percent", {"trailingPercent": 2.0},
     (BEFORE, {"callbackRate": 1.5, "trailingPercent": 2.0})),
    ("binance", SWAP, "price", {"trailingAmount": 7.25},
     (BEFORE, {"trailingDelta": 5.25, "trailingAmount": 7.25})),
    ("aster", SWAP, "percent", {"quantity": "0.5"},
     ("market", {"trailingPercent": 1.5, "quantity": "0.5"})),
    ("aster", SWAP, "percent", {"quantity": "0.5", "trailingPercent": 2.0},
     ("market", {"trailingPercent": 2.0, "quantity": "0.5"}))], ids=str)
def test_what_the_user_adds_to_the_distance_of_a_trailing_stop(
        exchange_id, symbol, measure, params, sent):
    async def script(s, x):
        type_, wanted = sent
        placed = await place(s, x, trail(measure))
        assert placed.request == (type_, "sell", 1.0, None, wanted)

    play(script, exchange_id, symbol, broker_class=adding(**params))


@pytest.mark.parametrize("measure", ["percent", "price"])
@every([key for key in ROWS if any(can_trail(measure, *key) for measure in TRAILS)])
def test_a_trailing_stop_cannot_be_changed_but_can_be_cancelled(exchange_id, symbol, measure):
    if not can_trail(measure, exchange_id, symbol):
        measure = "price" if measure == "percent" else "percent"

    async def run(s, x, note):
        placed = await place(s, x, trail(measure))
        requests, problems = await change(s, x, placed, 90.0)
        note("edit", requests, [])
        note(str(problems), [bool(is_clear(x, text, "trailing") and re.search("cancel", text, re.I))
                             for _, text in problems], [True])
        await is_still_there(s, x, placed, note, measure)

    seen_and_wanted(run, exchange_id, symbol, broker_class=adding(**FROM) if exchange_id == "htx"
                    else CcxtBroker)


# ── a market order that goes out with a price ────────────────────────

WITH_A_PRICE = on(("nado", SPOT), ("nado", SWAP), ("derive", SWAP), ("lighter", SWAP),
                  ("extended", SWAP))


def counts_fills(exchange_id, symbol):
    """The exchange says that nothing is filled yet when the order has only triggered."""
    x = Exchange(exchange_id, symbol)
    x.speech = replace(x.speech, counts=True)
    return x


@pytest.mark.parametrize("shown", ["market", "limit"])
@pytest.mark.parametrize("kind", ["stop market sell", "take market sell", "stop market buy"])
@WITH_A_PRICE
def test_the_order_of_a_market_stop_may_be_shown_with_the_price_it_went_out_with(
        exchange_id, symbol, kind, shown):
    """No worse than five percent past the level. An order at another price is not it."""
    async def script(s, x):
        o = order(kind)
        placed = await place(s, x, o)
        s.news()
        x.orders["100"]["type"] = shown
        theirs = x.book(symbol, side=o.side, price=o.level)
        story = Story(x, "100")
        x.tell(theirs)
        await s.quiet()
        story.fill(1.0, 94.4)
        await story.finish().happen(s)
        await s.later(10)
        assert [n for n in s.news() if n[1] != "ACCEPTED"] == [
            (placed.id, "TRIGGERED"), (placed.id, "FILLED", 1.0, 94.4)]
        assert s.closed == [placed.id] and s.problems() == []

    play(script, exchange_id, symbol, make=counts_fills)


@pytest.mark.parametrize("sent_at, is_ours", [(85.5, True), (90.0125, False)])
def test_the_price_of_a_market_stop_moves_with_its_level(sent_at, is_ours):
    async def script(s, x):
        placed = await place(s, x, order("stop market sell"))
        assert await change(s, x, placed, 90.0) == ([(
            "market", "sell", 1.0, pytest.approx(85.5), {"stopLossPrice": 90.0})], [])
        s.news()
        x.orders["100"].update(type="limit", price=sent_at)
        story = Story(x, "100")
        story.fill(1.0, 89.9)
        await story.finish().happen(s)
        assert ((placed.id, "FILLED", 1.0, 89.9) in s.news()) == is_ours
        await s.later(60)
        s.news(), s.problems()

    play(script, "lighter", SWAP, make=counts_fills)


@pytest.mark.parametrize("shown", ["market", "limit"])
@WITH_A_PRICE
def test_a_lost_market_stop_may_be_shown_with_the_price_it_went_out_with(
        exchange_id, symbol, shown):
    async def script(s, x):
        x.loses = "the answer"
        oid = emit(s, x, STOP)
        await s.quiet()
        x.loses = None
        assert len(s.problems()) == 1
        x.orders["100"]["type"] = shown
        await s.later(5)
        assert s.news() == [(oid, "ACCEPTED")] and s.problems() == []
        s.sent += 1

    play(script, exchange_id, symbol)


# ── where the exchange has the order ─────────────────────────────────


@pytest.mark.parametrize("exchange_id, what, params, flag", [
    ("htx", STOP, None, "stopLossTakeProfit"), ("htx", STOP_LIMIT, None, "stopLossTakeProfit"),
    ("htx", TAKE, None, "stopLossTakeProfit"), ("htx", TAKE_LIMIT, None, "stopLossTakeProfit"),
    ("htx", STOP, {"takeProfitPrice": 110.0}, "stopLossTakeProfit"),
    ("htx", STOP, {"triggerPrice": 90.0}, "trigger"),
    pytest.param("htx", trail("percent"), {"callbackRate": 1.0, **FROM}, "trailing",
                 id="htx-trailing stop-trailing"),
    ("hashkey", STOP, None, "trigger"), ("hashkey", STOP_LIMIT, None, "trigger")], ids=str)
@pytest.mark.parametrize("cancel", ["cancel", "cancel all"])
def test_the_exchange_is_told_where_to_look_for_the_order(exchange_id, what, params, flag, cancel):
    async def script(s, x):
        placed = await place(s, x, what)
        await s.later(10)
        x.asked()
        x.drop_orders_stream()
        await s.later(10)
        s.problems()
        questions = x.asked()
        assert questions and [q for q in questions if q != ("fetch", "100", {flag: True})] == []
        await s.act(lambda st: st.cancel_order(placed.id) if cancel == "cancel"
                    else st.cancel_all_orders())
        assert x.asked("cancel") == [("cancel", "100", {flag: True})]
        assert s.news()[-1] == (placed.id, "CANCELED")

    play(script, exchange_id, SWAP,
         broker_class=CcxtBroker if params is None else instead(params))


# ── versions of ccxt ─────────────────────────────────────────────────


def of_ccxt(exchange_id, symbol):
    """An exchange of a class that comes from ccxt."""
    class Theirs(Exchange):
        __module__ = f"ccxt.pro.{exchange_id}"

        async def edit_order(self, *order):
            return await super().edit_order(*order)

    return Theirs(exchange_id, symbol)


def with_ccxt(version):
    return mock.patch.dict(sys.modules, {"ccxt": SimpleNamespace(__version__=version)})


# The first version of ccxt that places the order as the tables say.
SINCE = [
    ("okx", SWAP, STOP, "4.4.100"), ("okx", SPOT, TAKE_LIMIT, "4.4.100"),
    ("binance", SPOT, STOP, "4.4.100"), ("bybit", SWAP, TAKE, "4.4.100"),
    ("gate", SWAP, STOP, "4.4.100"), ("xt", SWAP, STOP, "4.4.100"),
    ("mexc", SWAP, STOP, "4.5.91"), ("mexc", SWAP, TAKE_LIMIT, "4.5.91"),
    ("coinbaseinternational", SWAP, TAKE, "4.5.90"),
    ("coinbaseinternational", SPOT, STOP_LIMIT, "4.5.90"),
    ("binance", SWAP, "percent", "4.4.100"), ("kraken", SPOT, "price", "4.4.100"),
    ("okx", SWAP, "percent", "4.4.100"), ("okx", SWAP, "price", "4.5.89"),
    ("okx", SPOT, "price", "4.5.89"), ("okxus", SWAP, "price", "4.5.89"),
    ("myokx", SWAP, "price", "4.5.89"),
    ("xt", SWAP, "percent", "4.5.74"), ("xt", SWAP, "price", "4.5.74"),
    ("hyperliquid", SWAP, "percent", "4.6.0"), ("hyperliquid", SWAP, "price", "4.6.0"),
    ("derive", SPOT, STOP, "4.5.90"), ("derive", SWAP, TAKE_LIMIT, "4.5.90"),
    ("apex", SWAP, STOP, "4.5.20"), ("weex", SWAP, STOP, "4.5.90")]


def earlier(version):
    major, minor, patch = version.split(".")
    return f"{major}.{minor}.{int(patch) - 1}" if patch != "0" else f"{major}.{int(minor) - 1}.99"


def later(version):
    major, minor, patch = version.split(".")
    return [version, f"{major}.{minor}.{int(patch) + 1}", f"{major}.{int(minor) + 1}.0",
            f"{major}.10.0", f"{int(major) + 1}.0.0"]


def requested(what):
    return trail(what) if isinstance(what, str) else what


@pytest.mark.parametrize("exchange_id, symbol, what, since", SINCE, ids=str)
def test_an_order_that_an_older_ccxt_would_place_wrong_is_refused(
        exchange_id, symbol, what, since):
    async def refused(s, x):
        placed = await place(s, x, requested(what))
        assert placed.request is None and is_clear(x, placed.refusal, "ccxt")
        assert version in placed.refusal and since in placed.refusal
        for usual in USUAL.values():
            assert (await place(s, x, usual)).request

    async def is_sent(s, x):
        assert (await place(s, x, requested(what))).request

    for version in (earlier(since), "4.3.99", "3.9.200"):
        with with_ccxt(version):
            play(refused, exchange_id, symbol, make=of_ccxt)
            play(is_sent, exchange_id, symbol)  # a class of the user's own
    for version in later(since):
        with with_ccxt(version):
            play(is_sent, exchange_id, symbol, make=of_ccxt)


@pytest.mark.parametrize("exchange_id, symbol, what, since", SINCE, ids=str)
def test_a_class_that_the_user_has_made_of_the_one_of_ccxt_has_its_version(
        exchange_id, symbol, what, since):
    def make(exchange_id, symbol):
        theirs = of_ccxt(exchange_id, symbol)
        theirs.__class__ = type("Mine", (type(theirs),), {"__module__": "strategy"})
        return theirs

    async def script(s, x):
        placed = await place(s, x, requested(what))
        assert placed.request is None and since in placed.refusal

    with with_ccxt(earlier(since)):
        play(script, exchange_id, symbol, make=make)


@pytest.mark.parametrize("exchange_id, symbol, since", [
    ("blofin", SWAP, "4.6.0"), ("gate", SWAP, "4.6.0"), ("gateeu", SWAP, "4.6.0"),
    ("paradex", SPOT, "4.6.0"), ("paradex", SWAP, "4.6.0"), ("bybit", SWAP, "4.4.100"), ("okx", SPOT, "4.4.100"), ("kraken", SPOT, "4.4.100")])
def test_a_change_that_an_older_ccxt_would_do_wrong_is_refused(exchange_id, symbol, since):
    async def refused(s, x):
        placed = await place(s, x, STOP)
        requests, [(_, text)] = await change(s, x, placed, 90.0)
        assert requests == [] and is_clear(x, text, "ccxt")
        assert "4.5.99" in text and since in text

        def is_same(what, seen, wanted):
            assert seen == wanted, what

        await is_still_there(s, x, placed, is_same, "refused")

    async def is_sent(s, x):
        placed = await place(s, x, STOP)
        requests, problems = await change(s, x, placed, 90.0)
        assert problems == []
        assert requests == [edit_of(exchange_id, symbol, replace(STOP, level=90.0))]

    with with_ccxt("4.5.99"):
        play(refused if since == "4.6.0" else is_sent, exchange_id, symbol, make=of_ccxt)
        play(is_sent, exchange_id, symbol)
    for version in ("4.6.0", "4.6.1", "4.10.0"):
        with with_ccxt(version):
            play(is_sent, exchange_id, symbol, make=of_ccxt)


def test_the_version_does_not_matter_for_an_order_in_the_words_of_the_user():
    async def script(s, x):
        placed = await place(s, x, STOP)
        assert placed.request == ("stop_market", "sell", 1.0, None, {"triggerPx": "90"})

    with with_ccxt("4.4.99"):
        play(script, "okx", SWAP, make=of_ccxt, broker_class=instead({"triggerPx": "90"}))

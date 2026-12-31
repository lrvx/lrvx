"""What an exchange is asked for when a strategy places a stop, a take-profit or a
trailing stop: `Strategy` to `CcxtBroker` to the real class of ccxt, up to the
request that the class is about to sign and send.

The last price is 100. A stop to sell and a take-profit to buy wait for a fall to
95, a stop to buy and a take-profit to sell wait for a rise to 105, and a limit
price is 1 further. Every exchange says that in fields of its own, which the
tables below spell out, each with a line on what tells the exchange the direction.
A level the last price has passed already is refused where the exchange itself
compares the two.

No request leaves the process: `request` of the exchange object writes down what
it is given and answers nothing, and anything that gets past it is an error.
"""
from __future__ import annotations

import asyncio
import functools
import json
import os
import re
import sys
from pathlib import Path
from dataclasses import dataclass, replace
from typing import Callable, Optional

import pytest

pro = pytest.importorskip("ccxt.pro")

sys.path.insert(0, os.path.dirname(__file__))

import ccxt  # noqa: E402
import ccxt.async_support as plain  # noqa: E402
import lrvx  # noqa: E402
from lrvx import _ccxt_triggers  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support import own_levels  # noqa: E402
from test_ccxt_unknown_placement import JumpingClock, Listener  # noqa: E402

VERSION = tuple(int(part) for part in re.findall(r"\d+", ccxt.__version__)[:3])
KEYS = dict(apiKey="k", secret="c2VjcmV0", password="p", uid="1", login="l", token="t",
            walletAddress="0x" + "1" * 40, privateKey="0x" + "2" * 64, accountId="1")
LAST = 100.0
QTY = 2.0


def older(*version):
    return VERSION < version


# --------------------------------------------------------------------------
# Orders


@dataclass(frozen=True)
class Order:
    take: bool
    buy: bool
    limit: bool
    closes: bool = False
    level: float = 0.0
    price: Optional[float] = None

    @property
    def rises(self):
        """Whether it waits for the price to rise to the level."""
        return self.buy != self.take

    def side(self, buy, sell):
        return buy if self.buy else sell

    def way(self, up, down):
        return up if self.rises else down

    def type(self, market, limit):
        return limit if self.limit else market

    def named(self, stop, stop_limit, take, take_limit):
        return self.type(take, take_limit) if self.take else self.type(stop, stop_limit)

    def __str__(self):
        return " ".join((self.named("stop_market", "stop_limit", "take_profit_market",
                                    "take_profit_limit"), self.side("buy", "sell")))


def order(take, buy, limit, closes=False):
    level = 105.0 if buy != take else 95.0
    return Order(take, buy, limit, closes, level,
                 (level + 1 if buy else level - 1) if limit else None)


def orders(closes=False):
    return [order(take, buy, limit, closes) for take in (False, True)
            for limit in (False, True) for buy in (False, True)]


# --------------------------------------------------------------------------
# What a request has to say
#
# An expected field is a number, a string, OURS for the client order id of the
# broker, THEIRS for an id that ccxt or the user gives, True for a flag that is set,
# False for one that is not set or not there, None for a field that must not be
# there, or a function that looks at the value. A dot in a name goes one level down.

OURS, THEIRS = object(), object()
NAMES = {OURS: "the id of the order", THEIRS: "an id of another"}
OUR_ID = re.compile(r"(t-)?lx[0-9a-f]{16}|0x[0-9a-f]{32}")


def says(got, want):
    if want is OURS:
        return isinstance(got, str) and bool(OUR_ID.fullmatch(got))
    if want is THEIRS:
        return got is None or not OUR_ID.fullmatch(got)
    if want is None:
        return got is None
    if want is True:
        return got is True or got == "true"
    if want is False:
        return got in (None, False, "false")
    if callable(want):
        return want(got)
    if isinstance(want, str):
        return got == want
    try:
        return float(got) == want
    except (TypeError, ValueError):
        return False


def look_up(body, name):
    for key in name.split("."):
        if isinstance(body, list):
            body = body[int(key)] if int(key) < len(body) else None
        elif isinstance(body, dict):
            body = body.get(key)
        else:
            return None
    return body


def leaves(body, path=""):
    inside = body.items() if isinstance(body, dict) else enumerate(body)
    for key, value in inside:
        name = f"{path}{key}"
        if isinstance(value, (dict, list)):
            yield from leaves(value, name + ".")
        else:
            yield name, value


def differences(sent, forms):
    """What is wrong with a request, given the forms of it that are right."""
    address, body = sent
    fields = dict(forms).get(address)
    if fields is None:
        return [f"sent to {address!r}, not to {' or '.join(repr(a) for a, _ in forms)}"]
    wrong = [f"{name} is {look_up(body, name)!r}, not "
             f"{NAMES[want] if want in (OURS, THEIRS) else repr(want)}"
             for name, want in fields.items() if not says(look_up(body, name), want)]
    wrong += [f"the id of the order is in {name}" for name, value in leaves(body)
              if name not in fields and says(value, OURS)]
    return [f"{what} in {address} {json.dumps(body, default=str)}" for what in wrong]


# --------------------------------------------------------------------------
# The tables

never = lambda o: False  # noqa: E731
anything = lambda got: True  # noqa: E731


@dataclass
class Row:
    place: Callable
    refuses: Callable = never  # the orders this exchange cannot be asked for
    by_last: Callable = never  # the ones it takes the direction of from the last price
    exists: tuple = (0,)  # the ccxt that has the class with this kind of market
    gone: bool = False  # whether only a ccxt before 4.6.0 has it
    since: tuple = (0,)  # the ccxt that places such an order right
    edit: Optional[Callable] = None
    edit_since: tuple = (0,)
    edit_refuses: Callable = never


SPOT, SWAP = {}, {}
ROWS = {"spot": SPOT, "swap": SWAP}
always = lambda o: True  # noqa: E731
is_market = lambda o: not o.limit  # noqa: E731
is_take = lambda o: o.take  # noqa: E731
is_market_buy = lambda o: o.buy and not o.limit  # noqa: E731

AFTER_4_4 = {
    **dict.fromkeys(("deepcoin", "backpack", "dydx"), (4, 5, 20)),
    **dict.fromkeys(("aster", "bullish"), (4, 5, 40)),
    **dict.fromkeys(("bybiteu", "weex", "pacifica", "lighter", "grvt", "extended"), (4, 5, 60)),
    **dict.fromkeys(("bybitid", "gateeu", "nado"), (4, 5, 90)),
    "bit2me": (4, 5, 93), "interactivebrokers": (4, 5, 94), "foxbit": (4, 5, 99)}
BYBITS = ("bybit", "bybiteu", "bybitid")
OKXS = ("okx", "okxus", "myokx")
GATES = ("gate", "gateeu")


def placed(table, *names, **rules):
    def add(place):
        for name in names:
            table[name] = Row(place, **{"exists": AFTER_4_4.get(name, (0,)), **rules})
        return place
    return add


def edited(table, *names, **rules):
    def add(edit):
        for name in names:
            table[name] = replace(table[name], edit=edit, **rules)
        return edit
    return add


# Each function gives the requests that are right for an order, as pairs of an
# address and the fields. More than one is for an older ccxt.


@placed(SPOT, "binance", "binanceus")
def binance_spot(o):
    # The type and the side: STOP_LOSS sells on a fall, TAKE_PROFIT on a rise, and
    # the other way round when they buy.
    return [("POST order", {
        "type": o.named("STOP_LOSS", "STOP_LOSS_LIMIT", "TAKE_PROFIT", "TAKE_PROFIT_LIMIT"),
        "side": o.side("BUY", "SELL"), "stopPrice": o.level, "price": o.price,
        "newClientOrderId": OURS})]


@edited(SPOT, "binance", "binanceus")
def binance_spot_edit(o):
    ((_, fields),) = binance_spot(o)
    return [[("POST order/cancelReplace", {
        **fields, "newClientOrderId": anything, "cancelOrderId": 77,
        "cancelReplaceMode": "STOP_ON_FAILURE"})]]


def binance_swap(moved):
    """`moved` is the ccxt that has an address of its own for such orders."""
    def place(o):
        # The type and the side, as on the spot market.
        fields = {"type": o.named("STOP_MARKET", "STOP", "TAKE_PROFIT_MARKET", "TAKE_PROFIT"),
                  "side": o.side("BUY", "SELL"), "price": o.price, "reduceOnly": o.closes}
        return [("POST algoOrder", {**fields, "algoType": "CONDITIONAL",
                                    "triggerPrice": o.level, "clientAlgoId": OURS})] \
            + [("POST order", {**fields, "stopPrice": o.level,
                               "newClientOrderId": OURS})] * older(*moved)
    return place


placed(SWAP, "binance", "binanceusdm")(binance_swap((4, 5, 40)))
placed(SWAP, "binancecoinm")(binance_swap((4, 5, 90)))


@placed(SPOT, "aster")
@placed(SWAP, "aster")
def aster(o):
    # The type and the side, as on Binance.
    fields = {"type": o.named("STOP_MARKET", "STOP", "TAKE_PROFIT_MARKET", "TAKE_PROFIT"),
              "side": o.side("BUY", "SELL"), "stopPrice": o.level, "price": o.price,
              "reduceOnly": o.closes}
    return [("POST v3/order", fields)] + [("POST v1/order", fields)] * older(4, 5, 60)


@edited(SPOT, "aster")
@edited(SWAP, "aster")
def aster_edit(o):
    # The exchange has no such request: the order is cancelled and placed again.
    old = {"orderId": 77}
    return [[("DELETE v3/order", old)] + [("DELETE v1/order", old)] * older(4, 5, 60), aster(o)]


@placed(SPOT, "kucoin")
def kucoin_spot(o):
    # `stop`: "loss" is at or below the stop price, "entry" at or above it.
    return [("POST stop-order", {
        "stop": o.way("entry", "loss"), "stopPrice": o.level, "side": o.side("buy", "sell"),
        "type": o.type("market", "limit"), "price": o.price, "clientOid": OURS})]


@placed(SWAP, "kucoin", exists=(4, 5, 60))
@placed(SWAP, "kucoinfutures")
def kucoin_swap(o):
    # `stop`: "up" or "down".
    return [("POST orders", {
        "stop": o.way("up", "down"), "stopPrice": o.level, "side": o.side("buy", "sell"),
        "type": o.type("market", "limit"), "price": o.price, "reduceOnly": o.closes,
        "clientOid": OURS})]


@placed(SPOT, "cryptocom")
@placed(SWAP, "cryptocom")
def cryptocom(o):
    # The type and the side: STOP_LOSS sells on a fall, TAKE_PROFIT on a rise.
    # ccxt has no name of the exchange for reduce-only, it hands on its own.
    return [("POST private/create-order", {
        "type": o.named("STOP_LOSS", "STOP_LIMIT", "TAKE_PROFIT", "TAKE_PROFIT_LIMIT"),
        "side": o.side("BUY", "SELL"), "ref_price": o.level, "price": o.price,
        "reduceOnly": o.closes})]


@placed(SPOT, "kraken")
def kraken(o):
    # The type and the side: stop-loss sells on a fall, take-profit on a rise.
    return [("POST AddOrder", {
        "ordertype": o.named("stop-loss", "stop-loss-limit", "take-profit", "take-profit-limit"),
        "type": o.side("buy", "sell"), "price": o.level, "price2": o.price,
        "cl_ord_id": OURS})]


@edited(SPOT, "kraken")
def kraken_edit(o):
    return [[("POST AmendOrder", {
        "txid": "77", "trigger_price": o.level, "limit_price": o.price})]]


@placed(SWAP, "krakenfutures")
def krakenfutures(o):
    # The type and the side: stp sells on a fall, take_profit on a rise.
    return [("POST sendorder", {
        "orderType": o.named("stp", "stp", "take_profit", "take_profit"),
        "side": o.side("buy", "sell"), "stopPrice": o.level, "limitPrice": o.price,
        "reduceOnly": o.closes, "cliOrdId": OURS})]


@edited(SWAP, "krakenfutures")
def krakenfutures_edit(o):
    return [[("POST editorder", {
        "orderId": "77", "stopPrice": o.level, "limitPrice": o.price})]]


@placed(SWAP, *OKXS)
def okx(o):
    # The sl or the tp fields and the side: sl sells on a fall, tp on a rise.
    # An order price of -1 is a market order.
    our, other = ("tp", "sl") if o.take else ("sl", "tp")
    return [("POST trade/order-algo", {
        "ordType": "conditional", "side": o.side("buy", "sell"),
        f"{our}TriggerPx": o.level, f"{our}OrdPx": o.price or -1,
        f"{other}TriggerPx": None, f"{other}OrdPx": None, "reduceOnly": o.closes,
        "tdMode": anything, "posSide": None, "clOrdId": THEIRS})]


@placed(SPOT, *OKXS)
def okx_spot(o):
    # An account that does not trade on margin takes no other mode.
    ((address, fields),) = okx(o)
    return [(address, {**fields, "tdMode": "cash"})]


@edited(SPOT, *OKXS)
@edited(SWAP, *OKXS)
def okx_edit(o):
    our, other = ("Tp", "Sl") if o.take else ("Sl", "Tp")
    return [[("POST trade/amend-algos", {
        "algoId": "77", f"new{our}TriggerPx": o.level, f"new{our}OrdPx": o.price or -1,
        f"new{other}TriggerPx": None, f"new{other}OrdPx": None})]]


@placed(SPOT, "gateio", refuses=is_market_buy, gone=True)
@placed(SPOT, *GATES, refuses=is_market_buy)
def gate_spot(o):
    # `trigger.rule`: ">=" or "<=".
    return [("POST price_orders", {
        "trigger.rule": o.way(">=", "<="), "trigger.price": o.level,
        "put.side": o.side("buy", "sell"), "put.type": o.type("market", "limit"),
        "put.price": o.price, "trigger.text": THEIRS})]


@placed(SWAP, "gateio", gone=True)
@placed(SWAP, *GATES)
def gate_swap(o):
    # `trigger.rule`: 1 is >=, 2 is <=. The sign of the size is the side, and a
    # price of 0 is a market order.
    return [("POST {settle}/price_orders", {
        "trigger.rule": o.way(1, 2), "trigger.price": o.level,
        "initial.size": o.side(QTY, -QTY), "initial.price": o.price or 0,
        "initial.reduce_only": o.closes, "initial.text": THEIRS})]


@edited(SWAP, *GATES, edit_since=(4, 6, 0))
def gate_swap_edit(o):
    return [[("PUT {settle}/price_orders/amend/{order_id}", {
        "order_id": "77", "trigger_price": o.level, "price": o.price,
        "size": o.side(QTY, -QTY)})]]


@placed(SPOT, "coinbaseadvanced", refuses=is_market, gone=True)
@placed(SPOT, "coinbase", refuses=is_market)
@placed(SWAP, "coinbaseadvanced", refuses=lambda o: o.closes or not o.limit, gone=True)
@placed(SWAP, "coinbase", refuses=lambda o: o.closes or not o.limit)
def coinbase(o):
    # `stop_direction`.
    stop = "order_configuration.stop_limit_stop_limit_gtc."
    return [("POST brokerage/orders", {
        stop + "stop_direction": o.way("STOP_DIRECTION_STOP_UP", "STOP_DIRECTION_STOP_DOWN"),
        stop + "stop_price": o.level, stop + "limit_price": o.price,
        "side": o.side("BUY", "SELL"), "client_order_id": OURS})]


def bybit(o):
    return {"side": o.side("Buy", "Sell"), "orderType": o.type("Market", "Limit"),
            "triggerPrice": o.level, "price": o.price, "orderLinkId": OURS}


@placed(SPOT, *BYBITS, by_last=always)
def bybit_spot(o):
    # The last price: the order waits until the price comes to the level.
    return [("POST v5/order/create", {**bybit(o), "category": "spot"})]


@placed(SWAP, *BYBITS)
def bybit_swap(o):
    # `triggerDirection`: 1 is a rise, 2 is a fall.
    return [("POST v5/order/create", {
        **bybit(o), "category": "linear", "triggerDirection": o.way(1, 2),
        "reduceOnly": o.closes})]


@edited(SPOT, *BYBITS)
@edited(SWAP, *BYBITS)
def bybit_edit(o):
    return [[("POST v5/order/amend", {
        "orderId": "77", "triggerPrice": o.level, "price": o.price})]]


def bitget(o):
    return {"side": o.side("buy", "sell"), "orderType": o.type("market", "limit"),
            "triggerPrice": o.level, "triggerType": "fill_price", "executePrice": o.price,
            "clientOid": OURS}


@placed(SPOT, "bitget", refuses=is_market_buy, by_last=always)
def bitget_spot(o):
    # The last price, which `triggerType` "fill_price" names.
    return [("POST v2/spot/trade/place-plan-order", bitget(o))]


@edited(SPOT, "bitget")
def bitget_spot_edit(o):
    return [[("POST v2/spot/trade/modify-plan-order", {
        "orderId": "77", "triggerPrice": o.level, "executePrice": o.price,
        "orderType": o.type("market", "limit")})]]


@placed(SWAP, "bitget", by_last=always)
def bitget_swap(o):
    # The last price, which `triggerType` "fill_price" names.
    return [("POST v2/mix/order/place-plan-order", {
        **bitget(o), "planType": "normal_plan",
        "reduceOnly": "YES" if o.closes else lambda got: got in (None, "NO")})]


@edited(SWAP, "bitget")
def bitget_swap_edit(o):
    return [[("POST v2/mix/order/modify-plan-order", {
        "orderId": "77", "newTriggerPrice": o.level, "newPrice": o.price,
        "newTriggerType": "fill_price"})]]


def bingx(o):
    return {"side": o.side("BUY", "SELL"), "stopPrice": o.level, "price": o.price}


@placed(SPOT, "bingx", by_last=always,
        # An older class wants the cost of a market order to sell as well.
        refuses=lambda o: not o.limit and (o.buy or older(4, 5, 90)))
def bingx_spot(o):
    # The last price.
    return [("POST trade/order", {
        **bingx(o), "type": o.type("TRIGGER_MARKET", "TRIGGER_LIMIT")})]


@placed(SWAP, "bingx")
def bingx_swap(o):
    # The type and the side: STOP_MARKET sells on a fall, TAKE_PROFIT_MARKET on a rise.
    return [("POST trade/order", {
        **bingx(o), "positionSide": "BOTH", "reduceOnly": o.closes,
        "type": o.named("STOP_MARKET", "STOP", "TAKE_PROFIT_MARKET", "TAKE_PROFIT")})]


@edited(SPOT, "bingx")
def bingx_spot_edit(o):
    ((_, fields),) = bingx_spot(o)
    return [[("POST trade/order/cancelReplace", {
        **fields, "cancelOrderId": "77", "cancelReplaceMode": "STOP_ON_FAILURE"})]]


@edited(SWAP, "bingx")
def bingx_swap_edit(o):
    ((_, fields),) = bingx_swap(o)
    return [[("POST trade/cancelReplace", {
        **fields, "cancelOrderId": "77", "cancelReplaceMode": "STOP_ON_FAILURE"})]]


@placed(SPOT, "whitebit", refuses=lambda o: o.take or is_market_buy(o))
def whitebit_spot(o):
    # The kind of order: a stop sells on a fall and buys on a rise.
    return [(f"POST order/stop_{o.type('market', 'limit')}", {
        "side": o.side("buy", "sell"), "activation_price": o.level, "price": o.price,
        "clientOrderId": OURS})]


@placed(SWAP, "whitebit", refuses=lambda o: o.take or o.limit, by_last=always)
def whitebit_swap(o):
    # The last price. ccxt has no name of the exchange for reduce-only, it hands on
    # its own.
    return [("POST order/collateral/trigger-market", {
        "side": o.side("buy", "sell"), "activation_price": o.level, "price": None,
        "reduceOnly": o.closes, "clientOrderId": OURS})]


@edited(SPOT, "whitebit")
@edited(SWAP, "whitebit", edit_refuses=lambda o: o.buy)
def whitebit_edit(o):
    return [[("POST order/modify", {
        "orderId": "77", "activation_price": o.level, "price": o.price})]]


@placed(SPOT, "woo", refuses=is_take, by_last=always)
@placed(SWAP, "woo", refuses=is_take, by_last=always)
def woo(o):
    # The last price.
    return [("POST trade/algoOrder", {
        "algoType": "STOP", "side": o.side("BUY", "SELL"), "type": o.type("MARKET", "LIMIT"),
        "triggerPrice": o.level, "price": o.price, "reduceOnly": o.closes})]


@edited(SPOT, "woo")
@edited(SWAP, "woo")
def woo_edit(o):
    fields = {"triggerPrice": o.level, "price": o.price}
    return [[("PUT trade/algoOrder", {**fields, "algoOrderId": "77"})]
            + [("PUT algo/order/{oid}", {**fields, "oid": "77"})] * older(4, 5, 90)]


@placed(SWAP, "woofipro", "modetrade", refuses=is_take, by_last=always)
def orderly(o):
    # The last price.
    return [("POST algo/order", {
        "algo_type": "STOP", "side": o.side("BUY", "SELL"), "type": o.type("MARKET", "LIMIT"),
        "trigger_price": o.level, "price": o.price, "reduce_only": o.closes})]


@placed(SPOT, "phemex")
def phemex_spot(o):
    # The type and the side: Stop sells on a fall, MarketIfTouched on a rise. Prices are
    # in units of 0.0001.
    return [("POST spot/orders", {
        "ordType": o.named("Stop", "StopLimit", "MarketIfTouched", "LimitIfTouched"),
        "side": o.side("Buy", "Sell"),
        "stopPxEp": o.level * 10_000, "priceEp": o.price and o.price * 10_000,
        "clOrdID": OURS})]


@edited(SPOT, "phemex")
def phemex_spot_edit(o):
    return [[("PUT spot/orders", {
        "orderID": "77", "stopPxEp": o.level * 10_000,
        "priceEp": o.price and o.price * 10_000})]]


@placed(SWAP, "phemex")
def phemex_swap(o):
    # The type and the side: Stop sells on a fall, MarketIfTouched on a rise.
    return [("POST g-orders", {
        "ordType": o.named("Stop", "StopLimit", "MarketIfTouched", "LimitIfTouched"),
        "side": o.side("Buy", "Sell"), "stopPxRp": o.level, "priceRp": o.price,
        "posSide": "Merged", "reduceOnly": o.closes, "clOrdID": OURS})]


@edited(SWAP, "phemex")
def phemex_swap_edit(o):
    return [[("PUT g-orders/replace", {
        "orderID": "77", "stopPxRp": o.level, "priceRp": o.price})]]


def bitfinex(kind):
    def place(o):
        # The type and the sign of the amount, which is the side: a stop sells on a
        # fall. The flag 1024 is reduce-only.
        return [("POST auth/w/order/submit", {
            "type": kind + o.type("STOP", "STOP LIMIT"), "amount": o.side(QTY, -QTY),
            "price": o.level, "price_aux_limit": o.price, "flags": 1024 if o.closes else None})]
    return place


placed(SPOT, "bitfinex", refuses=is_take)(bitfinex("EXCHANGE "))
placed(SWAP, "bitfinex", refuses=is_take)(bitfinex(""))


@edited(SPOT, "bitfinex")
@edited(SWAP, "bitfinex")
def bitfinex_edit(o):
    return [[("POST auth/w/order/update", {
        "id": 77, "price": o.level, "price_aux_limit": o.price})]]


@placed(SPOT, "huobi", refuses=is_market, gone=True)
@placed(SPOT, "htx", refuses=is_market)
def htx_spot(o):
    # `operator`: "gte" or "lte".
    return [("POST v1/order/orders/place", {
        "operator": o.way("gte", "lte"), "stop-price": o.level, "price": o.price,
        "type": o.side("buy-stop-limit", "sell-stop-limit"), "client-order-id": OURS})]


@placed(SWAP, "huobi", refuses=lambda o: o.closes, gone=True)
@placed(SWAP, "htx", refuses=lambda o: o.closes)
def htx_swap(o):
    # The sl or the tp fields and the side: sl sells on a fall, tp on a rise.
    our, other = ("tp", "sl") if o.take else ("sl", "tp")
    fields = {f"{our}_trigger_price": o.level, f"{our}_order_price": o.price,
              f"{other}_trigger_price": None, f"{other}_order_price": None}
    forms = [("POST v5/algo/order", {**fields, "type": our, "side": o.side("buy", "sell")})]
    if older(4, 5, 60):
        forms.append(("POST linear-swap-api/v1/swap_cross_tpsl_order", {
            **fields, "direction": o.side("buy", "sell"),
            f"{our}_order_price_type": o.type("market", "limit")}))
    return forms


def hitbtc(path):
    def place(o):
        # The type and the side: stopMarket sells on a fall, takeProfitMarket on a rise.
        return [(f"POST {path}", {
            "type": o.named("stopMarket", "stopLimit", "takeProfitMarket", "takeProfitLimit"),
            "side": o.side("buy", "sell"), "stop_price": o.level, "price": o.price,
            "reduce_only": o.closes})]
    return place


placed(SPOT, "hitbtc", "bequant")(hitbtc("spot/order"))
placed(SWAP, "hitbtc")(hitbtc("futures/order"))


@placed(SPOT, "deribit")
@placed(SWAP, "deribit")
@placed(SWAP, "coinbaseinternational", since=(4, 5, 90))
@placed(SPOT, "coinbaseinternational", since=(4, 5, 90), refuses=lambda o: o.take or not o.limit)
def deribit(o):
    # The type and the side: stop_market sells on a fall, take_market on a rise.
    return [(f"GET {o.side('buy', 'sell')}", {
        "type": o.named("stop_market", "stop_limit", "take_market", "take_limit"),
        "trigger_price": o.level, "price": o.price, "reduce_only": o.closes})]


@edited(SPOT, "deribit", "coinbaseinternational")
@edited(SWAP, "deribit", "coinbaseinternational")
def deribit_edit(o):
    return [[("GET edit", {"order_id": "77", "trigger_price": o.level, "price": o.price,
                           "reduce_only": o.closes})]]


def hyperliquid(o, path):
    trigger = f"{path}.t.trigger."
    return {
        f"{path}.b": lambda got: got is o.buy, f"{path}.r": lambda got: got is o.closes,
        trigger + "tpsl": "tp" if o.take else "sl", trigger + "triggerPx": o.level,
        trigger + "isMarket": lambda got: got is not o.limit,
        # A market order there is a limit order that gives way by 5%.
        f"{path}.p": o.price or (lambda got: abs(float(got) - o.level * o.side(1.05, 0.95)) < 0.1),
        f"{path}.c": OURS}


@placed(SPOT, "hyperliquid")
@placed(SWAP, "hyperliquid")
def hyperliquid_order(o):
    # `tpsl` and `b`, whether it buys: sl sells on a fall, tp on a rise.
    return [("POST exchange", {
        "action.type": "order", **hyperliquid(o, "action.orders.0")})]


@edited(SPOT, "hyperliquid")
@edited(SWAP, "hyperliquid")
def hyperliquid_edit(o):
    return [[("POST exchange", {
        "action.type": "batchModify", "action.modifies.0.oid": 77,
        **hyperliquid(o, "action.modifies.0.order"),
        "action.modifies.0.order.c": anything})]]


@placed(SWAP, "mexc", since=(4, 5, 91))
def mexc(o):
    # `triggerType`: 1 is >=, 2 is <=. `side` is 1 open long, 2 close short, 3 open
    # short, 4 close long; `orderType` is 1 limit, 5 market.
    return [("POST planorder/place", {
        "triggerType": o.way(1, 2), "triggerPrice": o.level, "price": o.price,
        "side": o.side(2, 4) if o.closes else o.side(1, 3), "positionMode": None,
        "orderType": o.type(5, 1)})]


@placed(SWAP, "weex", since=(4, 5, 90))
def weex(o):
    # The type and the side: STOP_MARKET sells on a fall, TAKE_PROFIT_MARKET on a rise.
    return [("POST capi/v3/algoOrder", {
        "type": o.named("STOP_MARKET", "STOP", "TAKE_PROFIT_MARKET", "TAKE_PROFIT"),
        "side": o.side("BUY", "SELL"), "triggerPrice": o.level, "price": o.price,
        "positionSide": "LONG" if o.buy != o.closes else "SHORT"})]


@placed(SWAP, "blofin", by_last=always)
def blofin(o):
    # The last price. An order price of -1 is a market order.
    return [("POST trade/order-algo", {
        "orderType": "trigger", "side": o.side("buy", "sell"), "triggerPrice": o.level,
        "orderPrice": o.price or -1, "positionSide": None, "reduceOnly": o.closes})]


@edited(SWAP, "blofin", edit_since=(4, 6, 0))
def blofin_edit(o):
    return [[("POST trade/amend-algo", {
        "algoId": "77", "newTriggerPrice": o.level, "newOrderPrice": o.price or -1})]]


@placed(SWAP, "hashkey", refuses=is_take, by_last=always)
def hashkey(o):
    # The last price. The side says whether it closes.
    return [("POST api/v1/futures/order", {
        "type": "STOP", "priceType": o.type("MARKET", "INPUT"), "stopPrice": o.level,
        "price": o.price, "side": o.side("BUY", "SELL") + ("_CLOSE" if o.closes else "_OPEN")})]


@placed(SWAP, "xt", by_last=always)
def xt(o):
    # The type and the side: STOP sells on a fall, TAKE_PROFIT on a rise. The position
    # side says whether it closes.
    return [("POST future/trade/v1/entrust/create-plan", {
        "entrustType": o.named("STOP_MARKET", "STOP", "TAKE_PROFIT_MARKET", "TAKE_PROFIT"),
        "orderSide": o.side("BUY", "SELL"),
        "stopPrice": o.level, "price": o.price,
        "positionSide": "LONG" if o.buy != o.closes else "SHORT"})]


def five_percent_worse(o):
    """Where even a market order has a price, it is a bound. A stop that has just
    triggered must get past the level."""
    bound = o.level * o.side(1.05, 0.95)
    return lambda got: abs(float(got) - bound) < 0.02


@placed(SPOT, "poloniex", refuses=lambda o: o.take or is_market_buy(o), by_last=always)
def poloniex(o):
    # The last price.
    return [("POST smartorders", {
        "type": o.type("STOP", "STOP_LIMIT"), "side": o.side("BUY", "SELL"),
        "stopPrice": o.level, "price": o.price})]


@placed(SPOT, "bit2me", refuses=lambda o: o.take or not o.limit, by_last=always)
def bit2me(o):
    # The last price.
    return [("POST v1/trading/order", {
        "orderType": "stop-limit", "side": o.side("buy", "sell"), "stopPrice": o.level,
        "price": o.price})]


def deepcoin(o):
    # The last price.
    return {"orderType": o.type("market", "limit"), "side": o.side("buy", "sell"),
            "triggerPrice": o.level, "price": o.price}


@placed(SPOT, "deepcoin", refuses=is_market_buy, by_last=always)
def deepcoin_spot(o):
    return [("POST deepcoin/trade/trigger-order", {
        **deepcoin(o), "productGroup": "Spot", "tdMode": "cash"})]


@placed(SWAP, "deepcoin", by_last=always)
def deepcoin_swap(o):
    # The position side says whether it closes.
    return [("POST deepcoin/trade/trigger-order", {
        **deepcoin(o), "productGroup": "Swap",
        "posSide": "long" if o.buy != o.closes else "short"})]


@placed(SPOT, "backpack", by_last=always)
@placed(SWAP, "backpack", by_last=always)
def backpack(o):
    # The last price. An order with `triggerQuantity` waits, one with `quantity` does not.
    return [("POST api/v1/order", {
        "orderType": o.type("Market", "Limit"), "side": o.side("Bid", "Ask"),
        "triggerPrice": o.level, "price": o.price, "triggerQuantity": QTY, "quantity": None,
        "reduceOnly": o.closes})]


@edited(SPOT, "backpack")
@edited(SWAP, "backpack")
def backpack_edit(o):
    return [[("DELETE api/v1/order", {"orderId": "77"})], backpack(o)]


@placed(SPOT, "bitvavo")
def bitvavo(o):
    # The type and the side: stopLoss sells on a fall, takeProfit on a rise.
    return [("POST order", {
        "orderType": o.named("stopLoss", "stopLossLimit", "takeProfit", "takeProfitLimit"),
        "side": o.side("buy", "sell"), "triggerAmount": o.level, "price": o.price})]


@edited(SPOT, "bitvavo")
def bitvavo_edit(o):
    return [[("PUT order", {"orderId": "77", "triggerAmount": o.level, "price": o.price})]]


@placed(SPOT, "bitopro", refuses=is_market)
def bitopro(o):
    # `condition`: ">=" or "<=".
    return [("POST orders/{pair}", {
        "type": lambda got: got.lower() == "stop_limit", "condition": o.way(">=", "<="),
        "action": lambda got: got.lower() == o.side("buy", "sell"), "stopPrice": o.level,
        "price": o.price})]


@placed(SPOT, "coinbaseexchange", refuses=is_market)
def coinbaseexchange(o):
    # `stop`: "loss" is at or below the stop price, "entry" at or above it.
    return [("POST orders", {
        "stop": o.way("entry", "loss"), "stop_price": o.level, "side": o.side("buy", "sell"),
        "type": "limit", "price": o.price})]


@edited(SPOT, "coinbaseexchange")
def coinbaseexchange_edit(o):
    return [[("DELETE orders/{id}", {"id": "77"})], coinbaseexchange(o)]


@placed(SPOT, "cex", refuses=is_take, by_last=always)
def cex(o):
    # The last price.
    return [("POST do_my_new_order", {
        "orderType": o.type("Stop", "StopLimit"), "side": o.side("BUY", "SELL"),
        "stopPrice": o.level, "price": o.price})]


@placed(SPOT, "gemini", refuses=lambda o: o.take or not o.limit, by_last=always)
@placed(SWAP, "gemini", refuses=lambda o: o.take or not o.limit, by_last=always)
def gemini(o):
    # The last price. ccxt has no name of the exchange for reduce-only, it hands on
    # its own.
    return [("POST v1/order/new", {
        "type": "exchange stop limit", "side": o.side("buy", "sell"), "stop_price": o.level,
        "price": o.price, "reduceOnly": o.closes})]


@edited(SPOT, "gemini")
@edited(SWAP, "gemini")
def gemini_edit(o):
    return [[("POST v1/order/cancel", {"order_id": 77})], gemini(o)]


@placed(SPOT, "alpaca", refuses=lambda o: o.take or not o.limit, by_last=always)
def alpaca(o):
    # The last price.
    return [("POST v2/orders", {
        "type": "stop_limit", "side": o.side("buy", "sell"), "stop_price": o.level,
        "limit_price": o.price})]


@edited(SPOT, "alpaca")
def alpaca_edit(o):
    return [[("PATCH v2/orders/{order_id}", {
        "order_id": "77", "stop_price": o.level, "limit_price": o.price})]]


@placed(SPOT, "bullish", refuses=lambda o: o.take or not o.limit, by_last=always)
@placed(SWAP, "bullish", refuses=lambda o: o.take or not o.limit, by_last=always)
def bullish(o):
    # The last price. ccxt has no name of the exchange for reduce-only, it hands on
    # its own.
    return [("POST v2/orders", {
        "type": "STOP_LIMIT", "side": o.side("BUY", "SELL"), "stopPrice": o.level,
        "price": o.price, "reduceOnly": o.closes})]


@placed(SPOT, "foxbit", refuses=is_take, by_last=always)
def foxbit(o):
    # The last price.
    return [("POST orders", {
        "type": o.type("STOP_MARKET", "STOP_LIMIT"), "side": o.side("BUY", "SELL"),
        "stop_price": o.level, "price": o.price})]


@placed(SPOT, "blockchaincom", refuses=is_take, by_last=always)
def blockchaincom(o):
    # The last price.
    return [("POST orders", {
        "ordType": o.type("STOP", "STOPLIMIT"), "side": o.side("BUY", "SELL"),
        "stopPx": o.level, "price": o.price})]


@placed(SPOT, "hollaex", refuses=is_take, by_last=always)
def hollaex(o):
    # The last price.
    return [("POST order", {
        "type": o.type("market", "limit"), "side": o.side("buy", "sell"), "stop": o.level,
        "price": o.price})]


@edited(SPOT, "hollaex")
def hollaex_edit(o):
    return [[("DELETE order", {"order_id": "77"})], hollaex(o)]


@placed(SPOT, "ndax", refuses=is_take, by_last=always)
def ndax(o):
    # The last price, which `PegPriceType` 1 names. Side 0 buys; type 3 is a stop, 4 a
    # stop with a limit price.
    return [("POST SendOrder", {
        "OrderType": o.type(3, 4), "Side": o.side(0, 1), "StopPrice": o.level,
        "LimitPrice": o.price, "PegPriceType": 1})]


@placed(SPOT, "pacifica", refuses=is_take, by_last=always)
@placed(SWAP, "pacifica", refuses=is_take, by_last=always)
def pacifica(o):
    # The last price.
    return [("POST orders/stop/create", {
        "side": o.side("bid", "ask"), "stop_order.stop_price": o.level,
        "stop_order.limit_price": o.price, "reduce_only": o.closes})]


@placed(SPOT, "interactivebrokers", refuses=is_take, by_last=always)
@placed(SWAP, "interactivebrokers", refuses=is_take, by_last=always)
def interactivebrokers(o):
    # The last price. Without `tif` it would live until the end of the day.
    fields = {"orderType": o.type("STP", "STOP_LIMIT"), "side": o.side("BUY", "SELL"),
              "auxPrice": o.level, "price": o.price or o.level, "tif": "GTC",
              "reduceOnly": o.closes}
    return [("POST v1/api/iserver/account/:accountId/orders", {
        f"orders.0.{name}": value for name, value in fields.items()})]


@edited(SPOT, "interactivebrokers")
@edited(SWAP, "interactivebrokers")
def interactivebrokers_edit(o):
    return [[("POST v1/api/iserver/account/:accountId/order/:orderId", {
        "orderId": "77", "auxPrice": o.level, "price": o.price or o.level, "tif": "GTC"})]]


@placed(SPOT, "paradex")
@placed(SWAP, "paradex")
def paradex(o):
    # A flag. The type is that of a stop for a take-profit as well.
    flag = o.way("STOP_CONDITION_ABOVE_TRIGGER", "STOP_CONDITION_BELOW_TRIGGER")
    flags = ["REDUCE_ONLY"] * o.closes + [flag]
    return [("POST orders", {
        "type": o.type("STOP_MARKET", "STOP_LIMIT"), "side": o.side("BUY", "SELL"),
        "trigger_price": o.level, "price": o.price, "flags": lambda got: sorted(got) == flags})]


@edited(SPOT, "paradex", edit_since=(4, 6, 0))
@edited(SWAP, "paradex", edit_since=(4, 6, 0))
def paradex_edit(o):
    return [[("PUT orders/{order_id}", {
        "order_id": "77", "trigger_price": o.level, "price": o.price})]]


@placed(SPOT, "derive", since=(4, 5, 90))
@placed(SWAP, "derive", since=(4, 5, 90))
def derive(o):
    # The type of the trigger and the side: stoploss sells on a fall, takeprofit on a rise.
    return [("POST order", {
        "trigger_type": o.named("stoploss", "stoploss", "takeprofit", "takeprofit"),
        "order_type": o.type("market", "limit"), "direction": o.side("buy", "sell"),
        "trigger_price": o.level, "limit_price": o.price or five_percent_worse(o),
        "reduce_only": o.closes})]


@placed(SPOT, "lighter")
@placed(SWAP, "lighter")
def lighter(o):
    # The type and the side: 2 and 3 are a stop and a stop with a limit price, 4 and 5 the
    # take-profits. A market order is to be filled at once or not at all, which is 0.
    # Prices are in cents.
    worst = five_percent_worse(o)
    return [("POST sendTx", {
        "tx_info.order_type": o.named(2, 3, 4, 5), "tx_info.is_ask": o.side(0, 1),
        "tx_info.trigger_price": o.level * 100, "tx_info.time_in_force": o.type(0, 1),
        "tx_info.avg_execution_price": o.price * 100 if o.price else (
            lambda got: worst(got / 100)),
        "tx_info.reduce_only": 1 if o.closes else 0,
        "tx_info.order_expiry": lambda got: got != 0})]


@edited(SPOT, "lighter")
@edited(SWAP, "lighter")
def lighter_edit(o):
    worst = five_percent_worse(o)
    return [[("POST sendTx", {
        "tx_info.index": 77, "tx_info.trigger_price": o.level * 100,
        "tx_info.price": o.price * 100 if o.price else lambda got: worst(got / 100)})]]


@placed(SPOT, "nado")
@placed(SWAP, "nado")
def nado(o):
    # `oracle_price_above` or `oracle_price_below`. Numbers are in units of 1e-18. The low
    # bits of the appendix are the version, then the kind of order: 1 << 9 is to be
    # filled at once, 1 << 11 is reduce-only and 1 << 12 waits for a price.
    path = "place_order.trigger.price_trigger.price_requirement.oracle_price_"
    order, worst = "place_order.order.", five_percent_worse(o)
    kind = o.type(1 << 9, 0) | (1 << 11 if o.closes else 0) | 1 << 12 | 1
    return [("POST execute", {
        path + o.way("above", "below"): o.level * 1e18, path + o.way("below", "above"): None,
        order + "amount": o.side(QTY, -QTY) * 1e18,
        order + "priceX18": o.price * 1e18 if o.price else lambda got: worst(int(got) / 1e18),
        order + "appendix": kind})]


@placed(SWAP, "grvt")
def grvt(o):
    # The type of the trigger and the side: STOP_LOSS sells on a fall, TAKE_PROFIT on a rise.
    trigger, leg = "order.metadata.trigger.", "order.legs.0."
    return [("POST full/v1/create_order", {
        trigger + "trigger_type": "TAKE_PROFIT" if o.take else "STOP_LOSS",
        trigger + "tpsl.trigger_price": o.level, leg + "limit_price": o.price,
        leg + "is_buying_asset": lambda got: got is o.buy,
        "order.is_market": lambda got: got is not o.limit, "order.reduce_only": o.closes})]


@edited(SWAP, "grvt")
def grvt_edit(o):
    return [[("POST full/v1/cancel_order", {"order_id": "77"})], grvt(o)]


@placed(SWAP, "extended")
def extended(o):
    # `trigger.direction`: "UP" or "DOWN".
    return [("POST user/order", {
        "type": "CONDITIONAL", "side": o.side("BUY", "SELL"),
        "trigger.direction": o.way("UP", "DOWN"), "trigger.triggerPrice": o.level,
        "price": o.price or five_percent_worse(o), "timeInForce": o.type("IOC", "GTT"),
        "reduceOnly": o.closes})]


@placed(SWAP, "apex", since=(4, 5, 20))
def apex(o):
    # The type and the side: STOP_MARKET sells on a fall, TAKE_PROFIT_MARKET on a rise.
    return [("POST v3/order", {
        "type": o.named("STOP_MARKET", "STOP_LIMIT", "TAKE_PROFIT_MARKET",
                        "TAKE_PROFIT_LIMIT"),
        "side": o.side("BUY", "SELL"), "triggerPrice": o.level,
        "price": o.price or five_percent_worse(o), "reduceOnly": o.closes})]


@placed(SWAP, "dydx")
def dydx(o):
    # `conditionType` and the side: 1 is a stop, which sells on a fall, 2 a take-profit.
    # Side 1 buys. Prices are in units of 0.00001, and a market order is to be filled at
    # once or not at all, which is 1.
    worst = five_percent_worse(o)
    return [("GET broadcast_tx_sync", {
        "tx.conditionType": 2 if o.take else 1, "tx.side": o.side(1, 2),
        "tx.conditionalOrderTriggerSubticks": o.level * 1e5,
        "tx.subticks": o.price * 1e5 if o.price else lambda got: (
            got is not None and worst(int(got) / 1e5)),
        "tx.timeInForce": o.type(1, 0), "tx.reduceOnly": o.closes})]


# These five are only in a ccxt before 4.6.0.


@placed(SPOT, "ascendex", refuses=is_take, by_last=always, gone=True)
@placed(SWAP, "ascendex", refuses=is_take, by_last=always, gone=True)
def ascendex(o):
    # The last price.
    fields = {"orderType": o.type("stop_market", "stop_limit"), "side": o.side("buy", "sell"),
              "stopPrice": o.level, "orderPrice": o.price}
    return [("POST order", fields),
            ("POST futures/order", {**fields, "execInst": "ReduceOnly" if o.closes else None})]


@placed(SPOT, "oxfun", refuses=is_take, by_last=always, gone=True)
@placed(SWAP, "oxfun", refuses=is_take, by_last=always, gone=True)
def oxfun(o):
    # The last price. ccxt has no name of the exchange for reduce-only, it hands on
    # its own.
    fields = {"orderType": o.type("STOP_MARKET", "STOP_LIMIT"), "side": o.side("BUY", "SELL"),
              "stopPrice": o.level, "limitPrice": o.price}
    fields["reduceOnly"] = o.closes
    return [("POST v3/orders/place", {
        f"orders.0.{name}": value for name, value in fields.items()})]


@placed(SPOT, "exmo", refuses=lambda o: o.take or o.limit, by_last=always, gone=True)
def exmo(o):
    # The last price.
    return [("POST stop_market_order_create", {
        "type": o.side("buy", "sell"), "trigger_price": o.level})]


@placed(SPOT, "okcoin", gone=True)
def okcoin(o):
    # As on OKX.
    our, other = ("tp", "sl") if o.take else ("sl", "tp")
    return [("POST trade/order-algo", {
        "ordType": "conditional", "side": o.side("buy", "sell"), "tdMode": "cash",
        f"{our}TriggerPx": o.level, f"{our}OrdPx": o.price or -1,
        f"{other}TriggerPx": None, f"{other}OrdPx": None})]


@placed(SWAP, "bydfi", gone=True)
def bydfi(o):
    # The type and the side: STOP sells on a fall, TAKE_PROFIT on a rise.
    fields = {"type": o.named("STOP_MARKET", "STOP", "TAKE_PROFIT_MARKET", "TAKE_PROFIT"),
              "side": o.side("BUY", "SELL"), "stopPrice": o.level, "price": o.price,
              "reduceOnly": o.closes}
    return [("POST v1/fapi/trade/place_order", fields), ("POST v1/swap/trade/place_order", fields)]


# --------------------------------------------------------------------------
# Trailing stops: 1.5 percent, or 2.0 in the price


@dataclass
class Trail:
    percent: Optional[Callable] = None
    amount: Optional[Callable] = None
    percent_since: tuple = (0,)
    amount_since: tuple = (0,)
    needs: Optional[dict] = None  # what the user has to add for the exchange


def binance_trail(moved):
    def place(o):
        fields = {"type": "TRAILING_STOP_MARKET", "side": o.side("BUY", "SELL"),
                  "callbackRate": 1.5, "reduceOnly": o.closes}
        return [("POST algoOrder", {**fields, "algoType": "CONDITIONAL",
                                    "clientAlgoId": OURS})] \
            + [("POST order", {**fields, "newClientOrderId": OURS})] * older(*moved)
    return place


def aster_trail(o):
    # ccxt leaves the size out, the broker puts it in.
    fields = {"type": "TRAILING_STOP_MARKET", "side": o.side("BUY", "SELL"),
              "callbackRate": 1.5, "quantity": QTY, "reduceOnly": o.closes}
    return [("POST v3/order", fields)] + [("POST v1/order", fields)] * older(4, 5, 60)


def bydfi_trail(o):
    fields = {"type": "TRAILING_STOP_MARKET", "side": o.side("BUY", "SELL"),
              "callbackRate": 1.5, "reduceOnly": o.closes}
    return [("POST v1/fapi/trade/place_order", fields), ("POST v1/swap/trade/place_order", fields)]


def okx_trail(**distance):
    return lambda o: [("POST trade/order-algo", {
        "ordType": "move_order_stop", "side": o.side("buy", "sell"), "callbackRatio": None,
        "callbackSpread": None, **distance, "reduceOnly": o.closes, "clOrdId": THEIRS})]


def htx_trail(o):
    fields = {"callback_rate": 0.015, "active_price": 101, "reduce_only": 1 if o.closes else False}
    forms = [("POST v5/algo/order", {**fields, "type": "trailing_stop",
                                     "side": o.side("buy", "sell")})]
    return forms + [("POST linear-swap-api/v1/swap_cross_track_order", {
        **fields, "direction": o.side("buy", "sell")})] * older(4, 5, 60)


def bingx_trail(**distance):
    return lambda o: [("POST trade/order", {
        "type": "TRAILING_STOP_MARKET", "side": o.side("BUY", "SELL"), "priceRate": None,
        "price": None, **distance, "reduceOnly": o.closes})]


def hyperliquid_trail(name, distance):
    return lambda o: [("POST exchange", {
        "action.type": "trailingStop", "action.isBuy": lambda got: got is o.buy,
        "action.reduceOnly": lambda got: got is o.closes,
        f"action.retracement.{name}": distance})]


def xt_trail(callback, distance):
    return lambda o: [("POST future/trade/v1/entrust/create-track", {
        "callback": callback, "callbackVal": distance, "orderSide": o.side("BUY", "SELL"),
        "positionSide": "LONG" if o.buy != o.closes else "SHORT"})]


def kraken_trail(distance):
    return lambda o: [("POST AddOrder", {
        "ordertype": "trailing-stop", "type": o.side("buy", "sell"), "cl_ord_id": OURS,
        "price": lambda got: re.sub(r"\.0+(?=%|$)", "", got) == distance})]


def bitfinex_trail(kind):
    return lambda o: [("POST auth/w/order/submit", {
        "type": kind + "TRAILING STOP", "amount": o.side(QTY, -QTY), "price_trailing": 2.0,
        "flags": 1024 if o.closes else None})]


def deribit_trail(o):
    return [(f"GET {o.side('buy', 'sell')}", {
        "type": "trailing_stop", "trigger_offset": 2.0, "reduce_only": o.closes})]


OKX_TRAIL = Trail(okx_trail(callbackRatio=0.015), okx_trail(callbackSpread=2.0),
                  amount_since=(4, 5, 89))
TRAILS = {
    "spot": {**dict.fromkeys(OKXS, OKX_TRAIL),
             "kraken": Trail(kraken_trail("+1.5%"), kraken_trail("+2")),
             "bitfinex": Trail(amount=bitfinex_trail("EXCHANGE "))},
    "swap": {"aster": Trail(aster_trail), "bydfi": Trail(bydfi_trail),
             **dict.fromkeys(("binance", "binanceusdm"), Trail(binance_trail((4, 5, 40)))),
             "binancecoinm": Trail(binance_trail((4, 5, 90))),
             **dict.fromkeys(OKXS, OKX_TRAIL),
             **dict.fromkeys(("htx", "huobi"),
                             Trail(htx_trail, needs={"trailingTriggerPrice": 101.0})),
             "bingx": Trail(bingx_trail(priceRate=0.015), bingx_trail(price=2.0)),
             "hyperliquid": Trail(hyperliquid_trail("pct", "1.5%"), hyperliquid_trail("px", 2.0),
                                  percent_since=(4, 6, 0), amount_since=(4, 6, 0)),
             "xt": Trail(xt_trail("PROPORTION", 0.015), xt_trail("FIXED", 2.0),
                         percent_since=(4, 5, 74), amount_since=(4, 5, 74)),
             "bitfinex": Trail(amount=bitfinex_trail("")),
             "deribit": Trail(amount=deribit_trail)}}


# --------------------------------------------------------------------------
# An exchange without a network


class Sent(Exception):
    """A request got as far as the network."""


IDS = {"okx": "BTC-USDT-SWAP", "gate": "BTC_USDT", "htx": "BTC-USDT", "blofin": "BTC-USDT",
       "kucoin": "BTC-USDT", **dict.fromkeys(("interactivebrokers", "lighter", "nado", "ndax"), "1")}
SPOT_TYPES = ["LIMIT", "LIMIT_MAKER", "MARKET", "STOP_LOSS", "STOP_LOSS_LIMIT", "TAKE_PROFIT",
              "TAKE_PROFIT_LIMIT"]
SWAP_TYPES = ["LIMIT", "MARKET", "STOP", "STOP_MARKET", "TAKE_PROFIT", "TAKE_PROFIT_MARKET",
              "TRAILING_STOP_MARKET"]


def market_of(exchange, kind):
    spot, option = kind == "spot", kind == "option"
    inverse = exchange.id == "binancecoinm" or kind == "inverse"
    kind = "swap" if inverse else kind
    quote, settle = ("USD", "BTC") if inverse else ("USDT", "USDT")
    symbol = f"BTC/{quote}" + ("" if spot else f":{settle}") + ("-271231-100-C" if option else "")
    steps = {4: (0.01, 0.01), 2: (2, 2), 3: (5, 8)}[exchange.precisionMode]
    info = {"quoteAsset": quote, "orderTypes": SPOT_TYPES if spot else SWAP_TYPES}
    market = {
        "id": "btcusdt" if spot and exchange.id == "htx" else IDS.get(exchange.id, "BTCUSDT"),
        "symbol": symbol, "base": "BTC", "quote": quote, "baseId": "1", "quoteId": "2",
        "settle": None if spot else settle, "settleId": None if spot else settle, "type": kind,
        "spot": spot, "margin": False, "swap": kind == "swap", "future": False, "option": option,
        "contract": not spot, "linear": None if spot else not inverse,
        "inverse": None if spot else inverse, "contractSize": None if spot else 1.0,
        "active": True, "taker": 0.001, "maker": 0.001,
        "precision": {"price": steps[0], "amount": steps[1]},
        "limits": {"amount": {"min": 0.01, "max": None}, "price": {"min": None, "max": None},
                   "cost": {"min": None, "max": None}, "leverage": {}},
        "stock": False, "info": info}
    if exchange.id == "phemex":  # how it scales a number to an integer
        market.update(priceScale=4, valueScale=8, ratioScale=8)
        info.update(priceScale=4, valueScale=8)
    if option:
        market.update(strike=100.0, optionType="call", expiry=1_830_000_000_000)
    return exchange.safe_market_structure(market)


def gives(value):
    async def give(*args, **kwargs):
        return value
    return give


def signs_nothing(order, *args, **kwargs):
    return order


async def signs_nothing_later(order, *args, **kwargs):
    return order


# What some classes want before they make a request: an account that they would ask for,
# a session, a signature, or what they were told of the market. A signature comes out as
# what is signed.


def prepare_ascendex(exchange, market):
    exchange.load_accounts = gives([{"id": "1"}])
    exchange.accounts = [{"id": "1", "info": {}}]
    exchange.options["account-group"] = "1"


def prepare_apex(exchange, market):
    exchange.get_account_id, exchange.get_seeds = gives("1"), lambda: "0x1"
    exchange.get_zk_contract_signature_obj = gives("signature")


def prepare_bitvavo(exchange, market):
    exchange.options["operatorId"] = 1


def prepare_bullish(exchange, market):
    exchange.options["tradingAccountId"] = "1"
    exchange.load_account = gives("1")
    exchange.sign_in = exchange.handle_token = gives("token")


def prepare_cex(exchange, market):
    exchange.options["createOrder"] = {"accountId": "1"}


def prepare_coinbaseinternational(exchange, market):
    async def portfolio(method, params=None):
        return ["1", params or {}]
    exchange.sign_in = exchange.authenticate = exchange.authenticate_v2 = gives("token")
    exchange.options.update(accessToken="token", portfolio="1")
    exchange.handle_portfolio_and_params = portfolio


def prepare_derive(exchange, market):
    exchange.options.update(
        subaccount_id=1, max_fee="1", deriveWalletAddress="0x" + "4" * 40)
    market["info"].update(base_asset_address="0x" + "5" * 40, base_asset_sub_id="0")


def prepare_dydx(exchange, market):
    market["info"].update(
        atomicResolution="-10", quantumConversionExponent="-9", clobPairId="0")
    exchange.retrieve_credentials = lambda: {"privateKey": "1"}
    exchange.get_wallet_address = lambda: "dydx1x"
    exchange.fetch_dydx_account = gives({})
    exchange.fetch_latest_block_height = gives(1)
    exchange.sign_dydx_tx = lambda key, request, *args: request["value"]["order"]


def prepare_extended(exchange, market):
    market["info"]["l2Config"] = {
        "syntheticId": "0x1", "collateralId": "0x2", "syntheticResolution": 1_000_000,
        "collateralResolution": 1_000_000}
    exchange.fetch_extended_account = gives({"l2Key": "0x1", "l2Vault": "1"})


def prepare_grvt(exchange, market):
    market["info"].update(instrument_hash="0x1", base_decimals=9)
    exchange.load_markets_and_sign_in = gives(True)
    exchange.get_sub_account_id = lambda params=None: "1"
    exchange.create_signed_request = signs_nothing


def prepare_interactivebrokers(exchange, market):
    async def account(params=None):
        return ["1", params or {}]
    exchange.authenticate, exchange.load_account_id = gives(None), account
    market["info"]["assetClass"] = "STK"


def prepare_lighter(exchange, market):
    async def index(params, *args):
        return [1, params]
    market["info"].update(size_decimals="2", price_decimals="2")
    exchange.options.update(apiKeyIndex=1, accountIndex=1)
    exchange.load_account, exchange.fetch_nonce = gives("signer"), gives(1)
    exchange.check_if_standard_tier = gives(True)
    exchange.handle_account_index = index
    exchange.get_lighter_private_key = lambda *args: "key"
    exchange.lighter_sign_create_order = lambda signer, order: (1, order)
    exchange.lighter_sign_modify_order = lambda signer, order: (1, order)


def prepare_nado(exchange, market):
    exchange.query_contracts = gives({"chain_id": "1", "endpoint_addr": "0x" + "3" * 40})


def prepare_ndax(exchange, market):
    exchange.options["accountId"] = 1
    exchange.accounts = [{"id": "1"}]
    exchange.load_accounts = gives(exchange.accounts)


def prepare_pacifica(exchange, market):
    exchange.handle_builder_fee_approval = gives(True)
    exchange.sign_message = lambda *args, **kwargs: "signature"


def prepare_paradex(exchange, market):
    exchange.authenticate_rest = gives("token")
    exchange.sign_order_request = signs_nothing_later
    # An older ccxt signs inside create_order().
    exchange.retrieve_account = gives({"address": "0x1", "privateKey": "1"})
    exchange.prepare_paradex_domain = gives({})
    exchange.starknet_encode_structured_data = exchange.starknet_sign = lambda *args: "signature"


PREPARED = {name[len("prepare_"):]: prepare for name, prepare in list(globals().items())
            if name.startswith("prepare_")}


def real_exchange(name, kind, last=LAST, uta=False):
    """The class of ccxt with one market, and with a list for its requests."""
    exchange = getattr(pro, name)(dict(KEYS))
    market = market_of(exchange, kind)
    for _ in range(2):  # the first call gives the class its currencies
        exchange.set_markets([market])
    market = exchange.market(market["symbol"])
    # The account is an ordinary one, so the class need not ask. Hyperliquid has the
    # requests behind it that go before the first order.
    exchange.options.update(
        enableUnifiedAccount=False, enableUnifiedMargin=False, unifiedAccount=False,
        portfolioMargin=False, uta=uta, refSet=True, builderFee=False, approvedBuilderFee=True)
    exchange.wire, exchange.tickers = [], 0
    if name in PREPARED:
        PREPARED[name](exchange, market)

    async def request(path, api="public", method="GET", params=None, headers=None, body=None,
                      config=None):
        given = params or body or {}
        exchange.wire.append(
            (f"{method} {path}", json.loads(given) if isinstance(given, str) else given))
        raise Sent(path)

    def answered(call):
        @functools.wraps(call)
        async def answer(*args, **kwargs):
            try:
                return await call(*args, **kwargs)
            except Sent:
                return {"id": "77", "status": "open", "symbol": market["symbol"], "info": {}}
        return answer

    async def markets(*args, **kwargs):
        return exchange.markets

    async def ticker(symbol, *args, **kwargs):
        exchange.tickers += 1
        if last is None:
            raise ccxt.NetworkError("no ticker today")
        return {"symbol": symbol, "last": last, "info": {}}

    async def status(order_id, *args, **kwargs):
        return {"id": order_id, "status": "open", "symbol": market["symbol"], "info": {}}

    async def silence(*args, **kwargs):
        await asyncio.Event().wait()

    async def accounts(*args, **kwargs):
        return [{"id": "1", "type": "spot"}]

    async def account(*args, **kwargs):
        return "1"

    for attribute in dir(type(exchange)):
        if attribute.startswith(("watch", "un_watch", "unWatch")):  # the streams, and `watch`
            setattr(exchange, attribute, silence)
    if type(exchange).edit_order is not plain.Exchange.edit_order:
        exchange.edit_order = answered(exchange.edit_order)
    exchange.create_order = answered(exchange.create_order)
    exchange.cancel_order = answered(exchange.cancel_order)
    exchange.request, exchange.fetch_ticker = request, ticker
    exchange.load_markets = markets
    exchange.fetch_order = exchange.fetch_open_order = status  # the broker asks how it is
    if name in ("htx", "huobi"):
        exchange.load_accounts, exchange.fetch_account_id_by_type = accounts, account
    return exchange


@pytest.fixture(autouse=True)
def no_network(monkeypatch):
    """Whatever gets past `request` fails the test, even if the broker forgives it."""
    escaped = []

    async def fetch(self, url, *args, **kwargs):
        escaped.append(url)
        raise AssertionError(f"a request to {url}")

    async def connect(self, *args, **kwargs):
        escaped.append(args)
        raise AssertionError(f"a connection to {args}")

    monkeypatch.setattr(plain.Exchange, "fetch", fetch)
    monkeypatch.setattr(asyncio.SelectorEventLoop, "create_connection", connect)
    yield
    assert escaped == []


NOTHING = object()


class Broker(CcxtBroker):
    """The broker of a user who may add params of his own, or give all of them. With
    NOTHING his order_params() has no return."""

    added = {}
    given = None

    def order_params(self, ccxt_sym, sig):
        if self.given is NOTHING:
            return None
        if self.given is not None:
            return dict(self.given)
        return {**super().order_params(ccxt_sym, sig), **self.added}


class Session:
    """A strategy on a broker that runs, and what it makes the exchange get."""

    def __init__(self, name, kind, *, added=None, **exchange):
        self.exchange = real_exchange(name, kind, **exchange)
        self.errors = []
        self.broker = Broker(name, exchange=self.exchange,
                             on_error=lambda where, e: self.errors.append(f"{where}: {e!r}"))
        self.broker.added = added or {}

    async def __aenter__(self):
        (self.ccxt_symbol,) = self.exchange.markets
        self.symbol = await self.broker.add_symbol(self.ccxt_symbol)
        self.strategy = Listener([self.symbol])
        self.broker.add_strategy(self.strategy)
        self.run = asyncio.create_task(self.broker.run(streams=("trades",), reconcile=False))
        await self.quiet()
        assert self.exchange.wire == [], "nothing has been asked for yet"
        return self

    async def __aexit__(self, *_):
        await self.broker.stop()
        await asyncio.wait({self.run}, timeout=5)

    async def quiet(self):
        loop = asyncio.get_running_loop()
        for _ in range(1000):
            if not loop.is_busy():
                return
            await asyncio.sleep(0)
        raise AssertionError("there is no end to it")

    async def requests_of(self, act):
        """The requests, the order updates and the errors that `act` leads to."""
        wire, heard, errors = self.exchange.wire, self.strategy.heard, self.errors
        for seen in (wire, heard, errors):
            seen.clear()
        order_id = act(self.strategy)
        await self.quiet()
        return order_id, list(wire), [status for _, status, *_ in heard], list(errors)

    def signal(self, **fields):
        """An order that no method of a strategy can give, sent to the broker."""
        def act(_):
            signal = lrvx.Signal()
            for name, value in dict(fields, symbol=self.symbol, order_id=self._next()).items():
                setattr(signal, name, value)
            self.broker._on_signal(signal)
            return signal.order_id
        return self.requests_of(act)

    _last_id = 1_000_000

    def _next(self):
        Session._last_id += 1
        return Session._last_id

    def place(self, o, **flags):
        if o.closes or flags:
            return self.signal(
                order_type=o.named("stop_market", "stop_limit", "tp_market", "tp_limit"),
                side=o.side("buy", "sell"), quantity=QTY, trigger_price=o.level,
                price=o.price or 0.0, reduce_only=o.closes, **flags)
        method = o.named("stop_market", "stop_limit", "take_profit_market", "take_profit_limit")
        prices = (o.level, o.price) if o.limit else (o.level,)
        return self.requests_of(lambda s: getattr(s, method)(
            o.side("buy", "sell"), *prices, QTY, symbol=self.symbol))

    def trail(self, o, percent):
        if o.closes:
            return self.signal(
                order_type="trailing_stop", side=o.side("buy", "sell"), quantity=QTY,
                reduce_only=True, **({"trailing_bps": 150} if percent else
                                     {"trailing_offset": 2.0}))
        if percent:
            return self.requests_of(lambda s: s.trailing_stop_percent(
                o.side("buy", "sell"), 150, QTY, symbol=self.symbol))
        return self.requests_of(lambda s: s.trailing_stop(
            o.side("buy", "sell"), 2.0, QTY, symbol=self.symbol))


def play(script):
    loop = JumpingClock()
    try:
        loop.run_until_complete(script)
    finally:
        left = asyncio.all_tasks(loop)
        for task in left:
            task.cancel()
        if left:
            loop.run_until_complete(asyncio.wait(left))
        loop.close()


def wrong_with(what, came, steps):
    """What is wrong when `came` is to be these requests, one after another. No
    steps means that the exchange must not hear of the order at all."""
    _, wire, statuses, errors = came
    if not steps:
        wrong = [f"{address} was sent: {body}" for address, body in wire]
        if statuses != ["REJECTED"]:
            wrong.append(f"the strategy heard {statuses}, not a refusal")
        if not errors:
            wrong.append("no error was reported")
    elif len(wire) != len(steps):
        wrong = [f"{len(wire)} requests were sent, not {len(steps)}: {wire}; errors: {errors}"]
    else:
        wrong = [line for sent, forms in zip(wire, steps) for line in differences(sent, forms)]
        if errors or "REJECTED" in statuses:
            wrong.append(f"the broker reported {errors}, the strategy heard {statuses}")
    return [f"{what}: {line}" for line in wrong]


def report(wrong):
    assert not wrong, "\n" + "\n".join(wrong)


# --------------------------------------------------------------------------
# Tests

VENUES = [(name, kind) for kind, table in ROWS.items() for name, row in table.items()
          if (hasattr(pro, name) if row.gone else not older(*row.exists))]
every_venue = pytest.mark.parametrize(
    "name, kind", VENUES, ids=[f"{name}-{kind}" for name, kind in VENUES])


def refused(row, o):
    return older(*row.since) or row.refuses(o)


def test_the_tables_name_the_exchanges_that_this_ccxt_has():
    assert [name for name, _ in VENUES if not hasattr(pro, name)] == []
    assert [name for table in ROWS.values() for name, row in table.items()
            if row.gone and VERSION >= (4, 6, 0) and hasattr(pro, name)] == []
    left_out = [(name, kind) for kind, table in ROWS.items() for name in table
                if (name, kind) not in VENUES and hasattr(pro, name)]
    assert [(name, kind) for name, kind in left_out if getattr(pro, name)().has.get(kind)] == []


@pytest.mark.parametrize("name, kind, closes", [
    pytest.param(name, kind, closes, id=f"{name}-{kind}{'-reduce-only' * closes}")
    for name, kind in VENUES for closes in (False, True)[:1 if kind == "spot" else 2]])
def test_the_exchange_is_asked_for_what_the_strategy_wants(name, kind, closes):
    row = ROWS[kind][name]
    wrong = []

    async def script():
        async with Session(name, kind) as session:
            for o in orders(closes):
                session.exchange.tickers = 0
                came = await session.place(o)
                steps = [] if refused(row, o) else [row.place(o)]
                wrong.extend(wrong_with(o, came, steps))
                if steps and bool(session.exchange.tickers) != row.by_last(o):
                    wrong.append(f"{o}: the last price was asked for "
                                 f"{session.exchange.tickers} times")

    play(script())
    report(wrong)


@pytest.mark.parametrize("last", ["reached", "passed", "unknown"])
def test_a_level_that_is_reached_already_is_refused_where_the_last_price_decides(last):
    wrong = []

    async def script(name, kind, row, o):
        level = {"reached": o.level, "passed": o.level + o.way(1, -1), "unknown": None}[last]
        async with Session(name, kind, last=level) as session:
            wrong.extend(wrong_with(f"{name} {kind} {o}", await session.place(o), []))

    for name, kind in VENUES:
        row = ROWS[kind][name]
        for o in orders() + orders(True) * (kind == "swap"):
            if row.by_last(o) and not refused(row, o) and not o.limit:
                play(script(name, kind, row, o))
    report(wrong)


@every_venue
def test_a_waiting_order_is_changed(name, kind):
    """The new price of a market order is its new level. A limit order keeps the
    level and gets a new limit price."""
    row = ROWS[kind][name]
    wrong = []

    async def script():
        for o in orders() + orders(True) * (kind == "swap"):
            if refused(row, o):
                continue
            async with Session(name, kind) as session:
                order_id, wire, *_ = await session.place(o)
                assert len(wire) == 1, (str(o), wire)
                if o.limit:
                    new = replace(o, price=o.price + o.side(1, -1))
                else:
                    new = replace(o, level=o.level + o.way(2, -2))
                came = await session.requests_of(lambda s: s.modify_order(
                    order_id, new.price if o.limit else new.level, QTY))
                what = f"{o}{' to close' * o.closes}"
                if row.edit is None or older(*row.edit_since) or row.edit_refuses(o):
                    _, wire, statuses, errors = came
                    wrong.extend(f"{what}: {address} was sent" for address, _ in wire)
                    if len(errors) != 1 or statuses:
                        wrong.append(f"{what}: the strategy heard {statuses}, "
                                     f"the user was told {errors}")
                else:
                    wrong.extend(wrong_with(what, came, row.edit(new)))

    play(script())
    report(wrong)


# The orders whose type and a plain `stopPrice` were right before the table: the
# strategies that have them must see no other request.
of_binance = lambda o: o.take and o.limit  # noqa: E731
is_market_stop = lambda o: not o.take and not o.limit  # noqa: E731
is_limit_stop = lambda o: not o.take and o.limit  # noqa: E731
up_or_a_limit_stop = lambda o: o.rises and not o.limit or is_limit_stop(o)  # noqa: E731
WAS_RIGHT = {"spot": {
    "aster": is_market, "binance": of_binance, "binanceus": of_binance,
    "bitfinex": is_market_stop, "cryptocom": up_or_a_limit_stop,
    "whitebit": lambda o: is_market_stop(o) and not o.buy,
    "poloniex": lambda o: not o.take and (o.limit or not o.buy), "bit2me": is_limit_stop,
    "hyperliquid": is_limit_stop, "bullish": is_limit_stop, "lighter": is_limit_stop,
    "ascendex": lambda o: not o.take, "oxfun": lambda o: not o.take, "exmo": is_market_stop,
}, "swap": {
    "binance": is_market, "binanceusdm": is_market, "binancecoinm": is_market,
    "aster": is_market, "bingx": is_market, "bydfi": is_market, "bitfinex": is_market_stop,
    "cryptocom": up_or_a_limit_stop, "krakenfutures": lambda o: not o.take,
    **dict.fromkeys(("gate", "gateeu", "gateio", "hyperliquid", "weex", "xt", "bullish",
                     "lighter", "dydx"), is_limit_stop),
    "whitebit": is_market_stop,
    # An older ccxt loses reduceOnly there.
    "coinbaseinternational": lambda o: is_market_stop(o) and not (o.closes and older(4, 6, 0)),
    "ascendex": lambda o: not o.take, "oxfun": lambda o: not o.take}}
# Those of OKX are another kind of order now, with the same account mode.
CHANGES_THE_KIND = [name for name in ("okx", "okxus", "myokx", "okcoin") if hasattr(pro, name)]
# The names of ids and times, and what is sent now where the exchange has a default.
VARIES = re.compile(r"client|cl_?ord|cid|label|text|link|time|nonce|sign|expir|\btag\b", re.I)
ID_OF_CCXT = re.compile(r"ccxt[0-9a-f]{22}|[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}")
NEW_FIELDS = {"bydfi": {"workingType": "CONTRACT_PRICE"}, "weex": {"stopPrice": None}}


def same_fields(one, other):
    """Whether two lots of requests are the same but for ids that ccxt draws."""
    def plain(wire):
        return [(to, {name: None if isinstance(value, str) and ID_OF_CCXT.fullmatch(value)
                      else value for name, value in fields_of(body).items()})
                for to, body in wire]
    return plain(one) == plain(other)


def fields_of(body):
    def plain(value):
        try:
            return value if isinstance(value, bool) else float(value)
        except (TypeError, ValueError):
            return value
    return {name: plain(value) for name, value in leaves(body)
            if not VARIES.search(name) and not says(value, OURS)}


def sent_plainly(exchange, symbol, o, **params):
    """The request that ccxt makes of the type and a `stopPrice`."""
    exchange.wire.clear()
    return exchange.create_order(
        symbol, o.named("stop_market", "stop_limit", "take_profit_market", "take_profit_limit"),
        o.side("buy", "sell"), QTY, o.price, {"stopPrice": o.level, **params})


@pytest.mark.parametrize("name, kind", [
    pytest.param(name, kind, id=f"{name}-{kind}") for name, kind in VENUES
    if name in WAS_RIGHT[kind] and not older(*ROWS[kind][name].since)])
def test_what_was_right_with_a_plain_stop_price_is_sent_as_it_was(name, kind):
    wrong, compared = [], 0

    async def script():
        nonlocal compared
        async with Session(name, kind) as session:
            exchange = session.exchange
            for o in orders() + orders(True) * (kind == "swap"):
                if not WAS_RIGHT[kind][name](o):
                    continue
                await sent_plainly(exchange, session.ccxt_symbol, o,
                                   **({"reduceOnly": True} if o.closes else {}))
                [(address, before)] = exchange.wire
                _, wire, statuses, errors = await session.place(o)
                what = f"{o}{' to close' * o.closes}"
                if [sent for sent, _ in wire] != [address] or errors:
                    wrong.append(f"{what}: {wire} was sent, not {address}; errors: {errors}")
                    continue
                now = fields_of(wire[0][1])
                before = {**fields_of(before), **NEW_FIELDS.get(name, {})}
                wrong.extend(f"{what}: {field} is {now.get(field)}, it was {before.get(field)}"
                             for field in sorted({*now, *before})
                             if (now.get(field) or None) != (before.get(field) or None))
                compared += 1

    play(script())
    report(wrong)
    assert compared


@pytest.mark.parametrize("name", CHANGES_THE_KIND)
def test_a_limit_order_of_okx_keeps_its_account_mode_and_its_level(name):
    async def script():
        async with Session(name, "spot") as session:
            for o in filter(lambda o: o.limit, orders()):
                await sent_plainly(session.exchange, session.ccxt_symbol, o)
                [(address, before)] = session.exchange.wire
                _, [(now_to, now)], *_ = await session.place(o)
                assert now_to == address
                assert before["ordType"] == "trigger" and now["ordType"] == "conditional"
                our = "tp" if o.take else "sl"
                assert [now[f"{our}TriggerPx"], now[f"{our}OrdPx"]] == [
                    before["triggerPx"], before["orderPx"]], str(o)
                for field in ("instId", "side", "sz", "tdMode"):
                    assert now[field] == before[field], (str(o), field)

    play(script())


# The exchange takes the request of these for another order: that of a take-profit for
# a stop, that of a market order for a limit one, and the size of a buy for money.
# Nothing in the request shows it.
MEANS_ANOTHER = {
    **dict.fromkeys([("alpaca", "spot"), ("bitfinex", "spot"), ("bitfinex", "swap"),
                     ("hashkey", "swap")], is_take),
    **dict.fromkeys([("poloniex", "spot"), ("whitebit", "spot")],
                    lambda o: o.take or is_market_buy(o)),
    **dict.fromkeys([("bullish", "spot"), ("bullish", "swap")], lambda o: o.take or not o.limit),
}
HERE = [case for case in own_levels.CASES if hasattr(pro, case[0].exchange)
        and ((case[0].exchange, case[1]) in VENUES or case[0].exchange not in ROWS[case[1]])]


@pytest.mark.parametrize("own, kind, beside", HERE, ids=map(own_levels.name_of, HERE))
def test_a_level_in_the_words_of_the_user_is_refused_only_where_it_goes_wrong(
        own, kind, beside):
    name, wrong = own.exchange, []

    async def script():
        async with Session(name, kind) as session:
            exchange, row = session.exchange, ROWS[kind].get(name)
            for o in orders():
                asked = own_levels.Asked("take" if o.take else "stop", o.type("market", "limit"),
                                         o.side("buy", "sell"), o.level, o.price)
                params = own_levels.params_of(own, beside, asked)
                exchange.wire.clear()
                try:
                    await exchange.create_order(
                        session.ccxt_symbol,
                        o.named("stop_market", "stop_limit", "take_profit_market",
                                "take_profit_limit"),
                        asked.side, QTY, o.price, dict(params))
                except Exception:
                    assert exchange.wire == []
                before = list(exchange.wire)
                session.broker.given = params
                came = await session.place(o)
                if own.is_ours(asked) and not older(*row.since):
                    wrong.extend(wrong_with(o, came, [row.place(o)]))
                elif not own.lets(asked, before=older(4, 6, 0)):
                    wrong.extend(wrong_with(o, came, []))
                    # Without the flag of Paradex a request is not known to be wrong.
                    forms = [(to, {field: want for field, want in fields.items()
                                   if field != "flags"})
                             for to, fields in (row.place(o) if row else [])]
                    right = row and before and not differences(before[0], forms)
                    if right and not MEANS_ANOTHER.get((name, kind), never)(o):
                        wrong.append(f"{o}: was right and is refused: {before}")
                elif not same_fields(came[1], before):
                    wrong.append(f"{o}: {came[1]} was sent, it was {before}; errors: {came[3]}")

    play(script())
    report(wrong)


# What a refusal tells the user to return where the broker has no request for the order,
# and what the exchange documents for it.
WORDS_THAT_WORK = [
    ("bitstamp", "swap", lambda o: o.limit,
     lambda o: {"stop_price": o.level, "trigger": "LAST_TRADED_PRICE",
                "subtype": "TAKE_PROFIT_LIMIT" if o.take else "STOP_LOSS_LIMIT"},
     lambda o: (o.side("POST buy/{pair}/", "POST sell/{pair}/"), {
         "amount": QTY, "price": o.price, "stop_price": o.level, "trigger": "LAST_TRADED_PRICE",
         "subtype": "TAKE_PROFIT_LIMIT" if o.take else "STOP_LOSS_LIMIT"})),
    ("coincheck", "spot", lambda o: o.limit and not o.take,
     lambda o: {"stop_loss_rate": o.level},
     lambda o: ("POST exchange/orders", {
         "order_type": o.side("buy", "sell"), "amount": QTY, "rate": o.price,
         "stop_loss_rate": o.level})),
    ("luno", "spot", lambda o: o.limit,
     lambda o: {"stop_price": o.level, "stop_direction": "ABOVE" if o.buy != o.take else "BELOW"},
     lambda o: ("POST postorder", {
         "type": o.side("BID", "ASK"), "volume": QTY, "price": o.price, "stop_price": o.level,
         "stop_direction": "ABOVE" if o.buy != o.take else "BELOW"})),
    ("mudrex", "swap", lambda o: not o.limit,
     lambda o: {"takeProfitPrice" if o.take else "stopLossPrice": o.level, "positionId": "7"},
     lambda o: ("POST futures/positions/{position_id}/riskorder", {"position_id": "7", **(
         {"is_takeprofit": True, "takeprofit_price": o.level} if o.take else
         {"is_stoploss": True, "stoploss_price": o.level})})),
    ("toobit", "swap", lambda o: not o.take,
     lambda o: {"stopPrice": o.level, "type": "STOP", **({} if o.limit else {"priceType": "MARKET"})},
     lambda o: ("POST api/v1/futures/order", {
         "side": o.side("BUY_OPEN", "SELL_OPEN"), "type": "STOP", "quantity": QTY,
         "stopPrice": o.level, "price": o.price, "priceType": None if o.limit else "MARKET"})),
]


@pytest.mark.parametrize("name, kind, works, returned, wanted", [
    pytest.param(*case, id=f"{case[0]}-{case[1]}", marks=pytest.mark.skipif(
        not hasattr(pro, case[0]), reason="not in this ccxt")) for case in WORDS_THAT_WORK])
def test_the_params_that_a_refusal_asks_for_make_the_order(name, kind, works, returned, wanted):
    wrong, asked = [], 0

    async def script():
        nonlocal asked
        async with Session(name, kind) as session:
            for o in orders():
                session.broker.given = None
                came = await session.place(o)
                wrong.extend(wrong_with(o, came, []))
                words = [word for word in returned(o) if word != "stopPrice"]
                named = "return " in " ".join(came[3])
                if named != works(o) or named and not all(word in came[3][0] for word in words):
                    wrong.append(f"{o}: {came[3]}")
                if not works(o):
                    continue
                asked += 1
                session.broker.given = returned(o)
                wrong.extend(wrong_with(o, await session.place(o), [[wanted(o)]]))

    play(script())
    report(wrong)
    assert asked


USER_ID = "lx00000000000000aa"


@pytest.mark.parametrize("name, kind", [
    pytest.param(name, kind, id=f"{name}-{kind}", marks=pytest.mark.skipif(
        name in GATES and older(4, 5, 60), reason="this ccxt drops the id"))
    for name, kind in VENUES if name in OKXS + GATES])
def test_an_id_of_the_user_goes_where_the_exchange_has_that_of_a_waiting_order(name, kind):
    """These exchanges get no id of the broker with such an order."""
    row, trail = ROWS[kind][name], TRAILS[kind].get(name)
    wrong = []

    def with_id(forms):
        return [(address, {field: OURS if want is THEIRS else want
                           for field, want in fields.items()}) for address, fields in forms]

    async def script():
        async with Session(name, kind, added={"clientOrderId": USER_ID}) as session:
            for o in orders():
                if not refused(row, o):
                    wrong.extend(wrong_with(o, await session.place(o), [with_id(row.place(o))]))
            if trail:
                o = order(False, False, False)
                wrong.extend(wrong_with("trailing stop", await session.trail(o, True),
                                        [with_id(trail.percent(o))]))

    play(script())
    report(wrong)


@every_venue
def test_a_trailing_stop_has_its_distance_in_the_units_of_the_exchange(name, kind):
    trail = TRAILS[kind].get(name, Trail())
    wrong = []

    async def script():
        for closes in (False, True)[:1 if kind == "spot" else 2]:
            for added in [None] + [trail.needs] * (trail.needs is not None):
                async with Session(name, kind, added=added) as session:
                    for buy in (False, True):
                        o = Order(False, buy, False, closes)
                        for form, since in ((trail.percent, trail.percent_since),
                                            (trail.amount, trail.amount_since)):
                            percent = since is trail.percent_since and form is trail.percent
                            what = f"{o.side('buy', 'sell')} {'1.5%' if percent else 2.0}" \
                                f"{' to close' * closes} {added or ''}"
                            is_sent = form and not older(*since) and added == trail.needs
                            wrong.extend(wrong_with(what, await session.trail(o, percent),
                                                    [form(o)] if is_sent else []))

    play(script())
    report(wrong)


PRICES = ("triggerPrice", "stopLossPrice", "takeProfitPrice", "trigger_price", "stop_price",
          "triggerPx")
DISTANCES = ("callbackRate", "trailingDelta", "trailingPercent", "trailingAmount", "callbackRatio",
             "price_trailing")


@pytest.mark.parametrize("empty", ["", None, 0, "0.0"], ids=repr)
@every_venue
def test_an_empty_price_or_distance_from_the_user_is_none(name, kind, empty):
    """ccxt or the exchange takes it for none as well, and the order would wait for nothing."""
    row, trail, wrong = ROWS[kind][name], TRAILS[kind].get(name, Trail()), []

    async def script():
        async with Session(name, kind) as session:
            for names in (PRICES, ("stopPrice", *PRICES)):
                session.broker.added = dict.fromkeys(names, empty)
                for o in orders():
                    wrong.extend(wrong_with(f"{o}, no {names[0]}", await session.place(o),
                                            [] if refused(row, o) else [row.place(o)]))
            session.broker.added = {**dict.fromkeys(DISTANCES, empty), **(trail.needs or {})}
            for form, since in ((trail.percent, trail.percent_since),
                                (trail.amount, trail.amount_since)):
                if form and not older(*since):
                    o = Order(False, False, False, False)
                    wrong.extend(wrong_with(since, await session.trail(o, form is trail.percent),
                                            [form(o)]))

    play(script())
    report(wrong)


# What a user returns who has left super() out, and names no condition himself.
NO_CONDITION = [NOTHING, {}]


def the_same_as_added(more, trails=False):
    """Whether the broker sends the same of these params alone as of its own ones
    with these on top."""
    async def script(name, kind):
        wrong = []
        async with Session(name, kind, added=more) as session:
            for o in ([order(False, buy, False) for buy in (False, True)] if trails
                      else orders()):
                sent = []
                for session.broker.given in (None, more):
                    _, wire, statuses, _ = await (session.trail(o, True) if trails
                                                  else session.place(o))
                    sent.append(("REJECTED" in statuses, wire))
                if sent[0][0] != sent[1][0] or not same_fields(sent[0][1], sent[1][1]):
                    wrong.append(f"{o}, {more}: {sent[1]} was sent, not {sent[0]}")
        return wrong
    return script


@every_venue
def test_params_without_a_level_get_that_of_the_strategy(name, kind):
    """The order would wait for nothing, and be filled at once."""
    row, wrong = ROWS[kind][name], []
    empty = [{word: value} for word in ("stopPrice", *PRICES) for value in ("", None, 0)]

    async def script():
        async with Session(name, kind) as session:
            for given in NO_CONDITION + empty:
                session.broker.given = given
                for o in orders():
                    wrong.extend(wrong_with(f"{o}, {given}", await session.place(o),
                                            [] if refused(row, o) else [row.place(o)]))
        wrong.extend(await the_same_as_added({"timeInForce": "GTC"})(name, kind))

    play(script())
    report(wrong)


@every_venue
def test_params_without_a_distance_get_that_of_the_strategy(name, kind):
    trail, wrong = TRAILS[kind].get(name, Trail()), []
    empty = [{word: value} for word in ("stopPrice", *DISTANCES) for value in ("", None, 0)]

    async def script():
        async with Session(name, kind) as session:
            for given in NO_CONDITION + empty:
                known = given if isinstance(given, dict) else {}
                session.broker.given = {**known, **trail.needs} if trail.needs else given
                for form, since in ((trail.percent, trail.percent_since),
                                    (trail.amount, trail.amount_since)):
                    percent = since is trail.percent_since and form is trail.percent
                    for buy in (False, True):
                        o = Order(False, buy, False, False)
                        is_sent = form and not older(*since)
                        wrong.extend(wrong_with(
                            f"{o.side('buy', 'sell')} {'1.5%' if percent else 2.0}, {given}",
                            await session.trail(o, percent), [form(o)] if is_sent else []))
        # The price at which the exchange starts to follow is no price of a stop.
        for more in ({"timeInForce": "GTC"}, {"trailingTriggerPrice": 101.0},
                     {"activationPrice": 101.0}):
            wrong.extend(await the_same_as_added(more, trails=True)(name, kind))

    play(script())
    report(wrong)


@pytest.mark.parametrize("given", [
    pytest.param(NOTHING, id="nothing"), {}, {"timeInForce": "good_til_cancelled"},
    {"trailingAmount": ""}, {"trailing": True}, {"stopPrice": 95.0}, {"trigger_price": 95.0}],
    ids=str)
def test_a_trailing_stop_of_deribit_is_no_market_order(given):
    async def script():
        async with Session("deribit", "swap") as session:
            session.broker.given = given
            _, [(address, sent)], *_ = await session.trail(Order(False, False, False, False), False)
            assert address == "GET sell"
            assert (sent["type"], sent["trigger_offset"]) == ("trailing_stop", 2.0)

    play(script())


@pytest.mark.parametrize("name, given", [
    ("cryptocom", {"stopPrice": 95.0}), ("cryptocom", {"ref_price": "95"}),
    ("gate", {"trigger": {"price": "95", "rule": 2}}),
    ("gateeu", {"trigger": {"price": "95", "rule": 2}})], ids=str)
def test_a_price_that_ccxt_makes_another_order_of_does_not_replace_a_distance(name, given):
    """A market order, or on Crypto.com a take-profit."""
    async def script():
        async with Session(name, "swap") as session:
            session.broker.given = given
            _, wire, statuses, errors = await session.trail(Order(False, False, False, False), True)
            assert (wire, statuses, len(errors)) == ([], ["REJECTED"], 1)

    if not hasattr(pro, name):
        pytest.skip("not in this ccxt")
    play(script())


# Conditions that the user names in place of ours, most of them under names that only
# the exchange has. The last word is whether the order is a trailing stop: a price of
# a stop takes the place of its distance.
def order_configuration(o):
    return {"order_configuration": {"stop_limit_stop_limit_gtc": {
        "base_size": "2", "limit_price": str(o.price or 94.0), "stop_price": str(o.level),
        "stop_direction": f"STOP_DIRECTION_STOP_{'UP' if o.buy != o.take else 'DOWN'}"}}}


def bitfinex_words(o):
    kind = "STOP LIMIT" if o.limit else "STOP"
    return {"type": f"EXCHANGE {kind}", "price": str(o.level),
            **({"price_aux_limit": str(o.price)} if o.limit else {})}


ONLY_THERE = [
    ("coincheck", "spot", lambda o: {"stop_loss_rate": o.level}, False),
    ("kraken", "spot", lambda o: {"ordertype": "stop-loss", "price": str(o.level)}, False),
    ("kraken", "spot", lambda o: {"ordertype": "trailing-stop", "price": "+5%"}, True),
    ("bitfinex", "spot", bitfinex_words, False),
    ("bitfinex", "swap", bitfinex_words, False),
    # A limit order, and a stop that is cancelled with it.
    *(("bitfinex", kind, lambda o: {"type": "EXCHANGE LIMIT", "flags": 16384,
                                    "price_oco_stop": str(o.level)}, False)
      for kind in ("spot", "swap")),
    ("coinbase", "spot", order_configuration, False),
    ("coinbase", "spot", order_configuration, True),
    ("gate", "spot", lambda o: {"trigger": {"price": str(o.level), "rule": o.way(">=", "<=")}},
     False),
    ("deribit", "swap", lambda o: {"trigger_offset": 5.0}, False),
    ("deribit", "swap", lambda o: {"trigger_offset": 5.0}, True),
    ("hollaex", "spot", lambda o: {"type": o.type("market", "limit"), "stop": o.level}, False),
    ("interactivebrokers", "spot", lambda o: {"orderType": "STP LMT", "auxPrice": o.level}, False),
    ("interactivebrokers", "spot", lambda o: {"orderType": "STP", "price": o.level}, False),
    ("xt", "swap", lambda o: {o.named("stopLoss", "stopLoss", "takeProfit", "takeProfit"):
                              o.level}, False),
    ("bitso", "spot", lambda o: {"stop": str(o.level)}, False),
    ("bingx", "swap", lambda o: {"price": 5.0}, True),
    *(("phemex", "swap", lambda o: {"ordType": "Stop", "pegPriceType": "TrailingStopPeg",
                                    "pegOffsetValueRp": "-5"}, trails) for trails in (False, True)),
    # The contracts of Phemex that settle in the coin have names of their own.
    *(("phemex", "inverse", lambda o: {"ordType": "Stop", "pegPriceType": "TrailingStopPeg",
                                       "pegOffsetValueEp": -50000}, trails)
      for trails in (False, True)),
    *(("exmo", "spot", lambda o: {"marginMode": "isolated", "leverage": 2, "distance": 5,
                                  "type": o.side("trailing_stop_buy", "trailing_stop_sell")},
       trails) for trails in (False, True)),
    *(("bitmex", "swap", lambda o: {"pegOffsetValue": "5", "pegPriceType": "TrailingStopPeg",
                                    "triggerDirection": o.way("above", "below")}, trails)
      for trails in (False, True)),
    *((name, kind, lambda o, word=word: {word: o.level}, True) for name, kind, word in (
        ("okx", "swap", "stopPrice"), ("okx", "spot", "slTriggerPx"), ("gate", "swap", "stopPrice"),
        ("blofin", "swap", "triggerPrice"), ("krakenfutures", "swap", "stopPrice"),
        ("whitebit", "spot", "activation_price"), ("xt", "swap", "stopPrice"))),
    ("bybit", "spot", lambda o: {"orderType": "Market", "triggerPrice": str(o.level)}, True)]


@pytest.mark.parametrize("name, kind, words, trails", [
    pytest.param(*case, id=f"{case[0]}-{case[1]}{'-trailing' * case[3]}", marks=pytest.mark.skipif(
        not hasattr(pro, case[0]), reason="not in this ccxt")) for case in ONLY_THERE])
def test_a_condition_in_the_words_of_the_user_stays_the_only_one(name, kind, words, trails):
    wrong, compared = [], 0

    async def script():
        nonlocal compared
        async with Session(name, kind) as session:
            exchange = session.exchange
            for o in ([order(False, buy, False) for buy in (False, True)] if trails
                      else orders()):
                type_ = "trailing_stop_market" if trails else o.named(
                    "stop_market", "stop_limit", "take_profit_market", "take_profit_limit")
                exchange.wire.clear()
                try:
                    await exchange.create_order(session.ccxt_symbol, type_, o.side("buy", "sell"),
                                                QTY, o.price, words(o))
                except Exception:
                    assert exchange.wire == []
                before = list(exchange.wire)
                for nothing in ({}, {"stopPrice": 0, "trailingAmount": "0"}):
                    session.broker.given = {**nothing, **words(o)}
                    came = await (session.trail(o, True) if trails else session.place(o))
                    if not same_fields(came[1], before):
                        wrong.append(f"{o}, {nothing}: {came[1]} was sent, it was {before}; "
                                     f"errors: {came[3]}")
                compared += bool(before)

    play(script())
    report(wrong)
    assert compared


@pytest.mark.parametrize("name, kind, empty", [
    ("bingx", "swap", {"price": "0"}), ("bitfinex", "spot", {"type": "", "price": 0}),
    ("bitfinex", "spot", {"price_oco_stop": 0}), ("exmo", "spot", {"distance": 0}),
    ("bitvavo", "spot", {"triggerAmount": 0}), ("coinbase", "spot", {"order_configuration": None}),
    ("cryptocom", "swap", {"ref_price": 0}),
    ("deribit", "swap", {"trigger_offset": 0.0}), ("hollaex", "spot", {"stop": 0}),
    ("interactivebrokers", "spot", {"auxPrice": 0}),
    ("interactivebrokers", "spot", {"orderType": None, "price": "0"}),
    ("kraken", "spot", {"ordertype": "", "price": 0}), ("phemex", "swap", {"pegOffsetValueRp": "0"}),
    ("phemex", "swap", {"pegOffsetValueEp": 0}),
    ("xt", "swap", {"stopLoss": 0, "takeProfit": "0"})], ids=str)
def test_an_empty_condition_in_the_words_of_the_exchange_is_none(name, kind, empty):
    row, trail, wrong = ROWS[kind][name], TRAILS[kind].get(name, Trail()), []

    async def script():
        async with Session(name, kind) as session:
            session.broker.given = empty
            # A limit price of zero is the affair of the user.
            for o in orders() if name != "bingx" else ():
                wrong.extend(wrong_with(o, await session.place(o),
                                        [] if refused(row, o) else [row.place(o)]))
            o = Order(False, False, False, False)
            for form, since in ((trail.percent, trail.percent_since),
                                (trail.amount, trail.amount_since)):
                if form and not older(*since) and not trail.needs:
                    wrong.extend(wrong_with("trailing", await session.trail(
                        o, form is trail.percent), [form(o)]))

    if (name, kind) not in VENUES:
        pytest.skip("not in this ccxt")
    play(script())
    report(wrong)


# The words of the two lists in the module, with the other fields that make an order of
# them, and whether they are the distance of a trailing stop.
def level(o):
    return str(o.level)


EVERY_WORD = [
    ("bitfinex", {"type": "EXCHANGE STOP", "price": level}, {}, False),
    ("bitfinex", {"type": "EXCHANGE LIMIT", "price_oco_stop": level}, {"flags": 16384}, False),
    ("bitmex", {"pegOffsetValue": "5"},
     {"pegPriceType": "TrailingStopPeg", "triggerDirection": "above"}, False),
    ("bitso", {"stop": level}, {}, False),
    ("coinbase", {"order_configuration": lambda o: order_configuration(o)["order_configuration"]},
     {}, False),
    ("coincheck", {"stop_loss_rate": level}, {}, False),
    ("deribit", {"trigger_offset": 5.0}, {}, False),
    ("exmo", {"type": "trailing_stop_sell", "distance": 5},
     {"marginMode": "isolated", "leverage": 2}, False),
    ("hollaex", {"type": "market", "stop": level}, {}, False),
    ("interactivebrokers", {"orderType": "STP LMT", "auxPrice": level}, {}, False),
    ("interactivebrokers", {"orderType": "STP", "price": level}, {}, False),
    ("kraken", {"ordertype": "stop-loss", "price": level}, {}, False),
    ("phemex", {"pegPriceType": "TrailingStopPeg", "pegOffsetValueRp": "-5"},
     {"ordType": "Stop"}, False),
    ("phemex", {"pegPriceType": "TrailingStopPeg", "pegOffsetValueEp": -50000},
     {"ordType": "Stop"}, False),
    ("xt", {"stopLoss": lambda o: o.level}, {}, False),
    ("xt", {"takeProfit": lambda o: o.level}, {}, False),
    ("bingx", {"price": 5.0}, {}, True),
    ("deribit", {"trigger_offset": 5.0}, {}, True)]


def test_every_word_of_the_lists_is_tried():
    for of, trails in ((_ccxt_triggers._OTHER_LEVELS, False),
                       (_ccxt_triggers._OTHER_DISTANCES, True)):
        listed = sorted((name, words) for name, lists in of.items() for words in lists)
        assert listed == sorted((name, tuple(words)) for name, words, _, distance in EVERY_WORD
                                if distance == trails)


@pytest.mark.parametrize("name, kind, words, others, trails", [
    pytest.param(name, kind, words, others, trails, id=f"{name}-{kind}-{'+'.join(words)}")
    for name, words, others, trails in EVERY_WORD for kind in (*ROWS, "inverse")
    # On the spot market of XT it is a dict, that attaches a stop to the order.
    if (name, kind) in [*VENUES, ("phemex", "inverse")] and (name, kind) != ("xt", "spot")])
def test_a_word_of_the_lists(name, kind, words, others, trails):
    wrong, compared = [], 0

    async def script():
        nonlocal compared
        # A word that says nothing by itself, the type of an order or a price of something
        # else: the level of the strategy stays.
        for word in words if len(words) > 1 else ():
            if word == _ccxt_triggers._OTHER_STOP_PRICE.get(name):
                continue
            given = {word: value(order(False, False, False)) if callable(value := words[word])
                     else value}
            wrong.extend(await the_same_as_added(given, trails)(name, kind))
        async with Session(name, kind) as session:
            exchange = session.exchange
            for o in [order(False, buy, False) for buy in (False, True)] if trails else orders():
                async def sent(given):
                    session.broker.given = given
                    _, wire, *_ = await (session.trail(o, True) if trails else session.place(o))
                    return wire

                def compare(what, came, wanted):
                    if not same_fields(came, wanted):
                        wrong.append(f"{o}, {what}: {came} was sent, not {wanted}")

                own = await sent(None)
                given = {**others, **{word: value(o) if callable(value) else value
                                      for word, value in words.items()}}
                # A condition: it is the only one.
                exchange.wire.clear()
                type_ = "trailing_stop_market" if trails else o.named(
                    "stop_market", "stop_limit", "take_profit_market", "take_profit_limit")
                try:
                    await exchange.create_order(session.ccxt_symbol, type_, o.side("buy", "sell"),
                                                QTY, o.price, given)
                except Exception:
                    assert exchange.wire == []
                alone = list(exchange.wire)
                compared += bool(alone)
                compare(given, await sent(given), alone)
                # Next to the condition of ccxt: both are in the request, unless ccxt reads
                # one of these words too and makes another order of them.
                if own and not trails:
                    both = await sent({**given, "stopPrice": o.level})
                    if name not in ("cryptocom", "deribit", "exmo", "interactivebrokers", "xt"):
                        compare({**given, "stopPrice": o.level}, both,
                                [(address, {**body, **given}) for address, body in own])
                    session.broker.added = given
                    compare({"super()": 0, **given}, await sent(None), both)
                    session.broker.added = {}
                # An empty one is none.
                for nothing in ("", None, 0):
                    empty = dict.fromkeys(words, nothing)
                    if len(words) > 1:
                        empty[next(iter(words))] = nothing or None
                    compare(empty, await sent(empty), own)

    play(script())
    report(wrong)
    # There is no trailing stop on the spot market of BingX.
    assert compared or (name, kind) == ("bingx", "spot")


@pytest.mark.parametrize("name, word, others", [
    ("bitvavo", "triggerAmount", lambda o: {}),
    ("bitvavo", "triggerAmount", lambda o: {
        "triggerType": "price", "triggerReference": "lastTrade", "orderType": o.named(
            "stopLoss", "stopLossLimit", "takeProfit", "takeProfitLimit")}),
    ("hollaex", "stop", lambda o: {}), ("hollaex", "stop", lambda o: {"type": ""})],
    ids=["bitvavo", "bitvavo-with-its-type", "hollaex", "hollaex-with-an-empty-type"])
def test_another_name_of_the_stop_price_is_one(name, word, others):
    row, wrong = ROWS["spot"][name], []

    async def script():
        async with Session(name, "spot") as session:
            for o in orders():
                # The level of the strategy, and one of the user that is further away.
                for level in (o.level, o.level + o.way(1.0, -1.0)):
                    session.broker.given = {**others(o), word: str(level)}
                    wrong.extend(wrong_with(
                        f"{o} at {level}", await session.place(o),
                        [] if refused(row, o) else [row.place(replace(o, level=level))]))

    play(script())
    report(wrong)


def test_every_other_name_of_the_stop_price_is_tried():
    assert _ccxt_triggers._OTHER_STOP_PRICE == {"bitvavo": "triggerAmount", "hollaex": "stop"}


@pytest.mark.parametrize("name, kind, half", [
    ("bitfinex", "spot", {"type": "EXCHANGE STOP"}), ("kraken", "spot", {"ordertype": "stop-loss"}),
    ("interactivebrokers", "spot", {"orderType": "STP"}),
    # The price of a stop that is cancelled with the order, and the distance of a type that is
    # not named.
    ("bitfinex", "spot", {"flags": 16384, "price_oco_stop": "95"}),
    ("bitfinex", "swap", {"flags": 16384, "price_oco_stop": "95"}),
    ("exmo", "spot", {"distance": 5}), ("interactivebrokers", "spot", {"auxPrice": 95.0}),
    ("phemex", "swap", {"pegOffsetValueRp": "-5"}),
    ("phemex", "inverse", {"pegOffsetValueEp": -50000})], ids=str)
def test_half_of_a_condition_names_no_level(name, kind, half):
    if (name, kind) not in [*VENUES, ("phemex", "inverse")]:
        pytest.skip("not in this ccxt")
    wrong = []

    async def script():
        wrong.extend(await the_same_as_added(half)(name, kind))

    play(script())
    report(wrong)


@pytest.mark.parametrize("empty", ["", None], ids=repr)
@pytest.mark.parametrize("name, kind, names", [
    *[(name, "spot", ["tdMode"]) for name in (*OKXS, "deepcoin")],
    ("bitget", "swap", ["triggerType"]), ("bitget", "swap", ["triggerPriceType"]),
    ("interactivebrokers", "spot", ["tif"]), ("ndax", "spot", ["PegPriceType"])], ids=str)
def test_an_empty_word_does_not_take_the_place_of_the_usual_one(name, kind, names, empty):
    row, wrong = ROWS[kind][name], []

    async def script():
        async with Session(name, kind, added=dict.fromkeys(names, empty)) as session:
            for o in orders():
                wrong.extend(wrong_with(o, await session.place(o),
                                        [] if refused(row, o) else [row.place(o)]))

    if (name, kind) in VENUES:
        play(script())
    report(wrong)


def position_of(o):
    """The position an order is of on an account that holds a long and a short."""
    return "long" if o.buy != o.closes else "short"


upper = lambda field: lambda o: {field: position_of(o).upper()}  # noqa: E731
lower = lambda field: lambda o: {field: position_of(o)}  # noqa: E731
# What names that position. Bitget has the side of the position in the place of that of
# the order: a buy opens a long, and closes it as well.
HEDGED = {
    **dict.fromkeys(("binance", "binanceusdm", "binancecoinm", "kucoin", "kucoinfutures",
                     "bingx", "weex", "xt"), upper("positionSide")),
    **dict.fromkeys((*OKXS, "deepcoin"), lower("posSide")),
    "blofin": lower("positionSide"),
    "phemex": lambda o: {"posSide": position_of(o).capitalize()},
    **dict.fromkeys(BYBITS, lambda o: {"positionIdx": 1 if position_of(o) == "long" else 2}),
    "bitget": lambda o: {"tradeSide": "Close" if o.closes else "Open",
                         "side": "buy" if position_of(o) == "long" else "sell"},
    "mexc": lambda o: {"positionMode": 1}}
HEDGED_VENUES = [name for name, kind in VENUES if kind == "swap" and name in HEDGED
                 # An older class does not know the word.
                 and not (name == "kucoinfutures" and older(4, 5, 20))]


def hedged(name, forms, o):
    """The requests on such an account. The position says that an order closes it, and
    some of the exchanges take no reduceOnly next to that."""
    more = {"reduceOnly": anything} if o.closes else {}
    return [(address, {**fields, **more, **HEDGED[name](o)}) for address, fields in forms]


@pytest.mark.parametrize("name, options", [
    *[pytest.param(name, None, id=name) for name in HEDGED_VENUES],
    *[pytest.param(name, options, id=f"{name}-{options}") for name in HEDGED_VENUES
      if name in OKXS for options in ({"hedged": True}, {"createOrder": {"hedged": True}})]])
def test_an_order_is_of_the_right_position_of_an_account_with_two(name, options):
    """The user says `hedged`, and ccxt names the position. Only that of OKX reads the
    word in its options as well."""
    row, trail, wrong = SWAP[name], TRAILS["swap"].get(name, Trail()), []

    async def script():
        async with Session(name, "swap", added=None if options else {"hedged": True}) as session:
            session.exchange.options.update(options or {})
            for o in orders() + orders(True):
                what = f"{o}{' to close' * o.closes}"
                forms = [] if refused(row, o) else [hedged(name, row.place(o), o)]
                wrong.extend(wrong_with(what, await session.place(o), forms))
                if o.take or o.limit:
                    continue
                for form, since in ((trail.percent, trail.percent_since),
                                    (trail.amount, trail.amount_since)):
                    if form and not older(*since):
                        wrong.extend(wrong_with(
                            f"trailing {what}", await session.trail(o, form is trail.percent),
                            [hedged(name, form(o), o)]))

    play(script())
    report(wrong)


def test_the_guide_names_the_exchanges_that_read_hedged():
    guide = Path(__file__).resolve().parents[2] / "docs" / "how-to" / "ccxt-stops.md"
    if not guide.exists():
        pytest.skip("the guide is not here")
    said, = re.findall(r"The word works on contracts of ([^.]*)\.", guide.read_text())
    assert set(re.findall(r"`(\w+)`", said)) == set(HEDGED)


@pytest.mark.parametrize("name", [name for name in HEDGED_VENUES
                                  if name in ("blofin", "phemex", "mexc")])
@pytest.mark.parametrize("word", ["false", "true", 1, None], ids=repr)
def test_only_true_says_that_the_account_has_two_positions(name, word):
    """So reads ccxt the word there, and it names no position for another one."""
    wrong = []

    async def script():
        async with Session(name, "swap", added={"hedged": word}) as session:
            for o in orders() + orders(True):
                forms = [] if refused(SWAP[name], o) else [SWAP[name].place(o)]
                wrong.extend(wrong_with(o, await session.place(o), forms))

    play(script())
    report(wrong)


@pytest.mark.parametrize("name", [name for name in HEDGED_VENUES if name in OKXS])
@pytest.mark.parametrize("word", ["false", "true"])
def test_a_word_for_hedged_is_read_on_okx_as_ccxt_reads_it(name, word):
    """An older ccxt takes any word for a yes."""
    wrong = []
    two = word == "true" or not hasattr(pro.Exchange, "handle_option_bool_and_params")

    async def script():
        async with Session(name, "swap", added={"hedged": word}) as session:
            for o in orders() + orders(True):
                forms = SWAP[name].place(o)
                wrong.extend(wrong_with(o, await session.place(o),
                                        [hedged(name, forms, o) if two else forms]))

    play(script())
    report(wrong)


@pytest.mark.parametrize("name, position", [
    *[(name, {field: word}) for name in OKXS for field in ("posSide", "positionSide")
      for word in ("long", "short")],
    ("blofin", {"positionSide": "long"}), ("blofin", {"positionSide": "short"}),
    ("phemex", {"posSide": "Long"}), ("phemex", {"posSide": "Short"})], ids=str)
def test_a_position_that_the_user_names_stays(name, position):
    """Also where it is the other one than the order would be of."""
    wrong = []
    ((field, word),) = position.items()
    field = "posSide" if name in OKXS else field

    async def script():
        async with Session(name, "swap", added={"hedged": True, **position}) as session:
            for o in orders() + orders(True):
                _, wire, _, errors = await session.place(o)
                if [body.get(field) for _, body in wire] != [word] or errors:
                    wrong.append(f"{o}: {wire}; errors: {errors}")

    if name in HEDGED_VENUES:
        play(script())
    report(wrong)


@pytest.mark.parametrize("name", [name for name in HEDGED_VENUES if name in OKXS])
@pytest.mark.parametrize("word", ["long", "short", "net"])
@pytest.mark.parametrize("nested", [False, True])
def test_a_position_named_in_the_options_of_okx_stays(name, word, nested):
    """ccxt reads it there as well, and before `hedged`."""
    wrong, options = [], {"hedged": True, "positionSide": word}

    async def script():
        async with Session(name, "swap") as session:
            session.exchange.options.update({"createOrder": options} if nested else options)
            for o in orders() + orders(True):
                _, wire, _, errors = await session.place(o)
                if [body.get("posSide") for _, body in wire] != [word] or errors:
                    wrong.append(f"{o}: {wire}; errors: {errors}")

    play(script())
    report(wrong)


@pytest.mark.parametrize("name", [name for name, kind in VENUES
                                  if kind == "spot" and name in HEDGED])
@pytest.mark.parametrize("where", ["order", "options", "options of the order"])
def test_a_spot_order_is_of_no_position(name, where):
    """The user may say `hedged` once for all the markets of the account."""
    word, row, wrong = {"hedged": True}, SPOT[name], []

    async def script():
        async with Session(name, "spot", added=word if where == "order" else None) as session:
            session.exchange.options.update(
                {"options": word, "options of the order": {"createOrder": word}}.get(where, {}))
            for o in orders():
                market, wire, *heard = await session.place(o)
                # An older ccxt sends the word itself on, and so do some of the classes.
                wire = [(address, {field: value for field, value in body.items()
                                   if field != "hedged"}) for address, body in wire]
                wrong.extend(wrong_with(o, (market, wire, *heard),
                                        [] if refused(row, o) else [row.place(o)]))

    play(script())
    report(wrong)


@pytest.mark.parametrize("name", [name for name in HEDGED_VENUES if name in OKXS])
def test_a_level_that_the_user_gives_okx_is_of_the_position_that_is_closed(name):
    """`stopLossPrice` and `takeProfitPrice` protect a position there, and ccxt names
    the one that the order closes."""
    wrong = []

    async def script():
        async with Session(name, "swap") as session:
            for o in orders():
                session.broker.given = {
                    "takeProfitPrice" if o.take else "stopLossPrice": o.level, "hedged": True}
                closing = replace(o, closes=True)
                wrong.extend(wrong_with(o, await session.place(o), [
                    hedged(name, SWAP[name].place(o), closing)]))

    play(script())
    report(wrong)


@pytest.mark.parametrize("name, flags", [
    ("binance", {"post_only": True}), ("binanceus", {"post_only": True}),
    ("bitfinex", {"time_in_force": "ioc"}), ("bitfinex", {"time_in_force": "fok"}),
    ("htx", {"post_only": True}), ("htx", {"time_in_force": "ioc"}),
    ("htx", {"time_in_force": "fok"}),
    *[pytest.param("okcoin", flags, marks=pytest.mark.skipif(
        not hasattr(pro, "okcoin"), reason="only an older ccxt has it"))
      for flags in ({"post_only": True}, {"time_in_force": "ioc"}, {"time_in_force": "fok"})]])
def test_a_condition_the_exchange_would_drop_is_refused(name, flags):
    wrong = []

    async def script():
        async with Session(name, "spot") as session:
            for o in orders():
                if o.limit and not SPOT[name].refuses(o):
                    wrong.extend(wrong_with(o, await session.place(o, **flags), []))

    play(script())
    report(wrong)


@pytest.mark.parametrize("name", ["binance", "bybit", "deribit", "gate", "okx"])
def test_no_order_waits_for_a_price_on_an_option(name):
    wrong = []

    async def script():
        async with Session(name, "option") as session:
            for o in orders():
                wrong.extend(wrong_with(o, await session.place(o), []))

    play(script())
    report(wrong)


def test_an_exchange_that_is_in_no_table_is_not_asked():
    wrong, asked = [], 0

    async def script(name, kind):
        async with Session(name, kind) as session:
            for o in (order(False, False, False), order(True, True, True)):
                wrong.extend(wrong_with(f"{name} {kind} {o}", await session.place(o), []))
            for percent in (False, True):
                wrong.extend(wrong_with(f"{name} {kind} trailing stop", await session.trail(
                    order(False, False, False), percent), []))

    for name in pro.exchanges:
        for kind, table in ROWS.items():
            if name not in table and getattr(pro, name)().has.get(kind):
                play(script(name, kind))
                asked += 1
    assert asked > 20
    report(wrong)


def unified_kucoin(o):
    # `triggerDirection`: "UP" or "DOWN".
    return [("POST {accountMode}/order/place", {
        "triggerDirection": o.way("UP", "DOWN"), "triggerPrice": o.level,
        "side": o.side("BUY", "SELL"), "orderType": o.type("MARKET", "LIMIT"),
        "price": o.price, "reduceOnly": o.closes, "clientOid": OURS})]


KUCOINS = [case for case in VENUES if case[0] in ("kucoin", "kucoinfutures")]


@pytest.mark.parametrize("account", [True, False], ids=["unified", "usual"])
@pytest.mark.parametrize("said", [
    {"uta": True}, {"uta": False}, {"defaultUta": True}, {"defaultUta": False}], ids=str)
@pytest.mark.parametrize("where", ["order", "options"])
@pytest.mark.parametrize("name, kind", KUCOINS)
def test_an_order_to_kucoin_may_name_another_account(name, kind, where, said, account):
    """The word of the order, and that of the options of createOrder, is stronger than
    the account. A ccxt before 4.5.60 knows no such account and sends the word on."""
    wrong = []
    unified = next(iter(said.values())) and not older(4, 5, 60)

    async def script():
        async with Session(name, kind, uta=account and not older(4, 5, 60),
                           added=said if where == "order" else {}) as session:
            if where == "options":
                session.exchange.options["createOrder"] = said
            for o in orders() + orders(True) * (kind == "swap"):
                forms = unified_kucoin(o) if unified else ROWS[kind][name].place(o)
                wrong.extend(wrong_with(o, await session.place(o), [forms]))

    play(script())
    report(wrong)


@pytest.mark.parametrize("kind", ["spot", "swap"])
@pytest.mark.skipif(older(4, 5, 60), reason="the class knows no unified account")
def test_kucoin_with_a_unified_account_waits_for_the_right_side(kind):
    wrong = []

    async def script():
        async with Session("kucoin", kind, uta=True) as session:
            for o in orders() + orders(True) * (kind == "swap"):
                forms = unified_kucoin(o)
                order_id, *came = await session.place(o)
                wrong.extend(wrong_with(o, (order_id, *came), [forms]))
                _, wire, _, errors = await session.requests_of(
                    lambda s: s.modify_order(order_id, o.price or o.level, QTY))
                wrong.extend(f"{o} changed: {sent}" for sent in wire)
                if not errors:
                    wrong.append(f"{o} changed: no error was reported")

    play(script())
    report(wrong)


@pytest.mark.parametrize("said", [
    {"uta": True}, {"added": {"uta": True}}, {"added": {"defaultUta": True}}], ids=str)
@pytest.mark.parametrize("kind", ["spot", "swap"])
def test_bitget_with_a_unified_account_is_not_asked(kind, said):
    """The account is a unified one by the options of the class, or by the order."""
    wrong = []

    async def script():
        async with Session("bitget", kind, **said) as session:
            for o in orders() + orders(True) * (kind == "swap"):
                wrong.extend(wrong_with(o, await session.place(o), []))

    play(script())
    report(wrong)

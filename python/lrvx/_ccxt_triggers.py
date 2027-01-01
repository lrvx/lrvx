"""The ccxt requests of stops, take-profits and trailing stops, per exchange.

ccxt has one ``create_order`` for all of them, and what it makes of a trigger
price differs: on some exchanges the same ``params`` place the opposite order,
or lose the condition, and the order is filled at once. So the requests are
written down here, exchange by exchange, and an exchange that is not here gets
no conditional order at all.

A stop to sell and a take-profit to buy wait for the price to fall to the
trigger, a stop to buy and a take-profit to sell for it to rise.
"""

from __future__ import annotations

import math
import re
from dataclasses import dataclass, field, replace
from typing import Any, Callable, Mapping, NoReturn, Optional

Version = tuple[int, ...]

# The oldest ccxt the requests below were compared on.
OLDEST_CCXT: Version = (4, 4, 100)

# How far past the trigger a market order may be filled where it needs a price.
_SLIPPAGE = 0.05


class TriggerRefused(ValueError):
    """No request is known to place this order on this exchange. Raised before
    anything is sent."""


@dataclass(frozen=True)
class Market:
    exchange_id: str
    symbol: str
    spot: bool = False
    option: bool = False
    # The account is one of those KuCoin and Bitget call unified: other
    # endpoints, other fields.
    unified_account: bool = False
    # None where the exchange object is not one of ccxt's.
    ccxt_version: Optional[Version] = None
    # The name the user has for the exchange, where it is another one.
    called: str = ""
    price_step: Optional[float] = None
    # The order is for an account that holds a long and a short at once.
    hedged: bool = False

    def __str__(self) -> str:
        kind = "option" if self.option else "spot" if self.spot else "contract"
        return f"{self.called or self.exchange_id} ({kind} {self.symbol})"


@dataclass(frozen=True)
class Trigger:
    """A stop or a take-profit as the strategy asks for it."""

    side: str
    take_profit: bool
    trigger_price: float
    # None for an order that goes to the market when it triggers.
    price: Optional[float] = None
    reduce_only: bool = False

    @property
    def rising(self) -> bool:
        return self.take_profit == (self.side == "sell")

    @property
    def position(self) -> str:
        """The one it opens, or closes, on an account that holds both."""
        return "long" if (self.side == "buy") != self.reduce_only else "short"

    @property
    def name(self) -> str:
        return ("TP" if self.take_profit else "STOP") + ("_MARKET" if self.price is None
                                                         else "_LIMIT")


@dataclass(frozen=True)
class Request:
    """The arguments of ``create_order`` or ``edit_order``."""

    type: str
    price: Optional[float]
    params: dict
    trigger_price: float = 0.0
    # The request names no direction: the exchange takes it from the price at
    # the time, so the trigger has to be on the right side of it.
    compare: bool = False


# ── What each request says ────────────────────────────────────────────

Condition = Callable[[Trigger], dict]
Naming = Callable[[Trigger], str]
Pricing = Callable[[Trigger], float]
# Why an order cannot be sent, or None.
Refusal = Callable[[Trigger, Mapping[str, Any]], Optional[str]]
# What an order has to say of its position, next to the params it has already.
Position = Callable[[Trigger, Mapping[str, Any]], dict]


def _closing(order: Trigger) -> dict:
    """ccxt's own words for the two. In spite of what ccxt calls them, on the
    exchanges listed with it they open a position as well."""
    return {"takeProfitPrice" if order.take_profit else "stopLossPrice": order.trigger_price}


def _trigger(order: Trigger) -> dict:
    return {"triggerPrice": order.trigger_price}


def _directed(rising: str, falling: str, key: str = "triggerDirection") -> Condition:
    return lambda order: {**_trigger(order), key: rising if order.rising else falling}


def _kraken_futures(order: Trigger) -> dict:
    # Left out, ccxt sets it.
    return {**_closing(order), "reduceOnly": order.reduce_only}


def _weex(order: Trigger) -> dict:
    if order.reduce_only:
        return _closing(order)
    if not order.take_profit:
        return _trigger(order)
    # ccxt would name the position this closes; the one it opens is the other.
    return {**_closing(order), "positionSide": "LONG" if order.side == "buy" else "SHORT"}


def _xt(order: Trigger) -> dict:
    kind = "TAKE_PROFIT" if order.take_profit else "STOP"
    return {**_trigger(order), "entrustType": kind + ("_MARKET" if order.price is None else "")}


def _lighter(order: Trigger) -> dict:
    # Without it ccxt gives a market order no time to wait for the trigger, and
    # the exchange does not take it. -1 is the longest.
    return {**_closing(order), **({"orderExpiry": -1} if order.price is None else {})}


def _coinbase_international(order: Trigger) -> dict:
    # ccxt calls every one of them a stop; the type in the params is the last word.
    # An older one leaves reduceOnly out, so the exchange gets its own name as well.
    return {**_trigger(order),
            "type": ("take_" if order.take_profit else "stop_") + _plain_type(order),
            **({"reduce_only": True} if order.reduce_only else {})}


def _cex(order: Trigger) -> dict:
    # ccxt writes the kind in a field of its own and leaves the type of the order.
    return {**_trigger(order), "orderType": "Stop" if order.price is None else "StopLimit"}


def _interactive_brokers(order: Trigger) -> dict:
    # The names the API of the broker has for them; ccxt writes others.
    return {**_trigger(order), **({"auxPrice": order.trigger_price} if order.price is None
                                  else {"orderType": "STOP_LIMIT"})}


def _nado(order: Trigger) -> dict:
    # Its market order is a limit one that does not wait in the book.
    return {**_closing(order), **({"timeInForce": "IOC"} if order.price is None else {})}


def _paradex(order: Trigger) -> dict:
    # ccxt derives the flag from the side and calls every order here a stop. The
    # list replaces the one ccxt makes, so reduce-only has to be in it as well.
    side = "ABOVE" if order.rising else "BELOW"
    return {**_trigger(order), "flags": [*(["REDUCE_ONLY"] if order.reduce_only else []),
                                         f"STOP_CONDITION_{side}_TRIGGER"]}


def _htx_spot(order: Trigger) -> dict:
    return {"stopPrice": order.trigger_price, "operator": "gte" if order.rising else "lte"}


def _plain_type(order: Trigger) -> str:
    return "market" if order.price is None else "limit"


def _typed(stop: tuple[str, str], take_profit: tuple[str, str]) -> Naming:
    """The exchange has types of its own for the two. Each is given as it is at
    the market and as it is with a limit price."""
    return lambda order: (take_profit if order.take_profit else stop)[order.price is not None]


def _level(order: Trigger) -> float:
    # ccxt adds the slippage itself.
    return order.trigger_price


def _worst(order: Trigger) -> float:
    """The exchange takes a price with a market order too, and does not fill it
    at a worse one."""
    return order.trigger_price * (1 + (_SLIPPAGE if order.side == "buy" else -_SLIPPAGE))


# With ``hedged`` in the order ccxt names its position itself, and on these
# exchanges the other one for some of the orders.

def _okx_position(order: Trigger, params: Mapping[str, Any]) -> dict:
    # ccxt takes every stopLossPrice for an order that closes. One the user has
    # given is such an order.
    if _has(params, "posSide", "stopLossPrice", "takeProfitPrice"):
        return {}
    return {"posSide": order.position}


def _blofin_position(order: Trigger, params: Mapping[str, Any]) -> dict:
    return {} if _has(params, "positionSide") else {"positionSide": order.position}


def _phemex_position(order: Trigger, params: Mapping[str, Any]) -> dict:
    # ccxt turns the side of one that closes as well, and so a stop into a
    # take-profit.
    return {} if _has(params, "posSide") else {"posSide": order.position.capitalize()}


def _mexc_position(order: Trigger, params: Mapping[str, Any]) -> dict:
    # The number of the side names the position, and without ``hedged`` it is the
    # right one. The word says nothing else but positionMode.
    return {"hedged": False, "positionMode": 1}


def _always(reason: str) -> Refusal:
    return lambda order, params: reason


def _no_take_profit(order: Trigger, params: Mapping[str, Any]) -> Optional[str]:
    return ("ccxt has no request for a take-profit there, and the one for a stop may trigger on "
            "the wrong side of the price" if order.take_profit else None)


def _no_market(order: Trigger, params: Mapping[str, Any]) -> Optional[str]:
    return ("the exchange has no conditional order that goes to the market there: use one with "
            "a limit price" if order.price is None else None)


def _no_limit(order: Trigger, params: Mapping[str, Any]) -> Optional[str]:
    return ("the request with a limit price could not be confirmed there: use a market one"
            if order.price is not None else None)


def _no_market_buy(order: Trigger, params: Mapping[str, Any]) -> Optional[str]:
    return ("the size of a market buy there is the money to spend, which is not known before "
            "the order triggers: use one with a limit price"
            if order.price is None and order.side == "buy" else None)


def _no_buy(order: Trigger, params: Mapping[str, Any]) -> Optional[str]:
    return ("ccxt sends the size of a buy there as the money to spend"
            if order.side == "buy" else None)


def _no_reduce_only(reason: str) -> Refusal:
    return lambda order, params: reason if order.reduce_only else None


def _loses(*flags: str) -> Refusal:
    """ccxt forgets the trigger next to one of these, and the order goes to the
    book at once."""
    def refusal(order: Trigger, params: Mapping[str, Any]) -> Optional[str]:
        tif = str(params.get("timeInForce") or "").upper()
        post_only = params.get("postOnly") or params.get("post_only")
        asked = {"IOC": tif == "IOC", "FOK": tif == "FOK",
                 "post-only": bool(post_only) or tif in ("PO", "GTX")}
        lost = next((flag for flag in flags if asked[flag]), None)
        article = "an" if lost == "IOC" else "a"
        return f"ccxt drops the trigger price of {article} {lost} order there" if lost else None
    return refusal


# ── How a waiting order is modified ───────────────────────────────────

@dataclass(frozen=True)
class Edit:
    # None: the same as in the placement.
    condition: Optional[Condition] = None
    type: Optional[Naming] = None
    since: Version = OLDEST_CCXT
    refusals: tuple[Refusal, ...] = ()
    # The params that choose the price a trigger is compared with, and their
    # names in the edit, which goes back to the default without them.
    kept: Mapping[str, str] = field(default_factory=dict)
    # ccxt cancels the order and places another one.
    replaces: bool = False


def _okx_edit(order: Trigger) -> dict:
    limit = "newTpOrdPx" if order.take_profit else "newSlOrdPx"
    return {**_closing(order), limit: -1 if order.price is None else order.price}


def _binance_spot_type(order: Trigger) -> str:
    return (("take_profit" if order.take_profit else "stop_loss")
            + ("" if order.price is None else "_limit"))


def _stop_price(order: Trigger) -> dict:
    return {"stopPrice": order.trigger_price}


def _flagged(order: Trigger) -> dict:
    return {"trigger": True, **_trigger(order)}


def _deribit_edit(order: Trigger) -> dict:
    # The exchange takes the absence of reduce_only for a no.
    return {"trigger_price": order.trigger_price,
            **({"reduce_only": True} if order.reduce_only else {})}


_EDIT_TRIGGER = Edit(_trigger)
_EDIT_AS_PLACED = Edit()


# ── The exchanges ─────────────────────────────────────────────────────

@dataclass(frozen=True)
class Form:
    condition: Condition
    refusals: tuple[Refusal, ...] = ()
    edit: Optional[Edit] = None
    compare: bool = False
    since: Version = OLDEST_CCXT
    type: Naming = _plain_type
    # The price ccxt or the exchange wants with a market order.
    market_price: Optional[Pricing] = None
    # Sent with the order unless order_params() has one of the names.
    defaults: Mapping[str, Any] = field(default_factory=dict)
    synonyms: tuple[str, ...] = ()
    # What names the position on an account that holds a long and a short.
    position: Position = lambda order, params: {}


def _same(form: Form, *exchanges: str) -> dict[str, Form]:
    return dict.fromkeys(exchanges, form)


_BYBIT = ("bybit", "bybiteu", "bybitid")
_GATE = ("gate", "gateeu")
_OKX = ("okx", "okxus", "myokx")
_WOO = ("woo", "woofipro", "modetrade")

_OKX_FORM = Form(_closing, edit=Edit(_okx_edit, lambda order: "conditional", kept={
    "slTriggerPxType": "newSlTriggerPxType", "tpTriggerPxType": "newTpTriggerPxType"}))
# ccxt would ask for a cross margin, which an ordinary spot order does not.
_OKX_SPOT = replace(_OKX_FORM, defaults={"tdMode": "cash"},
                    synonyms=("tdMode", "marginMode", "margin"))
_BYBIT_EDIT = Edit(_trigger, kept={"triggerBy": "triggerBy"})
_BITGET = {
    # Its default is the mark price, and the trigger is compared with the last one.
    "defaults": {"triggerType": "fill_price"}, "synonyms": ("triggerType", "triggerPriceType"),
    "compare": True,
}
_HITBTC = Form(_trigger, type=_typed(("market", "limit"), ("takeProfitMarket", "takeProfitLimit")))
# The type of the order is a stop, whatever the strategy has asked for.
_STOP_ONLY_BY_PRICE = Form(_trigger, (_no_take_profit,), compare=True)
_HYPERLIQUID = Form(_closing, edit=_EDIT_AS_PLACED, market_price=_level)
# "When the market price reaches the trigger": the side is not a part of the
# request, and a stop and a take-profit are the same order.
_EITHER_BY_PRICE = Form(_trigger, compare=True)
_LIMIT_STOP_BY_PRICE = Form(_trigger, (_no_take_profit, _no_market), compare=True)
_BACKPACK = Form(_trigger, edit=Edit(replaces=True), compare=True)
_DERIBIT = Form(_closing, edit=Edit(_deribit_edit))
_GEMINI = Form(_trigger, (_no_take_profit, _no_market), Edit(replaces=True), compare=True)
_LIGHTER = Form(_lighter, edit=Edit(_closing), market_price=_worst)
_PARADEX = Form(_paradex, edit=Edit(_trigger, since=(4, 6, 0)))
_LIMIT_IS_NEEDED = Form(_closing, market_price=_worst)
# An older ccxt drops the trigger price of the two.
_DERIVE = replace(_LIMIT_IS_NEEDED, since=(4, 5, 90))
_APEX = replace(_LIMIT_IS_NEEDED, since=(4, 5, 20))
_INTERACTIVE_BROKERS = Form(
    _interactive_brokers, (_no_take_profit,),
    Edit(kept={"tif": "tif", "timeInForce": "timeInForce"}), compare=True,
    # Without it a stop lives until the end of the day.
    defaults={"tif": "GTC"}, synonyms=("tif", "timeInForce"))
_PACIFICA = Form(_trigger, (_no_take_profit,), compare=True,
                 # ccxt drops the trigger price of an order whose type is a market one.
                 type=lambda order: "stop_" + _plain_type(order))
_NADO = Form(_nado, type=lambda order: "limit", market_price=_worst)
_BITFINEX = Form(_trigger, (_no_take_profit, _loses("IOC", "FOK")), _EDIT_TRIGGER)
# Only a ccxt before 4.6.0 has these five.
_OLDER_CCXT_SPOT = {
    **_same(_STOP_ONLY_BY_PRICE, "ascendex", "oxfun"),
    "exmo": Form(_trigger, (_no_take_profit, _no_limit), compare=True),
    "okcoin": Form(_closing, (_loses("post-only", "IOC", "FOK"),)),
}
_OLDER_CCXT_CONTRACTS = {
    **_same(_STOP_ONLY_BY_PRICE, "ascendex", "oxfun"),
    "bydfi": Form(_closing),
}


def _refused(reason: str) -> Form:
    return Form(_trigger, (_always(reason),))


_NO_CONDITIONAL_ORDERS = "the exchange takes no conditional orders through its API"
_CLOSES_THE_POSITION = "ccxt answers reduceOnly there by closing the position at once"

_LOST = _refused("ccxt drops the trigger price there, and the order would be filled at once")
_NOT_WRITTEN = _refused("ccxt has no request for it")
_NOT_OFFERED = _refused(_NO_CONDITIONAL_ORDERS)

_SPOT: dict[str, Form] = {
    **_same(Form(_closing, (_loses("post-only"),), Edit(_stop_price, _binance_spot_type)),
            "binance", "binanceus"),
    "aster": Form(_closing, edit=Edit(replaces=True)),
    **_same(Form(_closing), "kucoin", "cryptocom"),
    "kraken": Form(_closing, edit=_EDIT_AS_PLACED),
    **_same(_OKX_SPOT, *_OKX),
    **_same(Form(_closing, (_no_market_buy,)), *_GATE),
    "coinbase": Form(_closing, (_no_market,)),
    **_same(Form(_trigger, edit=_BYBIT_EDIT, compare=True), *_BYBIT),
    "bitget": Form(_trigger, (_no_market_buy,), _EDIT_TRIGGER, **_BITGET),
    "bingx": Form(_trigger, (_no_market_buy,), _EDIT_AS_PLACED, compare=True),
    "whitebit": Form(_trigger, (_no_take_profit, _no_market_buy), _EDIT_TRIGGER),
    "woo": Form(_trigger, (_no_take_profit,), _EDIT_TRIGGER, compare=True),
    "phemex": Form(_trigger, edit=_EDIT_TRIGGER, type=_typed(
        ("market", "limit"), ("MarketIfTouched", "LimitIfTouched"))),
    "hyperliquid": _HYPERLIQUID,
    "poloniex": Form(_trigger, (_no_take_profit, _no_market_buy), compare=True),
    "bit2me": Form(_trigger, (_no_take_profit, _no_market), compare=True),
    "bitfinex": _BITFINEX,
    "htx": Form(_htx_spot, (_no_market, _loses("post-only", "IOC", "FOK"))),
    **_same(_HITBTC, "hitbtc", "bequant"),
    "deepcoin": Form(_trigger, (_no_market_buy,), compare=True,
                     # ccxt would ask for a margin mode, which the spot has not.
                     defaults={"tdMode": "cash"}, synonyms=("tdMode", "marginMode")),
    "backpack": _BACKPACK,
    "bitvavo": Form(_closing, edit=_EDIT_TRIGGER),
    "bitopro": Form(_directed(">=", "<=", "condition"), (_no_market,),
                    type=lambda order: "stop_limit"),
    "coinbaseexchange": Form(_directed("entry", "loss", "stop"), (_no_market,),
                             Edit(replaces=True)),
    "coinbaseinternational": Form(_coinbase_international, (_no_take_profit, _no_market),
                                  Edit(_deribit_edit), since=(4, 5, 90)),
    "nado": _NADO,
    "cex": Form(_cex, (_no_take_profit,), compare=True),
    "gemini": _GEMINI,
    "deribit": _DERIBIT,
    "derive": _DERIVE,
    "lighter": _LIGHTER,
    "paradex": _PARADEX,
    "interactivebrokers": _INTERACTIVE_BROKERS,
    "alpaca": Form(_trigger, (_no_take_profit, _no_market), _EDIT_TRIGGER, compare=True),
    "bullish": _LIMIT_STOP_BY_PRICE,
    "foxbit": Form(_trigger, (_no_take_profit,), compare=True,
                   type=lambda order: "stop_" + _plain_type(order)),
    "blockchaincom": _STOP_ONLY_BY_PRICE,
    "hollaex": Form(_trigger, (_no_take_profit,), Edit(replaces=True), compare=True),
    "ndax": Form(_trigger, (_no_take_profit,), compare=True,
                 # The last price.
                 defaults={"PegPriceType": 1}, synonyms=("PegPriceType",)),
    "pacifica": _PACIFICA,
    **_same(_LOST, "coincheck", "coinone", "independentreserve", "luno", "mexc", "toobit",
            "upbit", "weex", "xt"),
    **_same(_NOT_OFFERED, "bithumb", "bitrue", "bitstamp", "lbank", "onetrading", "p2b"),
    **_same(_NOT_WRITTEN, "bittrade", "hashkey"),
    **_OLDER_CCXT_SPOT,
}

_CONTRACTS: dict[str, Form] = {
    **_same(Form(_closing), "binance", "binanceusdm", "binancecoinm", "cryptocom"),
    "aster": Form(_closing, edit=Edit(replaces=True)),
    **_same(replace(_OKX_FORM, position=_okx_position), *_OKX),
    **_same(Form(_closing, edit=Edit(_flagged, since=(4, 6, 0))), *_GATE),
    "deribit": _DERIBIT,
    "hyperliquid": _HYPERLIQUID,
    "htx": Form(_closing, (_no_reduce_only(
        "ccxt drops reduceOnly from a stop and a take-profit there, and the order could open a "
        "position"),)),
    "coinbase": Form(_closing, (_no_market, _no_reduce_only(
        _CLOSES_THE_POSITION))),
    "krakenfutures": Form(_kraken_futures, edit=Edit(_stop_price)),
    **_same(Form(_directed("above", "below"), edit=_BYBIT_EDIT), *_BYBIT),
    "mexc": Form(_directed("above", "below"), since=(4, 5, 91), position=_mexc_position),
    "phemex": Form(_directed("up", "down"), edit=_EDIT_TRIGGER, position=_phemex_position),
    **_same(Form(_directed("up", "down", "stop")), "kucoin", "kucoinfutures"),
    "weex": Form(_weex, since=(4, 5, 90)),
    "bitget": Form(_trigger, edit=Edit(_trigger, kept={
        "triggerType": "newTriggerType", "triggerPriceType": "newTriggerType"}), **_BITGET),
    "blofin": Form(_trigger, edit=Edit(_flagged, since=(4, 6, 0)), compare=True,
                   position=_blofin_position),
    "bingx": Form(_trigger, edit=Edit(kept={"workingType": "workingType"}), type=_typed(
        ("stop_market", "stop"), ("take_profit_market", "take_profit"))),
    "hashkey": _STOP_ONLY_BY_PRICE,
    "woo": Form(_trigger, (_no_take_profit,), _EDIT_TRIGGER, compare=True),
    **_same(_STOP_ONLY_BY_PRICE, "woofipro", "modetrade"),
    "whitebit": Form(_trigger, (_no_take_profit, _no_limit),
                     Edit(_trigger, refusals=(_no_buy,)), compare=True),
    # ccxt notes that the exchange may not heed entrustType yet, hence the check.
    "xt": Form(_xt, compare=True),
    "bitfinex": _BITFINEX,
    "hitbtc": _HITBTC,
    "deepcoin": _EITHER_BY_PRICE,
    "backpack": _BACKPACK,
    "grvt": Form(_directed("ascending", "descending"), edit=Edit(replaces=True)),
    "paradex": _PARADEX,
    "lighter": _LIGHTER,
    **_same(_LIMIT_IS_NEEDED, "extended", "dydx"),
    "derive": _DERIVE,
    "apex": _APEX,
    "gemini": _GEMINI,
    "interactivebrokers": _INTERACTIVE_BROKERS,
    "nado": _NADO,
    "pacifica": _PACIFICA,
    "coinbaseinternational": Form(_coinbase_international, edit=Edit(_deribit_edit),
                                  since=(4, 5, 90)),
    "bullish": _LIMIT_STOP_BY_PRICE,
    **_same(_LOST, "bitrue", "bitstamp", "mudrex"),
    **_same(_NOT_OFFERED, "onetrading", "polymarket"),
    "poloniex": _NOT_WRITTEN,
    "toobit": _refused("ccxt sends it as a plain limit order, which is filled at once"),
    **_OLDER_CCXT_CONTRACTS,
}

_UNIFIED_ACCOUNT: dict[str, Form] = {
    **_same(Form(_closing), "kucoin", "kucoinfutures"),
    "bitget": Form(_trigger, (_always(
        "ccxt drops the trigger price on a unified account, and the order would be filled at "
        "once"),)),
}


def _form_of(market: Market) -> Form:
    if market.option:
        return Form(_trigger, (_always("conditional orders on options are not supported"),))
    table = (_UNIFIED_ACCOUNT if market.unified_account else
             _SPOT if market.spot else _CONTRACTS)
    return table.get(market.exchange_id) or _UNKNOWN


_UNKNOWN = Form(_trigger, (_always(
    "how to write it for this exchange has not been checked, and a wrong request is filled at "
    "once or triggers on the wrong side"),))


def _too_old(market: Market, since: Version) -> Optional[str]:
    version = market.ccxt_version
    if version is None or version >= since:
        return None
    return (f"it takes ccxt {'.'.join(map(str, since))} or newer, "
            f"and {'.'.join(map(str, version))} is installed")


def _why_not(market: Market, form: Form, order: Trigger,
             params: Mapping[str, Any]) -> Optional[str]:
    reasons = (refusal(order, params) for refusal in form.refusals)
    return next(filter(None, reasons), None) or _too_old(market, form.since)


# ── Levels in the words of the user ───────────────────────────────────

# What a strategy that has worked around the wrong requests may have in its
# order_params(): the names ccxt reads on every exchange, and those of the
# exchange itself, such as triggerPx, stop_price or activationPrice.
_UNIFIED_TRIGGERS = ("triggerPrice", "stopLossPrice", "takeProfitPrice")
_NATIVE_TRIGGER = re.compile(
    r"^((new)?(trigger|stop|activat|tp|sl|algo|cond).*(price|px)(rp|ep)?|refprice)$",
    re.IGNORECASE)
_NOT_A_TRIGGER = re.compile(r"limit|ord", re.IGNORECASE)


def _is_empty(value: Any) -> bool:
    # ccxt takes an empty string for nothing.
    return value is None or isinstance(value, str) and not value


def _is_native_price(name: str) -> bool:
    return (name != "stopPrice" and name not in _UNIFIED_TRIGGERS
            and bool(_NATIVE_TRIGGER.match(name.replace("_", "")))
            and not _NOT_A_TRIGGER.search(name))


def _is_native_trigger(name: str, value: Any) -> bool:
    if name == "trigger":
        return isinstance(value, Mapping)
    return _is_native_price(name) and not _is_empty(value)


def _names_of_level(params: Mapping[str, Any]) -> list[str]:
    return [name for name, value in params.items()
            if _is_native_trigger(name, value) or name in _UNIFIED_TRIGGERS and _has(params, name)]


def _number(value: Any) -> Optional[float]:
    try:
        return float(value)
    except (TypeError, ValueError):
        return None


def _has(params: Mapping[str, Any], *names: str) -> bool:
    return any(not _is_empty(params.get(name)) for name in names)


# What else describes the condition of an order, under names that no pattern
# finds: any of these. Of two words the first says what the second is.
_Words = tuple[tuple[str, ...], ...]
_OTHER_LEVELS: dict[str, _Words] = {
    "bitfinex": (("type", "price"), ("type", "price_oco_stop")),
    "bitmex": (("pegOffsetValue",),),
    "bitso": (("stop",),),
    "coinbase": (("order_configuration",),),
    "coincheck": (("stop_loss_rate",),),
    "deribit": (("trigger_offset",),),
    "exmo": (("type", "distance"),),
    "hollaex": (("type", "stop"),),
    "interactivebrokers": (("orderType", "auxPrice"), ("orderType", "price")),
    "kraken": (("ordertype", "price"),),
    "phemex": (("pegPriceType", "pegOffsetValueRp"), ("pegPriceType", "pegOffsetValueEp")),
    "xt": (("stopLoss",), ("takeProfit",)),
}
# Another name of stopPrice for ccxt. It does not turn the type of the broker into one
# that the exchange has, so an order with nothing else gets the request of the table.
_OTHER_STOP_PRICE = {"bitvavo": "triggerAmount", "hollaex": "stop"}
# These are one in a trailing stop only, or have to be told from a price there.
_OTHER_DISTANCES: dict[str, _Words] = {
    "bingx": (("price",),),
    "deribit": (("trigger_offset",),),
}
_NATIVE_DISTANCE = re.compile(r"callback|trail|retrace|pricerate|rangerate", re.IGNORECASE)
_NOT_A_DISTANCE = re.compile(r"trigger|activ|limit|type", re.IGNORECASE)
_MAY_BE_ZERO = re.compile(r"limit|type", re.IGNORECASE)


def _is_distance(name: str, value: Any) -> bool:
    return (bool(_NATIVE_DISTANCE.search(name)) and not _NOT_A_DISTANCE.search(name)
            and not _is_empty(value) and not isinstance(value, bool))


def _names_one_of(words: _Words, params: Mapping[str, Any]) -> bool:
    return any(all(_has(params, name) for name in names) for names in words)


def _names_a_distance(market: Market, params: Mapping[str, Any]) -> bool:
    return (_names_one_of(_OTHER_DISTANCES.get(market.exchange_id, ()), params)
            or any(_is_distance(name, value) for name, value in params.items()))


def _names_a_level(market: Market, params: Mapping[str, Any]) -> bool:
    """A distance is one too: the user has made it a trailing stop."""
    other = _OTHER_LEVELS.get(market.exchange_id, ())
    if market.exchange_id == "xt":
        # A number is the level on contracts, and a dict a stop attached to the order.
        other = () if market.spot else tuple(
            names for names in other if _number(params.get(names[0])) is not None)
    return (_has(params, "stopPrice") or bool(_names_of_level(params))
            or _names_one_of(other, params)
            or any(_is_distance(name, value) for name, value in params.items()))


def _is_a_stop_at_a_price(market: Market, params: Mapping[str, Any]) -> bool:
    """Whether a trailing stop without a distance is sent as a stop at the
    price that the user names in its place."""
    exchange_id = market.exchange_id
    # ccxt sends a market order there, and on Crypto.com a take-profit.
    if exchange_id == "cryptocom" or exchange_id == "deribit" and not _has(params, "type"):
        return False
    if exchange_id == "whitebit" and _has(params, "activation_price"):
        return True
    unread = "trigger" if exchange_id in ("gate", "gateeu") and not market.spot else None
    # The price at which an exchange starts to follow is no level.
    return _names_a_level(market, {name: value for name, value in params.items()
                                   if name != unread and "activ" not in name.lower()})


def _drop_empty(market: Market, params: dict[str, Any], distances: _Words = ()) -> None:
    """Leave out the prices and the distances that say nothing. An order does
    not wait for a price of zero either: ccxt or the exchange would take it for
    one without a condition."""
    other = (*_OTHER_LEVELS.get(market.exchange_id, ()), *distances,
             (_OTHER_STOP_PRICE.get(market.exchange_id, ""),))
    for name in [name for name, value in params.items()
                 if (_is_empty(value) or _number(value) == 0 and not _MAY_BE_ZERO.search(name))
                 and (name in ("stopPrice", *_UNIFIED_TRIGGERS) or _is_native_price(name)
                      or _NATIVE_DISTANCE.search(name) or any(name in names for names in other))]:
        del params[name]


# What ccxt makes of an order whose level order_params() names itself, on the
# exchanges where that is another order than the strategy has asked for. None
# where the order is the right one, or is not known to be wrong: it goes out as
# it is. A name that ccxt passes on, such as the type of the order, can make it
# right.
Misreading = Callable[[Market, Trigger, Mapping[str, Any]], Optional[str]]

_NO_LEVEL = "ccxt drops the level, and the order would be filled at once"
_LEVEL_IS_NOT_READ = "ccxt does not read the level there"
_NO_LIMIT_PRICE = "ccxt drops the limit price"
_NOT_A_TAKE_PROFIT = ("ccxt sends a stop in its place, which would trigger on the wrong side of "
                      "the price")
_NOT_A_STOP = "ccxt sends a take-profit in its place"
_NO_MARKET_PRICE = "ccxt does not send a market order there without a price"
_LIMIT_FOR_MARKET = "ccxt sends a limit order without a price"
_STOPS = ("stopPrice", "triggerPrice", "stopLossPrice")


def _is_not_read(params: Mapping[str, Any], *read: str) -> bool:
    """Whether ccxt reads none of its own names that the level has. It passes a
    name of the exchange on, and that may be the right one."""
    return (_has(params, *_UNIFIED_TRIGGERS) and not _has(params, *read)
            and not any(_is_native_trigger(name, value) for name, value in params.items()))


def _misread_by_deribit(market: Market, order: Trigger,
                        params: Mapping[str, Any]) -> Optional[str]:
    stop, take_profit = _has(params, "stopLossPrice"), _has(params, "takeProfitPrice")
    if (_has(params, "trailingAmount", "trigger_offset")
            or take_profit and (stop or not order.take_profit)):
        return None  # A trailing stop, and what ccxt refuses itself.
    level = stop or take_profit or _has(params, "trigger_price")
    if not order.take_profit:
        return None if level else _LEVEL_IS_NOT_READ
    if not _has(params, "type"):
        if stop:
            return _NOT_A_TAKE_PROFIT
        if not take_profit:
            return "ccxt does not know the type of the order and sends a plain market one"
        if order.price is None:
            return _LIMIT_FOR_MARKET
    elif not level:
        return _LEVEL_IS_NOT_READ
    return _NO_LIMIT_PRICE if order.price is not None and not _has(params, "price") else None


def _misread_by_hyperliquid(market: Market, order: Trigger,
                            params: Mapping[str, Any]) -> Optional[str]:
    if order.price is None:
        return _NO_MARKET_PRICE
    if _has(params, "takeProfitPrice"):
        return None if order.take_profit else _NOT_A_STOP
    if _has(params, "stopPrice", "triggerPrice", "stopLossPrice"):
        return _NOT_A_TAKE_PROFIT if order.take_profit else None
    return _NO_LEVEL


def _misread_by_pacifica(market: Market, order: Trigger,
                         params: Mapping[str, Any]) -> Optional[str]:
    stop, take_profit = _has(params, "stopLossPrice"), _has(params, "takeProfitPrice")
    if order.price is None and (stop or take_profit):
        # The stop-loss and the take-profit of the position.
        if order.take_profit:
            return _NOT_A_TAKE_PROFIT if stop else None
        return _NOT_A_STOP if take_profit else None
    if _has(params, "triggerPrice"):
        return None
    return ("ccxt sends a plain limit order with the level attached to it"
            if stop or take_profit else _NO_LEVEL)


def _misread_by_coinbase_international(market: Market, order: Trigger,
                                       params: Mapping[str, Any]) -> Optional[str]:
    if _is_not_read(params, "stopPrice", "triggerPrice"):
        return _LEVEL_IS_NOT_READ
    # An older ccxt does not know trigger_price, and passes it on with the type of
    # the order.
    typed = _has(params, "type") or _too_old(market, (4, 6, 0)) and not _has(
        params, "stopPrice", "triggerPrice", "stop_price")
    if order.price is not None:
        return None if typed and _has(params, "price") else _NO_LIMIT_PRICE
    return _NOT_A_TAKE_PROFIT if order.take_profit and not typed else None


def _misread_by_alpaca(market: Market, order: Trigger,
                       params: Mapping[str, Any]) -> Optional[str]:
    if _is_not_read(params, "triggerPrice"):
        return _LEVEL_IS_NOT_READ
    wrong = (order.take_profit and order.price is not None and not _has(params, "type")
             and _has(params, "stop_price", "triggerPrice"))
    return _NOT_A_TAKE_PROFIT if wrong else None


def _misread_by_lighter(market: Market, order: Trigger,
                        params: Mapping[str, Any]) -> Optional[str]:
    if order.price is None:
        return _NO_MARKET_PRICE
    if not _has(params, "order_type"):
        stop = _has(params, "stopPrice", "triggerPrice", "stopLossPrice")
        if not stop and not _has(params, "takeProfitPrice"):
            return _NO_LEVEL
        if stop == order.take_profit:
            return _NOT_A_TAKE_PROFIT if stop else _NOT_A_STOP
    level = _number(params.get("trigger_price"))
    if (level is not None and (market.price_step or 1) < 1
            and math.isclose(level, order.trigger_price, rel_tol=0.01)):
        return (f"the exchange counts trigger_price in steps of the price, and {level!r} is "
                f"{level * (market.price_step or 1):g} there")
    return None


def _misread_by_whitebit(market: Market, order: Trigger,
                         params: Mapping[str, Any]) -> Optional[str]:
    if not _has(params, "stopPrice", "triggerPrice", "activation_price"):
        return _NO_LEVEL
    if order.price is not None:
        return _NO_LIMIT_PRICE
    if not market.spot:
        return None
    if order.take_profit:
        return _NOT_A_TAKE_PROFIT
    return None if _has(params, "amount") else _no_market_buy(order, params)


def _misread_by_weex(market: Market, order: Trigger,
                     params: Mapping[str, Any]) -> Optional[str]:
    stop = _has(params, "stopPrice", "triggerPrice", "stopLossPrice")
    take_profit = _has(params, "takeProfitPrice")
    if market.spot or not stop and not take_profit:
        return None
    if order.price is None:
        return _LIMIT_FOR_MARKET
    if order.take_profit:
        return _NOT_A_TAKE_PROFIT if stop else None
    return _NOT_A_STOP if take_profit else None


def _misread_by_xt(market: Market, order: Trigger,
                   params: Mapping[str, Any]) -> Optional[str]:
    if market.spot:
        return None
    if _has(params, "stopPrice", "triggerPrice") and not _has(params, "entrustType"):
        if order.price is None:
            return _LIMIT_FOR_MARKET
        if order.take_profit:
            return _NOT_A_TAKE_PROFIT
    attached = any(_number(params.get(name)) is not None for name in (
        "triggerStopPrice", "triggerProfitPrice", "stopLoss", "takeProfit"))
    if not attached and _is_not_read(params, "stopPrice", "triggerPrice"):
        return _LEVEL_IS_NOT_READ
    return (_NO_LIMIT_PRICE if attached and order.price is not None and not _has(params, "price")
            else None)


def _misread_by_paradex(market: Market, order: Trigger,
                        params: Mapping[str, Any]) -> Optional[str]:
    if _has(params, "type"):
        return None
    stop, take_profit = _has(params, "stopLossPrice"), _has(params, "takeProfitPrice")
    if stop and order.take_profit:
        return _NOT_A_TAKE_PROFIT
    if take_profit and not stop and not order.take_profit:
        return _NOT_A_STOP
    wrong = (order.price is None and not _has(params, "price")
             and (stop or take_profit or _has(params, "stopPrice", "triggerPrice")))
    return _LIMIT_FOR_MARKET if wrong else None


def _misread_where_there_are_none(market: Market, order: Trigger,
                                  params: Mapping[str, Any]) -> Optional[str]:
    return _NO_CONDITIONAL_ORDERS if _form_of(market) is _NOT_OFFERED else None


def _misread_by_bitstamp(market: Market, order: Trigger,
                         params: Mapping[str, Any]) -> Optional[str]:
    if market.spot:
        return _NO_CONDITIONAL_ORDERS
    if not _has(params, "stop_price") or not _has(params, "subtype"):
        return _NO_LEVEL
    subtype = str(params["subtype"])
    if subtype.upper().startswith("STOP_LOSS" if order.take_profit else "TAKE_PROFIT"):
        return f"subtype {subtype} is the opposite order"
    return _LIMIT_FOR_MARKET if order.price is None and not _has(params, "price") else None


def _misread_by_coincheck(market: Market, order: Trigger,
                          params: Mapping[str, Any]) -> Optional[str]:
    return None if _has(params, "stop_loss_rate") else _NO_LEVEL


def _misread_by_luno(market: Market, order: Trigger,
                     params: Mapping[str, Any]) -> Optional[str]:
    if not _has(params, "stop_price"):
        return _NO_LEVEL
    direction = params.get("stop_direction")
    if direction == ("BELOW" if order.rising else "ABOVE"):
        return f"stop_direction {direction} is the wrong side of the price"
    return None if _has(params, "price") else _no_market(order, params)


def _misread_by_mudrex(market: Market, order: Trigger,
                       params: Mapping[str, Any]) -> Optional[str]:
    # The stop-loss and the take-profit of a position, which ccxt has to be told.
    stop, take_profit = _has(params, "stopLossPrice"), _has(params, "takeProfitPrice")
    if not stop and not take_profit:
        return _NO_LEVEL
    if stop and take_profit or not _has(params, "positionId", "position_id"):
        return None
    if stop == order.take_profit:
        return _NOT_A_TAKE_PROFIT if stop else _NOT_A_STOP
    return _NO_LIMIT_PRICE if order.price is not None else None


def _lacks_a_price(order: Trigger, params: Mapping[str, Any]) -> bool:
    return (order.price is None and not _has(params, "price")
            and params.get("priceType") in (None, "", "INPUT"))


def _misread_by_toobit(market: Market, order: Trigger,
                       params: Mapping[str, Any]) -> Optional[str]:
    if market.spot:
        return None
    if str(params.get("type")).upper() != "STOP":
        return "ccxt does not say there that it is a STOP, and the order would be filled at once"
    if not _has(params, "stopPrice", "triggerPrice"):
        return _NO_LEVEL
    return _LIMIT_FOR_MARKET if _lacks_a_price(order, params) else None


def _misread_by_hashkey(market: Market, order: Trigger,
                        params: Mapping[str, Any]) -> Optional[str]:
    if market.spot:
        return None
    by_ccxt = _has(params, "triggerPrice")
    kind = params.get("type") or ("STOP" if by_ccxt else "LIMIT")
    if str(kind).upper() != "STOP" or not by_ccxt and not _has(params, "stopPrice"):
        return _NO_LEVEL
    if order.take_profit and not _has(params, "type"):
        return _NOT_A_TAKE_PROFIT
    return _LIMIT_FOR_MARKET if _lacks_a_price(order, params) else None


def _misread_by_coinbase(market: Market, order: Trigger,
                         params: Mapping[str, Any]) -> Optional[str]:
    if order.reduce_only:
        return _CLOSES_THE_POSITION
    # ccxt refuses the types of the broker next to a level that it reads.
    return None if _has(params, "order_configuration", "stop_price", "takeProfitPrice",
                        *_STOPS) else _NO_LEVEL


def _misread_by_gate(market: Market, order: Trigger,
                     params: Mapping[str, Any]) -> Optional[str]:
    stop, take_profit = _has(params, *_STOPS), _has(params, "takeProfitPrice")
    if market.spot or stop and take_profit:
        return None  # ccxt refuses the two of them itself.
    # An older ccxt passes the trigger of the exchange on.
    if not (isinstance(params.get("trigger"), Mapping) and _too_old(market, (4, 6, 0))):
        if not stop and not take_profit:
            return _NO_LEVEL
        if stop == order.take_profit:
            return _NOT_A_TAKE_PROFIT if stop else _NOT_A_STOP
    return _LIMIT_FOR_MARKET if order.price is None and not _has(params, "initial") else None


def _misread_by_kraken_futures(market: Market, order: Trigger,
                               params: Mapping[str, Any]) -> Optional[str]:
    stop = _has(params, *_STOPS)
    if not stop and not _has(params, "takeProfitPrice"):
        return _LEVEL_IS_NOT_READ
    if _has(params, "orderType") or stop != order.take_profit:
        return None
    return _NOT_A_TAKE_PROFIT if stop else _NOT_A_STOP


def _misread_by_bitfinex(market: Market, order: Trigger,
                         params: Mapping[str, Any]) -> Optional[str]:
    if _has(params, "trailingAmount", "price_trailing"):
        return None
    kind = str(params.get("type") or "").upper()
    if not _has(params, "stopPrice", "triggerPrice") and not (kind and _has(params, "price")):
        return _LEVEL_IS_NOT_READ
    if order.take_profit:
        return _NOT_A_TAKE_PROFIT if not kind or "STOP" in kind else None
    lost = None if kind else _loses("IOC", "FOK")(order, params)
    if lost or order.price is None:
        return lost
    return None if kind and _has(params, "price_aux_limit") else _NO_LIMIT_PRICE


def _misread_by_poloniex(market: Market, order: Trigger,
                         params: Mapping[str, Any]) -> Optional[str]:
    if not market.spot:
        return None
    if not _has(params, "stopPrice", "triggerPrice"):
        return _LEVEL_IS_NOT_READ
    if order.take_profit:
        return _NOT_A_TAKE_PROFIT
    return None if _has(params, "amount") else _no_market_buy(order, params)


def _misread_by_cryptocom(market: Market, order: Trigger,
                          params: Mapping[str, Any]) -> Optional[str]:
    level = next((_number(params[name]) for name in ("stopPrice", "triggerPrice", "ref_price")
                  if _has(params, name)), None)
    if level is None:
        # The other two words say which it is themselves, and ccxt reads this one first.
        stop = _has(params, "stopLossPrice")
        if order.take_profit:
            return _NOT_A_TAKE_PROFIT if stop else None
        return _NOT_A_STOP if _has(params, "takeProfitPrice") and not stop else None
    # ccxt tells the two apart by the limit price, which a market order does not have.
    below = order.price is not None and order.price < level
    if (below == (order.side == "buy")) == order.take_profit:
        return None
    return _NOT_A_TAKE_PROFIT if order.take_profit else _NOT_A_STOP


def _misread_by_grvt(market: Market, order: Trigger,
                     params: Mapping[str, Any]) -> Optional[str]:
    # Of the two words the first is an order that waits for a rise, the second for a fall.
    rise = _has(params, "stopLossPrice")
    if not rise and not _has(params, "takeProfitPrice"):
        return None
    if rise != order.rising:
        return _NOT_A_TAKE_PROFIT if order.take_profit else _NOT_A_STOP
    return _LIMIT_FOR_MARKET if order.price is None else None


def _misread_by_interactive_brokers(market: Market, order: Trigger,
                                    params: Mapping[str, Any]) -> Optional[str]:
    if _has(params, "orderType", "trailingAmount", "trailingPercent"):
        return None
    if not _has(params, "stopPrice", "triggerPrice"):
        return _LEVEL_IS_NOT_READ
    if order.take_profit:
        return _NOT_A_TAKE_PROFIT
    return _LIMIT_FOR_MARKET if order.price is None and not _has(params, "price") else None


def _misread_by_dydx(market: Market, order: Trigger,
                     params: Mapping[str, Any]) -> Optional[str]:
    stop = _has(params, *_STOPS)
    if not stop and not _has(params, "takeProfitPrice"):
        return _LEVEL_IS_NOT_READ
    if stop == order.take_profit:
        return _NOT_A_TAKE_PROFIT if stop else _NOT_A_STOP
    return _LIMIT_FOR_MARKET if order.price is None else None


def _misread_by_bullish(market: Market, order: Trigger,
                        params: Mapping[str, Any]) -> Optional[str]:
    if _is_not_read(params, "stopPrice", "triggerPrice"):
        return _LEVEL_IS_NOT_READ
    if not _has(params, "triggerPrice") or _has(params, "type"):
        return None
    if order.take_profit:
        return _NOT_A_TAKE_PROFIT
    return _LIMIT_FOR_MARKET if order.price is None and not _has(params, "price") else None


_MISREADINGS: dict[str, Misreading] = {
    "alpaca": _misread_by_alpaca,
    "bitfinex": _misread_by_bitfinex,
    "bitstamp": _misread_by_bitstamp,
    "bullish": _misread_by_bullish,
    "coinbase": _misread_by_coinbase,
    "coinbaseinternational": _misread_by_coinbase_international,
    "coincheck": _misread_by_coincheck,
    "cryptocom": _misread_by_cryptocom,
    "deribit": _misread_by_deribit,
    "dydx": _misread_by_dydx,
    "gate": _misread_by_gate,
    "grvt": _misread_by_grvt,
    "hashkey": _misread_by_hashkey,
    "hyperliquid": _misread_by_hyperliquid,
    "interactivebrokers": _misread_by_interactive_brokers,
    "krakenfutures": _misread_by_kraken_futures,
    "lighter": _misread_by_lighter,
    "luno": _misread_by_luno,
    "mudrex": _misread_by_mudrex,
    "pacifica": _misread_by_pacifica,
    "paradex": _misread_by_paradex,
    "poloniex": _misread_by_poloniex,
    "toobit": _misread_by_toobit,
    "weex": _misread_by_weex,
    "whitebit": _misread_by_whitebit,
    "xt": _misread_by_xt,
    **dict.fromkeys(("bithumb", "lbank", "onetrading", "p2b"), _misread_where_there_are_none),
}

# What makes the order a conditional one next to the stopPrice of the broker, where
# the table has no request for it. By the exchange and whether it is its spot.
_MAKES_IT_CONDITIONAL = {
    ("bitfinex", True): "type",
    ("bitfinex", False): "type",
    ("coincheck", True): "stop_loss_rate",
    ("hashkey", False): "type",
    ("toobit", False): "type",
}

# What order_params() can return to place an order for which the table has no
# request.
_OWN_WORDS = {
    ("bitstamp", False, "STOP_LIMIT"): "stop_price, subtype and trigger",
    ("bitstamp", False, "TP_LIMIT"): "stop_price, subtype and trigger",
    ("coincheck", True, "STOP_LIMIT"): "stop_loss_rate",
    ("luno", True, "STOP_LIMIT"): "stop_price and stop_direction",
    ("luno", True, "TP_LIMIT"): "stop_price and stop_direction",
    ("mudrex", False, "STOP_MARKET"): "stopLossPrice and positionId",
    ("mudrex", False, "TP_MARKET"): "takeProfitPrice and positionId",
    ("toobit", False, "STOP_LIMIT"): "type STOP next to stopPrice",
    ("toobit", False, "STOP_MARKET"): "type STOP and priceType MARKET next to stopPrice",
}


def _another_way(market: Market, order: Trigger) -> str:
    if _form_of(market) is _NOT_OFFERED:
        return "Watch the price in the strategy and send a market or a limit order instead"
    words = _OWN_WORDS.get((market.exchange_id, market.spot, order.name))
    return ("To send it your own way, "
            + (f"return {words} from order_params(), or " if words else "")
            + f"override _place_{order.name.lower()}()")


# ── Placing ───────────────────────────────────────────────────────────

def _price(form: Form, order: Trigger) -> Optional[float]:
    if order.price is None and form.market_price is not None:
        return form.market_price(order)
    return order.price


def _request(market: Market, order: Trigger, params: Mapping[str, Any]) -> Request:
    form = _form_of(market)
    price = _price(form, order)
    defaults = {} if any(params.get(name) for name in form.synonyms) else form.defaults
    condition = form.condition(order)
    ours = {**condition, **defaults}
    said = {name: value for name, value in params.items()
            if name not in ours or not _is_empty(value)}
    position = form.position(order, params) if market.hedged else {}
    return Request(form.type(order), price, {**ours, **said, **position},
                   order.trigger_price, form.compare and "triggerPrice" in condition)


def placement(market: Market, order: Trigger, params: dict[str, Any]) -> Optional[Request]:
    """How ``order`` is placed, with ``params`` as order_params() gave them.

    None when they describe the condition in a way of their own: the order goes
    out with them as it did before there was a table, unless ccxt is known to
    make another order of it. Where they name no condition, ``params`` get the
    level of ``order``, as from the broker itself.
    """
    _drop_empty(market, params)
    if not _names_a_level(market, params):
        params["stopPrice"] = params.pop(_OTHER_STOP_PRICE.get(market.exchange_id, ""),
                                         order.trigger_price)
    given = {name: value for name, value in params.items() if name != "stopPrice"}
    own = [name for name in _UNIFIED_TRIGGERS if name in given]
    if any(_is_native_trigger(name, value) for name, value in params.items()):
        return _as_it_is(market, order, params)
    if not own and "stopPrice" not in params:
        return None
    if "stopPrice" in params:
        number = _number(params["stopPrice"])
        if number is None or own and number != order.trigger_price:
            return _as_it_is(market, order, params)
        order = replace(order, trigger_price=number)
    form = _form_of(market)
    if not own:
        reason = _why_not(market, form, order, given)
        if reason and _has(given, _MAKES_IT_CONDITIONAL.get(
                (market.exchange_id, market.spot), "")):
            reason = _MISREADINGS[market.exchange_id](market, order, params)
            if reason is None:
                return None
        if reason:
            _refuse(market, f"a {order.name} {order.side} order cannot be placed", reason,
                    _another_way(market, order))
        return _request(market, order, given)
    # Their word is final where the table has nothing to add to it.
    price = _number(given[own[0]])
    if (len(own) > 1 or price is None
            or not all(_has(given, name) for name in form.condition(order))
            or _why_not(market, form, order, given)):
        return _as_it_is(market, order, params)
    return _request(market, replace(order, trigger_price=price), given)


def _as_it_is(market: Market, order: Trigger, params: Mapping[str, Any]) -> Optional[Request]:
    misread = _MISREADINGS.get(market.exchange_id)
    reason = misread(market, order, params) if misread else None
    names = _names_of_level(params)
    if not reason or not names:
        return None
    given = {name: value for name, value in params.items() if name != "stopPrice"}
    of_table = _why_not(market, _form_of(market), order, given)
    _refuse(market, f"a {order.name} {order.side} order cannot be placed with "
            f"{' and '.join(names)} in order_params()", reason,
            _another_way(market, order) if of_table else
            f"Name the level stopPrice instead, or override _place_{order.name.lower()}()")


def _refuse(market: Market, what: str, reason: str, advice: str) -> NoReturn:
    raise TriggerRefused(f"{market}: {what}: {reason}. {advice}")


def check_side(market: Market, order: Trigger, trigger_price: float,
               last_price: Optional[float]) -> None:
    """Refuse a request that names no direction when the price is past the
    trigger already: the exchange would wait for it to come back."""
    what = f"the trigger price {trigger_price!r} of a {order.name} {order.side} order"
    if last_price is None:
        _refuse(market, what, "the last price is not known, and the exchange takes from it the "
                "side the trigger is on", "Try again when there are trades")
    if last_price >= trigger_price if order.rising else last_price <= trigger_price:
        _refuse(market, what, f"the last price is {last_price!r} already, and the exchange would "
                "wait for the price to come back to the trigger",
                "Send a market or a limit order instead")


# ── Modifying ─────────────────────────────────────────────────────────

def edit_of(market: Market) -> Optional[Edit]:
    return _form_of(market).edit


def edit(market: Market, order: Trigger, sent: Mapping[str, Any],
         params: Mapping[str, Any]) -> Request:
    """How a waiting order placed with ``sent`` becomes ``order``. ``params``
    are what the edit of this exchange has to say again."""
    form = _form_of(market)
    recipe = form.edit
    if recipe is None:
        refuse_edit(market, order.name, "no edit of it has been checked there")
    reason = (next(filter(None, (r(order, sent) for r in recipe.refusals)), None)
              or _too_old(market, recipe.since))
    if reason:
        refuse_edit(market, order.name, reason)
    kept = {new: sent[old] for old, new in recipe.kept.items() if sent.get(old) is not None}
    condition = (recipe.condition or form.condition)(order)
    price = _price(form, order)
    return Request((recipe.type or form.type)(order), price, {**condition, **kept, **params},
                   order.trigger_price, form.compare and "triggerPrice" in condition)


def refuse_edit(market: Market, name: str, reason: str) -> NoReturn:
    _refuse(market, f"a waiting {name} order cannot be modified", reason,
            "Cancel it and place a new one")


# ── Trailing stops ────────────────────────────────────────────────────

_BOTH = {"trailingPercent": OLDEST_CCXT, "trailingAmount": OLDEST_CCXT}
_PERCENT = {"trailingPercent": OLDEST_CCXT}
_AMOUNT = {"trailingAmount": OLDEST_CCXT}
_OKX_TRAILING = {"trailingPercent": OLDEST_CCXT, "trailingAmount": (4, 5, 89)}

# The distances ccxt can send, and since which version it does.
_TRAILING_SPOT: dict[str, Mapping[str, Version]] = {
    **dict.fromkeys(_OKX, _OKX_TRAILING),
    "kraken": _BOTH,
    "bitfinex": _AMOUNT,
}
_TRAILING_CONTRACTS: dict[str, Mapping[str, Version]] = {
    **dict.fromkeys(("aster", "binance", "binanceusdm", "binancecoinm", "bydfi", "htx"),
                    _PERCENT),
    **dict.fromkeys(_OKX, _OKX_TRAILING),
    "bingx": _BOTH,
    "hyperliquid": {"trailingPercent": (4, 6, 0), "trailingAmount": (4, 6, 0)},
    "xt": {"trailingPercent": (4, 5, 74), "trailingAmount": (4, 5, 74)},
    **dict.fromkeys(("bitfinex", "deribit"), _AMOUNT),
}

# ccxt leaves the size out of the request there.
_TRAILING_WITHOUT_SIZE = frozenset({"aster"})

# What order_params() gives for the two distances, and what ccxt calls them.
_DISTANCES = {"callbackRate": "trailingPercent", "trailingDelta": "trailingAmount"}
_KNOWN_DISTANCES = frozenset({*_DISTANCES, *_DISTANCES.values()})


def _why_no_trailing(market: Market, distance: str, params: Mapping[str, Any]) -> Optional[str]:
    table = _TRAILING_SPOT if market.spot else _TRAILING_CONTRACTS
    known = {} if market.option or market.unified_account else table.get(market.exchange_id, {})
    if distance not in known:
        other = next(iter(known), None)
        if other is None:
            return ("ccxt is not known to send one there, and what it sends instead is filled at "
                    "once")
        return ("only a distance in percent can be sent there: use trailing_stop_percent()"
                if other == "trailingPercent" else
                "only a distance in the price can be sent there: use trailing_stop()")
    if market.exchange_id == "htx" and params.get("trailingTriggerPrice") is None:
        return ("the exchange wants the price at which it starts to follow: return "
                "trailingTriggerPrice from order_params()")
    return _too_old(market, known[distance])


def trailing(market: Market, side: str, quantity: Any, distance: Mapping[str, float],
             params: dict[str, Any]) -> Optional[Request]:
    """How a trailing stop is placed. ``distance`` is what order_params() of
    the broker itself says of it, ``quantity`` the size as the exchange takes
    it. None as in ``placement``, and ``params`` with neither a distance nor a
    price of a stop get this one in the same way."""
    _drop_empty(market, params, _OTHER_DISTANCES.get(market.exchange_id, ()))
    if not _names_a_distance(market, params):
        if _is_a_stop_at_a_price(market, params):
            return None
        params.update(distance)
    if any(_is_distance(name, value) and name not in _KNOWN_DISTANCES
           for name, value in params.items()):
        return None
    own = [name for name in _DISTANCES.values() if name in params]
    ours = [name for name in _DISTANCES if name in params]
    given = {name: value for name, value in params.items() if name not in _DISTANCES}
    if market.exchange_id in _TRAILING_WITHOUT_SIZE:
        given = {"quantity": quantity, **given}
    if own:
        if (any(params[name] != distance.get(name) for name in ours)
                or _why_no_trailing(market, own[0], given)):
            return None
        return Request("market", None, given)
    if len(ours) != 1:
        return None
    name = _DISTANCES[ours[0]]
    reason = _why_no_trailing(market, name, given)
    if reason:
        _refuse(market, f"a TRAILING_STOP {side} order cannot be placed", reason,
                "To send it your own way, override _place_trailing()")
    return Request("market", None, {name: params[ours[0]], **given})

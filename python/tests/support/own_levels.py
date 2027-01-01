"""Orders whose level a user names in ``order_params()``, on the exchanges where ccxt
makes another order of some of them.

A row says what ``order_params()`` adds, whether the ``stopPrice`` of the broker is
left beside it, which orders the broker writes as it writes its own, and which of the
rest go out as they always have. The broker has to refuse the others.
``test_ccxt_trigger_wire.py`` compares the rows with what ccxt sends,
``test_ccxt_trigger_requests.py`` needs no ccxt.
"""
from __future__ import annotations

from collections.abc import Callable
from typing import NamedTuple, Optional

MARKETS, LIMITS = ("stop market", "take market"), ("stop limit", "take limit")
STOPS, TAKES = ("stop market", "stop limit"), ("take market", "take limit")
ALL, NONE = STOPS + TAKES, ()

SPOT, SWAP, BOTH = ("spot",), ("swap",), ("spot", "swap")
BESIDE, ALONE, EITHER = (True,), (False,), (True, False)


class Asked(NamedTuple):
    what: str  # "stop" or "take"
    type_: str  # "market" or "limit"
    side: str
    level: float
    limit: Optional[float]

    @property
    def kind(self) -> str:
        return f"{self.what} {self.type_}"


class Own(NamedTuple):
    exchange: str
    markets: tuple
    beside: tuple
    params: Callable
    goes: tuple
    # The same for a ccxt before 4.6.0, where it is different.
    goes_before: Optional[tuple] = None
    ours: tuple = NONE

    def lets(self, o: Asked, before: bool = False) -> bool:
        return is_in(o, self.goes_before if before and self.goes_before is not None else
                     self.goes)

    def is_ours(self, o: Asked) -> bool:
        return is_in(o, self.ours)


def is_in(o: Asked, kinds: tuple) -> bool:
    return o.kind in kinds or f"{o.kind} {o.side}" in kinds


def words(*names, **more):
    """The level under each of ``names``, and what else the user gives."""
    def params(o):
        given = {name: o.level for name in names}
        given.update({name: value(o) if callable(value) else value
                      for name, value in more.items()})
        return {name: value for name, value in given.items() if value is not None}
    return params


def attached(*names, **more):
    """The level under the first name for a stop, under the second for a take-profit."""
    def params(o):
        return words(names[o.what == "take"], **more)(o)
    return params


def limit(o):
    return o.limit


def level(o):
    return o.level


def limit_or_level(o):
    return o.limit or o.level


def another(o):
    return o.level + 1.0


def deribit_type(o):
    return ("take_" if o.what == "take" else "stop_") + o.type_


def paradex_type(o):
    return ("TAKE_PROFIT_" if o.what == "take" else "STOP_") + o.type_.upper()


def entrust_type(o):
    return ("TAKE_PROFIT" if o.what == "take" else "STOP") + "_MARKET" * (o.type_ == "market")


def lighter_type(o):
    return {"stop market": 2, "stop limit": 3, "take market": 4, "take limit": 5}[o.kind]


def cents(o):
    return round(o.level * 100)


def subtype(o):
    return ("TAKE_PROFIT" if o.what == "take" else "STOP_LOSS") + "_LIMIT" * (o.type_ == "limit")


def other_subtype(o):
    return ("STOP_LOSS" if o.what == "take" else "TAKE_PROFIT") + "_LIMIT" * (o.type_ == "limit")


def rises(o):
    return (o.what == "take") == (o.side == "sell")


def direction(o):
    return "ABOVE" if rises(o) else "BELOW"


def other_direction(o):
    return "BELOW" if rises(o) else "ABOVE"


def kraken_type(o):
    return "take_profit" if o.what == "take" else "stp"


def stop_type(o):
    return "STOP" + " LIMIT" * (o.type_ == "limit")


def of_take(value):
    return lambda o: value if o.what == "take" else None


def price_type(o):
    return "MARKET" if o.type_ == "market" else None


def ib_type(o):
    return "STOP_LIMIT" if o.type_ == "limit" else "STP"


def gate_trigger(o):
    return {"price": str(o.level), "price_type": 0, "rule": 1 if rises(o) else 2}


CLOSING = ("stopLossPrice", "takeProfitPrice")

OWN_LEVELS = [
    # ccxt knows take_market and take_limit there, not the types of the broker.
    Own("deribit", BOTH, EITHER, words("trigger_price", trigger="last_price"), STOPS),
    Own("deribit", BOTH, EITHER, words("trigger_price", type=deribit_type),
        (*STOPS, "take market")),
    Own("deribit", BOTH, EITHER, words("trigger_price", type=deribit_type, price=limit), ALL),
    # A name of the exchange is not read there at all.
    Own("hyperliquid", BOTH, BESIDE, words("triggerPx"), ("stop limit",)),
    Own("hyperliquid", BOTH, ALONE, words("triggerPx"), NONE),
    Own("hyperliquid", BOTH, ALONE, words("triggerPx", "triggerPrice"), ("stop limit",)),
    Own("hyperliquid", BOTH, ALONE, words("triggerPx", "stopLossPrice"), ("stop limit",)),
    Own("hyperliquid", BOTH, EITHER, words("triggerPx", "takeProfitPrice"), ("take limit",)),
    # Neither is stopPrice.
    Own("pacifica", BOTH, EITHER, words("stop_price"), NONE),
    Own("pacifica", BOTH, EITHER, words("stop_price", "triggerPrice"), ALL),
    Own("pacifica", BOTH, EITHER, lambda o: {**words("stop_price")(o), **attached(*CLOSING)(o)},
        MARKETS),
    # Whatever has a level is a stop_market there, unless the type is given.
    Own("coinbaseinternational", BOTH, EITHER, words("stop_price"), ("stop market",)),
    Own("coinbaseinternational", BOTH, BESIDE, words("trigger_price"), ("stop market",)),
    Own("coinbaseinternational", BOTH, ALONE, words("trigger_price", "triggerPrice"),
        ("stop market",)),
    Own("coinbaseinternational", BOTH, ALONE, words("trigger_price"), ("stop market",), MARKETS),
    Own("coinbaseinternational", BOTH, EITHER, words("trigger_price", type=deribit_type),
        MARKETS),
    Own("coinbaseinternational", BOTH, BESIDE, words("trigger_price", price=limit),
        ("stop market",)),
    Own("coinbaseinternational", BOTH, ALONE, words("trigger_price", price=limit),
        ("stop market",), ALL),
    Own("coinbaseinternational", BOTH, EITHER,
        words("trigger_price", type=deribit_type, price=limit), ALL),
    # A limit order with a level is a stop_limit.
    Own("alpaca", SPOT, EITHER, words("stop_price"), (*STOPS, "take market")),
    Own("alpaca", SPOT, EITHER, words("trigger_px", "triggerPrice"), (*STOPS, "take market")),
    Own("alpaca", SPOT, EITHER, words("stop_price", type="limit"), ALL),
    Own("alpaca", SPOT, EITHER, words("trigger_px"), ALL),
    # The price is counted in cents. The type comes from the names of ccxt.
    Own("lighter", BOTH, BESIDE, words(trigger_price=cents), ("stop limit",)),
    Own("lighter", BOTH, ALONE, words(trigger_price=cents), NONE),
    Own("lighter", BOTH, ALONE, words("triggerPrice", trigger_price=cents), ("stop limit",)),
    Own("lighter", BOTH, ALONE, words("stopLossPrice", trigger_price=cents), ("stop limit",)),
    Own("lighter", BOTH, ALONE, words("takeProfitPrice", trigger_price=cents), ("take limit",)),
    Own("lighter", BOTH, EITHER, words(trigger_price=cents, order_type=lighter_type), LIMITS),
    Own("lighter", BOTH, EITHER, words("trigger_price", order_type=lighter_type), NONE),
    Own("lighter", BOTH, BESIDE, words("trigger_price"), NONE),
    # A spot market buy has its size in money.
    Own("whitebit", SPOT, EITHER, words("activation_price"), ("stop market sell",)),
    Own("whitebit", SPOT, EITHER, words("activation_price", amount="190"), ("stop market",)),
    Own("whitebit", SWAP, EITHER, words("activation_price"), MARKETS),
    Own("whitebit", SPOT, BESIDE, words("trigger_px"), ("stop market sell",)),
    Own("whitebit", SPOT, ALONE, words("trigger_px", "triggerPrice"), ("stop market sell",)),
    Own("whitebit", SWAP, BESIDE, words("trigger_px"), MARKETS),
    Own("whitebit", BOTH, ALONE, words("trigger_px"), NONE),
    # A level is a STOP there, takeProfitPrice a TAKE_PROFIT, both with a price.
    Own("weex", SWAP, BESIDE, words("slTriggerPrice"), ("stop limit",)),
    Own("weex", SWAP, ALONE, words("slTriggerPrice"), ALL),
    Own("weex", SWAP, ALONE, words("slTriggerPrice", "triggerPrice"), ("stop limit",)),
    Own("weex", SWAP, ALONE, words("slTriggerPrice", "stopLossPrice"), ("stop limit",)),
    Own("weex", SWAP, ALONE, words("slTriggerPrice", "takeProfitPrice"), ("take limit",)),
    Own("weex", SPOT, EITHER, words("slTriggerPrice"), ALL),
    # So it is there, and next to an attached level the limit price is dropped.
    Own("xt", SWAP, BESIDE, words("activationPrice"), ("stop limit",)),
    Own("xt", SWAP, ALONE, words("activationPrice", "triggerPrice"), ("stop limit",)),
    Own("xt", SWAP, ALONE, words("activationPrice"), ALL),
    Own("xt", SWAP, BESIDE, words("activationPrice", entrustType=entrust_type), ALL),
    Own("xt", SWAP, ALONE, attached("triggerStopPrice", "triggerProfitPrice"), MARKETS),
    Own("xt", SWAP, ALONE, attached("triggerStopPrice", "triggerProfitPrice", price=limit), ALL),
    Own("xt", SWAP, BESIDE, attached("triggerStopPrice", "triggerProfitPrice"), NONE),
    Own("xt", SWAP, BESIDE, attached("triggerStopPrice", "triggerProfitPrice",
                                     entrustType=entrust_type), MARKETS),
    Own("xt", SWAP, BESIDE, words("activationPrice", "stopLoss", entrustType=entrust_type),
        MARKETS),
    Own("xt", SWAP, BESIDE, words("activationPrice", "takeProfit", entrustType=entrust_type),
        MARKETS),
    Own("xt", SWAP, BESIDE, words("activationPrice", stopLoss={"triggerPrice": 1.0}),
        ("stop limit",)),
    Own("xt", SPOT, EITHER, words("activationPrice"), ALL),
    # A level makes a *_LIMIT of a market order.
    Own("paradex", BOTH, BESIDE, words("trigger_price"), LIMITS),
    Own("paradex", BOTH, ALONE, words("trigger_price", "triggerPrice"), LIMITS),
    Own("paradex", BOTH, ALONE,
        lambda o: {**words("trigger_price")(o), **attached(*CLOSING)(o)}, LIMITS),
    Own("paradex", BOTH, ALONE, words("trigger_price"), ALL),
    Own("paradex", BOTH, BESIDE, words("trigger_price", type=paradex_type), ALL),
    Own("paradex", BOTH, BESIDE, words("trigger_price", price=level), ALL),

    # The names of ccxt. Alone, one of them may be all that the broker needs.
    # triggerPrice is not read, and a stop with a takeProfitPrice ccxt refuses itself.
    Own("deribit", BOTH, EITHER, words("triggerPrice"), NONE),
    Own("deribit", BOTH, BESIDE, words("triggerPrice", stopPrice=another), NONE),
    Own("deribit", BOTH, EITHER, words("triggerPrice", price=limit), NONE),
    Own("deribit", BOTH, EITHER, words("triggerPrice", type=deribit_type, price=limit), NONE),
    Own("deribit", BOTH, EITHER, words("stopLossPrice"), NONE, ours=STOPS),
    Own("deribit", BOTH, EITHER, words("takeProfitPrice"), STOPS, ours=TAKES),
    Own("deribit", BOTH, EITHER, words("triggerPrice", "stopLossPrice"), STOPS),
    Own("deribit", BOTH, EITHER, words("triggerPrice", "takeProfitPrice"), STOPS),
    Own("deribit", BOTH, EITHER, words("triggerPrice", "takeProfitPrice", price=limit),
        (*STOPS, "take limit")),
    *(Own("deribit", BOTH, EITHER, words("triggerPrice", name, type=deribit_type, price=limit),
          ALL) for name in CLOSING),
    Own("deribit", BOTH, EITHER, words("triggerPrice", "stopLossPrice", trigger_offset=5.0), ALL),
    Own("hyperliquid", BOTH, EITHER, words("triggerPrice"), ("stop limit",)),
    Own("hyperliquid", BOTH, BESIDE, words("triggerPrice", stopPrice=another), ("stop limit",)),
    Own("hyperliquid", BOTH, EITHER, words("stopLossPrice"), NONE, ours=STOPS),
    Own("hyperliquid", BOTH, EITHER, words("takeProfitPrice"), NONE, ours=TAKES),
    Own("hyperliquid", BOTH, EITHER, words("triggerPrice", "takeProfitPrice"), ("take limit",)),
    # stopLossPrice and takeProfitPrice are those of the position, or of a limit order.
    Own("pacifica", BOTH, EITHER, words("triggerPrice"), TAKES, ours=STOPS),
    Own("pacifica", BOTH, EITHER, words("stopLossPrice"), ("stop market",)),
    Own("pacifica", BOTH, EITHER, words("takeProfitPrice"), ("take market",)),
    Own("pacifica", BOTH, EITHER, words(*CLOSING), NONE),
    Own("pacifica", BOTH, EITHER, words("triggerPrice", "stopLossPrice"), (*STOPS, "take limit")),
    Own("pacifica", BOTH, EITHER, words("triggerPrice", "takeProfitPrice"),
        (*TAKES, "stop limit")),
    Own("coinbaseinternational", BOTH, EITHER, words("triggerPrice"), ("stop market",)),
    Own("coinbaseinternational", BOTH, BESIDE, words("stopLossPrice"), ("stop market",)),
    Own("coinbaseinternational", BOTH, ALONE, words("stopLossPrice"), NONE),
    Own("coinbaseinternational", BOTH, ALONE, words("takeProfitPrice"), NONE),
    Own("alpaca", SPOT, EITHER, words("triggerPrice"), MARKETS, ours=("stop limit",)),
    Own("alpaca", SPOT, EITHER, words("stopLossPrice"), NONE),
    Own("alpaca", SPOT, EITHER, words("takeProfitPrice"), NONE),
    Own("alpaca", SPOT, EITHER, words("stopLossPrice", "stop_price"), (*STOPS, "take market")),
    Own("alpaca", SPOT, EITHER, words("triggerPrice", "stopLossPrice"), (*STOPS, "take market")),
    Own("lighter", BOTH, EITHER, words("triggerPrice"), ("stop limit",)),
    Own("lighter", BOTH, EITHER, words("stopLossPrice"), NONE, ours=("stop limit",)),
    Own("lighter", BOTH, BESIDE, words("takeProfitPrice"), ("stop limit",), ours=("take limit",)),
    Own("lighter", BOTH, ALONE, words("takeProfitPrice"), NONE, ours=("take limit",)),
    Own("whitebit", SPOT, EITHER, words("triggerPrice"), NONE,
        ours=("stop market sell", "stop limit")),
    Own("whitebit", SPOT, BESIDE, words("stopLossPrice"), ("stop market sell",)),
    Own("whitebit", SPOT, EITHER, words("triggerPrice", "stopLossPrice", amount="190"),
        ("stop market",)),
    Own("whitebit", SWAP, EITHER, words("triggerPrice"), ("take market",), ours=("stop market",)),
    Own("whitebit", SWAP, BESIDE, words("takeProfitPrice"), MARKETS),
    Own("whitebit", BOTH, ALONE, words("stopLossPrice"), NONE),
    Own("whitebit", BOTH, ALONE, words("takeProfitPrice"), NONE),
    Own("weex", SWAP, EITHER, words("triggerPrice"), ("stop limit",), ours=STOPS),
    Own("weex", SWAP, EITHER, words("stopLossPrice"), ("stop limit",)),
    Own("weex", SWAP, ALONE, words("takeProfitPrice"), ("take limit",)),
    Own("weex", SWAP, BESIDE, words("takeProfitPrice"), NONE),
    Own("weex", SPOT, EITHER, words("triggerPrice"), ALL),
    Own("xt", SWAP, EITHER, words("triggerPrice"), ("stop limit",)),
    Own("xt", SWAP, BESIDE, words("stopLossPrice"), ("stop limit",)),
    Own("xt", SWAP, ALONE, words("stopLossPrice"), NONE),
    Own("xt", SWAP, ALONE, words("takeProfitPrice"), NONE),
    Own("xt", SWAP, ALONE, words("stopLossPrice", "stopLoss"), MARKETS),
    Own("xt", SPOT, EITHER, words("stopLossPrice"), ALL),
    Own("paradex", BOTH, EITHER, words("triggerPrice"), LIMITS),
    Own("paradex", BOTH, EITHER, words("stopLossPrice"), ("stop limit",)),
    Own("paradex", BOTH, EITHER, words("takeProfitPrice"), ("take limit",)),
    Own("paradex", BOTH, EITHER, words(*CLOSING), ("stop limit",)),
    Own("paradex", BOTH, EITHER, words("stopLossPrice", type=paradex_type), ALL),
    Own("paradex", BOTH, EITHER, words("stopLossPrice", price=level), STOPS),
    Own("paradex", BOTH, EITHER, words("takeProfitPrice", price=level), TAKES),

    # No name makes a conditional order where the exchange has none.
    *(Own(name, SPOT, EITHER, words(word), NONE)
      for name in ("bithumb", "bitstamp", "lbank", "onetrading", "p2b")
      for word in ("stop_price", "triggerPrice", "takeProfitPrice")),
    # ccxt passes the names of the exchange on, and reads none of its own.
    Own("bitstamp", SPOT, EITHER, words("stop_price", subtype=subtype), NONE),
    Own("bitstamp", SWAP, EITHER, words("triggerPrice"), NONE),
    Own("bitstamp", SWAP, EITHER, words("stop_price"), NONE),
    Own("bitstamp", SWAP, EITHER, words("triggerPrice", subtype=subtype), NONE),
    Own("bitstamp", SWAP, EITHER, words("stop_price", subtype=subtype), LIMITS),
    Own("bitstamp", SWAP, EITHER, words("stop_price", subtype=subtype, price=level), ALL),
    Own("bitstamp", SWAP, EITHER, words("stop_price", subtype=other_subtype), NONE),
    Own("bitstamp", SWAP, EITHER, words("stop_price", subtype="TRAILING_STOP_LOSS_LIMIT"),
        LIMITS),
    Own("coincheck", SPOT, EITHER, words("triggerPrice"), NONE),
    Own("coincheck", SPOT, EITHER, words("stop_price"), NONE),
    Own("coincheck", SPOT, EITHER, words("stop_loss_rate"), ALL),
    Own("coincheck", SPOT, EITHER, words("stop_loss_rate", "triggerPrice"), ALL),
    Own("luno", SPOT, EITHER, words("triggerPrice"), NONE),
    Own("luno", SPOT, EITHER, words("stop_price"), LIMITS),
    Own("luno", SPOT, EITHER, words("stop_price", price=level), ALL),
    Own("luno", SPOT, EITHER, words("stop_price", stop_direction=direction), LIMITS),
    Own("luno", SPOT, EITHER, words("stop_price", stop_direction="RELATIVE_LAST_TRADE"), LIMITS),
    Own("luno", SPOT, EITHER, words("stop_price", stop_direction=other_direction), NONE),
    # The names of ccxt are the levels of the position. ccxt asks which one it is.
    Own("mudrex", SWAP, EITHER, words("trigger_price"), NONE),
    Own("mudrex", SWAP, EITHER, words("triggerPrice", positionId="7"), NONE),
    Own("mudrex", SWAP, EITHER, words("stopLossPrice", positionId="7"), ("stop market",)),
    Own("mudrex", SWAP, EITHER, words("takeProfitPrice", position_id="7"), ("take market",)),
    Own("mudrex", SWAP, EITHER, words(*CLOSING, positionId="7"), ALL),
    Own("mudrex", SWAP, EITHER, words("stopLossPrice"), ALL),
    # A level is one of a plain limit order there, unless the type is given.
    Own("toobit", SWAP, EITHER, words("triggerPrice"), NONE),
    Own("toobit", SWAP, EITHER, words("triggerPrice", type="LIMIT"), NONE),
    Own("toobit", SWAP, EITHER, words("triggerPrice", type="STOP"), LIMITS),
    Own("toobit", SWAP, EITHER, words("triggerPrice", type="STOP", price=level), ALL),
    Own("toobit", SWAP, EITHER, words("triggerPrice", type="STOP", priceType="INPUT"), LIMITS),
    Own("toobit", SWAP, EITHER, words("triggerPrice", type="STOP", priceType="MARKET"), ALL),
    Own("toobit", SWAP, BESIDE, words("stop_price", type="STOP"), LIMITS),
    Own("toobit", SWAP, ALONE, words("stop_price", type="STOP"), NONE),
    Own("toobit", SWAP, BESIDE, words("stopLossPrice", type="STOP"), LIMITS),
    Own("toobit", SWAP, ALONE, words("stopLossPrice", type="STOP"), NONE),
    Own("toobit", SWAP, BESIDE, words(type="STOP"), LIMITS),
    Own("toobit", SWAP, BESIDE, words(type="STOP", priceType="MARKET"), ALL),
    Own("toobit", SWAP, BESIDE, words(type="LIMIT"), NONE),
    Own("toobit", SPOT, EITHER, words("triggerPrice"), ALL),
    Own("hashkey", SWAP, EITHER, words("triggerPrice"), NONE, ours=STOPS),
    Own("hashkey", SWAP, EITHER, words("stop_price"), NONE),
    Own("hashkey", SWAP, EITHER, words("stop_price", "triggerPrice"), ("stop limit",)),
    Own("hashkey", SWAP, EITHER, words("stop_price", "triggerPrice", type="STOP"), LIMITS),
    Own("hashkey", SWAP, EITHER, words("stop_price", "triggerPrice", priceType="MARKET"), STOPS),
    Own("hashkey", SWAP, BESIDE, words("stop_price", type="STOP"), LIMITS),
    Own("hashkey", SWAP, ALONE, words("stop_price", type="STOP"), NONE),
    Own("hashkey", SWAP, BESIDE, words(type="STOP"), ("take limit",), ours=STOPS),
    Own("hashkey", SWAP, BESIDE, words(type="STOP", priceType=price_type), TAKES, ours=STOPS),
    Own("hashkey", SPOT, EITHER, words("triggerPrice"), ALL),
    # ccxt refuses the types of the broker itself, when it has read the level.
    Own("coinbase", BOTH, ALONE, words("trigger_price"), NONE),
    Own("coinbase", BOTH, BESIDE, words("trigger_price"), ALL),
    Own("coinbase", BOTH, EITHER, words("stop_price"), ALL),
    Own("coinbase", BOTH, EITHER, words("triggerPrice"), ALL),
    Own("coinbase", BOTH, EITHER, words("stopLossPrice"), (*TAKES, "stop market"),
        ours=("stop limit",)),
    Own("coinbase", BOTH, ALONE, words("trigger_price", order_configuration={"x": {}}), ALL),
    Own("coinbase", SWAP, EITHER, words("trigger_price", reduceOnly=True), NONE),
    Own("coinbase", SWAP, EITHER, words("stop_price", reduceOnly=True), NONE),
    Own("coinbase", SWAP, EITHER, words("stopLossPrice", reduceOnly=True), NONE),
    # A market order has no price there, and an older ccxt passes the trigger on.
    Own("gate", SWAP, EITHER, words("triggerPrice"), ("stop limit",)),
    Own("gate", SWAP, EITHER, words("stopLossPrice"), NONE, ours=STOPS),
    Own("gate", SWAP, ALONE, words("takeProfitPrice"), NONE, ours=TAKES),
    Own("gate", SWAP, BESIDE, words("takeProfitPrice"), STOPS, ours=TAKES),
    Own("gate", SWAP, EITHER, words(*CLOSING), ALL),
    Own("gate", SWAP, BESIDE, words("trigger_price"), ("stop limit",)),
    Own("gate", SWAP, ALONE, words("trigger_price"), NONE),
    Own("gate", SWAP, BESIDE, words("trigger_price", initial={"price": "0"}), STOPS),
    Own("gate", SWAP, ALONE, words("trigger_price", "takeProfitPrice"), ("take limit",)),
    Own("gate", SWAP, BESIDE, words(trigger=gate_trigger), ("stop limit",), LIMITS),
    Own("gate", SWAP, ALONE, words(trigger=gate_trigger), NONE, LIMITS),
    Own("gate", SPOT, EITHER, words("trigger_price"), ALL),
    Own("gate", SPOT, EITHER, words("triggerPrice"), ALL),
    # Whatever has a level is a stop there, and takeProfitPrice a take-profit.
    Own("krakenfutures", SWAP, ALONE, words("trigger_price"), NONE),
    Own("krakenfutures", SWAP, BESIDE, words("trigger_price"), STOPS),
    Own("krakenfutures", SWAP, EITHER, words("triggerPrice"), STOPS),
    Own("krakenfutures", SWAP, EITHER, words("stopLossPrice"), STOPS),
    Own("krakenfutures", SWAP, ALONE, words("takeProfitPrice"), TAKES),
    Own("krakenfutures", SWAP, BESIDE, words("takeProfitPrice"), STOPS),
    Own("krakenfutures", SWAP, EITHER, words("triggerPrice", orderType=kraken_type), ALL),
    Own("krakenfutures", SWAP, ALONE, words("trigger_price", orderType=kraken_type), NONE),
    # A level is a STOP there, whatever the type of the broker.
    Own("bitfinex", BOTH, ALONE, words("trigger_price"), NONE),
    Own("bitfinex", BOTH, BESIDE, words("trigger_price"), ("stop market",)),
    Own("bitfinex", BOTH, EITHER, words("triggerPrice"), NONE, ours=STOPS),
    Own("bitfinex", BOTH, ALONE, words("stopLossPrice"), NONE),
    Own("bitfinex", BOTH, ALONE, words("stopLossPrice", price=level), NONE),
    Own("bitfinex", BOTH, BESIDE, words("stopLossPrice"), ("stop market",)),
    Own("bitfinex", BOTH, BESIDE, words("trigger_price", price_aux_limit=limit),
        ("stop market",)),
    Own("bitfinex", BOTH, BESIDE, words("trigger_price", type=stop_type), ("stop market",)),
    Own("bitfinex", BOTH, BESIDE,
        words("trigger_price", type=stop_type, price_aux_limit=limit), STOPS),
    Own("bitfinex", BOTH, ALONE,
        words("trigger_price", type=stop_type, price_aux_limit=limit, price=level), STOPS),
    Own("bitfinex", BOTH, BESIDE,
        words("trigger_price", type=stop_type, price_aux_limit=limit, timeInForce="IOC"), STOPS),
    Own("bitfinex", BOTH, BESIDE, words("trigger_price", timeInForce="IOC"), NONE),
    Own("bitfinex", BOTH, EITHER, words("triggerPrice", timeInForce="FOK"), NONE),
    Own("bitfinex", BOTH, EITHER, words("trigger_price", trailingAmount=5.0), ALL),
    Own("bitfinex", BOTH, BESIDE, words(type=of_take("LIMIT")), TAKES, ours=STOPS),
    Own("bitfinex", BOTH, BESIDE, words(type=of_take("STOP")), NONE, ours=STOPS),
    # The size of a market buy is in money there.
    Own("poloniex", SPOT, ALONE, words("trigger_price"), NONE),
    Own("poloniex", SPOT, BESIDE, words("trigger_price"), ("stop market sell", "stop limit")),
    Own("poloniex", SPOT, BESIDE, words("trigger_price", amount="190"), STOPS),
    Own("poloniex", SPOT, EITHER, words("triggerPrice"), NONE,
        ours=("stop market sell", "stop limit")),
    Own("poloniex", SPOT, ALONE, words("stopLossPrice"), NONE),
    Own("poloniex", SPOT, BESIDE, words("stopLossPrice"), ("stop market sell", "stop limit")),
    Own("poloniex", SWAP, EITHER, words("triggerPrice"), ALL),
    # A stop and a take-profit are told apart by the limit price, and there is none in a
    # market order. ccxt looks for the level in stopPrice first, in ref_price last.
    *(Own("cryptocom", BOTH, EITHER, words(*names),
          ("stop market buy", "stop limit", "take market sell"))
      for names in (("triggerPrice",), ("ref_price",), ("triggerPrice", "stopLossPrice"),
                    ("ref_price", "takeProfitPrice"))),
    Own("cryptocom", BOTH, BESIDE, words("stopLossPrice"), ("take market sell",), ours=STOPS),
    Own("cryptocom", BOTH, BESIDE, words("takeProfitPrice"), ("stop market buy", "stop limit"),
        ours=TAKES),
    Own("cryptocom", BOTH, ALONE, words("stopLossPrice"), NONE, ours=STOPS),
    Own("cryptocom", BOTH, ALONE, words("takeProfitPrice"), NONE, ours=TAKES),
    Own("cryptocom", BOTH, ALONE, words(*CLOSING), STOPS),
    Own("cryptocom", BOTH, ALONE, words("trigger_price"), ALL),
    *(Own("cryptocom", BOTH, beside, params, ("stop market buy", *LIMITS, "take market sell"))
      for beside, params in ((BESIDE, words("triggerPrice", stopPrice=100.0)),
                             (ALONE, words("ref_price", triggerPrice=100.0)))),
    # stopLossPrice makes a limit order that waits for a rise, takeProfitPrice one that waits
    # for a fall. Of triggerPrice ccxt itself asks which of the two it is.
    Own("grvt", SWAP, EITHER, words("stopLossPrice"), ("stop limit buy", "take limit sell")),
    Own("grvt", SWAP, EITHER, words("takeProfitPrice"), ("stop limit sell", "take limit buy")),
    Own("grvt", SWAP, EITHER, words(*CLOSING), ("stop limit buy", "take limit sell")),
    Own("grvt", SWAP, EITHER, words("triggerPrice"), ALL),
    # triggerPrice makes a stop limit order of any other.
    Own("interactivebrokers", BOTH, EITHER, words("triggerPrice"), ("stop limit",)),
    Own("interactivebrokers", BOTH, EITHER, words("triggerPrice", price=limit_or_level), STOPS),
    Own("interactivebrokers", BOTH, EITHER, words("triggerPrice", orderType=ib_type), ALL,
        ours=("stop limit",)),
    Own("interactivebrokers", BOTH, BESIDE, attached(*CLOSING), ("stop limit",)),
    Own("interactivebrokers", BOTH, ALONE, attached(*CLOSING), NONE),
    Own("interactivebrokers", BOTH, ALONE, attached(*CLOSING, orderType=ib_type), ALL),
    *(Own("interactivebrokers", BOTH, ALONE, words("stopLossPrice", **{distance: 5.0}), ALL)
      for distance in ("trailingAmount", "trailingPercent")),
    *(Own("bullish", BOTH, EITHER, words(*names), goes, ours=ours)
      for names, goes, ours in ((("triggerPrice",), NONE, ("stop limit",)),
                                (("triggerPrice", "takeProfitPrice"), ("stop limit",), NONE))),
    Own("bullish", BOTH, EITHER, words("triggerPrice", price=limit_or_level), ("stop market",),
        ours=("stop limit",)),
    Own("bullish", BOTH, EITHER, words("triggerPrice", type="STOP_LIMIT"),
        ("stop market", "take market", "take limit"), ours=("stop limit",)),
    *(Own("bullish", BOTH, ALONE, params, NONE)
      for params in (words("stopLossPrice"), words("takeProfitPrice"),
                     words(*CLOSING, type="STOP_LIMIT"))),
    # Its own name of the level is stopPrice, and that one is there.
    Own("bullish", BOTH, BESIDE, words("stopLossPrice"), ALL),
    Own("bullish", BOTH, ALONE, words("trigger_price"), ALL),
    # ccxt takes any of the names for a stop but takeProfitPrice, and reads that one last.
    Own("dydx", SWAP, EITHER, words("triggerPrice"), ("stop limit",)),
    Own("dydx", SWAP, EITHER, words("triggerPrice", "takeProfitPrice"), ("stop limit",)),
    Own("dydx", SWAP, EITHER, words("stopLossPrice"), NONE, ours=STOPS),
    Own("dydx", SWAP, BESIDE, words("takeProfitPrice"), ("stop limit",), ours=TAKES),
    Own("dydx", SWAP, ALONE, words("takeProfitPrice"), NONE, ours=TAKES),
    Own("dydx", SWAP, ALONE, words(*CLOSING), ("stop limit",)),
    Own("dydx", SWAP, ALONE, words("trigger_price"), NONE),
]

# One for each kind of market and for each of with and without stopPrice.
CASES = [(own, market, beside) for own in OWN_LEVELS
         for market in own.markets for beside in own.beside]


def name_of(case) -> str:
    own, market, beside = case
    asked = Asked("take", "limit", "sell", 1.0, 2.0)
    return "-".join((own.exchange, market, *own.params(asked), *["stopPrice"] * beside))


def params_of(own: Own, beside: bool, o: Asked) -> dict:
    return {**({"stopPrice": o.level} if beside else {}), **own.params(o)}

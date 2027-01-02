"""CCXT live broker for lrvx.

``CcxtBroker`` wraps a ``ccxt.pro`` exchange. Market data flows in
(trades, L2 books, order updates), orders flow out
(``self.market_buy(...)``, ``self.limit_sell(...)``,
``self.stop_market(...)`` from inside the strategy translate into
``create_*_order`` calls on the exchange).

Quick start
-----------

.. code-block:: python

    import asyncio
    import lrvx
    from lrvx.ccxt import CcxtBroker

    class SMA(lrvx.Strategy):
        def __init__(self, symbols):
            super().__init__(symbols)
            self.fast = lrvx.SMA(10)
            self.slow = lrvx.SMA(30)

        def on_trade(self, ctx, trade):
            f = self.fast.update(trade.price)
            s = self.slow.update(trade.price)
            if f is None or s is None:
                return
            if f > s and ctx.is_flat():
                self.market_buy(0.001)
            elif f < s and ctx.is_long():
                self.market_sell(0.001)

    async def main():
        async with CcxtBroker("binance") as broker:
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(SMA([btc]))
            await broker.run(streams=("trades", "book"))

    asyncio.run(main())

What the broker does
--------------------

- ``add_symbol(ccxt_sym)`` calls ``exchange.load_markets()`` once and
  reads ``markets[sym]["precision"]["price"]`` to register the symbol
  in an internal ``lrvx.SymbolRegistry`` with the right tick size.
- ``add_strategy(strategy)`` attaches the strategy to an internal
  ``lrvx.Runner``. The runner's signal callback is wired to
  ``_handle_signal``; emitting a signal from inside the strategy ends
  up in a ``create_*_order`` call on the exchange.
- ``run(streams=...)`` spawns one asyncio task per (symbol × stream)
  pair. ``"trades"`` and ``"book"`` forward into ``runner.on_trade`` /
  ``runner.on_book_snapshot``; ``"bbo"`` forwards ``watch_bids_asks``
  into ``runner.on_book_top``. ``"orders"`` watches the account's order
  updates, on as many streams as the exchange needs for the symbols; the
  broker starts them by itself before it places an order, so it need not
  be named.
- Order updates and fills reach the strategy through the callbacks a
  backtest and paper mode use: ``on_fill(ctx, event)`` for every fill
  (``event.status`` ``"PARTIALLY_FILLED"`` or ``"FILLED"``, and only
  ``on_fill``), ``on_order_update(ctx, event)`` for ``"ACCEPTED"``,
  ``"TRIGGERED"``, ``"CANCELED"``, ``"EXPIRED"`` and ``"REJECTED"``.
  ``event`` is a ``lrvx.OrderEventData``; ``event.order_id`` is the id the
  emit returned, and ``ctx.position`` inside ``on_fill`` counts the fill.
  See "Order updates" below.
- Before ``on_start`` of the strategies the broker calls
  ``fetch_balance()`` and ``fetch_positions()``. For each open position
  on a registered symbol it seeds the runner (``Runner.seed_position``),
  so the strategy reads the position from ``ctx.position`` and
  ``self.position()`` and later fills add to it. After ``on_start`` it
  dispatches ``strategy.on_initial_position(ccxt_sym, qty, avg_price)``.
  The seed is signed (a short is negative; ``qty`` in the callback is
  what the exchange reports). A runner keeps a position per strategy, so
  the seed goes to the one attached strategy that trades the symbol;
  with several, none is seeded and ``on_error`` says so: call
  ``broker.runner.seed_position`` for the one that holds it.
- Stream errors are reported via ``on_error`` and retried with
  exponential backoff (configurable via ``retry_initial_delay``,
  ``retry_max_delay``, ``retry_multiplier``). Delay resets to
  ``retry_initial_delay`` after each successful yield.
- When an orders stream has opened, for the first time or after a failure,
  the broker calls ``fetch_order`` once for every order of the stream it
  tracks, and for every replaced one whose end it has not heard of, so a
  fill or a cancel the exchange does not replay still reaches the
  strategy. The stream does not wait for the answers.

Order types
-----------

Mapped to ccxt's unified ``create_order`` API:

  ``MARKET``                  → ``create_market_<side>_order``, or ``create_order`` with
                                the price of this moment where the exchange needs one:
                                for a spot buy that it counts in money, and on Hyperliquid
  ``LIMIT``                   → ``create_limit_<side>_order``
  ``STOP_MARKET``, ``STOP_LIMIT``, ``TP_MARKET``, ``TP_LIMIT``
                              → ``create_order`` with the type and params the exchange needs
  ``TRAILING_STOP``           → ``create_order(type='market', params=...)`` with
                                ``{'trailingPercent': bps/100}`` when ``trailing_bps`` > 0,
                                else ``{'trailingAmount': offset}`` from ``trailing_offset``
  ``CLOSE_POSITION``          → ``create_order(type='market', params={'reduceOnly': True})``

and to the ``params`` of any of them:

  ``close_position()``        → ``{'reduceOnly': True}``, except on a spot market
  ``tif='ioc'``, ``'fok'``    → ``{'timeInForce': 'IOC'}``, ``{'timeInForce': 'FOK'}``
  ``tif='post_only'``         → ``{'postOnly': True}``
  every order                 → ``{'clientOrderId': ...}``, a new id each time, on the
                                exchanges whose rules for it the broker knows

Signals about an order already placed:

  ``CANCEL``                  → ``cancel_order(ccxt_id, ccxt_sym)``
  ``CANCEL_ALL``              → ``cancel_order`` for every tracked id on this symbol, and for
                                every other open order of it with ``cancel_all="account"``
  ``MODIFY``                  → ``edit_order(ccxt_id, ccxt_sym, type, side, new_qty, new_price)``

The cancel of a stop, take-profit or trailing order that has not triggered
has ``{'trigger': True}`` or ``{'trailing': True}`` as well, on the exchanges
that keep such orders apart. The cancel or modify of one that has triggered
names the order it has placed.

A ``CANCEL`` or ``MODIFY`` signal names an order id and nothing else, so
the symbol, side and type of the call are the ones the order was placed
with. The new price of a modify is the limit price, or the trigger of a
stop-market or take-profit-market order. A stop or take-profit that has not
triggered can be modified on some exchanges, and a trailing order on none;
elsewhere the modify goes to ``on_error``. Where ccxt edits by a cancel and a
new order, the new one gets all the ``params`` of a placement. The new quantity
is what is left to work: where the exchange counts what is filled in the size
of an order, the broker adds it.

One modify of an order is sent at a time. A modify sent while an earlier
modify or cancel of the order has no answer waits for it; of several that
wait, only the last one goes out. A cancel is sent at once and drops the
modify that waits.

A stop, take-profit or trailing order is a different request on each
exchange. Where the broker knows of none that is right, it sends nothing:
``on_error`` gets the reason and the strategy hears ``REJECTED``.
docs/how-to/ccxt-stops.md says which exchange takes what.

To customise per exchange, subclass and override
``order_params(ccxt_sym, sig)``, which returns the ``params`` of every
placement, also of the order that takes the place of a modified one. It
names a trigger ``stopPrice``, and a trailing distance ``callbackRate`` or
``trailingDelta``; the broker writes them the way of the exchange. Params
that name neither get the one of the strategy. A subclass that overrides a
``_place_*`` method itself hands the exchange's answer to
``self._track_order(sym, sig, res)``; an order that skips it cannot be
cancelled or modified.

Order types outside the table dispatch to ``on_error`` as
``UnsupportedOrderType`` and report ``REJECTED`` to the strategy. The
exchange call is skipped.

Order updates
-------------

Every order the exchange reports -- in the answer to a placement or a
cancel, and on the orders stream -- is turned into the events a backtest
produces and handed to ``Runner.on_order_event``:

  ccxt ``status`` ``open``, first time seen      → ``ACCEPTED``  → ``on_order_update``
  ``filled`` grew, order still working           → ``PARTIALLY_FILLED`` → ``on_fill``
  ``filled`` grew, ``closed`` or nothing remains → ``FILLED``    → ``on_fill``
  ``canceled`` / ``expired`` / ``rejected``      → ``CANCELED`` / ``EXPIRED`` / ``REJECTED`` → ``on_order_update``
  a stop, take-profit or trailing order triggered → ``TRIGGERED`` → ``on_order_update``

``TRIGGERED`` is not the end of an order. On most exchanges the order places
an ordinary one with an id of its own then; its fills and its end reach the
strategy as those of the order it emitted, with the same ``order_id``. The
broker knows the ordinary order by the id that the exchange names, or else by
the ``clientOrderId``, or else by its symbol, side, quantity and limit price.
When several may be it, or none is found within half a minute, ``on_error``
says so.

A spot exchange may keep its fee out of the coins bought. The position of the
strategy does not count those: it is 0.999 after 1 BTC was bought for a fee of
0.001 BTC, and ``event.fill_qty`` is 1.0. Where the order does not tell its fee,
the broker asks for the trades of the order, and corrects the position when it
knows, after ``on_fill``. Where nothing tells of it, the log has a warning. What
is left of a position after a sale, and is less than one step, is 0.

A fill that the exchange reports after the end of an order is
``PARTIALLY_FILLED``: it changes the position, the order stays ended.

When a placement is refused by the exchange (``ccxt.ExchangeError`` and its
subclasses) or by the broker before sending (invalid quantity or price,
unsupported order type), ``on_error`` is called, the strategy receives
``REJECTED`` with the reason in ``on_order_update``, and ``Runner.order_closed``
is called for the order. Failed cancels and modifies call ``on_error``
without ending the order; where an edit is a cancel and a new order, the
cancel may have worked, and is reported as ``CANCELED``.

When a placement fails with an unknown outcome (``ccxt.NetworkError``,
including timeouts, or an answer without an order id), the order may be live.
The broker does not send it again. It calls ``on_error`` and looks for the
order, by its ``clientOrderId`` or else by its symbol, side, quantity, price
and time, on the orders stream and in the exchange's lists of open and
finished orders, after each of ``placement_search_delays``. A cancel waits
until the order is found. An order that is found goes on as if the exchange
had answered. One that is in neither list is reported ``REJECTED``. Where the
exchange has not shown both lists in full, or several orders look like the
lost one, no ``REJECTED`` is emitted, and ``on_error`` says that the outcome
is still unknown.

ccxt reports an order's running totals. ``event.fill_qty`` is the
quantity of this fill alone (the growth of ``filled`` since the last
report of the order) and ``event.fill_price`` its price, worked back
from the change in ``average``. An update that changes nothing produces
no event, so the answer to a placement and the stream may both report an
order. The strategy that emitted the order receives its events; an order
the broker did not place (it carries ``order_id`` 0) goes to every
strategy subscribed to its symbol. An update for an order the broker does
not know yet waits for the placements and modifies of its symbol that are
under way: one of their answers may name it. It does not wait for a placement
when its ``clientOrderId`` shows that it is another order. The end of an order
whose modify is under way waits too, since the edit itself may have ended it;
a fill that leaves the order open does not.

The orders stream starts before the first order is placed, whatever
``run(streams=...)`` named: without it a resting order was never
reported filled or closed. Where an exchange has a private stream for each
market type, the first order on a symbol starts the one that hears of it. A
broker that only watches market data opens none, so it needs no credentials.
Until a stream has been checked, the broker also asks about each of its
orders as soon as the exchange has answered the request that placed or
changed it.

Compatibility: a strategy whose ``on_order_update`` takes four arguments,
``(ccxt_sym, status, filled, avg_price)``, the form this broker used to
call, keeps receiving exactly that call for every update on the orders
stream, with a ``DeprecationWarning`` when it is attached. Its
``on_order_update`` is not called with ``(ctx, event)``; its ``on_fill``
is called like any other strategy's.
"""

from __future__ import annotations

import asyncio
import inspect
import logging
import math
import re
import secrets
import sys
import time
import warnings
from collections import OrderedDict
from dataclasses import dataclass, field, replace
from decimal import Decimal
from types import SimpleNamespace
from typing import Any, Callable, Iterable, Mapping, Optional, Union

from . import _ccxt_triggers as _triggers

logger = logging.getLogger(__name__)

# ccxt's three `exchange.precisionMode` values. Mirrored here as plain
# ints (rather than imported) so this module keeps working without
# ccxt installed -- `ccxt.pro` itself is only imported lazily, inside
# `_ensure_exchange`, for exactly that reason. Stable across every
# ccxt language port; see ccxt's `Exchange` base class.
_DECIMAL_PLACES = 2
_SIGNIFICANT_DIGITS = 3
_TICK_SIZE = 4


# ── Helpers ────────────────────────────────────────────────────────────


def _ccxt_ts_ns(t: Any) -> int:
    """Convert a ccxt object's millisecond timestamp to nanoseconds.

    Some exchanges emit updates without a ``timestamp`` field; fall
    back to wall clock so downstream code never sees a zero ts.
    """
    ts_ms = t.get("timestamp") if isinstance(t, dict) else None
    if ts_ms:
        return int(ts_ms) * 1_000_000
    return time.time_ns()


def _trade_is_buy(t: Mapping[str, Any]) -> bool:
    return (t.get("side") or "").lower() == "buy"


def _fees_of(told: Mapping[str, Any]) -> list:
    """The fees of an order or a trade, or none if their currency is not told."""
    fees = [fee for fee in told.get("fees") or [told.get("fee")]
            if isinstance(fee, Mapping) and fee.get("cost") is not None]
    return fees if all(fee.get("currency") for fee in fees) else []


def _fee_in_coin(o: Mapping[str, Any], coin: set, filled: float, before: float,
                 fee_before: Optional[float]) -> Optional[float]:
    """How much of ``coin`` the exchange has kept of the ``filled`` of an order,
    or None where ``o`` does not say. What it says may be of the last fill alone:
    that is added to ``fee_before``, the fee of the ``before`` filled earlier."""
    def in_coin(fees: list) -> float:
        return sum(float(fee["cost"]) for fee in fees if fee["currency"] in coin)

    trades = [t for t in o.get("trades") or () if isinstance(t, Mapping)]
    info = o.get("info")
    info = info if isinstance(info, Mapping) else {}
    if trades and all(map(_fees_of, trades)):
        size = sum(float(t.get("amount") or 0.0) for t in trades)
        fee = sum(in_coin(_fees_of(t)) for t in trades)
    elif not _fees_of(o) or "fee_usd_equiv" in info:
        # Kraken streams what the fee is worth in dollars, whatever it is paid in.
        return None
    else:
        fee = in_coin(_fees_of(o))
        # An execution report, on Binance and its like: "n" is the fee and "l"
        # the size of this one fill.
        size = float(info["l"]) if "l" in info and "n" in info else filled
    if math.isclose(size, filled, rel_tol=1e-9):
        return fee
    if fee_before is not None and math.isclose(size, filled - before, rel_tol=1e-6):
        return fee_before + fee
    return None


def _precision_step(raw: Any, precision_mode: Optional[int] = None) -> Optional[float]:
    """Resolve one ccxt ``precision.*`` entry (``price`` or ``amount``)
    to a step size, using ``exchange.precisionMode`` to disambiguate
    when the caller has it.

    ccxt exposes three incompatible conventions for this field
    (``ccxt.DECIMAL_PLACES``, ``ccxt.SIGNIFICANT_DIGITS``,
    ``ccxt.TICK_SIZE``) and does not normalise them; which one a given
    exchange uses is exactly what ``exchange.precisionMode`` says.
    Without it, this used to guess "values >= 1 are a digit count" --
    which is correct for ``DECIMAL_PLACES`` but silently wrong by
    10x-10^11x for a ``TICK_SIZE`` exchange whose tick happens to be
    >= 1 (a $1, $2, $5, $10 tick is common on options and inverse
    futures). Also refuses a non-integer "digit count" (``2.5``)
    instead of truncating it, since that value can only be honest
    under ``TICK_SIZE`` -- the same ambiguity in miniature.
    """
    if raw is None:
        return None
    try:
        v = float(raw)
    except (TypeError, ValueError):
        return None
    if v <= 0:
        return None

    if precision_mode == _TICK_SIZE:
        return v
    if precision_mode in (_DECIMAL_PLACES, _SIGNIFICANT_DIGITS):
        if v != int(v):
            return None
        return 10.0 ** -int(v)

    # No precisionMode available -- fall back to the previous
    # heuristic (values >= 1 read as a decimal-digit count, values < 1
    # read as the tick itself), but validated: a non-integer "digit
    # count" no longer gets silently truncated.
    if v >= 1:
        if v != int(v):
            return None
        return 10.0 ** -int(v)
    return v


def _market_tick_size(market: Mapping[str, Any], precision_mode: Optional[int] = None) -> float:
    """Extract a tick size from a ccxt ``market`` dict. Falls back to
    0.01 if the ``precision.price`` field is missing or does not
    parse under :func:`_precision_step`."""
    p = market.get("precision") or {}
    step = _precision_step(p.get("price"), precision_mode)
    return step if step is not None else 0.01


def _precision_digits(step: Optional[float]) -> int:
    """Decimal digit count implied by a step/tick size -- the inverse
    of the ``DECIMAL_PLACES`` branch of :func:`_precision_step` --
    e.g. ``0.001`` -> 3, ``1e-8`` -> 8, ``1.0`` -> 0. Feeds the
    market-data recorder's ``price_precision`` / ``qty_precision``
    fields from the tick this adapter actually resolved and
    registered, rather than a hardcoded guess."""
    if step is None or step <= 0:
        return 0
    if step >= 1:
        return 0
    digits = round(-math.log10(step))
    return max(0, digits)


class UnsupportedOrderType(RuntimeError):
    """Raised when a strategy emits an order type the adapter can't route."""


# The ccxt `type` each signal type is placed with (see the _place_* methods).
_CCXT_ORDER_TYPE = {
    "MARKET": "market",
    "LIMIT": "limit",
    "STOP_MARKET": "stop_market",
    "STOP_LIMIT": "stop_limit",
    "TP_MARKET": "take_profit_market",
    "TP_LIMIT": "take_profit_limit",
    "TRAILING_STOP": "trailing_stop_market",
    "CLOSE_POSITION": "market",
}

# ccxt's unified statuses for an order that will not trade again.
_TERMINAL_ORDER_STATUSES = frozenset({"closed", "canceled", "expired", "rejected"})

# The order-event status each of ccxt's terminal statuses other than
# "closed" is reported as. "closed" is the last fill, not a status of its own.
_ENDED_WITHOUT_FILL = {"canceled": "CANCELED", "expired": "EXPIRED", "rejected": "REJECTED"}

# The lrvx order type name (as OrderEventData.order_type spells it) of a
# ccxt `type`, for an order the broker did not place.
_LRVX_ORDER_TYPE = {
    "market": "market",
    "limit": "limit",
    "stop_market": "stop_market",
    "stop_limit": "stop_limit",
    "take_profit_market": "tp_market",
    "take_profit_limit": "tp_limit",
    "trailing_stop_market": "trailing_stop",
}

# How many finished ccxt order ids are remembered, so a late repeat of an
# order's last update is not reported twice.
_FINISHED_ORDERS_KEPT = 4096

# How many replaced and cancelled orders, the latest ones, are asked about at a
# time. There are many where the orders stream does not tell of their end.
_ENDED_ORDERS_ASKED = 100

# Types with a trigger and no limit price.
_TRIGGER_AT_MARKET_TYPES = frozenset(
    {"stop_market", "take_profit_market", "trailing_stop_market"})

# Types that wait for a trigger price.
_TRIGGER_TYPES = frozenset({"STOP_MARKET", "STOP_LIMIT", "TP_MARKET", "TP_LIMIT"})
_CONDITIONAL_TYPES = _TRIGGER_TYPES | {"TRAILING_STOP"}

# The ``params`` that make ccxt send any order as a conditional one. The last
# two say that it closes a position.
_CLOSING_TRIGGER_PARAMS = ("stopLossPrice", "takeProfitPrice")
_TRIGGER_PARAMS = ("triggerPrice", "stopPrice") + _CLOSING_TRIGGER_PARAMS

# What an edit has to say again on the exchanges whose own edit_order sends the
# whole order, a cancel and a new one or a modify that restates every term: a
# flag left out of it is off. The others keep the flags of an order they
# amend, and some refuse a parameter the amend does not have.
_POST_ONLY = {"postOnly": True}
_EDIT_POST_ONLY = {
    # Its edit also copies the params into the request as they are.
    "bingx": {"timeInForce": "PostOnly"},
    "bitfinex": _POST_ONLY,
    "bullish": _POST_ONLY,
    "derive": _POST_ONLY,
    "hyperliquid": _POST_ONLY,
    "kraken": _POST_ONLY,
    "modetrade": _POST_ONLY,
    "nado": _POST_ONLY,
    "poloniex": _POST_ONLY,
    "upbit": _POST_ONLY,
    "woofipro": _POST_ONLY,
}
_EDIT_REDUCE_ONLY = frozenset({"bingx", "bitfinex", "derive", "hyperliquid", "nado"})

# The same for the spot markets of exchanges that amend their derivatives.
_SPOT_EDIT_POST_ONLY = {"binance": _POST_ONLY, "binanceus": _POST_ONLY}

# Exchanges whose edit replaces a spot order and has no field for post-only.
_SPOT_EDIT_LOSES_POST_ONLY = frozenset({"bitget", "bitstamp", "foxbit"})

# The second names that ccxt before 4.5.60 has for some exchanges. The tables
# here and in _ccxt_triggers have the first ones.
_SECOND_NAMES = {"coinbaseadvanced": "coinbase", "gateio": "gate", "huobi": "htx"}

# Exchanges that amend an order in place and count what is filled already in
# its size, by their own documentation. The others get the size as what is left
# to work: a new order takes it so, and where the documentation does not say,
# the order may come out smaller than asked for, never larger.
_EDIT_SIZE_INCLUDES_FILLED = frozenset({
    "binancecoinm", "binanceusdm", "bitmex", "bitvavo", "blofin", "bybit", "bybiteu",
    "bybitid", "coinbase", "coinex", "delta", "deribit", "gate", "gateeu", "kraken",
    "lighter", "myokx", "okx", "okxus",
})

# The same for the derivatives of exchanges that replace a spot order.
_SWAP_EDIT_SIZE_INCLUDES_FILLED = frozenset({"binance"})

# How the ``clientOrderId`` the broker gives an order begins, on the exchanges
# whose rules for it are known; 16 hex digits follow, 32 after "0x". The rest get
# none: an id of the wrong form would have every order refused.
_CLIENT_ID_PREFIX = {
    **dict.fromkeys((
        "binance", "binancecoinm", "binanceus", "binanceusdm", "bitget", "bybit", "bybiteu",
        "bybitid", "coinbase", "htx", "kraken", "krakenfutures", "kucoin", "kucoinfutures",
        "myokx", "okx", "okxus", "phemex", "whitebit"), "lx"),
    "gate": "t-lx",
    "gateeu": "t-lx",
    "hyperliquid": "0x",
}

# What a market buy on a spot market is counted in where that is money and not
# coins, and how ccxt is told of it: by the price, and it multiplies itself
# ("price"), by the sum in the place of the size ("amount"), or by the sum under
# this name in the params. Bitget and Bybit: see _way_to_size. To give a price to
# another exchange makes a sum of an exact size on Binance, MEXC, WOO X, BingX,
# Phemex, Aster and Bit2Me, and Deepcoin refuses it.
_SPOT_BUY_BY_SUM = {
    **dict.fromkeys((
        "bithumb", "bittrade", "coinbase", "gate", "gateeu", "htx", "lbank", "poloniex",
        "upbit", "xt"), "price"),
    "bitopro": "amount",
    "coincheck": "market_buy_amount",
    "luno": "amount",
    "toobit": "cost",
}

# Where every market order needs a price and is still counted in coins. ccxt makes
# a limit order far beyond it for Hyperliquid; Mudrex wants one and ignores it.
_PRICED_BUT_IN_COINS = frozenset({"hyperliquid", "mudrex"})

_BYBIT = frozenset({"bybit", "bybiteu", "bybitid"})

# The ``params`` in which the exchanges themselves are given the sum, or are told
# that the size is one. An order with one of them goes out as it is.
_SUM_PARAMS = ("quoteOrderQty", "quoteQty", "market_buy_amount", "counter_volume", "marketUnit")

# Those of them whose orders stream tells in money, or does not say in what, how
# much of a market buy is filled. fetch_order tells it in coins.
_BUY_IS_ASKED_ABOUT = frozenset({"htx", "lbank", "xt"})

# Where the answer itself has what is filled, in coins and in money, and ccxt
# leaves it out or takes one for the other.
_FILLED_IN_INFO = {
    **dict.fromkeys(("bithumb", "upbit"), ("executed_volume", "executed_funds")),
    "poloniex": ("filledQuantity", "filledAmount"),
}

# Those of them that do not name a stop, a take-profit or a trailing order by it
# in their answers.
_NO_CLIENT_ID_OF_CONDITIONAL = frozenset({"gate", "gateeu", "myokx", "okx", "okxus"})

# The ``params`` by which ccxt lets a user name an order: its own and those of
# the exchanges.
_CLIENT_ID_PARAMS = (
    "clientOrderId", "client_order_id", "newClientOrderId", "clientAlgoId", "clientOid",
    "clOrdId", "clOrdID", "cl_ord_id", "cliOrdId", "client-order-id", "orderLinkId",
    "client_id", "text",
)

# What lists the orders that are over, best first: the first group the exchange
# has all of. ccxt says 'emulated' of a list it filters out of another one, and
# leaves the expired orders out of it.
_FINISHED_LISTS = (
    ("fetchCanceledAndClosedOrders",),
    ("fetchClosedOrders", "fetchCanceledOrders"),
    ("fetchOrders",),
    ("fetchClosedOrders",),
)
_LIST_METHODS = {
    "fetchOpenOrders": "fetch_open_orders",
    "fetchCanceledAndClosedOrders": "fetch_canceled_and_closed_orders",
    "fetchClosedOrders": "fetch_closed_orders",
    "fetchCanceledOrders": "fetch_canceled_orders",
    "fetchOrders": "fetch_orders",
}

# No exchange shows fewer orders than this in one answer if it has more.
_SMALLEST_PAGE = 20

# How many orders that it has not placed the broker names in one message, and
# how many pages of them it cancels at a time.
_OTHERS_NAMED = 10
_MOST_PAGES = 50

# With these as its default type an exchange gives the balance of the account its
# contracts are traded from.
_CONTRACT_TYPES = ("swap", "future", "delivery", "option")

# Exchanges where fetch_positions() without a symbol leaves out contracts that are
# not margined in USDT, or those margined in the coin.
_POSITIONS_LEFT_OUT = frozenset({
    "binance", "bingx", "bitget", "bybit", "bybiteu", "bybitid", "gate", "gateeu", "htx", "phemex",
    "xt",
})

# After a stop(), run() takes the account for right if it asks this many times,
# this many seconds apart, and always gets another position than the strategies
# hold. An exchange may tell of a fill in the position before the order has it,
# or the other way round.
_POSITIONS_COMPARED_TIMES = 6
_POSITIONS_COMPARED_EVERY = 1.0

# For how long a list may show an order after its cancel was answered, in seconds.
_LIST_IS_LATE = 1.0

# How much earlier than it was sent an order may have been created, in ms: the
# clocks of the exchange and of this machine differ.
_CLOCK_SKEW_MS = 10_000

# Signals that act on existing orders rather than placing a new one.
_NON_PLACEMENT_ORDER_TYPES = frozenset({"CANCEL", "CANCEL_ALL", "MODIFY"})

# Exception class names from ccxt's base hierarchy, used when ccxt is not
# installed (or when tests inject fake exchange errors without importing it).
_CCXT_NETWORK_ERROR_NAMES = frozenset({
    "NetworkError",
    "DDoSProtection",
    "RateLimitExceeded",
    "ExchangeNotAvailable",
    "OnMaintenance",
    "InvalidNonce",
    "ChecksumError",
    "RequestTimeout",
})

_CCXT_EXCHANGE_ERROR_NAMES = frozenset({
    "ExchangeError",
    "AuthenticationError",
    "PermissionDenied",
    "AccountNotEnabled",
    "AccountSuspended",
    "ArgumentsRequired",
    "BadRequest",
    "BadSymbol",
    "OperationRejected",
    "NoChange",
    "MarginModeAlreadySet",
    "MarketClosed",
    "ManualInteractionNeeded",
    "RestrictedLocation",
    "InsufficientFunds",
    "InvalidAddress",
    "AddressPending",
    "InvalidOrder",
    "OrderNotFound",
    "OrderNotCached",
    "OrderImmediatelyFillable",
    "OrderNotFillable",
    "DuplicateOrderId",
    "ContractUnavailable",
    "NotSupported",
    "InvalidProxySettings",
    "ExchangeClosedByUser",
})


def _ccxt_error_class(name: str) -> Optional[type]:
    try:
        import ccxt  # type: ignore
    except ImportError:
        return None
    cls = getattr(ccxt, name, None)
    return cls if isinstance(cls, type) else None


def _plain(size: float) -> str:
    return f"{Decimal(str(size)).normalize():f}"


def _total_of(balance: Mapping[str, Any], coin: Optional[str]) -> float:
    """What the account has of the coin, with what its open orders hold."""
    of_coin = balance.get(coin) or {}
    total = of_coin.get("total")
    if total is None:
        total = (of_coin.get("free") or 0.0) + (of_coin.get("used") or 0.0)
    return float(total)


def _signed_size(pos: Mapping[str, Any], qty: float) -> float:
    """ccxt reports the size of a position in ``contracts`` and its direction in
    ``side``; some exchanges sign the size instead."""
    return -abs(qty) if str(pos.get("side") or "").lower() == "short" else qty


def _is_network_error(exc: BaseException) -> bool:
    if isinstance(exc, (TimeoutError, asyncio.TimeoutError)):
        return True
    net_cls = _ccxt_error_class("NetworkError")
    if net_cls is not None and isinstance(exc, net_cls):
        return True
    return any(cls.__name__ in _CCXT_NETWORK_ERROR_NAMES for cls in type(exc).__mro__)


def _is_exchange_error(exc: BaseException) -> bool:
    if _is_network_error(exc):
        return False
    ex_cls = _ccxt_error_class("ExchangeError")
    if ex_cls is not None and isinstance(exc, ex_cls):
        return True
    return any(cls.__name__ in _CCXT_EXCHANGE_ERROR_NAMES for cls in type(exc).__mro__)


def _is_order_not_found(exc: BaseException) -> bool:
    return any(cls.__name__ == "OrderNotFound" for cls in type(exc).__mro__)


class _PreSendValidationError(ValueError):
    """Raised by CcxtBroker's pre-send checks before calling the exchange."""


class _CancelledUnsent(Exception):
    """The strategy has cancelled an order that was not sent yet."""


def _is_placement_refusal(exc: BaseException) -> bool:
    return (
        isinstance(exc, (_PreSendValidationError, UnsupportedOrderType, _triggers.TriggerRefused))
        or _is_exchange_error(exc)
    )


def _name_of_signal(sig: Any) -> str:
    order_type = (getattr(sig, "order_type", "") or "").upper()
    if order_type == "CANCEL_ALL":
        return order_type
    link = "of order" if order_type in _NON_PLACEMENT_ORDER_TYPES else "order"
    return f"{order_type} {link} {int(getattr(sig, 'order_id', 0) or 0)}"


def _only_reduces(sig: Any) -> bool:
    """Whether what ``sig`` asks for cannot add to a position."""
    order_type = (getattr(sig, "order_type", "") or "").upper()
    return (order_type in ("CANCEL", "CANCEL_ALL", "CLOSE_POSITION")
            or bool(getattr(sig, "reduce_only", False)))


class _SignalAsModified:
    """The signal an order was placed with, at the prices and the size the
    order has now."""

    def __init__(self, signal: Any, **changed: Any) -> None:
        self._signal = signal._signal if isinstance(signal, _SignalAsModified) else signal
        self.__dict__.update(changed)

    def __getattr__(self, name: str) -> Any:
        return getattr(self._signal, name)


@dataclass
class _PlacedOrder:
    symbol: Optional[str]
    side: str
    # The kind of the order. The type it is sent with may be another one.
    ccxt_type: str
    trigger_price: float
    signal: Any = None
    # What it was placed with, where that came from _ccxt_triggers.
    request: Optional[_triggers.Request] = None


@dataclass
class _PendingPlacement:
    """An order sent to the exchange whose id there is not known yet: its
    placement has not answered, or has failed and may have worked all the same.

    A cancel for it has no exchange id to refer to, so it is remembered here
    and sent once the id is known.
    """

    lrvx_id: int
    symbol: Optional[str]
    signal: Any
    sent_ms: float
    cancel_requested: bool = False
    # Set by _track_order from the answer: "tracked" (on the book with an
    # id), "finished" (already done) or "no_id" (the answer named no order).
    # Still None after the placement when a subclass did not call it.
    answer: Optional[str] = None
    # The clientOrderId it was sent with, and whether the exchange is sure to
    # give it back.
    client_id: Optional[str] = None
    echoed: bool = False
    # The params it was sent with.
    params: Mapping[str, Any] = field(default_factory=dict)
    # The same with its type and price, where they came from _ccxt_triggers.
    request: Optional[_triggers.Request] = None
    # What a market buy is to spend, where the exchange is told that in the place
    # of the size.
    to_spend: Optional[float] = None
    # Why nobody knows whether the order was placed. None while the placement
    # runs, and again once the order is found.
    doubt: Optional[str] = None


@dataclass
class _RunningEdit:
    """An edit of an exchange order that has not answered yet.

    Until it does, nobody knows whether a "canceled" of the order is its end
    or the first half of its replacement, nor whose order a new id is.
    """

    symbol: Optional[str]
    cancel_requested: bool = False


@dataclass
class _OrderRequests:
    """The edit and the cancels of one order that have not answered yet, and
    the modify that goes out after them."""

    running: int = 0
    waiting: Any = None
    # Result: True when it is the turn of ``waiting``, False when a later
    # modify or a cancel has taken its place.
    turn: Optional[asyncio.Future] = None


@dataclass
class _Condition:
    """What a conditional order was placed with, and what came of it.

    When it triggers, most exchanges place an ordinary order with an id of its
    own. The broker knows both as one, by the id the conditional order has.
    """

    quantity: float
    # 0 where the order it places is a market one.
    limit_price: float = 0.0
    # What some exchanges want with a market one, and may show as its limit price.
    worst_price: float = 0.0
    client_id: Optional[str] = None
    trailing: bool = False
    # Sent as a stop loss or a take profit, which HTX keeps in another place.
    closing: bool = False
    triggered: bool = False
    # The id of the ordinary order.
    placed_id: Optional[str] = None
    # The whole size of that one after an edit of it, the part filled before
    # included. The exchange goes on showing the conditional order with its own.
    resized: Optional[float] = None
    # That order was taken for it by its fields: the exchange has not said so.
    guessed: bool = False
    # A cancel that came before that id.
    cancel_requested: bool = False
    # More than one order may be it, and none is taken for it by its fields.
    ambiguous: bool = False
    # on_error has been told that the id is not known.
    told: bool = False


@dataclass
class _OrderProgress:
    """What has been reported of one exchange order so far."""

    lrvx_id: int
    symbol: Optional[str]
    side: str
    order_type: str
    filled: float = 0.0
    cost: float = 0.0
    accepted: bool = False
    # The strategy has been told of its end, or an edit has put another order
    # in its place: only a fill of it is still news.
    over: bool = False
    # An edit has put another order in its place, or a cancel was answered with
    # no word of what is filled, and the exchange has not told of its end: a
    # fill of it may have been missed.
    end_unknown: bool = False
    condition: Optional[_Condition] = None
    # See _PendingPlacement. What ccxt calls the size and the rest of such an
    # order may be money.
    to_spend: Optional[float] = None
    # Of a spot order: what the exchange has kept of the coin itself as its fee
    # of the first ``fee_filled``, and how much of it the position counts. The
    # first ``fee_from`` is in the position with no regard to its fee.
    fee: float = 0.0
    fee_filled: float = 0.0
    fee_from: float = 0.0
    fee_counted: float = 0.0

    def count_fee(self) -> float:
        """What the position does not count of the fee yet. It does from now on."""
        new = self.fee_filled - self.fee_from
        fee = self.fee * new / self.fee_filled if new > 0 else 0.0
        # Rounded up, so that the position is never more than the account has.
        fee = math.ceil(round(fee * 1e8, 4)) / 1e8
        uncounted, self.fee_counted = round(fee - self.fee_counted, 8), fee
        return uncounted

    def fee_is_known(self) -> bool:
        return max(self.fee_filled, self.fee_from) >= self.filled - 1e-12


class _TradesHeard:
    """The last trades heard of one symbol.

    Some exchanges, Hyperliquid and Bitget among them, begin every subscription
    with the last trades, and ccxt hands them over as new ones after each
    reconnect. A connection can be lost without an error that the broker sees,
    so a trade sent again is told by what it is.
    """

    def __init__(self) -> None:
        self._heard: dict = {}
        self._kept = _TRADES_KEPT

    @staticmethod
    def _has_id(t: Mapping[str, Any]) -> bool:
        """False for an id that ccxt has made of the time, side, amount and price
        (create_ccxt_trade_id, MEXC futures): equal trades have the same one."""
        return t.get("id") is not None and not str(t["id"]).startswith(f"{t.get('timestamp')}-")

    def take(self, trades: Iterable[Mapping[str, Any]]) -> list:
        """The trades of one answer that no answer before had."""
        # An id alone is not enough: on some exchanges the trades of one event
        # share it. For the same reason an answer is not compared with itself.
        named = [((t["id"], t.get("timestamp"), t.get("price"), t.get("amount"), t.get("side"))
                  if self._has_id(t) else None, t)
                 for t in trades]
        new = [t for name, t in named if name is None or name not in self._heard]
        self._heard.update((name, None) for name, _ in named if name is not None)
        # Twice the answer: one that begins with the newest trade puts that one
        # where it is forgotten first, and the next answer may still have it.
        self._kept = max(self._kept, 2 * len(named))
        while len(self._heard) > self._kept:
            del self._heard[next(iter(self._heard))]
        return new


@dataclass
class _CoinFees:
    """The fees that were taken off a position in a spot symbol since it was
    opened, and whether any of it has been closed.

    The exchange may fill the order that closes it in parts. What a part has left
    is remembered until a fill of another order, and the next part goes on from it:
    the position after an order does not depend on how the order was split. The
    position trackers do the same with ``baseFee`` (coin_fees.h)."""

    total: float = 0.0
    reduced: bool = False
    closed: bool = False
    dropped: float = 0.0
    # Of the order that was filled last.
    order_id: int = 0
    order_fees: float = 0.0

    def settle(self, order_id: int, held: float, fill: float, fee: float,
               is_below_step: Callable[[float], bool]) -> float:
        """What is left of ``held`` after a signed fill of the order and its fee."""
        same = order_id == self.order_id
        if fill and not same:
            if self.closed:
                self.total, self.reduced, self.closed, self.dropped = 0.0, False, False, 0.0
            self.order_id, self.order_fees = order_id, 0.0
        traded = round(held + self.dropped + fill, 8)
        left = round(traded - fee, 8)
        self.total = round(self.total + fee, 8)
        self.reduced = self.reduced or held * fill < 0
        # Closed when the fills make it 0, with the fees or without them, and when
        # what is left of it is less than one step.
        self.closed = bool(
            not left or not round(traded + self.order_fees, 8)
            or self.total and (not round(left + self.total, 8)
                               or self.reduced and is_below_step(abs(left))))
        if same or fill:
            self.order_fees = round(self.order_fees + fee, 8)
        self.dropped = left if self.closed else 0.0
        return 0.0 if self.closed else left


@dataclass
class _OrdersStream:
    """One subscription to the account's orders."""

    # What watch_orders is called with (see _orders_stream_args).
    args: tuple
    # It tells of the conditional orders, and of them alone.
    conditional: bool = False
    task: Any = None
    # The number of the last check of its orders, as _orders_checks counts them.
    # None while it is being opened, for the first time or after a failure: what
    # happens to an order then may not arrive on it.
    check: Optional[int] = None
    # The tasks that ask the exchange about its orders, in the order they take
    # their turn, and the (ccxt symbol, ccxt id) each asks about.
    questions: dict = field(default_factory=dict)
    # The tasks that search for orders whose placement failed, and those that
    # find out whether a conditional order has placed another one.
    searches: set = field(default_factory=set)

    def cancel_questions(self) -> None:
        for question in self.questions:
            question.cancel()


def _is_conditional(sig: Any, params: Mapping[str, Any]) -> bool:
    return ((getattr(sig, "order_type", "") or "").upper() in _CONDITIONAL_TYPES
            or any(params.get(key) is not None for key in _TRIGGER_PARAMS))


def _raw_value(o: Mapping[str, Any], fields: Iterable) -> str:
    """The first of the ``fields`` that has a value in the exchange's own answer,
    or in a part of it. An empty string and a zero are no value."""
    info = o.get("info")
    if not isinstance(info, Mapping):
        return ""
    for part in (info, *(value for value in info.values() if isinstance(value, Mapping))):
        for name in fields:
            value = str(part.get(name) or "")
            if value.strip("0."):
                return value
    return ""


def _client_id_of(o: Mapping[str, Any]) -> str:
    return str(o.get("clientOrderId") or "")


def _client_id_in(params: Mapping[str, Any]) -> Optional[str]:
    return next((str(params[key]) for key in _CLIENT_ID_PARAMS if params.get(key)), None)


def _limit_price(sig: Any) -> float:
    """The limit price of ``sig``, 0 for an order that goes out at the market."""
    limit = "LIMIT" in (getattr(sig, "order_type", "") or "").upper()
    return float(getattr(sig, "price", 0.0) or 0.0) if limit else 0.0


def _worst_price(request: Optional[_triggers.Request]) -> float:
    return float(request.price or 0.0) if request is not None else 0.0


def _tells_whose(client_id: str) -> bool:
    """Kraken's orders stream puts a number of another meaning, usually 0, in
    the place of the client order id."""
    return bool(client_id) and not client_id.isdigit()


def _id_after_edit(ccxt_id: str, res: Any) -> str:
    """The exchange's id of the order ``ccxt_id`` after an edit answered with
    ``res``. Kraken answers with the id of the amendment, which ccxt puts in
    ``id``; the order keeps its own."""
    new_id = (res.get("id") if isinstance(res, dict) else None) or ccxt_id
    info = res.get("info") if isinstance(res, dict) else None
    if isinstance(info, Mapping) and info.get("amend_id") == new_id:
        return ccxt_id
    return str(new_id)


def _uta_of(options: Mapping[str, Any]) -> Optional[bool]:
    """Whether ccxt reads there that a Bitget account is a unified one, None if
    they say nothing of it."""
    uta = options.get("uta")
    if uta is None:
        uta = options.get("defaultUta")
    return None if uta is None else bool(uta)


def _takes_legacy_order_update(strategy: Any) -> bool:
    """True for a strategy whose ``on_order_update`` has the four-argument
    form ``(ccxt_sym, status, filled, avg_price)`` this broker used to call,
    not ``lrvx.Strategy``'s ``(ctx, event)``.

    Judged on the bound callable, by the positional arguments it requires:
    exactly four. A parameter with a default is optional, so
    ``on_order_update(self, ctx, event, a=1, b=2)`` requires two and is the
    new form; ``*args`` and keyword-only parameters do not count either.
    """
    fn = getattr(strategy, "on_order_update", None)
    if fn is None or not callable(fn):
        return False
    try:
        params = list(inspect.signature(fn).parameters.values())
    except (TypeError, ValueError):
        # A built-in with no signature: lrvx.Strategy's own method.
        return False
    required = [p for p in params
                if p.kind in (p.POSITIONAL_ONLY, p.POSITIONAL_OR_KEYWORD)
                and p.default is p.empty]
    return len(required) == 4


# Per-exchange override for ccxt's order-book depth. ccxt.pro's default
# for bitget USDT-FUTURES is `books50`, which the venue rejects with
# error 30016 (`books15` / `books5` only). Other exchanges use ccxt's
# own default when not listed here.
_BOOK_DEPTH_OVERRIDE = {
    "bitget": 15,
}

# Per-exchange ``params`` for ``fetch_order``. On a Bybit unified account
# ccxt raises ArgumentsRequired without sending anything unless the caller
# acknowledges that only the last 500 orders can be asked for.
_FETCH_ORDER_PARAMS = {
    "bybit": {"acknowledged": True},
    "bybiteu": {"acknowledged": True},
    "bybitid": {"acknowledged": True},
}

# Exchanges with a private stream for each market type, which ccxt chooses by
# the symbol: without one it refuses, or listens to ``defaultType`` alone.
_ORDERS_STREAM_BY_SYMBOL = frozenset({
    "aster", "binance", "binancecoinm", "binanceus", "binanceusdm", "bingx", "bitget",
    "bitstamp", "bitvavo", "cex", "coinbaseexchange", "kucoin", "kucoinfutures", "mexc",
    "phemex", "weex", "whitebit",
})

# The same, but watched by symbol they lose updates: gate and xt answer with the
# last few whatever their symbol, htx subscribes to the first symbol only, and
# on hitbtc ccxt hands over nothing. They are watched by the market type, which
# ccxt takes from ``params``.
_ORDERS_STREAM_BY_MARKET_TYPE = frozenset({"gate", "gateeu", "hitbtc", "htx", "xt"})

# How many orders the exchange is asked about at the same time.
_ORDERS_ASKED_AT_ONCE = 5

# Seconds before each question about the trades of an order, for its fee. The
# orders stream may tell of it first, and a new trade is not listed at once.
_FEE_ASKED_AFTER = (0.25, 1.0, 3.0, 10.0)

# Seconds before each question about a market buy on _BUY_IS_ASKED_ABOUT, from the
# first word of it on the orders stream until its end.
_BUY_ASKED_AFTER = (0.0, 0.25, 1.0, 3.0, 10.0)

# Seconds between the first two questions about a market order that close()
# waits for. Each pause after it is twice as long.
_MARKET_ORDER_ASKED_AGAIN = 0.25

# Exchanges that keep conditional orders apart, on which ccxt cancels one, and
# asks about it, only with ``trigger`` in the params: on all their markets, on
# the contracts alone, on spot alone. The others get no such parameter: ccxt
# would send it to them as it is.
_CONDITIONAL_APART = frozenset({
    "bitget", "deepcoin", "derive", "dydx", "gate", "gateeu", "modetrade", "myokx", "nado",
    "okcoin", "okx", "okxus", "pacifica", "woo", "woofipro",
})
_CONDITIONAL_APART_ON_CONTRACTS = frozenset({
    "binance", "binancecoinm", "binanceusdm", "blofin", "bydfi", "hashkey", "htx", "mexc",
    "weex", "xt",
})
_CONDITIONAL_APART_ON_SPOT = frozenset({
    "bybit", "bybiteu", "bybitid", "exmo", "kucoin", "poloniex",
})

# Those of them that want ``trailing`` instead for a trailing stop.
_TRAILING_APART = frozenset({"bitget", "htx", "myokx", "okx", "okxus", "xt"})

# The lists of waiting conditional orders, where there is more than the one that
# ccxt gives with ``trigger``: the ``params`` of each, and those that cancel an
# order of it.
_OKX_CONDITIONAL_LISTS = (
    *(({"trigger": True, "ordType": kind}, {"trigger": True})
      for kind in ("trigger", "conditional", "oco")),
    ({"trailing": True}, {"trailing": True}),
)
_HTX_CONDITIONAL_LISTS = tuple(
    ({kind: True}, {kind: True}) for kind in ("trigger", "stopLossTakeProfit", "trailing"))
_CONDITIONAL_LISTS = dict.fromkeys(("myokx", "okx", "okxus"), _OKX_CONDITIONAL_LISTS)
_CONDITIONAL_LISTS_ON_CONTRACTS = {
    "bitget": (
        ({"trigger": True}, {"trigger": True}),
        ({"trigger": True, "planType": "profit_loss"}, {"trigger": True}),
        ({"trailing": True}, {"trailing": True}),
    ),
    "blofin": (({"trigger": True}, {"trigger": True}), ({"tpsl": True}, {"tpsl": True})),
    "dydx": (({"status": "UNTRIGGERED"}, {"trigger": True}),),
    "htx": _HTX_CONDITIONAL_LISTS,
    "xt": _HTX_CONDITIONAL_LISTS,
}

# Exchanges that list a stop loss and a take profit with the other conditional
# orders, or with the ordinary ones where they keep none apart.
_CLOSING_LISTED = frozenset({
    "aster", "binance", "binancecoinm", "binanceus", "binanceusdm", "bitvavo", "bydfi",
    "coinbase", "cryptocom", "deribit", "derive", "extended", "gate", "gateeu", "hyperliquid",
    "kraken", "krakenfutures", "kucoin", "lighter", "myokx", "nado", "okcoin", "okx", "okxus",
})

# Those of them whose fetch_order does not find a conditional order that has
# not triggered.
_CONDITIONAL_NOT_FETCHED = frozenset({
    "bitget", "blofin", "deepcoin", "derive", "dydx", "exmo", "mexc", "nado", "pacifica",
    "weex",
})

# Exchanges that tell of the conditional orders on a stream of their own, which
# ccxt opens with ``trigger`` in the params.
_CONDITIONAL_ORDERS_STREAM = frozenset({
    "bitget", "blofin", "gate", "gateeu", "kucoin", "kucoinfutures", "modetrade", "myokx",
    "okx", "okxus", "woo", "woofipro",
})

# Exchanges where a conditional order keeps its id when it triggers. Elsewhere
# it places an ordinary order with an id of its own. KuCoin does not say which it
# is on spot: there the broker is ready for both.
_TRIGGERED_KEEPS_ID = frozenset({
    "bybit", "bybiteu", "bybitid", "kucoin", "kucoinfutures",
})
_TRIGGERED_MAY_KEEP_ID_ON_SPOT = frozenset({"kucoin"})

# Exchanges that take the size of an order on a derivative in contracts of ccxt's
# ``contractSize``. Others have the field too and take coins all the same.
_SIZES_IN_CONTRACTS = frozenset({
    "binance", "binancecoinm", "bingx", "bitrue", "blofin", "coinbase",
    "coinbaseinternational", "gate", "gateeu", "hashkey", "htx", "krakenfutures", "kucoin",
    "kucoinfutures", "mexc", "myokx", "okx", "okxus", "phemex", "poloniex", "xt",
})
# Those that take it in the quote currency where the margin is the coin itself.
_INVERSE_SIZES_IN_QUOTE = frozenset({"bybit", "bybiteu", "bybitid", "deribit"})

# What KuCoin says only of an ordinary order, on the stream and in an answer.
_ORDINARY_ORDER_FIELDS = ("filledSize", "dealSize")

# Where the exchange's own answer about a conditional order (ccxt's ``info``)
# has the id of the order it has placed.
_PLACED_ID_FIELDS = {
    **dict.fromkeys(("binance", "binancecoinm", "binanceusdm"), ("ai", "actualOrderId")),
    **dict.fromkeys(("gate", "gateeu"), ("trade_id", "fired_order_id")),
    **dict.fromkeys(("myokx", "okcoin", "okx", "okxus"), ("ordId",)),
    "weex": ("actualOrderId",),
}

# Exchanges whose answer about the placed order has the id of the conditional one.
_PLACED_ORDER_NAMES_IT = frozenset({"modetrade", "woo", "woofipro"})
_NAMES_PLACED_ORDER = _PLACED_ORDER_NAMES_IT | _PLACED_ID_FIELDS.keys()

# Where such an answer has the status, and the words that say there that the
# order has triggered: ccxt passes some on as they are and loses others.
_STATUS_FIELDS = ("X", "algoStatus", "orderStatus", "planStatus", "state", "status")
_TRIGGERED_WORDS = frozenset({"effective", "executed", "triggered"})

# Where the answers have what is filled. ccxt takes a "closed" order that does
# not say it for a filled one, and a conditional order that has only triggered
# is "closed" on many exchanges.
_FILLED_FIELDS = (
    "aq", "actualQty", "executedQty", "eq", "cumFillSize", "executed", "totalExecutedQuantity",
    "total_executed_quantity", "accBaseVolume", "cumExecQty", "filled_amount", "filledSize",
    "accFillSz", "dealVol", "filledQuantity", "trade_volume", "VT",
)

# How many times a question about a conditional order is sent, while another
# order waits for the answer, before the broker goes by what it knows.
_CONDITIONAL_ASKED_TIMES = 6

# How long after a conditional order has triggered ``on_error`` is told that the
# order it has placed was not found, in seconds.
_PLACED_ORDER_AWAITED = 30.0

# How long the last trade or top of the book heard is taken for the price, in
# seconds. Later the exchange is asked: the stream may be down, or not running.
_PRICE_FRESH = 5.0

# How many trades of a symbol are remembered, to tell those that are sent again
# after a reconnect. ccxt itself keeps as many unless its tradesLimit is raised.
_TRADES_KEPT = 1000

# In ``_strangers``: a conditional order may have placed this one.
_BY_A_CONDITIONAL = ("conditional",)


# ── Broker ─────────────────────────────────────────────────────────────


@dataclass
class CcxtBroker:
    """Async live broker glue for lrvx strategies on top of ccxt.pro.

    Owns its own ``SymbolRegistry`` and ``Runner`` — call
    ``add_symbol`` to register symbols, ``add_strategy`` to attach
    strategies, then ``await run(...)`` to start streams.

    Parameters
    ----------
    exchange_id
        ccxt.pro exchange class name, e.g. ``"binance"`` or ``"bybit"``.
    api_key, secret, password
        Optional credentials. Leave blank for public market data only.
    sandbox
        Whether to call ``exchange.set_sandbox_mode(True)``. Not every
        exchange supports a sandbox; if not, ccxt raises and the
        broker reports it through ``on_error``.
    retry_initial_delay, retry_max_delay, retry_multiplier
        Exponential backoff parameters for stream errors. Delay starts
        at ``retry_initial_delay`` seconds, multiplies by
        ``retry_multiplier`` after each consecutive failure, caps at
        ``retry_max_delay``, and resets to the initial value after a
        successful yield.
    orders_check_delay
        Seconds between subscribing to an orders stream, for the first time
        or again, and asking the exchange for its tracked orders. The new
        connection has to be open and authenticated by then: a fill between
        the check and that moment is on neither.
    placement_search_delays
        When a placement fails and the order may have been placed all the
        same, the broker lists the orders of the symbol to find it: once after
        each of these pauses, in seconds, one following another.
    close_timeout
        Seconds ``close()`` waits for the exchange to answer what the
        strategies have sent, ``on_stop`` included, before it closes the
        connection. What has no answer by then is named in ``on_error``.
    cancel_all
        Which orders ``cancel_all_orders()`` of a strategy cancels. ``"own"``:
        those this broker has placed since it was created or last closed. If the
        symbol has others open, left by an earlier run for example, a warning
        names them, once for each symbol in a ``run()``. ``"account"``: every
        open order of the symbol on the account, whoever has placed it, stops
        included.
    spot_position
        What the strategy holds of a spot symbol when it starts.
        ``"balance"``: the coins of it on the account, those that open orders
        hold included, entered at the last price. ``"zero"``: nothing. When
        ``None``, nothing as well, and a warning names the coins that the
        account has.
    on_error
        Callable ``(context_str, exception) -> None`` for stream and
        order errors. ``context_str`` is the ccxt symbol or a short
        tag like ``"balance"`` / ``"orders"``. Default logs at WARN.
    exchange
        A ccxt.pro exchange configured by the caller, for what the arguments
        above do not cover (gate's ``uid``), or a stand-in for tests. When
        ``None`` the broker constructs it in ``_ensure_exchange``.
    """

    exchange_id: str
    api_key: Optional[str] = None
    secret: Optional[str] = None
    password: Optional[str] = None
    sandbox: bool = False

    retry_initial_delay: float = 1.0
    retry_max_delay: float = 60.0
    retry_multiplier: float = 2.0
    orders_check_delay: float = 5.0
    placement_search_delays: Iterable[float] = (1.0, 2.0, 4.0, 8.0, 15.0)
    close_timeout: float = 10.0
    cancel_all: str = "own"
    spot_position: Optional[str] = None

    on_error: Optional[Callable[[str, BaseException], None]] = None
    exchange: Any = None

    _registry: Any = field(default=None, init=False, repr=False)
    _runner: Any = field(default=None, init=False, repr=False)
    _strategies: list = field(default_factory=list, init=False, repr=False)
    _market_data_recorder: Any = field(default=None, init=False, repr=False)
    _sym_to_ccxt: dict = field(default_factory=dict, init=False, repr=False)
    _ccxt_to_sym: dict = field(default_factory=dict, init=False, repr=False)
    # lrvx symbol id -> (price_precision, qty_precision) resolved at
    # add_symbol() time, so set_market_data_recorder() -- called after
    # symbols already exist -- can mirror the same precision into a
    # recorder attached late instead of the hardcoded (2, 8) it used to
    # always send regardless of the market's actual precision.
    _sym_precision: dict = field(default_factory=dict, init=False, repr=False)
    _lrvx_to_ccxt_order: dict = field(default_factory=dict, init=False, repr=False)
    # lrvx order id -> _PlacedOrder: what a later CANCEL or MODIFY, which
    # carries the id alone, has to tell the exchange about the order.
    _placed_orders: dict = field(default_factory=dict, init=False, repr=False)
    # lrvx order id -> _PendingPlacement, for every order that has been sent and
    # whose id on the exchange is still to come.
    _pending_placements: dict = field(default_factory=dict, init=False, repr=False)
    # Client order id -> the _PendingPlacement sent with it, oldest first, at most
    # _FINISHED_ORDERS_KEPT. An order that was not found stays here: an update
    # may name it later.
    _placements_by_client_id: Any = field(default_factory=OrderedDict, init=False, repr=False)
    _ccxt_orders_by_sym: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt order id -> _OrderProgress, for every order seen and not finished.
    _order_progress: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt order id -> _RunningEdit.
    _running_edits: dict = field(default_factory=dict, init=False, repr=False)
    # Id of the order a conditional one has placed -> the id of the conditional
    # one, which stands for both in the maps of this broker.
    _placed_by: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt id of an order nobody has heard of -> the keys of _running_edits and
    # _pending_placements that may have placed it: those of its symbol that ran
    # when it was first reported and have not answered yet. When none is left,
    # _BY_A_CONDITIONAL if a conditional order may have placed it.
    _strangers: dict = field(default_factory=dict, init=False, repr=False)
    # (ccxt order id, update) for the orders of the two maps above, in the order
    # of arrival, until an answer says what they mean.
    _kept_updates: list = field(default_factory=list, init=False, repr=False)
    # lrvx order id -> _OrderRequests.
    _order_requests: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt order id -> _OrderProgress of the finished orders, oldest first, at
    # most _FINISHED_ORDERS_KEPT: a fill may be heard of after the end.
    _finished_orders: Any = field(default_factory=OrderedDict, init=False, repr=False)
    _orders_streams: list = field(default_factory=list, init=False, repr=False)
    # (ccxt symbol, whether conditional) -> the one that hears of its orders.
    _orders_stream_by_sym: dict = field(default_factory=dict, init=False, repr=False)
    # How many checks of the orders of a stream that has opened have started.
    _orders_checks: int = field(default=0, init=False, repr=False)
    _asking: Any = field(default_factory=lambda: asyncio.Semaphore(_ORDERS_ASKED_AT_ONCE),
                         init=False, repr=False)
    # Held by the stream that waits for the answer to its sign-in, on Phemex.
    _signing_in: Any = field(default_factory=asyncio.Lock, init=False, repr=False)
    _asking_account: Any = field(default_factory=asyncio.Lock, init=False, repr=False)
    _warned_no_fetch_order: bool = field(default=False, init=False, repr=False)
    # (number of the strategy, lrvx symbol) -> _CoinFees.
    _coin_fees: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt order id -> the task that asks for the fee of the order.
    _fee_questions: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt order id -> the task that asks what a market buy has bought.
    _buy_questions: dict = field(default_factory=dict, init=False, repr=False)
    # The ccxt symbols in which there is no use in asking.
    _fee_not_asked: set = field(default_factory=set, init=False, repr=False)
    # The ccxt symbols whose other open orders have been asked for since run().
    _others_asked: set = field(default_factory=set, init=False, repr=False)
    # Order types whose placement did not call _track_order, already warned of.
    _warned_untracked: set = field(default_factory=set, init=False, repr=False)
    _warned_post_only_lost: bool = field(default=False, init=False, repr=False)
    # ccxt symbol -> the price of the last trade heard, and time.monotonic() then.
    _last_trades: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt symbol -> the best bid and ask heard, and time.monotonic() then.
    _last_tops: dict = field(default_factory=dict, init=False, repr=False)
    # ccxt symbol -> _TradesHeard. Kept from one run() to the next.
    _trades_heard: dict = field(default_factory=dict, init=False, repr=False)
    # When the last run() was called.
    _run_since_ms: int = field(default=0, init=False, repr=False)
    # Whether KuCoin or Bitget say that the account is a unified one. None
    # until the first conditional order asks.
    _unified_account: Optional[bool] = field(default=None, init=False, repr=False)
    # Bound four-argument on_order_update methods (see "Compatibility").
    _legacy_order_updates: list = field(default_factory=list, init=False, repr=False)
    _tasks: list = field(default_factory=list, init=False, repr=False)
    # What the run() that is going on is known by, or None.
    _run_now: Any = field(default=None, init=False, repr=False)
    # The tasks that send something the exchange has not answered yet. The event
    # loop itself holds its tasks weakly.
    _sending: set = field(default_factory=set, init=False, repr=False)
    _closing: bool = field(default=False, init=False, repr=False)
    _close_lock: Any = field(default_factory=asyncio.Lock, init=False, repr=False)
    # Whether on_stop of the strategies has run since the last run().
    _strategies_stopped: bool = field(default=False, init=False, repr=False)
    _strategies_started: bool = field(default=False, init=False, repr=False)
    _loop: Optional[asyncio.AbstractEventLoop] = field(default=None, init=False, repr=False)
    _markets_loaded: bool = field(default=False, init=False, repr=False)

    def __post_init__(self) -> None:
        if self.retry_initial_delay <= 0:
            raise ValueError("retry_initial_delay must be > 0")
        if self.retry_max_delay < self.retry_initial_delay:
            raise ValueError("retry_max_delay must be >= retry_initial_delay")
        if self.orders_check_delay < 0:
            raise ValueError("orders_check_delay must be >= 0")
        self.placement_search_delays = tuple(self.placement_search_delays)
        if any(delay < 0 for delay in self.placement_search_delays):
            raise ValueError("placement_search_delays must be >= 0")
        if not self.close_timeout >= 0:
            raise ValueError("close_timeout must be >= 0")
        if self.cancel_all not in ("own", "account"):
            raise ValueError(f"cancel_all must be 'own' or 'account', got {self.cancel_all!r}")
        if self.spot_position not in (None, "balance", "zero"):
            raise ValueError(
                f"spot_position must be 'balance', 'zero' or None, got {self.spot_position!r}")
        if self.retry_multiplier < 1.0:
            raise ValueError("retry_multiplier must be >= 1")
        if self.on_error is None:
            self.on_error = self._default_on_error
        import lrvx
        self._registry = lrvx.SymbolRegistry()

    @staticmethod
    def _default_on_error(context: str, exc: BaseException) -> None:
        logger.warning("ccxt broker error [%s]: %r", context, exc)

    # ── Lifecycle ─────────────────────────────────────────────────────

    @property
    def runner(self) -> Any:
        """The ``lrvx.Runner`` the strategies are attached to; ``None``
        until ``run()`` has started it."""
        return self._runner

    async def __aenter__(self) -> "CcxtBroker":
        await self._ensure_exchange()
        return self

    async def __aexit__(self, *exc_info: Any) -> None:
        await self.close()

    async def _ensure_exchange(self) -> None:
        if self.exchange is not None:
            return
        try:
            import ccxt.pro as ccxtpro  # type: ignore
        except ImportError as e:
            raise ImportError(
                "CcxtBroker requires ccxt>=4.4.100 with the .pro async API. "
                "Install with: pip install 'ccxt>=4.4.100'"
            ) from e
        cls = getattr(ccxtpro, self.exchange_id, None)
        if cls is None:
            raise ValueError(f"unknown ccxt exchange {self.exchange_id!r}")
        config: dict = {}
        if self.api_key:
            config["apiKey"] = self.api_key
        if self.secret:
            config["secret"] = self.secret
        if self.password:
            config["password"] = self.password
        self.exchange = cls(config)
        if self.sandbox:
            try:
                self.exchange.set_sandbox_mode(True)
            except BaseException as e:
                if self.on_error:
                    self.on_error("sandbox", e)

    async def close(self) -> None:
        """Cancel all stream tasks, stop the strategies, and close the exchange
        once it has answered what they have sent.

        The orders and cancels of ``on_stop`` are sent like any other. They
        and those already under way are waited for, at most ``close_timeout``
        seconds, and their fills reach the strategy. What a strategy sends
        after its ``on_stop``, in answer to such a fill, is sent only if it
        cannot add to a position: a cancel, ``close_position()``, a
        reduce-only order.
        """
        self._closing = True
        self._use_running_loop()
        async with self._close_lock:
            try:
                await self.stop()
                await self._stop_strategies()
            finally:
                self._runner = None
                await self._close_exchange()

    async def _stop_strategies(self) -> None:
        if self._runner is None:
            return
        try:
            try:
                self._runner.stop()
            except BaseException as e:
                if self.on_error:
                    self.on_error("runner.stop", e)
            self._strategies_stopped = True
            await self._finish_sending()
        finally:
            self._runner = None

    async def _close_exchange(self) -> None:
        close = getattr(self.exchange, "close", None)
        if close is None:
            return
        try:
            res = close()
            if asyncio.iscoroutine(res):
                await res
        except BaseException as e:
            if self.on_error:
                self.on_error("exchange.close", e)

    async def _finish_sending(self) -> None:
        """Wait for the answers of the exchange, and drop what has none when
        ``close_timeout`` is over or ``close()`` is cancelled."""
        try:
            await asyncio.wait_for(self._wait_for_answers(), self.close_timeout)
        except asyncio.TimeoutError:
            pass
        finally:
            unanswered = list(self._sending)
            for task in unanswered:
                task.cancel()
            await asyncio.gather(*unanswered, return_exceptions=True)
            for ccxt_sym, ccxt_id in self._market_orders_not_ended():
                self._tell(ccxt_sym, RuntimeError(
                    f"market order {self._progress_of(ccxt_id).lrvx_id} (ccxt order {ccxt_id}) "
                    "was placed, and the exchange has not told of its end before the broker "
                    "closed: the position may differ from the account's"))

    async def _wait_for_answers(self) -> None:
        # What another thread has sent may be on its way to this one.
        await asyncio.sleep(0)
        pause = _MARKET_ORDER_ASKED_AGAIN
        while True:
            while self._sending:
                await asyncio.wait(self._sending)
            # The stream that would tell of the fills is closed.
            orders = self._market_orders_not_ended()
            fetch = self._fetch_order() if orders else None
            if fetch is None:
                return
            await asyncio.gather(*(
                self._ask(fetch, ccxt_sym, ccxt_id, early=True) for ccxt_sym, ccxt_id in orders))
            if self._market_orders_not_ended():
                await asyncio.sleep(pause)
                pause *= 2

    def _market_orders_not_ended(self) -> list:
        """(ccxt symbol, ccxt id) of the market orders that are tracked."""
        return [(ccxt_sym, ccxt_id) for ccxt_sym, ids in self._ccxt_orders_by_sym.items()
                for ccxt_id in ids
                if getattr(self._progress_of(ccxt_id), "order_type", None) == "market"]

    async def stop(self) -> None:
        """Cancel all stream tasks, and ``run()`` ends. Idempotent. Does not
        close the exchange and does not stop the strategies: their positions and
        orders are kept, and another ``run()`` goes on with them."""
        self._run_now = None
        await self._end_tasks()

    async def _end_tasks(self) -> None:
        """Cancel the tasks and forget the orders streams, those included that a
        signal has started meanwhile."""
        run = self._run_now
        while self._run_now is run:
            tasks = {*self._tasks, *self._fee_questions.values(), *self._buy_questions.values()}
            for stream in self._orders_streams:
                tasks.update((stream.task, *stream.questions, *stream.searches))
            if all(t.done() for t in tasks):
                for t in tasks:
                    # asyncio complains of an error that nobody has looked at.
                    t.cancelled() or t.exception()
                self._tasks.clear()
                self._orders_streams.clear()
                self._orders_stream_by_sym.clear()
                return
            for t in tasks:
                t.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    def _use_running_loop(self) -> None:
        """What belongs to an event loop is made anew for another one."""
        loop = asyncio.get_running_loop()
        if loop is not self._loop:
            self._loop = loop
            self._asking = asyncio.Semaphore(_ORDERS_ASKED_AT_ONCE)
            self._signing_in = asyncio.Lock()
            self._asking_account = asyncio.Lock()
            self._close_lock = asyncio.Lock()

    # ── Symbol registration ──────────────────────────────────────────

    async def add_symbol(self, ccxt_sym: str) -> Any:
        """Register a ccxt symbol, return the lrvx ``Symbol`` object.

        First call triggers a one-time ``exchange.load_markets()``
        round-trip; subsequent calls reuse the cached metadata. Tick
        size comes from ``markets[ccxt_sym]["precision"]["price"]``
        via :func:`_market_tick_size`.
        """
        await self._ensure_exchange()
        if not self._markets_loaded:
            await self.exchange.load_markets()
            self._markets_loaded = True
        markets = getattr(self.exchange, "markets", None) or {}
        market = markets.get(ccxt_sym)
        if market is None:
            raise ValueError(
                f"symbol {ccxt_sym!r} is not listed on {self.exchange_id} "
                f"(after load_markets())"
            )
        precision_mode = getattr(self.exchange, "precisionMode", None)
        tick = _market_tick_size(market, precision_mode)
        sym = self._registry.add_symbol(self.exchange_id, ccxt_sym, tick)
        self._sym_to_ccxt[int(sym)] = ccxt_sym
        self._ccxt_to_sym[ccxt_sym] = sym

        # price_precision comes from the same tick just registered with
        # the symbol, not a re-derivation, so the recorder and the
        # registry can never disagree about it; qty_precision comes
        # from the market's `precision.amount` the same way. Both used
        # to be the hardcoded constants 2 and 8 regardless of the
        # market's actual precision. Resolved and remembered here even
        # with no recorder attached yet, so a recorder attached later
        # (set_market_data_recorder) mirrors the right values too.
        amount_step = _precision_step((market.get("precision") or {}).get("amount"), precision_mode)
        price_precision = _precision_digits(tick)
        qty_precision = _precision_digits(amount_step) if amount_step is not None else 8
        self._sym_precision[int(sym)] = (price_precision, qty_precision)

        # Mirror the symbol into the attached recorder (if any) so
        # tapes recorded directly via the broker carry a populated
        # metadata.json::symbols. set_market_data_recorder() handles
        # the symmetric case (recorder attached after symbols added).
        recorder = self._market_data_recorder
        add_symbol = getattr(recorder, "add_symbol", None) if recorder else None
        if callable(add_symbol):
            flat_name = ccxt_sym.replace("/", "").split(":")[0]
            add_symbol(int(sym), flat_name, "", "", price_precision, qty_precision)
        return sym

    def add_strategy(self, strategy: Any) -> None:
        """Queue a strategy to attach when ``run()`` starts the runner.
        ``RuntimeError`` once it has, until ``close()``."""
        if self._runner is not None:
            raise RuntimeError(
                f"{type(strategy).__name__} was added after run() has started the strategies. Add "
                "every strategy before run(), or call close() first")
        self._strategies.append(strategy)
        if _takes_legacy_order_update(strategy):
            warnings.warn(
                f"{type(strategy).__name__}.on_order_update(ccxt_sym, status, filled, "
                "avg_price) is the form CcxtBroker used to call; it is still called for "
                "every update of the orders stream, but lrvx.Strategy's form is "
                "on_order_update(ctx, event), with fills in on_fill(ctx, event), as in a "
                "backtest. See 'Order updates' in lrvx.ccxt.",
                DeprecationWarning, stacklevel=2)
            legacy = strategy.on_order_update
            self._legacy_order_updates.append(legacy)

            # The runner calls on_order_update(ctx, event); the old form has
            # no place for that call.
            def _old_form_only(*args: Any) -> None:
                if len(args) == 4:
                    legacy(*args)

            strategy.on_order_update = _old_form_only

    def set_market_data_recorder(self, recorder: Any) -> None:
        """Attach a ``MarketDataRecorderHook`` subclass to capture
        every trade / book update flowing through the broker.

        The recorder is wired into the internal ``Runner`` when
        ``run()`` starts. Used by ``lrvx tape record`` to dump live
        feeds to a ``.lrvx`` directory; downstream code can pass
        any subclass that implements the hook interface.

        If the recorder is a :class:`lrvx.BinaryLogRecorderHook`
        (the canonical sink for ``.lrvx`` capture) and the broker
        already has symbols registered, this method auto-registers
        each ``(symbol_id, ccxt_name)`` pair with the recorder so the
        resulting tape's ``metadata.json`` carries the symbol table.
        Without this step a script that records directly via the
        broker leaves ``metadata.json::symbols`` empty and
        :class:`lrvx.MergedTapeReader` can't rekey events on read.

        What the recorder's ``add_symbol`` raises is passed on, here and
        from :meth:`add_symbol`: an id that is another symbol in the
        directory it records to would mix the two.
        """
        self._market_data_recorder = recorder
        if recorder is None and self._runner is not None:
            self._runner.set_market_data_recorder(None)
        # Skip if the hook lacks an `add_symbol`
        # method (e.g. a user-defined `MarketDataRecorderHook`
        # subclass that doesn't speak the BinaryLogRecorderHook
        # surface).
        add_symbol = getattr(recorder, "add_symbol", None)
        if not callable(add_symbol):
            return
        for ccxt_name, lrvx_sid in self._ccxt_to_sym.items():
            # Strip the perp suffix so MergedTapeReader's
            # (exchange, name) key matches across exchanges that
            # label perps differently (e.g. ":USDT" appended).
            flat_name = ccxt_name.replace("/", "").split(":")[0]
            price_precision, qty_precision = self._sym_precision.get(
                int(lrvx_sid), (2, 8)
            )
            add_symbol(int(lrvx_sid), flat_name, "", "", price_precision, qty_precision)

    # ── Run loop ──────────────────────────────────────────────────────

    async def run(
        self,
        *,
        streams: Iterable[str] = ("trades", "book"),
        book_depth: int | None = None,
        reconcile: bool = True,
    ) -> None:
        """Fetch positions, start the runner, spawn streams, await.

        ``streams`` may include ``"trades"``, ``"book"``, ``"bbo"``,
        and ``"orders"``. ``"bbo"`` runs ``watch_bids_asks`` next to
        the book stream and forwards into ``runner.on_book_top``: the
        touch stays fresh between (often throttled) depth updates
        without the one-level frame replacing the depth book.
        ``"orders"`` starts the ``watch_orders`` tasks that hear of every
        registered symbol: a single one where ccxt aggregates updates
        across symbols, else one per symbol or per market type.
        Goes on until it is cancelled (typically via ``Ctrl+C``), ``stop()``
        or ``close()`` is called, or a task fails; the other tasks end with it.

        After a ``stop()`` or a ``run()`` that has ended, another ``run()`` goes
        on with the same runner: the strategies keep their positions and orders,
        and neither ``on_start`` nor ``on_initial_position`` is called again.
        With ``reconcile`` it first asks the exchange about the orders and the
        positions, and the account is right where a strategy holds something
        else. After ``close()`` everything starts anew.
        """
        since_ms = time.time_ns() // 1_000_000
        await self._ensure_exchange()
        valid = {"trades", "book", "bbo", "orders"}
        unknown = [s for s in streams if s not in valid]
        if unknown:
            raise ValueError(
                f"unknown stream(s) {unknown}; expected subset of {sorted(valid)}"
            )
        if not self._ccxt_to_sym:
            raise ValueError(
                "no symbols registered — call await broker.add_symbol(...) first"
            )

        if self._run_now is not None or self._close_lock.locked():
            raise RuntimeError(
                "run() was called before the last run() or close() has ended. After cancelling the "
                "task of a run(), await it, or call stop()")

        if book_depth is None:
            book_depth = _BOOK_DEPTH_OVERRIDE.get(self._table_name)

        if self._strategies:
            self._warn_quantity_units()

        self._use_running_loop()
        run = self._run_now = object()
        self._run_since_ms = since_ms
        try:
            await self._end_tasks()
            self._go_on_with(run)
            await self._start_runner(reconcile, run)
            self._start_streams(streams, book_depth)
            await asyncio.gather(*self._tasks)
        except BaseException:
            if self._run_now is run:
                await self.stop()
            raise
        finally:
            if self._run_now is run:
                self._run_now = None

    def _go_on_with(self, run: object) -> None:
        """End a ``run()`` that ``stop()`` or ``close()`` has ended meanwhile."""
        if self._run_now is not run:
            raise asyncio.CancelledError

    async def _start_runner(self, reconcile: bool, run: object) -> None:
        """Start the strategies with the positions of the account, or let those
        that have been started go on."""
        if self._runner is not None and not self._strategies_started:
            # The last run() may have failed when only some of them were.
            self._tasks.append(asyncio.create_task(
                self._stop_strategies(), name="ccxt-stop-strategies"))
            await self._tasks[-1]
            self._go_on_with(run)
        if self._strategies_stopped:
            self._forget_orders()
        self._closing = self._strategies_stopped = False
        self._others_asked.clear()

        # Before on_start, which may place orders: a fill of theirs would
        # otherwise be both in the position of the account and reported.
        positions: list = []
        if reconcile:
            goes_on = self._runner is not None
            # One of the tasks that stop() cancels.
            self._tasks.append(asyncio.create_task(
                self._correct_positions() if goes_on else self._fetch_positions(),
                name="ccxt-positions"))
            answer = await self._tasks[-1]
            positions = [] if goes_on else answer[0]
        self._go_on_with(run)
        if self._runner is not None:
            if self._market_data_recorder is not None:
                self._runner.set_market_data_recorder(self._market_data_recorder)
            return
        for ccxt_sym, legs in self._two_legs(positions).items():
            raise RuntimeError(
                f"{self.exchange_id} has both {legs} in {ccxt_sym}. A strategy has one position in "
                "a symbol, and its orders do not say which of the two they are for. Close one of "
                "them and turn off the hedge mode of the account, or start with "
                "run(reconcile=False), where the position of the strategy is 0 at the start")

        import lrvx
        self._strategies_started = False
        self._runner = lrvx.Runner(self._registry, on_signal=self._on_signal)
        for strat in self._strategies:
            self._runner.add_strategy(strat)
        if self._market_data_recorder is not None:
            self._runner.set_market_data_recorder(self._market_data_recorder)
        for ccxt_sym, pos, qty, avg in positions:
            self._seed_position(ccxt_sym, pos, qty, avg)
        self._runner.start()
        self._strategies_started = True
        for ccxt_sym, _, qty, avg in positions:
            self._tell_initial_position(ccxt_sym, qty, avg)

    def _start_streams(self, streams: Iterable[str], book_depth: Optional[int]) -> None:
        if "trades" in streams:
            for ccxt_sym, lrvx_sym in self._ccxt_to_sym.items():
                self._tasks.append(asyncio.create_task(
                    self._trades_loop(ccxt_sym, lrvx_sym),
                    name=f"ccxt-trades-{ccxt_sym}",
                ))
        if "book" in streams:
            for ccxt_sym, lrvx_sym in self._ccxt_to_sym.items():
                self._tasks.append(asyncio.create_task(
                    self._book_loop(ccxt_sym, lrvx_sym, book_depth),
                    name=f"ccxt-book-{ccxt_sym}",
                ))
        if "bbo" in streams:
            for ccxt_sym, lrvx_sym in self._ccxt_to_sym.items():
                self._tasks.append(asyncio.create_task(
                    self._bbo_loop(ccxt_sym, lrvx_sym),
                    name=f"ccxt-bbo-{ccxt_sym}",
                ))
        if "orders" in streams:
            for ccxt_sym in self._ccxt_to_sym:
                self._ensure_orders_stream(ccxt_sym)
        # Orders of the runs before may still be filled.
        for ccxt_sym, ccxt_id in self._orders_not_ended(lambda *_: True):
            self._ensure_orders_stream(ccxt_sym)
            if getattr(self._progress_of(ccxt_id), "condition", None) is not None:
                self._ensure_orders_stream(ccxt_sym, conditional=True)
        for placement in self._lost_placements():
            self._ensure_orders_stream(placement.symbol)
        for ccxt_id, progress in self._fees_not_known():
            self._ask_for_fee(ccxt_id, progress)

    def _forget_orders(self) -> None:
        """A new runner numbers the orders of its strategies anew."""
        for known in (self._lrvx_to_ccxt_order, self._placed_orders, self._pending_placements,
                      self._placements_by_client_id, self._ccxt_orders_by_sym,
                      self._order_progress, self._running_edits, self._placed_by,
                      self._strangers, self._kept_updates, self._order_requests,
                      self._finished_orders, self._coin_fees):
            known.clear()

    # ── Stream loops ──────────────────────────────────────────────────

    async def _stream(
        self,
        fn: Callable[..., Any],
        context: str,
        *args: Any,
        **kwargs: Any,
    ):
        """Async generator: yield results from ``fn`` with backoff retry.

        After a non-cancel exception, sleep ``delay``, multiply
        ``delay`` by ``retry_multiplier`` (capped at
        ``retry_max_delay``), retry. Reset to ``retry_initial_delay``
        after each successful yield.
        """
        delay = self.retry_initial_delay
        while True:
            try:
                result = await fn(*args, **kwargs)
            except asyncio.CancelledError:
                raise
            except BaseException as e:
                if self.on_error:
                    self.on_error(context, e)
                await asyncio.sleep(delay)
                delay = min(delay * self.retry_multiplier, self.retry_max_delay)
                continue
            delay = self.retry_initial_delay
            yield result

    async def _trades_loop(self, ccxt_sym: str, lrvx_sym: Any) -> None:
        sym_id = int(lrvx_sym)
        heard = self._trades_heard.setdefault(ccxt_sym, _TradesHeard())
        # Only the first answer can hold trades made before run(). Later ones
        # are not held against the local clock, which may be ahead.
        since = self._run_since_ms
        async for trades in self._stream(
            self.exchange.watch_trades, ccxt_sym, ccxt_sym
        ):
            new = heard.take(trades)
            if trades:
                new = [t for t in new if not t.get("timestamp") or t["timestamp"] >= since]
                since = 0
            for t in new:
                price = float(t["price"])
                self._last_trades[ccxt_sym] = (price, time.monotonic(), t.get("timestamp"))
                self._runner.on_trade(
                    sym_id,
                    price,
                    float(t["amount"]),
                    _trade_is_buy(t),
                    _ccxt_ts_ns(t),
                )

    async def _book_loop(
        self, ccxt_sym: str, lrvx_sym: Any, depth: int | None
    ) -> None:
        sym_id = int(lrvx_sym)
        # depth=None → let ccxt pick the venue-appropriate default channel.
        # Bitget USDT-FUTURES rejects books50 with code 30016, so we don't
        # want to force a depth unless the caller asked for one explicitly.
        stream_kwargs = {} if depth is None else {"limit": depth}
        async for ob in self._stream(
            self.exchange.watch_order_book, ccxt_sym, ccxt_sym, **stream_kwargs
        ):
            bids_raw = ob.get("bids") or []
            asks_raw = ob.get("asks") or []
            if depth is not None:
                bids_raw = bids_raw[:depth]
                asks_raw = asks_raw[:depth]
            self._last_tops[ccxt_sym] = (bids_raw[0][0] if bids_raw else None,
                                         asks_raw[0][0] if asks_raw else None, time.monotonic())
            self._runner.on_book_snapshot(
                sym_id,
                [float(b[0]) for b in bids_raw],
                [float(b[1]) for b in bids_raw],
                [float(a[0]) for a in asks_raw],
                [float(a[1]) for a in asks_raw],
                _ccxt_ts_ns(ob),
            )

    async def _bbo_loop(self, ccxt_sym: str, lrvx_sym: Any) -> None:
        sym_id = int(lrvx_sym)
        async for tickers in self._stream(
            self.exchange.watch_bids_asks, ccxt_sym, [ccxt_sym]
        ):
            # watch_bids_asks returns a dict of tickers keyed by symbol on
            # most venues; a few hand back the single ticker directly. A
            # frame with neither shape carries no quote and is skipped —
            # publishing it would erase the live touch under a fresh stamp.
            t = tickers if "bid" in tickers or "ask" in tickers else tickers.get(ccxt_sym)
            if t is None:
                continue
            bid = t.get("bid")
            ask = t.get("ask")
            if bid is None and ask is None:
                continue
            self._last_tops[ccxt_sym] = (bid, ask, time.monotonic())
            self._runner.on_book_top(
                sym_id,
                (float(bid), float(t.get("bidVolume") or 0.0)) if bid is not None else None,
                (float(ask), float(t.get("askVolume") or 0.0)) if ask is not None else None,
                _ccxt_ts_ns(t),
            )

    async def _orders_loop(self, stream: _OrdersStream) -> None:
        async for orders in self._stream(self._watch_orders, "orders", stream):
            for o in orders:
                if not stream.conditional or self._may_be_conditional(o):
                    if self._table_name in _BUY_IS_ASKED_ABOUT:
                        o = {**o, "streamed": True}
                    self._dispatch_order_update(o)
            if stream.check is None:
                self._check_orders(stream)

    async def _watch_orders(self, stream: _OrdersStream) -> Any:
        """The next updates of the stream. When it has just been subscribed to,
        its orders are checked once it is open.

        The subscription goes first: what happens after it is open arrives
        on it, and what happened before is there for the check to find. ccxt
        does not say when a subscription is open, so it is given
        ``orders_check_delay`` seconds; an update tells it sooner (see
        ``_orders_loop``). One that fails within that time has not opened,
        and nothing is asked for it.
        """
        timer = None
        if stream.check is None:
            timer = asyncio.get_running_loop().call_later(
                self.orders_check_delay, self._check_orders, stream)
        try:
            if self.exchange_id == "phemex":
                # There only the first of the calls that sign in waits for the
                # answer, and ccxt does not tell of a subscription refused
                # because it came before it.
                async with self._signing_in:
                    await self.exchange.authenticate()
            # ccxt writes into the params it is given.
            return await self.exchange.watch_orders(
                *(dict(arg) if isinstance(arg, dict) else arg for arg in stream.args))
        except Exception:
            stream.check = None
            raise
        finally:
            if timer is not None:
                timer.cancel()

    def _check_orders(self, stream: _OrdersStream) -> None:
        """Ask the exchange about every order of the stream whose end is not
        known, for the updates sent while the stream was not open."""
        self._orders_checks += 1
        stream.check = self._orders_checks
        orders = dict.fromkeys(self._orders_not_ended(
            lambda sym, ccxt_id: stream in self._streams_of(sym, ccxt_id)))
        # An answer to what was asked earlier may be older than the opening.
        # The orders still waiting for one go first: on a stream that keeps
        # breaking, the last ones would never have their turn.
        waiting = dict.fromkeys(o for o in stream.questions.values() if o in orders)
        stream.cancel_questions()
        self._ask_about(stream, list(waiting | orders))

    def _orders_not_ended(self, wanted: Callable[[str, str], bool]) -> list:
        """(ccxt symbol, ccxt id) of the ``wanted`` orders: the tracked ones,
        and the replaced and cancelled ones whose end the exchange has not told
        of."""
        tracked = [(sym, ccxt_id) for sym, ids in self._ccxt_orders_by_sym.items()
                   for ccxt_id in ids if wanted(sym, ccxt_id)]
        ended = [(progress.symbol, ccxt_id)
                 for ccxt_id, progress in self._finished_orders.items()
                 if progress.end_unknown and wanted(progress.symbol, ccxt_id)]
        return tracked + ended[-_ENDED_ORDERS_ASKED:]

    def _ask_about(self, stream: _OrdersStream, orders: list, early: bool = False) -> None:
        """Ask the exchange where each order stands, without waiting for the
        answers. ``early``: a check of the stream will ask again."""
        if not orders or stream.task.done():
            return
        fetch = self._fetch_order()
        if fetch is None:
            return
        for sym, ccxt_id in orders:
            if not self._can_be_asked_about(ccxt_id):
                continue
            question = asyncio.create_task(
                self._ask(fetch, sym, ccxt_id, early), name=f"ccxt-order-{ccxt_id}")
            stream.questions[question] = (sym, ccxt_id)
            question.add_done_callback(stream.questions.pop)

    def _fetch_order(self) -> Optional[Callable[..., Any]]:
        """The exchange's ``fetch_order``, or None and a warning, once."""
        fetch = getattr(self.exchange, "fetch_order", None)
        # Every ccxt exchange has the method; `has` says whether it works.
        has = getattr(self.exchange, "has", None)
        if isinstance(has, Mapping) and not has.get("fetchOrder", True):
            fetch = None
        if fetch is None:
            if not self._warned_no_fetch_order:
                self._warned_no_fetch_order = True
                logger.warning(
                    "%s does not support fetch_order: order updates sent while the "
                    "orders stream was not open may be missed", self.exchange_id)
        return fetch

    async def _ask(self, fetch: Callable[..., Any], sym: str, ccxt_id: str,
                   early: bool) -> Optional[bool]:
        """One question, when its turn comes. Returns whether it was answered,
        and None if the exchange has no such order any more."""
        try:
            async with self._asking:
                return await self._ask_exchange(fetch, sym, ccxt_id, early)
        except Exception:
            logger.exception("ccxt broker: on_error failed for order %s", ccxt_id)
            return False

    async def _ask_exchange(self, fetch: Callable[..., Any], sym: str, ccxt_id: str,
                            early: bool) -> Optional[bool]:
        """Ask where the order stands, and handle the answer like an update of
        the orders stream.

        What was reported before is not reported again, so an update that
        arrives here and on the stream counts once.
        """
        number, flag = self._name_of(ccxt_id)
        params = _FETCH_ORDER_PARAMS.get(self._table_name, {})
        try:
            try:
                o = await fetch(number, sym, {**params, **flag})
            except BaseException as e:
                if not (flag and self._table_name in _TRIGGERED_KEEPS_ID
                        and _is_order_not_found(e)):
                    raise
                # It is among the ordinary orders once it has triggered.
                flag = {}
                o = dict(await fetch(number, sym, dict(params)))
                if o.get("status") == "open" and not self._places_another(
                        self._progress_of(ccxt_id)):
                    o["triggered"] = True
            o = {**self._sized_as_sent(o, sym), "id": number}
            if ccxt_id in self._ccxt_orders_by_sym.get(sym, ()):
                self._dispatch_order_update(o)
            else:
                # Cancelled or replaced: only a fill in this answer can
                # still be news.
                self._take_order_update(o)
        except asyncio.CancelledError:
            raise
        except BaseException as e:
            not_found = _is_order_not_found(e)
            progress = self._progress_of(ccxt_id)
            if not_found and (early or self._awaits_placed(progress)):
                # The exchange may not show a new order at once, and
                # _placed_not_found tells of one that never comes.
                return False
            if progress is not None and progress.end_unknown and not_found:
                progress.end_unknown = False
            elif self.on_error:
                self.on_error(sym, e)
            return None if not_found else False
        progress = self._progress_of(ccxt_id)
        number_now, flag_now = self._name_of(ccxt_id)
        if (progress is not None and (number_now != number or flag and not flag_now)
                and (progress.end_unknown or not progress.over)):
            # The answer has told where the order is now that it has triggered.
            return await self._ask_exchange(fetch, sym, ccxt_id, early)
        return True

    def _orders_stream_args(self, ccxt_sym: Optional[str]) -> tuple:
        """What ``watch_orders`` is called with to hear of the orders on
        ``ccxt_sym``."""
        name = self._table_name
        if name == "bitget" and self._bitget_unified_account():
            # One stream has the orders of all markets. ccxt sends no type to
            # it, and with a type of "swap" hands over the USDT futures alone.
            return (None, None, None, {"type": "spot"})
        if name in _ORDERS_STREAM_BY_SYMBOL:
            return (ccxt_sym,)
        if name not in _ORDERS_STREAM_BY_MARKET_TYPE:
            return ()
        market = self._market_of(ccxt_sym)
        kind = market.get("type")
        if not kind:
            spot = market.get("spot")
            if spot is None:
                spot = ":" not in (ccxt_sym or "")
            kind = "spot" if spot else "swap"
        if kind == "spot":
            return (None, None, None, {"type": "spot"})
        if name in ("hitbtc", "xt"):
            # All the contracts are on one stream, and ccxt would send the
            # exchange a subType as it is.
            return (None, None, None, {"type": "swap"})
        sub_type = "inverse" if market.get("inverse") else "linear"
        return (None, None, None, {"type": kind, "subType": sub_type})

    def _conditional_stream_args(self, ccxt_sym: Optional[str]) -> Optional[tuple]:
        """The same for the stream of the conditional orders, or None where
        there is no such stream."""
        name = self._table_name
        if (name not in _CONDITIONAL_ORDERS_STREAM or self._unified_account
                or name == "bitget" and (
                    self._is_spot(ccxt_sym) or self._bitget_unified_account())):
            return None
        args = self._orders_stream_args(ccxt_sym)
        return (args[0] if args else None, None, None,
                {**(args[3] if len(args) > 3 else {}), "trigger": True})

    def _bitget_unified_account(self) -> bool:
        return self._uta_option("watchOrders")

    def _uta_option(self, method: str) -> bool:
        # ccxt reads the option of the method before the one of the exchange.
        options = getattr(self.exchange, "options", None) or {}
        uta = _uta_of(options.get(method) or {})
        return bool(_uta_of(options) if uta is None else uta)

    def _orders_stream(self, ccxt_sym: Optional[str],
                       conditional: bool = False) -> Optional[_OrdersStream]:
        """The stream that hears of the orders on ``ccxt_sym``, if it has been
        started. ``conditional``: the one of the conditional orders."""
        key = (ccxt_sym, conditional)
        stream = self._orders_stream_by_sym.get(key)
        if stream is None:
            args = (self._conditional_stream_args if conditional
                    else self._orders_stream_args)(ccxt_sym)
            stream = next((s for s in self._orders_streams if s.args == args), None)
            if stream is not None:
                self._orders_stream_by_sym[key] = stream
        return stream

    def _streams_of(self, ccxt_sym: Optional[str], ccxt_id: str) -> list:
        """The streams that hear of the order."""
        progress = self._progress_of(ccxt_id)
        kinds = [False] if progress is None or progress.condition is None else [False, True]
        streams = [self._orders_stream(ccxt_sym, conditional) for conditional in kinds]
        return [stream for stream in streams if stream is not None]

    def _ensure_orders_stream(self, ccxt_sym: Optional[str], conditional: bool = False) -> None:
        """Start the orders stream of ``ccxt_sym`` unless it is running.

        Called for ``streams=(..., "orders")`` and before an order is
        placed or modified: a broker that places orders needs their updates,
        or a resting order is never reported filled and never leaves its
        maps. ``conditional``: the stream of the conditional orders, where the
        exchange has one. It starts with the first of them, or with the usual
        stream where nothing else would tell of a stop that triggered before
        its stream was open.
        """
        if not ccxt_sym or self._closing:
            return
        stream = self._orders_stream(ccxt_sym, conditional)
        if stream is None:
            args = (self._conditional_stream_args if conditional
                    else self._orders_stream_args)(ccxt_sym)
            if args is None:
                return
            stream = _OrdersStream(args, conditional)
            self._orders_streams.append(stream)
        elif not stream.task.done():
            return
        stream.check = None
        stream.task = asyncio.create_task(self._orders_loop(stream), name="ccxt-orders")
        stream.task.add_done_callback(lambda _: stream.cancel_questions())
        self._tasks.append(stream.task)
        if not conditional and self._table_name in _CONDITIONAL_NOT_FETCHED:
            self._ensure_orders_stream(ccxt_sym, conditional=True)

    # ── Outbound: signal → exchange order ─────────────────────────────

    def _on_signal(self, sig: Any) -> None:
        """Runner signal callback. Schedules order placement on the loop.

        Called synchronously from inside the C++ runner, on the thread the
        strategy has called from. Whichever it is, ``_handle_signal`` runs on
        the broker's event loop.
        """
        try:
            sym_id = int(sig.symbol)
        except BaseException as e:
            if self.on_error:
                self.on_error("?", e)
            return
        ccxt_sym = self._sym_to_ccxt.get(sym_id)
        if ccxt_sym is None and (sig.order_type or "").upper() not in ("CANCEL", "MODIFY"):
            # CANCEL and MODIFY signals carry an order id and no symbol;
            # _handle_signal finds the symbol the order was placed on.
            if self.on_error:
                self.on_error(
                    f"sym_id={sym_id}",
                    RuntimeError("signal for unmapped symbol"),
                )
            return
        if self._strategies_stopped and not _only_reduces(sig):
            self._tell(ccxt_sym, RuntimeError(
                f"{_name_of_signal(sig)} was not sent: after on_stop the broker sends only what "
                "cannot add to a position: cancels and close_position()"))
            return
        loop = self._loop
        if loop is None:
            if self.on_error:
                self.on_error(
                    str(ccxt_sym),
                    RuntimeError("signal received before broker.run() started"),
                )
            return
        try:
            running = asyncio.get_running_loop()
        except RuntimeError:
            running = None
        if running is loop:
            self._start_sending(ccxt_sym, sig)
        else:
            loop.call_soon_threadsafe(self._start_sending, ccxt_sym, sig)

    def _start_sending(self, ccxt_sym: Optional[str], sig: Any) -> None:
        self._keep_sending(self._handle_signal(ccxt_sym, sig), ccxt_sym, _name_of_signal(sig))

    def _keep_sending(self, coro: Any, ccxt_sym: Optional[str], what: str) -> None:
        """Run ``coro``, which sends ``what`` to the exchange, and keep hold of
        it until it is over."""

        def ended(task: asyncio.Task) -> None:
            self._sending.remove(task)
            if task.cancelled():
                self._tell(ccxt_sym, RuntimeError(
                    f"{what} was cut short before the exchange answered: it is not known "
                    "whether it has taken effect"))

        task = asyncio.get_running_loop().create_task(coro)
        self._sending.add(task)
        task.add_done_callback(ended)

    async def _handle_signal(self, ccxt_sym: Optional[str], sig: Any) -> None:
        checks = self._orders_checks
        await self._send_signal(ccxt_sym, sig)
        self._ask_what_was_missed(int(getattr(sig, "order_id", 0) or 0), checks)

    def _ask_what_was_missed(self, lrvx_id: int, checks: int) -> None:
        """Ask about the order whose id the exchange has just told, in answer to
        a request sent when ``checks`` checks had started."""

        def missed(stream: _OrdersStream) -> bool:
            # What happened to the order before its stream was open is not on
            # it, and a check that ran while the request was under way did not
            # know the order the answer has named.
            return stream.check is None or stream.check > checks

        if not any(missed(stream) for stream in self._orders_streams):
            return
        for sym, ccxt_id in self._orders_not_ended(
                lambda _, i: getattr(self._progress_of(i), "lrvx_id", None) == lrvx_id):
            stream = next(filter(missed, self._streams_of(sym, ccxt_id)), None)
            if stream is not None:
                self._ask_about(stream, [(sym, ccxt_id)], early=stream.check is None)

    async def _send_signal(self, ccxt_sym: Optional[str], sig: Any) -> None:
        order_type = (getattr(sig, "order_type", "") or "").upper()
        side = (getattr(sig, "side", "") or "").lower()
        # A placement is waiting for its answer until the exchange replies;
        # a cancel sent meanwhile is remembered on it (see _cancel).
        pending = None
        pending_id = int(getattr(sig, "order_id", 0) or 0)
        if pending_id and order_type in _CCXT_ORDER_TYPE:
            pending = self._pending_placements[pending_id] = _PendingPlacement(
                pending_id, ccxt_sym, sig, time.time() * 1000)
        searching = False
        try:
            if order_type in _CCXT_ORDER_TYPE:
                self._ensure_orders_stream(ccxt_sym)
                if order_type in _CONDITIONAL_TYPES:
                    await self._learn_account_mode()
                    self._ensure_orders_stream(ccxt_sym, conditional=True)
            elif order_type == "MODIFY":
                placed = self._placed_orders.get(pending_id)
                self._ensure_orders_stream(placed.symbol if placed is not None else ccxt_sym)
            if order_type == "MARKET":
                await self._place_market(ccxt_sym, side, sig)
            elif order_type == "LIMIT":
                await self._place_limit(ccxt_sym, side, sig)
            elif order_type == "STOP_MARKET":
                await self._place_stop_market(ccxt_sym, side, sig)
            elif order_type == "STOP_LIMIT":
                await self._place_stop_limit(ccxt_sym, side, sig)
            elif order_type == "TP_MARKET":
                await self._place_tp_market(ccxt_sym, side, sig)
            elif order_type == "TP_LIMIT":
                await self._place_tp_limit(ccxt_sym, side, sig)
            elif order_type == "TRAILING_STOP":
                await self._place_trailing(ccxt_sym, side, sig)
            elif order_type == "CLOSE_POSITION":
                await self._place_close(ccxt_sym, side, sig)
            elif order_type == "CANCEL":
                await self._cancel(ccxt_sym, sig)
            elif order_type == "CANCEL_ALL":
                await self._cancel_all(ccxt_sym)
            elif order_type == "MODIFY":
                await self._modify(ccxt_sym, side, sig)
            else:
                raise UnsupportedOrderType(
                    f"order_type {order_type!r} not handled by CcxtBroker"
                )
            if pending is not None and pending.answer == "no_id":
                doubt = "the exchange answered without an order id"
                searching = self._search_for(pending, doubt)
                self._tell(ccxt_sym, RuntimeError(
                    f"{doubt}: it is not known whether order {pending_id} was placed"))
        except asyncio.CancelledError:
            raise
        except _CancelledUnsent:
            self._report_rejected(ccxt_sym, sig, order_type, side, None)
            return
        except BaseException as e:
            lost = (pending is not None and pending.answer in (None, "no_id")
                    and not _is_placement_refusal(e))
            searching = lost and self._search_for(pending, f"{type(e).__name__}: {e}")
            if self.on_error:
                self.on_error(str(ccxt_sym or "?"), e)
            if lost and not searching:
                self._tell_not_searched(pending)
            if (order_type not in _NON_PLACEMENT_ORDER_TYPES
                    and _is_placement_refusal(e)):
                self._report_rejected(ccxt_sym, sig, order_type, side, e)
            # A refused order is not on the book, so the cancel has nothing
            # to do. Any other failure (a timeout, a dropped connection)
            # leaves its outcome unknown: the order may be on the book with
            # nothing to cancel it by, so the strategy hears so, unless the
            # order is being searched for.
            if (pending is not None and pending.cancel_requested and not searching
                    and not _is_placement_refusal(e)):
                self._report_cancel_not_sent(pending_id, pending.symbol)
            return
        finally:
            if pending is not None and not searching:
                self._stop_waiting(pending)
        if pending is None or searching:
            return
        if pending.answer is None:
            self._warn_untracked(order_type)
        if not pending.cancel_requested:
            return
        if pending_id in self._lrvx_to_ccxt_order:
            self._start_remembered_cancel(pending_id, pending.symbol)
        elif pending.answer != "finished":
            # The answer named no order, so the order may be on the book
            # with nothing to cancel it by: say so, as a cancel of an
            # untracked id does, rather than let the strategy believe it
            # is cancelled. An order that came back finished needs nothing.
            self._report_cancel_not_sent(pending_id, pending.symbol)

    def _warn_untracked(self, order_type: str) -> None:
        if order_type in self._warned_untracked:
            return
        self._warned_untracked.add(order_type)
        logger.warning(
            "ccxt broker: the overridden placement of %s orders does not pass the exchange's "
            "answer to self._track_order(sym, sig, res), so the strategy cannot cancel or "
            "modify them", order_type)

    def _report_cancel_not_sent(self, lrvx_id: int, sym: Optional[str]) -> None:
        """A remembered cancel that has no exchange id to be sent with."""
        self._tell(sym, ValueError(
            f"CANCEL: no ccxt order id tracked for lrvx order_id={lrvx_id}"))

    # A placement that fails with no word of the exchange about the order (a
    # timeout, a dropped connection) may have worked. Nothing is sent again: the
    # broker looks for the order until it is found or the exchange has shown that
    # it does not know it, and meanwhile treats the placement as not answered.

    def _search_for(self, placement: _PendingPlacement, doubt: str) -> bool:
        """Start to look for the order. False when the broker has been stopped
        or ``run()`` cancelled, and nothing is started."""
        placement.doubt = doubt
        stream = self._orders_stream(placement.symbol)
        if stream is None or stream.task.cancelled():
            return False

        def ended(_: asyncio.Task) -> None:
            stream.searches.discard(search)
            if search in self._tasks:
                self._tasks.remove(search)
            if self._pending_placements.get(placement.lrvx_id) is placement:
                self._tell_not_searched(placement)
                self._give_up(placement)

        search = asyncio.create_task(
            self._search(placement), name=f"ccxt-placement-{placement.lrvx_id}")
        stream.searches.add(search)
        self._tasks.append(search)
        search.add_done_callback(ended)
        return True

    def _tell_not_searched(self, placement: _PendingPlacement) -> None:
        self._tell(placement.symbol, RuntimeError(
            f"it is not known whether order {placement.lrvx_id} was placed ({placement.doubt}), "
            "and the broker has stopped and does not look for it: it may be live"))

    async def _search(self, placement: _PendingPlacement) -> None:
        """``run()`` may be awaiting this task, and would end with it: it does
        not fail, and nothing but ``stop()`` cancels it."""
        try:
            await self._look_for(placement)
        except Exception:
            logger.exception("ccxt broker: the search for order %s failed", placement.lrvx_id)

    async def _look_for(self, placement: _PendingPlacement) -> None:
        o = self._by_client_id(placement, (o for _, o in self._kept_updates))
        if o is not None:
            self._placement_found(placement, o)
        alike: list = []
        # An order that the lists had before and do not have now has not ceased
        # to be a candidate: they do not show everything.
        seen: dict = {}
        all_shown = poll_failed = False
        for delay in self.placement_search_delays:
            if placement.doubt is None:
                return  # found, here or on the orders stream
            await asyncio.sleep(delay)
            if placement.doubt is None:
                return
            checks, listed, all_shown = self._orders_checks, {}, False
            try:
                async with self._asking:
                    all_shown = await self._list_orders(placement, listed)
            except Exception as e:
                if not poll_failed:
                    poll_failed = True
                    self._tell(placement.symbol, e)
            if placement.doubt is None:
                return
            seen.update(listed)
            o, alike = self._pick_out(placement, seen)
            if o is not None:
                self._placement_found(placement, o)
                self._ask_what_was_missed(placement.lrvx_id, checks)
                return
            self._let_go(placement, listed)
        if placement.doubt is None:
            return
        if all_shown and not alike:
            self._stop_waiting(placement)
            sig = placement.signal
            self._report_rejected(
                placement.symbol, sig, (getattr(sig, "order_type", "") or "").upper(),
                (getattr(sig, "side", "") or "").lower(),
                RuntimeError(
                    f"{placement.doubt}; the exchange has no such order, open or finished"))
            return
        text = (f"it is not known whether order {placement.lrvx_id} was placed "
                f"({placement.doubt}), and the search for it has ended: it may be live, and "
                "the position may differ from the account's")
        if alike:
            text += f"; it may be one of these ccxt orders: {', '.join(alike)}"
        self._tell(placement.symbol, RuntimeError(text))
        self._give_up(placement)

    def _tell(self, ccxt_sym: Optional[str], exc: BaseException) -> None:
        """``on_error``, where the work goes on if it raises."""
        try:
            self.on_error(str(ccxt_sym or "?"), exc)
        except Exception:
            logger.exception("ccxt broker: on_error failed for %s", ccxt_sym)

    async def _list_orders(self, placement: _PendingPlacement, listed: dict) -> bool:
        """Put the orders of the symbol, open and finished, into ``listed`` by
        their ids, as far as it takes to find the one with the client order id
        of ``placement``. Returns whether all that may be the order were shown.

        The open ones go first: Kraken Futures lists every order among the
        cancelled ones, whatever has become of it, with nothing filled. So
        there an open one stays open unless another list has more of it filled.
        """
        sym, exchange, can = placement.symbol, self.exchange, self._can_list
        kinds, all_shown = self._kinds_of_lists(placement)
        finished = next((names for names in _FINISHED_LISTS if all(map(can, names))), ())
        for names in (("fetchOpenOrders",), finished):
            if not names or not can(names[0]):
                all_shown = False
                continue
            for name in names:
                for params in kinds:
                    extra = (None, None, dict(params)) if params else ()
                    orders = [self._sized_as_sent(o, sym) for o in
                              await getattr(exchange, _LIST_METHODS[name])(sym, *extra) or []]
                    if (len(orders) >= _SMALLEST_PAGE
                            and not any(self._is_older(placement, o) for o in orders)):
                        all_shown = False  # a page of newer orders
                    for o in orders:
                        ccxt_id = str(o.get("id") or "")
                        known = listed.get(ccxt_id)
                        more = (0.0 if known is None else float(o.get("filled") or 0.0)
                                - float(known.get("filled") or 0.0))
                        if ccxt_id and (more > 0 or more == 0 and (
                                known is None or self._table_name != "krakenfutures")):
                            listed[ccxt_id] = o
            if self._by_client_id(placement, listed.values()) is not None:
                break
        return all_shown

    def _can_list(self, name: str) -> bool:
        has = getattr(self.exchange, "has", None)
        return (hasattr(self.exchange, _LIST_METHODS[name])
                and (not isinstance(has, Mapping) or has.get(name, True) is True))

    def _kinds_of_lists(self, placement: _PendingPlacement) -> tuple:
        """The ``params`` of each list the order may be in, and whether that is
        all of them: many exchanges list the conditional orders apart."""
        params = placement.params
        if not _is_conditional(placement.signal, params):
            return [{}], True
        order_type = (getattr(placement.signal, "order_type", "") or "").upper()
        feature = getattr(self.exchange, "feature_value", None)
        if feature is None:
            return [{}], False
        if (order_type == "TRAILING_STOP"
                and feature(placement.symbol, "fetchOpenOrders", "trailing")):
            return [{}, {"trailing": True}], True
        # An override of order_params() may send the trigger as a stop loss or
        # a take profit, and some exchanges have one more list for those.
        closing = 0
        if params.get("triggerPrice") is None and params.get("stopPrice") is None:
            closing = sum(params.get(key) is not None for key in _CLOSING_TRIGGER_PARAMS)
        apart = feature(placement.symbol, "fetchOpenOrders", "trigger")
        name = self._table_name
        if self._kucoin_unified_account():
            return [{}], False
        if name == "htx" and closing and not self._is_spot(placement.symbol):
            return [{}, {"stopLossTakeProfit": True}], True
        listed = not closing or name in _CLOSING_LISTED
        if not apart:
            return [{}], apart is not None and listed
        if name in ("myokx", "okcoin", "okx", "okxus"):
            kind = ("trigger", "conditional", "oco")[closing]
            return [{}, {"trigger": True, "ordType": kind}], order_type != "TRAILING_STOP"
        return [{}, {"trigger": True}], (name.startswith("binance")
                                         or order_type != "TRAILING_STOP" and listed)

    def _is_named(self, placement: _PendingPlacement, o: Mapping[str, Any]) -> bool:
        """Whether ``o`` has the client order id of ``placement`` and is not
        known as another order: an override of ``order_params`` may give two the
        same one. Of two such orders the one that waits for its answer may yet
        be named by it, and of two that failed ``o`` is the first."""
        return (bool(placement.client_id and o.get("id"))
                and _client_id_of(o) == placement.client_id
                and not getattr(self._progress_of(str(o["id"])), "lrvx_id", 0)
                and not any(other is not placement and other.client_id == placement.client_id
                            and (other.doubt is None or other.sent_ms < placement.sent_ms)
                            for other in self._pending_placements.values()))

    def _by_client_id(self, placement: _PendingPlacement, orders: Iterable) -> Optional[Mapping]:
        return next((o for o in orders if self._is_named(placement, o)), None)

    @staticmethod
    def _is_older(placement: _PendingPlacement, o: Mapping[str, Any]) -> bool:
        created = o.get("timestamp")
        return created is not None and created < placement.sent_ms - _CLOCK_SKEW_MS

    def _pick_out(self, placement: _PendingPlacement, listed: Mapping) -> tuple:
        """The order of ``placement`` among the listed ones and those whose
        updates are kept, or None and the ids of those that may be it."""
        seen = {ccxt_id: o for ccxt_id, o in self._kept_updates
                if ccxt_id and placement.lrvx_id in self._strangers.get(ccxt_id, ())}
        seen.update(listed)
        o = self._by_client_id(placement, seen.values())
        if o is not None:
            return o, []
        alike = {ccxt_id: o for ccxt_id, o in seen.items()
                 if self._may_be(placement, o) is not False}
        if len(alike) == 1:
            [o] = alike.values()
            if self._may_be(placement, o) and not self._may_be_of_another(placement, o):
                return o, []
        return None, list(alike)

    def _may_be(self, placement: _PendingPlacement, o: Mapping[str, Any]) -> Optional[bool]:
        """Whether ``o`` is the order of ``placement``, by the client order id
        or else by what was asked for. None when ``o`` does not say enough."""
        if self._progress_of(str(o.get("id") or "")) is not None:
            return False
        client_id = _client_id_of(o)
        if placement.client_id and client_id == placement.client_id:
            return True
        if (placement.echoed or placement.client_id and _tells_whose(client_id)
                or o.get("symbol") not in (None, placement.symbol)
                or self._is_older(placement, o)):
            return False
        sig = placement.signal
        same = [True if o.get("timestamp") else None,
                str(o["side"]).lower() == (sig.side or "").lower() if o.get("side") else None,
                self._is_of_the_size(placement, o),
                self._is_of_the_kind(placement, o)]
        if (sig.order_type or "").upper() in ("LIMIT", "STOP_LIMIT", "TP_LIMIT"):
            same.append(self._is_rounded(placement.symbol, o.get("price"), sig.price,
                                         "price_to_precision"))
        if False in same:
            return False
        return True if all(same) else None

    def _is_of_the_size(self, placement: _PendingPlacement, o: Mapping[str, Any]) -> Optional[bool]:
        """Whether ``o`` is of the size of ``placement``. Nothing says no of an
        order for a sum: its size may be told in money or in coins."""
        same = self._is_rounded(placement.symbol, o.get("amount"), placement.signal.quantity,
                                "amount_to_precision")
        if placement.to_spend is None or same:
            return same
        return (self._is_rounded(placement.symbol, o.get("amount"), placement.to_spend,
                                 "cost_to_precision") or None)

    def _is_of_the_kind(self, placement: _PendingPlacement, o: Mapping[str, Any]) -> Optional[bool]:
        """Whether ``o`` is a market or a limit order as ``placement`` is, or
        waits for the same trigger price. An exchange may name a kind its own
        way or leave the trigger out, so only another trigger price says no."""
        sig, params = placement.signal, placement.params
        order_type, kind = (sig.order_type or "").upper(), str(o.get("type") or "").lower()
        if order_type == "TRAILING_STOP":
            return None  # nothing tells how far it trails
        asked = [float(params[key]) for key in _TRIGGER_PARAMS if params.get(key) is not None]
        if not asked and order_type in _TRIGGER_TYPES:
            asked = [float(sig.trigger_price)]  # sent under a name of the exchange
        shown = [float(o[key]) for key in _TRIGGER_PARAMS if float(o.get(key) or 0.0)]
        if asked and shown:
            same = [any(self._is_rounded(placement.symbol, value, trigger, "price_to_precision")
                        for value in shown) for trigger in asked]
            if not any(same):
                return False
            limit = "LIMIT" in order_type or _worst_price(placement.request)
            return True if all(same) and (limit or "limit" not in kind) else None
        if asked or shown:
            return None
        if order_type == "LIMIT":
            # MEXC names no kind on its contracts; the price tells there.
            return True if not kind or kind.startswith("limit") else None
        return True if kind == "market" else None

    def _is_rounded(self, ccxt_sym: Optional[str], value: Any, asked: float,
                    rounding: str) -> Optional[bool]:
        """Whether ``value`` is what was ``asked`` for, as it is or as ccxt
        rounds it for the exchange. None without a value."""
        if value is None:
            return None
        if math.isclose(float(value), asked, rel_tol=1e-9):
            return True
        try:
            rounded = float(getattr(self.exchange, rounding)(ccxt_sym, asked))
        except Exception:
            return False
        return math.isclose(float(value), rounded, rel_tol=1e-9)

    def _rounded(self, rounding: str, ccxt_sym: str, value: float) -> Any:
        """``value`` as ccxt rounds it for the exchange, or as it is where ccxt
        has no step for it."""
        try:
            return getattr(self.exchange, rounding)(ccxt_sym, value)
        except Exception:
            return value

    def _may_be_of_another(self, placement: _PendingPlacement, o: Mapping[str, Any]) -> bool:
        """Whether another request that has not answered may have placed ``o``."""
        return (any(edit.symbol == placement.symbol for edit in self._running_edits.values())
                or any(other is not placement and other.symbol == placement.symbol
                       and self._may_be(other, o) is not False
                       for other in self._pending_placements.values()))

    def _let_go(self, placement: _PendingPlacement, listed: Mapping) -> None:
        """The updates of the orders that are seen not to be the one of
        ``placement`` need not wait for it."""
        for ccxt_id, o in listed.items():
            if ccxt_id in self._strangers and self._may_be(placement, o) is False:
                self._strangers[ccxt_id].discard(placement.lrvx_id)
        self._handle_kept_updates()

    def _placement_found(self, placement: _PendingPlacement, o: Mapping[str, Any]) -> None:
        """``o`` is the order whose placement failed: from here on it is like
        any other, as if the exchange had answered with it."""
        placement.doubt = None
        try:
            self._track_order(placement.symbol, placement.signal, {**o, "id": str(o["id"])})
        finally:
            self._stop_waiting(placement)
        if placement.cancel_requested and placement.lrvx_id in self._lrvx_to_ccxt_order:
            self._start_remembered_cancel(placement.lrvx_id, placement.symbol)

    def _give_up(self, placement: _PendingPlacement) -> None:
        """The outcome of the placement stays unknown."""
        self._stop_waiting(placement)
        if placement.cancel_requested:
            self._report_cancel_not_sent(placement.lrvx_id, placement.symbol)

    def _stop_waiting(self, placement: _PendingPlacement) -> None:
        if self._pending_placements.get(placement.lrvx_id) is placement:
            del self._pending_placements[placement.lrvx_id]
        if placement.doubt is None:
            self._forget_client_id(placement)
        self._handle_kept_updates(answered=placement.lrvx_id)

    def _forget_client_id(self, placement: _PendingPlacement) -> None:
        if self._placements_by_client_id.get(placement.client_id) is placement:
            del self._placements_by_client_id[placement.client_id]

    def _start_remembered_cancel(self, lrvx_id: int, sym: Optional[str]) -> None:
        self._keep_sending(
            self._send_remembered_cancel(lrvx_id, sym), sym, f"CANCEL of order {lrvx_id}")

    async def _send_remembered_cancel(self, lrvx_id: int, sym: Optional[str]) -> None:
        """Send a cancel that arrived while the placement was waiting."""
        try:
            await self._cancel(sym, SimpleNamespace(order_id=lrvx_id))
        except asyncio.CancelledError:
            raise
        except BaseException as e:
            if self.on_error:
                self.on_error(str(sym or "?"), e)

    def _report_rejected(
        self,
        ccxt_sym: Optional[str],
        sig: Any,
        order_type: str,
        side: str,
        exc: Optional[BaseException],
    ) -> None:
        """Report a refused placement as REJECTED, or as CANCELED without
        ``exc``, and close it in the runner."""
        if self._runner is None:
            return
        lrvx_id = int(getattr(sig, "order_id", 0) or 0)
        sym = self._ccxt_to_sym.get(ccxt_sym) if ccxt_sym else None
        if sym is not None and side in ("buy", "sell"):
            lrvx_type = _LRVX_ORDER_TYPE.get(
                _CCXT_ORDER_TYPE.get(order_type, "limit"), "limit")
            reason = "" if exc is None else str(exc) or type(exc).__name__
            try:
                self._runner.on_order_event(
                    lrvx_id, int(sym), side, "CANCELED" if exc is None else "REJECTED",
                    order_type=lrvx_type,
                    ts_ns=time.time_ns(),
                    reject_reason=reason,
                )
            except BaseException as err:
                if self.on_error:
                    self.on_error(str(ccxt_sym or "?"), err)
        if lrvx_id:
            self._runner.order_closed(lrvx_id)

    # ── Order placement helpers ───────────────────────────────────────

    @staticmethod
    def _qty(sig: Any) -> float:
        q = float(getattr(sig, "quantity", 0.0))
        if q <= 0:
            raise _PreSendValidationError(f"non-positive quantity {q!r} on signal")
        return q

    @staticmethod
    def _price(sig: Any) -> float:
        p = float(getattr(sig, "price", 0.0))
        if p <= 0:
            raise _PreSendValidationError(f"non-positive price {p!r} on signal")
        return p

    @staticmethod
    def _trigger(sig: Any) -> float:
        p = float(getattr(sig, "trigger_price", 0.0))
        if p <= 0:
            raise _PreSendValidationError(f"non-positive trigger_price {p!r} on signal")
        return p

    @property
    def _table_name(self) -> str:
        """The name of the exchange in the tables of this module."""
        return _SECOND_NAMES.get(self.exchange_id, self.exchange_id)

    def _market_of(self, ccxt_sym: Optional[str]) -> Mapping[str, Any]:
        return (getattr(self.exchange, "markets", None) or {}).get(ccxt_sym) or {}

    def _is_spot(self, ccxt_sym: Optional[str]) -> bool:
        return bool(self._market_of(ccxt_sym).get("spot"))

    def _quantity_unit(self, ccxt_sym: str) -> Optional[tuple[float, str]]:
        """What the exchange takes a quantity of 1 for, as (1000.0, "DOGE"), or
        None if that is one coin or is not known."""
        market = self._market_of(ccxt_sym)
        base, quote, settle = (market.get(key) for key in ("base", "quote", "settle"))
        # What one option is of differs too much from exchange to exchange.
        if not market.get("contract") or market.get("option") or settle not in (base, quote):
            return None
        currency, size = (quote, 0.0) if settle == base else (base, 1.0)
        if self._table_name in _SIZES_IN_CONTRACTS:
            size = float(market.get("contractSize") or size)
        elif self._table_name in _INVERSE_SIZES_IN_QUOTE:
            size = 1.0
        return (size, currency) if size and (size, currency) != (1.0, base) else None

    def _sized_as_sent(self, o: Mapping[str, Any], sym: str) -> Mapping[str, Any]:
        """``o``, an order the exchange was asked for, with its sizes in the unit in
        which it was sent. On XT ccxt turns contracts into coins there, and
        neither in what it sends nor on the stream."""
        info = o.get("info")
        if self._table_name != "xt" or self._is_spot(sym) or not isinstance(info, Mapping):
            return o
        raw = {"amount": info.get("origQty"), "filled": info.get("executedQty")}
        return {**o, **{key: float(size) for key, size in raw.items() if size not in (None, "")}}

    def _warn_quantity_units(self) -> None:
        """The same strategy trades other sizes here than in a backtest, which
        counts coins."""
        units = [(unit, ccxt_sym) for ccxt_sym in self._ccxt_to_sym
                 if (unit := self._quantity_unit(ccxt_sym)) is not None]
        if units:
            logger.warning(
                "ccxt broker: %s does not count the quantities of these symbols in coins, and the "
                "broker sends the numbers of the strategy as they are: market_buy(1) buys %s. "
                "Fills and positions are in the same unit", self.exchange_id,
                ", ".join(f"{_plain(size)} {currency} on {ccxt_sym}"
                          for (size, currency), ccxt_sym in units))

    @staticmethod
    def _trailing_distance(sig: Any) -> dict:
        # trailing_stop() and trailing_stop_percent() send the same
        # order_type; only the field that is set tells them apart.
        bps = int(getattr(sig, "trailing_bps", 0) or 0)
        offset = float(getattr(sig, "trailing_offset", 0.0) or 0.0)
        if bps > 0:
            return {"callbackRate": bps / 100.0}
        if offset > 0:
            return {"trailingDelta": offset}
        raise _PreSendValidationError(
            "TRAILING_STOP needs a positive trailing_offset or "
            f"trailing_bps, got trailing_offset={offset!r}, trailing_bps={bps!r}")

    @staticmethod
    def _is_post_only(sig: Any) -> bool:
        return (bool(getattr(sig, "post_only", False))
                or getattr(sig, "time_in_force", "") == "post_only")

    def order_params(self, ccxt_sym: Optional[str], sig: Any) -> dict:
        """The ``params`` of the ccxt call that places ``sig``.

        They hold the trigger or the trailing distance of its order type, and
        ``reduceOnly``, ``timeInForce`` and ``postOnly`` where the strategy
        asked for them. Override it to add or rename what one exchange needs.
        An order whose params name no trigger and no distance gets that of the
        strategy; ``reduceOnly``, ``timeInForce`` and ``postOnly`` it has only
        if they are returned.

        It is asked again when the order is modified on an exchange whose edit
        is a cancel and a new order: ``sig`` then has the new price and size.

        The broker adds a ``clientOrderId`` where it knows the form the
        exchange wants, to find the order by it if the placement fails. One
        that an override sets, a new one for every call, is used instead.
        """
        order_type = (getattr(sig, "order_type", "") or "").upper()
        params: dict = {}
        if order_type in _TRIGGER_TYPES:
            params["stopPrice"] = self._trigger(sig)
        elif order_type == "TRAILING_STOP":
            params.update(self._trailing_distance(sig))
        # Spot exchanges refuse the parameter, and nobody can sell more there
        # than the account holds.
        if ((getattr(sig, "reduce_only", False) or order_type == "CLOSE_POSITION")
                and not self._is_spot(ccxt_sym)):
            params["reduceOnly"] = True
        tif = getattr(sig, "time_in_force", "") or "gtc"
        if tif in ("ioc", "fok"):
            params["timeInForce"] = tif.upper()
        elif tif not in ("gtc", "post_only"):
            raise _PreSendValidationError(
                f"time in force {tif!r} cannot be sent: the signal carries no expiry time")
        if self._is_post_only(sig):
            params["postOnly"] = True
        return params

    def _params_of(self, ccxt_sym: Optional[str], sig: Any) -> dict:
        """A copy of what ``order_params`` returns: an override may return the
        same dict every time, and ccxt writes into the one it is given. With it
        goes the client order id of the order."""
        params = dict(self.order_params(ccxt_sym, sig) or {})
        lrvx_id = int(getattr(sig, "order_id", 0) or 0)
        if not lrvx_id:
            return params
        client_id, echoed = self._name_order(ccxt_sym, sig, params)
        placement = self._pending_placements.get(lrvx_id)
        if placement is not None:
            self._forget_client_id(placement)
            placement.signal, placement.client_id, placement.echoed = sig, client_id, echoed
            placement.params, placement.request = params, None
            if client_id:
                self._placements_by_client_id[client_id] = placement
                while len(self._placements_by_client_id) > _FINISHED_ORDERS_KEPT:
                    self._placements_by_client_id.popitem(last=False)
        return params

    def _name_order(self, ccxt_sym: Optional[str], sig: Any, params: dict) -> tuple:
        """Put a client order id into ``params`` unless they have one. Returns
        it as the exchange will spell it, or None, and whether the exchange is
        sure to give it back."""
        name = self._table_name
        conditional = _is_conditional(sig, params)
        # The contracts of HTX take a whole number.
        echoed = (name in _CLIENT_ID_PREFIX
                  and not (conditional and name in _NO_CLIENT_ID_OF_CONDITIONAL)
                  and (name != "htx" or self._is_spot(ccxt_sym)))
        client_id = _client_id_in(params)
        if client_id is None:
            # Kraken takes one or the other.
            if not echoed or params.get("userref"):
                return None, False
            prefix = _CLIENT_ID_PREFIX[name]
            client_id = prefix + secrets.token_hex(16 if prefix == "0x" else 8)
            params["clientOrderId"] = client_id
        if name == "coinbase":
            # ccxt drops clientOrderId there and sends an id of its own, but
            # lets this one through.
            params.setdefault("client_order_id", client_id)
        elif name in ("gate", "gateeu") and not client_id.startswith("t-"):
            client_id = "t-" + client_id
        elif name == "hyperliquid":
            client_id = client_id.lower()
        return client_id, echoed

    def _track_order(self, ccxt_sym: Optional[str], sig: Any, res: Any) -> None:
        ccxt_id = res.get("id") if isinstance(res, dict) else None
        lrvx_id = int(getattr(sig, "order_id", 0) or 0)
        pending = self._pending_placements.get(lrvx_id) if lrvx_id else None
        if not ccxt_id:
            if pending is not None:
                pending.answer = "no_id"
            return
        order_type = (getattr(sig, "order_type", "") or "").upper()
        # What has been reported of the order already stays reported, under the
        # id known now.
        progress = self._progress_of(str(ccxt_id))
        if progress is None:
            progress = self._order_progress[str(ccxt_id)] = _OrderProgress(
                lrvx_id=lrvx_id, symbol=ccxt_sym,
                side=(getattr(sig, "side", "") or "").lower(),
                order_type=_LRVX_ORDER_TYPE.get(_CCXT_ORDER_TYPE.get(order_type, "limit"),
                                                "limit"))
        else:
            progress.lrvx_id, progress.symbol = lrvx_id, ccxt_sym
        if pending is not None:
            progress.to_spend = pending.to_spend
        params = pending.params if pending is not None else {}
        if progress.condition is None and _is_conditional(sig, params):
            progress.condition = _Condition(
                quantity=float(getattr(sig, "quantity", 0.0) or 0.0),
                limit_price=_limit_price(sig),
                worst_price=_worst_price(pending.request if pending is not None else None),
                client_id=pending.client_id if pending is not None else None,
                trailing=order_type == "TRAILING_STOP",
                closing=any(params.get(key) is not None for key in _CLOSING_TRIGGER_PARAMS))
            res = self._as_conditional(res)
            if (not res.get("status") and self._trigger_flag(progress)
                    and self._table_name not in _TRIGGERED_KEEPS_ID):
                # No other word of it may come before it triggers.
                res = {**res, "status": "open"}
        res = self._in_coins(res)
        self._report_order(res)
        self._handle_kept_updates()
        if (str(res.get("status", "")) in _TERMINAL_ORDER_STATUSES
                or str(ccxt_id) in self._finished_orders):
            # Finished in the answer to its placement (a market order
            # usually is), or already reported finished by the orders stream
            # before this answer arrived: there is nothing left to cancel or
            # modify, and no update for it may ever arrive, so it is not kept.
            if pending is not None:
                pending.answer = "finished"
            if lrvx_id and self._runner is not None:
                self._runner.order_closed(lrvx_id)
            return
        if lrvx_id:
            self._lrvx_to_ccxt_order[lrvx_id] = str(ccxt_id)
            request = pending.request if pending is not None else None
            trigger_price = float(getattr(sig, "trigger_price", 0.0) or 0.0)
            self._placed_orders[lrvx_id] = _PlacedOrder(
                symbol=ccxt_sym,
                side=(getattr(sig, "side", "") or "").lower(),
                ccxt_type=_CCXT_ORDER_TYPE.get(order_type, "limit"),
                trigger_price=(request and request.trigger_price) or trigger_price,
                signal=sig,
                request=request,
            )
        if ccxt_sym:
            self._ccxt_orders_by_sym.setdefault(ccxt_sym, set()).add(str(ccxt_id))
        if pending is not None:
            pending.answer = "tracked"

    async def _place_market(self, sym: Optional[str], side: str, sig: Any) -> None:
        if not sym:
            raise _PreSendValidationError("MARKET order requires a tracked symbol")
        qty = self._qty(sig)
        params = self._params_of(sym, sig)
        extra = (params,) if params else ()
        way = await self._way_to_size(sym, side, params)
        if way is not None and side in ("buy", "sell"):
            res = await self._place_priced(sym, side, sig, qty, params, way)
        elif side == "buy":
            self._note_own_sum(sym, sig, params)
            res = await self.exchange.create_market_buy_order(sym, qty, *extra)
        elif side == "sell":
            res = await self.exchange.create_market_sell_order(sym, qty, *extra)
        else:
            raise _PreSendValidationError(f"unknown side {side!r}")
        self._track_order(sym, sig, res)

    async def _way_to_size(self, sym: str, side: str, params: dict) -> Optional[str]:
        """How ccxt is told the size of a market order where the coins alone do
        not do, as in _SPOT_BUY_BY_SUM. None: the order goes out as it is."""
        name = self._table_name
        if name in _PRICED_BUT_IN_COINS:
            return "price"
        if side != "buy" or not self._is_spot(sym):
            return None
        way = _SPOT_BUY_BY_SUM.get(name)
        if way is None and name != "bitget" and name not in _BYBIT:
            return None
        if any(params.get(key) is not None for key in _SUM_PARAMS):
            return None
        if name == "bitget":
            await self._learn_account_mode()
            return "amount" if self._goes_to_unified_account(params) else "price"
        if way is None and await self._bybit_takes_coins():
            return None
        return way or "price"

    def _own_sum(self, qty: float, params: dict) -> Optional[float]:
        """The sum to spend if the user has given it, as ``cost`` or as the size."""
        if params.get("cost") is not None:
            return float(params["cost"])
        word = "createMarketBuyOrderRequiresPrice"
        if params.get(word) is False:
            return qty
        # False is what ccxt has for Bybit by itself.
        if (self._table_name not in _BYBIT and hasattr(self.exchange, "handle_option_and_params")
                and self._option_of_order({}, word) is False):
            return qty
        return None

    def _note_own_sum(self, sym: str, sig: Any, params: dict) -> None:
        """Remember the sum that the user has given in the words of the exchange."""
        placement = self._pending_placements.get(int(getattr(sig, "order_id", 0) or 0))
        if (placement is not None and self._is_spot(sym)
                and self._table_name in _SPOT_BUY_BY_SUM):
            placement.to_spend = next(
                (float(params[key]) for key in _SUM_PARAMS if params.get(key) is not None), None)

    async def _bybit_takes_coins(self) -> bool:
        """Whether the account is a unified one. ccxt asks the same before every
        order, and remembers the answer."""
        ask = getattr(self.exchange, "is_unified_enabled", None)
        if ask is None:
            return True
        try:
            return bool((await ask())[1])
        except asyncio.CancelledError:
            raise
        except Exception as e:
            raise _PreSendValidationError(
                f"{self.exchange_id} has not said whether the account is a unified one, and "
                f"another one counts a market buy in money: {type(e).__name__}: {e}") from e

    async def _place_priced(self, sym: str, side: str, sig: Any, qty: float, params: dict,
                            way: str) -> Any:
        by_sum = self._table_name not in _PRICED_BUT_IN_COINS
        to_spend = self._own_sum(qty, params) if by_sum else None
        if to_spend is None:
            price = await self._market_price(sym, side)
            to_spend = qty * price
        else:
            # Not every exchange of ccxt reads these two words.
            qty, price = to_spend, 1.0
            params = {key: value for key, value in params.items()
                      if key not in ("cost", "createMarketBuyOrderRequiresPrice")}
        placement = self._pending_placements.get(int(getattr(sig, "order_id", 0) or 0))
        if placement is not None and placement.cancel_requested:
            raise _CancelledUnsent
        if by_sum:
            if placement is not None:
                placement.to_spend = to_spend
            if way != "price":
                to_spend = float(self._rounded("cost_to_precision", sym, to_spend))
                qty, price, params = ((to_spend, None, params) if way == "amount"
                                      else (qty, None, {**params, way: to_spend}))
        return await self.exchange.create_order(
            sym, "market", side, qty, price, *((params,) if params else ()))

    async def _market_price(self, ccxt_sym: str, side: str) -> float:
        """The best price a market order can be filled at, or the last one."""
        bid, ask, heard = self._last_tops.get(ccxt_sym, (None, None, -math.inf))
        price = ask if side == "buy" else bid
        if not price or time.monotonic() - heard > _PRICE_FRESH:
            price = self._last_trade_price(ccxt_sym)
        why = "the ticker has none"
        if not price:
            try:
                ticker = await self.exchange.fetch_ticker(ccxt_sym)
                price = ticker.get("ask" if side == "buy" else "bid") or ticker.get("last")
            except asyncio.CancelledError:
                why = "the broker has stopped waiting for the ticker"
            except Exception as e:
                why = f"{type(e).__name__}: {e}"
        if not price or float(price) <= 0:
            raise _PreSendValidationError(
                f"{self.exchange_id} takes no market {side} without a price, and that of "
                f"{ccxt_sym} is not known: {why}")
        return float(price)

    async def _place_limit(self, sym: Optional[str], side: str, sig: Any) -> None:
        if not sym:
            raise _PreSendValidationError("LIMIT order requires a tracked symbol")
        qty = self._qty(sig)
        price = self._price(sig)
        params = self._params_of(sym, sig)
        extra = (params,) if params else ()
        if side == "buy":
            res = await self.exchange.create_limit_buy_order(sym, qty, price, *extra)
        elif side == "sell":
            res = await self.exchange.create_limit_sell_order(sym, qty, price, *extra)
        else:
            raise _PreSendValidationError(f"unknown side {side!r}")
        self._track_order(sym, sig, res)

    async def _place_stop_market(self, sym: Optional[str], side: str, sig: Any) -> None:
        await self._place_trigger(sym, side, sig, "STOP_MARKET")

    async def _place_stop_limit(self, sym: Optional[str], side: str, sig: Any) -> None:
        await self._place_trigger(sym, side, sig, "STOP_LIMIT")

    async def _place_tp_market(self, sym: Optional[str], side: str, sig: Any) -> None:
        await self._place_trigger(sym, side, sig, "TP_MARKET")

    async def _place_tp_limit(self, sym: Optional[str], side: str, sig: Any) -> None:
        await self._place_trigger(sym, side, sig, "TP_LIMIT")

    async def _place_trigger(self, sym: Optional[str], side: str, sig: Any,
                             order_type: str) -> None:
        if not sym:
            raise _PreSendValidationError(f"{order_type} requires a tracked symbol")
        if side not in ("buy", "sell"):
            raise _PreSendValidationError(f"unknown side {side!r}")
        qty = self._qty(sig)
        order = _triggers.Trigger(
            side, order_type.startswith("TP"), self._trigger(sig),
            self._price(sig) if order_type.endswith("LIMIT") else None)
        request = self._trigger_request(sym, sig, order)
        if request.compare:
            _triggers.check_side(self._market(sym), order, request.trigger_price,
                                 await self._last_price(sym))
        res = await self.exchange.create_order(
            sym, request.type, side, qty, request.price, request.params)
        self._track_order(sym, sig, res)

    def _trigger_request(self, sym: str, sig: Any,
                         order: _triggers.Trigger) -> _triggers.Request:
        """What places ``order``: the request of _ccxt_triggers, or the one that
        ``order_params`` describes in a way of its own."""
        params = self._params_of(sym, sig)
        order = replace(order, reduce_only=bool(params.get("reduceOnly")))
        request = _triggers.placement(self._market(sym, params), order, params)
        if request is None:
            type_ = _CCXT_ORDER_TYPE[order.name]
            return _triggers.Request(type_, order.price, params, order.trigger_price)
        request = self._with_rounded_price(sym, order, request)
        self._note_request(sig, request)
        return request

    def _with_rounded_price(self, sym: str, order: _triggers.Trigger,
                            request: _triggers.Request) -> _triggers.Request:
        """The price of a market order is not the strategy's, and ccxt sends it to
        some exchanges as it is."""
        if order.price is not None or request.price is None:
            return request
        return replace(request, price=float(
            self._rounded("price_to_precision", sym, request.price)))

    def _note_request(self, sig: Any, request: _triggers.Request) -> None:
        placement = self._pending_placements.get(int(getattr(sig, "order_id", 0) or 0))
        if placement is not None:
            # A copy: ccxt writes into the params it is given.
            placement.params = dict(request.params)
            placement.request = replace(request, params=placement.params)

    async def _place_trailing(
        self, sym: Optional[str], side: str, sig: Any,
    ) -> None:
        if not sym:
            raise _PreSendValidationError("TRAILING_STOP requires a tracked symbol")
        qty = self._qty(sig)
        params = self._params_of(sym, sig)
        request = _triggers.trailing(
            self._market(sym), side, self._rounded("amount_to_precision", sym, qty),
            self._trailing_distance(sig), params)
        if request is None:
            request = _triggers.Request("trailing_stop_market", None, params)
        else:
            self._note_request(sig, request)
        res = await self.exchange.create_order(
            sym, request.type, side, qty, request.price, request.params)
        self._track_order(sym, sig, res)

    def _market(self, ccxt_sym: str, params: Optional[dict] = None) -> _triggers.Market:
        """``params``: those of the order, if there is one to place."""
        market = self._market_of(ccxt_sym)
        return _triggers.Market(
            self._table_name, ccxt_sym, spot=bool(market.get("spot")),
            option=bool(market.get("option")),
            unified_account=self._goes_to_unified_account(params or {}),
            hedged=self._is_hedged(params or {}),
            ccxt_version=self._ccxt_version(), called=self.exchange_id,
            price_step=_precision_step((market.get("precision") or {}).get("price"),
                                       getattr(self.exchange, "precisionMode", None)))

    def _goes_to_unified_account(self, params: dict) -> bool:
        """Whether ccxt sends an order with ``params`` to a unified account: it
        asks the order first, then its own options, then the account."""
        said: Optional[bool] = None
        if self.exchange_id == "bitget":
            said = _uta_of(params)
        elif self._kucoin_has_unified_accounts():
            said = self._option_of_order(params, "uta", self._unified_account)
        return bool(self._unified_account if said is None else said)

    def _is_hedged(self, params: dict) -> bool:
        """Whether ccxt takes the account for one that holds a long and a short
        at once. OKX is the one it reads its own options for, and a positionSide
        found there names the position in the place of ``hedged``."""
        if (self._table_name in ("myokx", "okx", "okxus")
                and hasattr(self.exchange, "handle_option_and_params")):
            return (bool(self._option_of_order(params, "hedged"))
                    and not self._option_of_order(params, "positionSide", kind="string"))
        return params.get("hedged") is True

    def _option_of_order(
        self, params: dict, name: str, default: Any = None, kind: str = "bool",
    ) -> Any:
        """``name`` as ccxt reads it: from the order, else from its own options."""
        # The names of the newer ccxt, which reads "false" as False.
        read = (getattr(self.exchange, f"handle_option_{kind}_and_params", None)
                or self.exchange.handle_option_and_params)
        return read(params, "createOrder", name, default)[0]

    def _kucoin_has_unified_accounts(self) -> bool:
        """An older ccxt knows none, and sends the word on with the order."""
        return (self.exchange_id in ("kucoin", "kucoinfutures")
                and hasattr(self.exchange, "is_uta_enabled"))

    def _ccxt_version(self) -> Optional[tuple]:
        if not any(cls.__module__.startswith("ccxt.") for cls in type(self.exchange).__mro__):
            return None
        version = str(getattr(sys.modules.get("ccxt"), "__version__", ""))
        return tuple(int(number) for number in re.findall(r"\d+", version)[:3]) or None

    async def _learn_account_mode(self) -> None:
        """Ask KuCoin and Bitget whether the account is a unified one, as ccxt
        itself does before it sends an order: conditional orders are other
        requests there."""
        if self.exchange_id not in ("bitget", "kucoin", "kucoinfutures"):
            return
        async with self._asking_account:
            if self._unified_account is None:
                self._unified_account = await self._is_unified_account()

    async def _is_unified_account(self) -> bool:
        try:
            if self.exchange_id != "bitget":
                unified = (self._kucoin_has_unified_accounts()
                           and await self.exchange.is_uta_enabled())
            elif hasattr(self.exchange, "handle_uta_and_params"):
                unified = (await self.exchange.handle_uta_and_params({}, "createOrder"))[0]
            else:
                unified = self._uta_option("createOrder")
        except asyncio.CancelledError:
            raise
        except Exception as e:
            raise _PreSendValidationError(
                f"{self.exchange_id} has not said whether the account is a unified one, and "
                f"the order is another request there: {type(e).__name__}: {e}") from e
        return bool(unified)

    def _last_trade_price(self, ccxt_sym: str) -> Optional[float]:
        """The price of the last trade heard, unless it is old."""
        price, heard, traded = self._last_trades.get(ccxt_sym, (0.0, -math.inf, None))
        # What the exchange sends on a new subscription may be old already.
        age = max(time.monotonic() - heard, time.time() - traded / 1000 if traded else 0.0)
        return price if age <= _PRICE_FRESH else None

    async def _last_price(self, ccxt_sym: str) -> Optional[float]:
        """The price a trigger has to be compared with, or None."""
        price = self._last_trade_price(ccxt_sym)
        if price is not None:
            return price
        try:
            return float((await self.exchange.fetch_ticker(ccxt_sym)).get("last") or 0.0) or None
        except asyncio.CancelledError:
            raise
        except Exception as e:
            raise _PreSendValidationError(
                f"{self.exchange_id} takes the side a trigger is on from the last price, and "
                f"that of {ccxt_sym} is not known: {type(e).__name__}: {e}") from e

    async def _place_close(self, sym: Optional[str], side: str, sig: Any) -> None:
        if not sym:
            raise _PreSendValidationError("CLOSE_POSITION requires a tracked symbol")
        qty, params = self._qty(sig), self._params_of(sym, sig)
        way = await self._way_to_size(sym, side, params)
        if way is None:
            res = await self.exchange.create_order(sym, "market", side, qty, None, params)
        else:
            res = await self._place_priced(sym, side, sig, qty, params, way)
        self._track_order(sym, sig, res)

    async def _cancel(self, sym: Optional[str], sig: Any) -> None:
        lrvx_id = int(getattr(sig, "order_id", 0) or 0)
        ccxt_id = self._lrvx_to_ccxt_order.get(lrvx_id)
        if ccxt_id is None and lrvx_id in self._pending_placements:
            # Placed, but the exchange has not answered with its id yet: the
            # cancel goes out as soon as it does.
            self._pending_placements[lrvx_id].cancel_requested = True
            return
        if ccxt_id is None:
            raise ValueError(
                f"CANCEL: no ccxt order id tracked for lrvx order_id={lrvx_id}"
            )
        placed = self._placed_orders.get(lrvx_id)
        if not sym and placed is not None:
            sym = placed.symbol
        self._drop_waiting_modify(lrvx_id)
        await self._send_cancel(lrvx_id, ccxt_id, sym)

    async def _send_cancel(self, lrvx_id: int, ccxt_id: str, sym: Optional[str]) -> None:
        self._cancel_what_an_edit_places(ccxt_id)
        self._request_sent(lrvx_id)
        try:
            await self._cancel_order(ccxt_id, sym)
        except Exception as e:
            if self._may_be_over(ccxt_id, e):
                await self._ask_where_it_is(ccxt_id)
            raise
        finally:
            self._request_answered(lrvx_id)

    def _may_be_over(self, ccxt_id: str, refusal: Exception) -> bool:
        """Whether the exchange may have refused the cancel because the order is
        filled or cancelled. Exchanges say it with many errors, so any refusal
        counts. _cancel_conditional has asked about one that has not triggered."""
        return _is_exchange_error(refusal) and not self._name_of(ccxt_id)[1]

    async def _ask_where_it_is(self, ccxt_id: str) -> None:
        """Ask about an order that should be on the exchange and is not: the
        update that told of its end may have been lost."""
        progress = self._progress_of(ccxt_id)
        if progress is None or progress.over or not self._can_be_asked_about(ccxt_id):
            return
        fetch = self._fetch_order()
        if fetch is not None:
            await self._ask(fetch, progress.symbol, ccxt_id, early=True)

    async def _cancel_order(self, ccxt_id: str, sym: Optional[str]) -> None:
        progress = self._progress_of(ccxt_id)
        if progress is None or progress.condition is None:
            res = await self.exchange.cancel_order(ccxt_id, sym)
        else:
            if not self._awaits_placed(progress):
                res = await self._cancel_conditional(ccxt_id, sym, progress)
            if self._awaits_placed(progress):
                # It has triggered, and the cancel has to name the order it has
                # placed: _link sends it.
                progress.condition.cancel_requested = True
                if progress.condition.told:
                    raise ValueError(
                        f"CANCEL: order {progress.lrvx_id} (ccxt order {ccxt_id}) has triggered, "
                        "and the order it has placed is not known")
                return
        self._report_cancelled(ccxt_id, res)
        self._note_order_closed({"id": ccxt_id})

    async def _cancel_conditional(self, ccxt_id: str, sym: Optional[str],
                                  progress: _OrderProgress) -> Any:
        """Cancel a conditional order, or the one it has placed. The answer means
        nothing when the order turns out to have triggered and the id of the one
        it has placed is not known."""
        number, flag = self._name_of(ccxt_id)
        if not flag:
            return await self.exchange.cancel_order(number, sym)
        try:
            res = await self.exchange.cancel_order(number, sym, flag)
            if isinstance(res, Mapping) and res.get("id"):
                return res
            failure: Exception = RuntimeError(
                f"{self.exchange_id} has not confirmed the cancel of ccxt order {number}: {res!r}")
        except Exception as e:
            if not _is_exchange_error(e):
                raise
            failure = e
        # It may have triggered: then it is not among the conditional orders.
        if self._table_name in _TRIGGERED_KEEPS_ID and _is_order_not_found(failure):
            try:
                res = await self.exchange.cancel_order(number, sym)
            except Exception as e:
                if not _is_exchange_error(e):
                    raise
                failure = e
            else:
                self._link(ccxt_id, number)
                return {**(res if isinstance(res, Mapping) else {}), "triggered": True}
        fetch = self._fetch_order() if self._can_be_asked_about(ccxt_id) else None
        if fetch is not None and not self._awaits_placed(progress):
            await self._ask(fetch, sym, ccxt_id, early=False)
        if self._awaits_placed(progress):
            return None
        if progress.over or progress.condition.placed_id is None:
            raise failure
        return await self.exchange.cancel_order(progress.condition.placed_id, sym)

    def _cancel_what_an_edit_places(self, ccxt_id: str) -> None:
        """A cancel sent while the order is being replaced names the order
        that is leaving: the one that takes its place is cancelled as well."""
        edit = self._running_edits.get(ccxt_id)
        if edit is not None:
            edit.cancel_requested = True

    async def _cancel_all(self, sym: Optional[str]) -> None:
        if not sym:
            raise ValueError("CANCEL_ALL requires a tracked symbol")
        # Orders of the symbol still waiting for their placement's answer are
        # cancelled as soon as the answer brings their id, and those whose
        # answer was lost as soon as they are found.
        for placement in (*self._pending_placements.values(), *self._lost_placements()):
            if placement.symbol == sym:
                placement.cancel_requested = True
        ids = list(self._ccxt_orders_by_sym.get(sym, set()))
        lrvx_ids = {c: f for f, c in self._lrvx_to_ccxt_order.items() if c in ids}
        for ccxt_id in ids:
            self._cancel_what_an_edit_places(ccxt_id)
        for lrvx_id in lrvx_ids.values():
            self._drop_waiting_modify(lrvx_id)
            self._request_sent(lrvx_id)
        refused = []
        try:
            for ccxt_id in ids:
                try:
                    await self._cancel_order(ccxt_id, sym)
                except asyncio.CancelledError:
                    raise
                except BaseException as e:
                    if self._may_be_over(ccxt_id, e):
                        refused.append(ccxt_id)
                    # Still on the exchange as far as anyone knows: it stays
                    # tracked, so a later cancel or the orders stream can end it.
                    if self.on_error:
                        self.on_error(sym, e)
                if ccxt_id in lrvx_ids:
                    self._request_answered(lrvx_ids.pop(ccxt_id))
        finally:
            for lrvx_id in lrvx_ids.values():
                self._request_answered(lrvx_id)
        # No question may hold up a cancel.
        if self.cancel_all == "own" and sym not in self._others_asked:
            self._others_asked.add(sym)
            self._keep_sending(self._name_others(sym), sym,
                               "the question about the other open orders")
        await asyncio.gather(
            *(self._ask_where_it_is(ccxt_id) for ccxt_id in refused),
            *([self._cancel_others(sym)] if self.cancel_all == "account" else ()))

    # The open orders that this broker has not placed: those of an earlier run,
    # of another program, of the trader.

    async def _name_others(self, sym: str) -> None:
        """Say once which orders of the symbol ``cancel_all_orders()`` leaves."""
        if not self._can_list("fetchOpenOrders"):
            return
        try:
            others, _, failure = await self._list_others(sym)
            ids = [i for i, (o, _) in others.items() if not self._may_be_under_way(sym, o)]
        except asyncio.CancelledError:
            self._tell(sym, RuntimeError(
                "the broker has closed before the exchange has shown which orders are still open"))
            return
        except Exception:
            logger.exception("ccxt broker: the open orders of %s were not read", sym)
            return
        if len(ids) < len(others) or failure is not None and _is_network_error(failure):
            self._others_asked.discard(sym)
        if ids:
            logger.warning(
                "ccxt broker: cancel_all_orders() cancels the orders that this broker has placed. "
                "%s has others open on %s, and they stay: %s%s. To cancel every order of the "
                'symbol on the account, pass cancel_all="account" to CcxtBroker',
                self.exchange_id, sym, ", ".join(ids[:_OTHERS_NAMED]),
                f" and {len(ids) - _OTHERS_NAMED} more" if len(ids) > _OTHERS_NAMED else "")

    async def _cancel_others(self, sym: str) -> None:
        """Cancel the open orders of the symbol that this broker has not placed.
        An order that it has sent meanwhile stays."""
        if not self._can_list("fetchOpenOrders"):
            self._tell(sym, RuntimeError(
                f"CANCEL_ALL: {self.exchange_id} has no list of open orders, so only those that "
                "this broker has placed are cancelled"))
            return
        tried: set = set()
        waited = False
        for _ in range(_MOST_PAGES):
            others, full, _ = await self._list_others(sym)
            new = {i: other for i, other in others.items() if i not in tried}
            kept = [i for i, (o, _) in new.items() if self._may_be_under_way(sym, o, later=True)]
            if kept:
                logger.warning(
                    "ccxt broker: cancel_all_orders() leaves these orders open on %s: %s. The "
                    "strategy may have sent them after it", sym, ", ".join(kept))
            tried.update(new)
            await asyncio.gather(*(self._cancel_other(sym, i, flag)
                                   for i, (_, flag) in new.items() if i not in kept))
            # A full list may be the first page alone, and for a moment it still
            # shows what has been cancelled.
            if not full or waited and not new:
                return
            waited = not new
            if waited:
                await asyncio.sleep(_LIST_IS_LATE)
        self._tell(sym, RuntimeError(
            f"CANCEL_ALL: {self.exchange_id} goes on showing orders that this broker has not "
            f"placed, after {len(tried)} of them"))

    async def _cancel_other(self, sym: str, ccxt_id: str, flag: dict) -> None:
        try:
            await self.exchange.cancel_order(ccxt_id, sym, *([flag] if flag else ()))
        except Exception as e:
            if not _is_order_not_found(e):
                self._tell(sym, RuntimeError(
                    f"CANCEL_ALL: ccxt order {ccxt_id}, which this broker has not placed, is not "
                    f"cancelled: {type(e).__name__}: {e}"))

    async def _list_others(self, sym: str) -> tuple:
        """The open orders of the symbol that this broker does not know for its
        own, as ccxt id -> (order, ``params`` of its cancel), whether a list may
        have more, and the first error of a list. An order whose placement got no
        answer is its own: here it is found."""
        others: dict = {}
        full = False
        failure: Optional[Exception] = None
        try:
            await self._learn_account_mode()
        except Exception as e:
            failure = e
        for params, flag in self._lists_of_open_orders(sym):
            try:
                async with self._asking:
                    orders = await self.exchange.fetch_open_orders(
                        sym, *((None, None, dict(params)) if params else ()))
            except Exception as e:
                failure = failure or e
                continue
            full = full or len(orders or []) >= _SMALLEST_PAGE
            for o in orders or []:
                ccxt_id = str(o.get("id") or "")
                if ccxt_id and o.get("symbol") in (None, sym):
                    plan = _raw_value(o, ("planType",)) if "planType" in params else ""
                    others[ccxt_id] = o, {**flag, **({"planType": plan} if plan else {})}
        if failure is not None:
            self._tell(sym, RuntimeError(
                f"{self.exchange_id} has not shown every open order of {sym}: "
                f"{type(failure).__name__}: {failure}"))
        for ccxt_id, (o, _) in list(others.items()):
            placement = self._placements_by_client_id.get(_client_id_of(o))
            named = placement is not None and self._is_named(placement, o)
            if named and placement.doubt is not None:
                self._placement_found(placement, self._sized_as_sent(o, sym))
            if named or getattr(self._progress_of(ccxt_id), "lrvx_id", 0):
                del others[ccxt_id]
        return others, full, failure

    def _lists_of_open_orders(self, sym: str) -> list:
        """The ``params`` of each list an open order of the symbol may be in, and
        those that cancel an order of that list."""
        ordinary: tuple = ({}, {})
        name, spot = self._table_name, self._is_spot(sym)
        if self._kucoin_unified_account():
            return [ordinary]
        unified = name == "bitget" and self._unified_account
        known = _CONDITIONAL_LISTS.get(name) or (
            None if spot or unified else _CONDITIONAL_LISTS_ON_CONTRACTS.get(name))
        if known is not None:
            return [ordinary, *known]
        feature = getattr(self.exchange, "feature_value", None)
        if feature is None or not feature(sym, "fetchOpenOrders", "trigger"):
            return [ordinary]
        return [ordinary, ({"trigger": True},
                           {"trigger": True} if self._keeps_conditional_apart(sym) else {})]

    def _may_be_under_way(self, sym: str, o: Mapping[str, Any], later: bool = False) -> bool:
        """Whether ``o``, which this broker does not know, may be the order of a
        request that has not been answered, or the one that a conditional order
        has placed. With ``later``, of those that no cancel has been asked for."""
        return (any(edit.symbol == sym and not (later and edit.cancel_requested)
                    for edit in self._running_edits.values())
                or any(placement.symbol == sym and not (later and placement.cancel_requested)
                       and self._may_be(placement, o) is not False
                       for placement in self._pending_placements.values())
                or any(not progress.over and self._could_have_placed(progress, o) is not False
                       and not (later and progress.condition.cancel_requested)
                       for progress in self._order_progress.values()))

    # One edit of an order at a time. On many exchanges an edit gives the
    # order a new id, and a second one sent with the old id is refused, or
    # places an order nobody asked for. A cancel never waits.

    def _request_sent(self, lrvx_id: int) -> None:
        self._order_requests.setdefault(lrvx_id, _OrderRequests()).running += 1

    def _request_answered(self, lrvx_id: int) -> None:
        requests = self._order_requests[lrvx_id]
        requests.running -= 1
        if requests.running:
            return
        if requests.turn is not None and not requests.turn.done():
            requests.turn.set_result(True)
        else:
            del self._order_requests[lrvx_id]

    def _drop_waiting_modify(self, lrvx_id: int) -> None:
        requests = self._order_requests.get(lrvx_id)
        if requests is not None and requests.turn is not None:
            if not requests.turn.done():
                requests.turn.set_result(False)
            requests.waiting = requests.turn = None
            if not requests.running:
                del self._order_requests[lrvx_id]

    async def _turn_to_modify(self, lrvx_id: int, sig: Any) -> Any:
        """Wait for the answers to the requests sent for the order before.

        Returns the signal to send now, counted as sent, or None when a later
        modify or a cancel has taken its place.
        """
        requests = self._order_requests.get(lrvx_id)
        if requests is None:
            self._request_sent(lrvx_id)
            return sig
        earlier = requests.waiting
        if earlier is not None and float(getattr(sig, "new_price", 0.0) or 0.0) <= 0:
            # "Keep the price" means the one asked for last.
            sig = _SignalAsModified(sig, new_price=earlier.new_price)
        self._drop_waiting_modify(lrvx_id)
        if not requests.running:
            self._request_sent(lrvx_id)
            return sig
        turn = asyncio.get_running_loop().create_future()
        requests.waiting, requests.turn = sig, turn
        try:
            await turn
        except asyncio.CancelledError:
            if requests.turn is turn:
                self._drop_waiting_modify(lrvx_id)
            raise
        if requests.turn is not turn:
            return None
        requests.waiting = requests.turn = None
        requests.running += 1
        return sig

    def _edit_is_a_new_order(self) -> bool:
        """Whether ``edit_order`` is the one of ccxt's base class, which
        cancels the order and calls ``create_order``. ``has`` does not tell: it
        says False on some of these exchanges, and 'emulated' on some that
        have an edit of their own."""
        for cls in type(self.exchange).__mro__:
            if cls.__module__.startswith("ccxt.") and "edit_order" in vars(cls):
                return cls.__module__.endswith(".base.exchange")
        has = getattr(self.exchange, "has", None) or {}
        return has.get("editOrder") == "emulated"

    def _edit_size_includes_filled(self, ccxt_sym: Optional[str]) -> bool:
        # An older ccxt has no edit of its own for some of these exchanges.
        if self._edit_is_a_new_order():
            return False
        return (self._table_name in _EDIT_SIZE_INCLUDES_FILLED
                or (self._table_name in _SWAP_EDIT_SIZE_INCLUDES_FILLED
                    and not self._is_spot(ccxt_sym)))

    def _edit_params(self, placed: _PlacedOrder) -> dict:
        """The ``params`` of the edit after which the order is ``placed``: all
        of them when it places a new order, else what the exchange's own edit
        would drop."""
        signal = placed.signal
        if self._edit_is_a_new_order():
            params = self._params_of(placed.symbol, signal)
            if placed.ccxt_type == "trailing_stop_market" and signal.trigger_price > 0:
                params["stopPrice"] = signal.trigger_price
            return params
        params = self._restated(placed)
        if signal.trigger_price > 0:
            params["stopPrice"] = signal.trigger_price
        return params

    def _restated(self, placed: _PlacedOrder) -> dict:
        """The flags of the order that the exchange's own edit would drop."""
        signal = placed.signal
        name, spot = self._table_name, self._is_spot(placed.symbol)
        post_only = _EDIT_POST_ONLY.get(name, {})
        if spot:
            post_only = _SPOT_EDIT_POST_ONLY.get(name, post_only)
            if name in _SPOT_EDIT_LOSES_POST_ONLY and self._is_post_only(signal):
                self._warn_post_only_lost()
        params = {}
        if post_only or name in _EDIT_REDUCE_ONLY:
            asked = self.order_params(placed.symbol, signal) or {}
            if asked.get("postOnly") or self._is_post_only(signal):
                params.update(post_only)
            if asked.get("reduceOnly") and name in _EDIT_REDUCE_ONLY:
                params["reduceOnly"] = True
        return params

    def _edit_request(self, placed: _PlacedOrder, price: Optional[float],
                      last_price: Optional[float]) -> _triggers.Request:
        """The edit after which a waiting order that was placed by a request of
        _ccxt_triggers is ``placed``."""
        market, signal, sent = self._market(placed.symbol), placed.signal, placed.request.params
        if placed.ccxt_type == "trailing_stop_market":
            _triggers.refuse_edit(market, "TRAILING_STOP", "a modify says nothing of its distance")
        order = _triggers.Trigger(
            placed.side, placed.ccxt_type.startswith("take_profit"), placed.trigger_price, price,
            bool(sent.get("reduceOnly")))
        recipe = _triggers.edit_of(market)
        anew = self._edit_is_a_new_order()
        if recipe is not None and recipe.replaces != anew:
            _triggers.refuse_edit(market, order.name, "the installed ccxt has another edit of it")
        if anew and recipe is not None:
            request = self._trigger_request(placed.symbol, signal, order)
        else:
            request = self._with_rounded_price(
                placed.symbol, order,
                _triggers.edit(market, order, sent, self._restated(placed)))
        if request.compare:
            _triggers.check_side(market, order, request.trigger_price, last_price)
        return request

    def _warn_post_only_lost(self) -> None:
        if self._warned_post_only_lost:
            return
        self._warned_post_only_lost = True
        logger.warning(
            "ccxt broker: %s replaces an order that is modified and cannot keep it post-only; "
            "cancel the order and place a new one instead", self.exchange_id)

    async def _modify(self, sym: Optional[str], side: str, sig: Any) -> None:
        lrvx_id = int(getattr(sig, "order_id", 0) or 0)
        new_qty = float(getattr(sig, "new_quantity", 0.0) or 0.0)
        if new_qty <= 0:
            raise ValueError(f"MODIFY: non-positive new_quantity {new_qty!r}")
        sig = await self._turn_to_modify(lrvx_id, sig)
        if sig is None:
            return
        try:
            last_price = None
            placed = self._placed_orders.get(lrvx_id)
            if (placed is not None and placed.request is not None and placed.request.compare
                    and not self._has_triggered(lrvx_id)):
                last_price = await self._last_price(placed.symbol)
                if self._order_requests[lrvx_id].running > 1:
                    return  # a cancel has gone out meanwhile
            ccxt_id = self._lrvx_to_ccxt_order.get(lrvx_id, "")
            try:
                await self._edit(lrvx_id, sym, side, sig, last_price)
            except Exception as e:
                if _is_order_not_found(e):
                    await self._ask_where_it_is(ccxt_id)
                raise
        finally:
            self._request_answered(lrvx_id)

    def _has_triggered(self, lrvx_id: int) -> bool:
        progress = self._progress_of(self._lrvx_to_ccxt_order.get(lrvx_id, ""))
        condition = progress.condition if progress is not None else None
        return condition is not None and condition.triggered

    async def _edit(self, lrvx_id: int, sym: Optional[str], side: str, sig: Any,
                    last_price: Optional[float] = None) -> None:
        ccxt_id = self._lrvx_to_ccxt_order.get(lrvx_id)
        if ccxt_id is None:
            raise ValueError(
                f"MODIFY: no ccxt order id tracked for lrvx order_id={lrvx_id}"
            )
        new_price = float(getattr(sig, "new_price", 0.0) or 0.0)
        new_qty = float(sig.new_quantity)
        edit = getattr(self.exchange, "edit_order", None)
        if edit is None:
            raise UnsupportedOrderType(
                f"exchange {self.exchange_id} does not support edit_order"
            )
        # The signal carries no symbol, side or type: they are the order's.
        # An order placed outside _track_order falls back to what the signal
        # says and to 'limit'.
        placed = self._placed_orders.get(lrvx_id)
        ccxt_type = "limit"
        price = new_price if new_price > 0 else None
        params: dict = {}
        progress = self._progress_of(ccxt_id)
        condition = progress.condition if progress is not None else None
        number, _ = self._name_of(ccxt_id)
        if condition is not None:
            if self._awaits_placed(progress):
                raise ValueError(
                    f"MODIFY: order {lrvx_id} (ccxt order {ccxt_id}) has triggered, and the order "
                    "it has placed is not known")
            if placed is not None and condition.triggered:
                # An ordinary limit order by now.
                placed = replace(placed, ccxt_type="limit", trigger_price=0.0, request=None,
                                 signal=_SignalAsModified(placed.signal, order_type="LIMIT"))
        if placed is not None:
            sym = placed.symbol or sym
            side = placed.side or side
            ccxt_type = placed.ccxt_type
            limit, trigger = getattr(placed.signal, "price", 0.0), placed.trigger_price
            if ccxt_type in _TRIGGER_AT_MARKET_TYPES:
                # No limit price: the one price a modify carries is the trigger.
                trigger, price = price or trigger, None
            else:
                limit = price or limit
                price = limit or None
            signal = _SignalAsModified(
                placed.signal, quantity=new_qty, trigger_price=trigger, price=limit,
                order_type=placed.signal.order_type)
            placed = replace(placed, trigger_price=trigger, signal=signal)
            if placed.request is None:
                params = self._edit_params(placed)
            else:
                request = self._edit_request(placed, price, last_price)
                ccxt_type, price, params = request.type, request.price, dict(request.params)
        size, filled = new_qty, progress.filled if progress is not None else 0.0
        if self._edit_size_includes_filled(sym):
            # Both are multiples of 1e-8, their sum as floats need not be, and
            # ccxt cuts off what is smaller than the step of the market.
            size = round(filled + new_qty, 8)
        extra = (params,) if params else ()
        running = self._running_edits[ccxt_id] = _RunningEdit(symbol=sym)
        try:
            res = await edit(number, sym, ccxt_type, side, size, price, *extra)
            if placed is not None and lrvx_id in self._placed_orders:
                self._placed_orders[lrvx_id] = placed
            if condition is not None:
                if condition.placed_id is None:
                    condition.quantity = new_qty
                else:
                    condition.resized = float(self._rounded(
                        "amount_to_precision", sym, round(filled + new_qty, 8)))
                if placed is not None:
                    condition.limit_price = _limit_price(placed.signal)
                    condition.worst_price = float(price or 0.0)
                condition.client_id = _client_id_in(params) or condition.client_id
            # An exchange that edits by cancel-and-replace answers with a new id.
            new_id = _id_after_edit(number, res)
            replaced = new_id != number
            if replaced:
                self._note_order_replaced(lrvx_id, ccxt_id, new_id, placed, sym)
            # The answer says where the order stands now, like the answer to a
            # placement: a fill it carries is reported, and an order it reports
            # finished is closed.
            if isinstance(res, dict):
                answer = self._as_conditional({**res, "id": new_id})
                self._report_order(answer)
                if str(answer.get("status", "")) in _TERMINAL_ORDER_STATUSES:
                    self._note_order_closed(answer)
        finally:
            del self._running_edits[ccxt_id]
            self._handle_kept_updates(answered=ccxt_id)
        if replaced and running.cancel_requested and lrvx_id in self._lrvx_to_ccxt_order:
            await self._send_cancel(lrvx_id, new_id, sym)

    def _note_order_replaced(self, lrvx_id: int, ccxt_id: str, new_id: str,
                             placed: Optional[_PlacedOrder], sym: Optional[str]) -> None:
        """An edit put the order ``new_id`` in the place of ``ccxt_id``."""
        self._lrvx_to_ccxt_order[lrvx_id] = new_id
        if placed is not None:
            self._placed_orders[lrvx_id] = placed
        old = self._progress_of(ccxt_id)
        if old is None and placed is not None:
            old = _OrderProgress(lrvx_id=lrvx_id, symbol=sym, side=placed.side,
                                 order_type=_LRVX_ORDER_TYPE.get(placed.ccxt_type, "limit"))
        if old is not None:
            # Nothing of the new order is filled yet. What the strategy has
            # heard of the order stays heard, a cancel included. In the place
            # of one that has triggered comes an ordinary order.
            waits = old.condition is not None and not old.condition.triggered
            self._order_progress[new_id] = replace(
                old, filled=0.0, cost=0.0, end_unknown=False,
                fee=0.0, fee_filled=0.0, fee_from=0.0, fee_counted=0.0,
                condition=replace(old.condition) if waits else None)
            old.over = old.end_unknown = True
            self._keep_finished(ccxt_id, old)
        if sym:
            ids = self._ccxt_orders_by_sym.setdefault(sym, set())
            ids.discard(ccxt_id)
            ids.add(new_id)

    def _progress_of(self, ccxt_id: str) -> Optional[_OrderProgress]:
        ccxt_id = self._placed_by.get(ccxt_id, ccxt_id)
        return self._order_progress.get(ccxt_id) or self._finished_orders.get(ccxt_id)

    def _keep_finished(self, ccxt_id: str, progress: _OrderProgress) -> None:
        self._order_progress.pop(ccxt_id, None)
        self._finished_orders[ccxt_id] = progress
        while len(self._finished_orders) > _FINISHED_ORDERS_KEPT:
            _, oldest = self._finished_orders.popitem(last=False)
            if oldest.condition is not None:
                self._placed_by.pop(oldest.condition.placed_id, None)

    # ── Position reconciliation ───────────────────────────────────────

    async def _fetch_positions(self, held: Iterable[str] = ()) -> tuple:
        """The account's positions in the registered symbols, as (ccxt symbol,
        position, size, average entry price), and the set of the symbols whose
        position is not known.

        The balance is fetched as well: a spot symbol has no other position.
        Both calls are best-effort. ``fetch_positions`` is a derivatives
        concept; spot-only exchanges raise ``NotSupported``, which the broker
        swallows and proceeds with an empty position list.

        If the answer leaves out a symbol of ``held``, or one that the exchange
        does not tell of unasked, it is asked for that symbol.
        """
        goes_on = self._runner is not None
        spot = [ccxt_sym for ccxt_sym in self._ccxt_to_sym if self._is_spot(ccxt_sym)]
        unknown: set = set()
        balance: Any = None
        if goes_on and not (spot and self.spot_position == "balance"):
            # What the account has is not what the strategies hold.
            unknown.update(spot)
        else:
            options = getattr(self.exchange, "options", None) or {}
            elsewhere = spot and options.get("defaultType") in _CONTRACT_TYPES
            try:
                balance = await self.exchange.fetch_balance(
                    *([{"type": "spot"}] if elsewhere else []))
            except asyncio.CancelledError:
                raise
            except BaseException as e:
                unknown.update(spot)
                if spot and self.spot_position == "balance":
                    what = ("is not compared with the account" if goes_on else "starts at zero")
                    e = RuntimeError(f"the position {what} in {', '.join(spot)}, because the "
                                     f"balance is not known: {type(e).__name__}: {e}")
                if self.on_error:
                    self.on_error("balance", e)

        contracts = [ccxt_sym for ccxt_sym in self._ccxt_to_sym if ccxt_sym not in spot]
        # HashKey answers for one symbol at a time.
        one_by_one = self._table_name == "hashkey"
        positions = [] if one_by_one else await self._ask_positions()
        if positions is None:
            unknown.update(contracts)
            positions = []
        told = {pos.get("symbol") for pos in positions}
        for ccxt_sym in [sym for sym in contracts if sym not in told and sym not in unknown
                         and (one_by_one or sym in held or self._is_left_out(sym))]:
            answer = await self._ask_positions([ccxt_sym], *self._position_params(ccxt_sym))
            if answer is None:
                unknown.add(ccxt_sym)
            positions = positions + [pos for pos in answer or () if pos.get("symbol") == ccxt_sym]

        found = []
        for pos in positions:
            ccxt_sym = pos.get("symbol", "")
            if ccxt_sym not in self._ccxt_to_sym:
                continue
            size = pos.get("contracts")
            if not size and pos.get("amount") is not None:
                size = pos["amount"]
            if (size is None and (pos.get("entryPrice") or pos.get("notional"))
                    and self._owners(ccxt_sym)):
                unknown.add(ccxt_sym)
                what = "is not compared with it" if goes_on else "starts at zero"
                self._tell(ccxt_sym, RuntimeError(
                    f"{self.exchange_id} has a position in {ccxt_sym}, and ccxt does not say how "
                    f"large it is: the position of the strategy {what}"))
            qty = float(size or 0.0)
            avg = float(pos.get("entryPrice") or pos.get("average") or 0.0)
            if qty != 0:
                found.append((ccxt_sym, pos, qty, avg))
        if balance and self.spot_position != "zero":
            told = {ccxt_sym for ccxt_sym, *_ in found}
            found += await self._spot_positions(
                balance, [ccxt_sym for ccxt_sym in spot if ccxt_sym not in told], unknown)
        return found, unknown

    def _is_left_out(self, ccxt_sym: str) -> bool:
        market = self._market_of(ccxt_sym)
        if self._table_name == "hyperliquid":
            # A market of a builder's exchange, as "xyz:TSLA".
            return ":" in (market.get("baseName") or "")
        return self._table_name in _POSITIONS_LEFT_OUT and (
            market.get("settle") not in (None, "USDT") or market.get("swap") is False)

    def _position_params(self, ccxt_sym: str) -> list:
        """The argument after the symbol, for the exchanges where ccxt does not
        go by the symbol when it chooses what to ask."""
        market = self._market_of(ccxt_sym)
        if self._table_name in ("gate", "gateeu") and market.get("settle"):
            return [{"settle": market["settle"].lower()}]
        if self._table_name == "binance" and market.get("option"):
            return [{"method": "option"}]
        if self._table_name in ("binance", "xt") and market.get("inverse"):
            return [{"subType": "inverse"}]
        return []

    async def _ask_positions(self, *args: Any) -> Optional[list]:
        """What ``fetch_positions`` answers, or None."""
        try:
            res = await self.exchange.fetch_positions(*args)
            return res if isinstance(res, list) else None
        except asyncio.CancelledError:
            raise
        except BaseException as e:
            msg = str(e).lower()
            if "notsupported" not in type(e).__name__.lower() and "not support" not in msg:
                if self.on_error:
                    self.on_error("positions", e)
            return None

    def _two_legs(self, positions: list) -> dict:
        """ccxt symbol -> the two positions in words, for the symbols of the
        strategies in which the account has both a long and a short one."""
        sizes: dict = {}
        for ccxt_sym, pos, qty, _ in positions:
            sizes.setdefault(ccxt_sym, []).append(_signed_size(pos, qty))
        return {ccxt_sym: f"a long position of {_plain(sum(s for s in held if s > 0))} and a short "
                          f"one of {_plain(-sum(s for s in held if s < 0))}"
                for ccxt_sym, held in sizes.items()
                if min(held) < 0 < max(held) and self._owners(ccxt_sym)}

    def _lost_placements(self) -> list:
        """Those whose outcome is not known, where a client order id names the
        order."""
        return [p for p in self._placements_by_client_id.values() if p.doubt is not None]

    async def _look_again(self, placement: _PendingPlacement) -> bool:
        """Look once for an order that was not found before. Returns whether it
        is known now what has become of it."""
        listed: dict = {}
        try:
            async with self._asking:
                all_shown = await self._list_orders(placement, listed)
        except Exception as e:
            self._tell(placement.symbol, e)
            return False
        if placement.doubt is None:
            return True
        o, alike = self._pick_out(placement, listed)
        if o is not None:
            self._placement_found(placement, o)
            return True
        # An exchange may show a new order late.
        since = time.time() * 1000 - placement.sent_ms
        return all_shown and not alike and since > 1000 * sum(self.placement_search_delays)

    async def _settle_orders(self) -> set:
        """Ask about every order whose end is not known, and report the fills
        that were missed. Returns the ccxt symbols in which a fill may still be
        missing."""
        lost = self._lost_placements()
        found = await asyncio.gather(*map(self._look_again, lost))
        unsettled = {p.symbol for p, known in zip(lost, found) if not known}
        orders = [(sym, ccxt_id) for sym, ccxt_id in self._orders_not_ended(lambda *_: True)
                  if self._can_be_asked_about(ccxt_id) or unsettled.add(sym)]
        fetch = self._fetch_order() if orders else None
        if fetch is None:
            unsettled.update(sym for sym, _ in orders)
        else:
            answers = await asyncio.gather(*(
                self._ask(fetch, sym, ccxt_id, early=False) for sym, ccxt_id in orders))
            unsettled.update(sym for (sym, _), answer in zip(orders, answers) if answer is False)
        await asyncio.gather(*(self._take_fee_from_trades(ccxt_id, progress)
                               for ccxt_id, progress in self._fees_not_known()),
                             return_exceptions=True)
        for requests in (self._pending_placements, self._running_edits):
            unsettled.update(request.symbol for request in requests.values())
        return unsettled

    def _held(self) -> dict:
        """ccxt symbol -> what the strategies that trade it hold."""
        return {ccxt_sym: round(sum(s.position(int(sym)) for s in self._owners(ccxt_sym)), 8)
                for ccxt_sym, sym in self._ccxt_to_sym.items() if self._owners(ccxt_sym)}

    async def _correct_positions(self) -> None:
        """Let each strategy hold what the account has, and tell where that was
        not so. Fills may have been missed while there was no ``run()``, and
        somebody else may have traded."""
        await self._settle_orders()
        for asked in range(_POSITIONS_COMPARED_TIMES):
            if asked:
                await asyncio.sleep(_POSITIONS_COMPARED_EVERY)
            held = self._held()
            positions, unknown = await self._fetch_positions([sym for sym, size in held.items()
                                                              if size])
            legs, account = self._two_legs(positions), {}
            for ccxt_sym, size in held.items():
                of_symbol = [(_signed_size(pos, qty), avg) for sym, pos, qty, avg in positions
                             if sym == ccxt_sym]
                there = round(sum(s for s, _ in of_symbol), 8)
                if ccxt_sym not in unknown and (ccxt_sym in legs
                                                or not self._is_same(ccxt_sym, size, there)):
                    entry = sum(s * avg for s, avg in of_symbol) / there if there else 0.0
                    account[ccxt_sym] = (there, entry)
                elif ccxt_sym not in unknown and self._held()[ccxt_sym] == size:
                    self._fees_are_in_position(ccxt_sym)
            if not account:
                return
            # What was filled before the account was asked is in its position,
            # and may not have been reported.
            unsettled = await self._settle_orders()
            now = self._held()
        for ccxt_sym, (there, entry) in account.items():
            if ccxt_sym in legs or not self._is_same(ccxt_sym, now[ccxt_sym], there):
                self._correct_position(
                    ccxt_sym, now[ccxt_sym], there, entry, legs.get(ccxt_sym),
                    ccxt_sym in unsettled or now[ccxt_sym] != held[ccxt_sym])

    def _is_same(self, ccxt_sym: str, held: float, there: float) -> bool:
        """Whether the account has what the strategies hold. Of coins it may
        have a rest that no order can sell."""
        return there == (self._in_orders(ccxt_sym, held) if self._is_spot(ccxt_sym) else held)

    def _correct_position(self, ccxt_sym: str, held: float, there: float, entry: float,
                          legs: Optional[str], unsettled: bool) -> None:
        owners = self._owners(ccxt_sym)
        what = (f"the strategy holds {_plain(held)} in {ccxt_sym}, and {self.exchange_id} has "
                f"{f'both {legs}' if legs else _plain(there)}")
        if legs:
            what += ". The position of the strategy stays"
        elif unsettled:
            what += (". The position of the strategy stays: it is not known what has become of "
                     "some of its orders, and their fills may still be reported")
        elif len(owners) > 1:
            what = (f"the {len(owners)} strategies in {ccxt_sym} hold {_plain(held)} together, and "
                    f"{self.exchange_id} has {_plain(there)}. Their positions stay: nobody says "
                    "whose the difference is. Call broker.runner.correct_position(strategy, "
                    "symbol, position, avg_entry_price) for the one it belongs to")
        else:
            try:
                self._runner.correct_position(
                    owners[0], int(self._ccxt_to_sym[ccxt_sym]), there, entry)
            except Exception as e:
                self._tell(ccxt_sym, e)
                return
            self._fees_are_in_position(ccxt_sym)
            # What is left of the position is not left by the fees of before.
            sym = int(self._ccxt_to_sym[ccxt_sym])
            for key in [key for key in self._coin_fees if key[1] == sym]:
                del self._coin_fees[key]
            what += (f". The position of the strategy is {_plain(there)} now, and there is no "
                     "on_fill for the difference")
        self._tell(ccxt_sym, RuntimeError(what))

    async def _spot_positions(self, balance: Mapping[str, Any], symbols: list,
                              unknown: set) -> list:
        """The coins that the account has of the spot symbols of the strategies,
        in the form of ``_fetch_positions()``. Without ``spot_position`` the log
        names them, and there are none."""
        held: dict = {}
        for ccxt_sym in symbols:
            coin = self._market_of(ccxt_sym).get("base")
            size = self._in_orders(ccxt_sym, _total_of(balance, coin))
            if size and self._owners(ccxt_sym):
                held.setdefault(coin, {})[ccxt_sym] = size
        if held and self.spot_position is None:
            logger.warning(
                "ccxt broker: %s has %s on the account, and the position of the strategy starts at "
                'zero in %s. To start with what the account has, pass spot_position="balance" to '
                'CcxtBroker; to start at zero without this warning, spot_position="zero"',
                self.exchange_id,
                ", ".join(f"{_plain(max(sizes.values()))} {coin}" for coin, sizes in held.items()),
                ", ".join(ccxt_sym for sizes in held.values() for ccxt_sym in sizes))
            return []
        positions = []
        # These have an entry, and what is left of them may be too little to sell.
        known = self._held() if self._runner is not None else {}
        for coin, sizes in held.items():
            ccxt_sym, size = next(iter(sizes.items()))
            if len(sizes) > 1:
                unknown.update(sizes)
                if self._runner is not None:
                    continue
                self._tell(ccxt_sym, ValueError(
                    f"the {_plain(size)} {coin} of the account could be the position in any of "
                    f"{', '.join(sizes)}; none was given it. Call broker.runner.seed_position("
                    "strategy, symbol, position, avg_entry_price) for the one that holds it"))
                continue
            if known.get(ccxt_sym, 0.0) > 0:
                positions.append((ccxt_sym, {}, size, 0.0))
                continue
            price = await self._price_of_entry(ccxt_sym)
            least = ((self._market_of(ccxt_sym).get("limits") or {}).get("cost") or {}).get("min")
            if not price or abs(size) * price >= (least or 0.0):
                positions.append((ccxt_sym, {}, size, price))
        return positions

    def _in_orders(self, ccxt_sym: str, size: float) -> float:
        """What of ``size`` orders can trade: cut to the step of the exchange,
        and 0 if it takes no order as small."""
        least = ((self._market_of(ccxt_sym).get("limits") or {}).get("amount") or {}).get("min")
        cut = self._cut_to_step(ccxt_sym, abs(size))
        return math.copysign(cut, size) if cut >= (least or 0.0) else 0.0

    def _cut_to_step(self, ccxt_sym: str, size: float) -> float:
        try:
            return float(self.exchange.amount_to_precision(ccxt_sym, size)) if size else 0.0
        except Exception as e:
            # ccxt refuses what is less than one step.
            return 0.0 if _is_exchange_error(e) else size

    async def _price_of_entry(self, ccxt_sym: str) -> float:
        """The last price, or 0.0 when it is not known."""
        why = "the ticker has none"
        try:
            price = float((await self.exchange.fetch_ticker(ccxt_sym)).get("last") or 0.0)
            if price:
                return price
        except asyncio.CancelledError:
            raise
        except Exception as e:
            why = f"{type(e).__name__}: {e}"
        self._tell(ccxt_sym, RuntimeError(
            "the position starts with the balance of the account and without an entry price, "
            f"because the last price is not known: {why}"))
        return 0.0

    def _tell_initial_position(self, ccxt_sym: str, qty: float, avg: float) -> None:
        for strat in self._strategies:
            fn = getattr(strat, "on_initial_position", None)
            if callable(fn):
                try:
                    fn(ccxt_sym, qty, avg)
                except BaseException as e:
                    if self.on_error:
                        self.on_error(ccxt_sym, e)

    def _owners(self, ccxt_sym: str) -> list:
        """The strategies that trade the symbol."""
        sym = int(self._ccxt_to_sym[ccxt_sym])
        return [s for s in self._strategies
                if sym in [int(x) for x in getattr(s, "symbols", [])]]

    def _seed_position(self, ccxt_sym: str, pos: Mapping[str, Any], qty: float,
                       avg: float) -> None:
        """Tell the runner what the account already holds, so the strategy
        reads it from ``ctx.position`` and ``self.position()``.

        A runner keeps a position per strategy and an account's position
        names none, so it is seeded only when exactly one attached strategy
        trades the symbol. With several, none is seeded and ``on_error``
        says so: call ``runner.seed_position`` for the one it belongs to.
        """
        signed = _signed_size(pos, qty)
        sym = int(self._ccxt_to_sym[ccxt_sym])
        owners = self._owners(ccxt_sym)
        try:
            if len(owners) > 1:
                raise ValueError(
                    f"the account's position of {signed!r} in {ccxt_sym} could belong to any "
                    f"of {len(owners)} strategies attached to it; none was given it. Call "
                    "broker.runner.seed_position(strategy, symbol, position, "
                    "avg_entry_price) for the one that holds it")
            if owners:
                self._runner.seed_position(owners[0], sym, signed, avg)
        except BaseException as e:
            if self.on_error:
                self.on_error(ccxt_sym, e)

    # ── Order updates ─────────────────────────────────────────────────

    def _dispatch_order_update(self, o: Mapping[str, Any]) -> None:
        """One update of the orders stream: to the strategies, then, when
        the order is finished, out of the broker's maps."""
        if self._legacy_order_updates:
            ccxt_sym = str(o.get("symbol", ""))
            status = str(o.get("status", ""))
            filled = float(o.get("filled") or 0.0)
            avg = float(o.get("average") or o.get("price") or 0.0)
            for fn in self._legacy_order_updates:
                try:
                    fn(ccxt_sym, status, filled, avg)
                except BaseException as e:
                    if self.on_error:
                        self.on_error(ccxt_sym, e)
        self._take_order_update(o)

    def _take_order_update(self, o: Mapping[str, Any]) -> None:
        o = self._as_conditional(o)
        ccxt_id, client_id = str(o.get("id") or ""), _client_id_of(o)
        placement = self._placements_by_client_id.get(client_id)
        if (placement is not None and placement.doubt is not None
                and self._is_named(placement, o)):
            self._placement_found(placement, o)
            return
        if not self._waits_for_an_answer(ccxt_id) and self._progress_of(ccxt_id) is None:
            requests = {key for under_way in (self._running_edits, self._pending_placements)
                        for key, request in under_way.items()
                        if o.get("symbol") in (None, request.symbol)}
            if _tells_whose(client_id):
                requests = {key for key in requests if getattr(
                    self._pending_placements.get(key), "client_id", None) in (None, client_id)}
            if requests:
                self._strangers[ccxt_id] = requests
            else:
                self._wait_for_conditionals(ccxt_id, o)
        if _BY_A_CONDITIONAL in self._strangers.get(ccxt_id, ()):
            o = dict(o)  # ccxt writes the next update of the order into the same dict
        if self._waits_for_an_answer(ccxt_id) and not self._order_goes_on(ccxt_id, o):
            self._kept_updates.append((ccxt_id, o))
        else:
            self._handle_order_update(o)

    def _order_goes_on(self, ccxt_id: str, o: Mapping[str, Any]) -> bool:
        """Whether ``o`` tells of a known order that is not over. An edit
        under way says nothing against that: only the end of the order may be
        the edit's own doing."""
        remaining = o.get("remaining")
        return (self._progress_of(ccxt_id) is not None and o.get("status") == "open"
                and (remaining is None or float(remaining) > 0))

    def _waits_for_an_answer(self, ccxt_id: str) -> bool:
        return ccxt_id in self._running_edits or ccxt_id in self._strangers

    def _handle_kept_updates(self, answered: Union[int, str, None] = None) -> None:
        """Handle the updates that need not wait any more: an answer has named
        their order, or the request ``answered``, the last that could, has not."""
        for ccxt_id, requests in list(self._strangers.items()):
            requests.discard(answered)
            known = self._progress_of(ccxt_id) is not None
            if known or not requests:
                del self._strangers[ccxt_id]
            if not known and not requests:
                self._wait_for_conditionals(ccxt_id, self._last_kept(ccxt_id))
        kept, self._kept_updates = self._kept_updates, []
        for ccxt_id, o in kept:
            if self._waits_for_an_answer(ccxt_id):
                self._kept_updates.append((ccxt_id, o))
            else:
                self._handle_order_update(o)

    def _last_kept(self, ccxt_id: str) -> Mapping[str, Any]:
        return next((o for i, o in reversed(self._kept_updates) if i == ccxt_id), {})

    def _handle_order_update(self, o: Mapping[str, Any]) -> None:
        o = self._in_coins(self._as_conditional(o))
        self._report_order(o)
        if str(o.get("status", "")) in _TERMINAL_ORDER_STATUSES:
            self._note_order_closed(o)

    def _in_coins(self, o: Mapping[str, Any]) -> Mapping[str, Any]:
        """``o`` with what is filled of the order in coins, and its price, where
        ccxt does not tell them so."""
        ccxt_id = str(o.get("id") or "")
        progress = self._progress_of(ccxt_id)
        if self._table_name in _FILLED_IN_INFO:
            o = self._filled_in_info(o)
        if progress is None or progress.to_spend is None:
            return o
        if o.get("streamed"):
            if o.get("filled") or o.get("status") in _TERMINAL_ORDER_STATUSES:
                self._ask_what_is_bought(ccxt_id, progress)
            return {"id": ccxt_id, "symbol": progress.symbol, "status": "open",
                    "timestamp": o.get("timestamp")}
        if self._table_name in ("gate", "gateeu"):
            o = self._at_exact_price(o, progress.symbol)
        # The price may be that of the last fill, or the sum.
        filled, average = float(o.get("filled") or 0.0), float(o.get("average") or 0.0)
        if filled and not average:
            cost = float(o.get("cost") or 0.0)
            if not cost and o.get("status") == "closed":
                cost = progress.to_spend
            average = cost / filled
        return {**o, "average": average, "price": None, "remaining": None}

    def _filled_in_info(self, o: Mapping[str, Any]) -> Mapping[str, Any]:
        # On the stream of Poloniex ccxt adds each fill to the order it has.
        said = [i for i in (o.get("info"), *(t.get("info") for t in o.get("trades") or ()))
                if isinstance(i, Mapping)]
        coins, money = _FILLED_IN_INFO[self._table_name]
        last = max(said, key=lambda i: float(i.get(coins) or 0.0), default={})
        if last.get(coins) in (None, ""):
            return o
        filled, cost = float(last[coins]), float(last.get(money) or 0.0)
        o = {**o, "filled": filled}
        if filled and cost:
            o.update(cost=cost, average=cost / filled)
        if self._table_name == "poloniex":
            o["remaining"] = None
            if any(i.get("state") == "PARTIALLY_CANCELED" for i in said):
                o["status"] = "canceled"
        return o

    def _at_exact_price(self, o: Mapping[str, Any], ccxt_sym: str) -> Mapping[str, Any]:
        """Gate rounds the average price to the tick, and ccxt divides the sum by
        it. ``filled_amount`` is the exact size, but some answers have another
        number there: it is taken only if the rounding explains the difference.
        Near a price of 1 that would let the sum pass for the size."""
        info = o.get("info")
        if not isinstance(info, Mapping):
            return o
        filled, cost, average = (float(info.get(key) or 0.0) for key in (
            "filled_amount", "filled_total", "avg_deal_price"))
        tick = _precision_step((self._market_of(ccxt_sym).get("precision") or {}).get("price"),
                               getattr(self.exchange, "precisionMode", None)) or 0.0
        if (min(filled, cost, average) <= 0 or filled == cost
                or abs(cost / filled - average) > tick * (1 + 1e-6)):
            return o
        return {**o, "filled": filled, "cost": cost, "average": cost / filled}

    def _ask_what_is_bought(self, ccxt_id: str, progress: _OrderProgress) -> None:
        if not progress.over and ccxt_id not in self._buy_questions:
            question = self._buy_questions[ccxt_id] = asyncio.create_task(
                self._find_what_is_bought(ccxt_id, progress), name=f"ccxt-buy-{ccxt_id}")
            question.add_done_callback(lambda _: self._buy_questions.pop(ccxt_id, None))

    async def _find_what_is_bought(self, ccxt_id: str, progress: _OrderProgress) -> None:
        """Ask about a market buy until its end."""
        fetch = self._fetch_order()
        for pause in _BUY_ASKED_AFTER if fetch is not None else ():
            await asyncio.sleep(pause)
            if not progress.over:
                await self._ask(fetch, progress.symbol, ccxt_id, early=True)
            if progress.over:
                return
        self._tell(progress.symbol, RuntimeError(
            f"{self.exchange_id} has not said how much market order {progress.lrvx_id} (ccxt "
            f"order {ccxt_id}) has bought: the position may differ from the account's"))

    def _is_spent(self, progress: _OrderProgress, price: float) -> bool:
        """Whether what is left of the sum of a market buy buys no step of the
        size. Some exchanges cancel such a rest."""
        if progress.to_spend is None or price <= 0:
            return False
        left = float(self._rounded("cost_to_precision", progress.symbol, progress.to_spend))
        return not self._cut_to_step(
            progress.symbol, max(left - progress.cost, 0.0) / price)

    # Conditional orders. On most exchanges a stop that triggers places an
    # ordinary order with an id of its own, and the exchange tells of both, in
    # any order. The broker tracks the two as one, by the id of the stop:
    # _as_conditional() turns what is told of either into an update of it, and
    # _name_of() says by which id the exchange knows it now.

    def _trigger_flag(self, progress: _OrderProgress) -> dict:
        """The ``params`` without which ccxt does not find the conditional order."""
        name, spot = self._table_name, self._is_spot(progress.symbol)
        if not self._keeps_conditional_apart(progress.symbol):
            return {}
        if (progress.condition.trailing and name in _TRAILING_APART
                and not (name == "bitget" and spot)):
            return {"trailing": True}
        if progress.condition.closing and name == "htx":
            return {"stopLossTakeProfit": True}
        return {"trigger": True}

    def _keeps_conditional_apart(self, sym: Optional[str]) -> bool:
        """Whether a request about a conditional order of the symbol has to say
        that it is one."""
        name = self._table_name
        return not self._kucoin_unified_account() and (name in _CONDITIONAL_APART or name in (
            _CONDITIONAL_APART_ON_SPOT if self._is_spot(sym) else _CONDITIONAL_APART_ON_CONTRACTS))

    def _kucoin_unified_account(self) -> bool:
        """Such an account has one list for all of its orders. That of Bitget
        keeps the conditional ones apart, as the others do."""
        return bool(self._unified_account) and self.exchange_id != "bitget"

    def _name_of(self, ccxt_id: str) -> tuple:
        """The id by which the exchange knows the tracked order now, and the
        ``params`` a request about it needs."""
        progress = self._progress_of(ccxt_id)
        condition = progress.condition if progress is not None else None
        if condition is None:
            return ccxt_id, {}
        if condition.placed_id is not None:
            return condition.placed_id, {}
        if condition.triggered and self._table_name in _TRIGGERED_KEEPS_ID:
            return ccxt_id, {}
        return ccxt_id, self._trigger_flag(progress)

    def _places_another(self, progress: _OrderProgress) -> bool:
        """Whether the conditional order may place an order with another id."""
        name = self._table_name
        return name not in _TRIGGERED_KEEPS_ID or bool(self._unified_account) or (
            name in _TRIGGERED_MAY_KEEP_ID_ON_SPOT and self._is_spot(progress.symbol))

    def _can_be_asked_about(self, ccxt_id: str) -> bool:
        return not (self._table_name in _CONDITIONAL_NOT_FETCHED and self._name_of(ccxt_id)[1])

    def _awaits_placed(self, progress: Optional[_OrderProgress]) -> bool:
        """Whether this is a conditional order that has triggered, and the id of
        the order it has placed is still to come. One that is filled under its own
        id has placed none, where the exchange is not known to do so."""
        condition = progress.condition if progress is not None else None
        return (condition is not None and condition.triggered and condition.placed_id is None
                and self._places_another(progress)
                and (not progress.filled or bool(self._trigger_flag(progress))))

    def _conditional_of(self, o: Mapping[str, Any]) -> Optional[str]:
        """The id of the conditional order that ``o`` tells of, or of the one
        that is known to have placed the order ``o`` tells of."""
        ccxt_id = str(o.get("id") or "")
        if ccxt_id in self._placed_by:
            return self._placed_by[ccxt_id]
        progress = self._progress_of(ccxt_id)
        if progress is not None:
            return ccxt_id if progress.condition is not None else None
        if self._table_name in _PLACED_ORDER_NAMES_IT:
            conditional = _raw_value(o, ("algoOrderId",))
            if getattr(self._progress_of(conditional), "condition", None) is not None:
                return conditional
        client_id = _client_id_of(o)
        if not client_id or not ccxt_id:
            return None
        named = [i for i, known in (*self._order_progress.items(), *self._finished_orders.items())
                 if known.condition is not None and known.condition.client_id == client_id
                 and (known.condition.guessed or known.condition.placed_id is None
                      and i in self._order_progress)
                 and i not in self._running_edits]
        return named[0] if len(named) == 1 else None

    def _may_be_conditional(self, o: Mapping[str, Any]) -> bool:
        """Whether ``o`` tells of a conditional order of this broker, or of one
        that a request under way may have placed."""
        return (self._conditional_of(o) is not None
                or any(edit.symbol == o.get("symbol") for edit in self._running_edits.values())
                or any(placement.symbol == o.get("symbol")
                       and _is_conditional(placement.signal, placement.params)
                       for placement in self._pending_placements.values()))

    def _as_conditional(self, o: Mapping[str, Any]) -> Mapping[str, Any]:
        """``o`` as an update of the conditional order it tells of, by itself or
        by the order it has placed, with ``triggered`` added. Any other update
        is returned as it is.

        The status of the conditional order itself is not the end of it once it
        has triggered: that is the end of the order it has placed.
        """
        if not isinstance(o, Mapping) or "triggered" in o:
            return o
        tracked_id = self._conditional_of(o)
        if tracked_id is None:
            return o
        progress = self._progress_of(tracked_id)
        condition, name = progress.condition, self._table_name
        ccxt_id, status = str(o.get("id") or tracked_id), str(o.get("status") or "")
        word = _raw_value(o, _STATUS_FIELDS).lower()
        if not self._places_another(progress):
            # Bybit's "Triggered" lasts an instant, and "New" comes after it.
            triggered = ("triggered" in (status, word)
                         or word == "new" and name.startswith("bybit")
                         or bool(word and o.get("filled")))
            return {**o, "triggered": triggered,
                    "status": "open" if status == "triggered" else o.get("status")}

        placed_id = ccxt_id
        if ccxt_id == tracked_id:
            placed_id = _raw_value(o, _PLACED_ID_FIELDS.get(name, ()))
            if name in _TRIGGERED_KEEPS_ID and any(
                    field in (o.get("info") or ()) for field in _ORDINARY_ORDER_FIELDS):
                placed_id = tracked_id
        if placed_id:
            self._link(tracked_id, placed_id)
        if ccxt_id != tracked_id or placed_id == tracked_id or (
                # OKX gives the id of the conditional order to both.
                placed_id and name in ("myokx", "okcoin", "okx", "okxus")
                and word not in ("effective", "partially_effective", "order_failed")):
            return {**o, "id": tracked_id, "triggered": True}

        apart = bool(self._trigger_flag(progress))
        if word.startswith("fail"):
            status = "rejected"  # Bitget's word, which ccxt passes on
        filled = float(o.get("filled") or 0.0)
        size = float(o.get("amount") or condition.quantity)
        said = _raw_value(o, _FILLED_FIELDS) if o.get("info") else o.get("average")
        if apart and filled >= size * (1 - 1e-9) and not said:
            filled = 0.0  # ccxt's guess
        whole = filled >= (condition.resized or size) * (1 - 1e-9)
        if condition.placed_id is not None:
            # The order it has placed tells the price, and whether this is the whole
            # of it while an edit may be changing its size.
            if not o.get("average") or not whole and tracked_id in self._running_edits:
                filled = 0.0
            ended = status == "closed" and whole and filled > 0
        else:
            ended = (status in _ENDED_WITHOUT_FILL
                     or status == "closed" and filled > 0 and (whole or not apart))
        triggered = bool(
            condition.triggered or condition.placed_id or status == "closed" and not ended
            or word and filled
            or apart and (word in _TRIGGERED_WORDS or status == "triggered"
                          or _raw_value(o, ("isTriggered",)).lower() == "true"))
        if not ended and (triggered or status):
            status = "open"
        return {**o, "id": tracked_id, "status": status, "filled": filled or None,
                "remaining": o.get("remaining") if ended or not apart else None,
                "triggered": triggered}

    def _link(self, ccxt_id: str, placed_id: str, guessed: bool = False) -> None:
        """The conditional order ``ccxt_id`` has placed the order ``placed_id``,
        or goes on as an ordinary one if the two are the same. The word of the
        exchange goes before what was ``guessed``."""
        progress, known, finished = self._progress_of(ccxt_id), None, None
        condition = progress.condition
        if placed_id != ccxt_id:
            known = self._progress_of(placed_id)
        if known is not None and known.lrvx_id:
            return
        if condition.placed_id is not None:
            if not condition.guessed:
                return
            self._placed_by.pop(condition.placed_id, None)
            if progress.filled or progress.over:
                self._tell(progress.symbol, RuntimeError(
                    f"ccxt order {condition.placed_id} was taken for the one that conditional "
                    f"order {progress.lrvx_id} (ccxt order {ccxt_id}) has placed, and that is "
                    f"{placed_id}: the position may differ from the account's, and a cancel may "
                    f"have gone to {condition.placed_id}"))
            condition.resized = None
        condition.guessed = guessed
        if known is not None:
            finished = self._finished_orders.pop(placed_id, None)
            self._order_progress.pop(placed_id, None)
        condition.placed_id = placed_id
        self._placed_by[placed_id] = ccxt_id
        if known is not None:
            # Reported as nobody's order before: a fill of it has moved no
            # position yet.
            status = "open"
            if finished is not None:
                whole = known.filled >= condition.quantity * (1 - 1e-9)
                status = "closed" if whole else "canceled"
            self._handle_order_update({
                "id": ccxt_id, "symbol": known.symbol, "status": status, "filled": known.filled,
                "average": known.cost / known.filled if known.filled else None,
                "triggered": True})
        if self._strangers.pop(placed_id, None) is not None:
            self._handle_kept_updates()
        if condition.cancel_requested and not progress.over:
            condition.cancel_requested = False
            self._start_remembered_cancel(progress.lrvx_id, progress.symbol)

    def _could_have_placed(self, progress: _OrderProgress, o: Mapping[str, Any]) -> Optional[bool]:
        """Whether ``o`` has the side and the size of the conditional order, whose
        own order is not known, and is a market or a limit order as that one is.
        None when ``o`` does not say enough."""
        condition = progress.condition
        if (condition is None or condition.placed_id is not None or condition.ambiguous
                or not self._places_another(progress)
                or o.get("symbol") not in (None, progress.symbol)
                or not self._is_priced_as(condition, progress.symbol, o)):
            return False
        same = [str(o["side"]).lower() == progress.side if o.get("side") else None,
                self._is_rounded(progress.symbol, o.get("amount"), condition.quantity,
                                 "amount_to_precision")]
        return False if False in same else None if None in same else True

    def _is_priced_as(self, condition: _Condition, ccxt_sym: Optional[str],
                      o: Mapping[str, Any]) -> bool:
        """False when ``o`` has another limit price than the conditional order
        goes out with, or has one where that has none. An exchange may leave the
        kind of an order out, or show a market order as a limit one at 0."""
        kind, price = str(o.get("type") or "").lower(), float(o.get("price") or 0.0)
        wanted = condition.limit_price or condition.worst_price
        if not (kind == "limit" and price) and not condition.limit_price:
            return True
        return kind != "market" and (not price or bool(wanted and self._is_rounded(
            ccxt_sym, price, wanted, "price_to_precision")))

    def _may_have_placed(self, conditional: str, o: Mapping[str, Any]) -> bool:
        """Whether the conditional order has triggered and ``o`` tells of an order
        like the one it has placed."""
        progress = self._progress_of(conditional)
        waits = o.get("triggerPrice") and o.get("status") == "open" and not o.get("filled")
        return (not waits and self._awaits_placed(progress)
                and self._could_have_placed(progress, o) is True)

    def _wait_for_conditionals(self, ccxt_id: str, o: Mapping[str, Any]) -> None:
        """Keep the updates of an order nobody has heard of, if a conditional
        order may have placed it, until the exchange has told of that one."""
        alike = [i for i, progress in self._order_progress.items()
                 if not progress.over and self._could_have_placed(progress, o) is not False]
        if not alike or not ccxt_id:
            return
        # Not every update names the symbol: it is that of the conditional order.
        stream = self._orders_stream(o.get("symbol") or self._progress_of(alike[0]).symbol)
        if stream is None or stream.task.done():
            return
        fired = [i for i in alike if self._may_have_placed(i, o)]
        if (len(fired) == 1 and not self._can_be_asked_about(fired[0])
                and not any(self._may_have_placed(fired[0], self._last_kept(i))
                            for i in self._strangers)):
            # There is nothing to wait for: one has triggered, and here is its order.
            self._link(fired[0], ccxt_id, guessed=True)
            return
        self._strangers[ccxt_id] = {_BY_A_CONDITIONAL}
        search = asyncio.create_task(
            self._find_conditional(ccxt_id, alike), name=f"ccxt-conditional-{ccxt_id}")
        stream.searches.add(search)
        search.add_done_callback(stream.searches.discard)

    async def _find_conditional(self, ccxt_id: str, alike: list) -> None:
        """Find out which of the conditional orders ``alike`` has placed the order
        ``ccxt_id``, and let its updates go."""
        try:
            answered = await asyncio.gather(*(self._ask_about_conditional(i) for i in alike))
            again = [i for i, answer in zip(alike, answered) if answer]
            if (again and self._table_name not in _NAMES_PLACED_ORDER
                    and ccxt_id in self._strangers
                    and not any(self._may_have_placed(i, self._last_kept(ccxt_id))
                                for i in alike)):
                # The answers may be older than the update that waits, and
                # nothing else would tell of the trigger.
                await asyncio.sleep(self.orders_check_delay)
                await asyncio.gather(*(self._ask_about_conditional(i) for i in again))
            if ccxt_id in self._strangers:
                self._match_by_fields(ccxt_id, alike)
        except Exception:
            logger.exception("ccxt broker: the updates of order %s were not matched", ccxt_id)
        finally:
            if self._strangers.pop(ccxt_id, None) is not None:
                self._handle_kept_updates()

    async def _ask_about_conditional(self, ccxt_id: str) -> bool:
        """Ask until the exchange answers whether the order has triggered. Where
        it cannot say, give the orders stream the time to tell. Returns whether
        it has answered."""
        progress = self._progress_of(ccxt_id)
        fetch = self._fetch_order() if self._can_be_asked_about(ccxt_id) else None
        if fetch is None:
            await asyncio.sleep(self.orders_check_delay)
            return False
        for _ in range(_CONDITIONAL_ASKED_TIMES):
            if progress.over or progress.condition.placed_id is not None:
                return False
            if await self._ask(fetch, progress.symbol, ccxt_id, early=True):
                return True
            if self._awaits_placed(progress) and self._table_name in _TRIGGERED_KEEPS_ID:
                return True  # it has not kept its id
            await asyncio.sleep(self.orders_check_delay)
        return False

    def _match_by_fields(self, ccxt_id: str, alike: list) -> None:
        """The exchange names no conditional order that has placed the order
        ``ccxt_id``. If one of them has triggered and there is no other pair, it
        has; if there is, nobody can tell."""
        conditionals = [i for i in alike if self._may_have_placed(i, self._last_kept(ccxt_id))]
        if not conditionals:
            return
        orders = [i for i in self._strangers
                  if any(self._may_have_placed(c, self._last_kept(i)) for c in conditionals)]
        if len(conditionals) == len(orders) == 1:
            self._link(conditionals[0], ccxt_id, guessed=True)
            return
        progresses = [self._progress_of(i) for i in conditionals]
        for progress in progresses:
            progress.condition.ambiguous = progress.condition.told = True
        self._tell(progresses[0].symbol, RuntimeError(
            f"conditional orders {', '.join(str(p.lrvx_id) for p in progresses)} (ccxt orders "
            f"{', '.join(conditionals)}) have triggered, and it is not known which of the ccxt "
            f"orders {', '.join(orders)} each has placed: the position may differ from the "
            "account's"))

    def _placed_not_found(self, ccxt_id: str, progress: _OrderProgress) -> None:
        condition = progress.condition
        if (progress.over or condition.told or not self._awaits_placed(progress)
                or not self._orders_streams):
            return
        condition.told = True
        text = (f"conditional order {progress.lrvx_id} (ccxt order {ccxt_id}) has triggered, and "
                "the order it has placed was not found: the position may differ from the account's")
        if condition.cancel_requested:
            text += ", and its cancel has not been sent"
        self._tell(progress.symbol, RuntimeError(text))

    def _report_cancelled(self, ccxt_id: str, res: Any) -> None:
        """Report the answer to a cancel. An exchange that answers with no
        status has still cancelled the order."""
        update = dict(res) if isinstance(res, dict) else {}
        update["id"] = ccxt_id
        if not update.get("status") or update["status"] == "open":
            update["status"] = "canceled"
        ended = self._finished_orders.get(ccxt_id)
        end_known = ended is not None and not ended.end_unknown
        self._report_order(update)
        progress = self._progress_of(ccxt_id)
        if progress is not None and update.get("filled") is None and not end_known:
            progress.end_unknown = True

    def _report_order(self, o: Mapping[str, Any]) -> None:
        """Turn what the exchange says of one order into order events and
        hand them to the runner (see "Order updates" in the module
        docstring). Reports only what is new since the last call for the
        order, so the same state arriving twice produces nothing."""
        if not isinstance(o, Mapping):
            return
        ccxt_id = str(o.get("id") or "")
        progress = self._progress_of(ccxt_id)
        if progress is None:
            if not o.get("symbol"):
                return  # nobody can be told of it
            progress = _OrderProgress(
                lrvx_id=0, symbol=o.get("symbol"),
                side=str(o.get("side") or "").lower(),
                order_type=_LRVX_ORDER_TYPE.get(str(o.get("type") or ""), "limit"))
            if ccxt_id:
                self._order_progress[ccxt_id] = progress
        status = str(o.get("status") or "")
        events = []  # (status, fill_qty, fill_price, reject_reason)

        filled, before = float(o.get("filled") or 0.0), progress.filled
        grew = filled - before
        condition = progress.condition
        if condition is not None and not condition.triggered and o.get("triggered"):
            condition.triggered = True
            if not progress.over:
                if not progress.accepted:
                    events.append(("ACCEPTED", 0.0, 0.0, ""))
                    progress.accepted = True
                events.append(("TRIGGERED", 0.0, 0.0, ""))
            if self._loop is not None and self._awaits_placed(progress):
                self._loop.call_later(
                    _PLACED_ORDER_AWAITED, self._placed_not_found, ccxt_id, progress)
        if grew > 1e-12:
            avg = float(o.get("average") or o.get("price") or 0.0)
            cost = avg * filled
            price = (cost - progress.cost) / grew if avg > 0 else 0.0
            if price <= 0:
                price = avg
            progress.filled, progress.cost = filled, cost
            remaining = o.get("remaining")
            done = not progress.over and (
                self._is_spent(progress, avg) if status in _ENDED_WITHOUT_FILL else
                status == "closed" or (remaining is not None and float(remaining) <= 0))
            events.append(("FILLED" if done else "PARTIALLY_FILLED", grew, price, ""))
            progress.over = progress.over or done
        elif status == "open" and not progress.accepted and not progress.over:
            events.append(("ACCEPTED", 0.0, 0.0, ""))
        elif (progress.to_spend is not None and progress.filled and not progress.over
                and (status == "closed" or (status in _ENDED_WITHOUT_FILL and self._is_spent(
                    progress, progress.cost / progress.filled)))):
            # Nothing but the exchange tells that a sum is spent.
            events.append(("FILLED", 0.0, 0.0, ""))
            progress.over = True
        if status:
            progress.accepted = True
        if status in _ENDED_WITHOUT_FILL and not progress.over:
            progress.over = True
            reason = str(o.get("reason") or "") if status == "rejected" else ""
            events.append((_ENDED_WITHOUT_FILL[status], 0.0, 0.0, reason))

        if status in _TERMINAL_ORDER_STATUSES and ccxt_id:
            progress.end_unknown = False
            self._keep_finished(ccxt_id, progress)

        ccxt_sym = progress.symbol or o.get("symbol")
        sym = self._ccxt_to_sym.get(ccxt_sym)
        if sym is None or self._runner is None:
            return
        self._learn_fee(progress, o, before)
        if progress.filled == before:
            self._correct_by_fee(progress)
        if not events:
            return
        if progress.side not in ("buy", "sell"):
            if self.on_error:
                self.on_error(str(ccxt_sym), ValueError(
                    f"order update for ccxt order {ccxt_id or '?'} names no side; "
                    f"its {events[0][0]} event was not delivered"))
            return
        ts_ns = _ccxt_ts_ns(o)
        for event_status, qty, price, reason in events:
            try:
                fee = self._fee_off_position(progress, qty) if qty else 0.0
                self._runner.on_order_event(
                    progress.lrvx_id, int(sym), progress.side, event_status,
                    order_type=progress.order_type, fill_qty=qty, fill_price=price,
                    ts_ns=ts_ns, reject_reason=reason, **({"base_fee": fee} if fee else {}))
            except BaseException as e:
                if self.on_error:
                    self.on_error(str(ccxt_sym), e)
        if progress.filled != before:
            self._ask_for_fee(ccxt_id, progress)

    # ── Fees in the coin itself ───────────────────────────────────────

    def _coins(self, ccxt_sym: Optional[str], side: str = "base") -> set:
        """How the exchange may call the coin. Hyperliquid names the fee of
        BTC/USDC in UBTC."""
        market = self._market_of(ccxt_sym)
        return {market.get(side), market.get(f"{side}Name")} - {None}

    def _strategy_of(self, progress: _OrderProgress) -> Any:
        """The strategy that holds the coins of a spot order."""
        # An order id is (number of the strategy << 32) + n.
        number = progress.lrvx_id >> 32
        if 0 < number <= len(self._strategies) and self._is_spot(progress.symbol):
            return self._strategies[number - 1]
        return None

    def _learn_fee(self, progress: _OrderProgress, o: Mapping[str, Any], before: float) -> None:
        """Note what ``o`` says of the fee, when ``before`` of the order was
        filled until now. The same may be told more than once."""
        filled = progress.filled
        if not filled or self._strategy_of(progress) is None:
            return
        if abs(float(o.get("filled") or 0.0) - filled) > 1e-12:
            return
        last_only = progress.fee if progress.fee_filled >= before - 1e-12 else None
        try:
            fee = _fee_in_coin(o, self._coins(progress.symbol), filled, before, last_only)
        except (TypeError, ValueError):
            return
        known = abs(progress.fee) if progress.fee_filled >= filled - 1e-12 else -1.0
        if fee is not None and known < abs(fee) < filled:
            progress.fee, progress.fee_filled = fee, filled

    def _fee_off_position(self, progress: _OrderProgress, fill: float) -> float:
        """How much less than by ``fill`` the position is to change: by the
        fee, and by what would be left of a closed position and is none."""
        strategy = self._strategy_of(progress)
        if strategy is None:
            return 0.0
        sym = int(self._ccxt_to_sym[progress.symbol])
        key = (progress.lrvx_id >> 32, sym)
        fees = self._coin_fees.setdefault(key, _CoinFees())
        fee = progress.count_fee()
        held = strategy.position(sym)
        fill = round(fill if progress.side == "buy" else -fill, 8)
        left = fees.settle(progress.lrvx_id, held, fill, fee,
                           lambda size: not self._cut_to_step(progress.symbol, size))
        return round(held + fill - left, 8)

    def _correct_by_fee(self, progress: _OrderProgress) -> None:
        """Let the position count a fee that was not known with the fill."""
        try:
            off = self._fee_off_position(progress, 0.0) if progress.filled else 0.0
            if not off:
                return
            strategy, sym = self._strategy_of(progress), int(self._ccxt_to_sym[progress.symbol])
            held = strategy.position(sym)
            left = round(held - off, 8)
            # 0.0 keeps the entry price. It stays below zero or above it, but
            # for a fee of more than was held.
            entry = 0.0 if held * left >= 0 else progress.cost / progress.filled
            self._runner.correct_position(strategy, sym, left, entry)
        except Exception as e:
            self._tell(progress.symbol, e)

    def _fees_are_in_position(self, ccxt_sym: str) -> None:
        """The position of the symbol is the one of the account now."""
        for progress in (*self._order_progress.values(), *self._finished_orders.values()):
            if progress.symbol == ccxt_sym:
                progress.fee_from, progress.fee_counted = progress.filled, 0.0

    def _fee_is_asked(self, progress: _OrderProgress) -> bool:
        """Whether the trades of the order may tell a fee that is not known. The
        fee of a sale is paid out of what it brings."""
        return (progress.side == "buy" and not progress.fee_is_known()
                and progress.symbol not in self._fee_not_asked
                and self._strategy_of(progress) is not None)

    def _fees_not_known(self) -> list:
        return [(ccxt_id, progress)
                for ccxt_id, progress in (*self._order_progress.items(),
                                          *self._finished_orders.items())
                if self._fee_is_asked(progress)]

    def _ask_for_fee(self, ccxt_id: str, progress: _OrderProgress) -> None:
        # What is filled while there is no run() is asked about by the next one.
        if (self._run_now is not None and ccxt_id not in self._fee_questions
                and self._fee_is_asked(progress)):
            question = self._fee_questions[ccxt_id] = asyncio.create_task(
                self._find_fee(ccxt_id, progress), name=f"ccxt-fee-{ccxt_id}")
            question.add_done_callback(lambda _: self._fee_questions.pop(ccxt_id, None))

    async def _find_fee(self, ccxt_id: str, progress: _OrderProgress) -> None:
        """Ask for the trades of the order until they tell its fee."""
        why, asked_for, pauses = "", 0.0, []
        while True:
            if progress.filled > asked_for:
                asked_for, pauses = progress.filled, list(_FEE_ASKED_AFTER)
            if not pauses:
                break
            await asyncio.sleep(pauses.pop(0))
            if not self._fee_is_asked(progress):
                return
            try:
                why = await self._take_fee_from_trades(ccxt_id, progress)
            except Exception as e:
                why = f"{type(e).__name__}: {e}"
            if not self._fee_is_asked(progress):
                break
        if why and not progress.fee_is_known():
            logger.warning(
                "ccxt broker: the fee of order %s in %s is not known (%s). If %s has taken it out "
                "of the coins bought, the position of the strategy is more than the account has, "
                "and an order to sell all of it is refused", ccxt_id, progress.symbol, why,
                self.exchange_id)

    async def _take_fee_from_trades(self, ccxt_id: str, progress: _OrderProgress) -> str:
        """Ask for the trades of the order, and count the fee they tell of.
        Returns why it is still not known, or ``""``."""
        ccxt_sym, number = progress.symbol, self._name_of(ccxt_id)[0]
        has = getattr(self.exchange, "has", None)
        can = [name for key, name in (("fetchOrderTrades", "fetch_order_trades"),
                                      ("fetchMyTrades", "fetch_my_trades"))
               if hasattr(self.exchange, name)
               and (not isinstance(has, Mapping) or has.get(key) is True)]
        if not can:
            self._fee_not_asked.add(ccxt_sym)
            return f"neither its orders nor a list of trades on {self.exchange_id} tell of it"
        async with self._asking:
            if can[0] == "fetch_order_trades":
                trades = await self.exchange.fetch_order_trades(number, ccxt_sym)
            else:
                trades = [t for t in await self.exchange.fetch_my_trades(ccxt_sym) or ()
                          if str(t.get("order") or "") == number]
        filled = progress.filled
        if abs(sum(float(t.get("amount") or 0.0) for t in trades or ()) - filled) > 1e-9 * filled:
            return "not all of its trades are listed"
        self._learn_fee(progress, {"filled": filled, "trades": trades}, filled)
        if not progress.fee_is_known():
            self._fee_not_asked.add(ccxt_sym)
            return "its trades do not tell of it"
        if all(fee["currency"] in self._coins(ccxt_sym, "quote")
               for t in trades for fee in _fees_of(t)):
            # Then it is so for every order that buys in this symbol.
            self._fee_not_asked.add(ccxt_sym)
        self._correct_by_fee(progress)
        return ""

    def _note_order_closed(self, o: Mapping[str, Any]) -> None:
        """Forget an order the exchange reports finished, and pass the news
        on to the runner by lrvx order id.

        The runner drops the order from the record it keeps for an attached
        executor (``Runner.order_closed``). The broker drops it from its own
        maps, which otherwise held every order ever placed: a CANCEL or
        MODIFY the strategy still sends for it is reported through
        ``on_error`` ("no ccxt order id tracked") and nothing is sent.
        """
        ccxt_id = o.get("id")
        if ccxt_id is None:
            return
        ccxt_id = str(ccxt_id)
        for lrvx_id, known in list(self._lrvx_to_ccxt_order.items()):
            if known != ccxt_id:
                continue
            del self._lrvx_to_ccxt_order[lrvx_id]
            self._placed_orders.pop(lrvx_id, None)
            if self._runner is not None:
                self._runner.order_closed(lrvx_id)
        # By the exchange's id as well: an order placed with no lrvx id is
        # in this set only.
        for ccxt_sym in [s for s, ids in self._ccxt_orders_by_sym.items() if ccxt_id in ids]:
            ids = self._ccxt_orders_by_sym[ccxt_sym]
            ids.discard(ccxt_id)
            if not ids:
                del self._ccxt_orders_by_sym[ccxt_sym]


__all__ = ["CcxtBroker", "UnsupportedOrderType"]

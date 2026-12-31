"""An in-process stand-in for a ``ccxt.pro`` exchange that keeps orders.

No network, no credentials: every method answers from memory. A placement
answers ``open`` (or ``closed`` at once for a market order when
``fill_market_at`` is set), and a test moves an order along with ``fill``,
``end`` and ``push``; the unified order dicts those produce arrive through
``watch_orders`` the way an exchange's private stream would deliver them.

``watch_orders(symbol)`` hears the orders of that symbol. What a call without
one hears depends on the exchange: ``hears`` is one of the functions below, and
by default such a call hears every order. Each distinct subscription has its own
queue. An update nobody hears waits for a subscription that would, unless
``opens_after`` is set: then a subscription takes that many seconds to open, and
what is sent before is lost, as on an exchange.

``ListingExchange`` also lists its orders, gives them back with the client order
id they were placed with, and can lose a placement or the answer to it.

``ConditionalExchange`` keeps stops, take-profits and trailing orders apart from
the others, and speaks of them as ccxt does for a given exchange.
"""
from __future__ import annotations

import asyncio
import re
import time
from collections.abc import Callable
from dataclasses import dataclass, replace
from decimal import ROUND_DOWN, ROUND_HALF_UP, Decimal
from types import SimpleNamespace


def listing(type_="spot", *, inverse=False):
    """A market with the fields by which ccxt tells the types apart."""
    contract = type_ != "spot"
    return {"precision": {"price": 0.01}, "type": type_, "contract": contract,
            "spot": type_ == "spot", "swap": type_ == "swap", "future": type_ == "future",
            "linear": not inverse if contract else None, "inverse": inverse if contract else None}


# What watch_orders() without a symbol hears: whether an order on `market`
# arrives at a subscription with these `params`.

def every_order(params, market):
    return True


def one_market_type(params, market):
    """One type of market, spot unless the params name another."""
    type_ = params.get("type", "spot")
    if type_ == "spot" or type_ != market["type"]:
        return type_ == market["type"]
    return params.get("subType", "linear") == ("inverse" if market["inverse"] else "linear")


def spot_or_contracts(params, market):
    """All the contracts share one stream, as on XT."""
    return (params.get("type", "spot") == "spot") == market["spot"]


def unified_account(params, market):
    """Bitget's unified account of a user whose default type is "swap": every
    order if the type is given as spot, else those of the linear contracts."""
    return params.get("type") == "spot" or bool(market["linear"])


def nothing(params, market):
    """The exchange has streams of symbols only, and refuses the call."""
    return False


# ccxt's error classes, by name, as the broker recognizes them without ccxt.
class ExchangeError(Exception):
    pass


class ArgumentsRequired(Exception):
    pass


class InsufficientFunds(ExchangeError):
    pass


class NotSupported(Exception):
    pass


class OrderNotFound(Exception):
    pass


class OperationFailed(Exception):
    pass


class BadResponse(OperationFailed):
    pass


class NetworkError(OperationFailed):
    pass


class RequestTimeout(NetworkError):
    pass


# The clientOrderId the broker gives an order, by the exchange. The others get
# none.
CLIENT_ID_FORMS = {
    **dict.fromkeys((
        "binance", "binanceus", "binancecoinm", "binanceusdm", "bybit", "bybiteu", "bybitid",
        "okx", "okxus", "myokx", "bitget", "kucoin", "kucoinfutures", "kraken", "krakenfutures",
        "coinbase", "coinbaseadvanced", "phemex", "whitebit", "htx", "huobi"), r"lx[0-9a-f]{16}"),
    "gate": r"t-lx[0-9a-f]{16}",
    "gateeu": r"t-lx[0-9a-f]{16}",
    "gateio": r"t-lx[0-9a-f]{16}",
    "hyperliquid": r"0x[0-9a-f]{32}",
}


def without_client_id(params, exchange_id="binance"):
    """The params of a placement less the clientOrderId of the broker, which
    has to be there in the form the exchange wants."""
    rest = dict(params)
    client_id = rest.pop("clientOrderId", None)
    assert isinstance(client_id, str), f"no clientOrderId in {params}"
    assert re.fullmatch(CLIENT_ID_FORMS[exchange_id], client_id), client_id
    return rest


_TRIGGERS = ("triggerPrice", "stopPrice", "stopLossPrice", "takeProfitPrice")
_TRAILS = ("trailingPercent", "trailingAmount")


def kind_of(type_, params):
    """What ccxt makes of an order: "trailing", "trigger", or None for one that
    does not wait for a price."""
    if type_.startswith("trailing") or any(params.get(key) for key in _TRAILS):
        return "trailing"
    if type_.startswith(("stop", "take_profit")) or any(params.get(key) for key in _TRIGGERS):
        return "trigger"
    return None


class _Subscription:
    def __init__(self, symbol, params, is_open):
        self.symbol = symbol
        self.params = params
        self.is_open = is_open
        self.updates = asyncio.Queue()


class FakeOrderExchange:
    def __init__(self, *, fill_market_at=None, bare_cancel_answer=False, markets=None,
                 hears=every_order, opens_after=None):
        self.markets = markets or {"BTC/USDT": {"precision": {"price": 0.01}},
                                   "ETH/USDT": {"precision": {"price": 0.01}}}
        self.precisionMode = None
        self.fill_market_at = fill_market_at
        self.bare_cancel_answer = bare_cancel_answer
        self.orders = {}
        self.calls = []
        # One (call, order id, params) per create and edit, with None for the
        # params of a call that had no such argument.
        self.params = []
        # (call, order id, params) of every cancel, question and edit, with {}
        # for the params of a call that had none.
        self.requests = []
        self.orders_watched = 0
        # (symbol, since, limit, params) of every watch_orders().
        self.watches = []
        self.hears = hears
        self.opens_after = opens_after
        self.fail_cancel = set()
        self.fail_fetch = set()
        # Called with no arguments at the start of every watch_orders().
        self.on_watch_orders = None
        # What fetch_positions answers, as unified ccxt position dicts.
        self.positions = []
        # The last price of every symbol, and the symbols it was asked for.
        self.last = 100.0
        self.tickers = []
        # Applied to an order while edit_order runs: {"fill": (qty, price)}
        # fills that much of it, {"replace": True} answers under a new id.
        self.on_edit = {}
        self._next_id = 100
        self._queues = {}
        self._subscriptions = {}
        self._unheard = []

    def handle_option_and_params(self, params, method, name, default=None):
        """ccxt looks in the order, in the options of the method, in all of them."""
        names = (name, f"default{name[0].upper()}{name[1:]}")
        options = getattr(self, "options", None) or {}
        for said in (params, options.get(method) or {}, options):
            for key in names:
                if said.get(key) is not None:
                    return [said[key], {k: v for k, v in params.items() if k not in names}]
        return [default, params]

    def _queue(self, name):
        if name == "orders":
            return SimpleNamespace(put_nowait=self._send_orders)
        if name not in self._queues:
            self._queues[name] = asyncio.Queue()
        return self._queues[name]

    # Market data: fed by the test.
    def feed_trades(self, trades):
        self._queue("trades").put_nowait(trades)

    async def load_markets(self):
        return self.markets

    async def watch_trades(self, symbol):
        return await self._queue("trades").get()

    async def watch_order_book(self, symbol, limit=20):
        return await self._queue("book").get()

    async def watch_bids_asks(self, symbols):
        return await self._queue("bbo").get()

    async def authenticate(self):
        """Nothing to wait for."""

    async def watch_orders(self, symbol=None, since=None, limit=None, params=None):
        self.orders_watched += 1
        params = dict(params or {})
        self.watches.append((symbol, since, limit, params))
        if self.on_watch_orders is not None:
            self.on_watch_orders()
        subscription = self._subscribe(symbol, params)
        if not subscription.is_open:
            await asyncio.sleep(self.opens_after)
            subscription.is_open = True
        update = await subscription.updates.get()
        if isinstance(update, Exception):
            subscription.is_open = self.opens_after is None
            raise update
        return update

    def _subscribe(self, symbol, params):
        if symbol is None and self.hears is nothing:
            raise ArgumentsRequired("watchOrders() requires a symbol argument")
        key = (symbol, tuple(sorted(params.items())))
        if key not in self._subscriptions:
            self._subscriptions[key] = _Subscription(symbol, params, self.opens_after is None)
            unheard, self._unheard = self._unheard, []
            for update, trigger in unheard:
                self._send_orders(update, trigger)
        return self._subscriptions[key]

    def _is_heard(self, subscription, symbol, trigger=None):
        if trigger is not None and trigger != bool(subscription.params.get("trigger")):
            return False
        if subscription.symbol is not None:
            return subscription.symbol == symbol
        return self.hears(subscription.params, self.markets.get(symbol))

    def _send_orders(self, update, trigger=False):
        """Hand unified orders, or the exception that ends a stream, to the
        subscriptions that hear them. ``trigger``: to those that asked for the
        conditional orders."""
        subscriptions = list(self._subscriptions.values())
        if isinstance(update, Exception):
            for subscription in subscriptions:
                subscription.updates.put_nowait(update)
            if not subscriptions:
                self._unheard.append((update, trigger))
            return
        # An update may leave out the symbol; the exchange still knows it.
        symbols = [o.get("symbol") or self.orders.get(o["id"], {}).get("symbol") for o in update]
        heard = set()
        for subscription in subscriptions:
            theirs = [i for i, symbol in enumerate(symbols)
                      if self._is_heard(subscription, symbol, trigger)]
            if theirs and subscription.is_open:
                subscription.updates.put_nowait([update[i] for i in theirs])
                heard.update(theirs)
        if self.opens_after is None:
            self._unheard += [([o], trigger) for i, o in enumerate(update) if i not in heard]

    async def fetch_balance(self):
        return {}

    async def fetch_positions(self):
        return [dict(p) for p in self.positions]

    async def fetch_ticker(self, sym, params=None):
        self.tickers.append(sym)
        return {"symbol": sym, "last": self.last}

    async def close(self):
        pass

    # Orders.
    def _place(self, sym, type_, side, qty, price):
        oid = str(self._next_id)
        self._next_id += 1
        order = {"id": oid, "symbol": sym, "type": type_, "side": side, "amount": qty,
                 "price": price, "status": "open", "filled": 0.0, "remaining": qty,
                 "average": None, "timestamp": 1_700_000_000_000 + len(self.orders)}
        self.orders[oid] = order
        self.calls.append(("create", oid, sym, type_, side, qty, price))
        return dict(order)

    def _note(self, call, oid, params):
        self.params.append((call, oid, params[0] if params else None))

    def _create(self, params, *order):
        answer = self._place(*order)
        _, type_, _, qty, _ = order
        placed = self.orders.get(answer.get("id"))
        if (type_ == "market" and self.fill_market_at is not None and placed
                and not kind_of(type_, params[0] if params else {})):
            answer.update(status="closed", filled=qty, remaining=0.0, average=self.fill_market_at)
            placed.update(answer)
        self._note("create", answer.get("id"), params)
        return answer

    async def _answer(self, placed):
        """What the caller of a placement gets, once the order is on the book."""
        return placed

    async def create_market_buy_order(self, sym, qty, *params):
        return await self._answer(self._create(params, sym, "market", "buy", qty, None))

    async def create_market_sell_order(self, sym, qty, *params):
        return await self._answer(self._create(params, sym, "market", "sell", qty, None))

    async def create_limit_buy_order(self, sym, qty, price, *params):
        return await self._answer(self._create(params, sym, "limit", "buy", qty, price))

    async def create_limit_sell_order(self, sym, qty, price, *params):
        return await self._answer(self._create(params, sym, "limit", "sell", qty, price))

    async def create_order(self, sym, type_, side, qty, price=None, *params):
        return await self._answer(self._create(params, sym, type_, side, qty, price))

    def _note_request(self, call, oid, params):
        self.requests.append((call, oid, dict(params or {})))

    def _look_up(self, call, oid, params):
        """The order that `call` finds under this id."""
        if oid not in self.orders:
            raise OrderNotFound(oid)
        return self.orders[oid]

    async def cancel_order(self, oid, sym=None, params=None):
        self.calls.append(("cancel", oid, sym))
        self._note_request("cancel", oid, params)
        if oid in self.fail_cancel:
            raise RuntimeError(f"cancel of {oid} failed")
        self.orders[oid]["status"] = "canceled"
        if self.bare_cancel_answer:
            return {"id": oid}
        return dict(self.orders[oid])

    async def fetch_order(self, oid, sym=None, params=None):
        self.calls.append(("fetch", oid, sym, params))
        self._note_request("fetch", oid, params)
        await asyncio.sleep(0)
        if oid in self.fail_fetch:
            raise RuntimeError(f"fetch of {oid} failed")
        return dict(self._look_up("fetch", oid, params))

    async def edit_order(self, oid, sym, type_, side, qty, price=None, *params):
        self.calls.append(("edit", oid, sym, type_, side, qty, price))
        self._note("edit", oid, params)
        self._note_request("edit", oid, params[0] if params else None)
        order = self.orders[oid]
        if self.on_edit.get("replace"):
            del self.orders[oid]
            oid = str(self._next_id)
            self._next_id += 1
            order = dict(order, id=oid, filled=0.0, average=None)
            self.orders[oid] = order
        order.update(amount=qty, remaining=qty - order["filled"])
        if price is not None:
            order["price"] = price
        if "fill" in self.on_edit:
            fill_qty, fill_price = self.on_edit["fill"]
            self._apply_fill(order, fill_qty, fill_price)
        return dict(order)

    @staticmethod
    def _apply_fill(order, qty, price):
        cost = (order["average"] or 0.0) * order["filled"] + qty * price
        order["filled"] += qty
        order["remaining"] = order["amount"] - order["filled"]
        order["average"] = cost / order["filled"]
        if order["remaining"] <= 1e-12:
            order["status"] = "closed"

    # Driven by the test.
    def drop_orders_stream(self, symbol=None):
        """Make the running watch_orders() fail, as a lost connection does:
        every one, or those that hear the orders of `symbol`."""
        lost = ConnectionError("orders stream lost")
        if symbol is None:
            self._queue("orders").put_nowait(lost)
            return
        for subscription in self._subscriptions.values():
            if self._is_heard(subscription, symbol):
                subscription.updates.put_nowait(lost)

    def fill_unseen(self, oid, qty, price):
        """Fill `qty` of the order at `price` and deliver nothing."""
        self._apply_fill(self.orders[oid], qty, price)

    def push(self, oid):
        """Deliver the order's present state on the orders stream."""
        self._queue("orders").put_nowait([dict(self.orders[oid])])

    def fill(self, oid, qty, price):
        """Fill `qty` of the order at `price` and deliver the update."""
        self._apply_fill(self.orders[oid], qty, price)
        self.push(oid)

    def end(self, oid, status):
        """Finish the order as "canceled", "expired" or "rejected"."""
        self.orders[oid]["status"] = status
        self.push(oid)


_FINISHED = ("closed", "canceled", "expired", "rejected")
_LISTS = {
    "fetchOpenOrders": ("open",),
    "fetchClosedOrders": ("closed",),
    "fetchCanceledOrders": ("canceled",),
    "fetchCanceledAndClosedOrders": _FINISHED,
    "fetchOrders": ("open", *_FINISHED),
}
# What a caller may name an order by: ccxt's own parameter, then those of the
# exchanges.
_NAMES = ("clientOrderId", "client_order_id", "newClientOrderId", "clientAlgoId", "clientOid",
          "clOrdId", "clOrdID", "cl_ord_id", "cliOrdId", "client-order-id", "orderLinkId",
          "client_id", "text")


class ListingExchange(FakeOrderExchange):
    """An exchange that can be asked for lists of its orders.

    As in ccxt, the method of every list is there and ``has`` says which of them
    work, unless a test deletes it. An order is dated by ``time.time()``.
    """

    def __init__(self, *symbols, lists=("fetchOpenOrders", "fetchCanceledAndClosedOrders"),
                 emulated=(), **options):
        super().__init__(markets={s: listing("spot" if ":" not in s else "swap") for s in symbols},
                         **options)
        self.has = {"fetchOrder": True, "editOrder": True,
                    **{name: name in lists for name in _LISTS},
                    **{name: "emulated" for name in emulated}}
        # What goes wrong with the placements from now on: "the order" does not
        # get to the exchange, "the answer" does not get back, or "the id" is
        # not in it.
        self.loses = None
        self.error = RequestTimeout("POST timed out")
        self.answer_without_id = {"id": None}
        # (params, order) of the placements that did not get here.
        self.lost = []
        # Requests that wait for `release`: "create", "cancel", "edit", "list".
        self.hold = set()
        # The error an edit is answered with.
        self.fail_edit = None
        self._held = []
        # What the orders stream says of every order instead of the truth.
        self.stream_says = {}
        # (list, symbol, params) of every request for a list, and its time on
        # the clock of the loop.
        self.listed = []
        self.listed_at = []
        # list -> the error it answers with.
        self.fail_lists = {}
        # A list shows this many orders, the newest ones.
        self.page = None
        # Whether each kind of conditional order has a list apart, True or
        # False; None if ccxt does not know.
        self.apart = {"trigger": False, "trailing": False}
        # symbol -> the step of the sizes and of the prices.
        self.steps = {}
        # The ids of the trailing orders placed here.
        self.trailing = set()

    # Placements.
    def _create(self, params, sym, type_, side, qty, price):
        if self.loses == "the order":
            self.lost.append((params, (sym, type_, side, qty, price)))
            self.calls.append(("create", None, sym, type_, side, qty, price))
            self._note("create", None, params)
            return None
        qty = float(self.amount_to_precision(sym, qty))
        price = None if price is None else float(self.price_to_precision(sym, price))
        oid = super()._create(params, sym, type_, side, qty, price)["id"]
        if kind_of(type_, params[0] if params else {}) == "trailing":
            self.trailing.add(oid)
        self.orders[oid].update(timestamp=int(time.time() * 1000),
                                clientOrderId=self.name_of(params[0] if params else {}),
                                **self.triggers_of(params[0] if params else {}))
        return dict(self.orders[oid])

    def name_of(self, params):
        """The client order id of an order placed with these params."""
        return next((str(params[key]) for key in _NAMES if params.get(key)), None)

    def triggers_of(self, params):
        """What ccxt says of the trigger prices of an order placed with these params."""
        price = next((params[key] for key in _TRIGGERS if params.get(key)), None)
        return {"triggerPrice": price, "stopPrice": price,
                **{key: params.get(key) for key in ("stopLossPrice", "takeProfitPrice")}}

    async def _answer(self, placed):
        loses, error = self.loses, self.error
        await self._wait("create")
        if loses == "the id":
            return self.answer_without_id
        if loses:
            raise error
        return placed

    def arrive(self):
        """The oldest of the lost placements gets to the exchange after all."""
        params, order = self.lost.pop(0)
        loses, self.loses, sent = self.loses, None, len(self.calls)
        placed = self._create(params, *order)
        self.loses = loses
        del self.calls[sent:], self.params[-1]
        return placed["id"]

    def book(self, sym, *, type_="limit", side="buy", qty=1.0, price=99.0, age=0.0, **fields):
        """An order that somebody else has placed `age` seconds ago."""
        oid = str(self._next_id)
        self._next_id += 1
        self.orders[oid] = {
            "id": oid, "symbol": sym, "type": type_, "side": side, "amount": qty, "price": price,
            "status": "open", "filled": 0.0, "remaining": qty, "average": None,
            "timestamp": round((time.time() - age) * 1000), "clientOrderId": None, **fields}
        return oid

    async def cancel_order(self, oid, sym=None, params=None):
        self.calls.append(("cancel", oid, sym))
        self._note_request("cancel", oid, params)
        await self._wait("cancel")
        if oid in self.fail_cancel:
            raise RuntimeError(f"cancel of {oid} failed")
        if self._look_up("cancel", oid, params)["status"] != "open":
            raise OrderNotFound(oid)
        self.orders[oid]["status"] = "canceled"
        return dict(self.orders[oid])

    def push(self, oid):
        self._queue("orders").put_nowait([{**self.orders[oid], **self.stream_says}])

    def amount_to_precision(self, sym, amount):
        """ccxt cuts a size off at its step."""
        return self._to_step(sym, 0, amount, ROUND_DOWN)

    def price_to_precision(self, sym, price):
        return self._to_step(sym, 1, price, ROUND_HALF_UP)

    def _to_step(self, sym, which, value, rounding):
        if sym not in self.steps:
            return repr(value)
        step = Decimal(repr(self.steps[sym][which]))
        return str((Decimal(repr(value)) / step).quantize(Decimal(1), rounding) * step)

    # Requests that wait for the test.
    async def _wait(self, call):
        if call in self.hold:
            answer = asyncio.get_running_loop().create_future()
            self._held.append((call, answer))
            await answer

    def held(self, call):
        return [answer for held, answer in self._held if held == call and not answer.done()]

    def release(self, call):
        """Let the oldest of the waiting requests be answered."""
        self.held(call)[0].set_result(None)

    def sent(self, call):
        return [c[1:] for c in self.calls if c[0] == call]

    # Lists.
    async def fetch_open_orders(self, symbol=None, since=None, limit=None, params=None):
        return await self._list("fetchOpenOrders", symbol, params)

    async def fetch_closed_orders(self, symbol=None, since=None, limit=None, params=None):
        return await self._list("fetchClosedOrders", symbol, params)

    async def fetch_canceled_orders(self, symbol=None, since=None, limit=None, params=None):
        return await self._list("fetchCanceledOrders", symbol, params)

    async def fetch_canceled_and_closed_orders(self, symbol=None, since=None, limit=None,
                                               params=None):
        return await self._list("fetchCanceledAndClosedOrders", symbol, params)

    async def fetch_orders(self, symbol=None, since=None, limit=None, params=None):
        return await self._list("fetchOrders", symbol, params)

    async def _list(self, name, symbol, params):
        """Answers with the state at the time of the request."""
        self.listed.append((name, symbol, dict(params or {})))
        self.listed_at.append(asyncio.get_running_loop().time())
        orders = [dict(o) for o in self.orders.values() if self._is_shown(name, symbol, params, o)]
        await self._wait("list")
        if name in self.fail_lists:
            raise self.fail_lists[name]
        if not getattr(self, "has", {}).get(name, True):
            raise NotSupported(name)
        orders.sort(key=lambda o: o["timestamp"] or 0)
        return orders[-self.page:] if self.page else orders

    def _is_shown(self, name, symbol, params, order):
        asked = next((kind for kind in ("trailing", "trigger") if (params or {}).get(kind)), None)
        return (order["status"] in _LISTS[name] and symbol in (None, order["symbol"])
                and self._kind_apart(order) == asked)

    def _kind_apart(self, order):
        """The parameter that asks for the list this order is in."""
        kind = ("trailing" if order["id"] in self.trailing
                else kind_of(order["type"] or "", order))
        if kind == "trailing" and self.apart["trailing"]:
            return "trailing"
        return "trigger" if kind and self.apart["trigger"] else None

    def feature_value(self, symbol, method=None, param=None, default=None):
        value = self.apart.get(param)
        return default if value is None else value


# Where ccxt 4.6.0 has the conditional orders of an exchange apart from the
# others, and needs a parameter to cancel one or to ask about it.
_APART_ANYWHERE = frozenset({"okx", "okxus", "myokx", "gate", "gateeu", "bitget", "deepcoin", "woo",
                             "woofipro", "modetrade", "derive", "dydx", "nado", "okcoin",
                             "pacifica"})
_APART_ON_CONTRACTS = frozenset({"binance", "binanceusdm", "binancecoinm", "blofin", "bydfi",
                                 "hashkey", "htx", "mexc", "weex", "xt"})
_APART_ON_SPOT = frozenset({"exmo", "kucoin", "poloniex", "bybit", "bybiteu", "bybitid"})
# Those of them that cannot be asked about a conditional order.
_NOT_ASKED = frozenset({"bitget", "blofin", "deepcoin", "derive", "dydx", "exmo", "mexc", "nado",
                        "pacifica", "weex"})
_STREAM_APART = frozenset({"okx", "okxus", "myokx", "bitget", "blofin", "gate", "gateeu", "kucoin",
                           "kucoinfutures", "modetrade", "woo", "woofipro"})


_FLAGS = ("trigger", "trailing", "stopLossTakeProfit")
# What the exchanges were called in a ccxt before 4.5.60.
_OLD_NAMES = {"gateio": "gate", "huobi": "htx", "coinbaseadvanced": "coinbase"}


def flag_of(exchange_id, symbol, type_):
    """The parameter that names the place of a conditional order, None where it
    is among the others."""
    exchange_id = _OLD_NAMES.get(exchange_id, exchange_id)
    spot = ":" not in symbol
    if exchange_id not in _APART_ANYWHERE | (_APART_ON_SPOT if spot else _APART_ON_CONTRACTS):
        return None
    trailing_apart = exchange_id in ("okx", "okxus", "myokx") or (
        exchange_id in ("bitget", "htx", "xt") and not spot)
    if type_ == "trailing_stop_market" and trailing_apart:
        return "trailing"
    # The orders with a stopLossPrice or a takeProfitPrice.
    return "stopLossTakeProfit" if exchange_id == "htx" else "trigger"


def can_be_asked(exchange_id, symbol, type_):
    return exchange_id not in _NOT_ASKED or flag_of(exchange_id, symbol, type_) is None


def has_stream_apart(exchange_id, symbol):
    """Whether the conditional orders have an orders stream of their own."""
    return exchange_id in _STREAM_APART and (exchange_id != "bitget" or ":" in symbol)


@dataclass(frozen=True)
class _Speech:
    """What ccxt says of a conditional order on an exchange."""

    # Its status when it has fired, when the order it sent is over, and when the
    # exchange did not take that order.
    fired: str = "closed"
    done: str = "closed"
    failed: str = "canceled"
    # The words of the exchange for the states "live", "fired", "done", "canceled"
    # and "failed" of a conditional order, and for a usual one that is new, partly
    # filled, filled and cancelled.
    states: tuple = ("live", "fired", "done", "canceled", "failed")
    usual: tuple = ("new", "partly", "filled", "canceled")
    # (order, id of the one it sent or None, its state, on the stream) -> the main
    # fields of `info`; and the same for a usual order, with the id of the
    # conditional one that has sent it.
    info: Callable = lambda o, child, state, streamed: {"id": o["id"], "status": state}
    usual_info: Callable = lambda o, sender, state, streamed: {"id": o["id"], "status": state}
    # Its type, if not that of the order it sends.
    type_: str | None = None
    # Whether the exchange says how much of it is filled. Where it does not, ccxt
    # takes a closed order for a filled one.
    counts: bool = False
    # Whether the order it sends has its client order id, or its very id.
    same_name: bool = False
    same_id: bool = False
    # Whether the answers to a cancel and an edit have the id only.
    bare: bool = True
    # Whether an orders stream tells of it.
    streamed: bool = True


def _binance_info(o, child, state, streamed):
    if streamed:
        return {"aid": o["id"], "caid": o["clientOrderId"], "ai": child or "", "X": state,
                "aq": str(o["filled"])}
    return {"algoId": o["id"], "clientAlgoId": o["clientOrderId"], "actualOrderId": child or "",
            "algoStatus": state}


def _binance_usual_info(o, sender, state, streamed):
    if streamed:
        return {"i": o["id"], "c": o["clientOrderId"], "X": state, "z": str(o["filled"])}
    return {"orderId": o["id"], "clientOrderId": o["clientOrderId"], "status": state,
            "executedQty": str(o["filled"])}


def _gate_spot_info(o, child, state, streamed):
    # The stream puts the order in an object of its own.
    said = {"id": o["id"], "fired_order_id": child or 0, "trigger": {}, "put": {},
            "status": {"finished": "finish"}.get(state, state)}
    return {"order": said} if streamed else said


def _kucoin_info(o, child, state, streamed):
    if streamed:
        return {"orderId": o["id"], "orderType": "stop", "stop": "loss", "type": state}
    status = {"open": "NEW", "cancel": "CANCELLED"}.get(state, "TRIGGERED")
    return {"id": o["id"], "stop": "loss", "status": status}


def _kucoin_usual_info(o, sender, state, streamed):
    if streamed:
        return {"orderId": o["id"], "filledSize": str(o["filled"]), "status": state}
    return {"id": o["id"], "dealSize": str(o["filled"]), "isActive": o["status"] == "open"}


def _bybit_info(o, other, state, streamed):
    return {"orderId": o["id"], "orderStatus": state, "triggerPrice": o.get("triggerPrice")}


_BINANCE = _Speech(
    failed="rejected", states=("NEW", "TRIGGERED", "FINISHED", "CANCELED", "REJECTED"),
    usual=("NEW", "PARTIALLY_FILLED", "FILLED", "CANCELED"),
    info=_binance_info, usual_info=_binance_usual_info, counts=True, same_name=True, bare=False)
_OKX = _Speech(
    states=("live", "effective", "effective", "canceled", "order_failed"),
    usual=("live", "partially_filled", "filled", "canceled"),
    info=lambda o, child, state, streamed: {
        "algoId": o["id"], "ordId": child or "", "ordType": "trigger", "state": state,
        "actualSz": "0"},
    usual_info=lambda o, sender, state, streamed: {
        "algoId": sender or "", "ordId": o["id"], "ordType": o["type"], "state": state,
        "accFillSz": str(o["filled"])},
    type_="trigger")
_GATE = _Speech(
    states=("open", "finished", "finished", "finished", "finished"),
    usual=("open", "open", "finished", "finished"),
    info=lambda o, child, state, streamed: {
        "id": o["id"], "trade_id": child or 0, "status": state, "trigger": {}, "initial": {}},
    counts=True, bare=False)
_SAME_ORDER = _Speech(
    states=("Untriggered", "Triggered", "Triggered", "Deactivated", "Rejected"),
    usual=("New", "PartiallyFilled", "Filled", "Cancelled"),
    info=_bybit_info, usual_info=_bybit_info, same_id=True)
_SPEECH = {
    **dict.fromkeys(("binance", "binanceusdm", "binancecoinm"), _BINANCE),
    **dict.fromkeys(("okx", "okxus", "myokx", "okcoin"), _OKX),
    **dict.fromkeys(("gate", "gateeu"), _GATE),
    "bitget": _Speech(
        fired="triggered", done="executed", failed="fail_execute",
        states=("live", "triggered", "executed", "cancelled", "fail_execute"),
        info=lambda o, child, state, streamed: {
            "orderId": o["id"], "clientOid": o["clientOrderId"], "planType": "pl", "status": state},
        same_name=True),
    "blofin": _Speech(
        states=("live", "effective", "effective", "canceled", "order_failed"),
        info=lambda o, child, state, streamed: {
            "algoId": o["id"], "orderType": "trigger", "state": state}, type_="trigger"),
    "weex": _Speech(
        fired="triggered", done="triggered", failed="rejected",
        states=("UNTRIGGERED", "TRIGGERED", "TRIGGERED", "CANCELED", "REJECTED"),
        info=lambda o, child, state, streamed: {
            "algoId": o["id"], "actualOrderId": child or 0, "algoStatus": state}),
    "htx": _Speech(streamed=False),
    **dict.fromkeys(("bybit", "bybiteu", "bybitid"), _SAME_ORDER),
    "kucoin": _Speech(
        fired="triggered", done="triggered",
        states=("open", "triggered", "triggered", "cancel", "cancel"),
        usual=("open", "match", "done", "done"),
        info=_kucoin_info, usual_info=_kucoin_usual_info, same_id=True),
}
_STATES = ("live", "fired", "done", "canceled", "failed")


class ConditionalExchange(ListingExchange):
    """An exchange that keeps a conditional order under an id of its own.

    It is found only with the parameter that ccxt wants (see ``flag_of``), and on
    some exchanges only on a stream of its own. When it fires the exchange sends
    another order, with another id, which is among the usual ones; on Bybit and
    KuCoin the order stays the same and changes its place. Nobody knows whether it
    does on the spot market of KuCoin: the tests change its ``speech``.
    """

    def __init__(self, exchange_id, *symbols, **options):
        super().__init__(*symbols, **options)
        self.exchange_id = exchange_id
        spot = ":" not in symbols[0]
        self.speech = _SPEECH.get(exchange_id, _Speech())
        if spot and self.speech is _GATE:
            self.speech = replace(_GATE, info=_gate_spot_info)
        # id of a conditional order -> [its parameter, its state], the state one
        # of "live", "fired", "done", "canceled", "failed".
        self.waiting = {}
        # id of an order -> id of the conditional order that has sent it.
        self.sent_by = {}
        # What the next cancels are answered with, though nothing is cancelled.
        self.empty_answers = []

    # The answer of Bitget to a cancel of a conditional order that did not work.
    not_cancelled = {"id": None, "clientOrderId": None, "status": None, "filled": None, "info": {}}

    def _create(self, params, sym, type_, side, qty, price):
        placed = super()._create(params, sym, type_, side, qty, price)
        kind = kind_of(type_, params[0] if params else {})
        if placed is None or kind is None:
            return placed
        oid = placed["id"]
        self.waiting[oid] = [self._place_of(sym, kind, params[0] if params else {}), "live"]
        # The price of a market order is only what its slippage is counted from.
        self.orders[oid]["type"] = "market" if price is None or type_ == "market" else "limit"
        return self._bare(oid) if self.speech is not _BINANCE else self.says(oid)

    def _place_of(self, sym, kind, params):
        flag = flag_of(self.exchange_id, sym,
                       "trailing_stop_market" if kind == "trailing" else "stop_market")
        if flag == "stopLossTakeProfit" and not (
                params.get("stopLossPrice") or params.get("takeProfitPrice")):
            return "trigger"
        return flag

    def _bare(self, oid):
        order = self.orders[oid]
        return {**dict.fromkeys(order), "id": oid, "clientOrderId": order["clientOrderId"],
                "info": {}}

    def is_conditional(self, oid):
        """Whether the exchange speaks of it as of a conditional order: one that
        keeps its id is an ordinary order once it has triggered."""
        return oid in self.waiting and not (
            self.speech.same_id and self.waiting[oid][1] not in ("live", "canceled"))

    def says(self, oid, streamed=True):
        """What ccxt says of the order now: on the stream, or in answer to a
        question."""
        order, speech = dict(self.orders[oid]), self.speech
        state = self.waiting.get(oid, (None, None))[1]
        if not self.is_conditional(oid):
            sender = self.sent_by.get(oid)
            filled, over = order["filled"] > 0, order["status"] != "open"
            word = speech.usual[
                3 if order["status"] == "canceled" else 2 if over else 1 if filled else 0]
            order["info"] = speech.usual_info(order, sender, word, streamed)
            if speech is _OKX and sender:
                order["id"] = sender
            return order
        word = speech.states[_STATES.index(state)]
        if speech.same_id:
            order["info"] = speech.info(order, None, word, streamed)
            return order
        child = next((c for c, sender in self.sent_by.items() if sender == oid), None)
        order["type"] = speech.type_ or order["type"]
        order["status"] = {"live": "open", "canceled": "canceled"}.get(state) or getattr(
            speech, state)
        if speech is _BINANCE and state == "done":
            filled = self.orders[child]
            order.update(filled=filled["filled"], remaining=filled["remaining"],
                         average=filled["average"] if streamed else None)
        elif not speech.counts:
            filled = order["amount"] if order["status"] == "closed" else None
            order.update(filled=filled, remaining=None if filled is None else 0.0)
            if speech is _OKX and order["price"] is None:
                order["price"] = -1.0
        order["info"] = speech.info(order, child, word, streamed)
        return order

    def tell(self, oid, said=None):
        """Deliver what is said of the order, now or at an earlier time, on the
        stream it belongs to."""
        conditional = self.is_conditional(oid)
        if conditional and not self.speech.streamed:
            return
        self._send_orders([said or self.says(oid)], trigger=conditional and has_stream_apart(
            self.exchange_id, self.orders[oid]["symbol"]))

    push = tell

    def fire(self, oid):
        """The price has reached the trigger. Returns the id of the order that
        the exchange sends. Nothing is delivered."""
        self.waiting[oid][1] = "fired"
        if self.speech.same_id:
            return oid
        stop = self.orders[oid]
        child = self.book(
            stop["symbol"], type_=stop["type"], side=stop["side"], qty=stop["amount"],
            price=stop["price"], triggerPrice=None, stopPrice=None,
            clientOrderId=stop["clientOrderId"] if self.speech.same_name else self.no_name)
        self.sent_by[child] = oid
        return child

    @property
    def no_name(self):
        """The client order id of an order that was given none."""
        return "apiv4" if self.exchange_id in ("gate", "gateeu") else None

    def finish(self, oid):
        """The order that the conditional one has sent is over."""
        self.waiting[oid][1] = "done"

    def refuse(self, oid):
        """The conditional order fires, and the exchange does not take the order."""
        self.waiting[oid][1] = "failed"
        self.orders[oid]["status"] = "canceled"

    def _look_up(self, call, oid, params):
        flags = [flag for flag in _FLAGS if flag in (params or {})]
        order = super()._look_up(call, oid, params)
        known = {flag_of(self.exchange_id, order["symbol"], t)
                 for t in ("stop_market", "trailing_stop_market")}
        if "stopLossTakeProfit" in known:
            known.add("trigger")
        if call == "fetch" and self.exchange_id in _NOT_ASKED:
            known = {None}
        if set(flags) - known:
            raise ExchangeError(f"{self.exchange_id}: unknown parameter {flags}")
        place, state = self.waiting.get(oid, (None, None))
        if self.speech.same_id and state != "live":
            place = None
        if flags != ([place] if place else []):
            raise OrderNotFound(oid)
        return self.says(oid, streamed=False)

    async def cancel_order(self, oid, sym=None, params=None):
        if self.empty_answers:
            self._note_request("cancel", oid, params)
            return self.empty_answers.pop(0)
        try:
            answer = await super().cancel_order(oid, sym, params)
        except OrderNotFound:
            # Bitget does not call it an error.
            if self.exchange_id == "bitget" and (params or {}).keys() & set(_FLAGS):
                return dict(self.not_cancelled)
            raise
        if self.is_conditional(oid):
            self.waiting[oid][1] = "canceled"
            if self.speech is _BINANCE:
                answer["status"] = None
        return self._bare(oid) if self.speech.bare else {**answer, "info": {}}

    async def fetch_order(self, oid, sym=None, params=None):
        """Answers with the state at the time of the request."""
        answer = await super().fetch_order(oid, sym, params)
        await self._wait("fetch")
        return answer

    async def edit_order(self, oid, *order):
        answer = await super().edit_order(oid, *order)
        await self._wait("edit")
        if self.fail_edit is not None:
            raise self.fail_edit
        return self._bare(oid) if self.speech.bare else answer

    def asked(self, *calls):
        """The requests about orders since the last call, or those of `calls`."""
        requests, self.requests[:] = list(self.requests), []
        return [r for r in requests if not calls or r[0] in calls]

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
"""
from __future__ import annotations

import asyncio
import re
import time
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
        "coinbase", "phemex", "whitebit", "htx"), r"lx[0-9a-f]{16}"),
    "gate": r"t-lx[0-9a-f]{16}",
    "gateeu": r"t-lx[0-9a-f]{16}",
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
        # Applied to an order while edit_order runs: {"fill": (qty, price)}
        # fills that much of it, {"replace": True} answers under a new id.
        self.on_edit = {}
        self._next_id = 100
        self._queues = {}
        self._subscriptions = {}
        self._unheard = []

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
            for update in unheard:
                self._send_orders(update)
        return self._subscriptions[key]

    def _is_heard(self, subscription, symbol):
        if subscription.symbol is not None:
            return subscription.symbol == symbol
        return self.hears(subscription.params, self.markets.get(symbol))

    def _send_orders(self, update):
        """Hand unified orders, or the exception that ends a stream, to the
        subscriptions that hear them."""
        subscriptions = list(self._subscriptions.values())
        if isinstance(update, Exception):
            for subscription in subscriptions:
                subscription.updates.put_nowait(update)
            if not subscriptions:
                self._unheard.append(update)
            return
        # An update may leave out the symbol; the exchange still knows it.
        symbols = [o.get("symbol") or self.orders.get(o["id"], {}).get("symbol") for o in update]
        heard = set()
        for subscription in subscriptions:
            theirs = [i for i, symbol in enumerate(symbols) if self._is_heard(subscription, symbol)]
            if theirs and subscription.is_open:
                subscription.updates.put_nowait([update[i] for i in theirs])
                heard.update(theirs)
        if self.opens_after is None:
            self._unheard += [[o] for i, o in enumerate(update) if i not in heard]

    async def fetch_balance(self):
        return {}

    async def fetch_positions(self):
        return [dict(p) for p in self.positions]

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
        if type_ == "market" and self.fill_market_at is not None:
            order.update(status="closed", filled=qty, remaining=0.0,
                         average=self.fill_market_at)
        return dict(order)

    def _note(self, call, oid, params):
        self.params.append((call, oid, params[0] if params else None))

    def _create(self, params, *order):
        answer = self._place(*order)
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

    async def cancel_order(self, oid, sym=None):
        self.calls.append(("cancel", oid, sym))
        if oid in self.fail_cancel:
            raise RuntimeError(f"cancel of {oid} failed")
        self.orders[oid]["status"] = "canceled"
        if self.bare_cancel_answer:
            return {"id": oid}
        return dict(self.orders[oid])

    async def fetch_order(self, oid, sym=None, params=None):
        self.calls.append(("fetch", oid, sym, params))
        await asyncio.sleep(0)
        if oid in self.fail_fetch:
            raise RuntimeError(f"fetch of {oid} failed")
        if oid not in self.orders:
            raise OrderNotFound(oid)
        return dict(self.orders[oid])

    async def edit_order(self, oid, sym, type_, side, qty, price=None, *params):
        self.calls.append(("edit", oid, sym, type_, side, qty, price))
        self._note("edit", oid, params)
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
        # Requests that wait for `release`: "create", "cancel", "list".
        self.hold = set()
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
        self.orders[oid].update(timestamp=int(time.time() * 1000),
                                clientOrderId=self.name_of(params[0] if params else {}),
                                **self.triggers_of(params[0] if params else {}))
        return dict(self.orders[oid])

    def name_of(self, params):
        """The client order id of an order placed with these params."""
        return next((str(params[key]) for key in _NAMES if params.get(key)), None)

    def triggers_of(self, params):
        """What ccxt says of the trigger prices of an order placed with these params."""
        price = params.get("triggerPrice", params.get("stopPrice"))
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

    async def cancel_order(self, oid, sym=None):
        self.calls.append(("cancel", oid, sym))
        await self._wait("cancel")
        if oid in self.fail_cancel:
            raise RuntimeError(f"cancel of {oid} failed")
        if oid not in self.orders or self.orders[oid]["status"] != "open":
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
                and self._kind_apart(order["type"]) == asked)

    def _kind_apart(self, type_):
        """The parameter that asks for the list of the orders of this type."""
        if type_ == "trailing_stop_market" and self.apart["trailing"]:
            return "trailing"
        return "trigger" if self.apart["trigger"] and type_ not in ("market", "limit") else None

    def feature_value(self, symbol, method=None, param=None, default=None):
        value = self.apart.get(param)
        return default if value is None else value

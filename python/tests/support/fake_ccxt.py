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
"""
from __future__ import annotations

import asyncio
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


class ArgumentsRequired(Exception):
    pass


class OrderNotFound(Exception):
    pass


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

    async def create_market_buy_order(self, sym, qty, *params):
        return self._create(params, sym, "market", "buy", qty, None)

    async def create_market_sell_order(self, sym, qty, *params):
        return self._create(params, sym, "market", "sell", qty, None)

    async def create_limit_buy_order(self, sym, qty, price, *params):
        return self._create(params, sym, "limit", "buy", qty, price)

    async def create_limit_sell_order(self, sym, qty, price, *params):
        return self._create(params, sym, "limit", "sell", qty, price)

    async def create_order(self, sym, type_, side, qty, price=None, *params):
        return self._create(params, sym, type_, side, qty, price)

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

"""An in-process stand-in for a ``ccxt.pro`` exchange that keeps orders.

No network, no credentials: every method answers from memory. A placement
answers ``open`` (or ``closed`` at once for a market order when
``fill_market_at`` is set), and a test moves an order along with ``fill``,
``end`` and ``push``; the unified order dicts those produce arrive through
``watch_orders`` the way an exchange's private stream would deliver them.
"""
from __future__ import annotations

import asyncio


class FakeOrderExchange:
    def __init__(self, *, fill_market_at=None, bare_cancel_answer=False):
        self.markets = {"BTC/USDT": {"precision": {"price": 0.01}},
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

    def _queue(self, name):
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

    async def watch_orders(self):
        self.orders_watched += 1
        if self.on_watch_orders is not None:
            self.on_watch_orders()
        update = await self._queue("orders").get()
        if isinstance(update, Exception):
            raise update
        return update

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
    def drop_orders_stream(self):
        """Make the running watch_orders() fail, as a lost connection does."""
        self._queue("orders").put_nowait(ConnectionError("orders stream lost"))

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

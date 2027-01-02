"""Tests for ``lrvx.ccxt.CcxtBroker``.

The broker is pure-Python glue around ``ccxt.pro`` plus a lrvx
``Runner``. To run without ccxt actually installed we inject a
``FakeCcxtExchange`` that records calls and feeds canned WebSocket
data through ``asyncio.Queue``s.

Coverage:

  * ``add_symbol`` reads tick size from market metadata and registers
    in the internal ``SymbolRegistry``.
  * Trades / book / orders streams forward correctly into
    ``runner.on_trade`` / ``runner.on_book_snapshot`` / strategy's
    ``on_order_update``.
  * Outbound order routing for every supported ``order_type``:
    MARKET, LIMIT, STOP_MARKET, STOP_LIMIT, tp_market, tp_limit,
    TRAILING_STOP, CLOSE_POSITION, CANCEL, CANCEL_ALL, MODIFY.
  * ``reduceOnly``, ``timeInForce`` and ``postOnly`` in the params of a
    placement and of an edit.
  * Unsupported order_type goes through ``on_error`` as
    ``UnsupportedOrderType``, no exchange call.
  * Position reconciliation calls strategy's
    ``on_initial_position(ccxt_sym, qty, avg)`` for non-zero
    positions; ``NotSupported`` from spot exchanges is suppressed.
  * Exponential backoff: first stream call fails → broker waits
    ``retry_initial_delay``, doubles, retries; success resets delay.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_ccxt_adapter.py
"""

import asyncio
import os
import sys
import tempfile
import time
import unittest
from unittest import mock

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import lrvx
from lrvx.ccxt import (
    CcxtBroker, UnsupportedOrderType, _LRVX_ORDER_TYPE, _market_tick_size,
    _precision_digits, _precision_step,
)
from support.fake_ccxt import without_client_id


# ── Fake exchange ─────────────────────────────────────────────────────


class _NotSupported(Exception):
    """Mimics ccxt.NotSupported without importing ccxt."""


class FakeCcxtExchange:
    """Minimal stand-in for a ``ccxt.pro`` exchange."""

    def __init__(self, *, markets=None, balance=None, positions=None):
        self.markets = markets or {
            "BTC/USDT": {"precision": {"price": 0.01}},
            "ETH/USDT": {"precision": {"price": 2}},
        }
        self._balance = balance or {"USDT": {"free": 1000.0}}
        self._positions = positions  # None → raise NotSupported
        self._trades_q: asyncio.Queue | None = None
        self._book_q: asyncio.Queue | None = None
        self._orders_q: asyncio.Queue | None = None
        self.calls: list = []  # (method_name, args, kwargs)
        self._next_id = 1
        self.sandbox = False
        self.closed = False
        self.precisionMode = None  # tests override to exercise the precisionMode-aware path

    # Setup -----------------------------------------------------------
    def init_queues(self):
        self._trades_q = asyncio.Queue()
        self._book_q = asyncio.Queue()
        self._bbo_q = asyncio.Queue()
        self._orders_q = asyncio.Queue()

    def feed_trades(self, trades):
        self._trades_q.put_nowait(trades)

    def feed_book(self, book):
        self._book_q.put_nowait(book)

    def feed_bbo(self, tickers):
        self._bbo_q.put_nowait(tickers)

    def feed_orders(self, orders):
        self._orders_q.put_nowait(orders)

    def set_sandbox_mode(self, on):
        self.sandbox = on

    # ccxt surface ----------------------------------------------------
    async def load_markets(self):
        return self.markets

    async def watch_trades(self, symbol):
        return await self._trades_q.get()

    async def watch_order_book(self, symbol, limit=20):
        return await self._book_q.get()

    async def watch_bids_asks(self, symbols):
        return await self._bbo_q.get()

    async def watch_orders(self, symbol=None, since=None, limit=None, params=None):
        return await self._orders_q.get()

    async def fetch_balance(self):
        return self._balance

    async def fetch_positions(self):
        if self._positions is None:
            raise _NotSupported("fetch_positions not supported on spot")
        return self._positions

    def _record(self, name, args, kwargs):
        self.calls.append((name, args, kwargs))
        oid = str(self._next_id)
        self._next_id += 1
        return {"id": oid, "status": "open"}

    # {"params": ...} only when the call had that argument.
    @staticmethod
    def _params(params):
        return {"params": params[0]} if params else {}

    async def create_market_buy_order(self, sym, qty, *params):
        return self._record("create_market_buy_order", (sym, qty), self._params(params))

    async def create_market_sell_order(self, sym, qty, *params):
        return self._record("create_market_sell_order", (sym, qty), self._params(params))

    async def create_limit_buy_order(self, sym, qty, price, *params):
        return self._record("create_limit_buy_order", (sym, qty, price), self._params(params))

    async def create_limit_sell_order(self, sym, qty, price, *params):
        return self._record("create_limit_sell_order", (sym, qty, price), self._params(params))

    async def create_order(self, sym, type_, side, qty, price=None, *params):
        return self._record("create_order", (sym, type_, side, qty, price), self._params(params))

    async def cancel_order(self, oid, sym=None, params=None):
        self.calls.append(("cancel_order", (oid, sym), {}))
        return {"id": oid, "status": "canceled"}

    async def edit_order(self, oid, sym, type_, side, qty, price=None, *params):
        self.calls.append(("edit_order", (oid, sym, type_, side, qty, price),
                           self._params(params)))
        return {"id": oid, "status": "open"}

    async def close(self):
        self.closed = True


# ── Helpers ───────────────────────────────────────────────────────────


def _make_signal(*, symbol_id, order_type, side="", quantity=0.0, price=0.0,
                 trigger_price=0.0, trailing_offset=0.0, trailing_bps=0,
                 order_id=0, new_price=0.0, new_quantity=0.0, **flags):
    """Construct a ``lrvx.Signal`` with the requested fields set."""
    s = lrvx.Signal()
    s.symbol = symbol_id
    s.order_type = order_type
    s.side = side
    s.quantity = quantity
    s.price = price
    s.trigger_price = trigger_price
    s.trailing_offset = trailing_offset
    s.trailing_bps = trailing_bps
    s.order_id = order_id
    s.new_price = new_price
    s.new_quantity = new_quantity
    for name, value in flags.items():  # time_in_force, reduce_only, post_only
        setattr(s, name, value)
    return s


# ── Tests ─────────────────────────────────────────────────────────────


class CcxtBrokerTests(unittest.TestCase):

    # ── construction / config ────────────────────────────────────────
    def test_market_tick_size_parses_decimals_and_tick(self):
        self.assertEqual(_market_tick_size({"precision": {"price": 0.01}}), 0.01)
        self.assertEqual(_market_tick_size({"precision": {"price": 2}}), 0.01)
        self.assertEqual(_market_tick_size({"precision": {"price": 5}}), 0.00001)
        self.assertEqual(_market_tick_size({}), 0.01)
        self.assertEqual(_market_tick_size({"precision": {"price": "weird"}}), 0.01)

    def test_tick_size_mode_disambiguates_values_ge_one(self):
        # without precisionMode, a >= 1 value is guessed to be
        # a decimal-digit count -- correct on a DECIMAL_PLACES
        # exchange, off by 10x-10^11x on a TICK_SIZE one, where a
        # literal tick >= 1 (a $1, $2, $5, $10 tick) is common on
        # options and inverse futures.
        _TICK_SIZE = 4
        self.assertEqual(
            _market_tick_size({"precision": {"price": 1}}, _TICK_SIZE), 1.0
        )
        self.assertEqual(
            _market_tick_size({"precision": {"price": 5}}, _TICK_SIZE), 5.0
        )
        self.assertEqual(
            _market_tick_size({"precision": {"price": 10}}, _TICK_SIZE), 10.0
        )

    def test_decimal_places_mode_rejects_non_integer_digit_count(self):
        _DECIMAL_PLACES = 2
        self.assertIsNone(_precision_step(2.5, _DECIMAL_PLACES))

    def test_precision_digits_matches_market_tick_size(self):
        self.assertEqual(_precision_digits(1e-5), 5)
        self.assertEqual(_precision_digits(1e-8), 8)
        self.assertEqual(_precision_digits(0.01), 2)
        self.assertEqual(_precision_digits(1.0), 0)

    def test_invalid_backoff_params(self):
        fake = FakeCcxtExchange()
        with self.assertRaises(ValueError):
            CcxtBroker("binance", exchange=fake, retry_initial_delay=0)
        with self.assertRaises(ValueError):
            CcxtBroker("binance", exchange=fake,
                       retry_initial_delay=2, retry_max_delay=1)
        with self.assertRaises(ValueError):
            CcxtBroker("binance", exchange=fake, retry_multiplier=0.5)

    # ── add_symbol / load_markets ────────────────────────────────────
    def test_add_symbol_loads_markets_and_registers(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            eth = await broker.add_symbol("ETH/USDT")
            return btc, eth

        btc, eth = asyncio.run(go())
        self.assertNotEqual(int(btc), int(eth))
        self.assertIn(int(btc), broker._sym_to_ccxt)
        self.assertEqual(broker._sym_to_ccxt[int(btc)], "BTC/USDT")
        self.assertEqual(broker._sym_to_ccxt[int(eth)], "ETH/USDT")

    def test_add_symbol_unknown_raises(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)
        with self.assertRaises(ValueError):
            asyncio.run(broker.add_symbol("DOGE/USDT"))

    # ── streams ──────────────────────────────────────────────────────
    def test_trades_stream_forwards(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)
        seen = []

        class S(lrvx.Strategy):
            def on_trade(self, ctx, trade):
                seen.append((trade.price, trade.quantity, trade.is_buy))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(S([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=("trades",), reconcile=False))
            await asyncio.sleep(0)
            now_ms = round(time.time() * 1000)
            fake.feed_trades([
                {"price": 100.5, "amount": 0.5, "side": "buy",  "timestamp": now_ms},
                {"price": 101.0, "amount": 1.0, "side": "sell", "timestamp": now_ms + 1},
            ])
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        self.assertEqual(len(seen), 2)
        self.assertEqual(seen[0], (100.5, 0.5, True))
        self.assertFalse(seen[1][2])

    def test_book_stream_forwards(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)
        seen = []

        class S(lrvx.Strategy):
            def on_book_update(self, ctx):
                seen.append((ctx.best_bid, ctx.best_ask))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(S([btc]))
            fake.init_queues()
            fake.feed_book({
                "bids": [[100.0, 1.0], [99.5, 2.0]],
                "asks": [[100.5, 1.5], [101.0, 2.5]],
                "timestamp": 1_700_000_000_000,
            })
            run_task = asyncio.create_task(
                broker.run(streams=("book",), book_depth=5, reconcile=False)
            )
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        self.assertEqual(len(seen), 1)
        bid, ask = seen[0]
        self.assertEqual(bid, 100.0)
        self.assertEqual(ask, 100.5)

    def test_bbo_stream_forwards_to_book_top(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)
        book_calls = []

        class S(lrvx.Strategy):
            def on_book_update(self, ctx):
                book_calls.append(ctx.best_bid)

        strat = None

        async def go():
            nonlocal strat
            btc = await broker.add_symbol("BTC/USDT")
            strat = S([btc])
            broker.add_strategy(strat)
            fake.init_queues()
            fake.feed_bbo({
                "BTC/USDT": {
                    "symbol": "BTC/USDT",
                    "bid": 100.02, "bidVolume": 4.0,
                    "ask": 100.03, "askVolume": 3.0,
                    "timestamp": 1_700_000_000_000,
                },
            })
            run_task = asyncio.create_task(
                broker.run(streams=("bbo",), reconcile=False)
            )
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        # A top frame lands in the touch, not the depth book: the pull
        # accessors move and on_book_update never fires.
        self.assertEqual(book_calls, [])
        self.assertEqual(strat.best_bid(), 100.02)
        self.assertEqual(strat.best_ask(), 100.03)

    def test_orders_stream_dispatches_to_strategy(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)
        updates = []

        class S(lrvx.Strategy):
            def on_order_update(self, sym, status, filled, avg):
                updates.append((sym, status, filled, avg))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(S([btc]))
            fake.init_queues()
            fake.feed_orders([
                {"symbol": "BTC/USDT", "status": "filled",
                 "filled": 0.5, "average": 100.5},
            ])
            run_task = asyncio.create_task(
                broker.run(streams=("orders",), reconcile=False)
            )
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        self.assertEqual(updates, [("BTC/USDT", "filled", 0.5, 100.5)])

    # ── outbound order routing ───────────────────────────────────────
    def _route(self, sig_kwargs, broker_kwargs=None, exchange_id="binance"):
        """Drive a single signal through the broker; return fake.calls."""
        fake = FakeCcxtExchange()
        broker_kwargs = broker_kwargs or {}
        broker = CcxtBroker(exchange_id, exchange=fake, **broker_kwargs)
        errors = []
        broker.on_error = lambda ctx, exc: errors.append((ctx, type(exc).__name__, str(exc)))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            sig = _make_signal(symbol_id=int(btc), **sig_kwargs)
            run_task = asyncio.create_task(
                broker.run(streams=(), reconcile=False)
            )
            await asyncio.sleep(0)
            broker._on_signal(sig)
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        return fake.calls, errors, broker

    def test_market_buy_routes(self):
        calls, errs, _ = self._route(dict(
            order_type="MARKET", side="buy", quantity=0.01))
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][0], "create_market_buy_order")
        self.assertEqual(calls[0][1], ("BTC/USDT", 0.01))
        self.assertFalse(errs)

    def test_market_sell_routes(self):
        calls, _, _ = self._route(dict(
            order_type="MARKET", side="sell", quantity=0.02))
        self.assertEqual(calls[0][0], "create_market_sell_order")

    def test_limit_buy_routes_with_price(self):
        calls, _, _ = self._route(dict(
            order_type="LIMIT", side="buy", quantity=0.5, price=99.5))
        self.assertEqual(calls[0][0], "create_limit_buy_order")
        self.assertEqual(calls[0][1], ("BTC/USDT", 0.5, 99.5))

    def test_stop_market_routes(self):
        calls, _, _ = self._route(dict(
            order_type="STOP_MARKET", side="sell",
            quantity=0.1, trigger_price=98.0))
        self.assertEqual(calls[0][0], "create_order")
        self.assertEqual(calls[0][1], ("BTC/USDT", "market", "sell", 0.1, None))
        self.assertEqual(calls[0][2]["params"], {"stopLossPrice": 98.0})

    def test_stop_limit_routes(self):
        calls, _, _ = self._route(dict(
            order_type="STOP_LIMIT", side="sell",
            quantity=0.1, price=97.5, trigger_price=98.0))
        self.assertEqual(calls[0][1], ("BTC/USDT", "limit", "sell", 0.1, 97.5))
        self.assertEqual(calls[0][2]["params"], {"stopLossPrice": 98.0})

    def test_take_profit_market_routes(self):
        calls, _, _ = self._route(dict(
            order_type="tp_market", side="sell",
            quantity=0.1, trigger_price=120.0))
        self.assertEqual(calls[0][1], ("BTC/USDT", "market", "sell", 0.1, None))
        self.assertEqual(calls[0][2]["params"], {"takeProfitPrice": 120.0})

    def test_take_profit_limit_routes(self):
        calls, _, _ = self._route(dict(
            order_type="tp_limit", side="sell",
            quantity=0.1, price=121.0, trigger_price=120.0))
        self.assertEqual(calls[0][1], ("BTC/USDT", "limit", "sell", 0.1, 121.0))
        self.assertEqual(calls[0][2]["params"], {"takeProfitPrice": 120.0})

    def test_trailing_stop_routes_with_offset(self):
        calls, _, _ = self._route(dict(
            order_type="TRAILING_STOP", side="sell",
            quantity=0.1, trailing_offset=0.5), exchange_id="okx")
        self.assertEqual(calls[0][1], ("BTC/USDT", "market", "sell", 0.1, None))
        self.assertEqual(calls[0][2]["params"], {"trailingAmount": 0.5})

    def _route_from_strategy(self, emit, exchange_id="binance"):
        """Lets a real strategy emit the signal, so that the fields are the
        ones the engine sends."""
        fake = FakeCcxtExchange()
        errors = []
        broker = CcxtBroker(exchange_id, exchange=fake,
                            on_error=lambda ctx, e: errors.append(e))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            strategy = lrvx.Strategy([btc])
            broker.add_strategy(strategy)
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            emit(strategy)
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        orders = [c for c in fake.calls if c[0] == "create_order"]
        return orders, errors

    def test_strategy_trailing_stop_sends_the_offset(self):
        orders, errors = self._route_from_strategy(
            lambda s: s.trailing_stop("sell", 1.0, 1.0), "okx")
        self.assertEqual(errors, [])
        self.assertEqual([c[1][1] for c in orders], ["market"])
        self.assertEqual(orders[0][2]["params"], {"trailingAmount": 1.0})

    def test_strategy_trailing_stop_percent_sends_the_callback_rate(self):
        orders, errors = self._route_from_strategy(
            lambda s: s.trailing_stop_percent("sell", 100, 1.0))
        self.assertEqual(errors, [])
        self.assertEqual([c[1][1] for c in orders], ["market"])
        self.assertEqual(without_client_id(orders[0][2]["params"]), {"trailingPercent": 1.0})

    def test_trailing_stop_with_neither_field_is_refused(self):
        calls, errs, _ = self._route(dict(
            order_type="TRAILING_STOP", side="sell", quantity=0.1))
        self.assertEqual(calls, [])
        self.assertTrue(any(
            "trailing_offset" in msg and "trailing_bps" in msg for _, _, msg in errs),
            errs)

    def test_close_position_uses_reduce_only(self):
        calls, _, _ = self._route(dict(
            order_type="CLOSE_POSITION", side="sell", quantity=0.1))
        self.assertEqual(calls[0][1][1], "market")
        self.assertEqual(calls[0][2]["params"], {"reduceOnly": True})

    def test_unsupported_order_type_reports_error_no_call(self):
        calls, errs, _ = self._route(dict(
            order_type="ICEBERG", side="buy", quantity=0.1))
        self.assertEqual(calls, [])
        self.assertTrue(any("UnsupportedOrderType" in t for _, t, _ in errs))

    def test_cancel_uses_tracked_ccxt_id(self):
        # Place a limit order first, then cancel by lrvx order_id.
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            broker._on_signal(_make_signal(
                symbol_id=int(btc), order_type="LIMIT", side="buy",
                quantity=0.5, price=99.0, order_id=42,
            ))
            await asyncio.sleep(0.02)
            broker._on_signal(_make_signal(
                symbol_id=int(btc), order_type="CANCEL", order_id=42,
            ))
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        names = [c[0] for c in fake.calls]
        self.assertIn("create_limit_buy_order", names)
        self.assertIn("cancel_order", names)
        # cancel_order must have been called with the id returned for the limit
        cancel = next(c for c in fake.calls if c[0] == "cancel_order")
        self.assertEqual(cancel[1][1], "BTC/USDT")  # symbol arg

    def test_cancel_all_walks_tracked_ids(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            for i in range(3):
                broker._on_signal(_make_signal(
                    symbol_id=int(btc), order_type="LIMIT", side="buy",
                    quantity=0.1, price=99.0, order_id=100 + i,
                ))
            await asyncio.sleep(0.02)
            broker._on_signal(_make_signal(
                symbol_id=int(btc), order_type="CANCEL_ALL"))
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        cancels = [c for c in fake.calls if c[0] == "cancel_order"]
        self.assertEqual(len(cancels), 3)

    def test_modify_calls_edit_order(self):
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            broker._on_signal(_make_signal(
                symbol_id=int(btc), order_type="LIMIT", side="buy",
                quantity=0.5, price=99.0, order_id=7,
            ))
            await asyncio.sleep(0.02)
            broker._on_signal(_make_signal(
                symbol_id=int(btc), order_type="MODIFY", side="buy",
                order_id=7, new_price=98.0, new_quantity=0.4,
            ))
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        edit = next(c for c in fake.calls if c[0] == "edit_order")
        self.assertEqual(edit[1][3], "buy")
        self.assertEqual(edit[1][4], 0.4)
        self.assertEqual(edit[1][5], 98.0)

    def _strategy_orders(self, place, then, exchange_id="binance"):
        """Runs a real strategy: `place` sends its order, `then` acts on the id.

        The signals are the ones the strategy emits, not hand-built: a
        Modify or Cancel signal names an order id and nothing else.
        """
        fake = FakeCcxtExchange()
        errors = []
        broker = CcxtBroker(exchange_id, exchange=fake,
                            on_error=lambda sym, e: errors.append((sym, e)))

        async def go():
            await broker.add_symbol("ETH/USDT")
            btc = await broker.add_symbol("BTC/USDT")
            strat = lrvx.Strategy([btc])
            broker.add_strategy(strat)
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            order_id = place(strat)
            await asyncio.sleep(0.02)
            then(strat, order_id)
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        return fake, errors

    def test_strategy_modify_edits_the_order_it_names(self):
        cases = [
            ("limit", lambda s: s.limit_sell(101.0, 0.5), "sell", 102.0),
            ("limit", lambda s: s.limit_buy(99.0, 0.5), "buy", 98.0),
            ("stop_limit", lambda s: s.stop_limit("sell", 99.0, 98.9, 0.5), "sell", 98.8),
        ]
        for type_, place, side, new_price in cases:
            with self.subTest(type=type_, side=side):
                fake, errors = self._strategy_orders(
                    place, lambda s, oid: s.modify_order(oid, new_price, 0.4), "bybit")
                self.assertEqual(errors, [])
                edits = [c for c in fake.calls if c[0] == "edit_order"]
                self.assertEqual(len(edits), 1, fake.calls)
                oid, sym, edit_type, edit_side, qty, price = edits[0][1]
                self.assertEqual(oid, "1")
                self.assertEqual(sym, "BTC/USDT")
                self.assertEqual(edit_type, "limit")
                self.assertEqual(edit_side, side)
                self.assertEqual(qty, 0.4)
                self.assertEqual(price, new_price)
                want = {"params": {"triggerPrice": 99.0}} if type_ == "stop_limit" else {}
                self.assertEqual(edits[0][2], want)

    def test_strategy_modify_moves_the_trigger_of_a_stop_market(self):
        fake, errors = self._strategy_orders(
            lambda s: s.stop_market("sell", 99.0, 0.5),
            lambda s, oid: s.modify_order(oid, 99.5, 0.4), "bybit")
        self.assertEqual(errors, [])
        edits = [c for c in fake.calls if c[0] == "edit_order"]
        self.assertEqual(len(edits), 1, fake.calls)
        self.assertEqual(edits[0][1], ("1", "BTC/USDT", "market", "sell", 0.4, None))
        self.assertEqual(edits[0][2]["params"], {"triggerPrice": 99.5})

    def test_strategy_cancel_names_the_orders_symbol(self):
        fake, errors = self._strategy_orders(
            lambda s: s.limit_sell(101.0, 0.5), lambda s, oid: s.cancel_order(oid))
        self.assertEqual(errors, [])
        cancels = [c for c in fake.calls if c[0] == "cancel_order"]
        self.assertEqual(len(cancels), 1, fake.calls)
        self.assertEqual(cancels[0][1], ("1", "BTC/USDT"))

    def _run_strategy_take_profit(self, place):
        """A real strategy places a take-profit order; returns (fake, errors, events).

        The signals are the ones the engine emits for ``take_profit_market`` /
        ``take_profit_limit`` (``tp_market`` / ``tp_limit``), and the events are
        the ``(status, order_type)`` pairs the strategy's ``on_order_update``
        receives for the exchange's answer.
        """
        fake = FakeCcxtExchange()
        errors = []
        events = []
        broker = CcxtBroker("binance", exchange=fake,
                            on_error=lambda sym, e: errors.append((sym, e)))

        class S(lrvx.Strategy):
            def on_order_update(self, ctx, event):
                events.append((str(event.status), event.order_type))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            strat = S([btc])
            broker.add_strategy(strat)
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            place(strat)
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        return fake, errors, events

    def test_strategy_take_profit_market_reaches_exchange_and_is_accepted(self):
        fake, errors, events = self._run_strategy_take_profit(
            lambda s: s.take_profit_market("sell", 120.0, 0.1))
        self.assertEqual(errors, [])
        creates = [c for c in fake.calls if c[0] == "create_order"]
        self.assertEqual(len(creates), 1, fake.calls)
        self.assertEqual(creates[0][1], ("BTC/USDT", "market", "sell", 0.1, None))
        self.assertEqual(without_client_id(creates[0][2]["params"]), {"takeProfitPrice": 120.0})
        self.assertEqual(events, [("ACCEPTED", "tp_market")])

    def test_strategy_take_profit_limit_reaches_exchange_and_is_accepted(self):
        fake, errors, events = self._run_strategy_take_profit(
            lambda s: s.take_profit_limit("sell", 120.0, 121.0, 0.1))
        self.assertEqual(errors, [])
        creates = [c for c in fake.calls if c[0] == "create_order"]
        self.assertEqual(len(creates), 1, fake.calls)
        self.assertEqual(creates[0][1], ("BTC/USDT", "limit", "sell", 0.1, 121.0))
        self.assertEqual(without_client_id(creates[0][2]["params"]), {"takeProfitPrice": 120.0})
        self.assertEqual(events, [("ACCEPTED", "tp_limit")])

    def test_lrvx_order_type_values_are_engine_names(self):
        for ccxt_type, lrvx_name in _LRVX_ORDER_TYPE.items():
            with self.subTest(ccxt_type=ccxt_type):
                self.assertIn(lrvx_name, lrvx.ORDER_TYPE_NAMES)

    def _exchange_take_profit_update(self, ccxt_type):
        """An order update for an order placed outside the broker, as the
        orders stream reports it; returns (errors, events)."""
        fake = FakeCcxtExchange()
        errors = []
        events = []
        broker = CcxtBroker("binance", exchange=fake,
                            on_error=lambda sym, e: errors.append((sym, e)))

        class S(lrvx.Strategy):
            def on_order_update(self, ctx, event):
                events.append((str(event.status), event.order_type))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(S([btc]))
            fake.init_queues()
            fake.feed_orders([{
                "id": "ext-1", "symbol": "BTC/USDT", "type": ccxt_type,
                "side": "sell", "status": "open", "filled": 0.0, "average": 0.0,
                "timestamp": 1_700_000_000_000,
            }])
            run_task = asyncio.create_task(
                broker.run(streams=("orders",), reconcile=False))
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        return errors, events

    def test_exchange_take_profit_updates_reach_strategy_with_engine_names(self):
        for ccxt_type, lrvx_name in [
            ("take_profit_market", "tp_market"),
            ("take_profit_limit", "tp_limit"),
        ]:
            with self.subTest(ccxt_type=ccxt_type):
                errors, events = self._exchange_take_profit_update(ccxt_type)
                self.assertEqual(errors, [])
                self.assertEqual(events, [("ACCEPTED", lrvx_name)])

    def test_modify_after_cancel_is_reported(self):
        def then(s, oid):
            s.cancel_order(oid)
            s.modify_order(oid, 102.0, 0.4)

        fake, errors = self._strategy_orders(lambda s: s.limit_sell(101.0, 0.5), then)
        self.assertEqual([c for c in fake.calls if c[0] == "edit_order"], [])
        self.assertEqual(len(errors), 1)
        self.assertIn("MODIFY", str(errors[0][1]))

    def test_failed_cancel_keeps_order_tracked_for_retry_and_clears_on_success(self):
        class FailFirstCancel(FakeCcxtExchange):
            def __init__(self):
                super().__init__()
                self._failed_once = False

            async def cancel_order(self, oid, sym=None, params=None):
                self.calls.append(("cancel_order", (oid, sym), {}))
                if not self._failed_once:
                    self._failed_once = True
                    raise TimeoutError("cancel timed out")
                if sym is None:
                    raise ValueError("ArgumentsRequired: symbol is required")
                return {"id": oid, "status": "canceled"}

        fake = FailFirstCancel()
        errors = []
        broker = CcxtBroker("binance", exchange=fake,
                            on_error=lambda sym, e: errors.append((sym, e)))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            strat = lrvx.Strategy([btc])
            broker.add_strategy(strat)
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            oid = strat.limit_sell(101.0, 0.5)
            await asyncio.sleep(0.02)
            # First cancel fails with timeout.
            strat.cancel_order(oid)
            await asyncio.sleep(0.02)
            # Order must still be tracked in all maps.
            self.assertIn(oid, broker._lrvx_to_ccxt_order)
            self.assertIn(oid, broker._placed_orders)
            self.assertEqual(broker._ccxt_orders_by_sym, {"BTC/USDT": {"1"}})
            # Second cancel sends the same id and symbol and succeeds.
            strat.cancel_order(oid)
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        cancels = [c for c in fake.calls if c[0] == "cancel_order"]
        self.assertEqual(len(cancels), 2, fake.calls)
        self.assertEqual(cancels[0][1], ("1", "BTC/USDT"))
        self.assertEqual(cancels[1][1], ("1", "BTC/USDT"))
        self.assertEqual(len(errors), 1, errors)
        self.assertIsInstance(errors[0][1], TimeoutError)
        # After successful cancel, all tracking maps are cleared.
        self.assertEqual(broker._lrvx_to_ccxt_order, {})
        self.assertEqual(broker._placed_orders, {})
        self.assertEqual(broker._ccxt_orders_by_sym, {})
        self.assertEqual(broker._order_progress, {})

    def test_modify_after_failed_cancel_preserves_side_and_type(self):
        class FailCancel(FakeCcxtExchange):
            async def cancel_order(self, oid, sym=None, params=None):
                self.calls.append(("cancel_order", (oid, sym), {}))
                raise TimeoutError("cancel timed out")

        fake = FailCancel()
        errors = []
        broker = CcxtBroker("bybit", exchange=fake,
                            on_error=lambda sym, e: errors.append((sym, e)))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            strat = lrvx.Strategy([btc])
            broker.add_strategy(strat)
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            oid = strat.stop_limit("sell", 99.0, 98.9, 0.5)
            await asyncio.sleep(0.02)
            strat.cancel_order(oid)
            await asyncio.sleep(0.02)
            strat.modify_order(oid, 98.8, 0.4)
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        self.assertEqual(len(errors), 1, errors)
        self.assertIsInstance(errors[0][1], TimeoutError)
        edits = [c for c in fake.calls if c[0] == "edit_order"]
        self.assertEqual(len(edits), 1, fake.calls)
        self.assertEqual(
            edits[0][1], ("1", "BTC/USDT", "limit", "sell", 0.4, 98.8),
        )
        self.assertEqual(edits[0][2]["params"], {"triggerPrice": 99.0})

    def test_a_terminal_order_update_is_passed_to_the_runner(self):
        """The orders stream is where the broker learns an order is finished;
        it tells the runner, by lrvx order id, so the runner's record of
        forwarded orders does not keep it."""
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)
        closed = []

        class RunnerSpy:
            def __init__(self, inner):
                self._inner = inner

            def order_closed(self, order_id):
                closed.append(order_id)
                self._inner.order_closed(order_id)

            def __getattr__(self, name):
                return getattr(self._inner, name)

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(
                broker.run(streams=("orders",), reconcile=False))
            await asyncio.sleep(0)
            broker._runner = RunnerSpy(broker._runner)
            for lrvx_id in (42, 43, 44):
                broker._on_signal(_make_signal(
                    symbol_id=int(btc), order_type="LIMIT", side="buy",
                    quantity=0.5, price=99.0, order_id=lrvx_id))
            await asyncio.sleep(0.02)
            ccxt_ids = dict(broker._lrvx_to_ccxt_order)
            fake.feed_orders([
                {"id": ccxt_ids[42], "symbol": "BTC/USDT", "status": "open", "filled": 0.1},
                {"id": ccxt_ids[43], "symbol": "BTC/USDT", "status": "closed", "filled": 0.5},
                {"id": ccxt_ids[44], "symbol": "BTC/USDT", "status": "canceled"},
                {"id": "not-ours", "symbol": "BTC/USDT", "status": "closed"},
                {"symbol": "BTC/USDT", "status": "expired"},
            ])
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        self.assertEqual(closed, [43, 44])

    def _run_with_orders(self, fake, script, *, errors=None):
        """Starts a broker on `fake` with the orders stream, hands
        `script(broker, btc)` the running broker, and returns the broker and
        the order ids the runner was told are closed."""
        broker = CcxtBroker(
            "binance", exchange=fake,
            on_error=(lambda ctx, e: errors.append((ctx, e))) if errors is not None else None)
        closed = []

        class RunnerSpy:
            def __init__(self, inner):
                self._inner = inner

            def order_closed(self, order_id):
                closed.append(order_id)
                self._inner.order_closed(order_id)

            def __getattr__(self, name):
                return getattr(self._inner, name)

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(
                broker.run(streams=("orders",), reconcile=False))
            await asyncio.sleep(0)
            broker._runner = RunnerSpy(broker._runner)
            await script(broker, btc)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        return broker, closed

    def test_a_terminal_order_update_drops_the_order_from_the_brokers_maps(self):
        """The maps from lrvx order id to the exchange's id and to what was
        placed only ever grew: an order that filled, was cancelled by the
        venue, expired or was rejected stayed in them for the life of the
        broker."""
        fake = FakeCcxtExchange()
        seen = {}

        async def script(broker, btc):
            for lrvx_id in (42, 43, 44, 45, 46):
                broker._on_signal(_make_signal(
                    symbol_id=int(btc), order_type="LIMIT", side="buy",
                    quantity=0.5, price=99.0, order_id=lrvx_id))
            await asyncio.sleep(0.02)
            ids = dict(broker._lrvx_to_ccxt_order)
            seen.update(ids)
            fake.feed_orders([
                {"id": ids[42], "symbol": "BTC/USDT", "status": "open", "filled": 0.1},
                {"id": ids[43], "symbol": "BTC/USDT", "status": "closed", "filled": 0.5},
                {"id": ids[44], "symbol": "BTC/USDT", "status": "canceled"},
                {"id": ids[45], "symbol": "BTC/USDT", "status": "expired"},
                {"id": ids[46], "symbol": "BTC/USDT", "status": "rejected"},
            ])
            await asyncio.sleep(0.05)

        broker, closed = self._run_with_orders(fake, script)
        self.assertEqual(closed, [43, 44, 45, 46])
        self.assertEqual(broker._lrvx_to_ccxt_order, {42: seen[42]})
        self.assertEqual(list(broker._placed_orders), [42])
        self.assertEqual(broker._ccxt_orders_by_sym, {"BTC/USDT": {seen[42]}})

    def test_the_maps_stay_empty_over_many_closed_orders(self):
        fake = FakeCcxtExchange()

        async def script(broker, btc):
            for lrvx_id in range(1000, 1300):
                broker._on_signal(_make_signal(
                    symbol_id=int(btc), order_type="LIMIT", side="buy",
                    quantity=0.5, price=99.0, order_id=lrvx_id))
            await asyncio.sleep(0.05)
            fake.feed_orders([
                {"id": ccxt_id, "symbol": "BTC/USDT", "status": "closed", "filled": 0.5}
                for ccxt_id in list(broker._lrvx_to_ccxt_order.values())])
            await asyncio.sleep(0.05)

        broker, closed = self._run_with_orders(fake, script)
        self.assertEqual(len(closed), 300)
        self.assertEqual(broker._lrvx_to_ccxt_order, {})
        self.assertEqual(broker._placed_orders, {})
        self.assertEqual(broker._ccxt_orders_by_sym, {})

    def test_an_order_the_exchange_answers_as_finished_is_not_kept(self):
        """A market order is usually closed in the answer to its placement,
        and no update follows on a broker that runs without the orders
        stream."""

        class FillsAtOnce(FakeCcxtExchange):
            async def create_market_buy_order(self, sym, qty, *params):
                res = self._record("create_market_buy_order", (sym, qty), self._params(params))
                res["status"] = "closed"
                return res

        fake = FillsAtOnce()

        async def script(broker, btc):
            for lrvx_id in (7, 8, 9):
                broker._on_signal(_make_signal(
                    symbol_id=int(btc), order_type="MARKET", side="buy",
                    quantity=0.5, order_id=lrvx_id))
            broker._on_signal(_make_signal(
                symbol_id=int(btc), order_type="LIMIT", side="buy",
                quantity=0.5, price=99.0, order_id=10))
            await asyncio.sleep(0.05)

        broker, closed = self._run_with_orders(fake, script)
        self.assertEqual(closed, [7, 8, 9])
        self.assertEqual(list(broker._lrvx_to_ccxt_order), [10])
        self.assertEqual(list(broker._placed_orders), [10])
        self.assertEqual({k: len(v) for k, v in broker._ccxt_orders_by_sym.items()},
                         {"BTC/USDT": 1})

    def test_a_cancel_for_an_order_that_finished_is_reported_not_sent(self):
        fake = FakeCcxtExchange()
        errors = []

        async def script(broker, btc):
            broker._on_signal(_make_signal(
                symbol_id=int(btc), order_type="LIMIT", side="buy",
                quantity=0.5, price=99.0, order_id=42))
            await asyncio.sleep(0.02)
            fake.feed_orders([{"id": broker._lrvx_to_ccxt_order[42], "symbol": "BTC/USDT",
                               "status": "closed", "filled": 0.5}])
            await asyncio.sleep(0.05)
            broker._on_signal(_make_signal(symbol_id=0, order_type="CANCEL", order_id=42))
            await asyncio.sleep(0.02)

        self._run_with_orders(fake, script, errors=errors)
        self.assertEqual([c for c in fake.calls if c[0] == "cancel_order"], [])
        refused = [e for _, e in errors if isinstance(e, ValueError)]
        self.assertEqual(len(refused), 1, errors)
        self.assertIn("CANCEL: no ccxt order id tracked", str(refused[0]))

    # ── reconciliation ───────────────────────────────────────────────
    def test_reconciliation_dispatches_initial_position(self):
        fake = FakeCcxtExchange(positions=[
            {"symbol": "BTC/USDT", "contracts": 0.5, "entryPrice": 100.0},
            {"symbol": "ETH/USDT", "contracts": 0, "entryPrice": 0},
            {"symbol": "DOGE/USDT", "contracts": 1, "entryPrice": 0.1},  # untracked
        ])
        broker = CcxtBroker("binance", exchange=fake)
        seen = []

        class S(lrvx.Strategy):
            def on_initial_position(self, sym, qty, avg):
                seen.append((sym, qty, avg))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(S([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=()))
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        # only BTC tracked, only non-zero qty dispatched, untracked symbol skipped
        self.assertEqual(seen, [("BTC/USDT", 0.5, 100.0)])

    def test_reconciliation_swallows_not_supported(self):
        fake = FakeCcxtExchange(positions=None)  # → raises _NotSupported
        broker = CcxtBroker("binance", exchange=fake)
        errors = []
        broker.on_error = lambda c, e: errors.append((c, e))

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=()))
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        # spot exchange's NotSupported should not surface as a broker error
        position_errors = [e for c, e in errors if c == "positions"]
        self.assertEqual(position_errors, [])

    # ── exponential backoff ──────────────────────────────────────────
    def test_backoff_doubles_on_repeated_failure_then_resets(self):
        # Replace asyncio.sleep with a recorder so we measure the
        # delays without actually sleeping. The broker calls
        # asyncio.sleep(delay) inside _stream — patching the module
        # symbol catches it.
        delays = []
        real_sleep = asyncio.sleep

        async def fake_sleep(d):
            delays.append(d)
            await real_sleep(0)

        from lrvx import ccxt as ccxt_mod

        broker = CcxtBroker(
            "binance", exchange=FakeCcxtExchange(),
            retry_initial_delay=0.5, retry_max_delay=4.0, retry_multiplier=2.0,
        )

        # _stream is an async generator. Drive 3 failures then 1 success.
        attempts = {"n": 0}

        async def flaky():
            attempts["n"] += 1
            if attempts["n"] <= 3:
                raise RuntimeError(f"transient {attempts['n']}")
            return "ok"

        async def drive():
            orig = ccxt_mod.asyncio.sleep
            ccxt_mod.asyncio.sleep = fake_sleep
            try:
                gen = broker._stream(flaky, "test")
                first = await gen.__anext__()
            finally:
                ccxt_mod.asyncio.sleep = orig
            return first

        result = asyncio.run(drive())
        self.assertEqual(result, "ok")
        # 3 failures → 3 sleeps with delays 0.5, 1.0, 2.0 (multiplier=2)
        self.assertEqual(delays, [0.5, 1.0, 2.0])

        # Now drive another failure → success: backoff should have reset
        # to retry_initial_delay (0.5), not continue from 4.0.
        delays.clear()
        attempts["n"] = 0

        async def drive2():
            orig = ccxt_mod.asyncio.sleep
            ccxt_mod.asyncio.sleep = fake_sleep
            try:
                gen = broker._stream(flaky, "test")
                # Consume the first success (after 3 failures, delays
                # 0.5, 1.0, 2.0), then trigger another round.
                await gen.__anext__()
                attempts["n"] = 0  # reset counter to force fresh failures
                await gen.__anext__()
            finally:
                ccxt_mod.asyncio.sleep = orig

        asyncio.run(drive2())
        # 3 + 3 sleeps total; the second batch should also start at 0.5,
        # confirming reset on success.
        self.assertEqual(delays[:3], [0.5, 1.0, 2.0])
        self.assertEqual(delays[3:6], [0.5, 1.0, 2.0])

    def test_backoff_caps_at_retry_max_delay(self):
        delays = []
        real_sleep = asyncio.sleep

        async def fake_sleep(d):
            delays.append(d)
            await real_sleep(0)

        from lrvx import ccxt as ccxt_mod

        broker = CcxtBroker(
            "binance", exchange=FakeCcxtExchange(),
            retry_initial_delay=1.0, retry_max_delay=4.0, retry_multiplier=3.0,
        )
        attempts = {"n": 0}

        async def flaky():
            attempts["n"] += 1
            if attempts["n"] <= 5:
                raise RuntimeError("nope")
            return "ok"

        async def drive():
            orig = ccxt_mod.asyncio.sleep
            ccxt_mod.asyncio.sleep = fake_sleep
            try:
                gen = broker._stream(flaky, "test")
                await gen.__anext__()
            finally:
                ccxt_mod.asyncio.sleep = orig

        asyncio.run(drive())
        # 1.0, 3.0, then capped at 4.0 from there on.
        self.assertEqual(delays, [1.0, 3.0, 4.0, 4.0, 4.0])

    # ── book_depth resolution ────────────────────────────────────────
    def test_book_depth_none_omits_limit_kwarg(self):
        """`book_depth=None` on a non-overridden venue → ccxt picks its
        own default (we don't pass `limit`)."""
        seen_limits = []

        class RecordingFake(FakeCcxtExchange):
            async def watch_order_book(self, symbol, limit=None):
                seen_limits.append(limit)
                if self._book_q is None:
                    await asyncio.sleep(3600)
                return await self._book_q.get()

        fake = RecordingFake()
        broker = CcxtBroker("binance", exchange=fake)

        async def go():
            await broker.add_symbol("BTC/USDT")
            fake.init_queues()
            fake.feed_book({"bids": [[1.0, 1.0]], "asks": [[1.1, 1.0]],
                            "timestamp": 1})
            run_task = asyncio.create_task(
                broker.run(streams=("book",), book_depth=None,
                           reconcile=False)
            )
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        self.assertTrue(seen_limits, "watch_order_book was never called")
        self.assertIsNone(seen_limits[0])

    def test_book_depth_bitget_override_applies(self):
        """`book_depth=None` on bitget → broker resolves to 15 (the venue
        rejects ccxt's default of 50 with code 30016)."""
        seen_limits = []

        class RecordingFake(FakeCcxtExchange):
            async def watch_order_book(self, symbol, limit=None):
                seen_limits.append(limit)
                if self._book_q is None:
                    await asyncio.sleep(3600)
                return await self._book_q.get()

        fake = RecordingFake()
        broker = CcxtBroker("bitget", exchange=fake)

        async def go():
            await broker.add_symbol("BTC/USDT")
            fake.init_queues()
            fake.feed_book({"bids": [[1.0, 1.0]], "asks": [[1.1, 1.0]],
                            "timestamp": 1})
            run_task = asyncio.create_task(
                broker.run(streams=("book",), book_depth=None,
                           reconcile=False)
            )
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        self.assertTrue(seen_limits, "watch_order_book was never called")
        self.assertEqual(seen_limits[0], 15)

    def test_book_depth_explicit_wins_over_override(self):
        """An explicit `book_depth=` always wins over the override table."""
        seen_limits = []

        class RecordingFake(FakeCcxtExchange):
            async def watch_order_book(self, symbol, limit=None):
                seen_limits.append(limit)
                if self._book_q is None:
                    await asyncio.sleep(3600)
                return await self._book_q.get()

        fake = RecordingFake()
        broker = CcxtBroker("bitget", exchange=fake)

        async def go():
            await broker.add_symbol("BTC/USDT")
            fake.init_queues()
            fake.feed_book({"bids": [[1.0, 1.0]], "asks": [[1.1, 1.0]],
                            "timestamp": 1})
            run_task = asyncio.create_task(
                broker.run(streams=("book",), book_depth=5, reconcile=False)
            )
            await asyncio.sleep(0.05)
            await broker.stop()
            try:
                await run_task
            except asyncio.CancelledError:
                pass

        asyncio.run(go())
        self.assertEqual(seen_limits[0], 5)

    # ── market-data recorder symbol mirror ───────────────────────────
    def test_recorder_attached_late_replays_existing_symbols(self):
        """`set_market_data_recorder` after `add_symbol` → recorder gets
        every already-registered symbol on attach."""
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)

        class FakeRecorder:
            def __init__(self):
                self.added = []

            def add_symbol(self, sid, name, *_a, **_kw):
                self.added.append((sid, name))

        rec = FakeRecorder()

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            eth = await broker.add_symbol("ETH/USDT")
            broker.set_market_data_recorder(rec)
            return int(btc), int(eth)

        btc_id, eth_id = asyncio.run(go())
        self.assertEqual(sorted(rec.added),
                         sorted([(btc_id, "BTCUSDT"), (eth_id, "ETHUSDT")]))

    def test_recorder_attached_first_then_add_symbol_mirrors(self):
        """Reverse order: recorder first, then `add_symbol` → each new
        symbol is mirrored as it lands."""
        fake = FakeCcxtExchange()
        broker = CcxtBroker("binance", exchange=fake)

        class FakeRecorder:
            def __init__(self):
                self.added = []

            def add_symbol(self, sid, name, *_a, **_kw):
                self.added.append((sid, name))

        rec = FakeRecorder()
        broker.set_market_data_recorder(rec)

        async def go():
            btc = await broker.add_symbol("BTC/USDT")
            return int(btc)

        btc_id = asyncio.run(go())
        self.assertEqual(rec.added, [(btc_id, "BTCUSDT")])

    def test_recorder_gets_the_real_precision_not_constants(self):
        # add_symbol used to pass the recorder hardcoded
        # constants (2, 8) instead of the precision actually computed
        # for the symbol's tick, regardless of what that tick was.
        fake = FakeCcxtExchange(markets={
            "DOGE/USDT": {"precision": {"price": 1e-05, "amount": 1e-08}},
        })
        broker = CcxtBroker("binance", exchange=fake)

        class FakeRecorder:
            def __init__(self):
                self.added = []

            def add_symbol(self, sid, name, base, quote, price_precision, qty_precision):
                self.added.append((sid, name, price_precision, qty_precision))

        rec = FakeRecorder()
        broker.set_market_data_recorder(rec)

        async def go():
            return await broker.add_symbol("DOGE/USDT")

        asyncio.run(go())
        self.assertEqual(len(rec.added), 1)
        _, name, price_precision, qty_precision = rec.added[0]
        self.assertEqual(name, "DOGEUSDT")
        self.assertEqual(price_precision, 5)
        self.assertEqual(qty_precision, 8)

    def test_recorder_precision_survives_attach_after_add_symbol(self):
        # The late-attach mirror path (set_market_data_recorder after
        # add_symbol already ran) must also carry the real precision,
        # not the (2, 8) fallback.
        fake = FakeCcxtExchange(markets={
            "DOGE/USDT": {"precision": {"price": 1e-05, "amount": 1e-08}},
        })
        broker = CcxtBroker("binance", exchange=fake)

        async def go():
            return await broker.add_symbol("DOGE/USDT")

        asyncio.run(go())

        class FakeRecorder:
            def __init__(self):
                self.added = []

            def add_symbol(self, sid, name, base, quote, price_precision, qty_precision):
                self.added.append((sid, name, price_precision, qty_precision))

        rec = FakeRecorder()
        broker.set_market_data_recorder(rec)
        self.assertEqual(len(rec.added), 1)
        self.assertEqual(rec.added[0][2], 5)
        self.assertEqual(rec.added[0][3], 8)

    def test_a_symbol_the_recorder_refuses_is_refused_by_the_broker(self):
        class Refusal(Exception):
            pass

        class RefusingRecorder:
            def add_symbol(self, sid, name, *_a, **_kw):
                if name == "ETHUSDT":
                    raise Refusal(name)

        broker = CcxtBroker("binance", exchange=FakeCcxtExchange())
        broker.set_market_data_recorder(RefusingRecorder())
        asyncio.run(broker.add_symbol("BTC/USDT"))
        with self.assertRaises(Refusal):
            asyncio.run(broker.add_symbol("ETH/USDT"))

        late = CcxtBroker("binance", exchange=FakeCcxtExchange())
        asyncio.run(late.add_symbol("ETH/USDT"))
        with self.assertRaises(Refusal):
            late.set_market_data_recorder(RefusingRecorder())

    def test_a_tape_that_has_the_id_under_another_name_refuses_the_symbol(self):
        with tempfile.TemporaryDirectory() as root:
            def recorder():
                return lrvx.BinaryLogRecorderHook(root, exchange_name="bybit",
                                                  instrument_type="spot")

            first = recorder()
            first.add_symbol(1, "BTCUSDT")
            runner = lrvx.Runner(lrvx.SymbolRegistry(), on_signal=lambda _s: None)
            runner.set_market_data_recorder(first)
            runner.start()
            runner.on_trade(1, 100.0, 1.0, True, 1_700_000_000_000_000_000)
            runner.stop()

            early = CcxtBroker("bybit", exchange=FakeCcxtExchange())
            early.set_market_data_recorder(recorder())
            late = CcxtBroker("bybit", exchange=FakeCcxtExchange())
            self.assertEqual(int(asyncio.run(late.add_symbol("ETH/USDT"))), 1)
            for attempt in (lambda: asyncio.run(early.add_symbol("ETH/USDT")),
                            lambda: late.set_market_data_recorder(recorder())):
                with self.assertRaises(lrvx.LrvxError) as caught:
                    attempt()
                self.assertEqual(caught.exception.code, "E_INPUT_004")
                self.assertIn("BTCUSDT", str(caught.exception))
                self.assertIn("ETHUSDT", str(caught.exception))

    def test_a_recorder_that_takes_no_symbols_is_attached(self):
        broker = CcxtBroker("binance", exchange=FakeCcxtExchange())
        asyncio.run(broker.add_symbol("BTC/USDT"))
        broker.set_market_data_recorder(object())
        self.assertEqual(int(asyncio.run(broker.add_symbol("ETH/USDT"))), 2)


# ── Order flags ───────────────────────────────────────────────────────

SYM = "BTC/USDT"

# A ccxt market says "spot" for a margin market too; one without the keys is
# what an exchange object that is not ccxt's may have.
MARKETS = {
    "spot": {"spot": True, "margin": False, "swap": False},
    "margin": {"spot": True, "margin": True, "swap": False},
    "swap": {"spot": False, "margin": False, "swap": True},
    "unnamed": {},
}

# order_type: (signal fields, ccxt method, its arguments, params of its own), as
# Binance has them on contracts and OKX everywhere
PLACEMENTS = {
    "market": ({}, "create_market_sell_order", (SYM, 0.5), {}),
    "limit": (dict(price=101.0), "create_limit_sell_order", (SYM, 0.5, 101.0), {}),
    "stop_market": (dict(trigger_price=98.0), "create_order",
                    (SYM, "market", "sell", 0.5, None), {"stopLossPrice": 98.0}),
    "stop_limit": (dict(trigger_price=98.0, price=97.5), "create_order",
                   (SYM, "limit", "sell", 0.5, 97.5), {"stopLossPrice": 98.0}),
    "tp_market": (dict(trigger_price=120.0), "create_order",
                  (SYM, "market", "sell", 0.5, None), {"takeProfitPrice": 120.0}),
    "tp_limit": (dict(trigger_price=120.0, price=121.0), "create_order",
                 (SYM, "limit", "sell", 0.5, 121.0), {"takeProfitPrice": 120.0}),
    "trailing_stop": (dict(trailing_bps=100), "create_order",
                      (SYM, "market", "sell", 0.5, None), {"trailingPercent": 1.0}),
    "close_position": ({}, "create_order", (SYM, "market", "sell", 0.5, None),
                       {"reduceOnly": True}),
}
# What order_params() gives where the exchange has a name of its own for it.
GENERIC = {"stop_market": {"stopPrice": 98.0}, "stop_limit": {"stopPrice": 98.0},
           "tp_market": {"stopPrice": 120.0}, "tp_limit": {"stopPrice": 120.0},
           "trailing_stop": {"callbackRate": 1.0}}

# What each flag adds to the params on its own.
TIMES_IN_FORCE = {"gtc": {}, "ioc": {"timeInForce": "IOC"}, "fok": {"timeInForce": "FOK"},
                  "post_only": {"postOnly": True}}
FLAGS = {(): {}, ("reduce_only",): {"reduceOnly": True}, ("post_only",): {"postOnly": True},
         ("reduce_only", "post_only"): {"reduceOnly": True, "postOnly": True}}


class OrderFlagTests(unittest.TestCase):

    def _send(self, signals, *, market="swap", exchange_id="binance", has=None,
              broker_class=CcxtBroker, exchange_class=FakeCcxtExchange):
        """Sends hand-built signals, one after another; returns the exchange's
        calls and the errors."""
        fake = exchange_class(markets={SYM: {"precision": {"price": 0.01}, **MARKETS[market]}})
        if has is not None:
            fake.has = has
        errors = []
        broker = broker_class(exchange_id, exchange=fake,
                              on_error=lambda sym, e: errors.append((sym, e)))

        async def go():
            btc = await broker.add_symbol(SYM)
            broker.add_strategy(lrvx.Strategy([btc]))
            fake.init_queues()
            run_task = asyncio.create_task(broker.run(streams=(), reconcile=False))
            await asyncio.sleep(0)
            for fields in signals:
                broker._on_signal(_make_signal(symbol_id=int(btc), **fields))
                await asyncio.sleep(0)
            await asyncio.sleep(0.02)
            await broker.stop()
            try:
                await run_task
            except (asyncio.CancelledError, ValueError):
                pass

        asyncio.run(go())
        return fake.calls, errors

    def test_params_of_every_order_type_market_and_flag(self):
        for market in MARKETS:
            cases, signals = [], []
            for order_type, (fields, method, args, own) in PLACEMENTS.items():
                for tif, tif_params in TIMES_IN_FORCE.items():
                    for flags, flag_params in FLAGS.items():
                        want = {**own, **tif_params, **flag_params}
                        if market in ("spot", "margin"):
                            want.pop("reduceOnly", None)
                            if order_type.startswith(("stop", "tp")):
                                want["tdMode"] = "cash"
                        # Only the calls that have a signature of their own go
                        # without the argument when there is nothing to say.
                        given = {"params": want} if want or method == "create_order" else {}
                        cases.append(((order_type, tif, flags), (method, args, given)))
                        signals.append(dict(fields, order_type=order_type, side="sell",
                                            quantity=0.5, time_in_force=tif,
                                            **dict.fromkeys(flags, True)))
            calls, errors = self._send(signals, market=market, exchange_id="okx")
            self.assertEqual(errors, [])
            self.assertEqual(len(calls), len(cases))
            for (name, want), got in zip(cases, calls):
                with self.subTest(market=market, order=name):
                    self.assertEqual(got, want)

    def test_both_sides_carry_the_flags(self):
        calls, errors = self._send([
            dict(order_type=order_type, side=side, quantity=0.5, price=101.0,
                 reduce_only=True, time_in_force="ioc")
            for order_type in ("market", "limit") for side in ("buy", "sell")])
        self.assertEqual(errors, [])
        self.assertEqual([c[0] for c in calls], [
            "create_market_buy_order", "create_market_sell_order",
            "create_limit_buy_order", "create_limit_sell_order"])
        for call in calls:
            self.assertEqual(call[2], {"params": {"reduceOnly": True, "timeInForce": "IOC"}})

    def test_a_time_in_force_with_an_expiry_is_refused_unsent(self):
        for order_type, (fields, *_) in PLACEMENTS.items():
            with self.subTest(order_type=order_type):
                calls, errors = self._send([dict(
                    fields, order_type=order_type, side="sell", quantity=0.5,
                    time_in_force="gtd")])
                self.assertEqual(calls, [])
                self.assertEqual(len(errors), 1)
                self.assertIsInstance(errors[0][1], ValueError)
                self.assertIn("'gtd'", str(errors[0][1]))

    def test_a_strategys_time_in_force_reaches_the_call(self):
        for tif, params in TIMES_IN_FORCE.items():
            with self.subTest(tif=tif):
                fake, errors = CcxtBrokerTests()._strategy_orders(
                    lambda s: (s.limit_buy(99.0, 0.5, tif=tif), s.limit_sell(101.0, 0.5, tif=tif)),
                    lambda s, ids: None)
                self.assertEqual(errors, [])
                calls = [(method, args, without_client_id(given["params"]))
                         for method, args, given in fake.calls]
                self.assertEqual(calls, [
                    ("create_limit_buy_order", (SYM, 0.5, 99.0), params),
                    ("create_limit_sell_order", (SYM, 0.5, 101.0), params)])

    def test_a_derivative_with_a_margin_of_its_own_is_not_a_spot_market(self):
        # Only "spot" drops reduceOnly, whatever "margin" says.
        order = dict(order_type="limit", side="sell", quantity=0.5, price=101.0,
                     reduce_only=True, order_id=7)
        with mock.patch.dict(MARKETS, {"swap": {"spot": False, "margin": True, "swap": True}}):
            calls, errors = self._send(
                [order, dict(order_type="modify", order_id=7, new_price=102.0, new_quantity=0.4)],
                exchange_id="htx", has={"editOrder": "emulated"})
        self.assertEqual(errors, [])
        self.assertEqual([c[2] for c in calls], [{"params": {"reduceOnly": True}}] * 2)

    def test_a_trigger_order_without_a_trigger_is_refused_unsent(self):
        for order_type in ("stop_market", "stop_limit", "tp_market", "tp_limit"):
            for trigger in (0.0, -1.0):
                with self.subTest(order_type=order_type, trigger=trigger):
                    calls, errors = self._send([dict(
                        order_type=order_type, side="sell", quantity=0.5, price=97.5,
                        trigger_price=trigger, reduce_only=True)])
                    self.assertEqual(calls, [])
                    self.assertEqual(len(errors), 1)
                    self.assertIsInstance(errors[0][1], ValueError)

    def test_a_trailing_percentage_goes_before_an_offset(self):
        calls, errors = self._send([dict(order_type="trailing_stop", side="sell", quantity=0.5,
                                         trailing_bps=100, trailing_offset=5.0)])
        self.assertEqual(errors, [])
        self.assertEqual(calls[0][2], {"params": {"trailingPercent": 1.0}})

    def test_a_time_in_force_nobody_knows_is_refused_and_an_empty_one_is_gtc(self):
        order = dict(order_type="limit", side="sell", quantity=0.5, price=101.0)
        for tif in ("unknown", "day", "IOC"):
            with self.subTest(tif=tif):
                calls, errors = self._send([dict(order, time_in_force=tif)])
                self.assertEqual(calls, [])
                self.assertEqual(len(errors), 1)
                self.assertIn(repr(tif), str(errors[0][1]))
        calls, errors = self._send([dict(order, time_in_force="")])
        self.assertEqual((errors, [c[2] for c in calls]), ([], [{}]))

    def test_every_order_type_can_be_cancelled_and_modified_after_it_is_placed(self):
        for order_type, (fields, *_) in PLACEMENTS.items():
            for act, method in ((dict(order_type="cancel"), "cancel_order"),
                                (dict(order_type="modify", new_price=99.0, new_quantity=0.4),
                                 "edit_order")):
                with self.subTest(order_type=order_type, act=method):
                    calls, errors = self._send([
                        dict(fields, order_type=order_type, side="sell", quantity=0.5, order_id=7),
                        dict(act, order_id=7)], exchange_id="okx")
                    if (order_type, method) == ("trailing_stop", "edit_order"):
                        self.assertEqual(len(calls), 1)
                        self.assertIn("cannot be modified", str(errors[0][1]))
                        continue
                    self.assertEqual(errors, [])
                    self.assertEqual([(c[0], c[1][:2]) for c in calls[1:]], [(method, ("1", SYM))])

    # ── order_params in a subclass ───────────────────────────────────

    def test_an_order_params_override_is_used_for_every_order_type(self):
        seen = []

        class Tagged(CcxtBroker):
            def order_params(self, ccxt_sym, sig):
                params = super().order_params(ccxt_sym, sig)
                seen.append((ccxt_sym, sig.order_type, dict(params)))
                params["tdMode"] = "cross"
                return params

        calls, errors = self._send(
            [dict(fields, order_type=order_type, side="sell", quantity=0.5)
             for order_type, (fields, *_) in PLACEMENTS.items()], broker_class=Tagged)
        self.assertEqual(errors, [])
        self.assertEqual(calls, [
            (method, args, {"params": {**own, "tdMode": "cross"}})
            for _, method, args, own in PLACEMENTS.values()])
        self.assertEqual(seen, [(SYM, order_type, GENERIC.get(order_type, own))
                                for order_type, (_, _, _, own) in PLACEMENTS.items()])

    def test_an_order_params_override_has_the_last_word(self):
        class Renamed(CcxtBroker):
            def order_params(self, ccxt_sym, sig):
                params = super().order_params(ccxt_sym, sig)
                return {"exec": "PO"} if params.pop("postOnly", False) else {}

        calls, errors = self._send([
            dict(order_type="limit", side="sell", quantity=0.5, price=101.0, post_only=True),
            dict(order_type="limit", side="sell", quantity=0.5, price=101.0, reduce_only=True),
        ], broker_class=Renamed)
        self.assertEqual(errors, [])
        self.assertEqual([c[2] for c in calls], [{"params": {"exec": "PO"}}, {}])

    # exchange_id and has of an edit that places a new order, of one that sends
    # the whole order again, and of one that sends what changes.
    EDITS = (("htx", {"editOrder": "emulated"}), ("bitfinex", {"editOrder": True}),
             ("bybit", {"editOrder": True}))

    def _place_and_modify_each(self, returned, **where):
        """The calls and the errors for an order of every type and a modify of
        each, when order_params returns `returned`."""
        class Returns(CcxtBroker):
            def order_params(self, ccxt_sym, sig):
                return returned

        signals = []
        for order_id, (order_type, (fields, *_)) in enumerate(PLACEMENTS.items(), 1):
            signals += [dict(fields, order_type=order_type, side="sell", quantity=0.5,
                             order_id=order_id),
                        dict(order_type="modify", order_id=order_id, new_price=99.0,
                             new_quantity=0.4)]
        calls, errors = self._send(signals, broker_class=Returns, **where)
        errors = [str(error) for _, error in errors]
        if where["exchange_id"] != "bybit":
            return calls, errors
        # Every placement has a clientOrderId there, and an edit has none.
        return [(method, args, given if method == "edit_order" else
                 {"params": without_client_id(given["params"], "bybit")})
                for method, args, given in calls], errors

    def test_an_order_params_override_that_returns_none_adds_nothing(self):
        for name, has in self.EDITS:
            with self.subTest(exchange=name):
                where = dict(exchange_id=name, has=has)
                calls, errors = self._place_and_modify_each(None, **where)
                self.assertEqual((calls, errors), self._place_and_modify_each({}, **where))
                self.assertLessEqual({"create_limit_sell_order", "edit_order"},
                                     {method for method, *_ in calls})

    def test_the_dict_an_order_params_override_returns_is_not_written_into(self):
        class WritesIntoParams(FakeCcxtExchange):
            """As some of ccxt's methods do."""
            @staticmethod
            def _params(params):
                got = FakeCcxtExchange._params([dict(p) for p in params])
                for p in params:
                    p["ofAnOrderBefore"] = True
                return got

        for name, has in self.EDITS:
            with self.subTest(exchange=name):
                # A trigger and a distance in words that ccxt does not know, so
                # that every order goes out as it is.
                trigger = ({"type": "EXCHANGE STOP", "price": "95"} if name == "bitfinex"
                           else {"stop_price": 95.0})
                own = {"tdMode": "cross", "trailing_delta": 5.0, **trigger}
                always = dict(own)
                calls, errors = self._place_and_modify_each(
                    always, exchange_id=name, has=has, exchange_class=WritesIntoParams)
                self.assertEqual((always, errors), (own, []))
                self.assertEqual([c[2] for c in calls if c[0] != "edit_order"],
                                 [{"params": own}] * len(PLACEMENTS))
                self.assertNotIn("ofAnOrderBefore", str(calls))

    # ── flags of an edited order ─────────────────────────────────────

    def _edits(self, fields, *, new_price=98.0, times=1, **where):
        calls, errors = self._send(
            [dict(dict(order_type="limit", side="buy", quantity=0.5, price=99.0), order_id=7,
                  **fields)]
            + [dict(order_type="modify", order_id=7, new_price=new_price, new_quantity=0.4)] * times,
            **where)
        self.assertEqual(errors, [])
        edits = [c for c in calls if c[0] == "edit_order"]
        self.assertEqual(len(edits), times)
        return edits

    def test_an_edit_repeats_the_flags_the_exchange_would_drop(self):
        both = {"postOnly", "reduceOnly"}
        # exchange, its has["editOrder"], market, the flags an edit repeats
        cases = [
            ("htx", "emulated", "swap", both),
            ("htx", "emulated", "spot", {"postOnly"}),
            ("htx", "emulated", "margin", {"postOnly"}),
            # Edits that send the whole order again.
            ("bitfinex", True, "swap", both),
            ("bitfinex", True, "spot", {"postOnly"}),
            ("derive", True, "swap", both),
            ("hyperliquid", True, "swap", both),
            ("hyperliquid", True, "spot", {"postOnly"}),
            ("bullish", True, "swap", {"postOnly"}),
            ("poloniex", True, "spot", {"postOnly"}),
            ("kraken", True, "spot", {"postOnly"}),
            ("upbit", True, "spot", {"postOnly"}),
            # binance replaces a spot order and amends a futures one.
            ("binance", True, "spot", {"postOnly"}),
            ("binance", True, "margin", {"postOnly"}),
            ("binance", True, "swap", set()),
            ("binanceus", True, "spot", {"postOnly"}),
            # Edits that amend the order in place.
            ("bybit", True, "swap", set()),
            ("okx", True, "swap", set()),
            ("okx", True, "spot", set()),
            ("kucoin", True, "spot", set()),
            ("deribit", True, "swap", set()),
            ("gate", True, "swap", set()),
            ("gate", True, "spot", set()),
            ("krakenfutures", True, "swap", set()),
            ("bitget", True, "swap", set()),
            ("bybit", True, "spot", set()),
            # Edits that replace the order and have no field for the flags.
            ("bitget", True, "spot", set()),
            ("bitstamp", True, "spot", set()),
            ("foxbit", True, "spot", set()),
        ]
        asked = [({}, set()), (dict(reduce_only=True), {"reduceOnly"}),
                 (dict(post_only=True), {"postOnly"}),
                 (dict(time_in_force="post_only"), {"postOnly"}),
                 (dict(reduce_only=True, post_only=True), both)]
        for exchange_id, edit_order, market, repeated in cases:
            for flags, names in asked:
                with self.subTest(exchange=exchange_id, market=market, flags=flags):
                    (edit,) = self._edits(flags, market=market, exchange_id=exchange_id,
                                          has={"editOrder": edit_order})
                    self.assertEqual(edit[1], ("1", SYM, "limit", "buy", 0.4, 98.0))
                    want = {name: True for name in names & repeated}
                    if exchange_id == "htx" and market != "swap":
                        # A new order, which has a clientOrderId there.
                        self.assertEqual(without_client_id(edit[2]["params"], "htx"), want)
                    else:
                        self.assertEqual(edit[2], {"params": want} if want else {})

    def test_the_class_that_has_the_edit_says_whether_it_is_a_new_order(self):
        def ccxt_class(module, base, own_edit):
            body = {"__module__": module}
            if own_edit:
                async def edit_order(self, *args, **kwargs):
                    return await FakeCcxtExchange.edit_order(self, *args, **kwargs)
                body["edit_order"] = edit_order
            return type("exchange", (base,), body)

        both = {"postOnly": True, "reduceOnly": True}
        base = ccxt_class("ccxt.base.exchange", FakeCcxtExchange, True)
        base_async = ccxt_class("ccxt.async_support.base.exchange", base, True)
        # whether the exchange has an edit of its own, its has["editOrder"], the params
        cases = [("mexc", False, None, both), ("blofin", False, False, both),
                 ("htx", False, "emulated", both), ("bybit", True, True, {}),
                 ("bitmart", True, "emulated", {}), ("woo", True, "emulated", {}),
                 ("woofipro", True, "emulated", {"postOnly": True}),
                 ("modetrade", True, "emulated", {"postOnly": True})]
        for name, own_edit, has, want in cases:
            exchange = ccxt_class(f"ccxt.async_support.{name}", base_async, own_edit)
            pro = ccxt_class(f"ccxt.pro.{name}", exchange, False)
            # A wrapper of the user around the edit changes nothing.
            wrapped = ccxt_class("my_bot", pro, True)
            only_base = ccxt_class(f"ccxt.{name}", base, own_edit)
            for exchange_class in (exchange, pro, wrapped, only_base):
                with self.subTest(exchange=name, module=exchange_class.__module__):
                    (edit,) = self._edits(dict(reduce_only=True, post_only=True),
                                          exchange_id=name, has={"editOrder": has},
                                          exchange_class=exchange_class)
                    self.assertEqual(edit[2], {"params": want} if want else {})

    def test_an_exchange_not_made_by_ccxt_repeats_nothing_unless_it_says_emulated(self):
        for has in ({}, {"editOrder": None}, {"editOrder": False}, {"editOrder": True}):
            with self.subTest(has=has):
                (edit,) = self._edits(dict(reduce_only=True, post_only=True),
                                      exchange_id="htx", has=has)
                self.assertEqual(edit[2], {})

    def test_each_order_is_edited_with_its_own_flags(self):
        flags = {7: dict(post_only=True), 8: {}, 9: dict(reduce_only=True),
                 10: dict(reduce_only=True, time_in_force="post_only"), 11: {}}
        want = {7: {"postOnly": True}, 8: None, 9: {"reduceOnly": True},
                10: {"postOnly": True, "reduceOnly": True}, 11: None}
        placed = [dict(order_type="limit", side="buy", quantity=0.5, price=99.0, order_id=oid,
                       **asked) for oid, asked in flags.items()]
        order = [11, 7, 8, 10, 9, 8, 7]
        calls, errors = self._send(
            placed + [dict(order_type="modify", order_id=oid, new_price=98.0, new_quantity=0.4)
                      for oid in order],
            exchange_id="htx", has={"editOrder": "emulated"})
        self.assertEqual(errors, [])
        ids = {oid: str(i) for i, oid in enumerate(flags, 1)}
        self.assertEqual([(c[1][0], c[2].get("params")) for c in calls if c[0] == "edit_order"],
                         [(ids[oid], want[oid]) for oid in order])

    def test_an_order_a_subclass_keeps_itself_can_still_be_modified(self):
        class Own(CcxtBroker):
            async def _place_limit(self, sym, side, sig):
                res = await self.exchange.create_limit_buy_order(sym, sig.quantity, sig.price)
                self._lrvx_to_ccxt_order[sig.order_id] = res["id"]

        for name, has in self.EDITS:
            with self.subTest(exchange=name):
                calls, errors = self._send(
                    [dict(order_type="limit", side="buy", quantity=0.5, price=99.0, order_id=7),
                     dict(order_type="modify", side="buy", order_id=7, new_price=98.0,
                          new_quantity=0.4)],
                    broker_class=Own, exchange_id=name, has=has)
                self.assertEqual(errors, [])
                self.assertEqual(calls[1:], [
                    ("edit_order", ("1", SYM, "limit", "buy", 0.4, 98.0), {})])

    def test_bingx_gets_post_only_as_a_time_in_force(self):
        # Its edit copies the params into the request as they are.
        for market, flags, want in (
                ("swap", dict(post_only=True, reduce_only=True),
                 {"timeInForce": "PostOnly", "reduceOnly": True}),
                ("swap", dict(reduce_only=True), {"reduceOnly": True}),
                ("spot", dict(post_only=True, reduce_only=True), {"timeInForce": "PostOnly"})):
            with self.subTest(market=market, flags=flags):
                for _ in range(2):
                    (edit,) = self._edits(flags, market=market, exchange_id="bingx",
                                          has={"editOrder": True})
                    self.assertEqual(edit[2], {"params": want})

    def test_only_an_order_placed_anew_is_told_its_time_in_force(self):
        for tif in ("ioc", "fok"):
            for name, has, params in (
                    ("htx", "emulated", {"reduceOnly": True, "timeInForce": tif.upper()}),
                    ("bitfinex", True, {"reduceOnly": True})):
                with self.subTest(tif=tif, exchange=name):
                    (edit,) = self._edits(dict(time_in_force=tif, reduce_only=True),
                                          exchange_id=name, has={"editOrder": has})
                    self.assertEqual(edit[2], {"params": params})

    def test_the_flags_of_a_trigger_order_go_beside_its_trigger(self):
        cases = [(dict(order_type="stop_market", trigger_price=95.0), "stopLossPrice", 96.0),
                 (dict(order_type="tp_market", trigger_price=95.0), "takeProfitPrice", 96.0),
                 (dict(order_type="stop_limit", trigger_price=95.0, price=94.0),
                  "stopLossPrice", 95.0),
                 (dict(order_type="tp_limit", trigger_price=95.0, price=94.0),
                  "takeProfitPrice", 95.0)]
        for fields, name, trigger in cases:
            for exchange_id, edit_order, want in (
                    ("aster", "emulated", {name: trigger, "reduceOnly": True}),
                    ("bybit", True, {"triggerPrice": trigger})):
                with self.subTest(order=fields["order_type"], exchange=exchange_id):
                    (edit,) = self._edits(dict(fields, side="sell", quantity=0.5, reduce_only=True),
                                          new_price=96.0, exchange_id=exchange_id,
                                          has={"editOrder": edit_order})
                    self.assertEqual(edit[2], {"params": want})

    def test_every_edit_of_an_order_repeats_its_flags(self):
        edits = self._edits(dict(reduce_only=True, post_only=True), times=3,
                            exchange_id="htx", has={"editOrder": "emulated"})
        for edit in edits:
            self.assertEqual(edit[2], {"params": {"postOnly": True, "reduceOnly": True}})


if __name__ == "__main__":
    unittest.main(verbosity=2)

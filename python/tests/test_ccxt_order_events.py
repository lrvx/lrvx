"""Order updates and fills on CcxtBroker, against an in-process exchange.

The broker called ``strategy.on_order_update(ccxt_sym, status, filled,
avg)``. ``lrvx.Strategy.on_order_update`` takes ``(ctx, event)``, so a
strategy that did not override it raised TypeError on every update, and one
written for a backtest received arguments it could not read. Updates and
fills now arrive as they do in a backtest and in paper mode: fills in
``on_fill(ctx, event)`` and nowhere else, everything else in
``on_order_update(ctx, event)``.

The orders stream is opened by the broker itself before it places an order,
and a cancel-all tells the runner which orders it finished.
"""
from __future__ import annotations

import asyncio
import os
import sys
import time
import warnings

import numpy as np
import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from lrvx.paper import PaperBroker  # noqa: E402
from support.fake_ccxt import FakeOrderExchange, kind_of, without_client_id  # noqa: E402

T0 = 1_788_220_800_000_000_000


class Recording(lrvx.Strategy):
    """Buys 1 at market on its first trade and writes down what it hears."""

    def __init__(self, symbols, act=None):
        super().__init__(symbols)
        self.act = act or (lambda s: s.market_buy(1.0))
        self.order_id = None
        self.fills = []
        self.updates = []

    def on_trade(self, ctx, trade):
        if self.order_id is None:
            self.order_id = self.act(self)

    def on_fill(self, ctx, event):
        self.fills.append((event.order_id, event.status, event.side, event.fill_qty,
                           event.fill_price, ctx.position))

    def on_order_update(self, ctx, event):
        self.updates.append((event.order_id, event.status))


def _drive(fake, make_strategy, script, *, streams=("trades",), exchange_id="binance", **options):
    """Run a broker over `fake`; `script(fake, strategy, broker)` is an
    async function run once the strategy has seen one trade."""
    errors = []
    broker = CcxtBroker(exchange_id, exchange=fake,
                        on_error=lambda where, e: errors.append((where, repr(e))), **options)
    out = {}

    async def go():
        btc = await broker.add_symbol("BTC/USDT")
        strategy = make_strategy([btc])
        broker.add_strategy(strategy)
        out["strategy"] = strategy
        run = asyncio.create_task(broker.run(streams=streams, reconcile=False))
        await asyncio.sleep(0)
        fake.feed_trades([{"price": 100.0, "amount": 1.0, "side": "buy",
                           "timestamp": round(time.time() * 1000)}])
        await asyncio.sleep(0.02)
        await script(fake, strategy, broker)
        await asyncio.sleep(0.02)
        await broker.stop()
        try:
            await run
        except asyncio.CancelledError:
            pass

    asyncio.run(go())
    return out["strategy"], broker, errors


async def _nothing(fake, strategy, broker):
    pass


def test_an_unoverridden_strategy_takes_an_order_update():
    """The base class's on_order_update(ctx, event) was called with four
    arguments: a TypeError for every update."""
    fake = FakeOrderExchange()

    class PlacesOnly(lrvx.Strategy):
        def __init__(self, symbols):
            super().__init__(symbols)
            self.sent = False

        def on_trade(self, ctx, trade):
            if not self.sent:
                self.sent = True
                self.limit_buy(99.0, 1.0)

    async def script(fake, strategy, broker):
        fake.push("100")
        await asyncio.sleep(0.02)
        fake.fill("100", 1.0, 99.0)

    _, _, errors = _drive(fake, PlacesOnly, script, streams=("trades", "orders"))
    assert errors == []


def test_fills_go_to_on_fill_and_everything_else_to_on_order_update():
    fake = FakeOrderExchange()

    async def script(fake, strategy, broker):
        fake.fill("100", 0.4, 99.0)
        await asyncio.sleep(0.02)
        fake.push("100")  # the same state again: nothing new to report
        await asyncio.sleep(0.02)
        fake.fill("100", 0.6, 98.0)

    strategy, broker, errors = _drive(
        fake, lambda syms: Recording(syms, lambda s: s.limit_buy(99.0, 1.0)), script)

    assert errors == []
    oid = strategy.order_id
    assert strategy.updates == [(oid, "ACCEPTED")]
    assert [f[:4] for f in strategy.fills] == [
        (oid, "PARTIALLY_FILLED", "buy", pytest.approx(0.4)),
        (oid, "FILLED", "buy", pytest.approx(0.6)),
    ]
    # Each fill's own price, worked back from the running average.
    assert [f[4] for f in strategy.fills] == [pytest.approx(99.0), pytest.approx(98.0)]
    # ctx.position inside on_fill counts the fill.
    assert [f[5] for f in strategy.fills] == [pytest.approx(0.4), pytest.approx(1.0)]
    assert broker._order_progress == {} and broker._lrvx_to_ccxt_order == {}


@pytest.mark.parametrize("ending, status", [
    ("canceled", "CANCELED"), ("expired", "EXPIRED"), ("rejected", "REJECTED")])
def test_an_order_the_exchange_ends_reaches_on_order_update(ending, status):
    fake = FakeOrderExchange()

    async def script(fake, strategy, broker):
        fake.end("100", ending)

    strategy, _, errors = _drive(
        fake, lambda syms: Recording(syms, lambda s: s.limit_buy(99.0, 1.0)), script)

    assert errors == []
    assert strategy.updates == [(strategy.order_id, "ACCEPTED"), (strategy.order_id, status)]
    assert strategy.fills == []


def test_a_market_order_filled_in_its_answer_is_one_fill():
    """Reported from the answer to the placement; the stream's repeat of the
    finished order adds nothing."""
    fake = FakeOrderExchange(fill_market_at=100.5)

    async def script(fake, strategy, broker):
        fake.push("100")

    strategy, _, errors = _drive(fake, Recording, script)

    assert errors == []
    assert strategy.fills == [
        (strategy.order_id, "FILLED", "buy", pytest.approx(1.0), pytest.approx(100.5),
         pytest.approx(1.0))]
    assert strategy.updates == []


def _backtest_fills():
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(reg, 0.0, 10_000.0)
    strategy = Recording([sym])
    runner.set_strategy(strategy)
    ts = np.arange(3, dtype=np.int64) * 1_000_000_000 + T0
    runner.run_ohlcv(ts, np.full(3, 100.5), "BTCUSDT")
    return strategy


def _paper_fills():
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    broker = PaperBroker(reg)
    strategy = Recording([sym])
    broker.set_strategy(strategy)
    broker.start()
    for i in range(3):
        broker.observe_trade(sym, 100.5, 1.0, True, T0 + i * 1_000_000_000)
    broker.stop()
    return strategy


def test_one_strategy_class_hears_its_fill_the_same_way_in_all_three():
    """Backtest, paper and CcxtBroker: the fill arrives in on_fill with the
    order's id, side, quantity, price and the position after it, and never in
    on_order_update."""
    live, _, errors = _drive(FakeOrderExchange(fill_market_at=100.5), Recording, _nothing)
    assert errors == []

    for strategy in (_backtest_fills(), _paper_fills(), live):
        assert len(strategy.fills) == 1, strategy.fills
        order_id, status, side, qty, price, position = strategy.fills[0]
        assert order_id == strategy.order_id
        assert (status, side) == ("FILLED", "buy")
        assert qty == pytest.approx(1.0) and price == pytest.approx(100.5)
        assert position == pytest.approx(1.0)
        assert all(s not in ("FILLED", "PARTIALLY_FILLED") for _, s in strategy.updates)


def test_the_orders_stream_starts_when_the_broker_places_an_order():
    """With the default streams nothing watched the orders: a resting order
    was never reported filled and never left the broker's maps."""
    fake = FakeOrderExchange()

    async def script(fake, strategy, broker):
        assert fake.orders_watched >= 1, "placing an order opened the stream"
        assert list(broker._lrvx_to_ccxt_order.values()) == ["100"]
        fake.fill("100", 1.0, 99.0)

    strategy, broker, errors = _drive(
        fake, lambda syms: Recording(syms, lambda s: s.limit_buy(99.0, 1.0)), script)

    assert errors == []
    assert [f[1] for f in strategy.fills] == ["FILLED"]
    assert broker._lrvx_to_ccxt_order == {} and broker._placed_orders == {}


def test_a_broker_that_places_nothing_never_opens_the_orders_stream():
    fake = FakeOrderExchange()
    _drive(fake, lambda syms: Recording(syms, lambda s: 0), _nothing)
    assert fake.orders_watched == 0


@pytest.mark.parametrize("bare", [False, True], ids=["full answer", "bare answer"])
def test_cancel_all_closes_the_orders_it_cancelled(bare):
    """It dropped them from the broker's maps and told nobody; and it dropped
    the ones whose cancel had failed as well."""
    fake = FakeOrderExchange(bare_cancel_answer=bare)
    closed = []

    class TwoThenCancelAll(Recording):
        def on_trade(self, ctx, trade):
            if self.order_id is None:
                self.order_id = self.limit_buy(99.0, 1.0)
                self.second = self.limit_buy(98.0, 1.0)

    async def script(fake, strategy, broker):
        broker._runner = _ClosedSpy(broker._runner, closed)
        fake.fail_cancel.add("101")
        strategy.cancel_all_orders()
        await asyncio.sleep(0.02)
        assert closed == [strategy.order_id]
        assert broker._lrvx_to_ccxt_order == {strategy.second: "101"}, \
            "the order whose cancel failed is still tracked"

    strategy, broker, errors = _drive(fake, TwoThenCancelAll, script)

    assert [e[0] for e in errors] == ["BTC/USDT"], errors
    assert (strategy.order_id, "CANCELED") in strategy.updates
    assert (strategy.second, "CANCELED") not in strategy.updates


class _ClosedSpy:
    """The broker's runner, with order_closed calls written down."""

    def __init__(self, runner, closed):
        self._runner = runner
        self._closed = closed

    def order_closed(self, order_id):
        self._closed.append(order_id)
        self._runner.order_closed(order_id)

    def __getattr__(self, name):
        return getattr(self._runner, name)


def test_the_four_argument_on_order_update_still_gets_its_call():
    fake = FakeOrderExchange()
    seen = []

    class Old(lrvx.Strategy):
        def __init__(self, symbols):
            super().__init__(symbols)
            self.sent = False
            self.fills = []

        def on_trade(self, ctx, trade):
            if not self.sent:
                self.sent = True
                self.limit_buy(99.0, 1.0)

        def on_order_update(self, sym, status, filled, avg):
            seen.append((sym, status, filled, avg))

        def on_fill(self, ctx, event):
            self.fills.append(event.status)

    async def script(fake, strategy, broker):
        fake.fill("100", 1.0, 99.0)

    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        strategy, _, errors = _drive(fake, Old, script)

    assert errors == []
    # The first is the answer to the question the broker asks after a placement.
    assert seen == [("BTC/USDT", "open", 0.0, 99.0), ("BTC/USDT", "closed", 1.0, 99.0)]
    assert strategy.fills == ["FILLED"]
    assert any(issubclass(w.category, DeprecationWarning) and "on_order_update" in str(w.message)
               for w in caught)


def test_runner_on_order_event_refuses_names_it_does_not_know():
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    runner = lrvx.Runner(reg, lambda s: None)
    for kwargs, word in (({"side": "long", "status": "FILLED"}, "long"),
                         ({"side": "buy", "status": "DONE"}, "DONE"),
                         ({"side": "buy", "status": "FILLED", "order_type": "lmt"}, "lmt")):
        with pytest.raises(ValueError) as excinfo:
            runner.on_order_event(1, sym, **kwargs)
        assert word in str(excinfo.value)


# The orders stream fails and is subscribed again.

STREAM_LOST = ("orders", "ConnectionError('orders stream lost')")


QUICK = {"retry_initial_delay": 0.02, "retry_max_delay": 0.02, "orders_check_delay": 0.02}


def _limit_buys(count):
    def act(strategy):
        return [strategy.limit_buy(99.0, 1.0) for _ in range(count)][0]
    return lambda syms: Recording(syms, act)


async def _opened(fake, broker):
    """Wait until the orders stream has been checked for the first time, and
    forget what was asked by then."""
    while any(s.check is None or s.questions for s in broker._orders_streams):
        await asyncio.sleep(0.001)
    fake.calls = [c for c in fake.calls if c[0] != "fetch"]


def _reconnect(fake, during_gap, *, orders=1, after=None, **options):
    """Place `orders` limit orders, lose the orders stream, run
    `during_gap(fake)` before it is back, and `after(fake)` once it is."""
    async def script(fake, strategy, broker):
        await _opened(fake, broker)
        fake.drop_orders_stream()
        await asyncio.sleep(0)
        during_gap(fake)
        await asyncio.sleep(0.1)
        if after is not None:
            after(fake)

    return _drive(fake, _limit_buys(orders), script, **{**QUICK, **options})


def _fetched(fake):
    return [c[1] for c in fake.calls if c[0] == "fetch"]


@pytest.mark.parametrize("qty, status", [(1.0, "FILLED"), (0.4, "PARTIALLY_FILLED")])
def test_a_fill_while_the_orders_stream_was_down_is_reported(qty, status):
    fake = FakeOrderExchange()
    strategy, broker, errors = _reconnect(fake, lambda f: f.fill_unseen("100", qty, 98.0))

    assert errors == [STREAM_LOST]
    assert strategy.fills == [(strategy.order_id, status, "buy", pytest.approx(qty),
                               pytest.approx(98.0), pytest.approx(qty))]
    assert ("fetch", "100", "BTC/USDT", {}) in fake.calls
    assert (strategy.order_id in broker._lrvx_to_ccxt_order) == (status != "FILLED")


def test_a_cancel_while_the_orders_stream_was_down_is_reported():
    fake = FakeOrderExchange()
    strategy, broker, _ = _reconnect(
        fake, lambda f: f.orders["100"].update(status="canceled"))

    assert strategy.updates == [(strategy.order_id, "ACCEPTED"), (strategy.order_id, "CANCELED")]
    assert strategy.fills == []
    assert broker._lrvx_to_ccxt_order == {} and broker._ccxt_orders_by_sym == {}


@pytest.mark.parametrize("qty", [1.0, 0.4])
def test_a_fill_from_both_the_check_and_the_stream_counts_once(qty):
    fake = FakeOrderExchange()
    strategy, _, _ = _reconnect(fake, lambda f: f.fill_unseen("100", qty, 98.0),
                                after=lambda f: f.push("100"))

    assert _fetched(fake) == ["100"]
    assert [f[3] for f in strategy.fills] == [pytest.approx(qty)]


def test_a_fill_while_the_new_subscription_opens_is_reported():
    """After the broker has asked for the stream, before the stream delivers."""
    fake = FakeOrderExchange()

    def during_gap(fake):
        fake.on_watch_orders = lambda: asyncio.get_running_loop().call_later(
            0.005, fake.fill_unseen, "100", 1.0, 98.0)

    strategy, _, _ = _reconnect(fake, during_gap)
    assert [f[1] for f in strategy.fills] == ["FILLED"]


def test_orders_are_checked_once_per_reconnect():
    fake = FakeOrderExchange()

    def during_gap(fake):
        # The first attempt to subscribe again fails too.
        fake.drop_orders_stream()

    _, _, errors = _reconnect(fake, during_gap, after=lambda f: f.push("100"))
    assert errors == [STREAM_LOST, STREAM_LOST]
    assert _fetched(fake) == ["100"]


def test_orders_are_not_checked_again_once_the_stream_delivers():
    """The first update after a reconnect ends it: the subscriptions that
    follow are ordinary ones."""
    fake = FakeOrderExchange()

    async def script(fake, strategy, broker):
        await _opened(fake, broker)
        fake.drop_orders_stream()
        await asyncio.sleep(0.1)
        for _ in range(2):
            fake.push("100")
            await asyncio.sleep(0.06)

    _drive(fake, _limit_buys(1), script, **QUICK)
    assert fake.orders_watched == 4
    assert _fetched(fake) == ["100"]


def test_the_check_waits_for_orders_check_delay():
    """A fill later than the retry delay, before the subscription is open."""
    fake = FakeOrderExchange()

    def during_gap(fake):
        fake.on_watch_orders = lambda: asyncio.get_running_loop().call_later(
            0.03, fake.fill_unseen, "100", 1.0, 98.0)

    strategy, _, _ = _reconnect(fake, during_gap, retry_initial_delay=0.005,
                                retry_max_delay=0.005, orders_check_delay=0.06)
    assert [f[1] for f in strategy.fills] == ["FILLED"]


@pytest.mark.parametrize("exchange_id", ["bybit", "bybiteu", "bybitid"])
def test_bybit_is_asked_with_the_acknowledgement_ccxt_requires(exchange_id):
    """Without it ccxt refuses fetch_order on a unified account."""
    fake = FakeOrderExchange()
    strategy, _, errors = _reconnect(fake, lambda f: f.fill_unseen("100", 1.0, 98.0),
                                     exchange_id=exchange_id)

    assert errors == [STREAM_LOST]
    assert [c for c in fake.calls if c[0] == "fetch"] == [
        ("fetch", "100", "BTC/USDT", {"acknowledged": True})]
    assert [f[1] for f in strategy.fills] == ["FILLED"]


def test_an_exchange_that_says_it_has_fetch_order_is_asked():
    fake = FakeOrderExchange()
    fake.has = {"fetchOrder": True}
    strategy, _, _ = _reconnect(fake, lambda f: f.fill_unseen("100", 1.0, 98.0))

    assert _fetched(fake) == ["100"]
    assert [f[1] for f in strategy.fills] == ["FILLED"]


class _SlowFetch(FakeOrderExchange):
    """Answers fetch_order with the state at the time of the request, late."""

    async def fetch_order(self, oid, sym=None, params=None):
        order = await super().fetch_order(oid, sym, params)
        await asyncio.sleep(0.05)
        return order


def test_an_answer_for_an_order_replaced_meanwhile_is_dropped():
    """The edit answers under a new id while the old one is being fetched."""
    fake = _SlowFetch()
    fake.on_edit = {"replace": True}

    async def script(fake, strategy, broker):
        await _opened(fake, broker)
        fake.drop_orders_stream()
        while not _fetched(fake):
            await asyncio.sleep(0.005)
        strategy.modify_order(strategy.order_id, 98.0, 1.0)
        fake.feed_trades([{"price": 100.0, "amount": 1.0, "side": "buy",
                           "timestamp": round(time.time() * 1000)}])
        await asyncio.sleep(0.1)

    strategy, broker, errors = _drive(fake, _limit_buys(1), script, **QUICK)

    assert errors == [STREAM_LOST]
    assert _fetched(fake) == ["100"]
    assert broker._lrvx_to_ccxt_order == {strategy.order_id: "101"}
    assert strategy.updates == [(strategy.order_id, "ACCEPTED")]


def test_a_negative_orders_check_delay_is_refused():
    with pytest.raises(ValueError, match="orders_check_delay"):
        CcxtBroker("binance", orders_check_delay=-1.0)


def test_an_order_that_cannot_be_fetched_does_not_stop_the_others():
    fake = FakeOrderExchange()

    def during_gap(fake):
        fake.fail_fetch = {"101"}
        for oid in ("100", "101", "102"):
            fake.fill_unseen(oid, 1.0, 98.0)

    strategy, broker, errors = _reconnect(fake, during_gap, orders=3)
    assert errors == [STREAM_LOST, ("BTC/USDT", "RuntimeError('fetch of 101 failed')")]
    assert sorted(_fetched(fake)) == ["100", "101", "102"]
    assert len(strategy.fills) == 2
    assert broker._ccxt_orders_by_sym == {"BTC/USDT": {"101"}}


@pytest.mark.parametrize("lacks", ["method", "has"])
def test_an_exchange_without_fetch_order_logs_one_warning(lacks, caplog):
    fake = FakeOrderExchange()
    if lacks == "method":
        fake.fetch_order = None
    else:
        fake.has = {"fetchOrder": None}

    async def script(fake, strategy, broker):
        for _ in range(2):
            fake.drop_orders_stream()
            await asyncio.sleep(0.08)
        fake.fill("100", 1.0, 98.0)

    strategy, _, errors = _drive(fake, _limit_buys(1), script, **QUICK)
    assert errors == [STREAM_LOST, STREAM_LOST]
    assert _fetched(fake) == []
    assert len([r for r in caplog.records if "fetch_order" in r.getMessage()]) == 1
    assert [f[1] for f in strategy.fills] == ["FILLED"]


# ── refused placements vs unknown outcomes (#728) ────────────────────


class _FakeExchangeError(Exception):
    pass


class ExchangeError(_FakeExchangeError):
    pass


class InsufficientFunds(ExchangeError):
    pass


class InvalidOrder(ExchangeError):
    pass


class NetworkError(Exception):
    pass


class RequestTimeout(NetworkError):
    pass


class _RefusingExchange(FakeOrderExchange):
    """FakeOrderExchange whose create / cancel / edit can raise a configured error."""

    def __init__(self, *, create_error=None, cancel_error=None, edit_error=None,
                 create_response=None):
        super().__init__()
        self.create_error = create_error
        self.cancel_error = cancel_error
        self.edit_error = edit_error
        self.create_response = create_response

    def _place(self, sym, type_, side, qty, price):
        if self.create_error is not None:
            raise self.create_error
        if self.create_response is not None:
            self.calls.append((type_, sym, side, qty, price))
            return dict(self.create_response)
        return super()._place(sym, type_, side, qty, price)

    async def cancel_order(self, oid, sym=None, params=None):
        if self.cancel_error is not None:
            raise self.cancel_error
        return await super().cancel_order(oid, sym)

    async def edit_order(self, oid, sym, type_, side, qty, price=None, *params):
        if self.edit_error is not None:
            raise self.edit_error
        return await super().edit_order(oid, sym, type_, side, qty, price, *params)


class _RecordingReasons(Recording):
    def __init__(self, symbols, act=None):
        super().__init__(symbols, act=act)
        self.reasons = []

    def on_order_update(self, ctx, event):
        super().on_order_update(ctx, event)
        self.reasons.append((event.order_id, event.status, event.reject_reason))


def _drive_with_closed_spy(fake, make_strategy, script=_nothing):
    errors = []
    closed = []
    broker = CcxtBroker("binance", exchange=fake,
                        on_error=lambda where, e: errors.append((where, e)))
    out = {}

    async def go():
        btc = await broker.add_symbol("BTC/USDT")
        strategy = make_strategy([btc])
        broker.add_strategy(strategy)
        out["strategy"] = strategy
        run = asyncio.create_task(broker.run(streams=("trades",), reconcile=False))
        await asyncio.sleep(0)
        broker._runner = _ClosedSpy(broker._runner, closed)
        fake.feed_trades([{"price": 100.0, "amount": 1.0, "side": "buy",
                           "timestamp": round(time.time() * 1000)}])
        await asyncio.sleep(0.02)
        await script(fake, strategy, broker)
        await asyncio.sleep(0.02)
        await broker.stop()
        try:
            await run
        except asyncio.CancelledError:
            pass

    asyncio.run(go())
    return out["strategy"], broker, errors, closed


@pytest.mark.parametrize("exc, reason_text", [
    (InsufficientFunds("not enough USDT"), "not enough USDT"),
    (InvalidOrder("order notional below minimum"), "order notional below minimum"),
])
def test_exchange_refusal_reports_rejected_and_closes_order(exc, reason_text):
    fake = _RefusingExchange(create_error=exc)
    strategy, _, errors, closed = _drive_with_closed_spy(
        fake, lambda syms: _RecordingReasons(syms, lambda s: s.limit_buy(99.0, 1.0)))

    assert len(errors) == 1 and errors[0][0] == "BTC/USDT" and errors[0][1] is exc
    assert strategy.reasons == [(strategy.order_id, "REJECTED", reason_text)]
    assert closed == [strategy.order_id]


@pytest.mark.parametrize("act, reason_word", [
    (lambda s: s.market_buy(0.0), "non-positive quantity"),
    (lambda s: s.limit_buy(0.0, 1.0), "non-positive price"),
])
def test_local_validation_refusal_reports_rejected_and_closes_order(act, reason_word):
    fake = _RefusingExchange()
    strategy, _, errors, closed = _drive_with_closed_spy(
        fake, lambda syms: _RecordingReasons(syms, act))

    assert fake.calls == []
    assert len(errors) == 1 and isinstance(errors[0][1], ValueError)
    assert len(strategy.reasons) == 1
    oid, status, reason = strategy.reasons[0]
    assert oid == strategy.order_id and status == "REJECTED"
    assert reason_word in reason
    assert closed == [strategy.order_id]


def test_unsupported_order_type_reports_rejected_and_closes_order():
    fake = _RefusingExchange()

    class _SynthSig:
        symbol = 1
        order_type = "ICEBERG"
        side = "buy"
        quantity = 1.0
        order_id = 777

    async def script(fake, strategy, broker):
        _SynthSig.symbol = int(broker._ccxt_to_sym["BTC/USDT"])
        broker._on_signal(_SynthSig())

    strategy, _, errors, closed = _drive_with_closed_spy(
        fake, lambda syms: _RecordingReasons(syms, lambda s: 0), script)

    assert fake.calls == []
    assert len(errors) == 1 and "UnsupportedOrderType" in type(errors[0][1]).__name__
    assert len(strategy.reasons) == 1
    oid, status, reason = strategy.reasons[0]
    assert oid == 777 and status == "REJECTED" and "ICEBERG" in reason
    assert closed == [777]


@pytest.mark.parametrize("exc", [
    RequestTimeout("timed out waiting for response"),
    NetworkError("connection reset"),
    TimeoutError("socket timeout"),
])
def test_timeout_or_network_error_produces_no_rejected(exc):
    fake = _RefusingExchange(create_error=exc)
    strategy, _, errors, closed = _drive_with_closed_spy(
        fake, lambda syms: _RecordingReasons(syms, lambda s: s.limit_buy(99.0, 1.0)))

    assert errors[0][1] is exc
    assert ["it may be live" in str(e) for _, e in errors[1:]] == [True], "the broker has stopped"
    assert strategy.reasons == []
    assert closed == []


@pytest.mark.parametrize("action", ["cancel", "modify"])
def test_failed_cancel_or_modify_does_not_reject_or_close_order(action):
    exc = InvalidOrder("cannot change order right now")
    fake = _RefusingExchange(
        cancel_error=exc if action == "cancel" else None,
        edit_error=exc if action == "modify" else None,
    )

    async def script(fake, strategy, broker):
        if action == "cancel":
            strategy.cancel_order(strategy.order_id)
        else:
            strategy.modify_order(strategy.order_id, 98.0, 1.0)

    strategy, broker, errors, closed = _drive_with_closed_spy(
        fake, lambda syms: _RecordingReasons(syms, lambda s: s.limit_buy(99.0, 1.0)), script)

    assert len(errors) == 1 and errors[0][1] is exc
    assert all(status != "REJECTED" for _, status, _ in strategy.reasons)
    assert closed == []
    assert strategy.order_id in broker._lrvx_to_ccxt_order


def test_post_accept_value_error_produces_no_rejected():
    fake = _RefusingExchange(
        create_response={"id": "7", "status": "open", "filled": "n/a"},
    )
    strategy, _, errors, closed = _drive_with_closed_spy(
        fake, lambda syms: _RecordingReasons(syms, lambda s: s.limit_buy(99.0, 1.0)))

    assert len(fake.calls) == 1
    assert isinstance(errors[0][1], ValueError)
    assert ["it may be live" in str(e) for _, e in errors[1:]] == [True], "the broker has stopped"
    assert strategy.reasons == []
    assert closed == []


# ── order flags as the exchange acts on them ─────────────────────────


class _Checking(FakeOrderExchange):
    """Refuses the combinations ccxt's is_post_only() refuses before it sends."""

    def _create(self, params, sym, type_, *order):
        asked = params[0] if params else {}
        if asked.get("postOnly"):
            tif = asked.get("timeInForce")
            if tif in ("IOC", "FOK"):
                raise InvalidOrder(f"postOnly orders cannot have timeInForce equal to {tif}")
            if type_ == "market":
                raise InvalidOrder("market orders cannot be postOnly")
        return super()._create(params, sym, type_, *order)


@pytest.mark.parametrize("fields, reason", [
    (dict(order_type="limit", price=99.0, post_only=True, time_in_force="ioc"),
     "postOnly orders cannot have timeInForce equal to IOC"),
    (dict(order_type="limit", price=99.0, post_only=True, time_in_force="fok"),
     "postOnly orders cannot have timeInForce equal to FOK"),
    (dict(order_type="market", post_only=True), "market orders cannot be postOnly"),
    (dict(order_type="limit", price=99.0, time_in_force="gtd"),
     "time in force 'gtd' cannot be sent: the signal carries no expiry time"),
])
def test_flags_that_cannot_be_sent_reject_the_order(fields, reason):
    """A combination ccxt refuses reaches the strategy like a refusal of the
    exchange, and so does the time in force the broker refuses itself."""
    fake = _Checking()

    async def script(fake, strategy, broker):
        signal = lrvx.Signal()
        signal.order_id, signal.symbol = 777, int(broker._ccxt_to_sym["BTC/USDT"])
        signal.side, signal.quantity = "buy", 1.0
        for name, value in fields.items():
            setattr(signal, name, value)
        broker._on_signal(signal)

    strategy, broker, errors, closed = _drive_with_closed_spy(
        fake, lambda syms: _RecordingReasons(syms, lambda s: 0), script)

    assert fake.orders == {}
    assert [str(e) for _, e in errors] == [reason]
    assert strategy.reasons == [(777, "REJECTED", reason)]
    assert closed == [777]
    assert broker._lrvx_to_ccxt_order == {} and broker._pending_placements == {}


class _SwapAccount(FakeOrderExchange):
    """One swap position. Market orders fill at once; a reduce-only one is cut
    to the position, or refused when there is nothing to reduce."""

    def __init__(self):
        super().__init__(fill_market_at=100.0)
        self.markets["BTC/USDT"].update(spot=False, swap=True)
        self.net = 0.0

    def _create(self, params, sym, type_, side, qty, price):
        if type_ == "market" and not kind_of(type_, params[0] if params else {}):
            sign = 1.0 if side == "buy" else -1.0
            if params and params[0].get("reduceOnly"):
                qty = min(qty, -sign * self.net)
                if qty <= 0:
                    raise InvalidOrder("ReduceOnly Order is rejected")
            self.net += sign * qty
        return super()._create(params, sym, type_, side, qty, price)

    def stop_fires(self, oid, qty):
        """The stop sells `qty`; the strategy is not told yet."""
        self.net -= qty
        self.fill_unseen(oid, qty, 95.0)


@pytest.mark.parametrize("sold_by_the_stop", [2.0, 1.5, 0.0])
def test_close_position_never_turns_the_position_around(sold_by_the_stop):
    """The stop has sold some of the position, and close_position() is sent
    for all 2.0 of it before the strategy hears of that. Sent as a plain market
    order it opened a short of what the stop had sold."""
    fake = _SwapAccount()

    async def script(fake, strategy, broker):
        assert fake.net == 2.0
        strategy.stop_market("sell", 95.0, 2.0)
        await asyncio.sleep(0.02)
        if sold_by_the_stop:
            fake.stop_fires("101", sold_by_the_stop)
        strategy.close_position()
        await asyncio.sleep(0.02)
        if sold_by_the_stop:
            fake.push("101")

    strategy, _, errors = _drive(
        fake, lambda syms: Recording(syms, lambda s: s.market_buy(2.0)), script)

    assert fake.net == 0.0
    assert strategy.fills[-1][5] == pytest.approx(0.0), "the strategy ends flat as well"
    refused = sold_by_the_stop == 2.0
    assert ["ReduceOnly" in text for _, text in errors] == [True] * refused
    assert [status for _, status in strategy.updates].count("REJECTED") == int(refused)


def test_a_replaced_order_stays_post_only_through_every_edit():
    """The exchange answers each edit under a new id; the order the next edit
    names is still the one the strategy asked to be post-only."""
    fake = FakeOrderExchange()
    fake.has = {"editOrder": "emulated"}
    fake.on_edit = {"replace": True}

    async def script(fake, strategy, broker):
        for price in (98.0, 97.0, 96.0):
            strategy.modify_order(strategy.order_id, price, 1.0)
            await asyncio.sleep(0.02)

    _, _, errors = _drive(
        fake, lambda syms: Recording(syms, lambda s: s.limit_buy(99.0, 1.0, tif="post_only")),
        script)

    assert errors == []
    flags = {"postOnly": True}
    sent = [(call, oid, without_client_id(params)) for call, oid, params in fake.params]
    assert sent == [("create", "100", flags), ("edit", "100", flags),
                    ("edit", "101", flags), ("edit", "102", flags)]

"""The position a strategy starts with.

The coins on a spot account are in no list of positions, so a strategy that
buys when it holds nothing bought on top of them, and nothing said that it
started at zero. And where an account held a long and a short of one symbol,
the strategy read only the first of the two.
"""
from __future__ import annotations

import asyncio
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

from support.fake_ccxt import ExchangeError, RequestTimeout  # noqa: E402
from test_ccxt_contract_sizes import market  # noqa: E402
from test_ccxt_start_stop import BTC, Exchange, Trader, play  # noqa: E402

ETH, EUR, PERP = "ETH/USDT", "BTC/EUR", "BTC/USDT:USDT"


class InvalidOrder(ExchangeError):
    pass


class Account(Exchange):
    """An account with coins on it, ``coins`` of ``{"BTC": {"total": 1.0}}``."""

    def __init__(self, coins=None, *symbols, **limits):
        super().__init__(*(symbols or (BTC,)))
        self.markets.update({name: market(name, limits={
            kind: {"min": least} for kind, least in limits.items()}) for name in self.markets})
        self.coins = coins or {}
        self.options = {}
        # The arguments of every request for the balance.
        self.balances = []
        self.fail_balance = None
        self.fail_ticker = None

    async def fetch_balance(self, *args):
        self.balances.append(args)
        await self._wait("balance")
        if self.fail_balance:
            raise self.fail_balance
        return self.coins

    async def fetch_ticker(self, sym, params=None):
        answer = await super().fetch_ticker(sym, params)
        if self.fail_ticker:
            raise self.fail_ticker
        return answer


async def started(s):
    await asyncio.sleep(1)


@pytest.fixture
def start(caplog):
    """Runs a broker with one strategy for all the symbols of the account.
    Returns the positions it read in on_start and those it was told of, the
    errors, and what the log says of the account."""
    def run(x, **options):
        read, told = {}, []

        class Reader(Trader):
            def on_start(self):
                read.update({name: self.position(sym) for name, sym in s_of(self).items()})

            def on_initial_position(self, *position):
                told.append(position)

        def s_of(strategy):
            return dict(zip(x.markets, strategy.symbols, strict=True))

        caplog.clear()
        for used in (x.closed, x._queues, x._subscriptions):
            used.clear()
        s = play(started, x, trader=Reader, **{"reconcile": True, **options})
        said = [r.getMessage() for r in caplog.records if "on the account" in r.getMessage()]
        return read, told, s.errors, said
    return run


def warning(coins, symbols, exchange_id="binance"):
    return (f"ccxt broker: {exchange_id} has {coins} on the account, and the position of the "
            f"strategy starts at zero in {symbols}. To start with what the account has, pass "
            'spot_position="balance" to CcxtBroker; to start at zero without this warning, '
            'spot_position="zero"')


# Coins of a spot account.

def test_the_coins_of_the_account_are_named_and_not_counted(start):
    x = Account({"BTC": {"free": 0.25, "used": 0.75, "total": 1.0}, "DOGE": {"total": 5.0},
                 "USDT": {"total": 1000.0}})
    assert start(x) == ({BTC: 0.0}, [], [], [warning("1 BTC", BTC)])
    assert x.balances == [()] and x.tickers == []


def test_one_message_names_them_all(start):
    x = Account({"BTC": {"total": 0.00001}, "ETH": {"total": 20.0}}, BTC, EUR, ETH)
    assert start(x)[3] == [warning("0.00001 BTC, 20 ETH", f"{BTC}, {EUR}, {ETH}")]


def test_zero_is_zero_and_nothing_is_said(start):
    x = Account({"BTC": {"total": 1.0}})
    assert start(x, spot_position="zero") == ({BTC: 0.0}, [], [], [])


def test_the_strategy_starts_with_the_balance(start):
    x = Account({"BTC": {"free": 0.25, "used": 0.75, "total": 1.0}})
    x.last = 97.5
    assert start(x, spot_position="balance") == ({BTC: 1.0}, [(BTC, 1.0, 97.5)], [], [])


@pytest.mark.parametrize("of_coin, size", [
    ({"free": 0.25, "used": 0.5, "total": None}, 0.75), ({"free": 0.25}, 0.25),
    ({"used": 0.5, "free": None}, 0.5), ({"total": 0.0, "free": 1.0}, 0.0), ({}, 0.0),
    ({"total": "1.5"}, 1.5)])
def test_a_balance_without_a_total(of_coin, size, start):
    assert start(Account({"BTC": of_coin}), spot_position="balance")[0] == {BTC: size}


def test_what_is_bought_adds_to_it():
    x = Account({"BTC": {"total": 1.0}})

    async def script(s):
        await started(s)
        s.strategy.market_buy(0.5)

    s = play(script, x, spot_position="balance", reconcile=True)
    assert s.position == 1.5 and s.errors == []


@pytest.mark.parametrize("mode", ["balance", None])
def test_what_no_order_can_sell_is_not_a_position(mode, start):
    x = Account({"BTC": {"total": 0.0009}}, amount=0.001)
    assert start(x, spot_position=mode) == ({BTC: 0.0}, [], [], [])


def test_the_smallest_order_is_a_position(start):
    x = Account({"BTC": {"total": 0.001}}, amount=0.001, cost=0.1)
    assert start(x, spot_position="balance")[0] == {BTC: 0.001}


def test_what_is_worth_too_little_for_an_order_is_not_a_position(start):
    x = Account({"BTC": {"total": 0.001}}, amount=0.001, cost=0.2)
    assert start(x, spot_position="balance") == ({BTC: 0.0}, [], [], [])


@pytest.mark.parametrize("held, size", [(1.2345678, 1.234), (0.0005, 0.0)])
def test_the_position_is_cut_to_the_step_of_an_order(held, size, start):
    x = Account({"BTC": {"total": held}})

    def amount_to_precision(sym, amount):
        cut = int(amount * 1000) / 1000
        if not cut:
            raise InvalidOrder("amount must be greater than minimum amount precision of 0.001")
        return str(cut)

    x.amount_to_precision = amount_to_precision
    assert start(x, spot_position="balance")[0] == {BTC: size}


def test_a_step_that_ccxt_does_not_know_cuts_nothing(start):
    x = Account({"BTC": {"total": 1.2345678}})

    def amount_to_precision(sym, amount):
        raise KeyError("precision")

    x.amount_to_precision = amount_to_precision
    assert start(x, spot_position="balance")[0] == {BTC: 1.2345678}


def test_a_coin_that_is_owed_is_a_short_position(start):
    assert start(Account({"BTC": {"total": -2.0}}), spot_position="balance")[0] == {BTC: -2.0}


def test_coins_that_two_symbols_could_hold_are_given_to_neither(start):
    x = Account({"BTC": {"total": 1.0}, "ETH": {"total": 2.0}}, BTC, EUR, ETH)
    read, told, [(where, error)], said = start(x, spot_position="balance")
    assert read == {BTC: 0.0, EUR: 0.0, ETH: 2.0} and told == [(ETH, 2.0, 100.0)] and said == []
    assert where == BTC
    assert f"the 1 BTC of the account could be the position in any of {BTC}, {EUR}" in error
    assert "broker.runner.seed_position(" in error


@pytest.mark.parametrize("last, error, why", [
    (None, None, "the ticker has none"),
    (100.0, RequestTimeout("GET timed out"), "RequestTimeout: GET timed out")])
def test_without_a_price_the_position_has_no_entry(last, error, why, start):
    x = Account({"BTC": {"total": 1.0}}, cost=5.0)
    x.last, x.fail_ticker = last, error
    read, told, errors, _ = start(x, spot_position="balance")
    assert read == {BTC: 1.0} and told == [(BTC, 1.0, 0.0)]
    assert errors == [(BTC, "RuntimeError: the position starts with the balance of the account and "
                            f"without an entry price, because the last price is not known: {why}")]


def test_a_balance_that_cannot_be_read(start):
    x = Account({"BTC": {"total": 1.0}}, BTC, ETH, PERP)
    x.fail_balance = RequestTimeout("GET timed out")
    assert start(x)[2] == [("balance", "RequestTimeout: GET timed out")]
    assert start(x, spot_position="zero")[2] == [("balance", "RequestTimeout: GET timed out")]
    read, told, errors, _ = start(x, spot_position="balance")
    assert set(read.values()) == {0.0} and told == []
    assert errors == [("balance", f"RuntimeError: the position starts at zero in {BTC}, {ETH}, "
                                  "because the balance is not known: RequestTimeout: GET timed out")]


@pytest.mark.parametrize("default, args", [
    (None, ()), ("spot", ()), ("margin", ()), ("swap", ({"type": "spot"},)),
    ("future", ({"type": "spot"},)), ("delivery", ({"type": "spot"},)),
    ("option", ({"type": "spot"},))])
def test_the_account_with_the_coins_is_asked(default, args, start):
    x = Account({"BTC": {"total": 1.0}})
    x.options = {"defaultType": default} if default else {}
    assert start(x, spot_position="balance")[0] == {BTC: 1.0}
    assert x.balances == [args]


def test_without_a_spot_symbol_the_usual_account_is_asked(start):
    x = Account({"BTC": {"total": 1.0}}, PERP)
    x.options = {"defaultType": "swap"}
    for mode in (None, "balance"):
        assert start(x, spot_position=mode) == ({PERP: 0.0}, [], [], [])
    assert x.balances == [(), ()]


def test_a_position_that_the_exchange_reports_is_not_counted_twice(start):
    x = Account({"BTC": {"total": 1.0}})
    x.positions = [{"symbol": BTC, "side": "long", "contracts": 1.0, "entryPrice": 90.0}]
    assert start(x, spot_position="balance") == ({BTC: 1.0}, [(BTC, 1.0, 90.0)], [], [])
    assert start(x)[3] == []


def test_without_reconcile_nothing_is_asked(start):
    x = Account({"BTC": {"total": 1.0}})
    for mode in (None, "balance"):
        assert start(x, spot_position=mode, reconcile=False) == ({BTC: 0.0}, [], [], [])
    assert x.balances == []


def test_a_symbol_that_no_strategy_trades_is_not_spoken_of(caplog):
    x = Account({"BTC": {"total": 1.0}, "ETH": {"total": 2.0}}, BTC, ETH)

    class OfOne(Trader):
        def __init__(self, symbols, **does):
            super().__init__(symbols[:1], **does)

    play(started, x, trader=OfOne, reconcile=True)
    assert [r.getMessage() for r in caplog.records if "on the account" in r.getMessage()] == [
        warning("1 BTC", BTC)]
    x = Account(x.coins, BTC, ETH)
    assert play(started, x, trader=OfOne, reconcile=True, spot_position="balance").position == 1.0
    assert x.tickers == [BTC]


@pytest.mark.parametrize("value", ["", "account", "Balance", 0, False])
def test_another_word_for_the_spot_position_is_refused(value):
    from lrvx.ccxt import CcxtBroker

    with pytest.raises(ValueError, match="spot_position must be 'balance', 'zero' or None, got "):
        CcxtBroker("binance", spot_position=value)


# A long and a short of one symbol.

def legs(*sizes, sym=PERP, **fields):
    return [{"symbol": sym, "side": side, "contracts": size, "entryPrice": 90.0, **fields}
            for side, size in sizes]


def refused(x, **options):
    """What run() raises."""
    async def script(s):
        await started(s)
        with pytest.raises(RuntimeError) as refusal:
            await s.run
        assert s.broker.runner is None and s.strategy.called == [] and not x.calls
        assert [t for t in asyncio.all_tasks() if t is not asyncio.current_task()] == []
        s.text = str(refusal.value)

    s = play(script, x, reconcile=True, **options)
    assert s.errors == []
    return s.text


@pytest.mark.parametrize("positions", [
    legs(("long", 2.0), ("short", 1.0)), legs(("short", 1.0), ("long", 2.0)),
    legs(("SHORT", 1.0), ("LONG", 2.0)), legs(("long", 0.5), ("short", 1.0), ("long", 1.5)),
    legs((None, 2.0), (None, -1.0)), legs(("long", 2.0), ("short", -1.0))])
def test_a_long_and_a_short_of_one_symbol_are_refused(positions):
    x = Account({}, PERP)
    x.positions = positions
    assert refused(x) == (
        f"binance has both a long position of 2 and a short one of 1 in {PERP}. A strategy has one "
        "position in a symbol, and its orders do not say which of the two they are for. Close one "
        "of them and turn off the hedge mode of the account, or start with run(reconcile=False), "
        "where the position of the strategy is 0 at the start")


@pytest.mark.parametrize("positions, held", [
    (legs(("long", 2.0), ("short", 0.0)), 2.0), (legs(("long", 0.0), ("short", 1.0)), -1.0),
    (legs(("long", 0.0), ("short", 0.0)), 0.0), (legs(("long", 2.0)), 2.0),
    (legs(("long", 2.0)) + legs(("short", None), entryPrice=None), 2.0),
    (legs(("long", 2.0)) + legs(("short", 1.0), sym="ETH/USDT:USDT"), 2.0)])
def test_one_of_them_is_the_position(positions, held, start):
    x = Account({}, PERP)
    x.positions = positions
    read, _, errors, _ = start(x)
    assert read == {PERP: held} and errors == []


def test_two_symbols_may_have_different_sides(start):
    x = Account({}, PERP, "ETH/USDT:USDT")
    x.positions = legs(("long", 2.0)) + legs(("short", 1.0), sym="ETH/USDT:USDT")
    assert start(x)[0] == {PERP: 2.0, "ETH/USDT:USDT": -1.0}


def test_on_start_knows_the_entry_of_the_position_of_the_account():
    entries = []

    class Reader(Trader):
        def on_start(self):
            super().on_start()
            entries.append([self.entry_price(sym) for sym in self.symbols])

    x = Account({"BTC": {"total": 1.0}}, BTC, PERP, "ETH/USDT:USDT")
    x.last, x.positions = 97.5, legs(("short", 2.0))
    play(started, x, trader=Reader, reconcile=True, spot_position="balance")
    assert entries == [[97.5, 90.0, None]]


def test_both_of_a_symbol_that_no_strategy_trades_are_nobodys_business():
    class OfOne(Trader):
        def __init__(self, symbols, **does):
            super().__init__(symbols[:1], **does)

    x = Account({}, BTC, PERP)
    x.positions = legs(("long", 2.0), ("short", 1.0))
    assert play(started, x, trader=OfOne, reconcile=True).strategy.called[0] == "on_start"


def test_without_reconcile_both_may_be_there(start):
    x = Account({}, PERP)
    x.positions = legs(("long", 2.0), ("short", 1.0))
    assert start(x, reconcile=False) == ({PERP: 0.0}, [], [], [])

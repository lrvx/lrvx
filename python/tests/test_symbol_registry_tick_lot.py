"""SymbolRegistry reads back the tick and the lot an entry holds.

add_symbol returned them once, on the Symbol; nothing read the entry again, so
a caller holding a registry (or only an id) could not ask what a symbol's
orders are checked against.
"""
from __future__ import annotations

import math

import pytest

import lrvx


def test_getters_read_what_was_registered():
    reg = lrvx.SymbolRegistry()
    plain = reg.add_symbol("test", "PLAIN")
    ticked = reg.add_symbol("test", "TICKED", tick_size=0.5)
    both = reg.add_symbol("test", "BOTH", tick_size=0.01, lot_size=0.001)

    assert reg.tick_size(plain) == pytest.approx(0.01), "the book's default"
    assert reg.tick_size_declared(plain) is False
    assert reg.lot_size(plain) is None

    assert reg.tick_size(ticked) == pytest.approx(0.5)
    assert reg.tick_size_declared(ticked) is True
    assert reg.lot_size(ticked) is None

    # An explicit 0.01 is declared, though it equals the default.
    assert reg.tick_size(both) == pytest.approx(0.01)
    assert reg.tick_size_declared(both) is True
    assert reg.lot_size(both) == pytest.approx(0.001)

    # A Symbol and its id are the same question.
    assert reg.lot_size(both.id) == reg.lot_size(both)
    assert reg.tick_size(int(ticked)) == reg.tick_size(ticked)


def test_an_unregistered_id_is_refused():
    reg = lrvx.SymbolRegistry()
    reg.add_symbol("test", "BTC", tick_size=0.5)
    for getter in (reg.tick_size, reg.tick_size_declared, reg.lot_size):
        with pytest.raises(ValueError, match="9999"):
            getter(9999)


def test_register_and_find_options():
    reg = lrvx.SymbolRegistry()
    expiry = 1_774_598_400_000_000_123
    spot = reg.add_symbol("deribit", "BTC")
    perp = reg.add_symbol("deribit", "BTC-PERP", instrument_type="future", underlying="BTC")
    put = reg.add_symbol(
        "deribit", "BTC-P", instrument_type="option", underlying="BTC",
        strike=100_000, expiry_ns=expiry, option_type="put",
    )
    call = reg.add_symbol(
        "deribit", "BTC-C", 5, 0.125, instrument_type="option", underlying="BTC",
        strike=100_000, expiry_ns=expiry, option_type="call",
    )

    assert (spot.instrument_type, spot.underlying, spot.strike, spot.expiry_ns, spot.option_type) == (
        "spot", None, None, None, None,
    )
    assert perp.expiry_ns is None
    assert (call.instrument_type, call.underlying, call.strike, call.expiry_ns, call.option_type) == (
        "option", "BTC", 100_000, expiry, "call",
    )
    assert reg.find_symbols() == [spot, perp, call, put]
    found = reg.find_symbols(
        exchange="deribit", underlying="BTC", instrument_type="option", option_type="call",
        strike_min=100_000, strike_max=100_000, expiry_from_ns=expiry, expiry_to_ns=expiry,
    )
    assert found == [call]
    assert found[0].expiry_ns == expiry
    assert found[0].strike == 100_000
    assert found[0].lot_size == 0.125
    assert found[0].tick_size == 5
    assert reg.find_symbols(underlying="btc") == []
    assert reg.find_symbols(expiry_to_ns=expiry - 1) == []
    assert reg.find_symbols(strike_min=99_000, strike_max=100_000) == [call, put]
    assert reg.find_symbols(strike_min=100_001) == []
    assert reg.find_symbols(strike_max=100_001) == [call, put]
    assert reg.add_symbol("deribit", "BTC-C").underlying == "BTC"


@pytest.mark.parametrize(
    ("kwargs", "message"),
    [
        ({"instrument_type": "futures"}, "spot, future, inverse, option"),
        ({"option_type": "CALL"}, "call, put"),
        ({"instrument_type": "option", "expiry_ns": 1, "option_type": "call"}, "strike"),
        ({"instrument_type": "option", "strike": 10, "option_type": "call"}, "expiry_ns"),
        ({"instrument_type": "option", "strike": 10, "expiry_ns": 1}, "option_type"),
        ({"strike": 10}, "strike"),
        ({"instrument_type": "future", "option_type": "put"}, "option_type"),
    ],
)
def test_invalid_contract_fields_leave_registry_unchanged(kwargs, message):
    reg = lrvx.SymbolRegistry()
    with pytest.raises(ValueError, match=message):
        reg.add_symbol("deribit", "BTC", **kwargs)
    assert reg.symbol_count() == 0


@pytest.mark.parametrize("strike", [1e12, -1e12, 2**63 / 10**8, -(2**63 / 10**8)])
def test_option_strike_outside_price_range_is_refused(strike):
    reg = lrvx.SymbolRegistry()
    with pytest.raises(ValueError, match="strike.*Price range"):
        reg.add_symbol(
            "deribit", "BTC-C", instrument_type="option", strike=strike,
            expiry_ns=1, option_type="call",
        )
    assert reg.symbol_count() == 0


@pytest.mark.parametrize("sign", [1, -1])
def test_option_strike_just_inside_price_range_is_accepted(sign):
    strike = math.nextafter(sign * (2**63 / 10**8), 0)
    symbol = lrvx.SymbolRegistry().add_symbol(
        "deribit", "BTC-C", instrument_type="option", strike=strike,
        expiry_ns=1, option_type="call",
    )
    assert symbol.strike == strike


@pytest.mark.parametrize(
    ("kwargs", "message"),
    [
        ({"instrument_type": "futures"}, "spot, future, inverse, option"),
        ({"option_type": "CALL"}, "call, put"),
    ],
)
def test_find_symbols_rejects_unknown_types(kwargs, message):
    with pytest.raises(ValueError, match=message):
        lrvx.SymbolRegistry().find_symbols(**kwargs)

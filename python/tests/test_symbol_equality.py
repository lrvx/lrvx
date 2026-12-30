"""python/tests/test_symbol_equality.py

A Symbol compared with the number that events carry, with other objects and
with numpy arrays (#1119).
"""

import numpy as np
import pytest

import lrvx


@pytest.fixture
def symbols():
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", 0.01)
    eth = registry.add_symbol("binance", "ETHUSDT", 0.01)
    return registry, btc, eth


def test_a_strategy_can_compare_the_symbol_of_an_event(symbols):
    registry, btc, eth = symbols

    class BuyBtc(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            if trade.symbol == btc:
                self.market_buy(1.0, symbol=btc)

    orders = []
    runner = lrvx.Runner(registry, on_signal=lambda s: orders.append(s.symbol))
    runner.add_strategy(BuyBtc([btc, eth]))
    runner.start()
    runner.on_trade(eth, 100.0, 1.0, True, 1)
    runner.on_trade(btc, 100.0, 1.0, True, 2)
    runner.stop()
    assert orders == [int(btc)]


def test_equals_a_symbol_with_the_same_id(symbols):
    _, btc, eth = symbols
    other = lrvx.SymbolRegistry().add_symbol("bybit", "SOLUSDT")
    assert other.id == btc.id
    assert btc == other
    assert btc != eth


@pytest.mark.parametrize("number", [int, np.int64, np.uint32, np.int8])
def test_equals_an_integer_with_the_same_value(symbols, number):
    _, btc, eth = symbols
    same, different = number(btc.id), number(eth.id)
    assert btc == same and same == btc
    assert not btc != same and not same != btc
    assert btc != different and different != btc
    assert not btc == different and not different == btc
    assert btc in [different, same]


@pytest.mark.parametrize("value", [-1, 2**32 + 1, 2**64 + 1, -(2**80)])
def test_an_integer_that_is_no_id_is_not_equal(symbols, value):
    _, btc, _ = symbols
    assert not btc == value and not value == btc
    assert btc != value and value != btc


@pytest.mark.parametrize("other", [None, "BTCUSDT", "binance:BTCUSDT", 1.5, (1,), object()])
def test_other_objects_are_not_equal(symbols, other):
    _, btc, _ = symbols
    assert btc.__eq__(other) is NotImplemented
    assert not btc == other and not other == btc
    assert btc != other and other != btc


def test_a_numpy_array_is_compared_by_element(symbols):
    _, btc, eth = symbols
    ids = np.array([btc.id, eth.id, btc.id])
    for result in (ids == btc, btc == ids):
        assert result.dtype == bool
        assert result.tolist() == [True, False, True]
    for result in (ids != btc, btc != ids):
        assert result.tolist() == [False, True, False]
    assert (np.array([btc.id]) == btc).tolist() == [True]
    assert (btc == np.array([], dtype=np.int64)).tolist() == []


def test_hash_is_the_one_of_the_id():
    registry = lrvx.SymbolRegistry()
    for i in range(300):
        symbol = registry.add_symbol("x", f"S{i}")
        assert hash(symbol) == hash(int(symbol))


def test_a_dictionary_takes_a_symbol_or_its_id(symbols):
    _, btc, eth = symbols
    by_id = {btc.id: "btc", eth.id: "eth"}
    assert by_id[btc] == "btc" and by_id[eth] == "eth"
    by_symbol = {btc: "btc", eth: "eth"}
    assert by_symbol[btc.id] == "btc" and by_symbol[np.int64(eth.id)] == "eth"
    assert len({btc, btc.id, eth}) == 2

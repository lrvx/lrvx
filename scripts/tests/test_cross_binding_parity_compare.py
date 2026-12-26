"""The parity check compares values, not only the numbers of rows.

`scripts/cross_binding_parity.py` once collected the first price from Node and
never compared it, so a binding returning doubled prices passed. These tests
hand its comparison function two data sets that differ and require a failure
naming the place and both values. No built binding is needed.
"""
from __future__ import annotations

import copy
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from cross_binding_parity import differences

TRADES = [
    {"exchangeTsNs": 1, "symbolId": 1, "price": 100.0, "qty": 1.0, "side": "buy"},
    {"exchangeTsNs": 2, "symbolId": 1, "price": 101.0, "qty": 2.0, "side": "sell"},
]


def _diff(js: list) -> list:
    return list(differences("trades", TRADES, js))


def _changed(row: int, field: str, value) -> list:
    js = copy.deepcopy(TRADES)
    js[row][field] = value
    return js


def test_equal_data_passes():
    assert _diff(copy.deepcopy(TRADES)) == []


def test_one_different_price_fails():
    assert _diff(_changed(1, "price", 202.0)) == ["trades[1].price: py=101.0  js=202.0"]


def test_one_different_side_fails():
    assert _diff(_changed(0, "side", "sell")) == ["trades[0].side: py='buy'  js='sell'"]


def test_one_missing_row_fails():
    found = _diff(copy.deepcopy(TRADES[:1]))
    assert len(found) == 1
    assert found[0].startswith("trades[1]: py={")
    assert found[0].endswith("js='<missing>'")


def test_different_book_level_fails():
    py = [{"bids": [{"price": 99.0, "qty": 1.0}], "asks": []}]
    js = [{"bids": [{"price": 99.0, "qty": 3.0}], "asks": []}]
    assert list(differences("book", py, js)) == ["book[0].bids[0].qty: py=1.0  js=3.0"]

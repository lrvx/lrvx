"""docs/how-to/ccxt-stops.md says what the broker does: each exchange of its
tables takes there what _ccxt_triggers takes, and no exchange is left out."""
import re
from pathlib import Path

import pytest

from lrvx import _ccxt_triggers as triggers

GUIDE = Path(__file__).resolve().parents[2] / "docs" / "how-to" / "ccxt-stops.md"
pytestmark = pytest.mark.skipif(not GUIDE.exists(), reason="the guide is not here")

STOPS = {"stop_market buy", "stop_market sell", "stop_limit buy", "stop_limit sell"}
ALL = STOPS | {name.replace("stop", "take_profit") for name in STOPS}
TAKES = {
    "all": ALL, "stops": STOPS, "no": set(), "limit": {name for name in ALL if "limit" in name},
    "all but a market buy": ALL - {"stop_market buy", "take_profit_market buy"},
    "stops but a market buy": STOPS - {"stop_market buy"},
    "`stop_limit`": {"stop_limit buy", "stop_limit sell"},
    "`stop_market`": {"stop_market buy", "stop_market sell"},
}
NEWEST = (99, 0, 0)


def order_of(name):
    kind, side = name.split()
    return triggers.Trigger(side, kind.startswith("take"), 100.0,
                            99.0 if kind.endswith("limit") else None)


def market_of(exchange, spot, version=NEWEST):
    return triggers.Market(exchange, "BTC/USDT", spot=spot, ccxt_version=version)


def accepted(ask):
    names = set()
    for name in ALL:
        try:
            ask(order_of(name))
        except triggers.TriggerRefused:
            continue
        names.add(name)
    return names


def placed(market):
    return accepted(lambda order: triggers.placement(market, order, {"stopPrice": 100.0}))


def modified(market):
    return accepted(lambda order: triggers.edit(market, order, {"stopPrice": 100.0}, {}))


def rows():
    """(exchange, its row) of the tables of what each exchange takes."""
    for line in GUIDE.read_text().splitlines():
        cells = [cell.strip() for cell in line.strip("|").split("|")]
        if len(cells) == 5 and cells[0].startswith("`"):
            for exchange in re.findall(r"`(\w+)`", cells[0]):
                yield exchange, cells


def version_in(notes, before):
    found = re.search(before + r"ccxt ([\d.]+)", notes)
    return tuple(map(int, found[1].split("."))) if found else triggers.OLDEST_CCXT


def section(title):
    return GUIDE.read_text().split(f"\n## {title}\n")[1].split("\n## ")[0]


def test_each_exchange_takes_what_the_guide_says():
    wrong = []
    for exchange, (_, spot, contracts, modify, notes) in rows():
        for is_spot, cell in ((True, spot), (False, contracts)):
            if cell == "-":
                continue
            market = market_of(exchange, is_spot)
            takes = placed(market)
            where = f"{exchange}, {'spot' if is_spot else 'contracts'}"
            if takes != TAKES[cell]:
                wrong.append(f"{where}: {cell}, but it takes {sorted(takes)}")
            if not takes:
                continue
            may = modify.startswith("yes") or modify == ("on spot" if is_spot else "on contracts")
            expected = takes if may else set()
            if exchange == "whitebit" and not is_spot:
                expected = {"stop_market sell"}
            if modified(market) & takes != expected:
                wrong.append(f"{where}: modify {modify!r}, but {sorted(modified(market))}")
            since = version_in(notes, r"^(?:[^;]*; )?")
            older = since[:2] + (since[2] - 1,)
            if not placed(market_of(exchange, is_spot, since)) or placed(
                    market_of(exchange, is_spot, older)):
                wrong.append(f"{where}: not since ccxt {since}")
            edits = max(since, version_in(notes, "to modify "))
            if expected and not modified(market_of(exchange, is_spot, edits)):
                wrong.append(f"{where}: no modify with ccxt {edits}")
            if expected and edits > since and modified(market_of(exchange, is_spot, since)):
                wrong.append(f"{where}: a modify with ccxt {since} already")
            compared = "last price" in notes and not notes.split(";")[0].endswith(
                "on contracts" if is_spot else "on spot")
            order = order_of(sorted(takes)[0])
            if triggers.placement(market, order, {"stopPrice": 100.0}).compare != compared:
                wrong.append(f"{where}: the last price is {'not ' * compared}asked for")
            if "stop_market sell" in takes:
                price = triggers.placement(
                    market, order_of("stop_market sell"), {"stopPrice": 100.0}).price
                if (price == 95.0) != ("5 % limit" in notes):
                    wrong.append(f"{where}: a market order has the price {price}")
    assert not wrong, "\n".join(wrong)


def test_no_exchange_is_left_out():
    named = {exchange for exchange, _ in rows()}
    refused = set(re.findall(r"`(\w+)`", section("Why an order is refused")))
    known = {*triggers._SPOT, *triggers._CONTRACTS}
    assert not known - named - refused
    assert not {name for name in known - named
                if placed(market_of(name, True)) or placed(market_of(name, False))}


def test_the_guide_names_the_trailing_stops_that_can_be_sent():
    said = {}
    for line in section("Trailing stops").splitlines():
        cells = [cell.strip() for cell in line.strip("|").split("|")]
        if len(cells) != 3 or "`" not in cells[0]:
            continue
        for part in re.finditer(r"(contracts of )?((?:`\w+`(?:, )?)+)", cells[0]):
            for exchange in re.findall(r"`(\w+)`", part[2]):
                said[exchange] = (bool(part[1]), cells[1], cells[2])
    assert set(said) == {*triggers._TRAILING_SPOT, *triggers._TRAILING_CONTRACTS}
    for exchange, (only_contracts, *cells) in said.items():
        spot = triggers._TRAILING_SPOT.get(exchange)
        known = triggers._TRAILING_CONTRACTS.get(exchange, spot)
        assert only_contracts == (spot is None), exchange
        for name, cell in zip(("trailingPercent", "trailingAmount"), cells):
            since = known.get(name)
            version = re.search(r"ccxt ([\d.]+)", cell)
            assert (since is None) == (cell == "no"), (exchange, name)
            if since is not None:
                assert since == (tuple(map(int, version[1].split("."))) if version
                                 else triggers.OLDEST_CCXT), (exchange, name)


def test_the_guide_says_whose_params_are_checked_and_which_make_an_order():
    said = section("Send it your own way")
    checked = [line for line in re.split(r"\n(?=- )|\n\n", said) if line.startswith("- ")]
    assert {name for line in checked for name in re.findall(r"`(\w+)`", line)} == set(
        triggers._MISREADINGS)
    kinds = {"stop_market": "STOP_MARKET", "stop_limit": "STOP_LIMIT",
             "take_profit_market": "TP_MARKET", "take_profit_limit": "TP_LIMIT"}
    fields = {}
    for line in said.splitlines():
        # What stands in brackets there is a value.
        cells = [re.findall(r"`(\w+)`", cell)
                 for cell in re.sub(r"\(.*?\)", "", line).strip("|").split("|")]
        if len(cells) == 3 and cells[1] and set(cells[1]) <= set(kinds):
            fields.update({(cells[0][0], kinds[kind]): set(cells[2]) for kind in cells[1]})
    assert fields == {
        (exchange, kind): set(re.findall(r"\b[a-z]\w+", words)) - {"next", "to", "and"}
        for (exchange, _, kind), words in triggers._OWN_WORDS.items()}

"""explain_event — describe the fields of the objects a Python strategy gets.

The fields and their types come from the bundled ``symbols.json``. This file
adds the units and the descriptions.

An event dict is matched by its field names, so the answer is a guess. It
names the other classes that fit and the fields that the class does not have.
"""
from __future__ import annotations

from typing import Optional

from . import _data


_STAGE = "; 0 if the order has not reached it."

# Field: (name, units, description). test_tools.py checks the names against
# symbols.json.
_DESCRIPTIONS: dict[str, list[tuple[str, str, str]]] = {
    "TradeData": [
        ("symbol", "id", "Symbol ID assigned by the registry."),
        ("symbol_name", "text", "Name the symbol was registered under."),
        ("price", "price", "Trade price."),
        ("quantity", "qty", "Trade quantity."),
        ("is_buy", "bool", "True when the aggressor bought."),
        ("side", '"buy", "sell"', "Aggressor side, the same as `is_buy`."),
        ("exchange_ts_ns", "ns since epoch", "Exchange-reported timestamp."),
        ("timestamp_ns", "ns since epoch", "The same as `exchange_ts_ns`."),
    ],
    "BarData": [
        ("symbol", "id", "Symbol ID."),
        ("symbol_name", "text", "Name the symbol was registered under."),
        ("bar_type", "enum", "0=Time, 1=Tick, 2=Volume, 3=Renko, 4=Range, 5=HeikinAshi, 6=BpsRange."),
        ("bar_type_param", "—", "Interval in ns for Time, tick count for Tick, the threshold as a raw value (threshold * 1e8) for Volume, Renko and Range."),
        ("open", "price", "Open price."),
        ("high", "price", "High."),
        ("low", "price", "Low."),
        ("close", "price", "Close."),
        ("volume", "volume", "Total volume in the bar."),
        ("buy_volume", "volume", "Buy-aggressor volume."),
        ("start_time_ns", "ns since epoch", "Bar open time."),
        ("end_time_ns", "ns since epoch", "Bar close time."),
        ("close_reason", "enum", "0=Threshold, 1=Gap (the bar took the remainder of a jump over many Renko bricks), 2=Forced, 3=Warmup."),
    ],
    "SymbolContext": [
        ("symbol_id", "id", "Symbol ID."),
        ("symbol", "text", "Name the symbol was registered under."),
        ("position", "qty", "Net position; negative when short."),
        ("entry_price", "price", "Quantity-weighted average entry of the open position; None when flat."),
        ("bars_in_position", "count", "Bar callbacks received while holding the position; 0 when flat."),
        ("unrealized_pnl", "money", "P&L of the open position."),
        ("last_trade_price", "price", "Last trade price seen."),
        ("best_bid", "price", "Best bid; None if no bids."),
        ("best_ask", "price", "Best ask; None if no asks."),
        ("mid_price", "price", "(bid + ask) / 2; None if either side is empty."),
        ("last_update_ns", "ns since epoch", "Last trade, depth frame or bar."),
        ("last_touch_ns", "ns since epoch", "Last update of the best bid or ask."),
    ],
    "Signal": [
        ("order_id", "id", "Order ID the strategy got when it sent the signal."),
        ("symbol", "id", "Symbol ID."),
        ("side", '"buy", "sell"', "Order side."),
        ("order_type", "text", "market, limit, stop_market, stop_limit, tp_market, tp_limit, trailing_stop, cancel, cancel_all, modify, iceberg, oco, provide_liquidity, withdraw_liquidity."),
        ("price", "price", "Limit price; 0 for market."),
        ("quantity", "qty", "Order size."),
        ("trigger_price", "price", "Stop / TP trigger; 0 for unconditional."),
        ("trailing_offset", "price", "Trailing-stop absolute offset."),
        ("trailing_bps", "bps", "Trailing-stop callback rate in basis points."),
        ("new_price", "price", "Modify: updated price."),
        ("new_quantity", "qty", "Modify: updated quantity."),
        ("range_lower", "price", "Provide / withdraw liquidity: lower bound of the price range."),
        ("range_upper", "price", "Provide / withdraw liquidity: upper bound of the price range."),
        ("liquidity", "—", "Provide / withdraw liquidity: size of the position."),
    ],
    "OrderEventData": [
        ("order_id", "id", "Order the event is about."),
        ("symbol_id", "id", "Symbol ID."),
        ("side", '"buy", "sell"', "Order side."),
        ("order_type", "text", "limit, market, stop_market, stop_limit, tp_market, tp_limit, trailing_stop, iceberg."),
        ("status", "text", "NEW, SUBMITTED, ACCEPTED, PARTIALLY_FILLED, FILLED, PENDING_CANCEL, CANCELED, EXPIRED, REJECTED, REPLACED, PENDING_TRIGGER, TRIGGERED, TRAILING_UPDATED, QUEUE_POSITION_UPDATED, MARKET_POSITION_CHANGED, REPLACE_SUBMITTED, REPLACE_ACCEPTED, REPLACE_REJECTED, REJECTED_RATE_LIMIT, PENDING_ONCHAIN, REVERTED, REPLACED_GAS."),
        ("fill_qty", "qty", "Quantity of this fill."),
        ("fill_price", "price", "Price of this fill."),
        ("exchange_ts_ns", "ns since epoch", "Exchange-reported timestamp."),
        ("reject_reason", "text", "Why the order was rejected; empty otherwise."),
        ("is_maker", "bool", "True when the fill was a maker fill."),
        ("fill_role", '"maker", "taker", ""', "Role in this fill; empty when the event is not a fill."),
        ("queue_ahead", "qty", "Quantity ahead of the order at its level. Backtest only."),
        ("queue_total", "qty", "Total quantity at the order's level. Backtest only."),
        ("market_position", "text", "Place of a resting order: best, behind_best, mid_spread, level_empty, crossed; empty when unknown. Backtest only."),
        ("distance_to_best_ticks", "raw price units", "Distance from the best price on the order's side; positive is behind it. Backtest only."),
        ("submitted_at_ns", "ns since epoch", "When the order was submitted" + _STAGE),
        ("accepted_at_ns", "ns since epoch", "When it was accepted" + _STAGE),
        ("first_fill_at_ns", "ns since epoch", "First fill" + _STAGE),
        ("last_fill_at_ns", "ns since epoch", "Last fill" + _STAGE),
        ("canceled_at_ns", "ns since epoch", "When it was canceled" + _STAGE),
        ("rejected_at_ns", "ns since epoch", "When it was rejected" + _STAGE),
        ("triggered_at_ns", "ns since epoch", "When its trigger price was hit" + _STAGE),
        ("expired_at_ns", "ns since epoch", "When it expired" + _STAGE),
    ],
}


def _class_fields() -> dict[str, dict[str, str]]:
    """The fields of each described class: name -> type."""
    fields: dict[str, dict[str, str]] = {}
    for symbol in (_data.load_symbols() or {}).get("python", []):
        if symbol["kind"] == "property" and symbol["parent"] in _DESCRIPTIONS:
            fields.setdefault(symbol["parent"], {})[symbol["name"]] = symbol.get("type", "")
    return fields


def _match_event_shape(event: dict, classes: dict) -> list[tuple[str, list[str], int]]:
    """The classes that share a field with the event: (name, keys it does not
    have, number of its fields that the event does not have), best first."""
    found = []
    for name, fields in classes.items():
        unknown = [key for key in event if key not in fields]
        if len(unknown) < len(event):
            found.append((name, unknown, len(fields) - (len(event) - len(unknown))))
    return sorted(found, key=lambda match: (len(match[1]), match[2]))


def _describe(name: str, classes: dict) -> list[str]:
    lines = [
        f"# {name}",
        "",
        "| Field | Type | Units | Description |",
        "|---|---|---|---|",
    ]
    for field, units, text in _DESCRIPTIONS[name]:
        lines.append(f"| `{field}` | `{classes[name].get(field, '')}` | {units} | {text} |")
    return lines


def _explain_dict(event: dict, classes: dict) -> str:
    matches = _match_event_shape(event, classes)
    if not matches:
        return ("Could not match event shape against any known class. "
                f"Got keys: {sorted(map(str, event))}. Known classes: "
                + ", ".join(sorted(_DESCRIPTIONS)))

    name, unknown, missing = matches[0]
    # As close as the first one, so there is no reason to prefer either.
    equal = [m[0] for m in matches[1:] if (len(m[1]), m[2]) == (len(unknown), missing)]
    others = [m[0] for m in matches[1:] if len(m[1]) == len(unknown) and m[0] not in equal]

    lines = _describe(name, classes)
    lines += ["", f"{name} is a guess from the names of the fields."]
    if unknown:
        lines.append("It does not have these fields of the event: "
                     + ", ".join(f"`{key}`" for key in unknown) + ".")
    if equal:
        lines.append("These classes fit equally well: " + ", ".join(equal) + ".")
    if others:
        lines.append("These classes fit too, but have more fields that the event lacks: "
                     + ", ".join(others) + ".")
    return "\n".join(lines)


def explain_event(type_name: Optional[str] = None,
                  event: Optional[dict] = None) -> str:
    if type_name is None and event is None:
        return ("Pass either `type_name` (e.g. 'TradeData') or an "
                "`event` dict to introspect.")

    classes = _class_fields()
    if not classes:
        return ("explain_event: bundled symbols.json missing. "
                "Reinstall lrvx-mcp.")

    if type_name is None:
        return _explain_dict(event or {}, classes)

    if type_name not in classes:
        return (f"Unknown class {type_name!r}. Known: "
                + ", ".join(sorted(_DESCRIPTIONS)))

    return "\n".join(_describe(type_name, classes))

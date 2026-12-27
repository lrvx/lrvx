"""explain_event — describe lrvx event struct fields.

The fields and their types come from the bundled C-API snapshot
(`data/ir.snapshot.json`). This file adds the units, the descriptions and
the names that Python and Node use for the same fields.

An event dict is matched by its field names, so the answer is a guess. It
names the other structs that fit and the fields that the struct does not have.
"""
from __future__ import annotations

import re
from typing import Optional

from . import _data


# Field: (name, units, description). test_tools.py checks the names against
# the snapshot.
_DESCRIPTIONS: dict[str, list[tuple[str, str, str]]] = {
    "LrvxTradeData": [
        ("symbol", "id", "Symbol ID assigned by the registry."),
        ("price_raw", "price * 1e8", "Trade price as fixed-point int64."),
        ("quantity_raw", "qty * 1e8", "Trade quantity as fixed-point int64."),
        ("is_buy", "0=sell, 1=buy", "Aggressor side."),
        ("exchange_ts_ns", "ns since epoch", "Exchange-reported timestamp."),
    ],
    "LrvxBookData": [
        ("symbol", "id", "Symbol ID."),
        ("exchange_ts_ns", "ns since epoch", "Snapshot timestamp."),
        ("snapshot", "struct", "BBO snapshot — see LrvxBookSnapshot."),
    ],
    "LrvxBookSnapshot": [
        ("bid_price_raw", "price * 1e8", "Best bid; 0 if no bids."),
        ("bid_qty_raw", "qty * 1e8", "Best-bid size."),
        ("ask_price_raw", "price * 1e8", "Best ask; 0 if no asks."),
        ("ask_qty_raw", "qty * 1e8", "Best-ask size."),
        ("mid_raw", "price * 1e8", "(bid+ask)/2; 0 if either side empty."),
        ("spread_raw", "price * 1e8", "ask - bid; 0 if either side empty."),
        ("has_bid", "0/1", "1 when the bid side has a best level."),
        ("has_ask", "0/1", "1 when the ask side has a best level."),
    ],
    "LrvxBarData": [
        ("symbol", "id", "Symbol ID."),
        ("bar_type", "enum", "0=Time, 1=Tick, 2=Volume, 3=Renko, 4=Range, 5=HeikinAshi, 6=BpsRange."),
        ("close_reason", "enum", "0=Threshold, 1=Gap, 2=Forced, 3=Warmup (Gap marks the bar absorbing the remainder of a Renko jump past kMaxGapBricks; Warmup is set by the caller before BarMatrix::warmup(), never by the engine)."),
        ("bar_type_param", "—", "Interval ns for Time, tick count for Tick, the threshold as a raw value (threshold * 1e8) for Volume, Renko and Range."),
        ("open_raw", "price * 1e8", "Open price."),
        ("high_raw", "price * 1e8", "High."),
        ("low_raw", "price * 1e8", "Low."),
        ("close_raw", "price * 1e8", "Close."),
        ("volume_raw", "vol * 1e8", "Total volume in the bar."),
        ("buy_volume_raw", "vol * 1e8", "Buy-aggressor volume."),
        ("trade_count_raw", "count * 1e8", "Trade count, scaled."),
        ("start_time_ns", "ns since epoch", "Bar open time."),
        ("end_time_ns", "ns since epoch", "Bar close time."),
    ],
    "LrvxSymbolContext": [
        ("symbol_id", "id", "Symbol ID."),
        ("has_avg_entry_price", "0/1", "0 when there is no cost basis; avg_entry_price_raw then means nothing."),
        ("position_raw", "qty * 1e8", "Net position; signed."),
        ("avg_entry_price_raw", "price * 1e8", "VWAP of current position; 0 if flat."),
        ("last_trade_price_raw", "price * 1e8", "Last trade price seen."),
        ("last_update_ns", "ns since epoch", "Last trade, depth frame or bar."),
        ("book", "struct", "Best bid and ask — see LrvxBookSnapshot."),
        ("last_touch_ns", "ns since epoch", "Last update of the best bid or ask."),
    ],
    "LrvxSignal": [
        ("order_id", "id", "Strategy-emitted order ID."),
        ("symbol", "id", "Symbol ID."),
        ("side", "0=buy, 1=sell", "Order side."),
        ("order_type", "enum", "0=market, 1=limit, 2=stop_market, 3=stop_limit, 4=tp_market, 5=tp_limit, 6=trailing_stop, 7=cancel, 8=cancel_all, 9=modify, 10=iceberg, 11=oco, 12=provide_liquidity, 13=withdraw_liquidity."),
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
    "LrvxOrderEventData": [
        ("order_id", "id", "Order the event is about."),
        ("symbol_id", "id", "Symbol ID."),
        ("side", "0=buy, 1=sell", "Order side."),
        ("order_type", "enum", "0=limit, 1=market, 2=stop_market, 3=stop_limit, 4=tp_market, 5=tp_limit, 6=trailing_stop, 7=iceberg. Not the numbers of LrvxSignal."),
        ("status", "enum", "0=new, 1=submitted, 2=accepted, 3=partially_filled, 4=filled, 5=pending_cancel, 6=canceled, 7=expired, 8=rejected, 9=replaced, 10=pending_trigger, 11=triggered, 12=trailing_updated, 13=queue_position_updated, 14=market_position_changed, 15=replace_submitted, 16=replace_accepted, 17=replace_rejected, 18=rejected_rate_limit, 19=pending_onchain, 20=reverted, 21=replaced_gas."),
        ("fill_qty_raw", "qty * 1e8", "Quantity of this fill."),
        ("fill_price_raw", "price * 1e8", "Price of this fill."),
        ("exchange_ts_ns", "ns since epoch", "Exchange-reported timestamp."),
        ("reject_reason", "text", "Why the order was rejected."),
        ("queue_ahead_raw", "qty * 1e8", "Quantity ahead of the order at its level."),
        ("queue_total_raw", "qty * 1e8", "Total quantity at the order's level."),
        ("submitted_at_ns", "ns since epoch", "When the order was submitted; 0 if not reached."),
        ("accepted_at_ns", "ns since epoch", "When it was accepted; 0 if not reached."),
        ("first_fill_at_ns", "ns since epoch", "First fill; 0 if not reached."),
        ("last_fill_at_ns", "ns since epoch", "Last fill; 0 if not reached."),
        ("canceled_at_ns", "ns since epoch", "When it was canceled; 0 if not reached."),
        ("rejected_at_ns", "ns since epoch", "When it was rejected; 0 if not reached."),
        ("triggered_at_ns", "ns since epoch", "When its trigger price was hit; 0 if not reached."),
        ("expired_at_ns", "ns since epoch", "When it expired; 0 if not reached."),
        ("is_maker", "0/1", "1 when the fill was a maker fill."),
        ("market_position", "enum", "Place of a resting order: 0=unknown, 1=best, 2=behind_best, 3=mid_spread, 4=level_empty, 5=crossed. Backtest only."),
        ("distance_to_best_ticks", "raw price units", "Distance from the best price on the order's side; positive is behind it. Backtest only."),
    ],
}

# Names in the Python and Node events that the rules in `_field_of` do not
# give. None: the binding computes the value, no C field holds it.
_BINDING_NAMES: dict[str, dict[str, Optional[str]]] = {
    "LrvxTradeData": {
        "symbol_name": "symbol", "qty": "quantity_raw", "side": "is_buy",
        "timestamp_ns": "exchange_ts_ns",
    },
    "LrvxBookData": {
        "bid_price": "snapshot", "bid_qty": "snapshot", "ask_price": "snapshot",
        "ask_qty": "snapshot", "best_bid": "snapshot", "best_ask": "snapshot",
        "mid_price": "snapshot",
    },
    "LrvxBookSnapshot": {
        "best_bid": "bid_price_raw", "best_ask": "ask_price_raw", "mid_price": "mid_raw",
    },
    "LrvxBarData": {
        "symbol_name": "symbol", "start_ns": "start_time_ns", "end_ns": "end_time_ns",
    },
    "LrvxSymbolContext": {
        "entry_price": "avg_entry_price_raw", "best_bid": "book", "best_ask": "book",
        "mid_price": "book", "unrealized_pnl": None, "bars_in_position": None,
    },
    "LrvxOrderEventData": {"fill_role": "is_maker"},
}


def _struct_fields() -> dict[str, list[tuple[str, str]]]:
    """(name, type) of the fields of each struct in the snapshot, without padding."""
    ir = _data.load_ir_snapshot() or {}
    return {
        struct["name"]: [(f["name"], f["type"]) for f in struct["fields"]
                         if not f["name"].startswith("_pad")]
        for struct in ir.get("structs", [])
    }


def _field_of(struct: str, names: set[str], key: str) -> tuple[bool, Optional[str]]:
    """Whether `key` belongs to the struct, and the C field it stands for."""
    snake = re.sub(r"(?<=[a-z0-9])([A-Z])", r"_\1", key).lower()
    # A symbol id is `symbol` in some structs and `symbol_id` in others.
    other_id = {"symbol": "symbol_id", "symbol_id": "symbol"}.get(snake, snake)
    for name in (snake, snake + "_raw", other_id):
        if name in names:
            return True, name
    extra = _BINDING_NAMES.get(struct, {})
    return snake in extra, extra.get(snake)


def _match_event_shape(event: dict, structs: dict) -> list[tuple[str, list[str], int]]:
    """The structs that share a field with the event: (name, keys it does not
    have, number of its fields that the event does not have), best first."""
    found = []
    for struct in _DESCRIPTIONS:
        names = {name for name, _ in structs.get(struct, [])}
        known = {key: _field_of(struct, names, key) for key in event}
        unknown = [key for key, (belongs, _) in known.items() if not belongs]
        if len(unknown) < len(event):
            used = {field for _, field in known.values() if field}
            found.append((struct, unknown, len(names - used)))
    return sorted(found, key=lambda match: (len(match[1]), match[2]))


def _describe(struct: str, structs: dict) -> list[str]:
    texts = {name: (units, desc) for name, units, desc in _DESCRIPTIONS.get(struct, [])}
    lines = [
        f"# {struct}",
        "",
        "| Field | Type | Units | Description |",
        "|---|---|---|---|",
    ]
    for name, ty in structs[struct]:
        units, desc = texts.get(name, ("—", "—"))
        lines.append(f"| `{name}` | `{ty}` | {units} | {desc} |")
    return lines


def _explain_dict(event: dict, structs: dict) -> str:
    matches = _match_event_shape(event, structs)
    if not matches:
        return ("Could not match event shape against any known struct. "
                f"Got keys: {sorted(map(str, event))}. Known structs: "
                + ", ".join(sorted(_DESCRIPTIONS)))

    struct, unknown, missing = matches[0]
    # As close as the first one, so there is no reason to prefer either.
    equal = [m[0] for m in matches[1:] if (len(m[1]), m[2]) == (len(unknown), missing)]
    others = [m[0] for m in matches[1:] if len(m[1]) == len(unknown) and m[0] not in equal]

    lines = _describe(struct, structs)
    lines += ["", f"{struct} is a guess from the names of the fields."]
    if unknown:
        lines.append("It does not have these fields of the event: "
                     + ", ".join(f"`{key}`" for key in unknown) + ".")
    if equal:
        lines.append("These structs fit equally well: " + ", ".join(equal) + ".")
    if others:
        lines.append("These structs fit too, but have more fields that the event lacks: "
                     + ", ".join(others) + ".")

    types = dict(structs[struct])
    names = set(types)
    renamed = []
    for key in event:
        belongs, field = _field_of(struct, names, key)
        if belongs and field is None:
            renamed.append(f"`{key}` is computed by the binding")
        elif belongs and field != key:
            verb = "is in" if types[field] in structs else "is"
            renamed.append(f"`{key}` {verb} `{field}`")
    if renamed:
        lines.append("Python and Node use other names, and their prices and quantities "
                     "are not scaled by 1e8: " + ", ".join(renamed) + ".")
    return "\n".join(lines)


def explain_event(type_name: Optional[str] = None,
                  event: Optional[dict] = None) -> str:
    if type_name is None and event is None:
        return ("Pass either `type_name` (e.g. 'LrvxTradeData') or an "
                "`event` dict to introspect.")

    structs = _struct_fields()
    if not structs:
        return ("explain_event: bundled IR data missing. "
                "Reinstall lrvx-mcp; the wheel ships the snapshot.")

    if type_name is None:
        return _explain_dict(event or {}, structs)

    if type_name not in structs:
        return (f"Unknown struct {type_name!r}. Known: "
                + ", ".join(sorted(_DESCRIPTIONS)))

    return "\n".join(_describe(type_name, structs))

"""One FundingSchedule.tick() call settles every payment due since the last one."""
from __future__ import annotations

import lrvx

T1 = 1_700_000_000_123_456_789
T2 = 1_700_000_028_800_000_001

# (timestamp_ns, symbol, rate); symbol 0 applies to every symbol.
TAPE = [(T1, 1, 0.0001), (T1, 2, -0.0002), (T2, 0, 0.0003)]


def test_tick_returns_the_four_payments():
    entries = []
    for ts, symbol, rate in TAPE:
        e = lrvx.FundingTapeEntry()
        e.timestamp_ns = ts
        e.symbol = symbol
        e.rate = rate
        entries.append(e)
    schedule = lrvx.FundingSchedule.tape_by_symbol(entries)

    events = schedule.tick(T2, [1, 2], [2.0, -3.0], [50000.0, 2000.0])

    got = [(e.timestamp_ns, e.symbol, e.rate, e.mark_price, e.position_signed, e.amount)
           for e in events]
    assert got == [
        (T1, 1, 0.0001, 50000.0, 2.0, -2.0 * 50000.0 * 0.0001),
        (T1, 2, -0.0002, 2000.0, -3.0, 3.0 * 2000.0 * -0.0002),
        (T2, 1, 0.0003, 50000.0, 2.0, -2.0 * 50000.0 * 0.0003),
        (T2, 2, 0.0003, 2000.0, -3.0, 3.0 * 2000.0 * 0.0003),
    ]

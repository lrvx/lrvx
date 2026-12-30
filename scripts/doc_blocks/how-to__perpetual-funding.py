import collections

HOUR = 60 * MINUTE

pathlib.Path("funding.csv").write_text(
    "timestamp_ns,symbol,funding_rate\n"
    "1700000000000000000,1,0.0001\n"
    "1700000000000000000,2,-0.0002\n"
    "1700028800000000000,1,0.0003\n")
now_ns = 1700028800000000000
pos1, mark1 = 1.0, 50_000.0
pos2, mark2 = -2.0, 3_000.0

Event = collections.namedtuple("Event", "timestamp_ns symbol mark_price")
symbols = [1, 2]
market_data = [Event(T0 + i * HOUR, symbol, 50_000.0) for i in range(48) for symbol in symbols]
equity, ledger = 0.0, []


def current_position(symbol):
    return 1.0


def tape_is_paid():
    paid = {(p.timestamp_ns, p.symbol): round(p.amount, 6) for p in payments}
    assert paid[now_ns, 1] == -15.0 and paid[now_ns, 2] == 0.3, paid


def every_symbol_is_settled():
    paid = collections.Counter(p.symbol for p in ledger)
    assert paid[1] == paid[2] >= 5 and abs(equity + 5.0 * len(ledger)) < 1e-6, (paid, equity)


AFTER = {
    'sched.load_tape("funding.csv")': tape_is_paid,
    "for event in market_data:": every_symbol_is_settled,
}

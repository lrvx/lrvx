"""DataReader's array reads return exact rows at any size, in arrays that own
their data, and need little more memory than the result.

read_trades, read_bbo, read_book_updates, read_option_quotes_from and the
`_from` forms collect rows in blocks (python/row_blocks.h) and copy them into
one numpy array. The sizes below cross the block boundaries; one tape serves
all of them, since a time window picks how many rows a read returns.

The memory test runs on Linux only: it needs VmHWM, the peak of one process
image. ru_maxrss can carry over the parent's peak on Linux, and on macOS it
counts pages the allocator has already given back.
"""
from __future__ import annotations

import gc
import os
import subprocess
import sys

import numpy as np
import pytest

import lrvx

BASE = 1_700_000_000_000_000_000
STEP = 25_000_000  # 0.25 in raw units, exact as a double
MIB = 1 << 20

# align=True leaves the same gaps as the C structs.
TRADE = np.dtype([("exchange_ts_ns", "i8"), ("recv_ts_ns", "i8"), ("price_raw", "i8"),
                  ("qty_raw", "i8"), ("trade_id", "u8"), ("symbol_id", "u4"),
                  ("side", "u1")], align=True)
QUOTE = np.dtype([(name, "i8") for name in (
    "exchange_ts_ns", "recv_ts_ns", "mark_price_raw", "index_price_raw",
    "underlying_price_raw", "iv_raw", "bid_price_raw", "ask_price_raw", "bid_size_raw",
    "ask_size_raw", "bid_iv_raw", "ask_iv_raw", "open_interest_raw")]
    + [("symbol_id", "u4"), ("instrument", "u1")], align=True)
BBO = np.dtype([("exchange_ts_ns", "i8"), ("recv_ts_ns", "i8"), ("seq", "i8"),
                ("symbol_id", "u4"), ("event_type", "u1"), ("bid_price_raw", "i8"),
                ("bid_qty_raw", "i8"), ("ask_price_raw", "i8"), ("ask_qty_raw", "i8")], align=True)
HEADER = np.dtype([("exchange_ts_ns", "i8"), ("recv_ts_ns", "i8"), ("seq", "i8"),
                   ("symbol_id", "u4"), ("bid_count", "u2"), ("ask_count", "u2"),
                   ("level_offset", "u4"), ("event_type", "u1")], align=True)
LEVEL = np.dtype([("price_raw", "i8"), ("qty_raw", "i8"), ("side", "u1")], align=True)


def _events(dtype, n):
    """n rows one nanosecond apart, so row i is at BASE + i."""
    rows = np.zeros(n, dtype)
    rows["exchange_ts_ns"] = BASE + np.arange(n)
    rows["recv_ts_ns"] = rows["exchange_ts_ns"] + 5
    rows["symbol_id"] = np.arange(n) % 3 + 1
    return rows


def _write_trades(writer, n):
    rows = _events(TRADE, n)
    i = np.arange(n)
    rows["price_raw"] = (i % 9973 + 1) * STEP
    rows["qty_raw"] = (i % 997 + 1) * STEP
    rows["trade_id"] = i + 1
    rows["side"] = i % 2
    writer.write_trades(rows["exchange_ts_ns"], rows["recv_ts_ns"], rows["price_raw"] / 1e8,
                        rows["qty_raw"] / 1e8, rows["trade_id"], rows["symbol_id"], rows["side"])
    return lambda lo, hi: (rows[lo:hi],)


def _write_quotes(writer, n):
    rows = _events(QUOTE, n)
    rows["instrument"] = 3  # InstrumentType::Option
    values = QUOTE.names[2:13]
    for k, name in enumerate(values):
        rows[name] = (np.arange(n) % (997 + k) + k + 1) * STEP
    real = {name: rows[name] / 1e8 for name in values}
    writer.write_option_quotes(
        rows["exchange_ts_ns"], rows["recv_ts_ns"], real["mark_price_raw"],
        real["index_price_raw"], real["iv_raw"], real["open_interest_raw"], rows["symbol_id"],
        bid_prices=real["bid_price_raw"], ask_prices=real["ask_price_raw"],
        underlying_prices=real["underlying_price_raw"], bid_sizes=real["bid_size_raw"],
        ask_sizes=real["ask_size_raw"], bid_ivs=real["bid_iv_raw"], ask_ivs=real["ask_iv_raw"])
    return lambda lo, hi: (rows[lo:hi],)


def _write_books(writer, n, bids, asks):
    """Book events whose level counts repeat the patterns `bids` and `asks`."""
    i = np.arange(n)
    headers = _events(HEADER, n)
    headers["seq"] = i * 7 + 1
    headers["bid_count"] = np.resize(bids, n)
    headers["ask_count"] = np.resize(asks, n)
    headers["event_type"] = i % 3
    counts = headers["bid_count"].astype(np.int64) + headers["ask_count"]
    ends = np.concatenate([[0], np.cumsum(counts)])
    headers["level_offset"] = ends[:-1]
    levels = np.zeros(ends[-1], LEVEL)
    k = np.arange(ends[-1])
    levels["price_raw"] = k + 1
    levels["qty_raw"] = k * 3 + 2
    levels["side"] = k - np.repeat(ends[:-1], counts) >= np.repeat(headers["bid_count"], counts)
    writer.write_books(headers, levels)

    def updates(lo, hi):
        part = headers[lo:hi].copy()
        part["level_offset"] -= np.uint32(ends[lo])
        return part, levels[ends[lo]:ends[hi]]

    def bbo(lo, hi):
        rows = np.zeros(hi - lo, BBO)
        head = headers[lo:hi]
        for name in ("exchange_ts_ns", "recv_ts_ns", "seq", "symbol_id", "event_type"):
            rows[name] = head[name]
        first_ask = ends[lo:hi] + head["bid_count"]
        for side, count, first in (("bid", head["bid_count"], ends[lo:hi]),
                                   ("ask", head["ask_count"], first_ask)):
            has = count > 0
            rows[f"{side}_price_raw"][has] = levels["price_raw"][first[has]]
            rows[f"{side}_qty_raw"][has] = levels["qty_raw"][first[has]]
        return (rows,)

    return updates, bbo


# read -> (tape, item sizes of the arrays it returns)
READS = {
    "read_trades": ("trades", (48,)),
    "read_trades_from": ("trades", (48,)),
    "read_option_quotes_from": ("quotes", (112,)),
    "read_bbo": ("books", (64,)),
    "read_bbo_from": ("books", (64,)),
    "read_book_updates": ("books", (40, 24)),
    "read_book_updates_from": ("books", (40, 24)),
}


def _write_tape(root, kind, n, bids=(1, 0), asks=(0, 1)):
    """Write n rows of one kind; returns (path, {read: expected arrays of rows [lo, hi)})."""
    path = root / kind
    path.mkdir()
    writer = lrvx.DataWriter(str(path))
    if kind == "books":
        updates, bbo = _write_books(writer, n, bids, asks)
    else:
        updates = bbo = {"trades": _write_trades, "quotes": _write_quotes}[kind](writer, n)
    writer.close()
    return str(path), {read: bbo if "bbo" in read else updates
                       for read, (tape, _) in READS.items() if tape == kind}


def _read(path, read, lo, hi=None):
    """Rows [lo, hi) of a tape; the `_from` forms always read to its end."""
    if read.endswith("_from"):
        out = getattr(lrvx.DataReader(path), read)(BASE + lo)
    else:
        out = getattr(lrvx.DataReader(path, from_ns=BASE + lo, to_ns=BASE + hi - 1), read)()
    return out if isinstance(out, tuple) else (out,)


def _check(got, want, what):
    assert len(got) == len(want)
    for k, (g, w) in enumerate(zip(got, want)):
        assert g.dtype == w.dtype, f"{what}, array {k}"
        assert g.shape == w.shape, f"{what}, array {k}"
        wrong = np.flatnonzero(g != w)
        assert not wrong.size, f"{what}, array {k}: {wrong.size} wrong rows, first {wrong[0]}"


def _full_at(itemsize, limit):
    """Row counts that exactly fill blocks doubling from 4 KB to 1 MiB, up to
    `limit` bytes. This only picks sizes worth reading: the expected rows come
    from what was written, whatever the block size is."""
    total, counts = 0, []
    while total * itemsize < limit:
        total += min(max(total, 4096 // itemsize), MIB // itemsize)
        counts.append(total)
    return counts


@pytest.fixture(scope="module")
def tapes(tmp_path_factory):
    # One level per book event, so the level array also passes through every size.
    root = tmp_path_factory.mktemp("reads")
    rows = {"trades": 6 * MIB // 48, "quotes": 6 * MIB // 112, "books": 6 * MIB // 24}
    return {kind: (*_write_tape(root, kind, n), n) for kind, n in rows.items()}


@pytest.fixture(scope="module")
def small_tapes(tmp_path_factory):
    root = tmp_path_factory.mktemp("small")
    return {kind: (*_write_tape(root, kind, 700), 700) for kind in ("trades", "quotes", "books")}


def _check_size(tape, read, n):
    path, expected, total = tape
    lo, hi = (total - n, total) if read.endswith("_from") else (0, n)
    _check(_read(path, read, lo, hi), expected[read](lo, hi), f"{read} of {n} rows")


@pytest.mark.parametrize("read", READS)
def test_every_small_size(small_tapes, read):
    tape = small_tapes[READS[read][0]]
    for n in range(tape[2] + 1):
        _check_size(tape, read, n)


@pytest.mark.parametrize("read", READS)
def test_sizes_around_full_blocks(tapes, read):
    kind, itemsizes = READS[read]
    full = {n for size in itemsizes for n in _full_at(size, 4 * MIB)}
    for n in sorted({n + d for n in full for d in (-1, 0, 1)} | {tapes[kind][2]}):
        _check_size(tapes[kind], read, n)


@pytest.mark.parametrize("read", [r for r in READS if r.endswith("_from")])
def test_start_before_inside_and_after_the_rows(tapes, read):
    path, expected, total = tapes[READS[read][0]]
    for start, lo in ((-BASE, 0), (-1, 0), (0, 0), (1, 1), (total // 2, total // 2),
                      (total - 1, total - 1), (total, total), (total + 10**9, total)):
        _check(_read(path, read, start), expected[read](lo, total), f"{read} from row {start}")


@pytest.mark.parametrize("read", [r for r in READS if "bbo" in r or "book" in r])
def test_books_with_uneven_level_counts(tmp_path, read):
    """Events with no levels, one side only and many levels: the offsets and
    the level array have to agree across blocks."""
    n = 40_000
    path, expected = _write_tape(tmp_path, "books", n,
                                 bids=(0, 3, 1, 0, 12), asks=(0, 2, 0, 4, 7, 1))
    for lo in (0, 12_345) if read.endswith("_from") else (0,):
        _check(_read(path, read, lo, n), expected[read](lo, n), f"{read} from row {lo}")


@pytest.mark.parametrize("read", READS)
@pytest.mark.parametrize("n", [0, 1, None])
def test_arrays_own_their_data(tapes, read, n):
    path, expected, total = tapes[READS[read][0]]
    n = total if n is None else n
    lo, hi = (total - n, total) if read.endswith("_from") else (0, n)
    want = expected[read](lo, hi)
    arrays = _read(path, read, lo, hi)
    gc.collect()  # the reader is gone by now
    for arr, rows in zip(arrays, want):
        assert arr.flags.owndata and arr.flags.writeable and arr.flags.c_contiguous
        assert arr.base is None
        arr.resize(len(rows) + 1000, refcheck=False)
        _check((arr[:len(rows)],), (rows,), f"{read} after resize")
        assert not any(arr[len(rows):].tobytes())
        arr[:] = np.ones(1, arr.dtype)
        assert (arr == np.ones(1, arr.dtype)).all()
    _check(_read(path, read, lo, hi), want, f"{read} after writing to an earlier result")


def _status_kb(key):
    with open("/proc/self/status") as f:
        return next(int(line.split()[1]) for line in f if line.startswith(key + ":"))


def _print_peak(path, read, n, reads_before):
    """Child process: bytes a read added to the resident memory at its peak,
    and the bytes of its result."""
    for _ in range(reads_before):
        _read(path, read, 0, n)
    with open("/proc/self/clear_refs", "w") as f:
        f.write("5")  # VmHWM starts again from VmRSS
    before = _status_kb("VmRSS")
    out = _read(path, read, 0, n)
    print((_status_kb("VmHWM") - before) * 1024, sum(a.nbytes for a in out))


@pytest.mark.skipif(sys.platform != "linux", reason="needs VmHWM")
@pytest.mark.parametrize("reads_before", [0, 1])
@pytest.mark.parametrize("read", READS)
def test_peak_memory_is_close_to_the_result(tmp_path, read, reads_before):
    """Rows held twice cost 2.0 times the result or more; held once, about 1.1.
    The second read counts on its own: the result of the first one is a large
    block, and glibc takes from its heap, which gives memory back late, every
    block smaller than the largest one freed so far."""
    kind, itemsizes = READS[read]
    n = 24 * MIB // sum(itemsizes)
    path, _ = _write_tape(tmp_path, kind, n)
    child = subprocess.run([sys.executable, os.path.abspath(__file__), path, read, str(n), str(reads_before)],
                           capture_output=True, text=True)
    assert child.returncode == 0, child.stderr
    peak, size = map(int, child.stdout.split())
    assert size == n * sum(itemsizes)
    assert peak < 1.35 * size, f"{read}: peak {peak / MIB:.1f} MiB for {size / MIB:.1f} MiB"


def _run_child(*args):
    child = subprocess.run([sys.executable, os.path.abspath(__file__), *map(str, args)],
                           capture_output=True, text=True)
    assert child.returncode == 0, f"exit {child.returncode}: {child.stderr}"
    return child.stdout.split()


def _print_growth(path, read, n):
    """Child process: kilobytes of address space 20 reads leave behind."""
    for k in range(25):
        if k == 5:  # the allocator has settled
            before = _status_kb("VmSize")
        _read(path, read, 0, n)
    print(_status_kb("VmSize") - before)


@pytest.mark.skipif(sys.platform != "linux", reason="needs VmSize")
@pytest.mark.parametrize("read", READS)
def test_repeated_reads_leave_nothing_behind(tapes, read):
    """One page lost per full block is 400 kB here, the small blocks 20 MB."""
    path, _, total = tapes[READS[read][0]]
    growth, = map(int, _run_child("growth", path, read, total))
    assert growth < 200, f"{read}: {growth} kB after 20 reads"


def _print_read_without_memory(path, read, n):
    """Child process: what a read raises when a full-size block cannot be had,
    and the rows of the same read once it can."""
    import resource
    _read(path, read, 0, 1)
    limit = (_status_kb("VmSize") + 3 * 1024) * 1024
    resource.setrlimit(resource.RLIMIT_AS, (limit, resource.RLIM_INFINITY))
    try:
        _read(path, read, 0, n)
        raised = "nothing"
    except MemoryError:
        raised = "MemoryError"
    resource.setrlimit(resource.RLIMIT_AS, (resource.RLIM_INFINITY, resource.RLIM_INFINITY))
    print(raised, len(_read(path, read, 0, n)[0]))


@pytest.mark.skipif(sys.platform != "linux", reason="needs RLIMIT_AS")
def test_read_without_memory_raises_memory_error(tapes):
    path, _, total = tapes["trades"]
    assert _run_child("no-memory", path, "read_trades", total) == ["MemoryError", str(total)]


def _quotes_at(root, offsets):
    writer = lrvx.DataWriter(str(root))
    ts = BASE + np.array(offsets)
    one = np.ones(len(ts))
    writer.write_option_quotes(ts, ts, one, one, one, one, np.ones(len(ts), "u4"))
    writer.close()


def test_a_quote_at_the_bound_does_not_end_the_read(tmp_path):
    """to_ns drops that row only: a later segment can hold earlier ones."""
    _quotes_at(tmp_path, [1000])
    _quotes_at(tmp_path, [0, 999])
    reader = lrvx.DataReader(str(tmp_path), to_ns=BASE + 1000, order_segments_by_time=False)
    assert list(reader.read_option_quotes_from(BASE)["exchange_ts_ns"] - BASE) == [0, 999]


def test_quote_gap_bytes_are_zero(tmp_path):
    _quotes_at(tmp_path, range(1000))
    got = lrvx.DataReader(str(tmp_path)).read_option_quotes_from(BASE)
    end = QUOTE.fields["instrument"][1] + 1
    assert not np.frombuffer(got.tobytes(), "u1").reshape(-1, QUOTE.itemsize)[:, end:].any()


if __name__ == "__main__":
    if sys.argv[1] == "growth":
        _print_growth(sys.argv[2], sys.argv[3], int(sys.argv[4]))
    elif sys.argv[1] == "no-memory":
        _print_read_without_memory(sys.argv[2], sys.argv[3], int(sys.argv[4]))
    else:
        _print_peak(sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))

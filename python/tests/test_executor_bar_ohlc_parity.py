"""`SimulatedExecutor` driven by hand against `BacktestRunner` on the same bars.

`BacktestRunner.run_bars` walks every bar open -> low -> high -> close, holds
whatever the bar callback submits, and releases it at the next bar's open. A
caller that drives the executor itself gets the same fills out of
`on_bar_ohlc`, `begin_bar_callback_window` and `end_bar_callback_window`.

tests/test_executor_bar_ohlc.cpp runs the same tape in C++.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx

MINUTE_NS = 60_000_000_000
SYMBOL = 1

# Bar 0 closes at 105 and bar 1 opens at 106 -- a price that appears nowhere in
# bar 0, so a fill at the open is distinguishable from a fill at anything the
# bar-0 callback was shown. Bar 1 runs its high to 109.5, above the resting
# sell at 109 and above its own close of 107, so a fill there can only come
# from the intrabar extreme.
TAPE = [
    (100.0, 110.0, 90.0, 105.0),
    (106.0, 109.5, 104.0, 107.0),
    (103.0, 104.0, 102.0, 103.5),
]

# (side, price, quantity) -- order ids differ between the two paths because the
# runner mints its own.
EXPECTED_FILLS = [("buy", 106.0, 1.0), ("sell", 109.0, 1.0)]

_BAR_API = {
    "on_bar_ohlc": "on_bar_ohlc(symbol, open, high, low, close)",
    "begin_bar_callback_window": "begin_bar_callback_window()",
    "end_bar_callback_window": "end_bar_callback_window()",
    "reset": "reset()",
}


def _missing(executor) -> list[str]:
    return [sig for name, sig in _BAR_API.items() if not hasattr(executor, name)]


def _require_bar_api(executor) -> None:
    missing = _missing(executor)
    if missing:
        pytest.fail(
            "SimulatedExecutor is missing the bar path: "
            + ", ".join(missing)
            + " -- a caller driving the executor by hand gets neither the "
            "bar's open nor its intrabar extremes"
        )


def _bar_arrays():
    start = np.array([i * MINUTE_NS for i in range(len(TAPE))], dtype=np.int64)
    end = start + MINUTE_NS
    cols = [np.array([row[i] for row in TAPE], dtype=np.float64) for i in range(4)]
    volume = np.full(len(TAPE), 1000.0, dtype=np.float64)
    return start, end, cols[0], cols[1], cols[2], cols[3], volume


class _BarZeroStrategy(lrvx.Strategy):
    """Sends both orders from the callback of bar 0, nothing after."""

    def __init__(self, symbols):
        super().__init__(symbols)
        self.bars = 0
        self.fills: list[tuple[str, float, float]] = []

    def on_bar(self, ctx, bar):  # noqa: ARG002
        if self.bars == 0:
            self.market_buy(1.0)
            self.limit_sell(109.0, 1.0)
        self.bars += 1

    def on_fill(self, ctx, ev):  # noqa: ARG002
        self.fills.append((ev.side, ev.fill_price, ev.fill_qty))


def _runner_fills() -> list[tuple[str, float, float]]:
    registry = lrvx.SymbolRegistry()
    registry.add_symbol("backtest", "BTCUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=100_000.0)
    strategy = _BarZeroStrategy([SYMBOL])
    runner.set_strategy(strategy)
    runner.run_bars(*_bar_arrays(), symbol="BTCUSDT")
    return strategy.fills


def _drive_by_hand(executor) -> None:
    """Exactly what run_bars does per bar, spelled through the binding."""
    sent = False
    for i, (open_, high, low, close) in enumerate(TAPE):
        executor.advance_clock((i + 1) * MINUTE_NS)
        executor.on_bar_ohlc(SYMBOL, open_, high, low, close)

        executor.begin_bar_callback_window()
        if not sent:
            sent = True
            executor.submit_order(1, "buy", 0.0, 1.0, "market", SYMBOL)
            executor.submit_order(2, "sell", 109.0, 1.0, "limit", SYMBOL)
        executor.end_bar_callback_window()


def _fill_rows(executor) -> list[tuple[str, float, float]]:
    return [(f["side"], f["price"], f["quantity"]) for f in executor.fills_list()]


def test_the_runner_path_is_the_reference() -> None:
    """Green control: the engine's own answer for this tape, through the
    binding that already reaches the full bar path."""
    assert _runner_fills() == EXPECTED_FILLS


def test_simulated_executor_exposes_the_bar_path() -> None:
    missing = _missing(lrvx.SimulatedExecutor())
    assert missing == [], (
        "SimulatedExecutor is missing "
        + ", ".join(missing)
        + "; on_bar(symbol, close) is the whole of the bar path a caller can "
        "reach today"
    )


def test_hand_driven_bars_match_the_runner() -> None:
    executor = lrvx.SimulatedExecutor()
    _require_bar_api(executor)
    _drive_by_hand(executor)
    assert _fill_rows(executor) == _runner_fills()


def test_a_held_order_fills_at_the_open_not_the_close() -> None:
    """The mutation this is shaped against: on_bar_ohlc forwarding the close
    where the open belongs."""
    executor = lrvx.SimulatedExecutor()
    _require_bar_api(executor)
    _drive_by_hand(executor)

    rows = _fill_rows(executor)
    assert rows, "the market buy never filled"
    side, price, _qty = rows[0]
    assert side == "buy"
    assert price == 106.0, "a callback order fills at the next bar's open"
    assert price != 105.0, "filled at the close of the bar the callback was shown"
    assert price != 100.0, "filled at the open of a bar that had already closed"


def test_a_resting_order_matches_the_intrabar_extreme() -> None:
    executor = lrvx.SimulatedExecutor()
    _require_bar_api(executor)
    _drive_by_hand(executor)

    rows = _fill_rows(executor)
    assert len(rows) == 2, f"the resting sell never matched the bar high: {rows}"
    side, price, _qty = rows[1]
    assert side == "sell"
    assert price == 109.0, "a resting limit trades at the price it posted"


def test_without_the_window_the_order_is_not_held() -> None:
    executor = lrvx.SimulatedExecutor()
    _require_bar_api(executor)

    open_, high, low, close = TAPE[0]
    executor.advance_clock(MINUTE_NS)
    executor.on_bar_ohlc(SYMBOL, open_, high, low, close)
    executor.submit_order(1, "buy", 0.0, 1.0, "market", SYMBOL)

    rows = _fill_rows(executor)
    assert len(rows) == 1, "an order submitted outside the window was held"
    assert rows[0][1] == close, "outside the window the market is already at the close"


def test_reset_makes_a_second_run_report_that_run() -> None:
    executor = lrvx.SimulatedExecutor()
    _require_bar_api(executor)

    _drive_by_hand(executor)
    first = _fill_rows(executor)
    assert first

    executor.reset()
    assert executor.fill_count == 0, "reset left the previous run's fills behind"

    _drive_by_hand(executor)
    assert _fill_rows(executor) == first, "the second run did not repeat the first"


def test_aggregated_bars_carry_a_close_reason() -> None:
    """Batch aggregation hands back bars with no `close_reason`, so the reason
    a bar closed is readable on the live callback path (`BarData`) and nowhere
    else."""
    ts = np.array(
        [0, 30_000_000_000, 61_000_000_000, 91_000_000_000, 121_000_000_000],
        dtype=np.int64,
    )
    prices = np.array([100.0, 101.0, 102.0, 103.0, 104.0], dtype=np.float64)
    quantities = np.ones(5, dtype=np.float64)
    is_buy = np.ones(5, dtype=np.uint8)

    bars = lrvx.aggregate_time_bars(ts, prices, quantities, is_buy, 60.0)
    names = bars.dtype.names or ()
    assert "close_reason" in names, (
        "aggregated bars carry no close_reason; fields are "
        f"{list(names)}. lrvx.BarData already has one on the live path"
    )
    # 0 = Threshold: every bar the batch path returns was closed by its own
    # threshold, and the field has to say so rather than report a leftover.
    assert [int(b["close_reason"]) for b in bars] == [0] * len(bars)


# ── which intrabar extreme the walk reaches first ──────────────────────────
#
# One resting order cannot say which price arrived as the high and which as
# the low: a bar whose range straddles it touches it either way round. Two
# resting orders on opposite sides of the same bar do say it, as long as only
# one of them can survive -- a bracket, where the first child to fill cancels
# the other. The engine walks low before high (the pessimistic order for a
# long: the protective stop is tested before the target), so the stop has to
# be the child that fills.
#
# The runner cannot be handed a bracket from Python -- `BacktestRunner` owns
# its executor and exposes no way to reach it -- so the runner comparison here
# covers the part it can express, the entry: a plain market buy from the same
# bar-0 callback on the same tape. The bracket state carries the rest.
# tests/test_executor_bar_ohlc.cpp holds the full runner comparison.

BRACKET_ID = 7
TAKE_PROFIT_PRICE = 106.0
STOP_TRIGGER_PRICE = 94.0

# Flat bar to arm the bracket, then a bar straddling both of its children.
BRACKET_TAPE = [
    (100.0, 100.0, 100.0, 100.0),
    (100.0, 108.0, 92.0, 100.0),
]


def _bracket_bar_arrays():
    start = np.array([i * MINUTE_NS for i in range(len(BRACKET_TAPE))], dtype=np.int64)
    end = start + MINUTE_NS
    cols = [
        np.array([row[i] for row in BRACKET_TAPE], dtype=np.float64) for i in range(4)
    ]
    volume = np.full(len(BRACKET_TAPE), 1000.0, dtype=np.float64)
    return start, end, cols[0], cols[1], cols[2], cols[3], volume


class _BarZeroBuyStrategy(lrvx.Strategy):
    """The entry leg alone, so the runner can be asked the same question."""

    def __init__(self, symbols):
        super().__init__(symbols)
        self.bars = 0
        self.fills: list[tuple[str, float, float]] = []

    def on_bar(self, ctx, bar):  # noqa: ARG002
        if self.bars == 0:
            self.market_buy(1.0)
        self.bars += 1

    def on_fill(self, ctx, ev):  # noqa: ARG002
        self.fills.append((ev.side, ev.fill_price, ev.fill_qty))


def _runner_entry_fill() -> tuple[str, float, float]:
    registry = lrvx.SymbolRegistry()
    registry.add_symbol("backtest", "BTCUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=100_000.0)
    strategy = _BarZeroBuyStrategy([SYMBOL])
    runner.set_strategy(strategy)
    runner.run_bars(*_bracket_bar_arrays(), symbol="BTCUSDT")
    assert len(strategy.fills) == 1, strategy.fills
    return strategy.fills[0]


def _drive_bracket(executor) -> None:
    armed = False
    for i, (open_, high, low, close) in enumerate(BRACKET_TAPE):
        executor.advance_clock((i + 1) * MINUTE_NS)
        executor.on_bar_ohlc(SYMBOL, open_, high, low, close)

        executor.begin_bar_callback_window()
        if not armed:
            armed = True
            executor.submit_bracket(
                bracket_id=BRACKET_ID,
                symbol=SYMBOL,
                entry_side="buy",
                entry_type="market",
                entry_price=0.0,
                quantity=1.0,
                tp_side="sell",
                tp_type="limit",
                tp_price=TAKE_PROFIT_PRICE,
                stop_side="sell",
                stop_type="stop_market",
                stop_trigger_price=STOP_TRIGGER_PRICE,
            )
        executor.end_bar_callback_window()


def test_the_walk_reaches_the_low_before_the_high() -> None:
    executor = lrvx.SimulatedExecutor()
    _require_bar_api(executor)
    _drive_bracket(executor)

    assert executor.bracket_state(BRACKET_ID) == "stop_filled", (
        "the walk reached the high (108.0) before the low (92.0), so the "
        "take-profit filled and the stop was cancelled"
    )

    rows = _fill_rows(executor)
    assert len(rows) == 2, f"expected the entry and one child: {rows}"
    assert rows[0] == ("buy", 100.0, 1.0)
    assert rows[1] == ("sell", 92.0, 1.0), (
        "the surviving child was the take-profit at "
        f"{TAKE_PROFIT_PRICE}, not the stop"
    )
    # The entry is the part the runner can be asked about, and it has to agree.
    assert rows[0] == _runner_entry_fill()


# ── close_reason carries a value, not just a column ────────────────────────
#
# A batch run whose every bar closed on its own threshold reports 0 for all of
# them, and 0 is also what a field nobody wrote reports -- so asserting the
# column exists and holds zeros passes just as well when `close_reason` is
# wired to the constant 0 as when it is wired to `lrvx::Bar::reason`. The only
# assertion that separates the two needs a bar the engine closed for a
# different reason.
#
# Renko has one: a trade that jumps more brick widths than the walk will
# materialize (RenkoBarPolicy::kMaxGapBricks, 1024) stops the walk and lets
# the last brick absorb the rest of the move, marked BarCloseReason::Gap.

GAP = 1  # BarCloseReason::Gap
THRESHOLD = 0  # BarCloseReason::Threshold
MAX_GAP_BRICKS = 1024  # RenkoBarPolicy::kMaxGapBricks


def _renko(jump_to: float, brick: float = 1.0):
    ts = np.array([0, 1_000_000_000], dtype=np.int64)
    prices = np.array([100.0, jump_to], dtype=np.float64)
    quantities = np.ones(2, dtype=np.float64)
    is_buy = np.ones(2, dtype=np.uint8)
    return lrvx.aggregate_renko_bars(ts, prices, quantities, is_buy, brick)


def test_a_gap_closed_bar_reports_the_gap_reason() -> None:
    # 100 -> 1200 at a brick of 1.0 spans 1100 bricks, past the 1024 the walk
    # will publish, so the last one is a Gap.
    bars = _renko(1200.0)
    assert len(bars) == MAX_GAP_BRICKS, (
        f"expected the walk to stop at {MAX_GAP_BRICKS} bricks, got {len(bars)}"
    )

    reasons = [int(b["close_reason"]) for b in bars]
    assert reasons[-1] == GAP, (
        "the brick that absorbed the rest of the jump reports "
        f"{reasons[-1]}, not BarCloseReason::Gap ({GAP}); close_reason is not "
        "carrying lrvx::Bar::reason"
    )
    # Exactly one, and it is the last: a field wired to a constant would report
    # that constant for all 1024.
    assert reasons.count(GAP) == 1, f"{reasons.count(GAP)} bars claim to be gap bars"
    assert set(reasons[:-1]) == {THRESHOLD}, (
        "the bricks the walk did materialize did not close on their own threshold"
    )
    # The gap brick closes on the far boundary, so the grid stays aligned.
    assert bars[-1]["close_raw"] == int(round(1200.0 * 1e8))


def test_a_jump_the_walk_can_cover_reports_no_gap() -> None:
    """The control for the case above: the same aggregator, a jump inside the
    budget, and every brick closes on its threshold."""
    bars = _renko(105.0)
    reasons = [int(b["close_reason"]) for b in bars]
    assert reasons, "the jump produced no bricks"
    assert set(reasons) == {THRESHOLD}, (
        f"a five-brick jump reported {sorted(set(reasons))}, not only threshold closes"
    )

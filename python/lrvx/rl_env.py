"""Gymnasium-compatible RL environment over a lrvx tape.

The environment drives a ``lrvx.SimulatedExecutor`` through the
trades in a captured tape and exposes the Gymnasium ``Env`` API
that ``stable_baselines3``, ``RLlib``, and ``CleanRL`` already
speak. The default action space is discrete (hold / buy / sell)
and the observation vector packs the recent price window, current
position, and unrealized PnL; both are configurable.

``gymnasium`` is not a dependency of lrvx. When it is installed, the
environment is a ``gymnasium.Env`` and its spaces are
``gymnasium.spaces``, which is what the learners check for. Without
it the class works the same through a loop of your own, with small
stand-ins for the spaces.

Two construction paths:

- ``LrvxTradingEnv.from_tape(...)`` — trade-by-trade replay with
  ideal fills (no fees, no funding, no liquidation, no queue
  position). Useful for prototyping and for testing the agent
  pipeline. Numbers it produces are optimistic.
- ``LrvxTradingEnv.from_venue_stack(stack, tape, ...)`` — routes
  every action through ``stack.executor()`` so fills, fees,
  funding, liquidation, rate limits, and venue availability are
  the same simulated subsystems used in backtest, paper trading,
  and the broker pattern. Reward is the change in account equity,
  with fees deducted on each fill. Episodes terminate on
  account-level liquidation.
"""
from __future__ import annotations

import math
import warnings
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Deque, Dict, List, Optional, Sequence, Tuple

import numpy as np

try:
    import gymnasium as _gymnasium
except ImportError:
    _gymnasium = None

_EnvBase: Any = object if _gymnasium is None else _gymnasium.Env


# ── Spaces: gymnasium's own, or stand-ins when it is not installed ──


class _SeededSpace:
    """What the stand-ins share: a random source of their own."""

    def seed(self, seed: Optional[int] = None) -> None:
        import random as _random
        self._random = _random.Random(seed)

    def _rng(self) -> Any:
        if not hasattr(self, "_random"):
            self.seed()
        return self._random


@dataclass
class _DiscreteSpace(_SeededSpace):
    n: int
    dtype: str = "int64"

    def sample(self) -> int:
        return self._rng().randrange(self.n)

    def contains(self, x: Any) -> bool:
        return isinstance(x, (int, np.integer)) and 0 <= x < self.n


@dataclass
class _DictSpace:
    """Duck-typed `gymnasium.spaces.Dict`. Holds an ordered mapping of
    name → sub-space. Used in multi-symbol mode where the observation
    and action are per-symbol bundles plus an optional account-level
    slot."""

    spaces: Dict[str, Any]

    @property
    def dtype(self) -> str:
        return "dict"

    def seed(self, seed: Optional[int] = None) -> None:
        for i, space in enumerate(self.spaces.values()):
            space.seed(None if seed is None else seed + i)

    def sample(self) -> Dict[str, Any]:
        return {k: v.sample() for k, v in self.spaces.items()}

    def contains(self, x: Any) -> bool:
        if not isinstance(x, dict):
            return False
        if set(x.keys()) != set(self.spaces.keys()):
            return False
        return all(self.spaces[k].contains(x[k]) for k in self.spaces)


@dataclass
class _BoxSpace(_SeededSpace):
    low: Sequence[float]
    high: Sequence[float]
    shape: Tuple[int, ...]
    dtype: str = "float32"

    def sample(self) -> List[float]:
        return [
            self._rng().uniform(float(lo), float(hi))
            for lo, hi in zip(self.low, self.high)
        ]

    def contains(self, x: Sequence[float]) -> bool:
        try:
            if len(x) != self.shape[0]:
                return False
        except TypeError:
            return False
        return all(
            float(lo) - 1e-6 <= float(v) <= float(hi) + 1e-6
            for v, lo, hi in zip(x, self.low, self.high)
        )


def _discrete(n: int) -> Any:
    if _gymnasium is None:
        return _DiscreteSpace(n=n)
    return _gymnasium.spaces.Discrete(n)


def _box(low: Sequence[float], high: Sequence[float], dtype: str) -> Any:
    if _gymnasium is None:
        return _BoxSpace(low=low, high=high, shape=(len(low),), dtype=dtype)
    return _gymnasium.spaces.Box(
        low=np.array(low, dtype=dtype), high=np.array(high, dtype=dtype), dtype=dtype
    )


def _dict(spaces: Dict[str, Any]) -> Any:
    if _gymnasium is None:
        return _DictSpace(spaces=spaces)
    return _gymnasium.spaces.Dict(spaces)


# ── Trade source ──────────────────────────────────────────────────


def _load_tape_trades(path: str | Path) -> List[Tuple[int, float, float, int]]:
    """Read every trade from a ``.lrvx`` tape into a list of
    ``(ts_ns, price, qty, side)`` tuples. Loaded once at construction;
    episode playback then iterates the list."""
    import lrvx

    reader = lrvx.DataReader(str(path))
    trades = reader.read_trades()
    out: List[Tuple[int, float, float, int]] = []
    for row in trades:
        out.append((
            int(row["exchange_ts_ns"]),
            float(row["price_raw"]) / 1e8,
            float(row["qty_raw"]) / 1e8,
            int(row["side"]),
        ))
    return out


# ── Orders on their way to a target position ──────────────────────
#
# An action names a target position. The env and the live policy reach it
# by the same rules, so a policy meets the orders it was trained with:
#
# * What is already ordered counts. Only what the position and the orders
#   still working lack is sent.
# * A resting order stays while it moves the position toward the target
#   without passing it. Any other is canceled. A market action cancels
#   every resting order: it asks for the rest now.
# * An order counts until the venue says it is over, also while its cancel
#   is on the way, so a late fill cannot take the position past the target.
#
# An order is a dict with side, type, tif, price, qty_remaining, heard_of
# (the venue has said something about it) and cancel_asked_ns.

# Quantities are multiples of 1e-8. Less than half of that is what
# rounding leaves, and no venue takes an order for it.
_DUST = 5e-9

# A venue may refuse a cancel or never answer it, so it is asked again.
_ASK_CANCEL_AGAIN_NS = 1_000_000_000

# Order event statuses after which the venue no longer has the order.
_REFUSED = frozenset({"REJECTED", "REJECTED_RATE_LIMIT"})
_ENDED = frozenset({"CANCELED", "EXPIRED"})


def _new_order(
    side: str, order_type: str, price: float, quantity: float, tif: str, step: int = 0
) -> dict:
    return {
        "side": side,
        "type": order_type,
        "price": price,
        "qty_remaining": quantity,
        "initial_qty": quantity,
        "tif": tif,
        "submit_step": step,
        "heard_of": False,
        "cancel_asked_ns": None,
    }


def _signed_left(order: dict) -> float:
    left = order["qty_remaining"]
    return left if order["side"] == "buy" else -left


def _on_the_way(need: float, orders: Dict[int, dict]) -> float:
    """How much of ``need``, a signed quantity, the working orders are going
    to do. Those on the other side do not count against it."""
    same_side = sum(left for left in map(_signed_left, orders.values()) if left * need > 0)
    return same_side if abs(same_side) < abs(need) else need


def _to_cancel(need: float, orders: Dict[int, dict], at_market: bool, now_ns: int) -> List[int]:
    """The resting orders that do not serve ``need``, except those whose
    cancel is on the way. Market and IOC orders end on their own."""
    if abs(need) < _DUST:
        need = 0.0
    resting = {
        oid: order for oid, order in orders.items()
        if order["type"] != "market" and order["tif"] != "ioc"
    }
    counted = sum(
        abs(_signed_left(order)) for oid, order in orders.items()
        if oid not in resting and _signed_left(order) * need > 0
    )
    cancel = []
    for oid, order in resting.items():
        left = _signed_left(order)
        if not at_market and left * need > 0 and counted + abs(left) <= abs(need) + _DUST:
            counted += abs(left)
            continue
        asked = order["cancel_asked_ns"]
        if asked is None or now_ns - asked >= _ASK_CANCEL_AGAIN_NS:
            cancel.append(oid)
    return cancel


def _is_over(order: dict, status: str, reason: str) -> bool:
    """Take an order event: True when the venue no longer has the order."""
    # A rate limit refuses an order before anything else is said about it, so
    # a later refusal is of a cancel, and the order works on.
    of_a_cancel = (status == "REJECTED_RATE_LIMIT" and order["heard_of"]) or (
        status == "REJECTED" and reason.startswith("cancel rejected")
    )
    if not of_a_cancel and (status == "FILLED" or status in _REFUSED or status in _ENDED):
        return True
    order["heard_of"] = True
    return False


def _book_fill(
    position: float, entry: float, signed: float, price: float
) -> Tuple[float, float, float]:
    """Add a fill of ``signed`` at ``price`` to a position. Returns the new
    position, its average entry price and the PnL the fill realized."""
    total = position + signed
    if abs(total) < _DUST:
        total = 0.0
    if position == 0.0:
        return total, price if total else 0.0, 0.0
    if position * signed > 0:
        return total, (entry * position + price * signed) / total, 0.0
    closed = min(abs(signed), abs(position))
    realized = (price - entry) * (closed if position > 0 else -closed)
    if total == 0.0:
        return 0.0, 0.0, realized
    return total, entry if total * position > 0 else price, realized


def _finite_action(action: Any) -> Tuple[float, float, float]:
    """The three numbers of a continuous action. A model that has diverged
    returns NaN, which clipping would turn into an order."""
    try:
        values = tuple(float(x) for x in action)
    except TypeError as exc:
        raise ValueError(f"continuous action {action!r} is not a list of numbers") from exc
    if len(values) != 3:
        raise ValueError(f"continuous action must have length 3; got {len(values)}")
    if not all(math.isfinite(x) for x in values):
        raise ValueError(f"continuous action {values} is not finite")
    return values


def _clip_action(
    action: Tuple[float, float, float], max_offset_ticks: float
) -> Tuple[float, float, float]:
    fraction, offset, tif = action
    return (
        max(-1.0, min(1.0, fraction)),
        max(-max_offset_ticks, min(max_offset_ticks, offset)),
        max(0.0, min(2.0, tif)),
    )


_TIF_BY_INDEX = {0: "gtc", 1: "ioc", 2: "post_only"}


def _plan_order(
    delta: float, offset_ticks: float, tif: float, last_price: float, tick_size: float
) -> Optional[dict]:
    """The order that moves a position by ``delta``, or None when that is
    nothing. A market order has no price."""
    if abs(delta) < _DUST:
        return None
    side = "buy" if delta > 0 else "sell"
    offset = int(round(offset_ticks))
    plan = {"side": side, "quantity": abs(delta), "type": "market", "price": None, "tif": "gtc"}
    if offset:
        plan["type"] = "limit"
        plan["price"] = last_price + offset * tick_size * (1.0 if side == "buy" else -1.0)
        plan["tif"] = _TIF_BY_INDEX[int(round(tif))]
    return plan


def _observe(
    *,
    window: Sequence[float],
    first_price: float,
    last_price: float,
    position: float,
    entry_price: float,
    orders: Dict[int, dict],
    step: int,
    n_open_slots: int,
    tick_size: float,
    max_price_offset_ticks: int,
    max_position: float,
    window_size: int,
) -> Any:
    """The observation vector, the same for the env and the live policy."""
    denom = first_price if first_price > 0 else 1.0
    values = [p / denom for p in window]
    values += [position, (last_price - entry_price) * position if position else 0.0]
    oldest = sorted(orders.values(), key=lambda order: order["submit_step"])[:n_open_slots]
    for order in oldest:
        distance_ticks = (order["price"] - last_price) / tick_size
        values += [
            _signed_left(order) / max_position,
            max(0, step - order["submit_step"]) / window_size,
            max(-1.0, min(1.0, distance_ticks / max_price_offset_ticks)),
            0.0 if order["type"] == "market" else 0.5,
        ]
    values += [0.0] * (4 * (n_open_slots - len(oldest)))
    return np.array(values, dtype=np.float64)


# ── Environment ───────────────────────────────────────────────────


@dataclass(eq=False)
class LrvxTradingEnv(_EnvBase):
    """Gymnasium-compatible environment over a lrvx tape.

    Action space (discrete, default):

    * 0 — hold (no order)
    * 1 — go long ``qty`` if flat or short
    * 2 — go short ``qty`` if flat or long

    Observation (default ``Box`` of length ``window_size + 2``):

    * The last ``window_size`` mid-prices, normalized by the first
      observed price
    * Current position quantity (signed)
    * Unrealized PnL since the last position change

    Reward in the bare path is the PnL delta (realized + unrealized)
    since the previous step. In the venue-stack path it is the
    change in account equity (which already accounts for fees and
    funding). Override ``reward_fn`` to customize either.
    """

    trades: Sequence[Tuple[int, float, float, int]] = field(default_factory=list)
    qty: float = 1.0
    window_size: int = 8
    reward_fn: Optional[Callable[["LrvxTradingEnv", Any], float]] = None
    seed: Optional[int] = None

    # Venue-stack mode: when set, step() routes orders through the
    # stack's simulated executor and uses the account's equity for
    # the reward signal. None → Phase-1 bare-fill mode.
    venue_stack: Optional[Any] = None
    symbol_id: int = 1
    # Which fee a fill pays. None: the maker fee when the order was resting
    # on the book, the taker fee when it was not. True or False charges
    # every fill the same way.
    is_maker: Optional[bool] = None

    # Action mode: "discrete" → Discrete(3) (hold / long qty / short qty,
    # Phase 1 default). "continuous" → Box((3,)) (signed qty fraction,
    # price offset in ticks, TIF flag). from_venue_stack picks
    # "continuous" by default; from_tape stays "discrete".
    action_mode: str = "discrete"
    max_position: float = 1.0
    tick_size: float = 0.01
    max_price_offset_ticks: int = 50

    # Open-order observation slots. Each slot is four floats:
    # [signed_qty_remaining / max_position, age_in_steps / window_size,
    #  distance_from_latest_price_in_ticks / max_price_offset_ticks,
    #  queue_position_proxy in [0, 1]]. Unused slots are zeros.
    # None → default to 4 in venue-stack mode and 0 in the bare path
    # (bare has no resting orders to track).
    n_open_slots: Optional[int] = None
    # Subtracted from the reward for every order of the step that the
    # venue refused (rate limit, post-only cross, ...). Default 0
    # leaves the reward unchanged.
    reject_penalty: float = 0.0

    # Multi-symbol mode. When set, the env runs over a merged stream
    # of per-symbol tapes and exposes Dict observation / action spaces
    # keyed by symbol ID. Single-symbol behaviour is unchanged when
    # this is None.
    multi_tapes: Optional[Dict[int, Sequence[Tuple[int, float, float, int]]]] = None

    # Filled at __post_init__.
    action_space: Any = field(init=False)
    observation_space: Any = field(init=False)

    # Episode state.
    _started: bool = field(default=False, init=False)
    _idx: int = field(default=0, init=False)
    _position: float = field(default=0.0, init=False)
    _entry_price: float = field(default=0.0, init=False)
    _realized_pnl: float = field(default=0.0, init=False)
    _last_total_pnl: float = field(default=0.0, init=False)
    _price_window: Deque[float] = field(default_factory=deque, init=False)
    _first_price: float = field(default=0.0, init=False)

    # Venue-stack mode internal state.
    _next_order_id: int = field(default=0, init=False)
    _last_fill_idx: int = field(default=0, init=False)
    _last_equity_at_mark: float = field(default=0.0, init=False)
    _venue_entry_price: float = field(default=0.0, init=False)
    # Equity the venue stack's account had when this env was
    # constructed. reset() restores the account to this value so a
    # policy trained over repeated episodes on the same tape sees the
    # same starting balance each time -- see _reset_venue_stack.
    _initial_account_equity: float = field(default=0.0, init=False)
    _initial_insurance_fund: float = field(default=0.0, init=False)
    _last_outcome: dict = field(default_factory=dict, init=False)
    # order_id → the order, see _new_order, plus submit_step. Orders
    # disappear when nothing is left to fill or when the venue refuses,
    # cancels or expires them.
    _open_orders: Dict[int, dict] = field(default_factory=dict, init=False)

    # Multi-symbol mode internals. Each entry is the per-symbol slice
    # of the state the single-symbol path tracks at the top level.
    _merged_events: List[Tuple[int, int, float, float, int]] = field(
        default_factory=list, init=False
    )  # (ts_ns, symbol_id, price, qty, side) sorted by ts_ns
    _multi_positions: Dict[int, float] = field(default_factory=dict, init=False)
    _multi_entry_prices: Dict[int, float] = field(
        default_factory=dict, init=False
    )
    _multi_open_orders: Dict[int, Dict[int, dict]] = field(
        default_factory=dict, init=False
    )

    # Static metadata gymnasium learners look at.
    metadata: dict = field(default_factory=lambda: {"render_modes": []})

    def __post_init__(self) -> None:
        if self.venue_stack is not None:
            self._initial_account_equity = float(self.venue_stack.account().equity())
            self._initial_insurance_fund = float(
                self.venue_stack.liquidation().insurance_fund_balance()
            )

        if self.multi_tapes is not None:
            self._init_multi_symbol()
        else:
            self._init_single_symbol()
        if self.seed is not None:
            self.action_space.seed(self.seed)

    def _init_single_symbol(self) -> None:
        if not self.trades:
            raise ValueError(
                "LrvxTradingEnv needs a non-empty trade list; "
                "construct with from_tape() or pass `trades=...`"
            )
        if self.qty <= 0:
            raise ValueError(f"qty must be positive; got {self.qty}")
        if self.window_size <= 0:
            raise ValueError(f"window_size must be positive; got {self.window_size}")

        if self.n_open_slots is None:
            self.n_open_slots = 4 if self.venue_stack is not None else 0

        if self.action_mode not in ("discrete", "continuous"):
            raise ValueError(
                f"action_mode must be 'discrete' or 'continuous'; "
                f"got {self.action_mode!r}"
            )
        if self.action_mode == "discrete":
            self.action_space = _discrete(3)
        else:
            self.action_space = self._action_box()
        self.observation_space = self._observation_box()

    def _action_box(self) -> Any:
        """Axes: signed quantity as a fraction of max_position; price offset
        from the last price in ticks, 0 means market; TIF flag, rounded to
        int: 0=GTC, 1=IOC, 2=Post-only."""
        offset = float(self.max_price_offset_ticks)
        return _box([-1.0, -offset, 0.0], [1.0, offset, 2.0], "float32")

    def _observation_box(self) -> Any:
        """Prices, PnL and the age of an order have no bound of their own.
        An order that turns a full short into a full long is for twice
        max_position."""
        slots = max(0, int(self.n_open_slots))
        # Venues round a quantity to 1e-8.
        position = max(float(self.qty), float(self.max_position)) + 1e-8
        turn = 2.0 * position / (self.max_position if self.max_position > 0 else 1.0)
        return _box(
            [0.0] * self.window_size + [-position, -1e9] + [-turn, 0.0, -1.0, 0.0] * slots,
            [1e9] * self.window_size + [position, 1e9] + [turn, 1e9, 1.0, 1.0] * slots,
            "float64",
        )

    def _init_multi_symbol(self) -> None:
        """Multi-symbol mode setup. The agent sees a Dict observation
        keyed by symbol_id (string-coerced) plus an "account" slot;
        the action space is Dict over the same symbols. One env step
        consumes one event from the merged tape stream — at that
        timestamp every symbol's action is decoded and applied. A
        symbol whose target position is unchanged simply does not
        emit an order."""
        if not self.multi_tapes:
            raise ValueError("multi_tapes must be a non-empty mapping")
        if self.qty <= 0:
            raise ValueError(f"qty must be positive; got {self.qty}")
        if self.window_size <= 0:
            raise ValueError(
                f"window_size must be positive; got {self.window_size}"
            )
        if self.venue_stack is None:
            raise ValueError(
                "multi-symbol mode requires a VenueStack; use "
                "LrvxTradingEnv.from_venue_stack(stack, tapes={...})"
            )
        if self.n_open_slots is None:
            self.n_open_slots = 2  # smaller default per symbol
        if self.action_mode != "continuous":
            raise ValueError(
                "multi-symbol mode only supports continuous action_mode"
            )

        # Normalize keys to int symbol IDs; strings are also accepted
        # but stored as ints. Action / obs dict keys mirror this — we
        # use str(sym_id) so gymnasium's Dict accepts hashable keys
        # cleanly.
        normalised: Dict[int, List[Tuple[int, float, float, int]]] = {}
        for k, v in self.multi_tapes.items():
            normalised[int(k)] = list(v)
            if not normalised[int(k)]:
                raise ValueError(f"tape for symbol {k!r} is empty")
        self.multi_tapes = normalised

        # Build merged event stream sorted by ts_ns. Each entry carries
        # symbol_id so step() knows which tape produced it.
        merged: List[Tuple[int, int, float, float, int]] = []
        for sym, tape in normalised.items():
            for ts, p, q, s in tape:
                merged.append((int(ts), sym, float(p), float(q), int(s)))
        merged.sort(key=lambda r: r[0])
        self._merged_events = merged
        # trades remains valid for length checks elsewhere
        self.trades = [
            (ts, p, q, s) for ts, _sym, p, q, s in merged
        ]

        # Per-symbol observation builders.
        self._multi_builders: Dict[int, ObservationBuilder] = {}
        for sym in normalised:
            self._multi_builders[sym] = ObservationBuilder(
                window_size=self.window_size,
                n_open_slots=int(self.n_open_slots),
                tick_size=self.tick_size,
                max_price_offset_ticks=self.max_price_offset_ticks,
                max_position=self.max_position
                if self.max_position
                else self.qty,
            )

        self.action_space = _dict({str(sym): self._action_box() for sym in normalised})
        spaces = {str(sym): self._observation_box() for sym in normalised}
        # [equity, total_notional, total_unrealized_pnl]
        spaces["account"] = _box([-1e12, 0.0, -1e12], [1e12, 1e12, 1e12], "float64")
        self.observation_space = _dict(spaces)

    # ── Constructors ─────────────────────────────────────────────

    @classmethod
    def from_tape(
        cls,
        path: str | Path,
        *,
        qty: float = 1.0,
        window_size: int = 8,
        reward_fn: Optional[Callable[["LrvxTradingEnv", Any], float]] = None,
        seed: Optional[int] = None,
    ) -> "LrvxTradingEnv":
        """Convenience constructor that loads every trade from a
        ``.lrvx`` tape directory. Ideal-fill path: no fees,
        funding, liquidation, or queue position. Use this for
        prototyping; switch to ``from_venue_stack`` for any
        backtest you would put real capital behind."""
        return cls(
            trades=_load_tape_trades(path),
            qty=qty,
            window_size=window_size,
            reward_fn=reward_fn,
            seed=seed,
        )

    @classmethod
    def from_venue_stack(
        cls,
        venue_stack: Any,
        *,
        tape: Optional[
            str | Path | Sequence[Tuple[int, float, float, int]]
        ] = None,
        tapes: Optional[
            Dict[Any, str | Path | Sequence[Tuple[int, float, float, int]]]
        ] = None,
        qty: float = 1.0,
        window_size: int = 8,
        symbol_id: int = 1,
        is_maker: Optional[bool] = None,
        action_mode: str = "continuous",
        max_position: Optional[float] = None,
        tick_size: float = 0.01,
        max_price_offset_ticks: int = 50,
        n_open_slots: Optional[int] = None,
        reject_penalty: float = 0.0,
        reward_fn: Optional[Callable[["LrvxTradingEnv", Any], float]] = None,
        seed: Optional[int] = None,
    ) -> "LrvxTradingEnv":
        """Construct an env backed by a ``VenueStack``.

        Every order the agent submits goes through ``stack.executor()``,
        so fills, fees, funding, liquidation walks, rate-limit policy,
        and venue availability are the same simulated subsystems the
        rest of the venue-stack uses. Reward is the change in account
        equity at mark, with the fee of each fill deducted via the
        stack's fee schedule: the maker fee for an order that was
        resting on the book, the taker fee for any other, or the same
        for every fill if ``is_maker`` is given.

        Episodes terminate on the first liquidation event reported by
        ``stack.liquidation()``.

        ``tape`` can be a path to a .lrvx directory or an
        in-memory sequence of ``(ts_ns, price, qty, side)`` tuples.
        """
        if tapes is not None and tape is not None:
            raise ValueError("pass either `tape` (single-symbol) or `tapes` (multi-symbol), not both")
        if tapes is not None:
            resolved: Dict[int, List[Tuple[int, float, float, int]]] = {}
            for k, v in tapes.items():
                resolved[int(k)] = (
                    _load_tape_trades(v)
                    if isinstance(v, (str, Path))
                    else list(v)
                )
            return cls(
                trades=[],  # placeholder; multi mode rebuilds from merged
                multi_tapes=resolved,
                qty=qty,
                window_size=window_size,
                reward_fn=reward_fn,
                seed=seed,
                venue_stack=venue_stack,
                symbol_id=symbol_id,
                is_maker=is_maker,
                action_mode=action_mode,
                max_position=float(max_position if max_position is not None else qty),
                tick_size=tick_size,
                max_price_offset_ticks=max_price_offset_ticks,
                n_open_slots=n_open_slots,
                reject_penalty=reject_penalty,
            )

        if tape is None:
            raise ValueError("from_venue_stack needs either `tape` or `tapes`")
        trades = (
            _load_tape_trades(tape)
            if isinstance(tape, (str, Path))
            else list(tape)
        )
        return cls(
            trades=trades,
            qty=qty,
            window_size=window_size,
            reward_fn=reward_fn,
            seed=seed,
            venue_stack=venue_stack,
            symbol_id=symbol_id,
            is_maker=is_maker,
            action_mode=action_mode,
            max_position=float(max_position if max_position is not None else qty),
            tick_size=tick_size,
            max_price_offset_ticks=max_price_offset_ticks,
            n_open_slots=n_open_slots,
            reject_penalty=reject_penalty,
        )

    # ── Gymnasium API ────────────────────────────────────────────

    def _reset_venue_stack(self) -> None:
        """Restore the venue stack to the state a fresh episode expects.

        `Account.open_position`/`close_position` only ever mutate the
        account's position list; nothing clears it between calls, so
        without this a position, the account's equity, and every fill
        recorded on the executor carry over from the previous episode.
        The standard training loop (``PPO(...).learn(...)``) resets the
        env on every episode boundary, so on a real venue stack that
        silently corrupts the whole run: reward keeps drifting with
        episode count and the account can go broke on pure replay, with
        the agent never having caused it.
        """
        if self.venue_stack is None:
            return
        # Orders, fills, last prices, a ban and the used-up rate limit.
        self.venue_stack.executor().reset()
        self.venue_stack.account().reset(self._initial_account_equity)
        # FeeSchedule keeps its own 30-day rolling-notional window (and
        # tier-transition log) separate from the Account it is bound
        # to; Account.reset() above does not touch it. Left alone, the
        # fee tier on the very first fill of episode 2+ is computed
        # against episode 1's trading volume, so even a fully reset
        # account can see a slightly different fee on that one fill.
        self.venue_stack.fees().reset_rolling()
        # A liquidation can draw on the insurance fund.
        self.venue_stack.liquidation().set_insurance_fund_capital(
            self._initial_insurance_fund
        )
        # The funding cursor and the clock only move forward in an
        # episode, so both go back to where the tape starts.
        self.venue_stack.funding().reset()
        self.venue_stack.clock().reset(int(self.trades[0][0]))

    def reset(
        self, *, seed: Optional[int] = None, options: Optional[dict] = None
    ) -> Tuple[Any, dict]:
        if _gymnasium is not None:
            super().reset(seed=seed)
        if seed is not None:
            self.seed = seed
            self.action_space.seed(seed)
        self._started = True
        self._idx = 0
        self._next_order_id = 0
        self._last_fill_idx = 0
        self._last_outcome = {}
        self._reset_venue_stack()

        if self.multi_tapes is not None:
            return self._reset_multi()

        self._position = 0.0
        self._entry_price = 0.0
        self._realized_pnl = 0.0
        self._last_total_pnl = 0.0
        self._venue_entry_price = 0.0
        self._open_orders = {}
        self._price_window.clear()
        first_price = float(self.trades[0][1])
        self._first_price = first_price
        for _ in range(self.window_size):
            self._price_window.append(first_price)

        if self.venue_stack is not None:
            # Equity-at-mark baseline so the first step's reward is
            # the change since reset, not since some implicit zero.
            acct = self.venue_stack.account()
            self._last_equity_at_mark = float(
                acct.equity() + acct.total_unrealised_pnl()
            )

        obs = self._observation()
        info = {"step": self._idx, "position": self._position}
        if self.venue_stack is not None:
            info["equity_at_mark"] = self._last_equity_at_mark
        return obs, info

    def step(self, action: Any) -> Tuple[Any, float, bool, bool, dict]:
        if not self._started:
            raise RuntimeError("no episode has begun: call reset() before the first step()")
        if self._idx >= len(self.trades):
            raise RuntimeError("the episode is over: call reset() before the next step()")
        if self.multi_tapes is not None:
            return self._step_multi(action)
        if self.action_mode == "discrete":
            try:
                action_int = int(action)
            except (TypeError, ValueError) as exc:
                raise ValueError(
                    f"action {action!r} is not a valid discrete action"
                ) from exc
            if not self.action_space.contains(action_int):
                raise ValueError(
                    f"action {action!r} not in action_space (n=3)"
                )
            target = {0: None, 1: float(self.qty), 2: -float(self.qty)}[action_int]
            if self.venue_stack is None:
                return self._step_bare(target)
            return self._step_venue_stack(target, 0.0, 0.0, was_clipped=False)

        # Continuous mode — Box((3,)). Clip out-of-bounds rather than
        # reject so learners that occasionally sample outside the range
        # do not crash the env; the clip is recorded in info.
        given = _finite_action(action)
        clipped = _clip_action(given, float(self.max_price_offset_ticks))
        was_clipped = clipped != given
        if was_clipped:
            warnings.warn(
                f"continuous action {given} clipped to {clipped}", RuntimeWarning, stacklevel=2
            )
        fraction, offset_ticks, tif = clipped
        target = fraction * float(self.max_position)
        if self.venue_stack is not None:
            return self._step_venue_stack(target, offset_ticks, tif, was_clipped=was_clipped)
        # No venue here to rest a limit order at, so the offset and the TIF
        # change nothing.
        obs, reward, terminated, truncated, info = self._step_bare(target)
        info["action_clipped"] = was_clipped
        return obs, reward, terminated, truncated, info

    def _reset_multi(self) -> Tuple[Any, dict]:
        self._multi_positions = {sym: 0.0 for sym in self.multi_tapes}
        self._multi_entry_prices = {sym: 0.0 for sym in self.multi_tapes}
        for sym, builder in self._multi_builders.items():
            tape = self.multi_tapes[sym]
            first_price = float(tape[0][1]) if tape else 0.0
            builder.reset(first_price=first_price)
        self._multi_open_orders = {
            sym: builder._open_orders for sym, builder in self._multi_builders.items()
        }
        if self.venue_stack is not None:
            acct = self.venue_stack.account()
            self._last_equity_at_mark = float(
                acct.equity() + acct.total_unrealised_pnl()
            )
        obs = self._observation_multi()
        info = {"step": 0, "positions": dict(self._multi_positions)}
        if self.venue_stack is not None:
            info["equity_at_mark"] = self._last_equity_at_mark
        return obs, info

    def render(self) -> None:
        # Render mode is intentionally a no-op for Phase 1; the
        # tooling that visualizes trades belongs to the replay viewer.
        pass

    def close(self) -> None:
        # Nothing to close; the trade list is plain Python data.
        pass

    # ── Internal — bare-fill (Phase 1) path ──────────────────────

    def _step_bare(self, target: Optional[float]) -> Tuple[Any, float, bool, bool, dict]:
        """Take the position ``target`` at the price of this trade. None
        keeps the position."""
        ts_ns, price, _, _ = self.trades[self._idx]
        self._price_window.append(float(price))
        if len(self._price_window) > self.window_size:
            self._price_window.popleft()

        if target is not None and abs(target - self._position) >= _DUST:
            position, self._entry_price, realized = _book_fill(
                self._position, self._entry_price, target - self._position, price
            )
            self._position = target if position else 0.0
            self._realized_pnl += realized

        unrealized = (
            (price - self._entry_price) * self._position
            if self._position != 0.0
            else 0.0
        )
        total_pnl = self._realized_pnl + unrealized
        reward_default = total_pnl - self._last_total_pnl
        self._last_total_pnl = total_pnl

        if self.reward_fn is not None:
            ctx = {
                "ts_ns": ts_ns,
                "price": price,
                "position": self._position,
                "realized_pnl": self._realized_pnl,
                "unrealized_pnl": unrealized,
                "step": self._idx,
                "reward": reward_default,
            }
            reward = float(self.reward_fn(self, ctx))
        else:
            reward = float(reward_default)

        self._idx += 1
        terminated = False
        truncated = self._idx >= len(self.trades)

        info = {
            "ts_ns": ts_ns,
            "price": price,
            "position": self._position,
            "realized_pnl": self._realized_pnl,
            "unrealized_pnl": unrealized,
            "total_pnl": total_pnl,
            "step": self._idx,
        }
        return self._observation(), reward, terminated, truncated, info

    # ── Internal — venue-stack path ─────────────────────────────

    def _step_venue_stack(
        self, target: Optional[float], offset_ticks: float, tif: float, *, was_clipped: bool
    ) -> Tuple[Any, float, bool, bool, dict]:
        ts_ns, price, qty, side = self.trades[self._idx]
        seen = self._last_known_price()
        self._price_window.append(float(price))
        if len(self._price_window) > self.window_size:
            self._price_window.popleft()

        funding = self._start_venue_step(
            int(ts_ns), {self.symbol_id: self._position}, {self.symbol_id: float(price)}
        )
        wishes = {}
        if target is not None:
            wishes[self.symbol_id] = (target, offset_ticks, tif, seen)
        refused = self._trade_toward(wishes, int(ts_ns), self.symbol_id, price, qty, side)
        reward, terminated, truncated, info = self._end_venue_step(
            self.symbol_id, refused, funding,
            {"ts_ns": ts_ns, "price": price, "position": self._position},
        )
        info["action_clipped"] = was_clipped
        info["order_type"] = "limit" if int(round(offset_ticks)) else "market"
        info["open_orders"] = len(self._open_orders)
        return self._observation(), reward, terminated, truncated, info

    def _step_multi(self, action: Any) -> Tuple[Any, float, bool, bool, dict]:
        if not isinstance(action, dict):
            raise ValueError(
                f"multi-symbol action must be a dict; got {type(action).__name__}"
            )
        # Symbols not present in the action dict default to a hold.
        wishes = {}
        for sym, builder in self._multi_builders.items():
            if action.get(str(sym)) is None:
                continue
            try:
                given = _finite_action(action[str(sym)])
            except ValueError as exc:
                raise ValueError(f"action for symbol {sym}: {exc}") from exc
            fraction, offset_ticks, tif = _clip_action(given, float(self.max_price_offset_ticks))
            target = fraction * float(self.max_position)
            wishes[sym] = (target, offset_ticks, tif, builder._latest_price)

        ts_ns, sym_event, price, qty, side = self._merged_events[self._idx]
        marks = {sym: b._latest_price for sym, b in self._multi_builders.items()}
        marks[sym_event] = price
        funding = self._start_venue_step(ts_ns, self._multi_positions, marks)
        refused = self._trade_toward(wishes, ts_ns, sym_event, price, qty, side)

        # Only the symbol of this trade gets a new price. The others keep
        # their last one.
        self._multi_builders[sym_event].on_trade(price)
        for sym, builder in self._multi_builders.items():
            builder.set_position(self._multi_positions[sym], self._multi_entry_prices[sym])

        reward, terminated, truncated, info = self._end_venue_step(
            sym_event, refused, funding,
            {
                "ts_ns": ts_ns,
                "event_symbol": sym_event,
                "event_price": price,
                "positions": dict(self._multi_positions),
            },
        )
        info["open_orders"] = sum(len(o) for o in self._multi_open_orders.values())
        return self._observation_multi(), reward, terminated, truncated, info

    def _observation_multi(self) -> Dict[str, Any]:
        out: Dict[str, Any] = {
            str(sym): builder.build() for sym, builder in self._multi_builders.items()
        }
        acct = self.venue_stack.account()
        out["account"] = np.array(
            [acct.equity(), acct.total_notional(), acct.total_unrealised_pnl()],
            dtype=np.float64,
        )
        return out

    def _orders_of(self, symbol: int) -> Dict[int, dict]:
        return self._open_orders if self.multi_tapes is None else self._multi_open_orders[symbol]

    def _position_of(self, symbol: int) -> float:
        return self._position if self.multi_tapes is None else self._multi_positions[symbol]

    def _start_venue_step(
        self, ts_ns: int, positions: Dict[int, float], marks: Dict[int, float]
    ) -> float:
        """Move the clock of the venue to the trade of this step and
        settle the funding due by then. It falls on the position held
        before the order of this step. Returns the amount added to the
        account's equity, negative when the account paid."""
        stack = self.venue_stack
        stack.clock().advance_to(ts_ns)
        symbols = list(positions)
        payments = stack.funding().tick(
            ts_ns, symbols, [positions[s] for s in symbols], [marks[s] for s in symbols]
        )
        amount = float(sum(p.amount for p in payments))
        if amount:
            stack.account().add_equity(amount)
        return amount

    def _trade_toward(
        self,
        wishes: Dict[int, Tuple[float, float, float, float]],
        ts_ns: int,
        symbol: int,
        price: float,
        qty: float,
        side: int,
    ) -> int:
        """Make the orders at the venue serve the wanted positions, then feed
        the trade of this step. ``wishes`` is symbol → (target position,
        price offset in ticks, TIF, last price the agent has seen). Returns
        how many orders of this step the venue refused."""
        executor = self.venue_stack.executor()

        cancel = []
        for sym, (target, offset_ticks, _tif, _seen) in wishes.items():
            orders = self._orders_of(sym)
            at_market = int(round(offset_ticks)) == 0
            for oid in _to_cancel(target - self._position_of(sym), orders, at_market, ts_ns):
                orders[oid]["cancel_asked_ns"] = ts_ns
                cancel.append(oid)
        if cancel:
            self._take_events(
                executor.record_order_events(
                    lambda: [executor.cancel_order(oid) for oid in cancel]
                )
            )
            self._book_fills(ts_ns)

        sent = []
        for sym, (target, offset_ticks, tif, seen) in wishes.items():
            orders = self._orders_of(sym)
            need = target - self._position_of(sym)
            plan = _plan_order(
                need - _on_the_way(need, orders), offset_ticks, tif, seen, float(self.tick_size)
            )
            if plan is None:
                continue
            if plan["price"] is None:
                plan["price"] = seen
            self._next_order_id += 1
            step = self._idx if self.multi_tapes is None else self._multi_builders[sym]._step
            orders[self._next_order_id] = _new_order(
                plan["side"], plan["type"], plan["price"], plan["quantity"], plan["tif"], step
            )
            sent.append(dict(
                plan,
                id=self._next_order_id,
                symbol=sym,
                account_id=self.venue_stack.account().account_id(),
            ))

        def run() -> None:
            for order in sent:
                executor.submit_order(**order)
            executor.on_trade_qty(symbol, float(price), float(qty), side == 0)

        refused = self._take_events(executor.record_order_events(run))
        self._book_fills(ts_ns)
        return len(refused & {order["id"] for order in sent})

    def _take_events(self, events: List[dict]) -> set:
        """Forget the orders that are over. Returns those the venue refused."""
        refused = set()
        for event in events:
            orders, oid = self._orders_of(event["symbol"]), event["order_id"]
            if oid in orders and _is_over(orders[oid], event["status"], event["reason"]):
                del orders[oid]
                if event["status"] in _REFUSED:
                    refused.add(oid)
        return refused

    def _book_fills(self, ts_ns: int) -> None:
        """Take the new fills into the position, the account and the fees."""
        acct = self.venue_stack.account()
        fees = self.venue_stack.fees()
        fills = self.venue_stack.executor().fills_list(self._last_fill_idx)
        self._last_fill_idx += len(fills)
        for fill in fills:
            sym, qty, price = int(fill["symbol"]), float(fill["quantity"]), float(fill["price"])
            self._apply_fill(acct, sym, qty if fill["side"] == "buy" else -qty, price)

            notional = price * qty
            maker = fill["is_maker"] if self.is_maker is None else self.is_maker
            # The volume of a fill counts towards the fees of the later ones.
            acct.add_equity(-float(fees.fee_for(ts_ns, notional, maker)))
            fees.record_fill(ts_ns, notional)

            orders, oid = self._orders_of(sym), int(fill["order_id"])
            if oid in orders:
                orders[oid]["qty_remaining"] -= qty
                if orders[oid]["qty_remaining"] < _DUST:
                    del orders[oid]

    def _apply_fill(self, acct: Any, sym: int, signed: float, price: float) -> None:
        """Give the account the position after a fill and the PnL the fill
        realized. Closing a position in the account books all of it at the
        last mark, not the part that was closed at the price of the fill, so
        the equity is set here."""
        single = self.multi_tapes is None
        position = self._position_of(sym)
        entry = self._venue_entry_price if single else self._multi_entry_prices[sym]
        new_position, new_entry, realized = _book_fill(position, entry, signed, price)
        equity = float(acct.equity())
        if position:
            acct.close_position(sym)
        if new_position:
            acct.open_position(sym, new_position, new_entry)
        acct.set_equity(equity + realized)
        if single:
            self._position, self._venue_entry_price = new_position, new_entry
        else:
            self._multi_positions[sym] = new_position
            self._multi_entry_prices[sym] = new_entry

    def _end_venue_step(
        self, symbol: int, refused: int, funding: float, ctx: dict
    ) -> Tuple[float, bool, bool, dict]:
        """Mark the account at the trade of this step, run the liquidation
        walk and work out the reward: the change of equity at mark since the
        previous step. That covers realized and unrealized PnL, the fees and
        the funding of this step."""
        ts_ns, price = self.trades[self._idx][:2]
        acct = self.venue_stack.account()
        acct.set_mark(symbol, float(price), int(ts_ns))
        outcome = self.venue_stack.liquidation().on_mark(symbol, float(price))
        self._last_outcome = outcome

        equity_now = float(acct.equity() + acct.total_unrealised_pnl())
        reward = equity_now - self._last_equity_at_mark - refused * float(self.reject_penalty)
        self._last_equity_at_mark = equity_now

        ctx = dict(
            ctx,
            equity=acct.equity(),
            unrealized_pnl=acct.total_unrealised_pnl(),
            equity_at_mark=equity_now,
            liquidation_outcome=outcome,
            step=self._idx,
        )
        if self.reward_fn is not None:
            reward = float(self.reward_fn(self, dict(ctx, reward=reward)))
        self._idx += 1
        info = dict(
            ctx,
            fee_tier=self.venue_stack.fees().current_tier_index(),
            rejected=refused > 0,
            funding=funding,
            step=self._idx,
        )
        terminated = bool(outcome.get("liquidations_count", 0))
        return reward, terminated, self._idx >= len(self.trades), info

    # ── Internal — shared observation ────────────────────────────

    def _last_known_price(self) -> float:
        """The most recent trade price the agent has actually observed.

        ``self.trades[self._idx]`` is tempting to reach for here because
        it is cheap and already in scope, but by the time ``_observation``
        runs at the end of a step, ``self._idx`` has already been advanced
        past the trade that step just replayed -- ``trades[self._idx]``
        is the price of the NEXT trade, the one the agent's action for
        this step has not been executed against yet. Building the PnL
        and open-order-distance slots from it leaks that future fill
        price into the observation: an agent can invert the leaked value
        and trade the zigzag in the tape almost perfectly, which is not
        a signal any real policy would have. ``_price_window`` already
        holds the price this step actually traded at (appended before
        ``self._idx`` moves), so it is the honest source here.
        """
        if self._price_window:
            return float(self._price_window[-1])
        return self._first_price

    def _observation(self) -> Any:
        # The venue path keeps its own entry price, in step with the account.
        entry = self._venue_entry_price if self.venue_stack is not None else self._entry_price
        return _observe(
            window=self._price_window,
            first_price=self._first_price,
            last_price=self._last_known_price(),
            position=self._position,
            entry_price=entry,
            orders=self._open_orders,
            step=self._idx,
            n_open_slots=max(0, int(self.n_open_slots)),
            tick_size=float(self.tick_size) if self.tick_size > 0 else 1.0,
            max_price_offset_ticks=max(int(self.max_price_offset_ticks), 1),
            max_position=float(self.max_position) if self.max_position > 0 else 1.0,
            window_size=self.window_size,
        )


# ── Reusable observation builder and action decoder ──────────────


class ObservationBuilder:
    """Stateful builder that turns a stream of trades + a current
    position into the same observation vector ``LrvxTradingEnv``
    serves. Used by ``RLPolicy`` so a trained model sees the same
    obs shape and semantics in env, paper, and live.

    The price window is filled lazily — the first observed price
    anchors normalisation, matching the env's ``reset`` behaviour.
    Open orders are tracked by ID via ``add_open_order`` /
    ``remove_open_order`` / ``apply_fill`` so the policy keeps the
    same slot ordering the env used during training.
    """

    def __init__(
        self,
        *,
        window_size: int = 8,
        n_open_slots: int = 0,
        tick_size: float = 0.01,
        max_price_offset_ticks: int = 50,
        max_position: float = 1.0,
    ) -> None:
        self.window_size = max(1, int(window_size))
        self.n_open_slots = max(0, int(n_open_slots))
        self.tick_size = float(tick_size) if tick_size > 0 else 1.0
        self.max_price_offset_ticks = max(1, int(max_price_offset_ticks))
        self.max_position = float(max_position) if max_position > 0 else 1.0

        self._price_window: Deque[float] = deque()
        self._first_price: float = 0.0
        self._latest_price: float = 0.0
        self._position: float = 0.0
        self._entry_price: float = 0.0
        self._open_orders: Dict[int, dict] = {}
        self._step: int = 0

    def reset(self, first_price: Optional[float] = None) -> None:
        self._price_window.clear()
        if first_price is not None:
            self._first_price = float(first_price)
            self._latest_price = float(first_price)
            for _ in range(self.window_size):
                self._price_window.append(float(first_price))
        else:
            self._first_price = 0.0
            self._latest_price = 0.0
        self._position = 0.0
        self._entry_price = 0.0
        self._open_orders.clear()
        self._step = 0

    def on_trade(self, price: float) -> None:
        if self._first_price == 0.0:
            self._first_price = float(price)
            for _ in range(self.window_size):
                self._price_window.append(float(price))
        self._latest_price = float(price)
        self._price_window.append(float(price))
        if len(self._price_window) > self.window_size:
            self._price_window.popleft()
        self._step += 1

    def set_position(self, position: float, entry_price: float = 0.0) -> None:
        self._position = float(position)
        self._entry_price = float(entry_price)

    def add_open_order(
        self,
        order_id: int,
        *,
        side: str,
        order_type: str,
        price: float,
        quantity: float,
        tif: str = "gtc",
    ) -> None:
        self._open_orders[int(order_id)] = _new_order(
            side, order_type, float(price), float(quantity), tif, self._step
        )

    def apply_fill(self, order_id: int, fill_qty: float) -> None:
        oid = int(order_id)
        if oid not in self._open_orders:
            return
        self._open_orders[oid]["qty_remaining"] -= float(fill_qty)
        if self._open_orders[oid]["qty_remaining"] < _DUST:
            del self._open_orders[oid]

    def remove_open_order(self, order_id: int) -> None:
        self._open_orders.pop(int(order_id), None)

    def build(self) -> Any:
        return _observe(
            window=self._price_window,
            first_price=self._first_price,
            last_price=self._latest_price,
            position=self._position,
            entry_price=self._entry_price,
            orders=self._open_orders,
            step=self._step,
            n_open_slots=self.n_open_slots,
            tick_size=self.tick_size,
            max_price_offset_ticks=self.max_price_offset_ticks,
            max_position=self.max_position,
            window_size=self.window_size,
        )


class ActionDecoder:
    """Decode a continuous Box((3,)) action into a structured order
    intent the policy can emit through a broker. The decoded fields
    mirror the env's interpretation: signed_qty is target position
    expressed as a fraction of ``max_position``; price offset of 0
    means market; TIF rounds to {GTC, IOC, Post-only}.
    """

    def __init__(
        self,
        *,
        max_position: float = 1.0,
        tick_size: float = 0.01,
        max_price_offset_ticks: int = 50,
    ) -> None:
        self.max_position = float(max_position)
        self.tick_size = float(tick_size)
        self.max_price_offset_ticks = max(1, int(max_price_offset_ticks))

    def decode(
        self, action: Sequence[float], mid_price: float, current_position: float
    ) -> dict:
        fraction, offset_ticks, tif = _clip_action(
            _finite_action(action), float(self.max_price_offset_ticks)
        )
        target_position = fraction * self.max_position
        delta = target_position - float(current_position)
        plan = _plan_order(delta, offset_ticks, tif, float(mid_price), self.tick_size)
        if plan is None:
            plan = {"type": "hold", "side": None, "quantity": 0.0, "price": None, "tif": "gtc"}
            delta = 0.0
        return {
            "order_type": plan["type"],
            "side": plan["side"],
            "quantity": plan["quantity"],
            "price": plan["price"],
            "tif": plan["tif"],
            "target_position": target_position,
            "delta": delta,
        }


# ── RLPolicy adapter ──────────────────────────────────────────────


def _import_strategy_base() -> Any:
    """lrvx.Strategy is a C++-bound class. Importing it at module
    load time would force every user of rl_env to pay for the engine
    bindings even when they only use LrvxTradingEnv. We resolve it
    lazily so RLPolicy stays optional."""
    import lrvx
    return lrvx.Strategy


def make_rl_policy(
    model: Any,
    symbol_id: int,
    *,
    observation_builder: ObservationBuilder,
    action_decoder: ActionDecoder,
    deterministic: bool = True,
) -> Any:
    """Build a ``lrvx.Strategy`` subclass instance that runs a trained
    RL policy live. The same instance plugs into ``PaperBroker``
    (live feed → simulated fills) and ``CcxtBroker`` (real exchange)
    via the standard ``Runner.add_strategy`` flow — the strategy code
    is the model + the builder + the decoder, nothing else changes
    between modes.

    ``model`` must expose ``.predict(observation, deterministic=...) ->
    (action, state)``. Stable-Baselines3, RLlib, and CleanRL all
    satisfy that contract.

    The policy treats its orders as the env does: one still working
    counts toward the target, and one that no longer serves it is
    canceled. Each start is an episode of its own.
    """
    import lrvx

    Strategy = _import_strategy_base()

    class _RLPolicy(Strategy):
        def __init__(self) -> None:
            super().__init__([int(symbol_id)])
            self.model = model
            self.observation_builder = observation_builder
            self.action_decoder = action_decoder
            self.deterministic = bool(deterministic)
            self.symbol_id = int(symbol_id)
            self._orders: Dict[int, dict] = {}
            self._filled = 0.0  # signed, since the last trade
            # Events that come before the emit that caused them has returned
            # the number of the order.
            self._early: Optional[List[tuple]] = None

        def on_start(self) -> None:
            self.observation_builder.reset()
            self._orders.clear()

        def on_stop(self) -> None:
            pass

        def on_trade(self, ctx, trade) -> None:
            price, position = float(trade.price), float(ctx.position)
            now_ns = int(trade.exchange_ts_ns)
            self._filled = 0.0
            self.observation_builder.on_trade(price)
            self.observation_builder.set_position(position, float(ctx.entry_price or 0.0))
            action, _state = self.model.predict(
                self.observation_builder.build(), deterministic=self.deterministic
            )

            wanted = self.action_decoder.decode(action, price, position)
            at_market = wanted["order_type"] == "market"
            for oid in _to_cancel(wanted["delta"], self._orders, at_market, now_ns):
                if oid in self._orders:
                    self._orders[oid]["cancel_asked_ns"] = now_ns
                    self.emit_cancel(oid)

            # A cancel can bring fills with it.
            position += self._filled
            need = self.action_decoder.decode(action, price, position)["delta"]
            self._emit(
                self.action_decoder.decode(
                    action, price, position + _on_the_way(need, self._orders)
                ),
                price,
            )

        def on_fill(self, ctx, event) -> None:
            signed = event.fill_qty if event.side == "buy" else -event.fill_qty
            self._filled += signed
            self._follow(event.order_id, event.status, event.fill_qty, event.reject_reason)

        def on_order_update(self, ctx, event) -> None:
            self._follow(event.order_id, event.status, 0.0, event.reject_reason)

        def _follow(self, oid: int, status: str, fill_qty: float, reason: str) -> None:
            order = self._orders.get(oid)
            if order is None:
                if self._early is not None:
                    self._early.append((oid, status, fill_qty, reason))
                return
            order["qty_remaining"] -= fill_qty
            self.observation_builder.apply_fill(oid, fill_qty)
            if _is_over(order, status, reason) or order["qty_remaining"] < _DUST:
                del self._orders[oid]
                self.observation_builder.remove_open_order(oid)

        def _emit(self, decoded: dict, last_price: float) -> None:
            qty = float(decoded["quantity"])
            if qty <= 0.0 or decoded["order_type"] == "hold":
                return
            self._early = []
            try:
                oid = self._submit(decoded, qty)
            finally:
                early, self._early = self._early, None
            # The engine gives a number also to an order that its risk
            # manager then drops, and no event follows.
            error = lrvx.last_error()
            if not oid or (f"order {oid} " in error and "was dropped" in error):
                return
            price = last_price if decoded["price"] is None else float(decoded["price"])
            self._orders[oid] = _new_order(
                decoded["side"], decoded["order_type"], price, qty, decoded["tif"]
            )
            self.observation_builder.add_open_order(
                oid,
                side=decoded["side"],
                order_type=decoded["order_type"],
                price=price,
                quantity=qty,
                tif=decoded["tif"],
            )
            for event in early:
                self._follow(*event)

        def _submit(self, decoded: dict, qty: float) -> int:
            buy = decoded["side"] == "buy"
            if decoded["order_type"] == "market":
                emit = self.emit_market_buy if buy else self.emit_market_sell
                return emit(self.symbol_id, qty)
            emit = self.emit_limit_buy_tif if buy else self.emit_limit_sell_tif
            return emit(self.symbol_id, float(decoded["price"]), qty, tif=decoded["tif"])

    return _RLPolicy()


# ── Walk-forward harness ──────────────────────────────────────────


_NS_PER_DAY = 86_400 * 1_000_000_000


@dataclass
class _Fold:
    index: int
    train_range: Tuple[int, int]
    test_range: Tuple[int, int]


class WalkForwardRL:
    """Walk-forward training and evaluation harness for
    ``LrvxTradingEnv``. Splits a tape into ``n_folds`` train / test
    windows (anchored — expanding train, fixed-size test — or
    sliding — both windows slide). A fresh ``VenueStack`` is built
    per fold via the user-supplied factory so no fee / funding /
    notional / liquidation state leaks across folds.

    Output schema mirrors the supervised ``WalkForwardRunner`` so RL
    and non-RL sweeps land in the same comparison tables.

    ```python
    wf = WalkForwardRL(
        venue_stack_factory=lambda: lrvx.VenueStack.binance_um_futures(42, 10_000.0),
        tape=trades,                    # path or list of (ts_ns, price, qty, side)
        train_window_days=14,
        test_window_days=3,
        n_folds=6,
        mode="anchored",
        env_kwargs={"qty": 0.01, "max_position": 0.05, "window_size": 32},
    )

    for train_env, test_env in wf:
        model = PPO("MlpPolicy", train_env).learn(100_000)
        metrics = wf.evaluate(model, test_env)

    aggregate = wf.aggregate()
    print(aggregate["mean_return_pct"], aggregate["sign_match"])
    ```
    """

    def __init__(
        self,
        *,
        venue_stack_factory: Callable[[], Any],
        tape: str | Path | Sequence[Tuple[int, float, float, int]],
        train_window_days: float,
        test_window_days: float,
        n_folds: int,
        mode: str = "anchored",
        env_kwargs: Optional[dict] = None,
        symbol_id: int = 1,
    ) -> None:
        if mode not in ("anchored", "sliding"):
            raise ValueError(
                f"mode must be 'anchored' or 'sliding'; got {mode!r}"
            )
        if n_folds <= 0:
            raise ValueError(f"n_folds must be positive; got {n_folds}")
        if train_window_days <= 0 or test_window_days <= 0:
            raise ValueError("window days must be positive")

        self.venue_stack_factory = venue_stack_factory
        self.train_window_days = float(train_window_days)
        self.test_window_days = float(test_window_days)
        self.n_folds = int(n_folds)
        self.mode = mode
        self.env_kwargs = dict(env_kwargs or {})
        self.symbol_id = int(symbol_id)

        self._trades = (
            _load_tape_trades(tape)
            if isinstance(tape, (str, Path))
            else list(tape)
        )
        if not self._trades:
            raise ValueError("WalkForwardRL needs a non-empty tape")

        self._folds = self._build_folds()
        self._metrics: List[dict] = []

    def _build_folds(self) -> List[_Fold]:
        train_ns = int(self.train_window_days * _NS_PER_DAY)
        test_ns = int(self.test_window_days * _NS_PER_DAY)
        first_ts = int(self._trades[0][0])
        last_ts = int(self._trades[-1][0])
        total_ns = last_ts - first_ts
        if total_ns < train_ns + test_ns:
            raise ValueError(
                f"tape spans {total_ns / _NS_PER_DAY:.2f} days; need at "
                f"least train+test = {(train_ns + test_ns) / _NS_PER_DAY:.2f}"
            )

        # Each fold advances by test_ns. Anchored mode pins train start
        # at first_ts; sliding mode advances train start by test_ns too.
        folds: List[_Fold] = []
        for k in range(self.n_folds):
            test_start = first_ts + train_ns + k * test_ns
            test_end = test_start + test_ns
            if test_end > last_ts:
                break
            if self.mode == "anchored":
                train_start = first_ts
            else:
                train_start = first_ts + k * test_ns
            train_end = test_start
            folds.append(
                _Fold(
                    index=k,
                    train_range=(train_start, train_end),
                    test_range=(test_start, test_end),
                )
            )
        if not folds:
            raise ValueError(
                "tape too short to produce a single fold at the configured "
                "window sizes"
            )
        return folds

    def _slice_trades(
        self, lo_ts: int, hi_ts: int
    ) -> List[Tuple[int, float, float, int]]:
        return [t for t in self._trades if lo_ts <= int(t[0]) < hi_ts]

    def _make_env(
        self, sub_trades: Sequence[Tuple[int, float, float, int]]
    ) -> "LrvxTradingEnv":
        stack = self.venue_stack_factory()
        return LrvxTradingEnv.from_venue_stack(
            stack,
            tape=sub_trades,
            symbol_id=self.symbol_id,
            **self.env_kwargs,
        )

    def __iter__(self) -> Any:
        for fold in self._folds:
            train_slice = self._slice_trades(*fold.train_range)
            test_slice = self._slice_trades(*fold.test_range)
            if not train_slice or not test_slice:
                continue
            train_env = self._make_env(train_slice)
            test_env = self._make_env(test_slice)
            yield train_env, test_env

    def evaluate(self, model: Any, test_env: "LrvxTradingEnv") -> dict:
        """Run the model deterministically through one test env and
        return a per-fold metrics dict. The dict shape mirrors the
        supervised walk-forward output so cross-mode aggregations are
        possible."""
        obs, info = test_env.reset(seed=0)
        # With the equity before the first step: that step trades too.
        equities: List[float] = [info["equity_at_mark"]] if "equity_at_mark" in info else []
        rewards: List[float] = []
        total_reward = 0.0
        steps = 0
        terminated = False
        truncated = False
        while not (terminated or truncated):
            action, _ = model.predict(obs, deterministic=True)
            obs, reward, terminated, truncated, info = test_env.step(action)
            total_reward += float(reward)
            rewards.append(float(reward))
            steps += 1
            equity_at_mark = info.get("equity_at_mark", info.get("equity"))
            if equity_at_mark is not None:
                equities.append(float(equity_at_mark))

        if equities:
            start_eq = equities[0]
            end_eq = equities[-1]
            return_pct = (
                (end_eq - start_eq) / start_eq * 100.0 if start_eq != 0 else 0.0
            )
            peak = start_eq
            max_dd = 0.0
            for e in equities:
                peak = max(peak, e)
                dd = (peak - e) / peak if peak > 0 else 0.0
                max_dd = max(max_dd, dd)
        else:
            return_pct = 0.0
            max_dd = 0.0

        # Sharpe is mean / std of the per-step RETURN series (the same
        # `reward`, dollars of equity change per step, that the loop
        # above already produces) -- never of the equity LEVEL. Equity
        # level is dominated by the starting balance, which has nothing
        # to do with how good the strategy is: mixing "mean reward in
        # dollars" with "std of an equity level around ~ starting
        # capital" makes the ratio scale with 1 / starting_capital, so
        # the same strategy on the same tape reports a Sharpe 100x
        # smaller just because the account started with 100x more cash.
        if rewards:
            mean_reward = sum(rewards) / len(rewards)
            variance = sum((r - mean_reward) ** 2 for r in rewards) / len(rewards)
            std = variance ** 0.5
            sharpe = (mean_reward / std) if std > 0 else 0.0
        else:
            sharpe = 0.0

        m = {
            "fold": len(self._metrics),
            "return_pct": return_pct,
            "max_drawdown_pct": max_dd * 100.0,
            "sharpe": sharpe,
            "total_reward": total_reward,
            "steps": steps,
        }
        self._metrics.append(m)
        return m

    def aggregate(self) -> dict:
        if not self._metrics:
            return {
                "n_folds": 0,
                "mean_return_pct": 0.0,
                "std_return_pct": 0.0,
                "sign_match": 0.0,
                "worst_return_pct": 0.0,
                "mean_sharpe": 0.0,
                "mean_max_drawdown_pct": 0.0,
            }
        returns = [m["return_pct"] for m in self._metrics]
        sharpes = [m["sharpe"] for m in self._metrics]
        dds = [m["max_drawdown_pct"] for m in self._metrics]
        n = len(returns)
        mean_r = sum(returns) / n
        var_r = sum((r - mean_r) ** 2 for r in returns) / max(n - 1, 1)
        std_r = var_r ** 0.5
        sign_match = sum(1 for r in returns if r > 0) / n
        worst = min(returns)
        mean_sharpe = sum(sharpes) / n
        mean_dd = sum(dds) / n
        return {
            "n_folds": n,
            "mean_return_pct": mean_r,
            "std_return_pct": std_r,
            "sign_match": sign_match,
            "worst_return_pct": worst,
            "mean_sharpe": mean_sharpe,
            "mean_max_drawdown_pct": mean_dd,
        }


__all__ = [
    "LrvxTradingEnv",
    "ObservationBuilder",
    "ActionDecoder",
    "make_rl_policy",
    "WalkForwardRL",
]

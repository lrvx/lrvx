"""Pluggable execution algorithms (TWAP, VWAP, Iceberg, POV).

The C++ engine carries the state machine; this module preserves the
existing Python class shape (TWAPExecutor / VWAPExecutor /
IcebergExecutor / POVExecutor) so callers do not change. ``step``
calls into the engine, then dispatches the freshly emitted child
orders through the user-supplied ``executor.submit_order`` API.
"""
from __future__ import annotations

from collections import deque
from dataclasses import dataclass
from operator import index
from typing import Any, Deque, List, Optional, Sequence


_VALID_SIDES = {"buy", "sell"}
_VALID_TYPES = {"market", "limit"}


def _validate_side(side: str) -> str:
    s = str(side).lower()
    if s not in _VALID_SIDES:
        raise ValueError(f"side must be one of {_VALID_SIDES}; got {side!r}")
    return s


def _validate_type(t: str) -> str:
    s = str(t).lower()
    if s not in _VALID_TYPES:
        raise ValueError(f"type must be one of {_VALID_TYPES}; got {t!r}")
    return s


def _validate_positive(name: str, value: float) -> None:
    if value <= 0:
        raise ValueError(f"{name} must be positive; got {value}")


@dataclass
class ChildOrder:
    """Record of one slice the algo submitted."""

    order_id: int
    timestamp_ns: int
    qty: float
    price: float
    type: str


def _side_enum(side: str) -> Any:
    from lrvx._lrvx import _ExecSide  # type: ignore[attr-defined]
    return _ExecSide.Buy if side == "buy" else _ExecSide.Sell


def _type_enum(t: str) -> Any:
    from lrvx._lrvx import _ExecOrderType  # type: ignore[attr-defined]
    return _ExecOrderType.Market if t == "market" else _ExecOrderType.Limit


def _drain_pending(native: Any, queue: Deque[ChildOrder], executor: Any,
                   side: str, symbol: int) -> List[ChildOrder]:
    """Pull child orders the engine emitted on the last `step` into `queue`,
    clear the engine buffer, then ship queued orders through the executor.

    Each order is popped as soon as `submit_order` returns so an accepted
    order is never submitted again. If `submit_order` raises, the failing
    order and any orders queued behind it stay at the front of `queue` for
    the next `step`.
    """
    for entry in native.pending():
        queue.append(ChildOrder(
            order_id=int(entry["order_id"]),
            timestamp_ns=int(entry["timestamp_ns"]),
            qty=float(entry["qty"]),
            price=float(entry["price"]),
            type=str(entry["type"]),
        ))
    native.clear_pending()

    out: List[ChildOrder] = []
    while queue:
        rec = queue[0]
        executor.submit_order(
            rec.order_id, side, rec.price, rec.qty,
            type=rec.type, symbol=int(symbol),
        )
        queue.popleft()
        out.append(rec)
    return out


class _AlgoBase:
    """Common Python facade. Subclasses build the native engine
    object in __init__ and route step / fills / observed volume.

    Child orders are numbered from ``first_order_id`` up, each with an id of
    its own, one that is sent again too. Give every algo on an executor a range
    that no other algo and no order of yours reaches.

    ``lot_size`` is the quantity step of the symbol, for example
    ``registry.lot_size(symbol)``. Every child is a whole number of lots, and
    so is their sum: what a child loses to rounding goes into the next one. A
    target that is not a whole number of lots is rounded down to one. None or 0
    says that the symbol has no step: children are whole numbers of 1e-8, the
    unit of the engine, and an exchange with a larger step rejects them all."""

    side: str
    symbol: int
    first_order_id: int
    lot_size: Optional[float]
    _native: Any

    def __init__(self, first_order_id: int, lot_size: Optional[float]) -> None:
        self._queued: Deque[ChildOrder] = deque()
        self.first_order_id = index(first_order_id)
        _validate_positive("first_order_id", self.first_order_id)
        self.lot_size = None if lot_size is None else float(lot_size)

    @property
    def submitted_qty(self) -> float:
        """What has been submitted, without what was reported unfilled."""
        return float(self._native.submitted_qty)

    @property
    def filled_qty(self) -> float:
        return float(self._native.filled_qty)

    @property
    def remaining_qty(self) -> float:
        """What is left to submit, with the part of the target that is less
        than a lot."""
        return float(self._native.remaining_qty)

    def is_done(self) -> bool:
        """Whether nothing is left to submit. The children may still be
        filling: ``filled_qty`` tells how much has."""
        return bool(self._native.is_done()) and not self._queued

    def report_fill(self, qty: float) -> None:
        """Report a fill of a child. What is more than the open children have
        left counts as a late fill."""
        self._native.report_fill(float(qty))

    def report_unfilled(self, qty: float) -> None:
        """Report what a child will not fill: it was rejected or cancelled,
        or it expired. The algo sends that quantity again on a later ``step``,
        a TWAP or a VWAP with its next slice.

        Raises ``ValueError`` when ``qty`` is more than what has been submitted
        and not filled."""
        self._native.report_unfilled(float(qty))

    def report_late_fill(self, qty: float) -> None:
        """Report a fill of a child whose quantity was already reported
        unfilled. The algo sends that much less. In ``report_fill`` it would
        count for a child that is still open, and the algo would send more than
        the target.

        Raises ``ValueError`` when ``qty`` is more than what was reported
        unfilled."""
        self._native.report_late_fill(float(qty))

    def step(self, now_ns: int, executor: Any) -> List[ChildOrder]:
        self._native.step(int(now_ns))
        return _drain_pending(
            self._native, self._queued, executor, self.side, self.symbol,
        )


class TWAPExecutor(_AlgoBase):
    """Equal slices, one every ``duration_ns // slice_count``.

    ``start_time_ns`` is when the first slice is due; 0, the default, means
    the ``now_ns`` of the first ``step``. A ``step`` that comes late submits
    every slice due by then.
    """

    def __init__(
        self,
        target_qty: float,
        side: str,
        symbol: int,
        type: str = "market",
        price: float = 0.0,
        duration_ns: int = 0,
        slice_count: int = 0,
        start_time_ns: int = 0,
        *,
        first_order_id: int,
        lot_size: Optional[float],
    ) -> None:
        from lrvx._lrvx import _TWAPExecutorNative  # type: ignore[attr-defined]
        super().__init__(first_order_id, lot_size)
        self.target_qty = float(target_qty)
        self.side = _validate_side(side)
        self.symbol = int(symbol)
        self.type = _validate_type(type)
        self.price = float(price)
        self.duration_ns = int(duration_ns)
        self.slice_count = int(slice_count)
        self.start_time_ns = int(start_time_ns)
        self._native = _TWAPExecutorNative(
            target_qty=self.target_qty,
            side=_side_enum(self.side),
            symbol=self.symbol,
            type=_type_enum(self.type),
            limit_price=self.price,
            duration_ns=self.duration_ns,
            slice_count=self.slice_count,
            start_time_ns=self.start_time_ns,
            first_order_id=self.first_order_id,
            lot_size=self.lot_size or 0.0,
        )

    @property
    def slice_interval_ns(self) -> int:
        return int(self.duration_ns // self.slice_count) if self.slice_count else 0

    @property
    def slice_size(self) -> float:
        """The average slice: slices differ by up to a lot."""
        return self.target_qty / self.slice_count if self.slice_count else 0.0


class VWAPExecutor(_AlgoBase):
    """Slices in proportion to the volume of ``volume_curve``, pairs of a time
    and a volume. Each goes out at the time of its pair. The times must not
    decrease."""

    def __init__(
        self,
        target_qty: float,
        side: str,
        symbol: int,
        type: str = "market",
        price: float = 0.0,
        volume_curve: Optional[Sequence[tuple]] = None,
        *,
        first_order_id: int,
        lot_size: Optional[float],
    ) -> None:
        from lrvx._lrvx import _VWAPExecutorNative  # type: ignore[attr-defined]
        super().__init__(first_order_id, lot_size)
        self.target_qty = float(target_qty)
        self.side = _validate_side(side)
        self.symbol = int(symbol)
        self.type = _validate_type(type)
        self.price = float(price)
        self.volume_curve = list(volume_curve or [])
        self._native = _VWAPExecutorNative(
            target_qty=self.target_qty,
            side=_side_enum(self.side),
            symbol=self.symbol,
            type=_type_enum(self.type),
            limit_price=self.price,
            volume_curve=[(int(ts), float(v)) for ts, v in self.volume_curve],
            first_order_id=self.first_order_id,
            lot_size=self.lot_size or 0.0,
        )


class IcebergExecutor(_AlgoBase):
    def __init__(
        self,
        target_qty: float,
        side: str,
        symbol: int,
        type: str = "market",
        price: float = 0.0,
        visible_qty: float = 0.0,
        *,
        first_order_id: int,
        lot_size: Optional[float],
    ) -> None:
        from lrvx._lrvx import _IcebergExecutorNative  # type: ignore[attr-defined]
        super().__init__(first_order_id, lot_size)
        self.target_qty = float(target_qty)
        self.side = _validate_side(side)
        self.symbol = int(symbol)
        self.type = _validate_type(type)
        self.price = float(price)
        self.visible_qty = float(visible_qty)
        self._native = _IcebergExecutorNative(
            target_qty=self.target_qty,
            side=_side_enum(self.side),
            symbol=self.symbol,
            type=_type_enum(self.type),
            limit_price=self.price,
            visible_qty=self.visible_qty,
            first_order_id=self.first_order_id,
            lot_size=self.lot_size or 0.0,
        )


class POVExecutor(_AlgoBase):
    def __init__(
        self,
        target_qty: float,
        side: str,
        symbol: int,
        type: str = "market",
        price: float = 0.0,
        participation_rate: float = 0.0,
        min_slice_qty: float = 0.0,
        *,
        first_order_id: int,
        lot_size: Optional[float],
    ) -> None:
        from lrvx._lrvx import _POVExecutorNative  # type: ignore[attr-defined]
        super().__init__(first_order_id, lot_size)
        self.target_qty = float(target_qty)
        self.side = _validate_side(side)
        self.symbol = int(symbol)
        self.type = _validate_type(type)
        self.price = float(price)
        self.participation_rate = float(participation_rate)
        self.min_slice_qty = float(min_slice_qty)
        self._native = _POVExecutorNative(
            target_qty=self.target_qty,
            side=_side_enum(self.side),
            symbol=self.symbol,
            type=_type_enum(self.type),
            limit_price=self.price,
            participation_rate=self.participation_rate,
            min_slice_qty=self.min_slice_qty,
            first_order_id=self.first_order_id,
            lot_size=self.lot_size or 0.0,
        )

    def observe_volume(self, qty: float) -> None:
        self._native.observe_volume(float(qty))


__all__ = [
    "ChildOrder",
    "TWAPExecutor",
    "VWAPExecutor",
    "IcebergExecutor",
    "POVExecutor",
]

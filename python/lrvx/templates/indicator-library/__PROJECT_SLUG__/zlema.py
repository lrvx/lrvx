"""Zero-Lag Exponential Moving Average (ZLEMA).

Reference: Ehlers, J. F. (2002). "Zero-Lag (well, Almost)."

ZLEMA reduces the lag of a standard EMA by feeding the EMA a phase-
corrected sample ``error = price + (price - price[lag])`` where
``lag = (period - 1) / 2``. The corrected sample compensates for the
EMA's average lag, producing a smoothed line that tracks turns more
closely than EMA at the same period.

Streaming contract — single ``update(price)`` call per new sample,
``None`` for the first ``lag`` samples, then a value.
"""
from __future__ import annotations

from collections import deque


class ZLEMA:
    """Streaming Zero-Lag EMA.

    Parameters
    ----------
    period:
        EMA period in samples. Must be >= 2.

    Examples
    --------
    >>> z = ZLEMA(10)
    >>> for price in (100, 101, 102, 103):
    ...     out = z.update(price)
    >>> z.ready  # the lag is 4, so the fifth sample gives the first value
    False
    >>> z.update(104)
    108.0
    """

    __slots__ = ("_alpha", "_buf", "_lag", "_value", "period")

    def __init__(self, period: int):
        if period < 2:
            raise ValueError(f"ZLEMA period must be >= 2 (got {period})")
        self.period: int = int(period)
        self._lag: int = (self.period - 1) // 2
        self._alpha: float = 2.0 / (self.period + 1)
        # The last lag + 1 prices, oldest first: index 0 is the lagged
        # price for the error correction.
        self._buf: deque[float] = deque(maxlen=self._lag + 1)
        self._value: float | None = None

    def update(self, price: float) -> float | None:
        self._buf.append(float(price))
        if len(self._buf) <= self._lag:
            return None
        lagged = self._buf[0]
        corrected = 2.0 * price - lagged
        if self._value is None:
            self._value = corrected
        else:
            self._value = self._alpha * corrected + (1.0 - self._alpha) * self._value
        return self._value

    @property
    def ready(self) -> bool:
        return self._value is not None

    @property
    def value(self) -> float | None:
        return self._value

    def reset(self) -> None:
        self._buf.clear()
        self._value = None

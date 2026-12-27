"""Range checks for the prices and quantities the importers read.

``float()`` accepts ``nan``, ``inf`` and negative numbers. The tape
stores a price or a quantity as a signed 64-bit integer with 8 decimals,
which holds none of the first two. The row parsers pass every number
through one of these functions. Both raise ``ValueError``, so a row with
such a number is counted as invalid like one that does not parse.
"""
from __future__ import annotations

# The tape's integers per 1.0, and the first one that no longer fits.
_SCALE = 1e8
_RAW_END = 2.0 ** 63


def positive(value: float) -> float:
    """Return ``value`` if the tape can hold it as a number above zero.
    One that rounds to zero there is refused like zero itself."""
    # Every comparison with NaN is false.
    if 0.5 <= value * _SCALE < _RAW_END:
        return value
    raise ValueError(f"{value!r} is not a price or quantity above zero "
                     "that fits the tape")


def not_negative(value: float) -> float:
    """Return ``value`` if the tape can hold it as zero or more."""
    if 0.0 <= value * _SCALE < _RAW_END:
        return value
    raise ValueError(f"{value!r} is not a quantity of zero or more "
                     "that fits the tape")

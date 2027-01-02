"""Latency models for backtest realism.

Phase 1 sampling primitive backed by the C++ engine. The four
distributions and the LatencySample struct live in
``lrvx._lrvx`` (compiled extension); this module re-exports them
so ``lrvx.latency_models.GaussianLatency`` keeps working unchanged.

Each model samples three independent components in nanoseconds:
``feed`` (event arrival -> engine), ``order`` (engine submit ->
exchange), and ``fill`` (exchange match -> engine notification). The
user app pulls samples and applies them to its observed timestamps
before feeding orders into ``lrvx.SimulatedExecutor``.

``RecordedLatency`` takes the delays of records and reports from the
tape and is for ``lrvx.BacktestRunner(strategy_time="receive")`` only.
"""
from __future__ import annotations

from typing import Optional, Sequence

from lrvx._lrvx import (
    ConstantLatency,
    EmpiricalLatency,
    ExponentialLatency,
    GaussianLatency,
    LatencyModel,
    LatencySample,
    RecordedLatency,
)


def calibrate_from_samples(
    *,
    feed_samples: Sequence[int],
    order_samples: Sequence[int],
    fill_samples: Sequence[int],
    seed: Optional[int] = None,
) -> EmpiricalLatency:
    """Wrap measured arrays into an ``EmpiricalLatency``."""
    return EmpiricalLatency(
        feed_samples=list(feed_samples),
        order_samples=list(order_samples),
        fill_samples=list(fill_samples),
        seed=int(seed) if seed is not None else 0,
    )


__all__ = [
    "LatencyModel",
    "LatencySample",
    "ConstantLatency",
    "GaussianLatency",
    "ExponentialLatency",
    "EmpiricalLatency",
    "RecordedLatency",
    "calibrate_from_samples",
]

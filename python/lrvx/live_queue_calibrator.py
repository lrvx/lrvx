"""LiveQueuePositionEstimator calibration toolkit.

`LiveQueuePositionEstimator` (from `lrvx`) carries two
tunable knobs that govern how its `confidence` value drifts: a
`half_life_ns` (time decay) and a `shrink_factor` (per-event
proportional-shrink penalty). Both have sensible defaults (60s,
0.85), but the right values depend on the venue's order-flow
characteristics. Without calibration, `confidence` is a vibe
metric.

This module fits those two knobs against ground-truth samples and
returns a `CalibrationResult` that can be applied back to the
estimator (or exported as JSON for production use).

Two ground-truth sources are supported:

1. **Venue-published queue position** — pass `(estimator_value,
   ground_truth)` pairs via `record_sample`.
2. **Test-order roundtrip** — `TestOrderHelper` ties an order's
   sim-fill timing to the predicted queue depth at submit. Use
   this when no venue-published source is available.

Calibration is offline-fit only. For continuous online calibration
file a follow-up.
"""

from __future__ import annotations

import json
import math
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import List, Optional

# What the estimator starts with. A knob the samples say nothing about stays
# there: the half-life without elapsed time, the factor without shrink events,
# and both when every such sample has an estimate of zero.
_DEFAULT_HALF_LIFE_NS = 60_000_000_000
_DEFAULT_SHRINK = 0.85

_LN2 = math.log(2)


@dataclass
class CalibrationResult:
    """Fitted half-life + shrink-factor with residual diagnostics.

    A ``half_life_ns`` of 0 means no decay with time, as it does for
    ``set_confidence_half_life_ns``."""

    half_life_ns: int
    shrink_factor: float
    residual_rmse: float
    sample_count: int

    def to_dict(self) -> dict:
        return asdict(self)

    def to_json(self) -> str:
        return json.dumps(self.to_dict(), indent=2)

    @classmethod
    def from_dict(cls, d: dict) -> "CalibrationResult":
        return cls(
            half_life_ns=int(d["half_life_ns"]),
            shrink_factor=float(d["shrink_factor"]),
            residual_rmse=float(d["residual_rmse"]),
            sample_count=int(d["sample_count"]),
        )


def _half_life_ns(rate_per_ns: float) -> int:
    """The half-life of a decay, at least 1ms. 0, no decay, when it is longer
    than an int64 of nanoseconds."""
    half_life = _LN2 / rate_per_ns if rate_per_ns > 0 else math.inf
    return max(round(half_life), 1_000_000) if half_life < 2 ** 63 else 0


@dataclass
class _Sample:
    order_id: int
    estimator_value: float
    ground_truth: float
    elapsed_ns: int
    shrink_events: int


class TestOrderHelper:
    """Tie a known-size test order to its sim-fill outcome.

    Records the estimator's queue-ahead prediction at submit and
    the actual fill outcome later, then registers a calibration
    sample on the parent calibrator.
    """

    def __init__(self, calibrator: "LiveQueueCalibrator", symbol: int, size: float):
        self._calibrator = calibrator
        self._symbol = symbol
        self._size = size
        self._order_id: Optional[int] = None
        self._predicted_ahead: Optional[float] = None
        self._submit_ns: Optional[int] = None

    def place(self, order_id: int, price: float, predicted_ahead: float,
              submit_ns: int) -> None:
        """Record the estimator's prediction at submit time."""
        self._order_id = order_id
        self._predicted_ahead = predicted_ahead
        self._submit_ns = submit_ns

    def record_outcome(self, filled_at_ns: int, fill_qty: float,
                       observed_ahead_at_fill: float) -> None:
        """Match prediction to ground truth observed at fill.

        `observed_ahead_at_fill` is the queue-ahead the test order
        actually experienced (derived from the cumulative volume
        traded at the level between submit and fill). The
        difference between this and the prediction is the
        miscalibration residual the fit minimises.
        """
        if self._order_id is None or self._predicted_ahead is None or self._submit_ns is None:
            raise RuntimeError("TestOrderHelper.place must be called before record_outcome")
        elapsed = max(0, int(filled_at_ns) - int(self._submit_ns))
        self._calibrator.record_sample(
            order_id=self._order_id,
            estimator_value=float(self._predicted_ahead),
            ground_truth=float(observed_ahead_at_fill),
            elapsed_ns=elapsed,
        )


class LiveQueueCalibrator:
    """Fits half-life + shrink-factor for LiveQueuePositionEstimator.

    The model is intentionally simple: each sample carries an
    estimator value, a ground-truth value, an elapsed time since
    submit, and (optionally) the number of proportional-shrink
    events that fed into the estimate. `fit()` finds the
    `(half_life_ns, shrink_factor)` with the smallest RMS residual
    between estimator and ground truth: on a small grid by default,
    continuously with scipy when it is installed.
    """

    def __init__(self, estimator: Optional[object] = None):
        self._estimator = estimator
        self._samples: List[_Sample] = []
        self._latest: Optional[CalibrationResult] = None

    def record_sample(self, order_id: int, estimator_value: float,
                      ground_truth: float, elapsed_ns: int = 0,
                      shrink_events: int = 0) -> None:
        """Record a single calibration sample."""
        self._samples.append(_Sample(
            order_id=int(order_id),
            estimator_value=float(estimator_value),
            ground_truth=float(ground_truth),
            elapsed_ns=int(elapsed_ns),
            shrink_events=int(shrink_events),
        ))

    def test_order_helper(self, symbol: int, size: float) -> TestOrderHelper:
        return TestOrderHelper(self, symbol, size)

    def sample_count(self) -> int:
        return len(self._samples)

    def clear(self) -> None:
        self._samples.clear()
        self._latest = None

    def fit(self,
            half_life_grid_ns: Optional[List[int]] = None,
            shrink_grid: Optional[List[float]] = None,
            method: str = "grid") -> CalibrationResult:
        """Minimise RMS residual against the recorded samples.

        method:
          - "grid" (default): scan a small fixed grid. Cheap, no extra
            dependencies, but the result lands on a grid point.
          - "scipy": continuous least squares from the best grid
            point. Requires scipy (lazy import — clear error if
            missing). Its RMSE is never above that of the grid.
          - "analytical": closed-form least squares in log-space when
            all samples share the same shrink_events count. Raises
            with guidance when the precondition does not hold.

        Default grid covers 10s..600s half-life and 0.5..0.99 shrink
        factor. Pass custom grids to refine around a fit found in
        an earlier pass.

        Samples without elapsed time leave the half-life at its
        default of 60s, samples without shrink events leave the shrink
        factor at 0.85. A sample with an `estimator_value` of zero says
        nothing about either.
        """
        if not self._samples:
            raise RuntimeError("no samples recorded; call record_sample first")

        if method == "grid":
            fitted = self._fit_grid(half_life_grid_ns, shrink_grid)
        elif method == "scipy":
            fitted = self._fit_scipy(half_life_grid_ns, shrink_grid)
        elif method == "analytical":
            fitted = self._fit_analytical()
        else:
            raise ValueError(
                f"unknown fit method {method!r}; expected 'grid', 'scipy', or 'analytical'"
            )
        self._latest = fitted
        return fitted

    def _telling(self) -> List[_Sample]:
        """The samples whose residual depends on the knobs."""
        return [s for s in self._samples if s.estimator_value != 0]

    def _fit_grid(self, half_life_grid_ns: Optional[List[int]],
                  shrink_grid: Optional[List[float]]) -> CalibrationResult:
        if half_life_grid_ns is None:
            half_life_grid_ns = [
                10_000_000_000,   # 10s
                30_000_000_000,   # 30s
                60_000_000_000,   # 60s
                120_000_000_000,  # 2m
                300_000_000_000,  # 5m
                600_000_000_000,  # 10m
            ]
        if shrink_grid is None:
            shrink_grid = [0.50, 0.60, 0.70, 0.80, 0.85, 0.90, 0.95, 0.99]
        if len(half_life_grid_ns) == 0 or len(shrink_grid) == 0:
            raise ValueError("half_life_grid_ns and shrink_grid need at least one value each")
        if all(s.elapsed_ns <= 0 for s in self._telling()):
            half_life_grid_ns = [_DEFAULT_HALF_LIFE_NS]
        if all(s.shrink_events <= 0 for s in self._telling()):
            shrink_grid = [_DEFAULT_SHRINK]

        return min((self._scored(hl, sf) for hl in half_life_grid_ns for sf in shrink_grid),
                   key=lambda fitted: fitted.residual_rmse)

    def _fit_scipy(self, half_life_grid_ns: Optional[List[int]],
                   shrink_grid: Optional[List[float]]) -> CalibrationResult:
        try:
            from scipy.optimize import least_squares  # type: ignore
        except ImportError as exc:
            raise ImportError(
                "scipy is required for fit(method='scipy'). "
                "Install with: pip install scipy"
            ) from exc

        grid_best = self._fit_grid(half_life_grid_ns, shrink_grid)

        # est * exp(-rate * elapsed / longest - loss * events): both unknowns
        # are around one, and zero is no decay and no loss.
        longest = max((s.elapsed_ns for s in self._telling() if s.elapsed_ns > 0), default=0)
        most_events = max((s.shrink_events for s in self._telling() if s.shrink_events > 0),
                          default=0)
        scale = max(abs(s.estimator_value) for s in self._samples) or 1.0

        def residuals(rate=0.0, loss=0.0):
            return [
                (s.estimator_value * math.exp(-rate * max(0, s.elapsed_ns) / (longest or 1)
                                              - loss * max(0, s.shrink_events))
                 - s.ground_truth) / scale
                for s in self._samples
            ]

        def scored(rate=0.0, loss=0.0):
            return self._scored(
                _half_life_ns(rate / longest) if longest else _DEFAULT_HALF_LIFE_NS,
                math.exp(-loss) if most_events else _DEFAULT_SHRINK)

        # A knob the samples say nothing about is not searched for.
        start = {}
        if longest:
            start["rate"] = (_LN2 * longest / grid_best.half_life_ns
                             if grid_best.half_life_ns > 0 else 0.0)
        if most_events:
            start["loss"] = -math.log(min(1.0, max(1e-6, grid_best.shrink_factor)))

        # The search never lands on its bounds, so zero gets a turn of its own.
        fits = [grid_best, scored()]
        for free in [["rate"], ["loss"], ["rate", "loss"]]:
            if not start.keys() >= set(free):
                continue
            found = least_squares(
                lambda x: residuals(**dict(zip(free, x))), [start[name] for name in free],
                bounds=(0.0, math.inf), ftol=1e-14, xtol=1e-14, gtol=1e-14)
            fits.append(scored(**dict(zip(free, map(float, found.x)))))
        return min(fits, key=lambda result: result.residual_rmse)

    def _fit_analytical(self) -> CalibrationResult:
        """Closed-form fit when every sample shares the same shrink_events.

        log(ground_truth / estimator_value) is then a line over the elapsed
        time: its slope is the decay, its value at zero the shrink penalty.
        """
        events = max(0, self._samples[0].shrink_events)
        if any(max(0, s.shrink_events) != events for s in self._samples):
            raise ValueError(
                "analytical fit requires every sample to share the same "
                "shrink_events; got varied counts. Use method='grid' "
                "or method='scipy' instead."
            )
        rows = [(float(max(0, s.elapsed_ns)), math.log(s.ground_truth / s.estimator_value))
                for s in self._samples if s.estimator_value > 0 and s.ground_truth > 0]
        if not rows:
            raise ValueError(
                "analytical fit needs samples with estimator_value and "
                "ground_truth above zero; got none. Use method='grid' "
                "or method='scipy' instead."
            )

        mean_x = sum(x for x, _ in rows) / len(rows)
        mean_y = sum(y for _, y in rows) / len(rows)
        longest = max(x for x, _ in rows)
        one_time = longest == min(x for x, _ in rows)
        spread = 0.0 if one_time else sum((x - mean_x) ** 2 for x, _ in rows)
        if events > 0 and longest > 0 and one_time:
            raise ValueError(
                "analytical fit cannot tell the decay from the shrink "
                "penalty: every sample has the same elapsed_ns. Record "
                "samples at different times or use method='grid'."
            )

        slope = 0.0
        penalty = 0.0
        if events > 0:
            slope = sum((x - mean_x) * (y - mean_y) for x, y in rows) / spread if spread else 0.0
            if slope > 0:
                slope = 0.0
            penalty = mean_y - slope * mean_x
        if penalty >= 0:
            # Without shrink events, or with a factor that cannot be above one,
            # the line starts at zero.
            penalty = 0.0
            squares = sum(x * x for x, _ in rows)
            slope = min(0.0, sum(x * y for x, y in rows) / squares) if squares else 0.0

        return self._scored(
            _half_life_ns(-slope) if longest > 0 else _DEFAULT_HALF_LIFE_NS,
            math.exp(penalty / events) if events > 0 else _DEFAULT_SHRINK)

    def _scored(self, half_life_ns: int, shrink_factor: float) -> CalibrationResult:
        return CalibrationResult(
            half_life_ns=int(half_life_ns),
            shrink_factor=float(shrink_factor),
            residual_rmse=self._rmse_for(int(half_life_ns), float(shrink_factor)),
            sample_count=len(self._samples),
        )

    def _rmse_for(self, half_life_ns: int, shrink_factor: float) -> float:
        """Score one (half_life, shrink) pair against the recorded samples.

        Adjusts the estimator's reported value by:
        - 0.5^(elapsed/half_life) confidence decay
        - shrink_factor^shrink_events compounding penalty
        Then compares to ground truth and returns RMS residual.
        """
        sq_sum = 0.0
        for s in self._samples:
            decay = 1.0
            if half_life_ns > 0 and s.elapsed_ns > 0:
                decay = 0.5 ** (float(s.elapsed_ns) / float(half_life_ns))
            shrink_penalty = shrink_factor ** max(0, s.shrink_events)
            adjusted = s.estimator_value * decay * shrink_penalty
            residual = adjusted - s.ground_truth
            sq_sum += residual * residual
        return math.sqrt(sq_sum / max(1, len(self._samples)))

    def export(self, path: Path | str) -> None:
        """Write the latest fit to disk as JSON. Without one, `fit()` runs first."""
        result = self._latest or self.fit()
        Path(path).write_text(result.to_json(), encoding="utf-8")

    @staticmethod
    def load(path: Path | str) -> CalibrationResult:
        return CalibrationResult.from_dict(json.loads(Path(path).read_text(encoding="utf-8")))

    def apply(self, result: CalibrationResult) -> None:
        """Apply a fitted result to the estimator passed at construction.

        No-op when no estimator was attached (research-only mode).
        """
        if self._estimator is None:
            return
        if hasattr(self._estimator, "set_confidence_half_life_ns"):
            self._estimator.set_confidence_half_life_ns(int(result.half_life_ns))
        if hasattr(self._estimator, "set_shrink_attribution_factor"):
            self._estimator.set_shrink_attribution_factor(float(result.shrink_factor))


__all__ = ["LiveQueueCalibrator", "CalibrationResult", "TestOrderHelper"]

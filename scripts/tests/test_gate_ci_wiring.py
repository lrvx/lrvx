"""The gates only gate what CI actually runs."""

from __future__ import annotations

from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CI = REPO / ".github" / "workflows" / "ci.yml"


def test_ci_runs_the_gate_tests():
    """These tests are the only thing holding the gates honest, so they have
    to run somewhere other than a developer's laptop."""
    assert "scripts/tests" in CI.read_text(), \
        "add a step running `pytest scripts/tests -q`"

"""
python/tests/test_pool_tape.py — replay a recorded DEX pool history.

A pool-state tape is a delta log; the pool state is derived by replaying the deltas
through the exact curve. Build a tape, replay it, and the reconstruction matches the
C++ replay with zero drift. Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_pool_tape.py
"""

import os
import sys

import pytest

build_dir = os.path.join(os.path.dirname(__file__), "..", "..", "build", "python")
sys.path.insert(0, os.path.abspath(build_dir))

import lrvx  # noqa: E402


def main():
    r0, r1 = 1000 * 10**18, 2000 * 10**18

    # Final reserves after the two swaps, from the exact curve (what the closing
    # checkpoint must match).
    ref = lrvx.AmmCurve.constant_product(r0, r1, 997, 1000)
    ref.apply_swap(0, 1, 5 * 10**18)
    ref.apply_swap(1, 0, 3 * 10**18)
    f0, f1 = ref.balances()[0], ref.balances()[1]

    tape = lrvx.PoolTape()
    tape.descriptor_constant_product(997, 1000, 18, 18)
    tape.checkpoint(100, r0, r1)
    tape.swap(200, True, 5 * 10**18)   # base in
    tape.swap(300, False, 3 * 10**18)  # quote in
    tape.checkpoint(400, f0, f1)       # matches -> no drift

    replay = tape.replay(0, 1, 18, 18)
    assert replay.drift_count() == 0, "no drift on a matching tape"
    assert replay.trade_count() == 2
    curve = replay.curve()
    assert curve.balances()[0] == f0 and curve.balances()[1] == f1, "reconstructed to the wei"

    # A mismatched closing checkpoint is caught as drift.
    bad = lrvx.PoolTape()
    bad.descriptor_constant_product(997, 1000, 18, 18)
    bad.checkpoint(100, r0, r1)
    bad.swap(200, True, 5 * 10**18)
    bad.checkpoint(300, r0, r1)  # unchanged -> disagrees with the swap
    assert bad.replay().drift_count() == 1, "mismatched checkpoint is drift"

    print("test_pool_tape: OK (replay reconstructs to the wei, drift detection)")


def test_checkpoint_shape():
    tape = lrvx.PoolTape()
    tape.descriptor_constant_product(997, 1000, 18, 6)
    with pytest.raises(ValueError, match="Use checkpoint "):
        tape.checkpoint_clmm(1, 2**96, 10**22, [])
    tape.checkpoint(2, 10**21, 2 * 10**12)
    replay = tape.replay(0, 1, 18, 6)
    assert replay.curve().balances() == [10**21, 2 * 10**12]
    assert replay.drift_count() == 0


def test_swap_before_checkpoint():
    tape = lrvx.PoolTape()
    tape.descriptor_constant_product(997, 1000, 18, 6)
    tape.swap(1, True, 10**18)
    tape.checkpoint(2, 10**21, 2 * 10**12)
    replay = tape.replay(0, 1, 18, 6)
    assert replay.trade_count() == replay.drift_count() == 0
    assert replay.skipped_count() == 1


def test_descriptor_and_replay_validation():
    tape = lrvx.PoolTape()
    with pytest.raises(ValueError, match="descriptor_constant_product"):
        tape.checkpoint(1, 100, 200)
    with pytest.raises(ValueError, match="descriptor_clmm"):
        tape.checkpoint_clmm(1, 2**96, 10**22, [])
    tape.descriptor_raydium_cp(2500, 0, True, 18, 18)
    with pytest.raises(ValueError, match="2, 3 or 4"):
        tape.descriptor_clmm(6, 3000, 18, 6)
    tape.checkpoint(2, 10**21, 2 * 10**21)
    for pair in [(5, 1), (0, 2), (1, 1), (-1, 1)]:
        with pytest.raises(ValueError, match=f"{pair[0]}, {pair[1]}"):
            tape.replay(*pair)
    assert tape.replay().curve().balances() == [10**21, 2 * 10**21]


@pytest.mark.parametrize("venue", [2, 3, 4])
def test_clmm_checkpoint(venue):
    tape = lrvx.PoolTape()
    tape.descriptor_clmm(venue, 3000, 18, 18)
    with pytest.raises(ValueError, match="Use checkpoint_clmm"):
        tape.checkpoint(1, 100, 200)
    tape.checkpoint_clmm(2, 2**96 if venue == 2 else 2**64, 10**22, [])
    assert tape.replay().drift_count() == 0


def test_main() -> None:
    """Entry point pytest can collect.

    Everything in this file lives in main(), which used to run only
    under __main__ -- so `pytest python/tests` executed none of it.
    CI invoked the file by name, and when that named step went away
    the coverage would have gone with it.
    """
    main()


if __name__ == "__main__":
    main()

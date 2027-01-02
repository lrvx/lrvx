"""A run that raises closes its trace. Left open, the trace was written when
the garbage collector came to it: into a directory that was gone by then, with
an error in the log of whatever ran at that moment."""
from __future__ import annotations

import gc
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
from lrvx import bundle, tape  # noqa: E402
from support.bundle_traces import TWO_ROUND_TRIPS, repack, two_fill_trace  # noqa: E402

NO_STRATEGY = TWO_ROUND_TRIPS.replace("self._seen = 0", "raise ValueError('the run')")

RUNS = pytest.mark.parametrize("run", [
    bundle._run_in_backtest_session, bundle._run_strategy_against_tape])


@pytest.fixture
def packed(tmp_path):
    return two_fill_trace(tmp_path)[0]


@pytest.fixture(params=["at start", "after the last trade"])
def broken(request, packed, tmp_path, monkeypatch):
    """The inputs of a run that raises ``ValueError('the run')``, and how many
    signals, order events and fills it has made by then."""
    if request.param == "at start":
        (tmp_path / "strategy.py").write_text(NO_STRATEGY)
        return tmp_path / "strategy.py", tmp_path / "tape", 0
    replay = tape.replay_tape

    def replay_and_raise(*args, **kwargs):
        replay(*args, **kwargs)
        raise ValueError("the run")

    monkeypatch.setattr(tape, "replay_tape", replay_and_raise)
    return tmp_path / "strategy.py", tmp_path / "tape", 2


@pytest.fixture
def later_log():
    """Call it for what the log gets when the garbage is collected, with no
    collection before that."""
    lines = []

    def collect():
        lrvx.set_log_callback(lambda level, message: lines.append(message))
        gc.collect()
        return lines

    gc.collect()
    gc.disable()
    yield collect
    lrvx.set_log_callback(None)
    gc.enable()


@RUNS
def test_the_trace_is_complete_when_the_run_raises(tmp_path, later_log, broken, run):
    strategy, tape_dir, records = broken
    with pytest.raises(ValueError, match="the run"):
        run(strategy, tape_dir, lrvxrun_out=tmp_path / "trace")
    reader = lrvx.TraceReader(str(tmp_path / "trace"))
    assert len(reader.read_all_signals()) == records
    assert len(reader.read_all_order_events()) == records
    assert len(reader.read_all_fills()) == records


@RUNS
def test_the_error_of_the_run_comes_out_when_closing_fails_too(
        tmp_path, monkeypatch, broken, run):
    strategy, tape_dir, _ = broken
    closed = _closing_fails(monkeypatch)
    with pytest.raises(ValueError, match="the run"):
        run(strategy, tape_dir, lrvxrun_out=tmp_path / "trace")
    assert len(closed) == 1


@RUNS
def test_a_failed_close_after_a_good_run_is_raised(tmp_path, monkeypatch, packed, run):
    _closing_fails(monkeypatch)
    with pytest.raises(RuntimeError, match="disk full"):
        run(tmp_path / "strategy.py", tmp_path / "tape", lrvxrun_out=tmp_path / "trace")


def _closing_fails(monkeypatch) -> list:
    closed = []
    close = lrvx.TraceRecorder.close

    def fail(self):
        close(self)
        closed.append(self)
        raise RuntimeError("disk full")

    monkeypatch.setattr(lrvx.TraceRecorder, "close", fail)
    return closed


def test_pack_logs_nothing_later(tmp_path, later_log, broken):
    strategy, tape_dir, _ = broken
    with pytest.raises(ValueError, match="the run"):
        bundle.pack_bundle(strategy=strategy, tape=tape_dir, output=tmp_path / "no.tar")
    assert later_log() == []


@pytest.mark.parametrize("session", [True, False], ids=["packed now", "packed before"])
@pytest.mark.filterwarnings("ignore::lrvx.bundle.BundleTrustWarning")
def test_replay_logs_nothing_later(tmp_path, packed, later_log, broken, session):
    path = repack(packed, tmp_path / "raises.tar", strategy=broken[0].read_text(),
                  manifest=lambda m: m.update(backtest_session=session))
    with pytest.raises(ValueError, match="the run"):
        bundle.replay_bundle(path)
    assert later_log() == []


@pytest.mark.parametrize("session", [True, False], ids=["packed now", "packed before"])
@pytest.mark.filterwarnings("ignore::lrvx.bundle.BundleTrustWarning")
def test_a_record_that_cannot_be_written_closes_the_trace(
        tmp_path, packed, monkeypatch, later_log, session):
    def refuse(self, *args, **kwargs):
        raise OSError("no room")

    path = repack(packed, tmp_path / "other.tar",
                  manifest=lambda m: m.update(backtest_session=session))
    monkeypatch.setattr(lrvx.TraceRecorder, "write_order_event", refuse)
    with pytest.raises(RuntimeError, match="no room"):
        bundle.replay_bundle(path)
    assert later_log() == []

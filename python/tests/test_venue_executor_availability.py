"""``VenueExecutor.set_venue_availability``: the executor reads the schedule for as
long as it runs, whatever the caller still holds.
"""
from __future__ import annotations

import gc
import weakref
from collections.abc import Callable

import pytest

import lrvx

MS = 1_000_000


def stack() -> lrvx.VenueStack:
    return lrvx.VenueStack.binance_um_futures(account_id=1, equity=100_000.0)


def outage() -> lrvx.VenueAvailability:
    schedule = lrvx.VenueAvailability()
    schedule.schedule_outage(2 * MS, 2 * MS, "hold")
    return schedule


def fills(venue: lrvx.VenueStack) -> list[int]:
    """How many of the orders sent at 1, 3 and 5 ms have filled after each."""
    # Takes the memory of a schedule that is gone.
    others = [lrvx.VenueAvailability() for _ in range(1000)]
    executor = venue.executor()
    executor.on_trade(1, 100.0, True)
    counts = []
    for order, ms in enumerate((1, 3, 5), start=1):
        venue.clock().advance_to(ms * MS)
        executor.submit_order(order, "buy", 0.0, 1.0, type="market", symbol=1)
        executor.on_trade(1, 100.0, True)
        counts.append(executor.fill_count)
    del others
    return counts


def given_and_dropped(venue: lrvx.VenueStack) -> None:
    executor = venue.executor()
    executor.set_venue_availability(outage())
    del executor


def through_a_passing_executor(venue: lrvx.VenueStack) -> None:
    venue.executor().set_venue_availability(outage())


def of_a_stack_that_is_gone(venue: lrvx.VenueStack) -> None:
    other = stack()
    other.venue().schedule_outage(2 * MS, 2 * MS, "hold")
    venue.executor().set_venue_availability(other.venue())


@pytest.mark.parametrize("give", [given_and_dropped, through_a_passing_executor,
                                  of_a_stack_that_is_gone])
def test_the_executor_keeps_the_schedule_it_was_given(give: Callable) -> None:
    venue = stack()
    give(venue)
    gc.collect()
    assert fills(venue) == [1, 1, 3], "the order sent while the venue was down waits"


def test_none_takes_the_schedule_away() -> None:
    venue = stack()
    given_and_dropped(venue)
    venue.executor().set_venue_availability(None)
    assert fills(venue) == [1, 2, 3]


def test_the_schedule_of_a_stack() -> None:
    venue = stack()
    schedule = venue.venue()
    assert venue.venue() is schedule
    # Given back to its own executor it keeps nobody alive.
    venue.executor().set_venue_availability(None)
    venue.executor().set_venue_availability(schedule)
    schedule.schedule_outage(2 * MS, 2 * MS, "hold")
    assert fills(venue) == [1, 1, 3]
    alive = weakref.ref(venue)
    del venue
    gc.collect()
    assert alive() is None
    assert not schedule.is_up(3 * MS)

# The order book's tick window

`NLevelOrderBook` holds every level that the feed has sent and not removed, at
any distance from the market. What it does not do is treat them all alike: the
levels near the best price are in a flat array indexed by tick, and the rest are
beside it in a hash table. This page describes where that array sits, when it
moves and grows, and what a level outside it costs.

## The window

Each side of the book has a window: a run of consecutive ticks with one slot
each. A level inside it is a single load, with no tree walk and no search.
`MaxLevels` ticks, rounded up to a power of two, are stored in the book object
itself. Multiply by the tick to get the width in price:

| Levels | Tick | Width of the window of one side |
| ------ | ---- | ------------------------------- |
| 512    | 0.01 | $5.12                           |
| 512    | 0.1  | $51.20                          |
| 8192   | 0.01 | $81.92                          |
| 512    | 0.001 (0..1 prediction market) | 0.512 |

`SymbolContext` gives each symbol a `NLevelOrderBook<512>`, and the Python
`OrderBook` is a `NLevelOrderBook<8192>`.

The two windows are independent. Bids and asks do not share ticks, so a wide
spread takes no depth from either side.

## When the window moves

The window follows the best price of its side. A snapshot places the best price
at three quarters of the window: a quarter is room for a better price, the rest
is depth. A side without levels below its window leaves it there for as long as
it holds the prices that arrive. With levels below, the window keeps the best
price between its half and three quarters:

- when the price rises, the window moves up, and the levels that fall out at the
  bottom go to the table;
- when it sinks, the window moves down and takes back the levels it reaches.

It moves by a sixteenth of its width and by 128 ticks at most, so no single
update pays for a long move, and a price that goes back and forth across one tick
does not move it each time. A price that jumps further than the window reaches
moves it at once.

None of this changes what the book answers. `best_bid`, `bidAtPrice`,
`getBidLevels`, `consumeBids` and the rest read both parts, so a book of 16
levels and a book of 8192 give the same answers to the same feed.

## Far levels

Venues send more than the neighbourhood of the market. The BTC book of Binance
spot has a tick of 0.01, opens with 5000 levels a side that reach about $1000
from the market, and more than half of the levels it updates are over 512 ticks
from the best price. They matter as soon as the market gets there, and the venue
does not send them again.

They cost a search in the table, a few nanoseconds more than a slot. When there
are more than a few of them, the side takes a wider window from the heap, up to
32768 ticks, and the levels beyond it stay in the table. A snapshot chooses the
width by its own depth before it writes a level.

So a book takes memory from the heap only when a side is deeper than it has room
for, at least twice as much every time, and keeps it until it is destroyed. A
feed whose depth fits in `MaxLevels` ticks takes none. At 512 the two sides of
that Binance book take about 1 MB, 200 levels a side of Bybit perpetuals none.
The system hands out this memory page by page at the first write, so the first
snapshot of a deep feed is slower than the ones after it.

`getBidLevels` and `consumeBids` that go past the window sort a copy of the far
levels first. Requests that end inside the window never touch the table.

## Feeds with a fixed depth

The book does not cut the depth of a subscription. Kraken, for one, sends the
levels of the depth that was asked for, and no removal when a better level pushes
the last one out of it: the reader of the feed has to remove that level.
Otherwise it stays in the book, behind the depth that the venue keeps up to date.

## A quote that is not the market

The book repeats what the venue said. A bid far above every other bid is the
best bid until the venue removes it, and an update does not leave it out because
it looks wrong. A strategy that has to live with fat fingers checks for them
where it knows the instrument: `isCrossed()`, the spread, or the quantity at the
touch.

## Sizing the book

Pick `MaxLevels` for speed and memory, not for correctness. The window should
hold the part of the depth that changes most often, usually a few hundred ticks.
A larger one makes the object larger, 16 bytes a tick for both sides, and every
symbol of a strategy has a book of its own.

## Tick size

The tick size must be positive. Otherwise the C++ constructor throws
`std::invalid_argument`, and Python raises `ValueError`.

A tick size arrives from instrument configuration and from user code, so a bad
one is bad input, not a broken invariant, and it is reported rather than
asserted.

Price is a fixed-point type with a scale of 1e8, so the smallest representable
tick is 1e-8 and the sub-cent pairs really do quote there. Tick sizes of 1e-8
and 2e-8 work exactly like any other.

## Mid price

`mid()` is `tickSize * (bidTick + askTick) / 2`, with a single division at the
end. It agrees exactly with `SymbolContext::mid()`, which averages the two raw
prices. `Price` is an integer underneath, so an odd sum of tick indices
truncates by at most half a raw unit, which is 5e-9 at the standard price scale.

# Queue simulation

A limit order in a real market does not fill the instant a trade prints at its price. It waits behind the orders that were there before it and fills once trades have consumed them, or when the price goes through its level. The backtest engine offers a queue simulator that models this behavior.

## Modes

```cpp
enum class QueueModel : uint8_t {
  NONE,
  TOB,
  FULL,
  PRO_RATA,
  PRO_RATA_WITH_FIFO,
  TOP_PRO_LMM,
  PRO_RATA_WITH_PRIORITY,
};
```

| Mode | Behavior |
|------|----------|
| `NONE` | The default. No queue position is modelled: a resting limit order fills as soon as the price reaches it, see [What fills a resting order](#what-fills-a-resting-order). Lowest overhead. |
| `TOB`, `FULL` | First in, first out. A trade at the level goes along the queue: the volume ahead of the order first, then the order (partial fills supported). Cancels in front shrink the volume ahead proportionally. The two names match alike and follow an order at any level, not only the best one. |
| `PRO_RATA` | Pure pro-rata. A trade at the level is split among everything that rests there in proportion to size, the volume of the other participants included. Models venues whose matching engine distributes a trade across all orders at the best price (most options venues, some hybrid spot venues). |
| `PRO_RATA_WITH_FIFO` | The first N of your orders at the level trade first, in turn, while nothing is ahead of them; the rest of the trade is split pro-rata. Models hybrid venues that reward queue front but distribute the rest. Configure N with `setQueueFifoTopN`. |
| `TOP_PRO_LMM` | CME TOP-PRO-LMM (Globex options). The order at the front of the queue receives a fixed share of each incoming trade, capped by its remaining size; the remainder is split pro-rata with a bonus multiplier for Lead Market Maker orders. The front share is yours only while nothing is ahead of your first order, and that order then takes no part in the split of the remainder. Configure with `setTopPriorityShare`, `setLmmOrders`, `setLmmBonusMultiplier`, `setOrderPriorityMultiplier`. |
| `PRO_RATA_WITH_PRIORITY` | ICE-style size-pro-rata with a priority multiplier. An order gets the weight `remaining × priorityMultiplier`, the other participants' volume the weight of its size. The per-order multiplier defaults to 1.0; set it with `setOrderPriorityMultiplier`. |

In Python `SimulatedExecutor.set_queue_model` takes the same names in lower case:
`"none"`, `"tob"`, `"full"`, `"pro_rata"`, `"pro_rata_with_fifo"`, `"top_pro_lmm"`,
`"pro_rata_with_priority"`.

## What fills a resting order

A resting limit order fills at its own price and is reported as a maker fill. What fills it depends on what the event says about its level.

| Event | `NONE` | A queue model |
|-------|--------|---------------|
| A trade **through** the price: below a buy, above a sell | Fills in full | Fills in full |
| A book whose opposite best price is at or through the order's price | Fills in full | Fills in full |
| A trade **at** the price, the data has a book | Nothing | Fills what the queue leaves, see below |
| A trade **at** the price, the data has no book | Fills in full | Nothing: the volume ahead is unknown |
| A bar step through the price | Fills in full | Fills in full |
| A bar step at the price | Fills in full | Nothing |

A venue cannot trade at 99.9 while a buy at 100 still waits, so a trade through the price fills the order whatever its size and however long the queue was. The same holds for an offer that rests at the price of your buy: it would have traded with it.

An iceberg order the price went through fills in full, slice by slice.

The table is for an order the market comes to. A limit order that arrived marketable and was larger than the size shown has met that book already. What is left of it trades new size only, with every model, until the other side of the book leaves its price. See [The rest of a marketable limit order](./simulated_executor.md#the-rest-of-a-marketable-limit-order).

## The queue at a level

**On arrival** an order stands behind everything the last book showed at its price, at any level the book showed. A price between two shown levels, or better than the best one, has nothing ahead.

**An unknown level.** The volume ahead is unknown when the price is deeper than the last book reached, when the data has no book, and for an order placed after a bar until the next book. Meanwhile a trade at the price fills nothing, `queueAhead` and `queueTotal` read 0 and no `QUEUE_POSITION_UPDATED` is sent. The first book that covers the price settles it: all the volume it reports there counts as ahead of the order.

**A trade at the level** (`TOB`, `FULL`) is one pass along the queue: the volume ahead of your first order, your first order, the volume between it and your second one, and so on until the trade is used up. With 10 in the book and your two orders of 1 behind it, a trade of 12 fills both and a trade of 11 fills the first one only. Partial fills produce `PARTIALLY_FILLED` events.

**A trade at the level** (the pro-rata models) is split between the volume in the book and your orders: 1 lot of yours beside 99 of others gets 0.01 of a trade of 1. A trade as large as everything at the level fills all of it.

**Cancels.** If the level shrinks without a corresponding trade, every order loses the same share of the volume ahead of it as the level lost: 10 ahead in a level of 30 become 5 when the level falls to 15. A level that grows does not move anyone.

**A level missing from a snapshot** is empty when its price is inside the depth of the snapshot. One that is deeper than the snapshot reaches keeps what was known about it.

## Configuration

```cpp
BacktestConfig cfg;
cfg.queueModel = QueueModel::TOB;

BacktestRunner runner(cfg);
```

Direct executor control:

```cpp
SimulatedExecutor exec(clock);
exec.setQueueModel(QueueModel::TOB, /*depth=*/1);
```

Per-model tuning on `SimulatedExecutor`:

| Setter | Applies to | Description |
|--------|-----------|-------------|
| `setQueueModel(QueueModel, size_t depth)` | all | Select the model. `depth` is reserved and changes nothing: an order is followed at whatever level it rests |
| `setQueueFifoTopN(size_t topN)` | `PRO_RATA_WITH_FIFO` | The first N of your orders at a level fill FIFO while nothing is ahead of them; the rest split pro-rata. Ignored by other models |
| `setTopPriorityShare(double share)` | `TOP_PRO_LMM` | Fraction of each trade reserved for the order at the front of the queue, yours or not. Default 0.40 |
| `setLmmOrders(const std::vector<OrderId>&)` | `TOP_PRO_LMM` | Mark these orders as Lead Market Makers |
| `setLmmBonusMultiplier(double)` | `TOP_PRO_LMM` | LMM bonus applied during the pro-rata remainder |
| `setOrderPriorityMultiplier(OrderId, double)` | `TOP_PRO_LMM`, `PRO_RATA_WITH_PRIORITY` | Per-order weight, default 1.0. Effective weight is `remaining × multiplier` |
| `setQueuePositionMinChangeFraction(double)` | all but `NONE` | Minimum relative move before a `QUEUE_POSITION_UPDATED` event is emitted |

## What you need to feed

Trades with their quantities, and book snapshots. The snapshots say how much rests at each price; without them nobody knows what is in front of an order, and a trade at its price fills nothing.

Use the overload `onTrade(symbol, price, qty, isBuy)` or, when going through `BacktestRunner`, let the replay stream drive trade events with their real quantities. The older `onTrade(symbol, price, isBuy)` overload carries no quantity: it fills an order the price goes through, and moves no queue.

`isBuy` is the aggressor side and it decides which side of the level the trade consumes: a buy aggressor lifts resting asks, a sell aggressor hits resting bids. A quote resting on both sides of the same price therefore fills on one leg per print, never both.

In Python, call `executor.on_trade_qty(symbol, price, quantity, is_buy)`.

## Bar data

A bar says which prices were traded and not how much rests in a queue or was traded at a level. A bar step **strictly through** a resting order's price fills the order in full, with every model: the price cannot get past the level while the order still waits. A bar that only *touches* the price fills nothing with a queue model, since touching a level is not trading through it. With `NONE` a touch is enough.

This is what makes the canned venue presets usable on bars. `VenueStack::binance_um_futures`,
`bybit_linear` and `okx_swap` all wire `QueueModel::FULL`.

## Data with trades only

Until the first book, top of book or bar arrives for a symbol, the price of the last trade stands for both best prices. An arriving limit order at or beyond it is marketable and fills at that price as a taker. A resting one follows the table above: `NONE` fills it on a trade at its price or through it, a queue model only on a trade through it. Once a book has been seen the last trade no longer stands for a best price, and an empty side of the book is an empty side.

## Caveats

- When neither trades, books nor bars flow in, queued orders never fill. That is faithful to the
  market: without executions no one consumes the queue.
- The size of a trade through the price of a resting order is not a limit on the fill. An order much
  larger than what the tape trades fills in full once the price has gone through it; size the orders
  to the market you replayed.
- How the cancels of others are spread along the queue is an assumption. The data does not say
  whether they were in front of the order or behind it.

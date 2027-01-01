---
code: E_SYM_002
title: Symbol name is ambiguous
severity: error
---

# E_SYM_002 — Symbol name is ambiguous

A symbol was named by its name alone, and two exchanges list one under that
name. lrvx does not guess which one was meant: an order for the wrong exchange
is worse than an error. The message lists the choices:

```text
Symbol 'BTCUSDT' names more than one symbol: binance:BTCUSDT (id 1), bybit:BTCUSDT (id 2). Pass the name with its exchange, or the id.
```

## Where it fires

- `Strategy` methods that take a symbol (`market_buy(..., symbol="…")`,
  `position("…")`, `ctx("…")`), when the strategy is subscribed to both.
- `BacktestRunner` and `WalkForwardRunner` methods with a `symbol` argument,
  when both are in the `SymbolRegistry` they were built with.
- `Runner` methods that report something about a symbol (`on_trade`,
  `on_book_snapshot`, `on_bar`, `on_order_event`, `seed_position`,
  `correct_position`, ...), in the same way.

## How to fix

Put the exchange in front of the name, or pass the symbol itself:

```python
import lrvx

reg = lrvx.SymbolRegistry()
binance = reg.add_symbol("binance", "BTCUSDT", 0.01)
bybit = reg.add_symbol("bybit", "BTCUSDT", 0.1)


class Spread(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        self.market_buy(1.0, symbol="binance:BTCUSDT")
        self.market_sell(1.0, symbol=bybit)


strategy = Spread([binance, bybit])
```

The exchange is spelled as in `add_symbol`. A `Symbol`, its id and
`"exchange:name"` work wherever the name does.

## See also

- [`E_SYM_001`](E_SYM_001.md): the name belongs to no symbol.

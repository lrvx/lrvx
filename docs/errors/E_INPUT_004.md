---
code: E_INPUT_004
title: Two recordings cannot share a metadata.json
severity: error
since: 0.13.0
---

# E_INPUT_004 — Two recordings cannot share a metadata.json

A directory of segments has one `metadata.json`, and in it a symbol id has one
name. A recording into a directory that already holds segments adds its symbols
to that file. This error says that it cannot:

- one of its ids stands for another instrument there: `Symbol 1 is BTCUSDT
  (bybit perpetual) in ./tapes/a/metadata.json and ETHUSDT (bybit perpetual) in
  this recording.` The trades of both would read as those of one instrument.
- its `exchange`, `exchange_type`, `instrument_type`, `price_scale` or
  `qty_scale` is not that of the file. An empty text agrees with any other.

When both places in the message are `this recording`, the recording itself gave
one id to two symbols.

The constructors of `BinaryLogWriter` and `BinaryLogRecorderHook` raise it, and
so do `setMetadata` and `addSymbol` / `add_symbol`. A constructor that raises it
has written nothing. After a refused `add_symbol` the recording goes on without
that symbol: do not send its events, the id is still that of the other
instrument.

## How to fix

Give the recording a directory of its own:

```bash
lrvx tape record bybit BTCUSDT --output ./tapes/bybit-btc
lrvx tape record bybit ETHUSDT --output ./tapes/bybit-eth
```

[`MergedTapeReader`](../how-to/multi-tape.md) reads several directories as one
stream and gives their symbols ids that do not collide.

Or give the symbol an id the directory does not use yet:

```bash
jq '.symbols' ./tapes/bybit-btc/metadata.json
```

## Common causes

- Two programs, or two runs of one, that number their symbols from 1 and record
  different symbols into one directory.
- A restart that registers the same symbols in another order.
- One directory for two exchanges, or for the spot and the perpetual market of
  one exchange.

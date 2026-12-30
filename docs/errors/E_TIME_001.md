---
code: E_TIME_001
title: Invalid interval
severity: error
since: 0.5.7
---

# E_TIME_001 — Invalid interval

An interval string like `"5x"`, `"m"` or `"-1h"` was passed. An interval is a
whole number above zero and a unit. lrvx accepts:

| Unit | Meaning |
|------|---------|
| `s`  | seconds |
| `m`  | minutes |
| `h`  | hours   |
| `d`  | days    |

## How to fix

```python
# resample(symbol, target, interval)
eng.resample("BTCUSDT", "BTCUSDT_5m", "5m")     # 5 minutes — OK
eng.resample("BTCUSDT", "BTCUSDT_1h", "1h")     # 1 hour — OK
eng.resample("BTCUSDT", "BTCUSDT_15s", "15s")   # 15 seconds — OK
eng.resample("BTCUSDT", "BTCUSDT_1d", "1d")     # 1 day — OK
# Not OK: "5min", "5 min", "1H", "five-minute"
```

## Common causes

- Pandas-style suffixes (`"5min"`, `"1H"`) — lrvx uses single-character
  units to avoid the `M` (month) / `m` (minute) ambiguity.
- Whitespace in the string.
- Empty unit (`"5"`) — always provide a unit.
- No number (`"m"`), zero or a negative number.
- An interval longer than 64-bit nanoseconds can hold, about 292 years.

---
code: E_INPUT_001
title: Unknown compression type
severity: error
since: 0.5.7
---

# E_INPUT_001 — Unknown compression type

A compression name passed to a recorder / writer is not one lrvx
supports. Accepted values:

| Value          | Effect |
|----------------|--------|
| `"none"` / `""` | No compression (default) |
| `"lz4"`        | LZ4 frame compression |

## How to fix

The name is a constructor argument on the two Python types that own a
binary-log writer — `DataWriter` (offline writing) and
`BinaryLogRecorderHook` (recording a live engine). Pass one of the two
accepted spellings:

```python
import lrvx

writer = lrvx.DataWriter("out", compression="lz4")        # or "none"

rec = lrvx.BinaryLogRecorderHook(
    "out",
    compression="lz4",
    exchange_name="bybit",
    instrument_type="perpetual",
)
```

## Common causes

- Typo: `"lz4hc"` / `"zstd"` / `"gzip"` — only `lz4` is currently
  built in. Adding more compressors is a separate task.
- `"lz4"` is accepted by the argument check regardless of how the engine
  was built. If it was configured with `-DLRVX_ENABLE_LZ4=OFF` (the
  default is ON, with a vendored fallback), the compressor is compiled
  out and silently produces zero bytes instead of raising here.
- The same code is also raised by `MergedTapeReader` for an empty tape
  list, which is an unrelated input error with its own message
  (`"paths list is empty"`).

---
code: E_ADF_003
title: ADF — NaN in input
severity: error
since: 0.5.7
---

# E_ADF_003 — ADF: NaN in input

The input series contains `NaN` values. ADF can't compute over missing
data; the result would be undefined.

## How to fix

Drop the NaN values before testing:

```python
import numpy as np

clean = prices[~np.isnan(prices)]
result = lrvx.adf(clean, max_lag=8, regression="c")
```

Do not fill the gaps with a constant such as `0.0`. The jump between the
constant and the prices looks like mean reversion, and a random walk then
passes as stationary. In a rolling test, drop the NaN values inside each
window and store the result under the last index of the window.

## Common causes

- Indicator outputs producing leading NaNs (e.g. SMA's first `period-1`
  values).
- Returns computed via `prices[1:] - prices[:-1]` followed by reattaching
  to the original index, leaving NaN at position 0.
- Joins / merges that left unmatched rows.

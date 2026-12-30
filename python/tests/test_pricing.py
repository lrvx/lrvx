"""
python/tests/test_pricing.py — option pricing bindings (bs_price, bs_vega,
implied_vol, forward_price, OptionType).

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_pricing.py
or against an installed module:
    python3 python/tests/test_pricing.py
"""

import sys
import os
import math

build_dir = os.path.join(os.path.dirname(__file__), '..', '..', 'build', 'python')
if os.path.isdir(build_dir):
    sys.path.insert(0, os.path.abspath(build_dir))

import lrvx

_passed = 0
_failed = 0


def check(cond, msg):
    global _passed, _failed
    if cond:
        _passed += 1
    else:
        _failed += 1
        print(f"  FAIL: {msg}")


# Reference: S=K=100, T=1, r=b=0.05, vol=0.20 → call 10.4506, put 5.5735.
call = lrvx.bs_price(lrvx.OptionType.CALL, 100, 100, 1.0, 0.20, rate=0.05, carry=0.05)
put = lrvx.bs_price(lrvx.OptionType.PUT, 100, 100, 1.0, 0.20, rate=0.05, carry=0.05)
check(abs(call - 10.4506) < 1e-3, f"reference call {call}")
check(abs(put - 5.5735) < 1e-3, f"reference put {put}")

# Put-call parity: C - P = S e^((b-r)T) - K e^(-rT)
parity = 100 * math.exp((0.05 - 0.05) * 1.0) - 100 * math.exp(-0.05 * 1.0)
check(abs((call - put) - parity) < 1e-9, "put-call parity")

# Crypto default rate=carry=0, ATM → call == put (symmetric).
cc = lrvx.bs_price(lrvx.OptionType.CALL, 70000, 70000, 30 / 365, 0.6)
cp = lrvx.bs_price(lrvx.OptionType.PUT, 70000, 70000, 30 / 365, 0.6)
check(cc > 0, "crypto atm call positive")
check(abs(cc - cp) < 1e-3, "crypto atm symmetric (rate=carry=0)")

# Expiry → intrinsic.
check(abs(lrvx.bs_price(lrvx.OptionType.CALL, 120, 100, 0.0, 0.2) - 20.0) < 1e-9,
      "expiry intrinsic call")

# Vega positive + matches finite difference.
h = 1e-5
fd = (lrvx.bs_price(lrvx.OptionType.CALL, 100, 100, 1.0, 0.20 + h, rate=0.05, carry=0.05) -
      lrvx.bs_price(lrvx.OptionType.CALL, 100, 100, 1.0, 0.20 - h, rate=0.05, carry=0.05)) / (2 * h)
vega = lrvx.bs_vega(100, 100, 1.0, 0.20, rate=0.05, carry=0.05)
check(vega > 0, "vega positive")
check(abs(vega - fd) < 1e-2, f"vega matches FD ({vega} vs {fd})")

# Implied vol round-trip.
for true_vol in (0.1, 0.3, 0.8):
    price = lrvx.bs_price(lrvx.OptionType.CALL, 100, 100, 1.0, true_vol, rate=0.05, carry=0.05)
    iv = lrvx.implied_vol(lrvx.OptionType.CALL, price, 100, 100, 1.0, rate=0.05, carry=0.05)
    check(iv["converged"], f"iv converged vol={true_vol}")
    check(abs(iv["vol"] - true_vol) < 1e-4, f"iv round-trip vol={true_vol} got {iv['vol']}")

# Implied vol rejects arbitrage price (above asset bound).
too_high = lrvx.bs_price(lrvx.OptionType.CALL, 100, 100, 1.0, 10.0, rate=0.05, carry=0.05) + 1.0
iv_bad = lrvx.implied_vol(lrvx.OptionType.CALL, too_high, 100, 100, 1.0, rate=0.05, carry=0.05)
check(not iv_bad["converged"], "iv rejects arbitrage price")
check(math.isnan(iv_bad["vol"]), "iv NaN on arbitrage price")

# Deep in the money any vol up to about 28% fits, so there is no answer.
for kind, strike in ((lrvx.OptionType.CALL, 100), (lrvx.OptionType.PUT, 400)):
    flat = lrvx.bs_price(kind, 200, strike, 0.1, 0.1)
    iv_flat = lrvx.implied_vol(kind, flat, 200, strike, 0.1)
    check(not iv_flat["converged"] and math.isnan(iv_flat["vol"]), f"iv of a flat price {iv_flat}")

# One hour before expiry a quote can need more than 1000%.
for kind in (lrvx.OptionType.CALL, lrvx.OptionType.PUT):
    iv_short = lrvx.implied_vol(kind, 5.001, 100, 100, 1 / (365 * 24))
    check(iv_short["converged"] and abs(iv_short["vol"] - 11.74) < 1e-3, f"iv above 10 {iv_short}")

# Forward price.
check(abs(lrvx.forward_price(100, 1.0, 0.05) - 100 * math.exp(0.05)) < 1e-9, "forward price")

# OptionType enum exposed.
check(hasattr(lrvx, "OptionType"), "OptionType enum present")
check(lrvx.OptionType.CALL != lrvx.OptionType.PUT, "OptionType values distinct")

# calibrate_svi refuses input it cannot fit and says what is wrong.
strikes = [-0.5 + 0.1 * i for i in range(11)]
variances = [0.04 + 0.1 * (-0.3 * k + math.sqrt(k * k + 0.01)) for k in strikes]
fit = lrvx.calibrate_svi(strikes, variances)
check(abs(fit["b"] - 0.1) < 1e-3 and abs(fit["rho"] + 0.3) < 1e-3, f"svi fit {fit}")


def with_value(values, i, value):
    return values[:i] + [value] + values[i + 1:]


for ks, ws, expected in (
    (strikes, variances[:5], "got 11 and 5"),
    (strikes, [], "got 11 and 0"),
    ([], [], "got 0 and 0"),
    (strikes[:4], variances[:4], "got 4 and 4"),
    (with_value(strikes, 3, math.nan), variances, "log_moneyness[3]"),
    (with_value(strikes, 3, math.inf), variances, "log_moneyness[3]"),
    (strikes, with_value(variances, 2, math.nan), "total_variance[2]"),
    (strikes, with_value(variances, 2, -math.inf), "total_variance[2]"),
    (strikes, with_value(variances, 2, -0.01), "total_variance[2]"),
):
    try:
        lrvx.calibrate_svi(ks, ws)
        check(False, f"calibrate_svi accepted bad input, expected {expected!r}")
    except ValueError as error:
        check(expected in str(error), f"calibrate_svi: {error}")

print(f"\n{_passed} passed, {_failed} failed")


def test_no_failures() -> None:
    """Report the checks above as one collectable test.

    The checks run at import. Without this, pytest collected nothing
    from the file and a failure escaped as INTERNALERROR from the
    module-level sys.exit(1) -- which aborts the whole pytest run
    rather than failing this one file.
    """
    assert _failed == 0, f"{_failed} check(s) failed; see output above"


if __name__ == "__main__" and _failed:
    sys.exit(1)

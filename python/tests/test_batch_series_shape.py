"""Every batch function that takes a series refuses anything that is not 1-D.

The functions read the length of their arrays from the first dimension. A
number has none, so ``lrvx.sma(5.0, 3)`` ended the process with a
segmentation fault, and a table with two columns was read row by row as one
long series. Now each series argument raises ValueError naming the argument
and the shape it got.

The functions come from the module: every function of the module and of its
submodules (``lrvx.targets``) whose signature has an array argument, and the
``compute()`` method of every class that has one, except the arguments
listed in ``NOT_A_SERIES``. A new batch function or indicator class is
covered without a change here. Each case runs in its own subprocess, so a
crash fails that case and not the whole session.
"""

from __future__ import annotations

import concurrent.futures
import inspect
import os
import re
import subprocess
import sys

import numpy as np
import pytest

import lrvx

# Arguments that are not a series by design.
NOT_A_SERIES = {
    ("pbo_cscv", "returns"): "a trials x periods matrix",
    ("whites_reality_check", "returns"): "a trials x periods matrix",
    ("grid_neighborhood", "values"): "a grid with any number of dimensions",
    ("prices_to_double", "raw"): "element by element, keeps the shape",
    ("quantities_to_double", "raw"): "element by element, keeps the shape",
    ("volumes_to_double", "raw"): "element by element, keeps the shape",
}

ARRAY = re.compile(r"typing\.Annotated\[numpy\.typing\.ArrayLike, numpy\.(\w+)\]")
N = 40


def _params(func):
    """(name, kind, has_default) for each parameter, from the signature line.

    ``self`` of a method is left out.
    """
    first = (func.__doc__ or "").splitlines()[0]
    m = re.match(r"\w+\((.*)\) ->", first)
    if not m:
        return []
    out = []
    depth = 0
    cur = ""
    for ch in m.group(1) + ",":
        if ch in "[(":
            depth += 1
        elif ch in "])":
            depth -= 1
        if ch == "," and depth == 0:
            if cur.strip():
                name, _, rest = cur.strip().partition(":")
                typ, _, default = rest.partition("=")
                arr = ARRAY.search(typ)
                if arr:
                    kind = "array:" + arr.group(1)
                elif "SupportsInt" in typ:
                    kind = "int"
                elif "SupportsFloat" in typ:
                    kind = "float"
                else:
                    kind = "other"
                if name.strip() != "self":
                    out.append((name.strip(), kind, bool(default.strip())))
            cur = ""
        else:
            cur += ch
    return out


def _scalar_args(params, what):
    """Values for the arguments without a default that are not arrays."""
    args = []
    for p, kind, has_default in params:
        if has_default:
            continue
        if kind == "int":
            # Kurtosis needs a period of 4 or more, and a lag is below the window.
            args.append(f"{p}={1 if p == 'lag' else 5}")
        elif kind == "float":
            args.append(f"{p}=0.5")
        elif not kind.startswith("array:"):
            raise AssertionError(f"{what}: no test value for argument {p}; add one")
    return args


def _batch_functions():
    """(label, callable expression, params, series arguments) for each target."""
    out = []
    modules = [("", lrvx._lrvx)] + [
        (name + ".", sub) for name, sub in inspect.getmembers(lrvx._lrvx, inspect.ismodule)
        if sub.__name__.startswith("lrvx._lrvx.")]
    for prefix, module in modules:
        for name, func in inspect.getmembers(module, callable):
            if name.startswith("_"):
                continue
            if inspect.isclass(func):
                if prefix or not callable(getattr(func, "compute", None)):
                    continue
                params = _params(func.compute)
                ctor = ", ".join(_scalar_args(_params(func.__init__), name))
                label, expr = f"{name}.compute", f"lrvx._lrvx.{name}({ctor}).compute"
            else:
                params = _params(func)
                label, expr = prefix + name, f"lrvx._lrvx.{prefix}{name}"
            series = [p for p, kind, _ in params
                      if kind.startswith("array:") and (label, p) not in NOT_A_SERIES]
            if series:
                out.append((label, expr, params, series))
    return out


BATCH = _batch_functions()


def _good(kind: str) -> str:
    dtype = kind.split(":", 1)[1]
    if dtype == "float64":
        return f"np.linspace(100.0, 110.0, {N})"
    if dtype == "int64":
        return f"np.arange({N}, dtype=np.int64) * 1_000_000_000"
    return f"np.zeros({N}, dtype=np.{dtype})"


BAD = {
    "a number": "5.0",
    "a 0-d array": "np.array(5.0)",
    "a 2-D array": f"np.ones(({N}, 2))",
}
BAD_SHAPE = {"a number": "()", "a 0-d array": "()", "a 2-D array": f"({N}, 2)"}


def _call(label, expr, params, bad_arg, bad_value):
    args = []
    for p, kind, has_default in params:
        if p == bad_arg:
            args.append(f"{p}={bad_value}")
        elif kind.startswith("array:") and not has_default:
            args.append(f"{p}={_good(kind)}")
    args += _scalar_args([q for q in params if q[0] != bad_arg], label)
    return f"{expr}({', '.join(args)})"


def _cases():
    for label, expr, params, series in BATCH:
        for arg in series:
            for what, value in BAD.items():
                yield label, arg, what, _call(label, expr, params, arg, value)


CASES = list(_cases())

SCRIPT = """
import numpy as np
import lrvx
try:
    {call}
except ValueError as e:
    print("ValueError:", e)
except Exception as e:
    print(type(e).__name__ + ":", e)
else:
    print("no error")
"""


def _run(case):
    name, arg, what, call = case
    proc = subprocess.run(
        [sys.executable, "-c", SCRIPT.format(call=call)],
        capture_output=True, text=True, timeout=120, env=os.environ.copy())
    return case, proc


def test_the_module_has_batch_functions() -> None:
    names = {label for label, _, _, _ in BATCH}
    # A sample, so a parser that finds nothing fails here and not silently.
    assert {"sma", "atr", "macd", "bar_returns", "profit_factor",
            "aggregate_time_bars", "permutation_test", "targets.future_return",
            "SMA.compute", "ATR.compute", "MACD.compute", "Bollinger.compute",
            "Stochastic.compute", "Correlation.compute", "ParkinsonVol.compute",
            "RogersSatchellVol.compute"} <= names


def test_every_series_argument_refuses_what_is_not_one_dimensional() -> None:
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        for (name, arg, what, call), proc in pool.map(_run, CASES):
            want = (f"ValueError: {arg} must be a one-dimensional array or list, "
                    f"got shape {BAD_SHAPE[what]}")
            out = proc.stdout.strip()
            if proc.returncode != 0 or out != want:
                failures.append(f"{name}({arg}= {what}): exit {proc.returncode}, "
                                f"{out or proc.stderr.strip()[-200:]}")
    assert not failures, "\n".join(failures)


@pytest.mark.parametrize("name", ["sma", "ema", "rsi"])
def test_a_list_and_a_one_dimensional_array_still_work(name: str) -> None:
    func = getattr(lrvx, name)
    from_list = func([1.0, 2.0, 3.0, 4.0, 5.0], 2)
    from_array = func(np.array([1.0, 2.0, 3.0, 4.0, 5.0]), 2)
    np.testing.assert_array_equal(from_list, from_array)
    assert from_array.shape == (5,)


def test_a_table_is_not_read_as_one_series() -> None:
    table = np.array([[1.0, 100.0], [2.0, 101.0], [3.0, 102.0]])
    with pytest.raises(ValueError, match=r"input .* got shape \(3, 2\)"):
        lrvx.sma(table, 2)
    np.testing.assert_allclose(lrvx.sma(table[:, 0], 2), [np.nan, 1.5, 2.5])


def test_inputs_of_a_different_length_are_still_refused() -> None:
    with pytest.raises(Exception):
        lrvx.atr([1.0, 2.0, 3.0], [1.0, 2.0], [1.0, 2.0, 3.0], 2)

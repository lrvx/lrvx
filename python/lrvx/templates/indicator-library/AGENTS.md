# Notes for AI coding agents

`__PROJECT_NAME__` is a Python package of indicators for
[lrvx](https://docs.lrvx.dev/), a C++ trading engine used from Python with
`import lrvx`.

## Where to look things up

Read the signature before you call a function, instead of writing it from memory.

- Type stubs with every class and function are in the installed package.
  This prints their path:
  `python -c "import lrvx, pathlib; print(pathlib.Path(lrvx.__file__).parent / '_lrvx' / '__init__.pyi')"`
- The documentation as plain text: https://docs.lrvx.dev/llms.txt is the index,
  https://docs.lrvx.dev/llms-full.txt has every page. The second one is large,
  so search it instead of reading it whole.
- An error with a code such as `E_SYM_001` has a page at
  `https://docs.lrvx.dev/errors/E_SYM_001/`.

## Run and check

```bash
pip install -e ".[dev]"
ruff check .
pytest
python examples/use_in_strategy.py
```

## Rules

- Every indicator has `update(price)`, `ready`, `value` and `reset()`, as described
  in `README.md`. `update` returns `None` until there is enough data.
- An indicator may use only the current price and earlier ones.
- Add a test for each new indicator, export it from `__PROJECT_SLUG__/__init__.py`
  and check first that lrvx does not have it already.
- Do not upload the package to PyPI unless the user asks.

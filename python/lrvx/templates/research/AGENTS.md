# Notes for AI coding agents

`__PROJECT_NAME__` is a strategy for [lrvx](https://docs.lrvx.dev/), a C++ trading
engine used from Python with `import lrvx`.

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
pip install -r requirements.txt
python main.py                    # backtest on the bundled data
lrvx lint lookahead main.py       # does the strategy read the future?
```

Run both commands after each change to the strategy.

## Rules

- A strategy may use only the current event and earlier ones. `lrvx lint lookahead`
  finds common mistakes of this kind, but not all of them.
- If a change moves the backtest result, say by how much and why.
- The fee in `main.py` is part of the result. Do not lower it to make a strategy
  look better.

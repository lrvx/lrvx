# Notes for AI coding agents

`__PROJECT_NAME__` is a trading bot built on [lrvx](https://docs.lrvx.dev/), a C++
trading engine used from Python with `import lrvx`. **It can send real orders to
an exchange.**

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
cp config.toml.example config.toml   # once
python main.py                       # dry run: orders are logged, not sent
lrvx lint lookahead main.py          # does the strategy read the future?
```

`python main.py` connects to the exchange and runs until it is stopped.

## Rules

- Do not set `LRVX_LIVE=1`, `dry_run = false` or `sandbox = false` unless the user
  asks for it in this conversation. `LRVX_LIVE=1` overrides `dry_run` in
  `config.toml`.
- Do not raise `order_qty` or add symbols unless the user asks.
- API keys come from `__PROJECT_PREFIX___API_KEY` and `__PROJECT_PREFIX___SECRET`.
  Do not print them, write them to a file or commit them. `config.toml` stays out
  of git.
- A strategy may use only the current event and earlier ones. `lrvx lint lookahead`
  finds common mistakes of this kind, but not all of them.

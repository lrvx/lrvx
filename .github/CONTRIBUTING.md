# Contributing to lrvx

Code style, the pull request steps and the build options are in
[docs/how-to/contributing.md](../docs/how-to/contributing.md).
This page covers how issues are taken, what a pull request needs and what to
run before a push.

## Taking an issue

- Open a pull request that references the issue, draft or not. The first
  one opened holds the issue. There is no need to ask in the comments first.
- A pull request that waits on its author for 7 days, with no new commits
  and no reply, releases the issue.

## What a pull request needs

- A test that fails on `main` and passes with the change.
- A green CI run. On a first pull request CI starts after a maintainer
  approves the run.
- Changes that stay inside the issue. Anything else goes into a separate
  issue.

## Before you push

Several committed files are generated from other files in the repository, and
CI fails when they are out of date. Run this before every push, whatever you
changed. It needs no build and takes a few seconds.

Once:

```bash
pip install "clang-format==18.1.8" pyyaml libclang
```

Every time, from the repository root, with new files already added to git:

```bash
git ls-files '*.cpp' '*.h' '*.inl' | grep -v '^third_party/' | xargs clang-format -i
python3 scripts/gen_indicator_docs.py
python3 scripts/gen_api_index.py
python3 scripts/gen_llms_txt.py
python3 scripts/sync_mcp_data.py
```

Keep the order: a script reads what the ones above it wrote. Commit every file
they change, including files you did not touch yourself.

To have git do this on each commit, turn on the hook once per checkout:

```bash
git config core.hooksPath scripts
```

Some changes need one more step:

| You changed | Also do |
|---|---|
| `python/*.h` or `python/*.cpp` | Regenerate the type stubs, then run the block above. See [below](#python-type-stubs). |
| `include/lrvx/capi/lrvx_capi_spec.hpp` | Make the same change in `include/lrvx/capi/lrvx_capi.h`, run `bash tools/codegen/scripts/regenerate.sh`, then the block above. All the steps: [Adding a C ABI export](../docs/contributors/adding-a-c-api-export.md). |
| `include/lrvx/indicator/registry.def` | Add the indicator to the bindings and the parity test: [Add an indicator](../docs/how-to/add-an-indicator.md). |
| A class or method in `node/src/` | Declare it in `node/index.d.ts`, then run `npm run typecheck` in `node/`. |
| A class or method in `quickjs/lrvx/` | Declare it in `quickjs/types/lrvx.d.ts`, then run `npm run typecheck` in `node/`. |
| A new `tests/*.cpp` | Register it in `tests/CMakeLists.txt`: [Test gating](../docs/contributors/test-gating.md). |
| A new file in `codon/examples/` | Add it to `codon/CMakeLists.txt` and to the "Run Codon smoke examples" step in `.github/workflows/ci.yml`. |
| A new file in `quickjs/examples/` | Add it to the "Verify QuickJS runner" step in `.github/workflows/ci.yml`. |
| A new page in `docs/` | Add it to `nav` in `mkdocs.yml`. |

Then run the tests for the part you changed. `scripts/ci-local.sh` runs most of
what CI does on Linux: a clean build, the C++, Python, MCP and Node suites and
the documentation checks. It deletes `build/` first and takes a long time.

### Python type stubs

The `.pyi` files in `python/lrvx/` are read from the compiled module, so this
is the one generator that needs a build. Use the versions CI uses, because
others write different stubs:

```bash
pip install "pybind11>=3.1.0,<3.2" "pybind11-stubgen<3" numpy
cmake -B build -DLRVX_BUILD_PYTHON=ON -DLRVX_ENABLE_BACKTEST=ON \
      -DPython_EXECUTABLE="$(command -v python3)" \
      -Dpybind11_DIR="$(python3 -c 'import pybind11; print(pybind11.get_cmake_dir())')"
cmake --build build --target _lrvx
python3 scripts/gen_pyi_stubs.py
```

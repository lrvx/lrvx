# CI Pipeline

Mental model for the CI workflow under [`.github/workflows/`](../../.github/workflows/) — what runs in what order, what fails fast, and what to regenerate locally before pushing.

## Workflow shape

| Stage | Jobs | Starts |
|-------|------|--------|
| Quick gates | `format-check`, `verify-docs-current` | At once |
| Flag combinations ([`build-matrix.yml`](../../.github/workflows/build-matrix.yml)) | `minimal-core`, `tests-only`, `python-only`, `connectors-bybit-only`, `production-typical` | At once |
| The engine and the Python module | `linux-gcc` | After `format-check` |
| Other compilers and configurations | `linux-clang`, `windows-msvc`, `windows-clang-cl`, `sanitizers` (`address`, `undefined`, `thread`), `connectors-build`, `venue-gate-reachability`, `venue-optional`, `venue-lite`, `venue-lite-standalone` | After `format-check`, and only for [a change that can matter to them](#pull-requests-without-c) |

macOS and MSVC with link-time optimisation are not in the matrix. [`macos.yml`](../../.github/workflows/macos.yml) and [`windows-lto.yml`](../../.github/workflows/windows-lto.yml) run them nightly on `main`, and on a pull request that has the `macos` or the `windows-lto` label. See [Nightly and on request](../how-to/ci.md#nightly-and-on-request).

## Fast-fail wiring

Three mechanisms keep the pipeline cheap on bad pushes:

1. **`needs:` dependency.** Every build job in [`ci.yml`](../../.github/workflows/ci.yml) declares `needs: [format-check]`. If the formatting is wrong, they are skipped. `verify-docs-current` runs beside them: it takes minutes, and the build jobs would wait for it.
2. **`concurrency.cancel-in-progress`.** A new push to the same branch / PR cancels the in-flight workflow run for that ref. No more "two builds racing on stale code". The weekly run of `ci.yml` is in a group of its own, so a merge does not cancel it.
3. **`push:` is filtered to `main`.** With an unfiltered `push:` alongside `pull_request:`, every push to a branch with an open PR ran the whole matrix twice, and three `clang-format` jobs because `build-matrix.yml` duplicated `ci.yml`'s. A branch now gets exactly one run, from `pull_request`.

The first two in the workflow:

```yaml
concurrency:
  group: ${{ github.workflow }}-${{ github.event_name == 'schedule' && 'weekly' || github.ref }}
  cancel-in-progress: true

jobs:
  linux-gcc:
    needs: [format-check]
    ...
```

## Pull requests without C++

A pull request that changes only documentation or `.py` files does not run the jobs of the last row of the table above, nor the rows of `build-matrix.yml` without Python. They would compile and test the same C++ as the last run on `main`. `linux-gcc`, `verify-docs-current`, `python-only` and `production-typical` run for every pull request, and `linux-gcc` runs the whole Python suite.

[`scripts/ci_scope.py`](../../scripts/ci_scope.py) decides, from the list of changed files:

- **One file that can matter is enough** for the full set. Every C++ and CMake file does, wherever it is, the pybind11 headers in `python/` included, and so does every path that the script does not know.
- **Some places look harmless and are not on its list.** The venue's tests and its standalone mirror read `docs/venue/`, and the jobs themselves run `scripts/` and `.github/`.
- **A push to `main` always runs everything**, and so do the scheduled runs.

A skipped job is grey, and GitHub counts it as passed. `sanitizers` and the rows of `build-matrix.yml` are green instead, after a few seconds in which every step was skipped: a matrix job that is skipped as a whole never reports the names that the branch rules wait for. The log of the step "Decide whether the C++ jobs have anything to check" gives the reason.

Some C++ tests read a page or a data file under `docs/`, for example `test_reference_backtest`. That is fine as long as `linux-gcc` runs the test too. If a build file, or a test that `linux-gcc` does not run, starts to read something under `docs/` or `python/`, add the path to `CPP_DIRS` in the script.

## What runs in each gate

### `format-check`

`./scripts/check-format.sh` runs `clang-format --dry-run -Werror` on every C/C++/header file. Failures show the exact lines that differ from the configured style; fix is `clang-format -i <file>`. The job also decides [which other jobs have anything to check](#pull-requests-without-c), and tests the wrapper that the workflows install packages with (`scripts/test_ci_apt_install.sh`).

### `verify-docs-current`

Checks that need no build, in sequence:

| Step | What it does | If it fails |
|------|--------------|-------------|
| `gen_indicator_docs.py` | Indicator reference matches `registry.def` | Run `python3 scripts/gen_indicator_docs.py` |
| `gen_llms_txt.py --check` | `docs/llms.txt` + `llms-full.txt` match `docs/` | Run `python3 scripts/gen_llms_txt.py` |
| `pytest scripts/tests` | The gates themselves go red on a broken miniature repository | Fix the gate or the test |
| `check_error_codes.py` | Every error code has a doc page; pages aren't stale | Add the doc page or remove the unused code |
| `check_test_gating.py` | Every `tests/*.cpp` is registered in CMake | Register the target — see [test-gating.md](test-gating.md) |
| `check_thread_bodies_contained.py` | Every thread is created through `lrvx::makeThread` | Replace the bare `std::thread` |
| `check_iteration_order.py` | Every loop over an unordered container in `venue/include` says why its order is safe | Add an `// order: ...` comment, or sort |
| `check_suite_discovery.py` | Every Python test file is reachable by the suite runners, and nobody lists files by hand | Rename the file to `test_*`, add cases, or drop the hand-written step |
| `gen_api_index.py --check` | `docs/reference/python/_api_index.md` matches `.pyi` | Run `python3 scripts/gen_api_index.py` |
| `check_doc_snippets.py` | Doc snippets follow `--8<--` include pattern | Refactor inline snippets into includes |
| `check_doc_symbols.py`, `check_doc_params.py`, `check_doc_cpp_examples.py`, `check_doc_examples.py`, `check_doc_nav.py`, `check_doc_links.py`, `check_doc_conventions.py` | Hand-written pages name real symbols and parameters, their examples compile and run, links and navigation resolve | See [doc-gates.md](doc-gates.md) |
| `check_wheel_matrix.py` | A wheel is built for every Python version the package claims | Align `pyproject.toml` and `python-wheels.yml` |
| `check_sanitizer_scan.py` | Every job that builds with `-fsanitize=` runs its tests through the transcript scan | Wrap the step in `scripts/run-with-sanitizer-scan.sh` |

### `linux-gcc`

The job that builds the engine and the Python module together and tests both. It is the only place where the whole Python suite runs:

| Step | What it does | If it fails |
|------|--------------|-------------|
| `ctest` | The C++ tests, through the [sanitizer scan](#a-sanitizer-report-inside-a-passing-test) | Fix the test |
| `pytest python/tests -q` | The entire Python suite, under `PYTHONPATH=build/python` | Fix the test. Reproduce locally with `scripts/ci-local.sh`, which uses the same `PYTHONPATH`. In CI it is a *relative* path, so a test that spawns a subprocess with a different `cwd` must absolutise it |
| `replay_equivalence_gate.py` | The simulator gives the frozen fills for every scenario in `tests/replay-equivalence/` | See [Replay equivalence gate](../explanation/replay-equivalence-gate.md) |
| `gen_pyi_stubs.py --check` | The committed type stubs match the built module | Build `_lrvx`, run `python3 scripts/gen_pyi_stubs.py` |
| mypy and pyright | The examples type-check against the stubs | Fix the example, or the signature in `python/*.h` |
| `check_doc_examples.py --require-runtime` | `docs/examples/*.py` run | See [doc-gates.md](doc-gates.md) |
| `check_doc_blocks.py --require-runtime` | The Python blocks written in the pages run | Fix the page, or give it a setup file, see [doc-gates.md](doc-gates.md#check_doc_blockspy-the-block-on-the-page-must-run) |
| `rl_alpha_decay_gate.py` | The same policy on the same tape ends with close equity in `LrvxTradingEnv` and in `PaperBroker` | Find which of the two changed |

It also runs a few Python examples and the demo. The benchmarks run on a pull request that has the `bench` label.

The suite is not a list of files. `check_suite_discovery.py` fails CI if a test file would not be picked up, or if anyone lists files one by one.

### The other build jobs

Each one covers a compiler, a sanitizer or a configuration that `linux-gcc` does not. Clang, MSVC and clang-cl build the engine and run `ctest`. `sanitizers` runs the tests under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer. `connectors-build` builds the exchange connectors, and the `venue-*` jobs build the matching engine in its different configurations and check what each build leaves out. The rows of `build-matrix.yml` prove that the build flags work in the listed combinations.

### Tests run in parallel

The Linux jobs run `ctest -j"$(nproc)"`. Two kinds of tests carry a property for that:

- **A test that asserts how long something took** has `RUN_SERIAL`, so nothing runs beside it. This covers an upper bound on elapsed time and a comparison of two timings. A lower bound ("waited at least 50 ms") and a deadline that only stops a hung test do not need it.
- **The longest tests** have a `COST`, so ctest starts them first.

Both lists are at the end of `tests/CMakeLists.txt`, `venue/CMakeLists.txt` and `connectors/tests/CMakeLists.txt`. If you add a test that asserts elapsed time, add its name to the first list.

Test programs also share the machine. Let the system choose the port of a socket. Put temporary files in `std::filesystem::temp_directory_path()`: each test program of the core and the connectors has a temporary directory of its own, which is removed when the program ends. The venue tests do not have one, so build their file names with `tmpPath()` from `venue/tests/support/tmp_path.h`, which adds the process id.

### Downloads

The build clones some dependencies, such as simdjson. The workflows set `GIT_HTTP_LOW_SPEED_LIMIT` and `GIT_HTTP_LOW_SPEED_TIME`, so git gives up on a connection that has been silent for a minute. CMake then repeats the clone, up to three times. A workflow that builds the project needs the same two lines.

### Compiler caches

Every Linux job that compiles much, and the nightly macOS one, keeps its own ccache in the GitHub Actions cache, under a key of its own. Only a run on `main` saves one; a pull request restores the newest cache of `main`. Before saving, a green run deletes the objects that it did not use. Without that step a cache only grows, and GitHub evicts the caches of other jobs when the repository passes its limit.

Each run on `main` saves a new cache for every job, and nothing reads the one before it again. [`drop-old-caches.yml`](../../.github/workflows/drop-old-caches.yml) deletes those when a run on `main` ends, also when the next merge cancelled it. Otherwise three runs fill the limit of the repository, and the nightly jobs, whose caches are used once a day, start with none. `python3 scripts/ci_drop_old_caches.py lrvx/lrvx --dry-run` shows what it would delete now.

Until that run ends, the limit has to hold the old set and the new one. This is why the sanitizer jobs build with `-g1`, or `-gline-tables-only` on Clang, and not with `-g`: a sanitizer report shows functions and lines either way, and the cache takes about half the space.

If you add a job with a cache, make sure that its key does not start with the restore prefix of another job. `venue-lite-` as a prefix also matches `venue-lite-standalone-`, and then each job restores the other's objects. End the key with the hash of the build files and the run id, as the other jobs do, and if the workflow is a new one, add its name to `drop-old-caches.yml`. `scripts/tests/test_ci_drop_old_caches.py` checks all three.

`venue-lite` and `venue-lite-standalone` build without link-time optimisation on pull requests and on `main`. The weekly run builds them with it, as the preset does. `macos.yml` follows the same rule: its run on Sunday uses link-time optimisation, as the wheels do, and the other nights do not.

## Green does not mean checked

One step in this pipeline used to report success while checking less than its
name implied. It is fixed. The shape is worth knowing because it recurs.

### A sanitizer report inside a passing test

`ctest --output-on-failure` prints the output of the tests ctest decided had
failed. A test whose assertions all pass, but which printed a sanitizer report
on the way, is recorded as `Passed` and its output never reaches the log. The
undefined-behavior sanitizer does that by default: it prints
`runtime error: ...`, carries on, and the process exits 0.

That is the case sanitizers are run for. Twice during the 2026-09 audit a real
defect in production code turned up exactly that way, under fully green
assertions: a data race on the logger's file descriptor, and an out-of-bounds
vector read in the execution simulator. Both were found by hand, by re-running
with full output and grepping a few thousand lines of transcript.

The run reads its own transcript now. Every sanitizer job calls the suite
through [`scripts/run-with-sanitizer-scan.sh`](../../scripts/run-with-sanitizer-scan.sh).
It runs the command, keeps its exit code, and also scans ctest's per-test log —
`build/Testing/Temporary/LastTest.log`, which holds every test's output
whatever its verdict — for Address, Leak, Thread, Memory and
UndefinedBehavior report banners. A report fails the step even when the command
returned 0, and the failure names the test and the verdict ctest gave it.

Locally, same call:

```bash
scripts/run-with-sanitizer-scan.sh ctest --output-on-failure --test-dir build -j"$(nproc)"
```

`scripts/check_sanitizer_scan.py` keeps the wiring in place: a job that
compiles with `-fsanitize=` and does not wrap its test step fails the docs
gate. The matcher has a `--self-test` that feeds it every report shape it
claims to catch, plus text it must not match — an unwatched detector is not a
detector.

## The docs sync chain

The "verify-docs" gates each check that a generated artifact matches what's committed. Several of those artifacts depend on each other, so the order matters:

```
1. cmake --build build --target _lrvx   → Python module (only if you touched python/*.h or python/*.cpp)
2. scripts/gen_pyi_stubs.py             → .pyi from the built module (only after step 1)
3. scripts/gen_indicator_docs.py        → docs/reference/python/indicators.md
4. scripts/gen_api_index.py             → docs/reference/python/_api_index.md from .pyi
5. scripts/gen_llms_txt.py              → docs/llms.txt + llms-full.txt (embeds the pages from 3 and 4)
```

Steps 3 to 5 need no build and take about two seconds together. Run the three on every change; the exact commands are in [CONTRIBUTING.md](https://github.com/lrvx/lrvx/blob/main/.github/CONTRIBUTING.md#before-you-push).

## What fails first (debugging guide)

When CI is red, look at the topmost failed step:

- **format-check fails** → run `clang-format -i` on the listed files
- **verify-docs-current fails** → look at the specific step name; run the script it names
- **OS build fails** → reproduce locally with the matching toolchain (most issues are platform-specific compile errors visible in the log)
- **OS build but only on sanitizers** → the bug exists, sanitizers caught what regular tests missed; address it, don't disable the sanitizer

If `format-check` fails, the build jobs of `ci.yml` are `SKIPPED` (gray, not red). Fix the formatting; they run on the next push.

## Adding a new gate

To add a new check that should block builds:

1. Add a step under `verify-docs-current` (if it's a docs/sync check) or `format-check` (if it's a static check on source).
2. Make sure the script exits non-zero on failure with a clear `::error::` annotation.
3. Add it to `scripts/ci-local.sh`, which runs the same documentation gates.
4. A step in `format-check` also holds back the build jobs, which wait for that job, so keep it to seconds. A step in `verify-docs-current` does not.

If a check needs to run on every OS, put it in each OS build job instead. It does not start if `format-check` failed.

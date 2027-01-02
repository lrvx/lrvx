# Continuous Integration

lrvx uses GitHub Actions for continuous integration. The CI pipeline runs on every push to `main` and on every pull request. macOS and the Windows build with link-time optimisation run nightly and on request, see [Nightly and on request](#nightly-and-on-request). A pull request that changes no C++ runs only the jobs that can see its change, see [Pull requests without C++](../contributors/ci-pipeline.md#pull-requests-without-c).

## CI Matrix

| Job | Platform | Compiler | Build Type | Description |
|-----|----------|----------|------------|-------------|
| `format-check` | ubuntu-latest | - | - | Validates code formatting with clang-format |
| `verify-docs-current` | ubuntu-latest | - | - | Checks that the docs and the generated files match the code |
| `linux-gcc` | Ubuntu 24.04 | GCC 14 | Release | Main Linux build: the C++ tests, the Python tests and type stubs, the examples from the docs, the demo |
| `linux-clang` | Ubuntu 24.04 | Clang 18 + libc++ | Release | Clang with libc++ standard library |
| `sanitizers` | Ubuntu 24.04 | GCC 14 | Debug | ASan, UBSan and TSan: memory errors, undefined behavior, data races |
| `macos` | macOS latest | Apple Clang | Release | macOS compatibility, with UBSan (nightly, or by label) |
| `windows-msvc` | Windows latest | MSVC | Release | Windows with MSVC toolchain, without link-time optimisation: the C++ tests, the demo, and the Python module with two examples from the docs and the test of callbacks that call each other |
| `windows-lto` | Windows latest | MSVC | Release | The same with link-time optimisation, as in the released packages (nightly, or by label) |
| `windows-clang-cl` | Windows latest | Clang-CL | Release | Windows with Clang frontend |
| `connectors-build` | Ubuntu 24.04 | GCC 14 | Release | Native exchange connectors module |
| `venue-gate-reachability` | Ubuntu 24.04 | Clang 18 | - | Reads the code of the venue without building it: every path into matching applies its pre-trade checks |
| `venue-optional` | Ubuntu 24.04 | GCC 14 | Release | One build without the venue module, one with its engine and without its network part |
| `venue-lite` | Ubuntu 24.04 | GCC 14 | Release | The `LRVX_VENUE_LITE` profile: the venue and nothing else |
| `venue-lite-standalone` | Ubuntu 24.04 | GCC 14 | Release | The same profile from a copy that holds only the files of the venue |
| `affinity-tests` | Ubuntu 24.04 | GCC 14 | Release | Weekly, in two jobs: all tests with CPU affinity, and the benchmarks |
| `venue-deep-fuzz` | Ubuntu 24.04 | GCC 14 | Release | The venue fuzz tests with many more commands (weekly) |

A second workflow, `.github/workflows/build-matrix.yml`, configures and builds on ubuntu-24.04 in five flag combinations: `minimal-core`, `tests-only`, `python-only`, `connectors-bybit-only` and `production-typical`. An option that is off by default would otherwise break without anyone seeing it. `build-matrix.yml` checks the options one by one, `ci.yml` checks the platforms.

## Build Configuration

All builds except `sanitizers` use **Release mode only**. Debug builds are intentionally excluded because:

1. Sanitizers catch memory errors, undefined behavior and data races better than Debug assertions
2. Release mode tests the actual production code path
3. Reduces CI time and resource usage

## Sanitizers

The `sanitizers` job runs the test suite once under each of three sanitizers:

```yaml
matrix:
  sanitizer: [address, undefined, thread]
```

| Sanitizer | Detects |
|-----------|---------|
| AddressSanitizer | Buffer overflows, use-after-free, memory leaks |
| UndefinedBehaviorSanitizer | Signed overflow, null pointer dereference, alignment issues |
| ThreadSanitizer | Data races, lock-order inversions |

The builds are not optimised, except for ThreadSanitizer, which gets `-O1`: without it the suite is several times slower.

Sanitizer options:

```
ASAN_OPTIONS: detect_leaks=1:abort_on_error=1
UBSAN_OPTIONS: print_stacktrace=1:halt_on_error=1:abort_on_error=1
TSAN_OPTIONS: halt_on_error=0:exitcode=66:second_deadlock_stack=1
```

## Weekly Affinity Tests

CPU affinity tests run weekly (Sunday 3:00 UTC) because:

- Require `libnuma-dev` which isn't available on all platforms
- GitHub runners don't have isolated cores for reliable affinity testing
- Tests verify the affinity API works, not that it improves performance

## Nightly and on request

Besides the benchmarks, two jobs run on `main` every night. They are not among the checks that a pull request has to pass.

| Workflow | Time, UTC | Label | What it runs | Why it does not run on every push |
|----------|-----------|-------|--------------|-----------------------------------|
| `.github/workflows/windows-lto.yml` | 4:23 | `windows-lto` | The tests on MSVC with `/GL` + `/LTCG` | Linking about 280 executables with link-time optimisation takes 15 to 18 minutes, and no cache helps |
| `.github/workflows/macos.yml` | 5:23 | `macos` | The tests on macOS; on Sundays with link-time optimisation, as in the released packages | GitHub often has no free macOS machine |

To run one of them on a pull request, a maintainer adds its label: the job starts at once and repeats on every later push. Ask for the label in the pull request if your change touches:

- `macos`: the build files, sockets, threads or code under `__APPLE__`;
- `windows-lto`: the build options of MSVC, or code that behaves differently in the released Windows packages than in a local build.

To run one on a branch of the repository:

```bash
gh workflow run macos.yml --ref <branch>
gh workflow run windows-lto.yml --ref <branch>
```

## Running CI Locally

### Format Check

```bash
./scripts/check-format.sh
```

### Build with GCC

```bash
cmake -B build -G Ninja \
  -DCMAKE_CXX_COMPILER=g++-14 \
  -DCMAKE_BUILD_TYPE=Release \
  -DLRVX_BUILD_TESTS=ON \
  -DLRVX_BUILD_BENCHMARKS=ON \
  -DLRVX_BUILD_DEMO=ON \
  -DLRVX_ENABLE_LZ4=ON \
  -DLRVX_ENABLE_BACKTEST=ON

cmake --build build -j$(nproc)
ctest --output-on-failure --test-dir build -j$(nproc)
```

### Build with Sanitizers

```bash
cmake -B build -G Ninja \
  -DCMAKE_CXX_COMPILER=g++-14 \
  -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address" \
  -DCMAKE_BUILD_TYPE=Debug \
  -DLRVX_BUILD_TESTS=ON

cmake --build build
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 ctest --output-on-failure --test-dir build -j$(nproc)
```

## Dependencies

### Ubuntu

```bash
sudo apt-get install cmake ninja-build liblz4-dev g++-14
```

### macOS

```bash
brew install cmake ninja lz4
```

### Windows

Uses vcpkg for dependencies:

```powershell
vcpkg install lz4:x64-windows benchmark:x64-windows
```

Configure with `-DLRVX_FETCH_GTEST=ON`, which builds GoogleTest from source. A
test linked with the GoogleTest DLLs of vcpkg finds no tests, and ctest then
reports it as failed.

## See Also

- [Configuration](configuration.md) - Runtime configuration

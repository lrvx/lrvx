# Contributing

Guidelines for contributing to lrvx.

## Code Style

A `.clang-format` file is provided in the repository. All C++ code must be formatted before committing.

### clang-format Setup

CI checks formatting with one exact version, and other major versions format
differently. Install that one:

```bash
pip install "clang-format==18.1.8"
```

### Pre-commit Hook

`scripts/pre-commit` formats the changed C++ files and regenerates the files
that are built from other files in the repository. Turn it on once per
checkout:

```bash
git config core.hooksPath scripts
```

The packages it needs are in
[Before you push](https://github.com/lrvx/lrvx/blob/main/.github/CONTRIBUTING.md#before-you-push).
A commit that changes `python/*.h` or `python/*.cpp` also needs a built `_lrvx` module.

## Pull Request Process

1. Fork the repository
2. Create a feature branch from `main`
3. Make your changes
4. Add tests for new functionality
5. Run tests: `ctest --output-on-failure`
6. Format the code and regenerate the derived files. The commands are in
   [Before you push](https://github.com/lrvx/lrvx/blob/main/.github/CONTRIBUTING.md#before-you-push)
7. Submit a pull request

## Guidelines

- Use existing naming and directory conventions
- Add tests for new features
- Add benchmarks for performance-critical code
- Update documentation where appropriate
- Keep commits focused and atomic

## What to Contribute

lrvx welcomes contributions in these areas:

- **Features** — New functionality and capabilities
- **Connectors** — New exchange integrations
- **Bug fixes** — Correctness improvements
- **Performance** — Latency and throughput optimizations
- **Documentation** — Examples, tutorials, clarifications
- **Tests** — Improved coverage

## Build Options Reference

Artefact selection uses the `LRVX_BUILD_*` prefix; behaviour switches keep `LRVX_ENABLE_*`.

| Option | Default | Description |
|--------|---------|-------------|
| `LRVX_BUILD_TESTS` | `OFF` | Build unit tests |
| `LRVX_BUILD_BENCHMARKS` | `OFF` | Build benchmark binaries |
| `LRVX_BUILD_DEMO` | `OFF` | Build demo application |
| `LRVX_BUILD_TOOLS` | `OFF` | Build command-line tools (preagg_bars, etc.) |
| `LRVX_BUILD_PYTHON` | `OFF` | Build the Python module |
| `LRVX_BUILD_CAPI` | `OFF` | Build the internal C layer that the runner tests link. Not a public API (implies `LRVX_ENABLE_BACKTEST`) |
| `LRVX_BUILD_VENUE` | `ON` | Build the venue module: matching engine, clearing, venue risk (implies `LRVX_ENABLE_BACKTEST`) |
| `LRVX_VENUE_LITE` | `OFF` | Build only the venue, see [Build profiles](../venue/build-profiles.md) |
| `LRVX_BUILD_CONNECTORS` | `OFF` | Build the native exchange connectors module |
| `LRVX_CONNECTORS` | `""` | Semicolon-separated venue subset; empty = every venue under `connectors/src/` |
| `LRVX_ENABLE_BACKTEST` | `OFF` | Build backtest module (simulated execution). `LRVX_BUILD_VENUE=ON`, the default, turns it on |
| `LRVX_ENABLE_LZ4` | `ON` | Enable LZ4 compression for binary logs |
| `LRVX_VENDOR_LZ4` | `OFF` | Compile lz4 from source into lrvx instead of linking the system one |
| `LRVX_ENABLE_CPU_AFFINITY` | `OFF` | Enable CPU affinity and NUMA functionality |
| `LRVX_ENABLE_ONNX` | `OFF` | Enable ONNX Runtime inference nodes |
| `LRVX_ENABLE_AF_XDP` | `OFF` | Enable the AF_XDP receive path |
| `LRVX_FIX_TLS` | `OFF` | Build the TLS channel of the FIX initiator (needs OpenSSL) |
| `LRVX_ENABLE_TRACY` | `OFF` | Enable Tracy profiler integration |
| `LRVX_ENABLE_DEV_SETUP` | `OFF` | Install pre-commit hook automatically |
| `LRVX_NATIVE` | `ON` | Compile Release with `-march=native`. Turn OFF for distributable artifacts |
| `LRVX_LTO` | `ON` | Link-time optimisation in Release builds. Turn OFF for faster links |

Enable with:

```bash
cmake .. -DLRVX_BUILD_TESTS=ON -DLRVX_BUILD_BENCHMARKS=ON
```

## See Also

- [Quickstart](../tutorials/quickstart.md) — Build and run lrvx
- [Architecture](../explanation/architecture.md) — Understand the codebase

# Troubleshooting

This guide covers common problems with lrvx, the framework for building trading systems.

## The package does not install or import

- For Python, install with pip install lrvx in the environment that runs your strategy, then restart the interpreter before importing lrvx.
- For Node.js, install the scoped package with npm install @lrvx/lrvx.
- Check that your platform and language version match a published wheel or package before building from source.

## A connector is missing

Native exchange connectors build only with -DLRVX_BUILD_CONNECTORS=ON. The flag defaults to OFF so a backtest-only build does not pay the dependency cost. Read the connectors README for adapter notes before rebuilding.

## A build produces less than expected

The CMake options that gate bindings, demo, tools, tests, benchmarks and connectors default to OFF, so a bare cmake -B build produces only the core C++ static library. Enable the options you need from docs/build/feature-flags.md and configure again.

## Results differ between backtest, paper and live

- Confirm that the same strategy code, instrument and data range ran in each mode.
- Check fees and fill assumptions before comparing returns.
- Reduce the case to one instrument and a short period so the first diverging event is easy to find.

## Still stuck

Follow [SUPPORT.md](SUPPORT.md) and include your lrvx version, language binding, operating system, build options and a small reproduction. Do not include exchange credentials or other secrets.

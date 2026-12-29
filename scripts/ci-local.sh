#!/bin/bash
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="$ROOT_DIR/build"

cd "$ROOT_DIR"

echo "=== Format check ==="
./scripts/check-format.sh

PY="${PYTHON:-python3}"

# Mirror the linux-gcc job's configure: without CAPI and PYTHON this script
# builds fewer test targets than CI, so "ci-local.sh is green" would not mean CI
# will be.
echo "=== Clean build ==="
rm -rf "$BUILD_DIR"
cmake -B "$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DLRVX_BUILD_TESTS=ON \
    -DLRVX_BUILD_BENCHMARKS=ON \
    -DLRVX_BUILD_DEMO=ON \
    -DLRVX_ENABLE_LZ4=ON \
    -DLRVX_ENABLE_BACKTEST=ON \
    -DLRVX_BUILD_CAPI=ON \
    -DLRVX_BUILD_PYTHON=ON \
    -Dpybind11_DIR="$("$PY" -c 'import pybind11; print(pybind11.get_cmake_dir())' 2>/dev/null)"

echo "=== Build ==="
cmake --build "$BUILD_DIR" -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu)"

# Through the wrapper, same as CI: `ctest --output-on-failure` only prints the
# output of the tests ctest decided had failed, so a sanitizer report inside a
# test whose assertions passed never reaches the screen. The wrapper reads the
# per-test transcript and goes red on a report regardless of the exit code.
echo "=== C++ tests ==="
./scripts/run-with-sanitizer-scan.sh ctest --output-on-failure --test-dir "$BUILD_DIR"

echo "=== Python type stubs ==="
"$PY" scripts/gen_pyi_stubs.py --check

# Run the Python suite exactly the way CI does. This script used not to run
# it, which is how a test that spawns a subprocess with a *relative*
# PYTHONPATH passed locally (lrvx was pip-installed at an absolute path) and
# failed in CI. PYTHONPATH="$BUILD_DIR/python" reproduces the CI environment.
echo "=== Python test suite ==="
PYTHONPATH="$BUILD_DIR/python" "$PY" -m pytest python/tests -q

# This script builds the binding, so a skip for a missing one means the build
# it just did is not importable. LRVX_MCP_REQUIRE_DEPS turns that into a
# failure instead of a summary line that reads the same as a healthy run.
echo "=== lrvx-mcp test suite ==="
LRVX_MCP_REQUIRE_DEPS=1 PYTHONPATH="$BUILD_DIR/python" "$PY" -m pytest mcp/tests -q

echo "=== Demo ==="
./scripts/run-with-sanitizer-scan.sh "$BUILD_DIR/demo/lrvx_demo"

echo "=== Benchmarks ==="
./scripts/run-benchmarks.sh "$BUILD_DIR/benchmarks"

# Same set as the verify-docs-current job in .github/workflows/ci.yml, so a
# green local run means green docs in CI. See docs/contributors/doc-gates.md.
echo "=== Documentation gates ==="
"$PY" scripts/gen_indicator_docs.py
git diff --exit-code -- docs/ >/dev/null || {
  echo "error: docs/ out of sync with include/lrvx/indicator/registry.def" >&2
  echo "Run: $PY scripts/gen_indicator_docs.py" >&2
  exit 1
}
"$PY" scripts/gen_llms_txt.py --check
"$PY" scripts/gen_api_index.py --check
"$PY" scripts/check_error_codes.py
"$PY" scripts/check_test_gating.py
"$PY" scripts/check_thread_bodies_contained.py
"$PY" scripts/check_iteration_order.py
"$PY" scripts/check_suite_discovery.py
"$PY" -m pytest scripts/tests -q
"$PY" scripts/scan_sanitizer_reports.py --self-test
"$PY" scripts/check_sanitizer_scan.py
"$PY" scripts/check_doc_snippets.py --min-includes 30
"$PY" scripts/check_doc_symbols.py
"$PY" scripts/check_doc_cpp_examples.py
"$PY" scripts/check_doc_nav.py
"$PY" scripts/check_doc_links.py
"$PY" scripts/check_doc_conventions.py
"$PY" scripts/check_doc_examples.py
"$PY" scripts/sync_mcp_data.py --check
"$PY" scripts/check_dep_pins.py
"$PY" scripts/check_wheel_matrix.py

echo "=== All CI checks passed ==="

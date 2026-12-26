# Adding a C ABI Export

Step-by-step for adding a new function to the lrvx public C ABI surface (anything in `lrvx_capi.h`).

If you're adding an extension hook (PnLTracker, Executor, etc.), follow [extension-hook-pattern.md](extension-hook-pattern.md) instead — that's a specialized variant of this flow.

## Mental model

```
include/lrvx/capi/lrvx_capi_spec.hpp     ← you edit this (the IDL)
include/lrvx/capi/lrvx_capi.h            ← you make the same change here
        │
        │  bash tools/codegen/scripts/regenerate.sh
        ▼
tools/codegen/golden/lrvx_capi.{h,codon,md}  ← regenerated
include/lrvx/capi/lrvx_capi_layout.h      ← regenerated
codon/lrvx/layout.codon                   ← regenerated
.api/c-api.snapshot                       ← regenerated from lrvx_capi.h
mcp/lrvx_mcp/data/                        ← regenerated (MCP context)
        │
        │  you implement in src/capi/lrvx_capi.cpp
        ▼
liblrvx_capi.so                           ← compiled

then bindings:
  python/    pybind11 wrapper       (hand-written, calls lrvx_xxx_*)
  node/      NAPI wrapper           (hand-written)
  codon/     auto-imported via golden
  quickjs/   hand-written wrapper

then docs sync (full chain in ci-pipeline.md):
  scripts/gen_pyi_stubs.py     ← regenerates Python .pyi
  scripts/gen_indicator_docs.py ← regenerates the indicator pages
  scripts/gen_api_index.py     ← regenerates docs/reference/python/_api_index.md
  scripts/gen_llms_txt.py      ← regenerates docs/llms*.txt
  scripts/sync_mcp_data.py     ← regenerates mcp/lrvx_mcp/data/
```

## Step 1: edit the IDL and the header

In [`include/lrvx/capi/lrvx_capi_spec.hpp`](../../include/lrvx/capi/lrvx_capi_spec.hpp):

```cpp
LRVX_EXPORT(group = "your_group")
void lrvx_your_function(LrvxRunnerHandle runner,
                        uint32_t symbol,
                        double param);
```

Make the same declaration, without `LRVX_EXPORT`, in
[`include/lrvx/capi/lrvx_capi.h`](../../include/lrvx/capi/lrvx_capi.h). That
header is what the bindings include. It is kept by hand, because it carries
the calling contract and the comments on each function, and `regenerate.sh`
does not write it.

The `group = "..."` string is required — every export belongs to a group, and the [parity gate](parity-gate.md) checks per-group coverage in pybind11 / NAPI / codon.

If you're adding a new group, also add a stanza in [`tools/codegen/binding_parity.yaml`](../../tools/codegen/binding_parity.yaml). CI fails until you do.

## Step 2: regenerate codegen artifacts

```bash
bash tools/codegen/scripts/regenerate.sh
```

This single command updates:
- `tools/codegen/golden/lrvx_capi.{h,codon,md}` (the golden reference)
- `include/lrvx/capi/lrvx_capi_layout.h` and `codon/lrvx/layout.codon` (struct layouts)
- `.api/c-api.snapshot` (signature snapshot for ABI gating, read from `lrvx_capi.h`)
- `mcp/lrvx_mcp/data/*` (data the lrvx-mcp server bundles)

Then verify nothing drifted:

```bash
bash tools/codegen/scripts/check.sh
```

## Step 3: implement in C++

In [`src/capi/lrvx_capi.cpp`](../../src/capi/lrvx_capi.cpp):

```cpp
void lrvx_your_function(LrvxRunnerHandle h, uint32_t symbol, double param) {
  toRunner(h)->yourFunction(symbol, param);
}
```

If the function calls into C++ engine code that doesn't yet exist, write that first. The C ABI wrapper is a thin translation layer; business logic lives in `src/` proper.

## Step 4: build and test the C side

```bash
cmake --build build
ctest --test-dir build
```

Add a GTest case under `tests/` if the function has non-trivial semantics (anything beyond a one-line delegation). Pattern: `tests/test_capi_*.cpp` — link against `lrvx_capi`, exercise the function via the C ABI directly.

## Step 5: pybind11 wrapper

Open [`python/strategy_bindings.h`](../../python/strategy_bindings.h) (or the appropriate `python/*_bindings.h` file matching your group). Add a method on the relevant `Py*` class that calls your C ABI function. Then register it in the `py::class_<...>` block.

Example:

```cpp
class PyStrategyRunner {
  // ...
  void your_function(uint32_t symbol, double param) {
    lrvx_your_function(_runner, symbol, param);
  }
};
```

```cpp
py::class_<PyStrategyRunner>(m, "Runner")
    // ...
    .def("your_function", &PyStrategyRunner::your_function,
         py::arg("symbol"), py::arg("param"));
```

Build the Python module:

```bash
cmake --build build --target _lrvx
```

Regenerate the `.pyi` stubs (running pybind11 module is the source of truth):

```bash
PYTHONPATH=build/python python3 scripts/gen_pyi_stubs.py
```

## Step 6: NAPI wrapper

Open [`node/src/strategy.h`](../../node/src/strategy.h) (or the appropriate `node/src/*.h` file). Add an `InstanceMethod` entry to the class's `Init` and a corresponding method that calls the C ABI:

```cpp
Napi::Value yourFunction(const Napi::CallbackInfo& info) {
  uint32_t sym = symId(info[0]);
  double param = info[1].As<Napi::Number>().DoubleValue();
  lrvx_your_function(_handle, sym, param);
  return info.Env().Undefined();
}
```

Add the TypeScript declaration in [`node/index.d.ts`](../../node/index.d.ts):

```typescript
yourFunction(symbol: Symbol | number, param: number): void;
```

Rebuild and verify:

```bash
cd node && npm run build && npm run typecheck
node test/test_bindings.js
```

## Step 7: parity gate

If your group is new (not yet in `binding_parity.yaml`), add it. If your group exists, your function should be covered already — check by running:

```bash
python3 scripts/check_binding_parity.py
```

The gate scans the IDL for `LRVX_EXPORT(group = "X")` declarations and verifies every group has the declared classes / functions in pybind11 (`.pyi`) and NAPI (`.d.ts`).

For function-shaped groups (no class wrapping), list expected function names:

```yaml
your_group:
  pybind11: { status: required, functions: [your_function] }
  napi: { status: required, functions: [yourFunction] }
  codon: { status: required }
```

## Step 8: docs sync chain

Run the generators in order:

```bash
python3 scripts/gen_pyi_stubs.py        # 1. .pyi from the built module
python3 scripts/gen_indicator_docs.py   # 2. indicator pages from registry.def
python3 scripts/gen_api_index.py        # 3. docs/reference/python/_api_index.md from .pyi
python3 scripts/gen_llms_txt.py         # 4. docs/llms*.txt (embeds 2 and 3)
python3 scripts/sync_mcp_data.py        # 5. mcp/lrvx_mcp/data/
```

`regenerate.sh` already ran `sync_mcp_data.py` in step 2, but that was before
the bindings changed. It reads the `.pyi` and `.d.ts` files, so run it again.

Verify with `--check` flags before committing:

```bash
python3 scripts/gen_pyi_stubs.py --check
python3 scripts/gen_api_index.py --check
python3 scripts/gen_llms_txt.py --check
python3 scripts/sync_mcp_data.py --check
```

If any drifts, the generated form differs from what's in the repo — re-run the generator without `--check` and commit the diff.

## Step 9: commit

Stage the regenerated artifacts plus your new code:

```bash
git add include/lrvx/capi/lrvx_capi.h \
        include/lrvx/capi/lrvx_capi_spec.hpp \
        src/capi/lrvx_capi.cpp \
        .api/c-api.snapshot \
        include/lrvx/capi/lrvx_capi_layout.h \
        codon/lrvx/layout.codon \
        mcp/lrvx_mcp/data/ \
        tools/codegen/golden/ \
        python/lrvx/_lrvx/__init__.pyi \
        docs/reference/python/_api_index.md \
        docs/llms*.txt \
        python/<your binding header> \
        node/src/<your binding header> \
        node/index.d.ts \
        tools/codegen/binding_parity.yaml \
        tests/<your test>.cpp
```

Don't `git add -A` — `analysis/` and `build*/` are gitignored but other untracked artifacts (screenshots, scratch notes) might be present and shouldn't go in the commit.

## CI

If everything above passes locally, CI will pass too — the same scripts run there. The fast-fail pipeline ([ci-pipeline.md](ci-pipeline.md)) runs `format-check` and `verify-docs-current` before the OS build matrix, so if you forgot to regenerate something the failure surfaces in ~30 seconds.

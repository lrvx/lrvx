# tools/codegen — IDL-driven code generation for the lrvx C API

Generates `lrvx_capi.h`, Codon `from C import` declarations, a Markdown
C-API reference for AI agents, and the IR / binding-manifest snapshots
that `lrvx-mcp` ships, all from a single annotated source of truth in
`include/lrvx/capi/lrvx_capi_spec.hpp`.

Status: **full coverage** + three header emitters (`emit-capi`,
`emit-codon`, `emit-llms`) plus `lrvx_codegen.manifest` for the
lrvx-mcp data bundle. The spec covers ~340 functions, ~32 handles,
~41 structs, ~33 callback typedefs, and 2 enums in the live
`lrvx_capi.h`. The CI gate enforces function, macro-constant, and
struct-field equivalence (`--require-full-coverage`; enums and unions
are not yet compared) and committed-vs-fresh equality across all
three golden artifacts and the bundled MCP data.

The pybind11 (Python) and NAPI (Node) bindings expose richer
language-native APIs and are not codegen-driven; their stubs
(`.pyi`, `.d.ts`) come from binding-side tooling
(`scripts/gen_pyi_stubs.py`, hand-written `node/index.d.ts`). Codegen
focuses on FFI consumers that mirror the C surface 1:1 — Codon,
QuickJS, Rust FFI, Go cgo, Python ctypes.

## Quick start

```bash
# bootstrap venv and install deps
bash tools/codegen/setup.sh

# regenerate the golden header from the spec
bash tools/codegen/scripts/regenerate.sh

# run all checks (CI-equivalent)
bash tools/codegen/scripts/check.sh
```

## What lives where

```
tools/codegen/
├── README.md
├── requirements.txt              # libclang dep (PyPI package)
├── setup.sh                      # creates .venv, installs deps
├── scripts/
│   ├── check.sh                  # CI-equivalent local check
│   └── regenerate.sh             # regenerate golden output
├── lrvx_codegen/
│   ├── ir.py                     # IR dataclasses (Module, Function, ...)
│   ├── extractor.py              # libclang AST → IR
│   ├── emit_capi.py              # IR → lrvx_capi.h text
│   ├── emit_codon.py             # IR → Codon `from C import` block
│   ├── emit_llms.py              # IR → Markdown reference
│   ├── manifest.py               # IR → lrvx-mcp data bundles (JSON)
│   ├── abi_snapshot.py           # extract / diff `.api/c-api.snapshot`
│   ├── check_signatures.py       # diff two C headers (sigs only)
│   └── cli.py                    # python -m lrvx_codegen.cli ...
├── golden/
│   ├── lrvx_capi.h               # committed C header
│   ├── lrvx_capi.codon           # committed Codon FFI block
│   └── lrvx_capi.md              # committed Markdown reference
├── tests/
│   ├── test_annotation_parser.py
│   ├── test_extractor.py
│   ├── test_emit_capi.py
│   ├── test_emit_codon.py
│   ├── test_emit_llms.py
│   ├── test_abi_snapshot.py
│   └── test_check_signatures.py
└── .venv/                        # gitignored

include/lrvx/capi/
├── lrvx_export.h                 # LRVX_EXPORT(...) macro definition
├── lrvx_capi_spec.hpp            # the IDL — annotated declarations
├── lrvx_capi.h                   # the live C header, kept by hand
└── ...
```

## How a function flows from spec to generated header

1. **Author** annotates a free function in `lrvx_capi_spec.hpp`:

   ```cpp
   LRVX_EXPORT(group="indicator")
   void lrvx_indicator_ema(const double* input, size_t len, size_t period,
                           double* output);
   ```

2. **Codegen** parses the spec via libclang; the `[[clang::annotate(...)]]`
   attribute injected by the macro carries the metadata into the AST.
   `lrvx_codegen.extractor` collects every annotated declaration into an IR
   `Module`.

3. **Emit** walks the IR and produces `golden/lrvx_capi.h`. Functions are
   grouped by their `group=` annotation; output ordering and formatting are
   deterministic.

4. **Check** diffs the generated header against the live `lrvx_capi.h`
   parsed by libclang. Mismatches in name/return-type/param-types fail CI;
   functions in the live header but not yet in the spec are reported as
   informational coverage gaps (the prototype legitimately covers a subset).

## Annotation vocabulary (initial)

`LRVX_EXPORT(...)` accepts these keys (see `include/lrvx/capi/lrvx_export.h`
for the source-side reference):

| key                    | meaning                                                      |
|------------------------|--------------------------------------------------------------|
| `c_name="..."`         | C symbol name (default: spec declaration's name)             |
| `group="..."`          | section in the emitted header                                |
| `handle="..."`         | declaration creates an opaque-handle typedef                 |
| `on_handle="..."`      | method takes an existing handle as first arg                 |
| `return_kind="..."`    | hint for return convention (`order_id`, `bool_u8`, …)        |
| `pointer_out_wrapper`  | auto-emit `*_p` Codon/QuickJS variant                        |
| `callback_bundle`      | this struct is a callback bundle                             |
| `internal_only`        | suppress codegen output                                      |

Bare flags (no `=value`) are parsed as flag-keys with empty string values.
Unknown keys are kept on the IR for emitters to consume.

## Adding a new function to the slice

1. Add an annotated declaration to `lrvx_capi_spec.hpp`, and the same
   declaration to `include/lrvx/capi/lrvx_capi.h`.
2. Run `tools/codegen/scripts/regenerate.sh`.
3. Commit both headers and everything the script changed together. CI
   rejects drift between them.

## Adding a new emitter

Each emitter consumes the same `ir.Module` and produces a single
artifact. Drop a new file under `lrvx_codegen/`:

```python
# emit_pyi.py
from . import ir

def emit(module: ir.Module) -> str:
    out = []
    for fn in module.functions:
        out.append(f"def {fn.name}(...) -> {map_type(fn.return_type)}: ...")
    return "\n".join(out)
```

Wire it in `cli.py` as a new subcommand. The IR is the contract —
emitters don't know about libclang.

`lrvx_codegen.manifest` is a slightly different shape: rather than
emitting one text artifact, it produces JSON dicts (IR snapshot,
binding manifest, examples index) that `scripts/sync_mcp_data.py`
ships into the lrvx-mcp wheel.

## CI gate

`.github/workflows/codegen.yml` runs `tools/codegen/scripts/check.sh` on
every push and PR. Failure modes:

- **Golden drift** — spec edited without regenerating one of
  `golden/lrvx_capi.h`, `golden/lrvx_capi.codon`, or `golden/lrvx_capi.md`.
  Fix: run `regenerate.sh`, commit.
- **Signature mismatch** — codegen output disagrees with live `lrvx_capi.h`
  on a function the spec covers (full coverage required). Fix: align spec
  or live header.
- **ABI break** — a function was removed from the live `lrvx_capi.h` or
  its signature changed, and no commit on the PR carries `BREAKING:` in
  its message. Fix: include `BREAKING:` in a commit message and refresh
  `.api/c-api.snapshot` via `tools/codegen/scripts/regenerate.sh`.
- **Tests** — anything in `tools/codegen/tests/` fails.

## ABI snapshot

`.api/c-api.snapshot` is a deterministic, human-readable serialization
of the C API surface
(`name|return_type|param_type_1|...`, sorted by name). CI re-derives a
fresh snapshot from the current `lrvx_capi.h` and diffs against the
committed file:

- **Added function** — non-breaking; logged and allowed.
- **Removed or shape-changed function** — breaking; fails CI unless a
  commit on the PR carries `BREAKING:` at the start of its subject line.

The intent is that an FFI consumer pinning a specific `lrvx_capi.h`
version can rely on every later release whose `BREAKING:` count hasn't
ticked still being a drop-in replacement.

## Known limitations

- libclang version is locked via the `libclang` PyPI package's pinned
  version (`requirements.txt`); CI installs from the same pin.
- Templates (`IndicatorGraph`, `MultiTimeframeAggregator`) are exposed
  through hand-written wrappers rather than templated codegen — the
  IDL keeps a flat C-shaped surface on purpose.

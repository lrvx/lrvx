# Contributor Guide

Internal architecture and workflow documentation for people *changing* lrvx (not consuming it). User-facing API docs live elsewhere — start at the top of [docs/](../index.md).

## Start here

| If you want to... | Read |
|---|---|
| Understand how the Python module sits on the C++ engine | [architecture-overview.md](architecture-overview.md) |
| Add a callback hook (PnLTracker / Executor / etc.) | [extension-hook-pattern.md](extension-hook-pattern.md) |
| Debug CI / understand which scripts regenerate what | [ci-pipeline.md](ci-pipeline.md) |
| Put a C++ test under the right build flag | [test-gating.md](test-gating.md) |
| Know what the documentation checks look at | [doc-gates.md](doc-gates.md) |

## Mental model in one paragraph

lrvx is a C++ engine with a Python module on top. The engine is in `include/lrvx/` and `src/`. The Python module is hand-written pybind11 code in `python/*.h`, compiled into one extension, `lrvx._lrvx`, and wrapped by the pure-Python package in `python/lrvx/`. Most of it wraps the C++ classes directly. The live `Runner` and its hooks go through a small internal C layer in `src/capi/`, which is compiled into the module and is not a public interface. The type stubs in `python/lrvx/_lrvx/` are generated from the built module by `scripts/gen_pyi_stubs.py`, and CI fails when they are out of date. CI is structured fast-fail: the format check runs first, and the builds only start if it passes.

## When to update these docs

- **Changing how Python reaches the engine**: update `architecture-overview.md`.
- **Adding a doc-sync script**: add it to the docs sync chain in `ci-pipeline.md`, to `scripts/pre-commit` and to `.github/CONTRIBUTING.md`.
- **Adding a new gate to CI**: document it in the tables under "What runs in each gate" in `ci-pipeline.md`.

This is a small set of docs by design — we don't need formal ADRs for every implementation choice. If a decision is non-obvious enough to warrant explanation, it goes inline in the relevant guide above.

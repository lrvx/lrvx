# Architecture for contributors

One C++ engine, one Python module on top of it. This page says what lives where, how a Python call reaches the engine and which files a change has to touch. For the engine's own design (buses, books, strategies) read [Architecture](../explanation/architecture.md).

## Layers

```
┌──────────────────────────────────────────────────────────────┐
│  python/lrvx/          the package users import: pure Python │
│                        modules, type stubs, py.typed         │
└──────────────────────────────────────────────────────────────┘
                              │ re-exports
                              ▼
┌──────────────────────────────────────────────────────────────┐
│  python/lrvx.cpp       the compiled extension lrvx._lrvx     │
│  python/*.h            one pybind11 header per area          │
└──────────────────────────────────────────────────────────────┘
                              │ includes and links
                              ▼
┌──────────────────────────────────────────────────────────────┐
│  include/lrvx/, src/, venue/        the C++ engine           │
└──────────────────────────────────────────────────────────────┘
```

## The C++ engine

The engine is the static library `lrvx`. A C++ user links it and includes `lrvx/...` headers; nothing in it knows about Python. Behaviour, arithmetic and validation belong here, so a C++ strategy and a Python strategy get the same numbers.

## The Python module

`python/lrvx.cpp` defines the extension and calls one `bindXxx(m)` function per area. Each function lives in a header of its own, such as `python/book_bindings.h` or `python/indicator_bindings.h`. The headers are written by hand.

A binding header does four things:

- converts arguments, for example `float` to the fixed-point `Price`, or a numpy array to a span;
- checks them and raises `ValueError` or `lrvx.LrvxError` with a [documented code](../errors/index.md);
- calls the C++ class;
- returns plain Python values, dicts or numpy arrays.

Two helpers are shared. `python/series_arg.h` reads numpy arguments. `python/callback_guard.h` is the one policy for a Python callback that raises: the exception stops there, its text goes to the log, and a pre-trade gate that raised denies the order. No binding has rules of its own for this. The user-side description is [When a callback raises](../bindings/python.md#when-a-callback-raises).

`python/lrvx/` is the package around the extension. `__init__.py` re-exports the compiled names. The other modules, such as `lrvx.paper`, `lrvx.ccxt` and `lrvx.exits`, are pure Python. A feature that needs no speed and has no C++ user can be only there.

### Type stubs

The files under `python/lrvx/_lrvx/` are type stubs. `scripts/gen_pyi_stubs.py` writes them from the built module, so they are never edited by hand. The docstrings in `python/*.h` end up in the stubs and in the [API index](../reference/python/_api_index.md). Write them for the user of the function.

## Where a change goes

| You want to | Touch |
|---|---|
| Change behaviour | `include/lrvx/`, `src/`, and a test in `tests/` |
| Expose a C++ class or function to Python | the matching `python/*_bindings.h`, a test in `python/tests/`, then the stubs |
| Add a Python-only helper | `python/lrvx/`, and a test in `python/tests/` |
| Add an indicator | [Add an indicator](../how-to/add-an-indicator.md) |
| Add a callback hook | [Extension hook pattern](extension-hook-pattern.md) |

After a change in `python/*.h` or `python/lrvx.cpp`, build `_lrvx` and regenerate the stubs. The commands are in [CONTRIBUTING.md](https://github.com/lrvx/lrvx/blob/main/.github/CONTRIBUTING.md#python-type-stubs).

## Build and packaging

| Part | CMake target | Distributed as |
|---|---|---|
| C++ engine | `lrvx` (static library) | source, installed with `cmake --install` and found with `find_package(lrvx)` |
| Python module | `_lrvx`, with `LRVX_BUILD_PYTHON=ON` | the `lrvx` wheel on PyPI |

The build puts the module at `build/python/lrvx/_lrvx.*.so` with the package files beside it, so `PYTHONPATH=build/python python3` imports the tree you have just built.

## Where to look next

- **Adding an extension hook** (PnLTracker / Executor / etc.): see [extension-hook-pattern.md](extension-hook-pattern.md).
- **CI pipeline** (fast-fail, docs sync chain): see [ci-pipeline.md](ci-pipeline.md).

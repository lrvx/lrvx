"""The Python binding must check the C ABI version at import.

``include/lrvx/capi/lrvx_capi.h`` says to "compare LRVX_CAPI_ABI_VERSION
against lrvx_capi_abi_version() once at startup and refuse the mismatch":
the structs on that boundary carry no reserved tail, so a header/library
skew shows up as wrong numbers rather than a failed load. No binding did
the comparison.

The refusal itself is pinned in C++ (tests/test_capi_abi_check.cpp), which
can force a wrong number. What Python can observe is that the check has
something to compare: the version the extension was compiled against and
the version the library reports, both exposed, and equal.
"""
from __future__ import annotations

from pathlib import Path

import lrvx


def test_the_compiled_against_abi_version_is_exposed() -> None:
    assert isinstance(lrvx.CAPI_ABI_VERSION, int)
    assert lrvx.CAPI_ABI_VERSION > 0


def test_the_runtime_abi_version_is_exposed() -> None:
    assert isinstance(lrvx.capi_abi_version(), int)
    assert lrvx.capi_abi_version() > 0


def test_the_two_abi_versions_agree() -> None:
    assert lrvx.capi_abi_version() == lrvx.CAPI_ABI_VERSION, (
        "the extension was built against C ABI version "
        f"{lrvx.CAPI_ABI_VERSION} but links a library reporting "
        f"{lrvx.capi_abi_version()}"
    )


# ── The check has to run, not merely be available ─────────────────────

# Both numbers above are read from the same macro and the same C function
# whether or not the module init ever compared them, so their equality
# cannot tell a binding that checks from one that does not. The comparison
# happens once, in PYBIND11_MODULE, before anything else is bound -- and
# an import that finds a skew has to fail, not warn. Reading the init
# source is the only place that distinction is visible from here: a
# mismatch cannot be constructed at runtime, because the extension carries
# its own copy of the C API and there is no second library for it to
# disagree with.

REPO_ROOT = Path(__file__).resolve().parents[2]


def _module_init_source() -> str:
    return (REPO_ROOT / "python" / "lrvx.cpp").read_text()


def test_the_module_init_compares_the_two_versions() -> None:
    source = _module_init_source()
    assert "checkAbiVersion(LRVX_CAPI_ABI_VERSION" in source, (
        "python/lrvx.cpp no longer runs the shared ABI check at import; "
        "CAPI_ABI_VERSION and capi_abi_version() would still agree"
    )


def test_a_mismatch_fails_the_import() -> None:
    source = _module_init_source()
    at = source.index("checkAbiVersion(LRVX_CAPI_ABI_VERSION")
    following = source[at:at + 400]
    assert "throw" in following, (
        "the ABI check runs but nothing refuses the import:\n" + following
    )
    assert "import_error" in following, (
        "the refusal is not an ImportError, so `import lrvx` succeeds anyway:\n"
        + following
    )

"""Signature-diff tests."""
from __future__ import annotations

from pathlib import Path

import pytest

from lrvx_codegen import check_signatures, cli


def _write_header(p: Path, body: str) -> Path:
    p.write_text(
        "#pragma once\n#include <stdint.h>\n#include <stddef.h>\n" + body
    )
    return p


def test_signature_match(tmp_path):
    a = _write_header(
        tmp_path / "a.h",
        "int32_t lrvx_x(int32_t y);\nvoid lrvx_y(double *out);\n",
    )
    b = _write_header(
        tmp_path / "b.h",
        # Same shapes, different param names — equivalence is by type only.
        "int32_t lrvx_x(int32_t z);\nvoid lrvx_y(double *result);\n",
    )
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert mismatches == []
    assert missing == []
    assert extra == []


def test_arity_mismatch(tmp_path):
    a = _write_header(tmp_path / "a.h", "int32_t lrvx_x(int32_t y);\n")
    b = _write_header(tmp_path / "b.h", "int32_t lrvx_x(int32_t y, int32_t z);\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert len(mismatches) == 1
    assert mismatches[0].reason == "arity"


def test_return_type_mismatch(tmp_path):
    a = _write_header(tmp_path / "a.h", "int32_t lrvx_x(void);\n")
    b = _write_header(tmp_path / "b.h", "int64_t lrvx_x(void);\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert len(mismatches) == 1
    assert mismatches[0].reason == "return-type"


def test_param_type_mismatch(tmp_path):
    a = _write_header(tmp_path / "a.h", "void lrvx_x(const double *p);\n")
    b = _write_header(tmp_path / "b.h", "void lrvx_x(double *p);\n")  # missing const
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert len(mismatches) == 1
    assert mismatches[0].reason == "param-type"


def test_missing_function_is_informational(tmp_path):
    a = _write_header(tmp_path / "a.h", "void lrvx_a(void);\nvoid lrvx_b(void);\n")
    b = _write_header(tmp_path / "b.h", "void lrvx_a(void);\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert mismatches == []
    assert missing == ["lrvx_b"]
    assert extra == []


def test_extra_function_is_informational(tmp_path):
    a = _write_header(tmp_path / "a.h", "void lrvx_a(void);\n")
    b = _write_header(tmp_path / "b.h", "void lrvx_a(void);\nvoid lrvx_b(void);\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert mismatches == []
    assert missing == []
    assert extra == ["lrvx_b"]


@pytest.mark.parametrize(
    ("declaration", "name"),
    [
        ("void lrvx_probe(void);\n", "lrvx_probe"),
        ("#define LRVX_PROBE 1\n", "LRVX_PROBE"),
        ("typedef struct { uint64_t id; } LrvxProbe;\n", "LrvxProbe"),
    ],
    ids=("function", "macro", "struct"),
)
@pytest.mark.parametrize("require_full_coverage", [False, True], ids=("informational", "strict"))
def test_cli_extra_generated_declaration_obeys_full_coverage(
    tmp_path, capsys, declaration, name, require_full_coverage
):
    live = _write_header(tmp_path / "live.h", "void lrvx_existing(void);\n")
    generated = _write_header(
        tmp_path / "generated.h", "void lrvx_existing(void);\n" + declaration
    )
    argv = ["check", "--expected", str(live), "--actual", str(generated)]
    if require_full_coverage:
        argv.append("--require-full-coverage")

    result = cli.main(argv)
    captured = capsys.readouterr()

    if require_full_coverage:
        assert result == 1
        assert "EXTRA IN CODEGEN (missing from lrvx_capi.h):" in captured.err
        assert name in captured.err
        assert "Add these declarations to include/lrvx/capi/lrvx_capi.h." in captured.err
    else:
        assert result == 0
        assert "extra in codegen (informational):" in captured.err
        assert name in captured.err


# check() used to index function
# declarations only -- parsed without PARSE_DETAILED_PROCESSING_RECORD, so
# macros never entered libclang's AST, and struct fields were never
# visited at all. Deleting every LRVX_SIGNAL_TYPE_* constant, or slipping
# an extra field into LrvxSignal, passed --require-full-coverage clean.
# These tests pin macro and struct-field comparison down directly.


def test_macro_value_mismatch_is_caught(tmp_path):
    a = _write_header(tmp_path / "a.h", "#define LRVX_SIGNAL_TYPE_LIMIT 1\n")
    b = _write_header(tmp_path / "b.h", "#define LRVX_SIGNAL_TYPE_LIMIT 2\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert len(mismatches) == 1
    assert mismatches[0].reason == "macro-value"
    assert mismatches[0].name == "LRVX_SIGNAL_TYPE_LIMIT"


def test_macro_missing_from_actual_is_informational(tmp_path):
    a = _write_header(
        tmp_path / "a.h",
        "#define LRVX_SOME_CONST 0\n#define LRVX_OTHER_CONST 1\n",
    )
    b = _write_header(tmp_path / "b.h", "#define LRVX_SOME_CONST 0\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert mismatches == []
    assert missing == ["LRVX_OTHER_CONST"]


def test_macros_pulled_in_via_include_are_not_compared(tmp_path):
    # stdint.h / stddef.h macros must not leak into the diff just because
    # PARSE_DETAILED_PROCESSING_RECORD makes libclang see them too.
    a = _write_header(tmp_path / "a.h", "int32_t lrvx_x(int32_t y);\n")
    b = _write_header(tmp_path / "b.h", "int32_t lrvx_x(int32_t y);\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert mismatches == []
    assert missing == []
    assert extra == []


def test_struct_field_count_mismatch_is_caught(tmp_path):
    a = _write_header(
        tmp_path / "a.h",
        "typedef struct { uint64_t order_id; uint8_t side; } LrvxSignal;\n",
    )
    b = _write_header(
        tmp_path / "b.h",
        "typedef struct { uint64_t order_id; uint8_t side; double extra; } "
        "LrvxSignal;\n",
    )
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert len(mismatches) == 1
    assert mismatches[0].reason == "struct-field-count"
    assert mismatches[0].name == "LrvxSignal"


def test_struct_field_type_mismatch_is_caught(tmp_path):
    a = _write_header(
        tmp_path / "a.h",
        "typedef struct { uint64_t order_id; uint8_t side; } LrvxSignal;\n",
    )
    b = _write_header(
        tmp_path / "b.h",
        "typedef struct { uint64_t order_id; uint32_t side; } LrvxSignal;\n",
    )
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert len(mismatches) == 1
    assert mismatches[0].reason == "struct-field"
    assert mismatches[0].name == "LrvxSignal"


def test_matching_struct_and_macro_is_clean(tmp_path):
    body = (
        "#define LRVX_SIGNAL_TYPE_MARKET 0\n"
        "typedef struct { uint64_t order_id; uint8_t side; } LrvxSignal;\n"
    )
    a = _write_header(tmp_path / "a.h", body)
    b = _write_header(tmp_path / "b.h", body)
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert mismatches == []
    assert missing == []
    assert extra == []


def test_known_missing_macros_exemption_does_not_hide_a_value_mismatch(monkeypatch, tmp_path):
    # The exemption must only suppress "absent from actual"; a macro that
    # IS present in actual, with the wrong value, is a real regression and
    # must still fail even if its name is in KNOWN_MISSING_MACROS.
    #
    # KNOWN_MISSING_MACROS is empty on a healthy checkout (every macro the
    # spec exports lands in the golden artifacts), so this test patches in
    # a throwaway entry rather than depending on the real set having
    # members -- the exemption mechanism is what's under test, not any
    # specific still-open gap.
    name = "LRVX_TEST_ONLY_EXEMPTED_MACRO"
    monkeypatch.setattr(check_signatures, "KNOWN_MISSING_MACROS", {name})
    a = _write_header(tmp_path / "a.h", f"#define {name} 0\n")
    b = _write_header(tmp_path / "b.h", f"#define {name} 99\n")
    mismatches, missing, extra = check_signatures.check(
        expected_header=a, actual_header=b
    )
    assert len(mismatches) == 1
    assert mismatches[0].reason == "macro-value"
    assert mismatches[0].name == name


def test_known_missing_macros_is_empty():
    # The spec now has a macro-constant IDL group (lrvx::export_macro(...)
    # markers in lrvx_capi_spec.hpp), so every macro the live header
    # declares can be taught to the spec and land in the golden artifacts.
    # A name reappearing here means a macro exists without that marker --
    # add the marker in the spec instead of re-exempting it.
    assert check_signatures.KNOWN_MISSING_MACROS == set()

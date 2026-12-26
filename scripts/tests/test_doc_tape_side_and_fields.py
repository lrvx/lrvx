"""The recording docs agree with `binary_format_v1.h` on the tape records.

Two pages once said that side 1 is a buy, so a tape written from them had
every aggressor inverted with no error on read, and the C++ example used
field names the records do not have.
"""
from __future__ import annotations

import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HEADER = REPO / "include" / "lrvx" / "replay" / "binary_format_v1.h"
TUTORIAL = REPO / "docs" / "tutorials" / "recording-data.md"
FORMAT_PAGE = REPO / "docs" / "reference" / "api" / "replay" / "binary_format.md"


def _fields(struct: str) -> set[str]:
    body = re.search(rf"struct alignas\(8\) {struct}\n\{{\n(.*?)\n\}};",
                     HEADER.read_text(), re.S).group(1)
    return set(re.findall(r"^\s*\w+ (\w+)\{", body, re.M))


def test_format_page_says_zero_is_a_buy():
    row = next(ln for ln in FORMAT_PAGE.read_text().splitlines()
               if re.match(r"\|\s*44\s*\|\s*1\s*\|\s*side\b", ln))
    assert "0=buy, 1=sell" in row


def test_tutorial_maps_a_buy_to_zero():
    text = TUTORIAL.read_text()
    assert "isBuy ? 0 : 1" in text
    assert "isBuy ? 1 : 0" not in text


def test_tutorial_uses_the_record_field_names():
    text = TUTORIAL.read_text()
    for struct, variable in (("TradeRecord", "record"), ("BookRecordHeader", "header")):
        used = set(re.findall(rf"\b{variable}\.(\w+) = ", text))
        for init in re.findall(rf"{struct} \w+\s*\{{(.*?)\}};", text, re.S):
            used |= set(re.findall(r"\.(\w+) = ", init))
        assert used, f"no {struct} fields found in the tutorial"
        assert used <= _fields(struct), sorted(used - _fields(struct))

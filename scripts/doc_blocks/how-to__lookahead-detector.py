from check_doc_blocks import DOCS_DIR, python_blocks

import lrvx.lookahead

# The blocks are examples of wrong code. Hand them to the lint and compare its
# findings with their comments.
for block in python_blocks(DOCS_DIR / "how-to/lookahead-detector.md"):
    code = "def on_bar():\n" + "\n".join("    " + line for line in block.lines)
    found = {f.line - 2 for f in lrvx.lookahead.analyze_source(code).findings}
    for number, line in enumerate(block.lines):
        if "# not flagged" in line:
            assert number not in found, line
        elif "# flagged" in line:
            assert number in found, line
    assert found, code

i, j = 100, 1
arr = close = given_closes()

SKIP = {
    "df['next_close'] = df['close'].shift(-1)": "an example of wrong pandas code",
    "df.iloc[i:i+3, 0]        # flagged: the next two rows of one column":
        "an example of wrong pandas code",
}

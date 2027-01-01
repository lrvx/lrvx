"""check_engine_portability.py finds what a test without sockets cannot build.

The build with LRVX_VENUE_PERIMETER=OFF leaves out only the tests that name a
gateway header themselves. One that takes the gateways from a helper in
venue/tests/support stays in it, and Windows does not build it.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "check_engine_portability.py"

HELPER = '#include "peers.h"\n'
PEERS = "#include <sys/socket.h>\n"
GUARDED = f"#ifndef _WIN32\n{PEERS}#endif\n"


def _check(root: Path, files: dict[str, str]) -> subprocess.CompletedProcess[str]:
    for name, text in files.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
    return subprocess.run([sys.executable, str(SCRIPT)], cwd=root, capture_output=True, text=True)


@pytest.mark.parametrize("peers, named, expected", [
    (PEERS, "", 1),
    (GUARDED, "", 0),
    (PEERS, '#include "lrvx-venue/tcp_gateway.h"\n', 0),
])
def test_a_helper_that_needs_sockets(tmp_path, peers, named, expected):
    done = _check(tmp_path, {
        "venue/tests/test_venue_orders.cpp": f'#include "support/venue.h"\n{named}',
        "venue/tests/support/venue.h": HELPER,
        "venue/tests/support/peers.h": peers,
    })
    assert done.returncode == expected, done.stdout + done.stderr
    assert ("test_venue_orders.cpp: venue.h -> peers.h" in done.stdout) == bool(expected)


@pytest.mark.parametrize("posix", ["pthread.h", "unistd.h", "sys/resource.h"])
def test_a_header_of_the_engine_that_needs_posix(tmp_path, posix):
    done = _check(tmp_path, {
        "venue/tests/test_venue_book.cpp": '#include "lrvx-venue/book.h"\n',
        "venue/include/lrvx-venue/book.h": '#include "lrvx/util/clock.h"\n',
        "include/lrvx/util/clock.h": f"#include <{posix}>\n",
    })
    assert done.returncode == 1, done.stdout + done.stderr
    assert "test_venue_book.cpp: book.h -> clock.h" in done.stdout

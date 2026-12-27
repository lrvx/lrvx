"""``dry_run`` and ``active`` reach the engine only as real booleans.

The five mutating tools act on a running engine, and an agent can send any
JSON value for these two flags. A value that is not a boolean has to come
back as an error with nothing sent, both through the tool dispatch and from
the functions in ``lrvx_mcp.tools.control``.
"""
from __future__ import annotations

import json
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

import pytest

from lrvx_mcp.tools import control

from .test_tool_dispatch import _call_full

# One call per mutating tool that has exactly one effect when dry_run is false.
TOOLS: dict[str, dict[str, Any]] = {
    "place_order": {"account": "bybit-prod", "symbol": 1, "side": "buy", "qty": 1.0},
    "cancel_order": {"account": "bybit-prod", "order_id": 42},
    "cancel_all": {"account": "bybit-prod", "symbol": 7},
    "flatten_positions": {"account": "bybit-prod"},
    "set_kill_switch": {"active": False, "reason": "resume"},
}

NOT_BOOLEAN = [None, 0, 1, 0.0, "", "false", "true", [], {}]


def _call_function(name: str, arguments: dict[str, Any]) -> tuple[str, bool]:
    return getattr(control, name)(**arguments)


each_tool = pytest.mark.parametrize("tool", TOOLS)
each_path = pytest.mark.parametrize(
    "call", [_call_full, _call_function], ids=["dispatch", "function"])
each_non_boolean = pytest.mark.parametrize("value", NOT_BOOLEAN, ids=repr)


@pytest.fixture(scope="module")
def recording_server():
    """A control server stand-in that accepts everything and keeps it."""
    received: list[tuple[str, dict[str, Any]]] = []

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self) -> None:  # noqa: N802
            body = self.rfile.read(int(self.headers["Content-Length"]))
            received.append((self.path, json.loads(body)))
            reply = b'{"accepted": true}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(reply)))
            self.end_headers()
            self.wfile.write(reply)

        def log_message(self, *args: Any) -> None:
            pass

    http = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(
        target=http.serve_forever, kwargs={"poll_interval": 0.01}, daemon=True)
    thread.start()
    yield f"http://127.0.0.1:{http.server_address[1]}", received
    http.shutdown()
    http.server_close()
    thread.join()


@pytest.fixture
def requests(recording_server, monkeypatch) -> list[tuple[str, dict[str, Any]]]:
    url, received = recording_server
    received.clear()
    monkeypatch.setenv("LRVX_CONTROL_URL", url)
    monkeypatch.setenv("LRVX_CONTROL_TOKEN", "live-token")
    return received


@each_path
@each_tool
def test_absent_dry_run_is_sent_as_true(tool, call, requests) -> None:
    text, is_error = call(tool, TOOLS[tool])
    assert is_error is False, text
    [(path, body)] = requests
    assert path == f"/{tool}"
    assert body["dry_run"] is True


@each_path
@each_tool
@pytest.mark.parametrize("dry_run", [True, False])
def test_boolean_dry_run_is_sent_as_given(dry_run, tool, call, requests) -> None:
    text, is_error = call(tool, {**TOOLS[tool], "dry_run": dry_run})
    assert is_error is False, text
    [(_, body)] = requests
    assert body["dry_run"] is dry_run


@each_path
@each_tool
@each_non_boolean
def test_non_boolean_dry_run_is_refused_unsent(value, tool, call, requests) -> None:
    text, is_error = call(tool, {**TOOLS[tool], "dry_run": value})
    assert requests == []
    assert is_error is True
    assert "dry_run" in text


@each_path
@pytest.mark.parametrize("active", [True, False])
def test_boolean_active_is_sent_as_given(active, call, requests) -> None:
    text, is_error = call("set_kill_switch", {"active": active, "dry_run": False})
    assert is_error is False, text
    [(_, body)] = requests
    assert body["active"] is active


@each_path
@each_non_boolean
@pytest.mark.parametrize("dry_run", [True, False])
def test_non_boolean_active_is_refused_unsent(dry_run, value, call, requests) -> None:
    text, is_error = call("set_kill_switch", {"active": value, "dry_run": dry_run})
    assert requests == []
    assert is_error is True
    assert "active" in text


def test_missing_active_is_refused_unsent(requests) -> None:
    text, is_error = _call_full("set_kill_switch", {"dry_run": False})
    assert requests == []
    assert is_error is True
    assert "active" in text


def test_flag_is_checked_before_the_token(monkeypatch) -> None:
    monkeypatch.delenv("LRVX_CONTROL_TOKEN", raising=False)
    text, is_error = _call_full("cancel_all", {**TOOLS["cancel_all"], "dry_run": None})
    assert is_error is True
    assert "dry_run" in text


def test_refusal_quotes_the_value_shortened(requests) -> None:
    text, _ = _call_full("cancel_all", {**TOOLS["cancel_all"], "dry_run": "a" * 50})
    assert json.loads(text) == {
        "error": 'dry_run must be true or false, got "' + "a" * 36 + "..."}


@pytest.mark.parametrize("value", [object(), {1}, b"x"], ids=["object", "set", "bytes"])
def test_value_json_cannot_spell_is_refused_unsent(value, requests) -> None:
    text, is_error = control.cancel_all(**{**TOOLS["cancel_all"], "dry_run": value})
    assert requests == []
    assert is_error is True
    assert "dry_run must be true or false" in text


class _Engine:
    """Records what a ControlServer does to its executor and kill switch."""

    def __init__(self) -> None:
        self.effects: list[str] = []
        self.halted = True

    def submit_order(self, *args: Any, **kwargs: Any) -> None:
        self.effects.append("submit_order")

    def cancel_order(self, order_id: int) -> None:
        self.effects.append("cancel_order")

    def cancel_all(self, symbol: int) -> None:
        self.effects.append("cancel_all")

    def set(self, active: bool, reason: str) -> None:
        self.effects.append("set_kill_switch")
        self.halted = active


@pytest.fixture(scope="module")
def control_server():
    pytest.importorskip("lrvx")
    from lrvx.control_server import ControlServer

    server = ControlServer(
        tokens={"live-token": "live"},
        port=0,
        positions=lambda: [{"symbol_id": 1, "qty": 0.5}],
        rate_limits={family: (1000.0, 1000.0) for family in ("orders", "cancels", "kill")},
    )
    server.start()
    server.port = server._http.server_address[1]
    yield server
    server.stop()


@each_tool
@pytest.mark.parametrize(
    "dry_run, effects",
    [(None, 0), (0, 0), ("", 0), ([], 0), ("false", 0), (True, 0), (False, 1)],
    ids=repr,
)
def test_only_false_reaches_the_engine(
    dry_run, effects, tool, control_server, monkeypatch
) -> None:
    engine = _Engine()
    control_server.executor = control_server.kill_switch = engine
    monkeypatch.setenv("LRVX_CONTROL_URL", control_server.url)
    monkeypatch.setenv("LRVX_CONTROL_TOKEN", "live-token")
    arguments = {**TOOLS[tool], "dry_run": dry_run}
    if tool == "place_order":
        arguments["approve_token"] = control_server.issue_approval()

    _call_full(tool, arguments)

    assert len(engine.effects) == effects, engine.effects
    assert engine.halted is not (tool == "set_kill_switch" and effects == 1)

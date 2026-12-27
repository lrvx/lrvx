"""Tests for ``lrvx.control_server.ControlServer``."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Dict, List

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

from lrvx import control_server  # noqa: E402


class _FakeExecutor:
    def __init__(self) -> None:
        self.submitted: List[Dict[str, Any]] = []
        self.cancelled: List[int] = []
        self.cancelled_all: List[int] = []

    def submit_order(self, id_, side, price, qty, type, symbol):  # noqa: A002
        self.submitted.append({
            "id": int(id_), "side": side, "price": float(price),
            "qty": float(qty), "type": type, "symbol": int(symbol),
        })

    def cancel_order(self, order_id):
        self.cancelled.append(int(order_id))

    def cancel_all(self, symbol):
        self.cancelled_all.append(int(symbol))


class _FakeKillSwitch:
    def __init__(self) -> None:
        self.active = False
        self.reason = ""
        self.calls: List[Any] = []

    def set(self, active: bool, reason: str) -> None:
        self.calls.append((active, reason))
        self.active = bool(active)
        self.reason = str(reason)


def _post(url: str, path: str, body: dict, token: str = ""):
    req = urllib.request.Request(
        url + path,
        data=json.dumps(body).encode("utf-8"),
        method="POST",
        headers={"Content-Type": "application/json"},
    )
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(req, timeout=2.0) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, json.loads(exc.read().decode("utf-8"))


def _get(url: str, path: str, token: str = ""):
    req = urllib.request.Request(url + path, method="GET")
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(req, timeout=2.0) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, json.loads(exc.read().decode("utf-8"))


class _BaseServerTest(unittest.TestCase):
    """Bring up a server on an ephemeral port for each test. Rate
    limits are permissive so functional tests don't fight throttling;
    a dedicated test class covers throttle behaviour."""

    def setUp(self) -> None:
        self.executor = _FakeExecutor()
        self.kill_switch = _FakeKillSwitch()
        self.audit_path = Path(tempfile.mkdtemp()) / "audit.jsonl"
        self.server = control_server.ControlServer(
            tokens={
                "read-token": "read",
                "paper-token": "paper",
                "live-token": "live",
            },
            executor=self.executor,
            kill_switch=self.kill_switch,
            host="127.0.0.1",
            port=0,  # ephemeral
            audit_sink=self.audit_path,
            rate_limits={
                "orders": (100.0, 100.0),
                "cancels": (100.0, 100.0),
                "kill": (100.0, 100.0),
            },
        )
        self.server.start()
        # Replace the URL with the one bound to the actual ephemeral port.
        bound_port = self.server._http.server_address[1]
        self.server.port = bound_port

    def tearDown(self) -> None:
        self.server.stop()

    def _audit_records(self) -> List[Dict[str, Any]]:
        if not self.audit_path.exists():
            return []
        return [
            json.loads(line) for line in self.audit_path.read_text().splitlines()
            if line.strip()
        ]


class AuthAndScopeTests(_BaseServerTest):
    def test_missing_token_returns_401(self) -> None:
        status, body = _post(self.server.url, "/place_order", {})
        self.assertEqual(status, 401)
        self.assertIn("error", body)

    def test_unknown_token_returns_401(self) -> None:
        status, _ = _post(self.server.url, "/place_order", {}, token="bogus")
        self.assertEqual(status, 401)

    def test_read_scope_cannot_place_order(self) -> None:
        status, body = _post(
            self.server.url, "/place_order",
            {"account": "paper-1", "side": "buy", "qty": 1.0, "symbol": 1},
            token="read-token",
        )
        self.assertEqual(status, 403)
        self.assertIn("error", body)

    def test_health_endpoint_works_with_any_scope(self) -> None:
        status, body = _get(self.server.url, "/health", token="read-token")
        self.assertEqual(status, 200)
        self.assertEqual(body["scope"], "read")


class PaperScopeTests(_BaseServerTest):
    def test_paper_token_dry_run_does_not_submit(self) -> None:
        status, body = _post(
            self.server.url, "/place_order",
            {"account": "paper-1", "side": "buy", "qty": 1.0, "symbol": 1,
             "type": "market"},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        self.assertTrue(body["dry_run"])
        self.assertEqual(self.executor.submitted, [])

    def test_paper_token_live_effect_submits_to_executor(self) -> None:
        status, body = _post(
            self.server.url, "/place_order",
            {"account": "paper-1", "side": "buy", "qty": 1.0, "symbol": 1,
             "type": "market", "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        self.assertFalse(body["dry_run"])
        self.assertEqual(len(self.executor.submitted), 1)
        self.assertEqual(self.executor.submitted[0]["side"], "buy")

    def test_paper_token_cannot_target_non_paper_account(self) -> None:
        status, body = _post(
            self.server.url, "/place_order",
            {"account": "bybit-prod", "side": "buy", "qty": 1.0, "symbol": 1,
             "type": "market", "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 403)
        self.assertIn("non-paper", body["error"])


class LiveScopeApprovalTests(_BaseServerTest):
    def test_live_place_without_approve_token_rejected(self) -> None:
        status, body = _post(
            self.server.url, "/place_order",
            {"account": "bybit-prod", "side": "buy", "qty": 0.1, "symbol": 1,
             "type": "market", "dry_run": False},
            token="live-token",
        )
        self.assertEqual(status, 403)
        self.assertIn("approve_token", body["error"])

    def test_live_place_with_fresh_approve_token_succeeds(self) -> None:
        approve = self.server.issue_approval()
        status, body = _post(
            self.server.url, "/place_order",
            {"account": "bybit-prod", "side": "buy", "qty": 0.1, "symbol": 1,
             "type": "market", "dry_run": False, "approve_token": approve},
            token="live-token",
        )
        self.assertEqual(status, 200, body)
        self.assertEqual(len(self.executor.submitted), 1)

    def test_live_approve_token_is_one_shot(self) -> None:
        approve = self.server.issue_approval()
        s1, _ = _post(
            self.server.url, "/place_order",
            {"account": "bybit-prod", "side": "buy", "qty": 0.1, "symbol": 1,
             "type": "market", "dry_run": False, "approve_token": approve},
            token="live-token",
        )
        self.assertEqual(s1, 200)
        s2, body = _post(
            self.server.url, "/place_order",
            {"account": "bybit-prod", "side": "buy", "qty": 0.1, "symbol": 1,
             "type": "market", "dry_run": False, "approve_token": approve},
            token="live-token",
        )
        self.assertEqual(s2, 403)
        self.assertIn("approve_token", body["error"])

    def test_live_dry_run_needs_an_approve_token_too(self) -> None:
        status, resp = _post(
            self.server.url, "/place_order",
            {"account": "bybit-prod", "side": "buy", "qty": 1.0, "dry_run": True},
            token="live-token",
        )
        self.assertEqual(status, 403, resp)


class CancelTests(_BaseServerTest):
    def test_cancel_order(self) -> None:
        status, body = _post(
            self.server.url, "/cancel_order",
            {"account": "paper-1", "order_id": 42, "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(self.executor.cancelled, [42])

    def test_cancel_all(self) -> None:
        status, body = _post(
            self.server.url, "/cancel_all",
            {"account": "paper-1", "symbol": 7, "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(self.executor.cancelled_all, [7])

    def test_cancel_order_requires_account(self) -> None:
        status, body = _post(
            self.server.url, "/cancel_order",
            {"order_id": 42, "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 400)

    def test_cancel_all_requires_account(self) -> None:
        status, body = _post(
            self.server.url, "/cancel_all",
            {"symbol": 7, "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 400)

    def test_paper_token_cannot_cancel_order_on_live_account(self) -> None:
        # Regression for the gap where cancel_order/cancel_all reached
        # the shared executor regardless of scope: a paper token could
        # cancel a live order because these two handlers never checked
        # `account` at all, unlike place_order.
        status, body = _post(
            self.server.url, "/cancel_order",
            {"account": "bybit-prod", "order_id": 42, "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 403)
        self.assertEqual(self.executor.cancelled, [])

    def test_paper_token_cannot_cancel_all_on_live_account(self) -> None:
        status, body = _post(
            self.server.url, "/cancel_all",
            {"account": "bybit-prod", "symbol": 7, "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 403)
        self.assertEqual(self.executor.cancelled_all, [])


class FlattenTests(_BaseServerTest):
    def test_flatten_with_no_positions_accessor_is_noop(self) -> None:
        status, body = _post(
            self.server.url, "/flatten_positions",
            {"account": "paper-1", "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(body["effects"], [])

    def test_flatten_closes_long_with_market_sell(self) -> None:
        # Wire a positions accessor in.
        self.server.positions = lambda: [
            {"symbol_id": 1, "qty": 0.5},
            {"symbol_id": 2, "qty": -1.5},
            {"symbol_id": 3, "qty": 0.0},
        ]
        status, body = _post(
            self.server.url, "/flatten_positions",
            {"account": "paper-1", "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        # Symbol 3 has zero qty, so two effects.
        self.assertEqual(len(body["effects"]), 2)
        sides = {e["flatten"]["side"] for e in body["effects"]}
        self.assertEqual(sides, {"buy", "sell"})
        self.assertEqual(len(self.executor.submitted), 2)

    def test_flatten_with_symbol_filter(self) -> None:
        self.server.positions = lambda: [
            {"symbol_id": 1, "qty": 0.5},
            {"symbol_id": 2, "qty": -1.5},
        ]
        status, body = _post(
            self.server.url, "/flatten_positions",
            {"account": "paper-1", "symbol": 2, "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(len(body["effects"]), 1)
        self.assertEqual(body["effects"][0]["flatten"]["symbol"], 2)

    def test_flatten_requires_account(self) -> None:
        status, body = _post(
            self.server.url, "/flatten_positions",
            {"dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 400)

    def test_paper_token_cannot_flatten_live_account(self) -> None:
        # Regression: a paper token used to be able to flatten every
        # position the `positions` accessor returned, live accounts
        # included, because flatten_positions never checked `account`.
        status, body = _post(
            self.server.url, "/flatten_positions",
            {"account": "bybit-prod", "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 403)

    def test_flatten_skips_rows_tagged_for_a_different_account(self) -> None:
        # Defense in depth: when the positions accessor tags rows with
        # an account, a caller flattening its own paper account must
        # not sweep a live account's rows sharing the same accessor.
        self.server.positions = lambda: [
            {"account": "paper-1", "symbol_id": 1, "qty": 0.5},
            {"account": "bybit-prod", "symbol_id": 2, "qty": 15.5},
        ]
        status, body = _post(
            self.server.url, "/flatten_positions",
            {"account": "paper-1", "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(len(body["effects"]), 1)
        self.assertEqual(body["effects"][0]["flatten"]["symbol"], 1)


class KillSwitchTests(_BaseServerTest):
    def test_set_kill_switch_active(self) -> None:
        status, body = _post(
            self.server.url, "/set_kill_switch",
            {"active": True, "reason": "panic", "dry_run": False},
            token="live-token",
        )
        self.assertEqual(status, 200)
        self.assertTrue(self.kill_switch.active)
        self.assertEqual(self.kill_switch.reason, "panic")

    def test_kill_switch_without_set_is_activated_and_deactivated(self) -> None:
        calls: List[str] = []

        class _TwoMethods:
            def activate(self) -> None:
                calls.append("activate")

            def deactivate(self) -> None:
                calls.append("deactivate")

        self.server.kill_switch = _TwoMethods()
        for active in (True, False):
            _post(self.server.url, "/set_kill_switch",
                  {"active": active, "dry_run": False}, token="live-token")
        self.assertEqual(calls, ["activate", "deactivate"])

    def test_paper_token_cannot_set_kill_switch(self) -> None:
        # Regression: the kill switch halts trading engine-wide, not
        # per account, so it used to be reachable by a paper token --
        # the same low-trust token `lrvx engine sim` prints to stdout
        # could pull the emergency stop on live trading.
        status, body = _post(
            self.server.url, "/set_kill_switch",
            {"active": True, "reason": "pwn", "dry_run": False},
            token="paper-token",
        )
        self.assertEqual(status, 403)
        self.assertFalse(self.kill_switch.active)


# One request per mutating op that dispatches exactly one effect when
# dry_run is false.
_MUTATING_OPS: Dict[str, Dict[str, Any]] = {
    "place_order": {"account": "bybit-prod", "side": "buy", "qty": 1.0, "symbol": 1},
    "cancel_order": {"account": "bybit-prod", "order_id": 42},
    "cancel_all": {"account": "bybit-prod", "symbol": 7},
    "flatten_positions": {"account": "bybit-prod"},
    "set_kill_switch": {"active": False, "reason": "resume"},
}

_NOT_BOOLEAN = (None, 0, 1, 0.0, "", "false", "true", [], {})


class BooleanFlagTests(_BaseServerTest):
    """``dry_run`` and ``active`` decide whether the engine is touched, so
    only a JSON boolean may set them."""

    def setUp(self) -> None:
        super().setUp()
        self.server.positions = lambda: [{"symbol_id": 1, "qty": 0.5}]

    def _send(self, op: str, body: Dict[str, Any]):
        """Send ``body`` to an engine with an engaged kill switch. Returns
        the status, the response and the calls the engine received."""
        ex, ks = self.executor, self.kill_switch
        received = (ex.submitted, ex.cancelled, ex.cancelled_all, ks.calls)
        for calls in received:
            calls.clear()
        ks.active = True
        if op == "place_order":
            body = {"approve_token": self.server.issue_approval(), **body}
        status, resp = _post(self.server.url, f"/{op}", body, token="live-token")
        return status, resp, [call for calls in received for call in calls]

    def test_absent_dry_run_follows_the_server_default(self) -> None:
        for default in (True, False):
            self.server.require_dry_run_default = default
            for op, args in _MUTATING_OPS.items():
                with self.subTest(op=op, default=default):
                    status, resp, calls = self._send(op, args)
                    self.assertEqual(status, 200, resp)
                    self.assertIs(resp["dry_run"], default)
                    self.assertEqual(len(calls), 0 if default else 1, calls)

    def test_boolean_dry_run_overrides_the_server_default(self) -> None:
        for default in (True, False):
            self.server.require_dry_run_default = default
            for op, args in _MUTATING_OPS.items():
                for dry_run in (True, False):
                    with self.subTest(op=op, default=default, dry_run=dry_run):
                        status, resp, calls = self._send(op, {**args, "dry_run": dry_run})
                        self.assertEqual(status, 200, resp)
                        self.assertIs(resp["dry_run"], dry_run)
                        self.assertEqual(len(calls), 0 if dry_run else 1, calls)

    def test_non_boolean_dry_run_is_refused(self) -> None:
        for op, args in _MUTATING_OPS.items():
            for value in _NOT_BOOLEAN:
                with self.subTest(op=op, dry_run=value):
                    status, resp, calls = self._send(op, {**args, "dry_run": value})
                    self.assertEqual(calls, [])
                    self.assertTrue(self.kill_switch.active)
                    self.assertEqual(status, 400, resp)
                    self.assertIn("dry_run", resp["error"])

    def test_refused_dry_run_keeps_the_approve_token(self) -> None:
        for value in _NOT_BOOLEAN:
            with self.subTest(dry_run=value):
                order = {**_MUTATING_OPS["place_order"],
                         "approve_token": self.server.issue_approval()}
                status, resp, _ = self._send("place_order", {**order, "dry_run": value})
                self.assertEqual(status, 400, resp)
                status, resp, calls = self._send("place_order", {**order, "dry_run": False})
                self.assertEqual(status, 200, resp)
                self.assertEqual(len(calls), 1, calls)

    def test_boolean_active_sets_the_kill_switch(self) -> None:
        for active in (True, False):
            with self.subTest(active=active):
                status, resp, calls = self._send(
                    "set_kill_switch",
                    {"active": active, "reason": "drill", "dry_run": False},
                )
                self.assertEqual(status, 200, resp)
                self.assertEqual(calls, [(active, "drill")])

    def test_missing_or_non_boolean_active_is_refused(self) -> None:
        flags = [{}, *({"active": value} for value in _NOT_BOOLEAN)]
        for dry_run in ({}, {"dry_run": True}, {"dry_run": False}):
            for active in flags:
                body = {**active, **dry_run}
                with self.subTest(op="set_kill_switch", body=body):
                    status, resp, calls = self._send("set_kill_switch", body)
                    self.assertEqual(calls, [])
                    self.assertTrue(self.kill_switch.active)
                    self.assertEqual(status, 400, resp)
                    self.assertIn("active", resp["error"])

    def test_refused_flag_is_audited(self) -> None:
        cases = [(op, {**args, "dry_run": None}) for op, args in _MUTATING_OPS.items()]
        cases.append(("set_kill_switch", {"dry_run": False}))
        for op, body in cases:
            with self.subTest(op=op, body=body):
                _, resp, _ = self._send(op, body)
                record = self._audit_records()[-1]
                self.assertEqual(record["audit_id"], resp["audit_id"])
                self.assertEqual(record["tool"], op)
                self.assertFalse(record["accepted"])
                self.assertEqual(record["effects"], [])
                self.assertIsNotNone(record["error"])
                self.assertEqual(record["error"], resp["error"])

    def test_non_boolean_dry_run_is_refused_whatever_the_default(self) -> None:
        self.server.require_dry_run_default = False
        for op, args in _MUTATING_OPS.items():
            with self.subTest(op=op):
                status, resp, calls = self._send(op, {**args, "dry_run": None})
                self.assertEqual(calls, [])
                self.assertEqual(status, 400, resp)

    def test_refusal_quotes_the_value_shortened(self) -> None:
        _, resp, _ = self._send(
            "cancel_all", {**_MUTATING_OPS["cancel_all"], "dry_run": "a" * 50})
        self.assertEqual(resp["error"],
                         'dry_run must be true or false, got "' + "a" * 36 + "...")

    def test_refused_order_is_audited_without_its_approve_token(self) -> None:
        body = {**_MUTATING_OPS["place_order"], "dry_run": None,
                "approve_token": self.server.issue_approval()}
        self._send("place_order", body)
        self.assertEqual(self._audit_records()[-1]["args"],
                         {**body, "approve_token": "<redacted>"})

    def test_scope_and_account_are_checked_before_the_flags(self) -> None:
        flags = {"active": None, "dry_run": None}
        cases = [("read-token", op) for op in _MUTATING_OPS]
        cases += [("paper-token", op) for op in ("cancel_order", "cancel_all", "flatten_positions")]
        for token, op in cases:
            with self.subTest(token=token, op=op):
                status, resp = _post(self.server.url, f"/{op}",
                                     {**_MUTATING_OPS[op], **flags}, token=token)
                self.assertEqual(status, 403, resp)

    def test_refused_flag_counts_towards_the_rate_limit(self) -> None:
        for op, args in _MUTATING_OPS.items():
            with self.subTest(op=op):
                self.server._ratelim = control_server.RateLimiter(
                    {family: (1.0, 0.0) for family in ("orders", "cancels", "kill")})
                body = {**args, "active": None, "dry_run": None}
                self.assertEqual([self._send(op, body)[0] for _ in range(2)], [400, 429])

    def test_flatten_dry_run_lists_the_orders_it_would_send(self) -> None:
        _, resp, calls = self._send(
            "flatten_positions", {**_MUTATING_OPS["flatten_positions"], "dry_run": True})
        self.assertEqual(calls, [])
        self.assertEqual(len(resp["effects"]), 1)
        order = resp["effects"][0]["flatten"]
        self.assertEqual((order["symbol"], order["side"], order["qty"]), (1, "sell", 0.5))

    def test_audit_line_says_whether_the_call_was_a_dry_run(self) -> None:
        for flags, dry_run in (({}, True), ({"dry_run": True}, True), ({"dry_run": False}, False)):
            with self.subTest(flags=flags):
                self._send("cancel_all", {**_MUTATING_OPS["cancel_all"], **flags})
                self.assertIs(self._audit_records()[-1]["dry_run"], dry_run)



class AuditTests(_BaseServerTest):
    def test_audit_record_redacts_approve_token(self) -> None:
        approve = self.server.issue_approval()
        _post(
            self.server.url, "/place_order",
            {"account": "bybit-prod", "side": "buy", "qty": 0.1, "symbol": 1,
             "type": "market", "dry_run": False, "approve_token": approve},
            token="live-token",
        )
        records = self._audit_records()
        self.assertGreaterEqual(len(records), 1)
        place = [r for r in records if r["tool"] == "place_order"][-1]
        self.assertEqual(place["args"]["approve_token"], "<redacted>")
        self.assertTrue(place["accepted"])
        self.assertFalse(place["dry_run"])

    def test_failed_call_is_audited_too(self) -> None:
        _post(self.server.url, "/place_order", {}, token="paper-token")
        records = self._audit_records()
        self.assertGreaterEqual(len(records), 1)
        self.assertFalse(records[-1]["accepted"])
        self.assertIsNotNone(records[-1]["error"])


class RateLimitTests(unittest.TestCase):
    """Spin up a dedicated server with a tight order rate so the test
    hits the limit deterministically."""

    def setUp(self) -> None:
        self.executor = _FakeExecutor()
        self.kill = _FakeKillSwitch()
        self.server = control_server.ControlServer(
            tokens={"paper-token": "paper"},
            executor=self.executor,
            kill_switch=self.kill,
            host="127.0.0.1",
            port=0,
            rate_limits={"orders": (1.0, 0.001), "cancels": (1.0, 0.001), "kill": (5.0, 1.0)},
        )
        self.server.start()
        self.server.port = self.server._http.server_address[1]

    def tearDown(self) -> None:
        self.server.stop()

    def test_second_quick_order_is_429(self) -> None:
        body = {"account": "paper-1", "side": "buy", "qty": 1.0, "symbol": 1,
                "type": "market", "dry_run": False}
        s1, _ = _post(self.server.url, "/place_order", body, token="paper-token")
        s2, b2 = _post(self.server.url, "/place_order", body, token="paper-token")
        self.assertEqual(s1, 200)
        self.assertEqual(s2, 429, b2)
        self.assertIn("rate limit", b2["error"])


class ConfigValidationTests(unittest.TestCase):
    def test_unknown_scope_in_token_map_rejected(self) -> None:
        with self.assertRaises(ValueError):
            control_server.ControlServer(
                tokens={"x": "admin"},  # not a valid scope
                executor=_FakeExecutor(),
                kill_switch=_FakeKillSwitch(),
            )


class AnalyticsTests(_BaseServerTest):
    def setUp(self) -> None:
        # Wire analytics-side accessors before starting; _BaseServerTest
        # constructs the server in its own setUp, so override here.
        from lrvx.event_log import EventLog

        self.event_log = EventLog(capacity=100)
        self.executor = _FakeExecutor()
        self.kill_switch = _FakeKillSwitch()
        self.audit_path = Path(tempfile.mkdtemp()) / "audit.jsonl"
        self.server = control_server.ControlServer(
            tokens={
                "read-token": "read",
                "paper-token": "paper",
                "live-token": "live",
            },
            executor=self.executor,
            kill_switch=self.kill_switch,
            host="127.0.0.1",
            port=0,
            audit_sink=self.audit_path,
            rate_limits={
                "orders": (100.0, 100.0),
                "cancels": (100.0, 100.0),
                "kill": (100.0, 100.0),
            },
            strategies=lambda: [
                {"name": "ema-trend", "status": "running", "symbols": [1]},
                {"name": "kijun", "status": "paused", "symbols": [2]},
            ],
            strategy_state_provider=lambda name: {
                "params": {"period": 21},
                "position": 0.5,
            } if name == "ema-trend" else None,
            indicator_provider=lambda strategy, name: [
                {"name": "ema_21", "value": 67432.10},
                {"name": "rsi_14", "value": 55.4},
            ] if strategy == "ema-trend" else [],
            event_log=self.event_log,
            replay_callback=lambda args: {
                "trade_count": 100,
                "fill_count": 1,
                "param_overrides_received": dict(args.get("param_overrides") or {}),
            },
        )
        self.server.start()
        self.server.port = self.server._http.server_address[1]

    def test_list_strategies(self) -> None:
        status, body = _post(
            self.server.url, "/list_strategies", {}, token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(len(body["data"]), 2)
        self.assertEqual(body["data"][0]["name"], "ema-trend")

    def test_get_strategy_state_returns_state(self) -> None:
        status, body = _post(
            self.server.url, "/get_strategy_state",
            {"name": "ema-trend"},
            token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(body["state"]["params"]["period"], 21)

    def test_get_strategy_state_unknown_returns_none(self) -> None:
        status, body = _post(
            self.server.url, "/get_strategy_state",
            {"name": "nonexistent"},
            token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertIsNone(body["state"])

    def test_get_indicator_values(self) -> None:
        status, body = _post(
            self.server.url, "/get_indicator_values",
            {"strategy": "ema-trend"},
            token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(len(body["data"]), 2)
        names = {d["name"] for d in body["data"]}
        self.assertEqual(names, {"ema_21", "rsi_14"})

    def test_get_event_log_returns_records(self) -> None:
        self.event_log.emit("signal", strategy="ema-trend", payload={"side": "buy"})
        self.event_log.emit("order", strategy="ema-trend", payload={"id": 1})
        status, body = _post(
            self.server.url, "/get_event_log",
            {"strategy": "ema-trend"},
            token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(len(body["data"]), 2)

    def test_explain_decision_walks_causal_chain(self) -> None:
        root = self.event_log.emit("trade")
        sig = self.event_log.emit("signal", causal_parent_id=root.event_id)
        order = self.event_log.emit("order", causal_parent_id=sig.event_id)
        status, body = _post(
            self.server.url, "/explain_decision",
            {"event_id": order.event_id},
            token="read-token",
        )
        self.assertEqual(status, 200)
        types = [r["type"] for r in body["chain"]]
        self.assertEqual(types, ["order", "signal", "trade"])

    def test_replay_window_invokes_callback(self) -> None:
        status, body = _post(
            self.server.url, "/replay_window",
            {"from_ts_ns": 1, "to_ts_ns": 100,
             "param_overrides": {"period": 50}},
            token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(body["data"]["trade_count"], 100)
        self.assertEqual(
            body["data"]["param_overrides_received"], {"period": 50}
        )

    def test_whatif_invokes_same_callback(self) -> None:
        status, body = _post(
            self.server.url, "/whatif",
            {"strategy": "ema-trend",
             "param_overrides": {"period": 50}},
            token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(
            body["data"]["param_overrides_received"], {"period": 50}
        )

    def test_analytics_accept_read_scope(self) -> None:
        status, _ = _post(
            self.server.url, "/list_strategies", {}, token="read-token",
        )
        self.assertEqual(status, 200)

    def test_get_strategy_state_requires_name(self) -> None:
        status, body = _post(
            self.server.url, "/get_strategy_state", {}, token="read-token",
        )
        self.assertEqual(status, 400)


class UnconfiguredAnalyticsTests(_BaseServerTest):
    """When the user did not pass analytics accessors, the endpoints
    must still answer cleanly with a `note` instead of crashing."""

    def test_list_strategies_with_no_accessor_is_empty(self) -> None:
        status, body = _post(
            self.server.url, "/list_strategies", {}, token="read-token",
        )
        self.assertEqual(status, 200)
        self.assertEqual(body["data"], [])
        self.assertIn("note", body)


if __name__ == "__main__":
    unittest.main()

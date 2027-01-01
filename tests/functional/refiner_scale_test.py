#!/usr/bin/env python3
"""
POST /k8s/refiner/scale changes only the configured Deployment, up to the
configured number of replicas, and reports what Kubernetes answered.

Runs a real nmc_server against a stand-in for the Kubernetes API that counts
every request for a change. Like the real API, the stand-in refuses a PATCH
that is sent as application/json.
"""

from __future__ import annotations

import copy
import json
import pathlib
import sys
import threading
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

from server_concurrency_test import ADMIN_TOKEN, NMC_SERVER_BIN, Server

UNUSED_URL = "http://127.0.0.1:9"
PREFIX = "/apis/apps/v1/namespaces/"
RAW_DETAIL = "free text of the Kubernetes API"


def deployment(namespace: str, name: str, replicas: int = 1) -> dict[str, Any]:
    return {
        "apiVersion": "apps/v1", "kind": "Deployment",
        "metadata": {"namespace": namespace, "name": name, "labels": {"app": "refiner"}},
        "spec": {"replicas": replicas},
        "status": {"readyReplicas": replicas, "availableReplicas": replicas},
    }


class Kubernetes:
    def __init__(self) -> None:
        self.deployments: dict[tuple[str, str], dict[str, Any]] = {}
        self.changes: list[tuple[str, str, Any]] = []  # path, content type, body
        self.lists = 0
        self.read_answer: tuple[int, Any] | None = None
        self.change_answer: tuple[int, Any] | None = None
        outer = self

        class Handler(BaseHTTPRequestHandler):
            def answer(self, status: int, body: Any) -> None:
                data = b"" if body is None else json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def refuse(self, status: int, reason: str) -> None:
                self.answer(status, {"kind": "Status", "apiVersion": "v1", "metadata": {}, "status": "Failure",
                                     "message": RAW_DETAIL, "reason": reason, "code": status})

            def key(self) -> tuple[str, str] | None:
                parts = self.path.split("?", 1)[0].removeprefix(PREFIX).split("/")
                is_deployment = self.path.startswith(PREFIX) and parts[1:2] == ["deployments"]
                return (parts[0], parts[2] if len(parts) > 2 else "") if is_deployment else None

            def do_GET(self) -> None:  # noqa: N802
                key = self.key()
                if key is None:
                    self.answer(200, {"kind": "List", "apiVersion": "v1", "items": []})
                elif not key[1]:
                    outer.lists += 1
                    items = [item for (namespace, _), item in outer.deployments.items() if namespace == key[0]]
                    self.answer(200, {"kind": "DeploymentList", "apiVersion": "apps/v1", "items": items})
                elif outer.read_answer:
                    self.answer(*outer.read_answer)
                elif key in outer.deployments:
                    self.answer(200, outer.deployments[key])
                else:
                    self.refuse(404, "NotFound")

            def change(self) -> None:
                body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", "0"))) or b"null")
                content_type = self.headers.get("Content-Type", "").split(";", 1)[0]
                outer.changes.append((self.path, content_type, body))
                key = self.key()
                if outer.change_answer:
                    self.answer(*outer.change_answer)
                elif self.command != "PATCH" or content_type != "application/merge-patch+json":
                    self.refuse(415, "UnsupportedMediaType")
                elif key not in outer.deployments:
                    self.refuse(404, "NotFound")
                else:
                    outer.deployments[key]["spec"].update(body["spec"])
                    self.answer(200, outer.deployments[key])

            do_PATCH = do_PUT = do_POST = do_DELETE = change  # noqa: N815

            def log_message(self, *_args: Any) -> None:
                return

        self._server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._server.daemon_threads = True
        self.url = f"http://127.0.0.1:{self._server.server_address[1]}"
        self.reset()
        threading.Thread(target=self._server.serve_forever, daemon=True).start()

    def reset(self, *names: tuple[str, str]) -> None:
        """One replica of each of these, or of Refiner and three others that must stay as they are."""
        names = names or (("refiner", "refiner"), ("refiner", "other"), ("other", "refiner"), ("apps", "refiner-two"))
        self.deployments = {name: deployment(*name) for name in names}
        self.changes, self.lists, self.read_answer, self.change_answer = [], 0, None, None

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()


def scale(server: Server, body: dict[str, Any]) -> tuple[int, dict[str, Any]]:
    request = urllib.request.Request(
        f"http://127.0.0.1:{server.port}/k8s/refiner/scale", data=json.dumps(body).encode("utf-8"), method="POST",
        headers={"Authorization": f"Bearer {ADMIN_TOKEN}", "Content-Type": "application/json"},
    )
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            return response.status, json.loads(response.read())
    except urllib.error.HTTPError as error:
        return error.code, json.loads(error.read())


def new_server(kubernetes: Kubernetes, **settings: str) -> Server:
    return Server(UNUSED_URL, {"NMC_RELEASE_CHECK_URL": UNUSED_URL, **settings}, kubernetes.url)


def refused(kubernetes: Kubernetes, server: Server, body: dict[str, Any], status: int, *texts: str) -> None:
    """The server refuses by itself: Kubernetes gets no request for a change."""
    before = copy.deepcopy(kubernetes.deployments)
    kubernetes.changes = []
    code, answer = scale(server, body)
    assert (code, answer["success"]) == (status, False), (body, code, answer)
    assert all(text in answer["message"] for text in texts), (body, answer)
    assert kubernetes.changes == [], (body, kubernetes.changes)
    assert kubernetes.deployments == before


def accepted(kubernetes: Kubernetes, server: Server, body: dict[str, Any], target: tuple[str, str]) -> dict[str, Any]:
    """Kubernetes gets one request for a change, for this target only."""
    others = {name: copy.deepcopy(item) for name, item in kubernetes.deployments.items() if name != target}
    kubernetes.changes = []
    code, answer = scale(server, body)
    assert (code, answer["success"]) == (200, True), (body, code, answer)
    path = f"{PREFIX}{target[0]}/deployments/{target[1]}"
    replicas = int(body["replicas"])
    assert kubernetes.changes == [(path, "application/merge-patch+json", {"spec": {"replicas": replicas}})]
    assert kubernetes.deployments[target]["spec"]["replicas"] == replicas
    assert {name: item for name, item in kubernetes.deployments.items() if name != target} == others
    assert (answer["data"]["namespace"], answer["data"]["deployment"]) == target
    assert answer["data"]["desired_replicas"] == replicas
    return answer


def test_target(kubernetes: Kubernetes, server: Server) -> None:
    kubernetes.reset()
    refiner = ("refiner", "refiner")
    accepted(kubernetes, server, {"namespace": "refiner", "deployment": "refiner", "replicas": 1}, refiner)
    accepted(kubernetes, server, {"replicas": 1}, refiner)
    accepted(kubernetes, server, {"namespace": " ", "deployment": "", "replicas": 1}, refiner)
    only = "only deployment 'refiner' in namespace 'refiner'"
    refused(kubernetes, server, {"namespace": "other", "replicas": 1}, 403, only)
    refused(kubernetes, server, {"deployment": "other", "replicas": 1}, 403, only)
    refused(kubernetes, server, {"namespace": "apps", "deployment": "refiner-two", "replicas": 0}, 403, only)


def test_limit(kubernetes: Kubernetes, server: Server) -> None:
    kubernetes.reset()
    for replicas in (2, "2", 100, 2**32 + 1):
        refused(kubernetes, server, {"replicas": replicas}, 400, "limit", " is 1 ", "expect a single process")
    for body in ({}, {"replicas": -1}, {"replicas": 0.5}, {"replicas": "none"}, {"replicas": None}):
        refused(kubernetes, server, body, 400, "whole number of at least 0")
    accepted(kubernetes, server, {"replicas": 0}, ("refiner", "refiner"))
    accepted(kubernetes, server, {"replicas": "1"}, ("refiner", "refiner"))


def test_lookup_that_finds_another_deployment(kubernetes: Kubernetes, server: Server) -> None:
    # Reading the configured name fails, and the list holds another Deployment with a Refiner label.
    kubernetes.reset(("refiner", "other"))
    kubernetes.read_answer = (401, None)
    refused(kubernetes, server, {"replicas": 0}, 404, "'refiner' not found in namespace 'refiner'")
    assert kubernetes.lists == 1, "the lookup did not reach the list"
    kubernetes.read_answer = (200, deployment("refiner", "other"))
    refused(kubernetes, server, {"replicas": 0}, 404, "'refiner' not found in namespace 'refiner'")
    kubernetes.read_answer = None
    refused(kubernetes, server, {"replicas": 0}, 404, "'refiner' not found in namespace 'refiner'")


def test_answer_comes_from_kubernetes(kubernetes: Kubernetes, server: Server) -> None:
    def status(code: int, reason: str) -> tuple[int, Any]:
        return code, {"kind": "Status", "metadata": {}, "message": RAW_DETAIL, "reason": reason, "code": code}

    for answer, code, text in (
        (status(403, "Forbidden"), 403, "was not scaled: Kubernetes refused it with status 403 (Forbidden)."),
        (status(409, "Conflict"), 409, "was not scaled: Kubernetes refused it with status 409 (Conflict)."),
        (status(422, RAW_DETAIL), 422, "was not scaled: Kubernetes refused it with status 422."),
        ((500, None), 500, "was not scaled: Kubernetes refused it with status 500."),
        # Not the caller's own sign-in: a client must not take it for that.
        (status(401, "Unauthorized"), 502, "was not scaled: Kubernetes refused it with status 401"),
        (status(200, "Success"), 502, "not known whether Refiner's deployment was scaled"),
        ((200, deployment("refiner", "other")), 502, "status 200 but not with the expected object"),
    ):
        kubernetes.reset()
        kubernetes.change_answer = answer
        got, body = scale(server, {"replicas": 0})
        assert (got, body["success"]) == (code, False) and text in body["message"], (answer, got, body)
        assert RAW_DETAIL not in json.dumps(body), body
        assert len(kubernetes.changes) == 1

    # The number in the answer is the one Kubernetes returned, not the one that was asked for.
    kubernetes.reset()
    kubernetes.change_answer = (200, deployment("refiner", "refiner", 1))
    got, body = scale(server, {"replicas": 0})
    assert (got, body["data"]["desired_replicas"]) == (200, 1), (got, body)


def test_each_accepted_change_is_recorded(kubernetes: Kubernetes, server: Server) -> None:
    def records() -> list[dict[str, Any]]:
        lines = server.log_path.read_text(errors="replace").splitlines()
        return [json.loads(line.split("[refiner-scale] ", 1)[1]) for line in lines if "[refiner-scale] " in line]

    kubernetes.reset()
    before = len(records())
    refused(kubernetes, server, {"replicas": 2}, 400)
    refused(kubernetes, server, {"namespace": "other", "replicas": 0}, 403)
    kubernetes.change_answer = (403, None)
    assert scale(server, {"replicas": 0})[0] == 403
    assert len(records()) == before, "a refused change was recorded"
    kubernetes.change_answer = None
    accepted(kubernetes, server, {"replicas": 0}, ("refiner", "refiner"))
    new = records()[before:]
    assert len(new) == 1 and new[0].pop("request_id"), new
    assert new[0] == {"actor": "nmc-static-admin-service-token", "namespace": "refiner", "deployment": "refiner",
                      "replicas_before": 1, "replicas_after": 0}, new
    assert ADMIN_TOKEN not in server.log_path.read_text(errors="replace")


def test_settings(kubernetes: Kubernetes) -> None:
    kubernetes.reset()
    server = new_server(kubernetes, NMC_REFINER_NAMESPACE="apps", NMC_REFINER_DEPLOYMENT="refiner-two",
                        NMC_REFINER_MAX_REPLICAS="3")
    try:
        server.start()
        accepted(kubernetes, server, {"replicas": 3}, ("apps", "refiner-two"))
        refused(kubernetes, server, {"replicas": 4}, 400, " is 3 ")
        refused(kubernetes, server, {"namespace": "refiner", "deployment": "refiner", "replicas": 1}, 403,
                "only deployment 'refiner-two' in namespace 'apps'")
    finally:
        server.stop()

    # A blank name means the default, never "any name".
    kubernetes.reset()
    server = new_server(kubernetes, NMC_REFINER_NAMESPACE=" ", NMC_REFINER_DEPLOYMENT="")
    try:
        server.start()
        accepted(kubernetes, server, {"replicas": 1}, ("refiner", "refiner"))
        refused(kubernetes, server, {"namespace": "other", "replicas": 1}, 403)
        refused(kubernetes, server, {"deployment": "other", "replicas": 1}, 403)
    finally:
        server.stop()


def test_a_limit_that_is_no_number_stops_the_start(kubernetes: Kubernetes) -> None:
    for value in ("0", "-1", "two", "1.5", "1 2", "99999999999", ""):
        server = new_server(kubernetes, NMC_REFINER_MAX_REPLICAS=value)
        try:
            server.start()
        except AssertionError as error:
            assert "exited early" in str(error), error
            assert f"NMC_REFINER_MAX_REPLICAS must be a whole number of at least 1, but it is '{value}'." in str(error)
            # -6 would be an abort; the output says what caused it.
            assert server._process.returncode == 1, (server._process.returncode, str(error))
            state = pathlib.Path(server._env["NMC_SERVER_STATE_ROOT"])
            assert not state.exists(), "the refused start had already begun to save state"
        else:
            raise AssertionError(f"nmc_server started with NMC_REFINER_MAX_REPLICAS={value!r}")
        finally:
            server.stop()


def main() -> int:
    if not NMC_SERVER_BIN.exists():
        print(f"[refiner-scale-test] nmc_server binary not found at {NMC_SERVER_BIN}", file=sys.stderr)
        return 1
    kubernetes = Kubernetes()
    server = new_server(kubernetes)
    failed = 0
    try:
        server.start()
        for test, arguments in (
            (test_target, (kubernetes, server)),
            (test_limit, (kubernetes, server)),
            (test_lookup_that_finds_another_deployment, (kubernetes, server)),
            (test_answer_comes_from_kubernetes, (kubernetes, server)),
            (test_each_accepted_change_is_recorded, (kubernetes, server)),
            (test_settings, (kubernetes,)),
            (test_a_limit_that_is_no_number_stops_the_start, (kubernetes,)),
        ):
            try:
                test(*arguments)
                print(f"[refiner-scale-test] ok: {test.__name__}")
            except AssertionError as error:
                failed += 1
                print(f"[refiner-scale-test] FAILED: {test.__name__}: {error}", file=sys.stderr)
    finally:
        server.stop()
        kubernetes.stop()
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())

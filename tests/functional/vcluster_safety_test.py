#!/usr/bin/env python3
"""
vcluster safety tests against a real nmc_server and a mock Kubernetes API
(NMC-G06, NMC-G07).

The mock API serves two NMC-managed namespaces. In the first, the requested
StatefulSet does not exist (404 with a Status body); in the second it does.
The tests prove that:
- the metrics handler survives a 404 namespace (it used to free the
  StatefulSet client twice and corrupt the heap);
- the resources handler returns the namespace that really holds the
  vcluster, not the first *vcluster* namespace;
- create needs continuum:control, refuses an existing namespace Continuum
  does not manage, refuses an image outside the allowlist and invalid names,
  creates a Role without wildcard rules or RBAC access, reports a failed
  step as an error and rolls the namespace back;
- get-config needs control and returns the decoded kubeconfig;
- path identifiers that are not DNS-1123 labels are refused;
- backup and delete report a request that Kubernetes refuses as an error, and
  a refused delete can be repeated;
- routes that are not supported yet say so and send nothing.
"""

from __future__ import annotations

import base64
import json
import os
import pathlib
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any
from urllib.parse import urlsplit

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_SERVER_BIN = REPO_ROOT / "nmc_server" / "build" / "nmc_server"
NMC_SERVER_BIN = pathlib.Path(os.getenv("NMC_SERVER_BIN", str(DEFAULT_SERVER_BIN)))
ADMIN_TOKEN = "vcluster-test-admin-token"
KUBECONFIG_TEXT = "apiVersion: v1\nkind: Config\nclusters: []\n"
MANAGED = {"vcluster.loft.sh/managed-by": "nmc-server", "app.kubernetes.io/managed-by": "nmc-server"}


def access(level: str) -> dict[str, Any]:
    return {
        "authenticated": True,
        "user": f"continuum-{level}",
        "role": "user",
        "groups": ["user"],
        "service_access": {
            "continuum": {"service_key": "continuum", "access_level": level, "public_access_level": "observe"},
        },
    }


IDENTITIES = {
    "continuum-observe-token": access("observe"),
    "continuum-use-token": access("use"),
    "continuum-control-token": access("control"),
}


class MockKubernetes:
    """Mock Kubernetes API plus the Customers session endpoint."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.records: list[tuple[str, str, Any]] = []
        self.namespaces: dict[str, dict[str, str]] = {
            "vcluster-other": dict(MANAGED),
            "vcluster-target": dict(MANAGED),
            "octobot": {},
        }
        self.statefulsets = {("vcluster-target", "demo")}
        self.fail_roles_with: int | None = None
        self.answers: dict[tuple[str, str], tuple[int, Any]] = {}  # fixed answers by method and path
        owner = self

        class Handler(BaseHTTPRequestHandler):
            def _body(self) -> Any:
                length = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(length) if length else b""
                try:
                    return json.loads(raw) if raw else None
                except json.JSONDecodeError:
                    return raw.decode("utf-8", "replace")

            def _send(self, status: int, payload: Any) -> None:
                if status == 0:  # drop the connection without an answer
                    self.close_connection = True
                    return
                body = json.dumps(payload).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def _handle(self, method: str) -> None:
                # The generated client adds a trailing slash to collection
                # paths for create calls; the real API server ignores it.
                path = urlsplit(self.path).path.rstrip("/") or "/"
                body = self._body() if method in ("POST", "PUT") else None
                with owner.lock:
                    owner.records.append((method, path, body))
                status, payload = owner.respond(method, path, body, self.headers.get("Authorization", ""))
                self._send(status, payload)

            def do_GET(self) -> None:  # noqa: N802
                self._handle("GET")

            def do_POST(self) -> None:  # noqa: N802
                self._handle("POST")

            def do_PUT(self) -> None:  # noqa: N802
                self._handle("PUT")

            def do_PATCH(self) -> None:  # noqa: N802
                self._handle("PATCH")

            def do_DELETE(self) -> None:  # noqa: N802
                self._handle("DELETE")

            def log_message(self, *_args: Any) -> None:
                return

        self._server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._server.daemon_threads = True
        self.url = f"http://127.0.0.1:{self._server.server_address[1]}"
        threading.Thread(target=self._server.serve_forever, daemon=True).start()

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()

    def clear(self) -> None:
        with self.lock:
            self.records.clear()

    def snapshot(self) -> list[tuple[str, str, Any]]:
        with self.lock:
            return list(self.records)

    @staticmethod
    def not_found(name: str) -> tuple[int, Any]:
        return 404, {"kind": "Status", "apiVersion": "v1", "metadata": {}, "status": "Failure",
                     "message": f"{name} not found", "reason": "NotFound", "code": 404}

    def respond(self, method: str, path: str, body: Any, authorization: str) -> tuple[int, Any]:
        if path == "/api/session":
            token = authorization[7:] if authorization.startswith("Bearer ") else ""
            identity = IDENTITIES.get(token)
            return (200, identity) if identity else (401, {"authenticated": False})
        parts = [part for part in path.split("/") if part]
        with self.lock:
            if (method, path) in self.answers:
                return self.answers[(method, path)]
            if path == "/api/v1/namespaces" and method == "GET":
                return 200, {"kind": "NamespaceList", "items": [
                    {"metadata": {"name": name, "labels": labels}} for name, labels in self.namespaces.items()
                ]}
            if path == "/api/v1/namespaces" and method == "POST":
                name = body["metadata"]["name"]
                if name in self.namespaces:
                    return 409, {"kind": "Status", "code": 409, "reason": "AlreadyExists"}
                self.namespaces[name] = dict(body["metadata"].get("labels") or {})
                return 201, body
            if len(parts) == 4 and parts[:3] == ["api", "v1", "namespaces"]:
                name = parts[3]
                if method == "GET":
                    if name not in self.namespaces:
                        return self.not_found(name)
                    return 200, {"metadata": {"name": name, "labels": self.namespaces[name]}}
                if method == "DELETE":
                    self.namespaces.pop(name, None)
                    return 200, {"kind": "Status", "status": "Success"}
            if len(parts) == 7 and parts[:4] == ["apis", "apps", "v1", "namespaces"] and parts[5] == "statefulsets":
                namespace, name = parts[4], parts[6]
                if method == "GET":
                    if (namespace, name) not in self.statefulsets:
                        return self.not_found(name)
                    return 200, {"metadata": {"name": name, "namespace": namespace, "uid": "uid-" + name,
                                              "labels": {"vcluster.loft.sh/managed-by": "nmc-server"}},
                                 "spec": {"replicas": 1}, "status": {"readyReplicas": 1, "replicas": 1}}
            if len(parts) == 6 and parts[:4] == ["apis", "apps", "v1", "namespaces"] and parts[5] == "statefulsets":
                if method == "POST":
                    self.statefulsets.add((parts[4], body["metadata"]["name"]))
                    return 201, dict(body, metadata=dict(body["metadata"], uid="uid-created"))
                return 200, {"items": []}
            if len(parts) >= 6 and parts[:2] == ["apis", "rbac.authorization.k8s.io"] and parts[5] == "roles":
                if method == "POST" and self.fail_roles_with:
                    return self.fail_roles_with, {"kind": "Status", "code": self.fail_roles_with, "reason": "Forbidden"}
                return (201 if method == "POST" else 200), body or {}
            if len(parts) == 5 and parts[:3] == ["api", "v1", "namespaces"]:
                namespace, plural = parts[3], parts[4]
                if method == "POST":
                    return 201, body
                return 200, {"items": []}
            if len(parts) == 6 and parts[:3] == ["api", "v1", "namespaces"] and parts[4] == "secrets":
                if parts[5] == "vc-demo" and parts[3] == "vcluster-target":
                    encoded = base64.b64encode(KUBECONFIG_TEXT.encode("utf-8")).decode("ascii")
                    return 200, {"metadata": {"name": "vc-demo"}, "data": {"config": encoded}}
                return self.not_found(parts[5])
            if method == "POST":
                return 201, body or {}
            return 200, {"items": []}


def reserve_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class Server:
    def __init__(self, kube_url: str) -> None:
        self.port = reserve_port()
        self._tmp = tempfile.TemporaryDirectory(prefix="nmc-vcluster-test-")
        home = pathlib.Path(self._tmp.name)
        (home / ".nmc").mkdir()
        (home / ".nmc" / "config.json").write_text(
            json.dumps({"server": "127.0.0.1", "port": 6443, "token": "integration-token"}), encoding="utf-8")
        (home / ".kube").mkdir()
        (home / ".kube" / "config").write_text(f"""apiVersion: v1
kind: Config
clusters:
- cluster:
    server: {kube_url}
  name: vcluster-test
contexts:
- context:
    cluster: vcluster-test
    user: vcluster-test-user
  name: vcluster-test
current-context: vcluster-test
users:
- name: vcluster-test-user
  user:
    token: integration-token
""", encoding="utf-8")
        self.log_path = home / "nmc_server.log"
        env = {key: value for key, value in os.environ.items() if not key.startswith(("NMC_", "NM_"))}
        env.pop("KUBECONFIG", None)
        env.update({
            "HOME": str(home),
            "KUBECONFIG": str(home / ".kube" / "config"),
            "NMC_LOG_FILE": str(self.log_path),
            "NMC_AUTH_MODE": "token",
            "NMC_AUTH_TOKEN": ADMIN_TOKEN,
            "NMC_CENTRAL_AUTH_SESSION_URL": f"{kube_url}/api/session",
            "NMC_CENTRAL_AUTH_TIMEOUT_MS": "1000",
            "NMC_TRACEY_DISCOVERY_ENABLED": "0",
            "NMC_TRACEY_CVE_ENABLED": "0",
            "NMC_TRACEY_BOOTSTRAP_LOCAL_AGENT": "0",
            "NMC_AARNN_DISCOVERY_ENABLED": "0",
            "NMC_K8S_HEALTH_MONITOR": "0",
            "NMC_TRACEY_STATE_ROOT": str(home / "state"),
            "NMC_SERVER_STATE_ROOT": str(home / "state"),
            "NMC_PROVIDER_JOB_STATE_PATH": str(home / "provider-jobs.json"),
            "NMC_HOST_MAINTENANCE_STATE_PATH": str(home / "host-maintenance.json"),
        })
        self._env = env
        self.process: subprocess.Popen[str] | None = None

    def start(self) -> None:
        log_file = self.log_path.open("w", encoding="utf-8")
        self.process = subprocess.Popen(
            [str(NMC_SERVER_BIN), "--port", str(self.port)],
            cwd=REPO_ROOT, env=self._env, text=True, stdout=log_file, stderr=subprocess.STDOUT,
        )
        deadline = time.time() + 30
        while time.time() < deadline:
            if self.process.poll() is not None:
                raise AssertionError("nmc_server exited early:\n" + self.log_path.read_text(errors="replace"))
            try:
                if self.call("GET", "/health", token=None)[0] == 200:
                    return
            except OSError:
                pass
            time.sleep(0.2)
        raise AssertionError("nmc_server did not become ready")

    def alive(self) -> bool:
        return self.process is not None and self.process.poll() is None

    def stop(self) -> None:
        if self.alive():
            self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=10)
        self._tmp.cleanup()

    def call(self, method: str, path: str, *, token: str | None = ADMIN_TOKEN,
             payload: Any | None = None) -> tuple[int, Any]:
        body = json.dumps(payload).encode("utf-8") if payload is not None else None
        request = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=body, method=method)
        if token:
            request.add_header("Authorization", f"Bearer {token}")
        if body is not None:
            request.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                return response.status, json.loads(response.read().decode("utf-8") or "{}")
        except urllib.error.HTTPError as exc:
            raw = exc.read().decode("utf-8")
            try:
                return exc.code, json.loads(raw or "{}")
            except json.JSONDecodeError:
                return exc.code, {"raw": raw}


def check(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def run(server: Server, kube: MockKubernetes) -> None:
    # NMC-G07: a 404 in the first managed namespace must not crash the server.
    status, payload = server.call("GET", "/vcluster/metrics/demo")
    check(server.alive(), "nmc_server crashed while reading vcluster metrics (double free)")
    check(status == 200, f"metrics should succeed, got {status}: {payload}")
    check(payload["data"]["namespace"] == "vcluster-target", f"metrics used the wrong namespace: {payload}")

    # NMC-G07: resources must come from the namespace that holds the vcluster.
    status, payload = server.call("GET", "/vcluster/resources/demo")
    check(server.alive(), "nmc_server crashed while reading vcluster resources")
    check(status == 200, f"resources should succeed, got {status}: {payload}")
    check(json.dumps(payload).find("vcluster-target") >= 0 and json.dumps(payload).find("vcluster-other") < 0,
          f"resources reported the wrong namespace: {payload}")

    # NMC-G06: path identifiers must be DNS labels.
    status, _ = server.call("GET", "/vcluster/metrics/Demo..x")
    check(status == 400, f"invalid identifier should be refused with 400, got {status}")

    # NMC-G06: get-config needs control and returns the decoded kubeconfig.
    status, _ = server.call("GET", "/vcluster/get-config/demo", token="continuum-observe-token")
    check(status == 403, f"get-config must need control, observe got {status}")
    status, _ = server.call("GET", "/vcluster/get-config/demo", token="continuum-use-token")
    check(status == 403, f"get-config must need control, use got {status}")
    status, payload = server.call("GET", "/vcluster/get-config/demo", token="continuum-control-token")
    check(status == 200 and payload["data"]["kubeconfig"] == KUBECONFIG_TEXT,
          f"get-config should return the decoded kubeconfig: {status} {payload}")

    # NMC-G06: create needs control.
    kube.clear()
    status, _ = server.call("POST", "/vcluster/create", token="continuum-use-token",
                            payload={"name": "usetest"})
    check(status == 403, f"create must need continuum:control, use got {status}")
    check(not any(r[0] == "POST" for r in kube.snapshot()), "a refused create still reached Kubernetes")

    # NMC-G06: an existing namespace Continuum does not manage is refused.
    kube.clear()
    status, payload = server.call("POST", "/vcluster/create", token="continuum-control-token",
                                  payload={"name": "escalate", "namespace": "octobot"})
    check(status == 409, f"creating into an unmanaged namespace must be refused, got {status}: {payload}")
    check(not any("/roles" in r[1] or "/statefulsets" in r[1] for r in kube.snapshot() if r[0] == "POST"),
          "Continuum created RBAC or workloads in an unmanaged namespace")

    # NMC-G06: images outside the allowlist and invalid names are refused.
    kube.clear()
    status, _ = server.call("POST", "/vcluster/create", token="continuum-control-token",
                            payload={"name": "miner", "config": {"vcluster_image": "evil.example/miner",
                                                                  "vcluster_image_tag": "latest"}})
    check(status == 400, f"image outside the allowlist must be refused, got {status}")
    status, _ = server.call("POST", "/vcluster/create", token="continuum-control-token",
                            payload={"name": "Bad_Name"})
    check(status == 400, f"invalid vcluster name must be refused, got {status}")
    status, _ = server.call("POST", "/vcluster/create", token="continuum-control-token",
                            payload={"name": "ok", "namespace": "../kube-system"})
    check(status == 400, f"invalid namespace must be refused, got {status}")
    check(not any(r[0] == "POST" for r in kube.snapshot()), "an invalid create still reached Kubernetes")

    # NMC-G07: a failed step is an error and the new namespace is rolled back.
    kube.clear()
    kube.fail_roles_with = 403
    status, payload = server.call("POST", "/vcluster/create", token="continuum-control-token",
                                  payload={"name": "rollback"})
    kube.fail_roles_with = None
    check(status == 502 and payload.get("success") is False,
          f"a forbidden Role create must fail the request, got {status}: {payload}")
    check(("DELETE", "/api/v1/namespaces/vcluster-rollback", None) in kube.snapshot(),
          f"the namespace created for the failed vcluster was not rolled back: {kube.snapshot()}")

    # NMC-G06: a successful create uses a narrow Role.
    kube.clear()
    status, payload = server.call("POST", "/vcluster/create", token="continuum-control-token",
                                  payload={"name": "good"})
    check(status == 200 and payload.get("success") is True, f"valid create should succeed: {status} {payload}")
    roles = [r[2] for r in kube.snapshot() if r[0] == "POST" and r[1].endswith("/roles")]
    check(len(roles) == 1, f"expected one Role to be created, got {roles}")
    for rule in roles[0]["rules"]:
        check("*" not in rule["verbs"] and "*" not in rule["resources"], f"Role has a wildcard rule: {rule}")
        check("rbac.authorization.k8s.io" not in rule["apiGroups"], f"Role grants RBAC access: {rule}")


def refusal(status: int, reason: str) -> tuple[int, Any]:
    return status, {"kind": "Status", "apiVersion": "v1", "metadata": {}, "status": "Failure",
                    "message": "free text of the Kubernetes API", "reason": reason, "code": status}


def run_refusals(server: Server, kube: MockKubernetes) -> None:
    """Uses the vcluster "good" that run() created."""
    def call(method: str, path: str, payload: Any | None = None) -> tuple[int, Any]:
        kube.clear()
        return server.call(method, path, token="continuum-control-token", payload=payload)

    def refused(result: tuple[int, Any], status: int, *texts: str) -> None:
        check(result[0] == status and result[1].get("success") is False, f"expected {status}: {result}")
        check(all(text in result[1]["message"] for text in texts), f"expected {texts}: {result}")
        check("free text" not in json.dumps(result[1]), f"the answer repeats Kubernetes' text: {result}")

    def writes() -> list[tuple[str, str]]:
        return [record[:2] for record in kube.snapshot() if record[0] != "GET"]

    # A backup exists only when the answer of the API that stored it says so.
    backup = ("POST", "/vcluster/backup/good", {"backup_name": "first"})
    namespaces, config_maps = "/api/v1/namespaces", "/api/v1/namespaces/vcluster-backups/configmaps"
    kube.answers = {("POST", namespaces): refusal(403, "Forbidden")}
    refused(call(*backup), 403, "was not backed up", "'vcluster-backups' was not created", "403 (Forbidden)")
    check(writes() == [("POST", namespaces)], f"the backup went on without its namespace: {writes()}")
    no, unknown = "'good' was not backed up as 'first': ", "not known whether VCluster 'good' was backed up as 'first': "
    for answer, status, text in (
        (refusal(403, "Forbidden"), 403, no + "Kubernetes refused it with status 403 (Forbidden)."),
        (refusal(409, "AlreadyExists"), 409, no + "Kubernetes refused it with status 409 (AlreadyExists)."),
        (refusal(401, "Unauthorized"), 502, no + "Kubernetes refused it with status 401"),
        (refusal(201, "Created"), 502, unknown + "Kubernetes answered with status 201"),
        ((201, {"kind": "ConfigMap", "metadata": {"name": "first"}, "data": {}}), 502, unknown),
        ((0, None), 502, unknown + "Kubernetes gave no answer."),
    ):
        kube.answers = {("POST", config_maps): answer}
        refused(call(*backup), status, text)
    kube.answers = {}
    status, payload = call(*backup)
    check(status == 200 and "backed up successfully" in payload["message"], f"backup should succeed: {status} {payload}")
    stored = [r[2] for r in kube.snapshot() if r[:2] == ("POST", config_maps)]
    check(len(stored) == 1 and "backup.json" in stored[0]["data"], f"the backup was not stored: {stored}")

    # A refused delete changes nothing and can be repeated.
    namespace = "/api/v1/namespaces/vcluster-good"
    for answer, status, text in (
        (refusal(403, "Forbidden"), 403, "(namespace 'vcluster-good') was not deleted: Kubernetes refused it"),
        ((0, None), 502, "not known whether VCluster 'good' (namespace 'vcluster-good') was deleted"),
    ):
        kube.answers = {("DELETE", namespace): answer}
        refused(call("DELETE", "/vcluster/delete/good"), status, text)
        check(set(writes()) == {("DELETE", namespace)}, f"something else was changed: {writes()}")
        check(call("GET", "/vcluster/config/good")[0] == 200, "NMC forgot the vcluster after a failed delete")
    kube.answers = {}
    status, payload = call("DELETE", "/vcluster/delete/good")
    check(status == 200 and payload["success"] is True, f"the second delete should succeed: {status} {payload}")
    check(call("GET", "/vcluster/config/good")[0] == 404, "NMC kept a deleted vcluster")

    # The same for cluster entries. This count is the one place that shows NMC's own entries.
    entries = "/apis/aarnn.network/v1/namespaces/default/k8sclusters"
    create = ("POST", "/k8s/create", {"name": "entry", "region": "somewhere", "tracey": {"agent_id": "agent"}})

    def known() -> tuple[int, int]:
        status, payload = server.call("GET", "/tracey/adaptive")
        check(status == 200, f"no count of the entries: {status} {payload}")
        count = payload["data"]["infrastructure"]
        return count["k8s_clusters"], count["tracey_requirements"]

    before = known()
    with_entry = (before[0] + 1, before[1] + 1)
    kube.answers = {("POST", entries): refusal(404, "NotFound")}
    refused(call(*create), 404, "was not created", "404 (NotFound)")
    check(known() == before, "NMC keeps an entry for a cluster that was not created")
    kube.answers = {}
    status, payload = call(*create)
    check(status == 200, f"create should succeed: {status} {payload}")
    check(known() == with_entry, "NMC has no entry for the created cluster")
    kube.answers = {("DELETE", entries + "/entry"): refusal(403, "Forbidden")}
    refused(call("DELETE", "/k8s/delete/entry"), 403, "was not deleted", "403 (Forbidden)")
    check(known() == with_entry, "NMC forgot the cluster after a refused delete")
    kube.answers = {}
    status, payload = call("DELETE", "/k8s/delete/entry")
    check(status == 200, f"the second delete should succeed: {status} {payload}")
    check(known() == before, "NMC keeps an entry for a deleted cluster")

    # Not supported yet: an error, and nothing is sent.
    for path in ("/vcluster/pause/demo", "/vcluster/resume/demo", "/vcluster/upgrade/demo",
                 "/k8s/suspend/entry", "/k8s/resume/entry"):
        refused(call("POST", path, {"version": "1.0.0"}), 501, "not supported yet; nothing was changed")
        sent = [record[:2] for record in kube.snapshot() if record[1] != "/api/session"]
        check(sent == [], f"{path} sent {sent}")


def main() -> int:
    if not NMC_SERVER_BIN.exists():
        print(f"[vcluster-safety-test] nmc_server binary not found at {NMC_SERVER_BIN}", file=sys.stderr)
        return 1
    kube = MockKubernetes()
    server = Server(kube.url)
    try:
        server.start()
        run(server, kube)
        run_refusals(server, kube)
    except Exception:
        print(server.log_path.read_text(errors="replace")[-4000:], file=sys.stderr)
        raise
    finally:
        server.stop()
        kube.stop()
    print("[vcluster-safety-test] passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

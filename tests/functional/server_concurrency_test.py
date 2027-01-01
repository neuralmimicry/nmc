#!/usr/bin/env python3
"""
Worker-pool starvation regression test (NMC-G01).

On 29 Nov every Continuum route stalled for about 5 s at once. cpp-httplib
keeps a worker on each connection while it waits for a request, and the
server ran the library defaults: max(8, cores - 1) workers, 5 s keep-alive,
backlog 5. Idle sockets plus slow handlers took every worker.

This test starts a real nmc_server and, at the same time:
- opens many TCP connections that never send a request (pre-connects,
  scanners, an idle-socket attack);
- leaves several keep-alive connections idle after one request each;
- fires more slow upstream calls (a Gail mock that takes 3 s) than the Gail
  bulkhead admits.

With the fix, /health and the authenticated Tracey heartbeat must answer in
under 500 ms throughout, the Gail calls over the bulkhead must be refused
quickly with 503 and Retry-After, and the admitted ones must succeed.

A baseline run with the old settings (8 workers, 5 s keep-alive, no deferred
accept, no bulkheads) must show the stall, which proves that the scenario
still reproduces the original failure.
"""

from __future__ import annotations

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

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_SERVER_BIN = REPO_ROOT / "nmc_server" / "build" / "nmc_server"
NMC_SERVER_BIN = pathlib.Path(os.getenv("NMC_SERVER_BIN", str(DEFAULT_SERVER_BIN)))
ADMIN_TOKEN = "concurrency-test-admin-token"
SLOW_UPSTREAM_SECONDS = 3.0
FAST_ROUTE_BUDGET_SECONDS = 0.5


class SlowGail:
    def __init__(self) -> None:
        class Handler(BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802
                time.sleep(SLOW_UPSTREAM_SECONDS)
                body = b'{"status":"ok"}'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *_args: Any) -> None:
                return

        self._server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._server.daemon_threads = True
        self.url = f"http://127.0.0.1:{self._server.server_address[1]}"
        threading.Thread(target=self._server.serve_forever, daemon=True).start()

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()


def write_minimal_k8s_config(home_dir: pathlib.Path) -> None:
    """nmc_server refuses to start without ~/.nmc/config.json; no cluster is needed."""
    config_dir = home_dir / ".nmc"
    config_dir.mkdir(parents=True, exist_ok=True)
    (config_dir / "config.json").write_text(
        json.dumps({"server": "127.0.0.1", "port": 6443, "token": "integration-token"}),
        encoding="utf-8",
    )


def reserve_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class HangingKubernetes:
    """A Kubernetes API that accepts connections and answers after 15 s."""

    def __init__(self) -> None:
        class Handler(BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802
                time.sleep(15)
                body = b'{"kind":"NamespaceList","items":[]}'
                try:
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                except OSError:
                    pass

            def log_message(self, *_args: Any) -> None:
                return

        self._server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._server.daemon_threads = True
        self.url = f"http://127.0.0.1:{self._server.server_address[1]}"
        threading.Thread(target=self._server.serve_forever, daemon=True).start()

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()


class Server:
    def __init__(self, gail_url: str, extra_env: dict[str, str], kube_url: str | None = None) -> None:
        self.port = reserve_port()
        self._tmp = tempfile.TemporaryDirectory(prefix="nmc-concurrency-test-")
        self.log_path = pathlib.Path(self._tmp.name) / "nmc_server.log"
        env = {key: value for key, value in os.environ.items() if not key.startswith(("NMC_", "NM_"))}
        env.update({
            "HOME": self._tmp.name,
            "NMC_LOG_FILE": str(self.log_path),
            "NMC_AUTH_MODE": "token",
            "NMC_AUTH_TOKEN": ADMIN_TOKEN,
            "NMC_TRACEY_DISCOVERY_ENABLED": "0",
            "NMC_TRACEY_CVE_ENABLED": "0",
            "NMC_TRACEY_BOOTSTRAP_LOCAL_AGENT": "0",
            "NMC_AARNN_DISCOVERY_ENABLED": "0",
            "NMC_K8S_HEALTH_MONITOR": "0",
            "NMC_GAIL_BASE_URL": gail_url,
            "NMC_GAIL_API_TOKEN": "gail-test-token",
            "NMC_TRACEY_STATE_ROOT": str(pathlib.Path(self._tmp.name) / "state"),
            "NMC_SERVER_STATE_ROOT": str(pathlib.Path(self._tmp.name) / "state"),
            "NMC_PROVIDER_JOB_STATE_PATH": str(pathlib.Path(self._tmp.name) / "provider-jobs.json"),
            "NMC_HOST_MAINTENANCE_STATE_PATH": str(pathlib.Path(self._tmp.name) / "host-maintenance.json"),
        })
        if kube_url:
            kube_dir = pathlib.Path(self._tmp.name) / ".kube"
            kube_dir.mkdir(parents=True, exist_ok=True)
            (kube_dir / "config").write_text(
                "apiVersion: v1\nkind: Config\nclusters:\n- cluster:\n    server: " + kube_url +
                "\n  name: hang\ncontexts:\n- context:\n    cluster: hang\n    user: hang\n  name: hang\n"
                "current-context: hang\nusers:\n- name: hang\n  user:\n    token: integration-token\n",
                encoding="utf-8",
            )
            env["KUBECONFIG"] = str(kube_dir / "config")
        else:
            env.pop("KUBECONFIG", None)
        env.update(extra_env)
        self._env = env
        self._process: subprocess.Popen[str] | None = None

    def start(self) -> None:
        write_minimal_k8s_config(pathlib.Path(self._tmp.name))
        log_file = self.log_path.open("w", encoding="utf-8")
        self._process = subprocess.Popen(
            [str(NMC_SERVER_BIN), "--port", str(self.port)],
            cwd=REPO_ROOT, env=self._env, text=True, stdout=log_file, stderr=subprocess.STDOUT,
        )
        deadline = time.time() + 30
        while time.time() < deadline:
            if self._process.poll() is not None:
                raise AssertionError("nmc_server exited early:\n" + self.log_path.read_text(errors="replace"))
            try:
                if request("GET", self.port, "/health", timeout=2)[0] == 200:
                    return
            except OSError:
                pass
            time.sleep(0.2)
        raise AssertionError("nmc_server did not become ready")

    def stop(self) -> None:
        if self._process is not None and self._process.poll() is None:
            self._process.terminate()
            try:
                self._process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self._process.kill()
                self._process.wait(timeout=10)
        self._tmp.cleanup()

    def log_tail(self) -> str:
        return self.log_path.read_text(errors="replace")[-3000:]


def request(method: str, port: int, path: str, *, token: str | None = None,
            payload: Any | None = None, timeout: float = 15) -> tuple[int, dict[str, str], float]:
    body = json.dumps(payload).encode("utf-8") if payload is not None else None
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=body, method=method)
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    if body is not None:
        req.add_header("Content-Type", "application/json")
    started = time.monotonic()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as response:
            response.read()
            return response.status, dict(response.headers), time.monotonic() - started
    except urllib.error.HTTPError as exc:
        exc.read()
        return exc.code, dict(exc.headers), time.monotonic() - started


def open_idle_sockets(port: int, count: int) -> list[socket.socket]:
    sockets = []
    for _ in range(count):
        sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        sockets.append(sock)
    return sockets


def open_used_keepalive_sockets(port: int, count: int) -> list[socket.socket]:
    """Connections that complete one keep-alive request and then go quiet."""
    sockets = []
    for _ in range(count):
        sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        sock.sendall(b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n")
        sock.recv(65536)
        sockets.append(sock)
    return sockets


def close_all(sockets: list[socket.socket]) -> None:
    for sock in sockets:
        try:
            sock.close()
        except OSError:
            pass


def run_load(server: Server, *, idle_sockets: int, keepalive_sockets: int, slow_calls: int,
             probes: int) -> dict[str, Any]:
    idle = open_idle_sockets(server.port, idle_sockets)
    used = open_used_keepalive_sockets(server.port, keepalive_sockets)
    slow_results: list[tuple[int, dict[str, str], float]] = []
    lock = threading.Lock()

    def slow_call() -> None:
        result = request("GET", server.port, "/gail/trading/status", token=ADMIN_TOKEN, timeout=30)
        with lock:
            slow_results.append(result)

    threads = [threading.Thread(target=slow_call) for _ in range(slow_calls)]
    for thread in threads:
        thread.start()
    time.sleep(0.4)

    health: list[float] = []
    heartbeat: list[float] = []
    for index in range(probes):
        status, _headers, elapsed = request("GET", server.port, "/health", timeout=30)
        assert status == 200, f"/health returned {status}"
        health.append(elapsed)
        status, _headers, elapsed = request(
            "POST", server.port, "/tracey/agents/heartbeat", token=ADMIN_TOKEN, timeout=30,
            payload={"agent_id": f"load-agent-{index}", "status": "healthy"},
        )
        assert status == 200, f"heartbeat returned {status}"
        heartbeat.append(elapsed)

    for thread in threads:
        thread.join(timeout=60)
    close_all(idle)
    close_all(used)
    return {"health": health, "heartbeat": heartbeat, "slow": slow_results}


def test_fixed_configuration(gail: SlowGail) -> None:
    server = Server(gail.url, {
        "NMC_HTTP_THREADS": "48",
        "NMC_HTTP_BULKHEAD_GAIL": "4",
        "NMC_HTTP_BULKHEAD_WAIT_MS": "100",
    })
    server.start()
    try:
        # More silent connections than there are workers: deferred accept
        # keeps them in the kernel, so none of them holds a worker.
        result = run_load(server, idle_sockets=120, keepalive_sockets=16, slow_calls=12, probes=10)
    except Exception:
        print(server.log_tail(), file=sys.stderr)
        raise
    finally:
        server.stop()

    worst_health = max(result["health"])
    worst_heartbeat = max(result["heartbeat"])
    print(f"[server-concurrency-test] fixed: worst /health {worst_health * 1000:.0f} ms, "
          f"worst heartbeat {worst_heartbeat * 1000:.0f} ms")
    assert worst_health < FAST_ROUTE_BUDGET_SECONDS, f"/health stalled: {result['health']}"
    assert worst_heartbeat < FAST_ROUTE_BUDGET_SECONDS, f"heartbeat stalled: {result['heartbeat']}"

    admitted = [r for r in result["slow"] if r[0] == 200]
    refused = [r for r in result["slow"] if r[0] == 503]
    assert len(admitted) == 4, f"expected 4 admitted Gail calls, got {[r[0] for r in result['slow']]}"
    assert len(refused) == 8, f"expected 8 refused Gail calls, got {[r[0] for r in result['slow']]}"
    assert all(r[1].get("Retry-After") == "1" for r in refused), "refused calls must carry Retry-After"
    assert all(r[2] < 1.0 for r in refused), f"refusals must be fast: {[round(r[2], 2) for r in refused]}"
    assert all(r[2] >= SLOW_UPSTREAM_SECONDS - 0.5 for r in admitted), "admitted calls should reach the upstream"


def test_old_configuration_reproduces_the_stall(gail: SlowGail) -> None:
    server = Server(gail.url, {
        "NMC_HTTP_THREADS": "8",
        "NMC_HTTP_KEEPALIVE_TIMEOUT_SECONDS": "5",
        "NMC_HTTP_READ_TIMEOUT_SECONDS": "5",
        "NMC_HTTP_DEFER_ACCEPT_SECONDS": "0",
        "NMC_HTTP_BULKHEADS_ENABLED": "false",
    })
    server.start()
    try:
        result = run_load(server, idle_sockets=8, keepalive_sockets=0, slow_calls=0, probes=1)
    finally:
        server.stop()
    worst = max(result["health"])
    print(f"[server-concurrency-test] old settings: /health took {worst * 1000:.0f} ms")
    assert worst > 1.0, (
        "the old settings no longer reproduce the starvation, so this test would not detect a regression"
    )


def test_kubernetes_calls_have_a_deadline(gail: SlowGail) -> None:
    """NMC-G03: a stalled Kubernetes API no longer holds the shared client."""
    kube = HangingKubernetes()
    server = Server(gail.url, {"NMC_K8S_REQUEST_TIMEOUT_SECONDS": "2"}, kube_url=kube.url)
    server.start()
    durations: list[float] = []
    lock = threading.Lock()

    def list_vclusters() -> None:
        _status, _headers, elapsed = request("GET", server.port, "/vcluster/list", token=ADMIN_TOKEN, timeout=40)
        with lock:
            durations.append(elapsed)

    try:
        threads = [threading.Thread(target=list_vclusters) for _ in range(2)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(timeout=60)
    except Exception:
        print(server.log_tail(), file=sys.stderr)
        raise
    finally:
        server.stop()
        kube.stop()
    print(f"[server-concurrency-test] stalled Kubernetes API: /vcluster/list took "
          f"{', '.join(f'{d:.1f}' for d in sorted(durations))} s")
    assert len(durations) == 2, "both Kubernetes requests should complete"
    # The second request waits for the first one's deadline, then has its own.
    assert max(durations) < 8.0, f"Kubernetes calls were not bounded by the deadline: {durations}"


def main() -> int:
    if not NMC_SERVER_BIN.exists():
        print(f"[server-concurrency-test] nmc_server binary not found at {NMC_SERVER_BIN}", file=sys.stderr)
        return 1
    gail = SlowGail()
    try:
        test_old_configuration_reproduces_the_stall(gail)
        test_fixed_configuration(gail)
        test_kubernetes_calls_have_a_deadline(gail)
    finally:
        gail.stop()
    print("[server-concurrency-test] passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

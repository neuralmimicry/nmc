#!/usr/bin/env python3
"""
End-to-end negative tests for Tracey UDP discovery trust (NMC-G02).

A real nmc_server runs with discovery enabled on a random UDP port, a trusted
discovery key, a status bearer token and a bearer allowlist of 127.0.0.2/32.
Two mock Tracey status endpoints listen on 127.0.0.2 (allowlisted) and
127.0.0.3 (private, but outside the bearer allowlist).

The test proves that:
- forged, unsigned, wrong-key and replayed announcements are refused and never
  cause a request to the announced address;
- a forged announcement cannot redirect a verified agent's status address;
- a verified agent inside the allowlist is polled with the bearer token;
- a verified agent outside the allowlist is polled without it;
- with no trusted key configured, the UDP listener is not bound at all.

Announcements are signed exactly as tracey/src/discovery.rs signs them, using
the pure-Python BLAKE3 in blake3_reference.py.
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

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from blake3_reference import blake3, blake3_keyed  # noqa: E402

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_SERVER_BIN = REPO_ROOT / "nmc_server" / "build" / "nmc_server"
NMC_SERVER_BIN = pathlib.Path(os.getenv("NMC_SERVER_BIN", str(DEFAULT_SERVER_BIN)))
ADMIN_TOKEN = "discovery-test-admin-token"
STATUS_BEARER = "continuum-status-bearer-secret"
FLEET_KEY = "tracey-fleet-discovery-key"


def sign_announcement(announcement: dict[str, Any], shared_key: str) -> str:
    """Mirror of Tracey's sign_payload (current format, nested digests empty)."""
    caps = announcement["capabilities"]
    fields = [
        announcement["agent_id"],
        announcement["agent_version"],
        str(announcement["ts_ms"]),
        announcement.get("addr") or "",
        announcement.get("status_addr") or "",
        caps["os"],
        caps["arch"],
        str(caps["cpu_cores"]),
        ",".join(caps["tags"]),
        "true" if announcement.get("is_coordinator") else "false",
        str(announcement.get("coordinator_epoch") or 0),
        str(announcement.get("score") or 0),
        "",
        "",
        "",
    ]
    key = blake3(shared_key.encode("utf-8"))
    return blake3_keyed(key, "|".join(fields).encode("utf-8")).hex()


def build_announcement(agent_id: str, status_addr: str, *, ts_ms: int | None = None,
                       key: str | None = FLEET_KEY) -> dict[str, Any]:
    announcement: dict[str, Any] = {
        "agent_id": agent_id,
        "agent_version": "0.9.4",
        "ts_ms": ts_ms if ts_ms is not None else int(time.time() * 1000),
        "addr": None,
        "status_addr": status_addr,
        "ban_advertisement": None,
        "fault_advertisement": None,
        "slurm": None,
        "capabilities": {"os": "linux", "arch": "x86_64", "cpu_cores": 4, "tags": []},
        "signature": "",
        "is_coordinator": False,
        "coordinator_epoch": 0,
        "score": 1,
        "prometheus_probe": None,
    }
    if key is not None:
        announcement["signature"] = sign_announcement(announcement, key)
    return announcement


def encode(announcement: dict[str, Any]) -> bytes:
    # serde_json compact form: no whitespace.
    return json.dumps(announcement, separators=(",", ":")).encode("utf-8")


class MockTraceyStatus:
    """Records every request and its Authorization header."""

    def __init__(self, host: str, agent_id: str) -> None:
        self.agent_id = agent_id
        self.records: list[tuple[str, str]] = []
        self._lock = threading.Lock()
        parent = self

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802
                with parent._lock:
                    parent.records.append((self.path, self.headers.get("Authorization", "")))
                body = json.dumps({"agent_id": parent.agent_id, "status": "healthy"}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *_args: Any) -> None:
                return

        self._server = ThreadingHTTPServer((host, 0), Handler)
        self.url = f"http://{host}:{self._server.server_address[1]}"
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()

    def snapshot(self) -> list[tuple[str, str]]:
        with self._lock:
            return list(self.records)


def write_minimal_k8s_config(home_dir: pathlib.Path) -> None:
    """nmc_server refuses to start without ~/.nmc/config.json; no cluster is needed."""
    config_dir = home_dir / ".nmc"
    config_dir.mkdir(parents=True, exist_ok=True)
    (config_dir / "config.json").write_text(
        json.dumps({"server": "127.0.0.1", "port": 6443, "token": "integration-token"}),
        encoding="utf-8",
    )


def reserve_port(kind: int) -> int:
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class Server:
    def __init__(self, extra_env: dict[str, str]) -> None:
        self.port = reserve_port(socket.SOCK_STREAM)
        self.udp_port = reserve_port(socket.SOCK_DGRAM)
        self._tmp = tempfile.TemporaryDirectory(prefix="nmc-discovery-test-")
        self.log_path = pathlib.Path(self._tmp.name) / "nmc_server.log"
        env = os.environ.copy()
        for name in list(env):
            if name.startswith(("NMC_", "NM_")):
                env.pop(name)
        env.update({
            "HOME": self._tmp.name,
            "NMC_LOG_FILE": str(self.log_path),
            "NMC_AUTH_MODE": "token",
            "NMC_AUTH_TOKEN": ADMIN_TOKEN,
            "NMC_TRACEY_DISCOVERY_ENABLED": "1",
            "NMC_TRACEY_DISCOVERY_BIND_ADDR": "127.0.0.1",
            "NMC_TRACEY_DISCOVERY_PORT": str(self.udp_port),
            "NMC_TRACEY_STATUS_POLL_MS": "1000",
            "NMC_TRACEY_STATUS_TIMEOUT_MS": "1000",
            "NMC_TRACEY_BOOTSTRAP_LOCAL_AGENT": "0",
            "NMC_TRACEY_CVE_ENABLED": "0",
            "NMC_AARNN_DISCOVERY_ENABLED": "0",
            "NMC_TRACEY_STATUS_BEARER_TOKEN": STATUS_BEARER,
            "NMC_TRACEY_STATE_ROOT": str(pathlib.Path(self._tmp.name) / "state"),
            "NMC_PROVIDER_JOB_STATE_PATH": str(pathlib.Path(self._tmp.name) / "provider-jobs.json"),
            "NMC_HOST_MAINTENANCE_STATE_PATH": str(pathlib.Path(self._tmp.name) / "host-maintenance.json"),
        })
        env.update(extra_env)
        self._env = env
        self._process: subprocess.Popen[str] | None = None

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def start(self) -> None:
        write_minimal_k8s_config(pathlib.Path(self._tmp.name))
        log_file = self.log_path.open("w", encoding="utf-8")
        self._process = subprocess.Popen(
            [str(NMC_SERVER_BIN), "--port", str(self.port)],
            cwd=REPO_ROOT, env=self._env, text=True, stdout=log_file, stderr=subprocess.STDOUT,
        )
        deadline = time.time() + 20
        while time.time() < deadline:
            if self._process.poll() is not None:
                raise AssertionError("nmc_server exited early:\n" + self.log_path.read_text(errors="replace"))
            try:
                status, _ = self.get("/health", token=None)
                if status == 200:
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

    def get(self, path: str, token: str | None = ADMIN_TOKEN) -> tuple[int, Any]:
        request = urllib.request.Request(f"{self.base_url}{path}")
        if token:
            request.add_header("Authorization", f"Bearer {token}")
        try:
            with urllib.request.urlopen(request, timeout=10) as response:
                return response.status, json.loads(response.read().decode("utf-8") or "{}")
        except urllib.error.HTTPError as exc:
            return exc.code, json.loads(exc.read().decode("utf-8") or "{}")

    def send_datagram(self, payload: bytes) -> None:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.sendto(payload, ("127.0.0.1", self.udp_port))

    def agents(self) -> dict[str, dict[str, Any]]:
        status, payload = self.get("/tracey/agents")
        assert_true(status == 200, f"/tracey/agents returned {status}")
        data = payload.get("data", {})
        return {agent["agent_id"]: agent for agent in data.get("agents", [])}

    def discovery(self) -> dict[str, Any]:
        _, payload = self.get("/tracey/agents")
        return payload.get("data", {}).get("discovery", {})


def assert_true(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def wait_until(predicate, timeout: float, message: str) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return
        time.sleep(0.1)
    raise AssertionError(message)


def run_enforcing_server() -> None:
    inside = MockTraceyStatus("127.0.0.2", "tracey-good")
    outside = MockTraceyStatus("127.0.0.3", "tracey-outside")
    inside.start()
    outside.start()
    server = Server({
        "NMC_TRACEY_DISCOVERY_SHARED_KEYS": "retired-fleet-key," + FLEET_KEY,
        "NMC_TRACEY_STATUS_BEARER_CIDRS": "127.0.0.2/32",
    })
    try:
        server.start()

        # 1. Forged announcements are refused before anything is stored.
        server.send_datagram(encode(build_announcement("tracey-evil", outside.url, key=None)))
        forged = build_announcement("tracey-evil", outside.url, key=None)
        forged["signature"] = "a" * 64
        server.send_datagram(encode(forged))
        server.send_datagram(encode(build_announcement("tracey-evil", outside.url, key="attacker-guess")))
        server.send_datagram(b'{"agent_id":"tracey-evil","status_addr":"' + outside.url.encode() + b'"}')
        time.sleep(2.5)
        assert_true(outside.snapshot() == [],
                    f"Continuum contacted an address from a forged announcement: {outside.snapshot()}")
        assert_true("tracey-evil" not in server.agents(), "a forged announcement created an agent")
        discovery = server.discovery()
        assert_true(discovery.get("listener_active") is True, f"listener should be active: {discovery}")
        assert_true(discovery.get("trusted_key_count") == 2, f"two trusted keys expected: {discovery}")
        assert_true(discovery.get("rejected", {}).get("signature", 0) >= 3,
                    f"forged announcements were not counted as signature failures: {discovery}")

        # 2. A verified agent inside the bearer allowlist is polled with the token.
        good = build_announcement("tracey-good", inside.url)
        server.send_datagram(encode(good))
        wait_until(lambda: any(auth for _, auth in inside.snapshot()), 6,
                   "verified agent inside the allowlist was not polled with the bearer token")
        assert_true(all(auth == f"Bearer {STATUS_BEARER}" for _, auth in inside.snapshot()),
                    f"unexpected Authorization headers: {inside.snapshot()}")
        agent = server.agents()["tracey-good"]
        assert_true(agent.get("signature_verified") is True and agent.get("status_addr_trusted") is True,
                    f"verified agent state wrong: {agent}")

        # 3. A replay of the same signed datagram is refused.
        replays_before = server.discovery()["rejected"]["replay_or_skew"]
        server.send_datagram(encode(good))
        wait_until(lambda: server.discovery()["rejected"]["replay_or_skew"] > replays_before, 5,
                   "replayed announcement was not refused")

        # 4. A forged redirect of the verified agent is refused; the address is unchanged.
        redirect = dict(good)
        redirect["ts_ms"] = good["ts_ms"] + 1000
        redirect["status_addr"] = outside.url  # keeps the old signature
        signature_failures = server.discovery()["rejected"]["signature"]
        server.send_datagram(encode(redirect))
        wait_until(lambda: server.discovery()["rejected"]["signature"] > signature_failures, 5,
                   "forged redirect was not refused")
        assert_true(server.agents()["tracey-good"]["status_addr"] == inside.url,
                    "forged redirect changed the trusted status address")

        # 5. A verified agent outside the bearer allowlist is polled without the token.
        server.send_datagram(encode(build_announcement("tracey-outside", outside.url)))
        wait_until(lambda: len(outside.snapshot()) > 0, 6, "verified agent outside the allowlist was not polled")
        assert_true(all(auth == "" for _, auth in outside.snapshot()),
                    f"bearer token leaked outside the allowlist: {outside.snapshot()}")

        # 6. A newer, correctly signed announcement may move a verified agent.
        moved = build_announcement("tracey-good", outside.url, ts_ms=good["ts_ms"] + 2000)
        server.send_datagram(encode(moved))
        wait_until(lambda: server.agents()["tracey-good"]["status_addr"] == outside.url, 5,
                   "a newer verified announcement did not update the status address")
        print("[tracey-discovery-test] enforcing server: all checks passed")
    except Exception:
        print(server.log_path.read_text(errors="replace")[-4000:], file=sys.stderr)
        raise
    finally:
        server.stop()
        inside.stop()
        outside.stop()


def run_keyless_server() -> None:
    target = MockTraceyStatus("127.0.0.2", "tracey-keyless")
    target.start()
    server = Server({})
    try:
        server.start()
        discovery = server.discovery()
        assert_true(discovery.get("listener_active") is False and discovery.get("inactive_reason"),
                    f"listener must stay unbound without a trusted key: {discovery}")
        server.send_datagram(encode(build_announcement("tracey-keyless", target.url)))
        time.sleep(2.0)
        assert_true("tracey-keyless" not in server.agents(), "keyless server accepted an announcement")
        assert_true(target.snapshot() == [], "keyless server contacted an announced address")
        print("[tracey-discovery-test] keyless server: listener disabled as expected")
    finally:
        server.stop()
        target.stop()


def main() -> int:
    if not NMC_SERVER_BIN.exists():
        print(f"[tracey-discovery-test] nmc_server binary not found at {NMC_SERVER_BIN}", file=sys.stderr)
        return 1
    run_enforcing_server()
    run_keyless_server()
    print("[tracey-discovery-test] passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

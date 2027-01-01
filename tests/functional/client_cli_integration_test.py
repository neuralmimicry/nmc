#!/usr/bin/env python3
"""
Functional CLI integration test with a local mock HTTP server.

Coverage goals:
- request precision (method/path/query/body serialization)
- command correctness (success/failure exit codes)
- resilience (input validation before network calls)
- robustness (malformed upstream response handling)
"""

from __future__ import annotations

import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import threading
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import List


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_BIN = REPO_ROOT / "nmc_client" / "build" / "nmc"
NMC_BIN = pathlib.Path(os.getenv("NMC_BIN", str(DEFAULT_BIN)))
AUTH_ENV_KEYS = (
    "NMC_OIDC_ACCESS_TOKEN",
    "NM_OIDC_ACCESS_TOKEN",
    "NMC_BEARER_TOKEN",
    "NM_BEARER_TOKEN",
    "NMC_AUTH_TOKEN",
    "NM_AUTH_TOKEN",
)
GAIL_ENV_KEYS = (
    "NMC_GAIL_BASE_URL",
    "GAIL_BASE_URL",
    "NMC_GAIL_URL",
    "GAIL_URL",
    "NMC_GAIL_API_TOKEN",
    "GAIL_API_TOKEN",
    "NMC_GAIL_BEARER_TOKEN",
    "GAIL_BEARER_TOKEN",
    "NMC_GAIL_AUTH_TOKEN",
    "GAIL_AUTH_TOKEN",
)


@dataclass(frozen=True)
class RequestRecord:
    method: str
    path: str
    body: str
    authorization: str
    content_type: str


class MockServer:
    def __init__(self) -> None:
        self._records: List[RequestRecord] = []
        self.product_catalog_status = 200
        self.legacy_product_catalog: object = {"schema_version": 1, "products": [{"id": "cora"}]}
        self._lock = threading.Lock()
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None

        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt: str, *args) -> None:  # noqa: D401
                # Suppress noisy test logs.
                return

            def do_GET(self) -> None:
                outer._handle(self)

            def do_POST(self) -> None:
                outer._handle(self)

            def do_DELETE(self) -> None:
                outer._handle(self)

            def do_PUT(self) -> None:
                outer._handle(self)

            def do_PATCH(self) -> None:
                outer._handle(self)

        self._handler_cls = Handler

    @property
    def base_url(self) -> str:
        if not self._httpd:
            raise RuntimeError("mock server is not started")
        host, port = self._httpd.server_address
        return f"http://{host}:{port}"

    def start(self) -> None:
        self._httpd = ThreadingHTTPServer(("127.0.0.1", 0), self._handler_cls)
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        if self._httpd:
            self._httpd.shutdown()
            self._httpd.server_close()
            self._httpd = None
        if self._thread:
            self._thread.join(timeout=5)
            self._thread = None

    def clear_records(self) -> None:
        with self._lock:
            self._records.clear()

    def records(self) -> List[RequestRecord]:
        with self._lock:
            return list(self._records)

    def _record(
        self,
        method: str,
        path: str,
        body: str,
        authorization: str,
        content_type: str,
    ) -> None:
        with self._lock:
            self._records.append(
                RequestRecord(
                    method=method,
                    path=path,
                    body=body,
                    authorization=authorization,
                    content_type=content_type,
                )
            )

    @staticmethod
    def _send_json(handler: BaseHTTPRequestHandler, status: int, payload: object) -> None:
        data = json.dumps(payload).encode("utf-8")
        handler.send_response(status)
        handler.send_header("Content-Type", "application/json")
        handler.send_header("Content-Length", str(len(data)))
        handler.end_headers()
        handler.wfile.write(data)

    @staticmethod
    def _send_text(handler: BaseHTTPRequestHandler, status: int, payload: str) -> None:
        data = payload.encode("utf-8")
        handler.send_response(status)
        handler.send_header("Content-Type", "text/plain")
        handler.send_header("Content-Length", str(len(data)))
        handler.end_headers()
        handler.wfile.write(data)

    def _handle(self, handler: BaseHTTPRequestHandler) -> None:
        length_header = handler.headers.get("Content-Length", "0")
        try:
            length = int(length_header)
        except ValueError:
            length = 0
        raw_body = handler.rfile.read(length) if length > 0 else b""
        body = raw_body.decode("utf-8")
        self._record(
            handler.command,
            handler.path,
            body,
            handler.headers.get("Authorization", ""),
            handler.headers.get("Content-Type", ""),
        )

        path_only = handler.path.split("?", 1)[0]
        if handler.command == "GET" and path_only == "/platform/products":
            self._send_json(handler, self.product_catalog_status, {
                "success": self.product_catalog_status == 200,
                "data": {"schema_version": 1, "products": [{"id": "cora"}]},
            })
            return
        if handler.command == "GET" and path_only == "/services/health/monitoring/public/products.json":
            self._send_json(handler, 200, self.legacy_product_catalog)
            return
        rack_match = re.match(r"^/tracey/racks/([^/]+)$", path_only)
        analysis_match = re.match(r"^/tracey/agents/([^/]+)/analysis$", path_only)
        server_match = re.match(r"^/tracey/agents/([^/]+)/server$", path_only)
        gpu_match = re.match(r"^/tracey/agents/([^/]+)/gpus/([^/]+)/telemetry$", path_only)
        control_match = re.match(r"^/tracey/agents/([^/]+)/control$", path_only)
        deepdive_match = re.match(r"^/tracey/agents/([^/]+)/deepdive$", path_only)
        gail_trading_get_match = re.match(
            r"^/(gail/trading|v1/trading)/(overview|status|portfolio|positions|history|logs|exchanges|currencies|config)$",
            path_only,
        )
        gail_trading_post_match = re.match(
            r"^/(gail/trading|v1/trading)/(config|pause|resume|override|evaluate)$",
            path_only,
        )

        if handler.command == "GET" and path_only == "/tracey/analytics":
            self._send_json(handler, 200, {"route": "tracey_analytics", "path": handler.path})
            return

        if handler.command == "GET" and path_only == "/tracey/fleet":
            self._send_json(handler, 200, {"route": "tracey_fleet", "path": handler.path})
            return

        if handler.command == "GET" and path_only == "/tracey/adaptive":
            self._send_json(handler, 200, {"route": "tracey_adaptive", "path": handler.path})
            return

        if handler.command == "GET" and rack_match:
            self._send_json(
                handler,
                200,
                {
                    "route": "tracey_rack",
                    "rack_id": rack_match.group(1),
                    "path": handler.path,
                },
            )
            return

        if handler.command == "GET" and path_only == "/healthz":
            self._send_json(
                handler,
                200,
                {"ok": True, "service": "gail", "version": "0.1.0", "path": handler.path},
            )
            return

        if handler.command == "GET" and path_only == "/k8s/deployment/recovery-status":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Deployment recovery preflight retrieved.",
                    "data": {"eligible": True, "blockers": [], "cluster_id": "rk1"},
                },
            )
            return

        if handler.command == "GET" and path_only == "/k8s/statefulset/status":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Continuum StatefulSet status retrieved.",
                    "data": {"kind": "StatefulSet", "cluster_id": "rk1", "healthy": True},
                },
            )
            return

        if handler.command == "GET" and path_only == "/k8s/workload/logs":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Bounded workload logs retrieved.",
                    "data": {
                        "namespace": "octobot",
                        "deployment": "octobot",
                        "items": [],
                        "truncated": False,
                    },
                },
            )
            return

        if handler.command == "GET" and path_only == "/aarnn/runtime/resources":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "AARNN runtime resource counters retrieved.",
                    "data": {
                        "process_rss_bytes": 4096,
                        "memory_current_bytes": 8192,
                        "memory_limit_bytes": 16384,
                    },
                },
            )
            return

        if handler.command == "GET" and path_only == "/k8s/deployment/status":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Continuum Deployment status retrieved.",
                    "data": {"cluster_id": "rk1", "namespace": "octobot", "name": "octobot", "rollout_complete": True},
                },
            )
            return

        if handler.command == "GET" and path_only == "/k8s/deployment/events":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Bounded Deployment Pod Events retrieved.",
                    "data": {"cluster_id": "rk1", "namespace": "octobot", "deployment": "octobot", "events": []},
                },
            )
            return

        if handler.command == "GET" and path_only == "/github/actions/workflow":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Configured GitHub Actions workflow retrieved.",
                    "data": {"workflow_id": "nmide-remote-task.yml", "state": "active"},
                },
            )
            return

        if handler.command == "GET" and path_only == "/devices/recovery-history":
            self._send_json(handler, 200, {"success": True, "data": {"schema_version": 1, "truncated": False, "entries": []}})
            return

        if handler.command == "GET" and path_only == "/devices/home-assistant/reconciliation":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Home Assistant device mappings reconciled against the verified inventory.",
                    "data": {
                        "inventory_revision": "test-revision",
                        "summary": {"matched": 2, "missing": 1, "not_configured": 0, "ambiguous": 0},
                    },
                },
            )
            return

        if handler.command == "POST" and path_only == "/k8s/deployment/restart":
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Deployment rollout restart requested.",
                    "data": {"request_id": payload.get("request_id"), "already_applied": False},
                },
            )
            return

        if handler.command == "POST" and path_only == "/k8s/refiner/scale":
            self._send_json(
                handler,
                400,
                {"success": False, "message": "The limit for Refiner replicas is 1 (example).", "data": {}},
            )
            return

        if handler.command == "POST" and path_only == "/k8s/deployment/image-rollout":
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Deployment image rollout accepted; poll Continuum status for readiness.",
                    "data": {"request_id": payload.get("request_id"), "image": payload.get("image"), "changed": True},
                },
            )
            return

        if handler.command == "POST" and path_only == "/k8s/aarnn/fpv-storage":
            self._send_json(handler, 200, {"success": True, "message": "FPV storage accepted.",
                "data": {"job_root": "/var/lib/aarnn/fpv-jobs", "changed": True}})
            return

        if handler.command == "POST" and path_only == "/k8s/octobot/configuration":
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Continuum OctoBot configuration accepted.",
                    "data": {
                        "request_id": payload.get("request_id"),
                        "expected_request_id": payload.get("expected_request_id"),
                        "live_execution": payload.get("live_execution"),
                        "service_integrations_enabled": payload.get("service_integrations_enabled"),
                        "changed": True,
                    },
                },
            )
            return

        if handler.command == "POST" and path_only == "/providers/compute/instances/action":
            self._send_json(
                handler,
                202,
                {
                    "success": True,
                    "message": "Provider operation accepted.",
                    "data": {
                        "job_id": "a" * 32,
                        "status": "queued",
                        "status_url": "/providers/compute/jobs/" + "a" * 32,
                    },
                },
            )
            return

        provider_job_match = re.match(r"^/providers/compute/jobs/([0-9a-f]{32})$", path_only)
        if handler.command == "GET" and provider_job_match:
            job_id = provider_job_match.group(1)
            poll_number = sum(
                1
                for record in self.records()
                if record.method == "GET" and record.path == f"/providers/compute/jobs/{job_id}"
            )
            if poll_number == 1:
                job = {"job_id": job_id, "status": "queued"}
            else:
                job = {
                    "job_id": job_id,
                    "status": "succeeded",
                    "result": {
                        "success": True,
                        "http_status": 200,
                        "message": "Provider operation completed.",
                        "data": {"provider_state_verified": True},
                    },
                }
            self._send_json(
                handler,
                200,
                {"success": True, "message": "Provider job status retrieved.", "data": job},
            )
            return

        if handler.command == "POST" and path_only == "/vcluster/create":
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {"success": True, "message": "VCluster created.", "data": payload},
            )
            return

        if handler.command == "GET" and path_only == "/v1/status/orchestration":
            self._send_json(
                handler,
                200,
                {"route": "gail_status", "path": handler.path},
            )
            return

        if handler.command == "GET" and path_only == "/gail/status/api-issues":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Gail API issues retrieved.",
                    "data": {"route": "gail_api_issues_proxy", "path": handler.path},
                },
            )
            return

        if handler.command == "GET" and path_only == "/gail/status/training":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Gail trainer status retrieved.",
                    "data": {
                        "gail_path": "/v1/status/training",
                        "upstream_status": 200,
                        "payload": {"jobs": [], "results": []},
                    },
                },
            )
            return

        if handler.command == "GET" and path_only == "/v1/status/api-issues":
            self._send_json(
                handler,
                200,
                {"route": "gail_api_issues_direct", "path": handler.path},
            )
            return

        if handler.command == "POST" and path_only == "/v1/llm/complete":
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {"route": "gail_complete", "payload": payload},
            )
            return

        if handler.command == "POST" and path_only == "/v1/llm/transcribe":
            self._send_json(
                handler,
                200,
                {"route": "gail_transcribe", "path": handler.path},
            )
            return

        if handler.command == "PATCH" and path_only == "/v1/testing/raw":
            self._send_json(
                handler,
                200,
                {"route": "gail_raw", "path": handler.path, "body_length": len(body)},
            )
            return

        if handler.command == "GET" and gail_trading_get_match:
            route_prefix = gail_trading_get_match.group(1)
            if route_prefix == "gail/trading":
                self._send_json(
                    handler,
                    200,
                    {
                        "success": True,
                        "message": "Gail trading request completed.",
                        "data": {"route": "gail_trading_proxy_get", "path": handler.path},
                    },
                )
            else:
                self._send_json(
                    handler,
                    200,
                    {"route": "gail_trading_direct_get", "path": handler.path},
                )
            return

        if handler.command == "POST" and gail_trading_post_match:
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            route_prefix = gail_trading_post_match.group(1)
            if route_prefix == "gail/trading":
                self._send_json(
                    handler,
                    200,
                    {
                        "success": True,
                        "message": "Gail trading request completed.",
                        "data": {"route": "gail_trading_proxy_post", "path": handler.path, "payload": payload},
                    },
                )
            else:
                self._send_json(
                    handler,
                    200,
                    {"route": "gail_trading_direct_post", "path": handler.path, "payload": payload},
                )
            return

        if handler.command == "GET" and analysis_match:
            self._send_json(
                handler,
                200,
                {
                    "route": "tracey_analysis",
                    "agent_id": analysis_match.group(1),
                    "path": handler.path,
                },
            )
            return

        if handler.command == "GET" and server_match:
            self._send_json(
                handler,
                200,
                {
                    "route": "tracey_server",
                    "agent_id": server_match.group(1),
                    "path": handler.path,
                },
            )
            return

        if handler.command == "GET" and gpu_match:
            self._send_json(
                handler,
                200,
                {
                    "route": "tracey_gpu",
                    "agent_id": gpu_match.group(1),
                    "gpu_id": gpu_match.group(2),
                    "path": handler.path,
                },
            )
            return

        if handler.command == "POST" and control_match:
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {
                    "route": "tracey_control",
                    "agent_id": control_match.group(1),
                    "payload": payload,
                },
            )
            return

        if handler.command == "POST" and path_only == "/tracey/agents/heartbeat":
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(handler, 200, {"route": "tracey_heartbeat", "payload": payload})
            return

        if handler.command == "GET" and deepdive_match:
            agent_id = deepdive_match.group(1)
            if agent_id == "broken":
                self._send_text(handler, 200, "not-json-response")
                return
            self._send_json(handler, 200, {"route": "tracey_deepdive", "agent_id": agent_id})
            return

        if handler.command == "GET" and path_only == "/proxmox/resources":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Proxmox resources retrieved.",
                    "data": {"total_gpus": 24, "available_gpus": 10, "cluster_nodes": 4},
                },
            )
            return

        if handler.command == "GET" and path_only == "/proxmox/clusters":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Proxmox clusters listed.",
                    "data": [
                        {
                            "name": "edge-pve",
                            "status": "running",
                            "endpoint": "https://pve.example.internal:8006",
                            "provider": "proxmox",
                        }
                    ],
                },
            )
            return

        proxmox_details_match = re.match(r"^/proxmox/details/([^/]+)$", path_only)
        if handler.command == "GET" and proxmox_details_match:
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Proxmox cluster details retrieved.",
                    "data": {
                        "name": proxmox_details_match.group(1),
                        "status": "running",
                        "endpoint": "https://pve.example.internal:8006",
                        "provider": "proxmox",
                    },
                },
            )
            return

        if handler.command == "POST" and path_only == "/proxmox/clusters/request":
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "Proxmox cluster request submitted.",
                    "data": {
                        "cluster": {
                            "name": payload.get("name", "unknown"),
                            "status": "creating",
                            "provider": payload.get("provider", "proxmox"),
                        }
                    },
                },
            )
            return

        if handler.command == "GET" and path_only == "/aarnn/endpoints":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "AARNN endpoints discovered.",
                    "data": {
                        "runtime": {"found": True, "api_base_url": "http://10.0.0.10:8080"},
                        "control": {"found": True, "api_base_url": "http://10.0.0.11:8080"},
                        "orchestrator": {"found": True, "grpc_url": "http://10.0.0.12:50051"},
                    },
                },
            )
            return

        if handler.command == "GET" and path_only == "/aarnn/inventory":
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "AARNN inventory generated.",
                    "data": {
                        "summary": {
                            "cluster_count": 1,
                            "orchestrator_count": 1,
                            "node_count": 2,
                            "network_count": 1,
                        },
                        "clusters": [{"cluster_id": "aarnn-cluster-edge-1-50051"}],
                        "orchestrators": [{"orchestrator_id": "aarnn-orchestrator-edge-1-50051"}],
                        "nodes": [{"node_id": "node-1"}, {"node_id": "node-2"}],
                        "networks": [{"network_id": "tenant-aarnn"}],
                    },
                },
            )
            return

        aarnn_proxy_match = re.match(r"^/aarnn/proxy/([^/]+)$", path_only)
        if handler.command == "POST" and aarnn_proxy_match:
            try:
                payload = json.loads(body) if body else {}
            except json.JSONDecodeError:
                self._send_json(handler, 400, {"message": "invalid json payload"})
                return
            self._send_json(
                handler,
                200,
                {
                    "success": True,
                    "message": "AARNN proxy request completed.",
                    "data": {
                        "plane": aarnn_proxy_match.group(1),
                        "payload": payload,
                    },
                },
            )
            return

        self._send_json(handler, 404, {"message": "not found"})


def write_connection_config(home_dir: pathlib.Path, endpoint: str) -> None:
    config_dir = home_dir / ".nmc"
    config_dir.mkdir(parents=True, exist_ok=True)
    config_path = config_dir / "config.json"
    config_path.write_text(
        json.dumps(
            {
                "connections": [
                    {
                        "name": "integration",
                        "endpoint": endpoint,
                        "isActive": True,
                        "token": "",
                    }
                ],
                "default_connection": "integration",
            },
            indent=2,
        ),
        encoding="utf-8",
    )


def write_gail_config(home_dir: pathlib.Path, base_url: str, api_token: str) -> None:
    config_path = home_dir / ".nmc" / "config.json"
    payload = json.loads(config_path.read_text(encoding="utf-8"))
    payload["gail"] = {
        "base_url": base_url,
        "api_token": api_token,
    }
    config_path.write_text(json.dumps(payload, indent=2), encoding="utf-8")


def run_nmc(
    args: List[str],
    home_dir: pathlib.Path,
    *,
    extra_env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env["HOME"] = str(home_dir)
    for key in AUTH_ENV_KEYS:
        env.pop(key, None)
    for key in GAIL_ENV_KEYS:
        env.pop(key, None)
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [str(NMC_BIN), *args],
        cwd=REPO_ROOT,
        env=env,
        text=True,
        capture_output=True,
        timeout=20,
        check=False,
    )


def assert_true(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def assert_success(result: subprocess.CompletedProcess[str], label: str) -> None:
    assert_true(
        result.returncode == 0,
        f"{label} failed (exit={result.returncode})\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}",
    )


def assert_failure(result: subprocess.CompletedProcess[str], label: str) -> None:
    assert_true(
        result.returncode != 0,
        f"{label} unexpectedly succeeded\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}",
    )


def test_platform_catalogue_compatibility(server: MockServer, home_dir: pathlib.Path) -> None:
    """A missing native route permits metadata fallback; auth failures do not."""
    try:
        for status in (200, 404, 401, 403):
            server.product_catalog_status = status
            server.clear_records()
            result = run_nmc(["--output", "json", "platform", "products"], home_dir)
            if status in (200, 404):
                assert_success(result, f"product catalogue HTTP {status}")
                assert_true(json.loads(result.stdout)["data"]["data"]["products"][0]["id"] == "cora",
                            "product metadata must survive native and legacy response formats")
            else:
                assert_failure(result, f"product catalogue HTTP {status}")
            expected_paths = ["/platform/products"]
            if status == 404:
                expected_paths.append("/services/health/monitoring/public/products.json")
            records = server.records()
            assert_true([record.path for record in records] == expected_paths,
                        "only HTTP 404 may fall back to the existing metadata asset")
            assert_true(all(record.method == "GET" for record in records),
                        "product catalogue command must remain read-only")

        server.product_catalog_status = 404
        for payload in ({"schema_version": 2, "products": []}, {"schema_version": 1, "products": "invalid"}):
            server.legacy_product_catalog = payload
            result = run_nmc(["--output", "json", "platform", "products"], home_dir)
            assert_failure(result, "unsupported legacy product catalogue")
    finally:
        server.product_catalog_status = 200
        server.legacy_product_catalog = {"schema_version": 1, "products": [{"id": "cora"}]}


def test_root_help_handles_long_command_names(home_dir: pathlib.Path) -> None:
    result = run_nmc(["--help"], home_dir)
    assert_success(result, "root help")
    assert_true(
        "github-actions" in result.stdout and "vcluster" in result.stdout,
        f"root help must list long and short commands without aborting, got stdout:\n{result.stdout}",
    )


def test_github_actions_workflow_command_accepts_operation_and_uses_continuum(
    server: MockServer,
    home_dir: pathlib.Path,
) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "--output", "json",
            "github-actions", "workflow",
            "--workflow-id", "nmide-remote-task.yml",
        ],
        home_dir,
    )
    assert_success(result, "GitHub Actions workflow status")
    output = json.loads(result.stdout)
    assert_true(output.get("success") is True, "workflow status must emit a successful JSON envelope")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET", "workflow status must use one read-only request")
    assert_true(
        records[0].path == "/github/actions/workflow?workflow_id=nmide-remote-task.yml",
        f"workflow status query was not serialised as expected: {records[0].path}",
    )


def test_analytics_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "analytics",
            "--window-seconds",
            "7200",
            "--bucket-seconds",
            "120",
            "--log-limit",
            "5",
        ],
        home_dir,
    )
    assert_success(result, "tracey analytics")

    records = server.records()
    assert_true(len(records) == 1, f"tracey analytics expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey analytics expected GET, got {req.method}")
    assert_true(
        req.path == "/tracey/analytics?window_seconds=7200&bucket_seconds=120&log_limit=5",
        f"tracey analytics wrong path: {req.path}",
    )


def test_k8s_recovery_status_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "k8s", "recovery-status",
            "--cluster-id", "rk1",
            "--namespace", "gail",
            "--deployment", "gail",
        ],
        home_dir,
    )
    assert_success(result, "k8s deployment recovery status")
    records = server.records()
    assert_true(len(records) == 1, f"recovery status expected one request, got {len(records)}")
    assert_true(records[0].method == "GET", "recovery status must use a read-only GET")
    assert_true(
        records[0].path == "/k8s/deployment/recovery-status?cluster_id=rk1&namespace=gail&deployment=gail",
        f"recovery status query was not serialised as expected: {records[0].path}",
    )


def test_k8s_recovery_status_json_output(server: MockServer, home_dir: pathlib.Path) -> None:
    for output_format in ("json", "json-line"):
        server.clear_records()
        result = run_nmc(
            [
                "--output", output_format,
                "k8s", "recovery-status",
                "--cluster-id", "rk1",
                "--namespace", "gail",
                "--deployment", "gail",
            ],
            home_dir,
        )
        assert_success(result, f"{output_format} k8s deployment recovery status")
        try:
            output = json.loads(result.stdout)
        except json.JSONDecodeError as exc:
            raise AssertionError(
                f"--output {output_format} must emit valid JSON without stdout diagnostics: {exc}: {result.stdout!r}"
            ) from exc
        assert_true(output.get("format") == "json", "JSON output must identify its selected format")
        assert_true(output.get("success") is True, "JSON output must preserve response success")
        assert_true(isinstance(output.get("data"), dict), "JSON output must keep API data as a JSON object")
        assert_true(
            output["data"].get("data", {}).get("cluster_id") == "rk1",
            "JSON output must preserve the nested API response without encoding it as a string",
        )
        records = server.records()
        assert_true(len(records) == 1 and records[0].method == "GET", "JSON recovery status must remain read-only")


def test_k8s_workload_logs_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "--output", "json",
            "k8s", "logs",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--since-seconds", "1200",
            "--tail-lines", "1000",
            "--previous",
        ],
        home_dir,
    )
    assert_success(result, "bounded k8s workload logs")
    try:
        output = json.loads(result.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError(f"k8s logs JSON output must be valid: {exc}: {result.stdout!r}") from exc
    assert_true(output.get("success") is True, "k8s logs JSON output must preserve response success")
    records = server.records()
    assert_true(len(records) == 1, f"k8s logs expected one request, got {len(records)}")
    assert_true(records[0].method == "GET", "k8s logs must use a read-only GET")
    assert_true(
        records[0].path == "/k8s/workload/logs?namespace=octobot&deployment=octobot&since_seconds=1200&tail_lines=1000&previous=true",
        f"k8s logs query was not serialised as expected: {records[0].path}",
    )

    server.clear_records()
    result = run_nmc(
        [
            "--output", "json",
            "k8s", "logs",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--since-seconds", "1200",
            "--tail-lines", "1000",
            "--previous",
            "--container", "bootstrap-gail-authority",
            "--init-container",
        ],
        home_dir,
    )
    assert_success(result, "bounded init-container workload logs")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET", "init-container logs must use one read-only request")
    assert_true(
        records[0].path == "/k8s/workload/logs?namespace=octobot&deployment=octobot&since_seconds=1200&tail_lines=1000&previous=true&container=bootstrap-gail-authority&init_container=true",
        f"init-container log selection was not serialised as expected: {records[0].path}",
    )


def test_k8s_workload_logs_rejects_out_of_bounds_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "k8s", "logs",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--since-seconds", "86401",
        ],
        home_dir,
    )
    assert_failure(result, "out-of-bounds k8s workload logs")
    assert_true(len(server.records()) == 0, "out-of-bounds k8s logs must fail before network access")

    result = run_nmc(
        [
            "k8s", "logs",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--init-container",
        ],
        home_dir,
    )
    assert_failure(result, "init-container logs without a selected container")
    assert_true(len(server.records()) == 0, "incomplete init-container selection must fail before network access")


def test_k8s_deployment_status_uses_continuum_read_route(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "--output", "json",
            "k8s", "deployment-status",
            "--cluster-id", "rk1",
            "--namespace", "octobot",
            "--deployment", "octobot",
        ],
        home_dir,
    )
    assert_success(result, "k8s Deployment status")
    output = json.loads(result.stdout)
    assert_true(output.get("success") is True, "Deployment status must emit a successful JSON envelope")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET", "Deployment status must use one read-only request")
    assert_true(
        records[0].path == "/k8s/deployment/status?cluster_id=rk1&namespace=octobot&deployment=octobot",
        f"Deployment status query was not serialised as expected: {records[0].path}",
    )


def test_k8s_deployment_events_use_bounded_continuum_read_route(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "--output", "json",
            "k8s", "deployment-events",
            "--cluster-id", "rk1",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--max-events", "50",
        ],
        home_dir,
    )
    assert_success(result, "bounded k8s Deployment Events")
    output = json.loads(result.stdout)
    assert_true(output.get("success") is True, "Deployment Events must emit a successful JSON envelope")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET", "Deployment Events must use one read-only request")
    assert_true(
        records[0].path == "/k8s/deployment/events?cluster_id=rk1&namespace=octobot&deployment=octobot&max_events=50",
        f"Deployment Events query was not serialised as expected: {records[0].path}",
    )


def test_k8s_deployment_events_reject_out_of_bounds_before_network(
    server: MockServer,
    home_dir: pathlib.Path,
) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "k8s", "deployment-events",
            "--cluster-id", "rk1",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--max-events", "101",
        ],
        home_dir,
    )
    assert_failure(result, "out-of-bounds Deployment Events")
    assert_true(len(server.records()) == 0, "out-of-bounds Deployment Events must fail before network access")

    result = run_nmc(
        [
            "k8s", "deployment-events",
            "--cluster-id", "rk1",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--max-events", "5events",
        ],
        home_dir,
    )
    assert_failure(result, "non-integer Deployment Events limit")
    assert_true(len(server.records()) == 0, "invalid Deployment Events limits must fail before network access")


def test_k8s_statefulset_status_uses_continuum_read_route(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "--output", "json",
            "k8s", "statefulset-status",
            "--cluster-id", "rk1",
            "--namespace", "postgres",
            "--statefulset", "postgres",
        ],
        home_dir,
    )
    assert_success(result, "k8s StatefulSet status")
    output = json.loads(result.stdout)
    assert_true(output.get("success") is True, "StatefulSet status must emit a successful JSON envelope")
    assert_true(output.get("data", {}).get("kind") == "StatefulSet", "the response must identify its Kubernetes resource kind")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET", "StatefulSet status must use one read-only request")
    assert_true(
        records[0].path == "/k8s/statefulset/status?cluster_id=rk1&namespace=postgres&statefulset=postgres",
        f"StatefulSet status query was not serialised as expected: {records[0].path}",
    )


def test_k8s_image_rollout_uses_exact_digest_and_compare_and_swap_request(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    image = "ghcr.io/neuralmimicry/octobot@sha256:" + "a" * 64
    result = run_nmc(
        [
            "--output", "json",
            "k8s", "rollout-image",
            "--cluster-id", "rk1",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--container", "octobot",
            "--image", image,
            "--expected-image", "ghcr.io/neuralmimicry/octobot:previous",
            "--request-id", "octobot-image-rollout-0001",
            "--change-id", "OCTOBOT-ROLLOUT-0001",
        ],
        home_dir,
    )
    assert_success(result, "k8s image rollout")
    output = json.loads(result.stdout)
    assert_true(output.get("success") is True, "image rollout must emit a successful JSON envelope")
    records = server.records()
    assert_true(len(records) == 1, f"image rollout expected one request, got {len(records)}")
    assert_true(records[0].method == "POST" and records[0].path == "/k8s/deployment/image-rollout",
                "image rollout must submit one Continuum control request")
    assert_true(
        json.loads(records[0].body) == {
            "cluster_id": "rk1", "namespace": "octobot", "deployment": "octobot", "container": "octobot",
            "image": image, "expected_image": "ghcr.io/neuralmimicry/octobot:previous",
            "request_id": "octobot-image-rollout-0001", "change_id": "OCTOBOT-ROLLOUT-0001",
        },
        "image rollout must preserve the complete, scoped compare-and-swap intent",
    )


def test_refiner_scale_shows_the_reason_of_the_server(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["refiner", "scale", "--replicas", "2", "--server"], home_dir)
    assert_failure(result, "refiner scale above the limit")
    assert_true(
        "The limit for Refiner replicas is 1 (example)." in result.stdout + result.stderr,
        f"the client must show the server's reason\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}",
    )
    records = server.records()
    assert_true(
        [(r.method, r.path, json.loads(r.body)) for r in records]
        == [("POST", "/k8s/refiner/scale", {"namespace": "refiner", "deployment": "refiner", "replicas": 2})],
        f"refiner scale sent something else: {records}",
    )


def test_k8s_configure_aarnn_fpv_uses_only_the_typed_storage_operation(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    image = "ghcr.io/neuralmimicry/aarnn_rust@sha256:" + "a" * 64
    args = ["--output", "json", "k8s", "configure-aarnn-fpv", "--cluster-id", "rk1",
        "--deployment", "aarnn-web-ui", "--expected-image", "ghcr.io/neuralmimicry/aarnn_rust:previous",
        "--image", image,
        "--request-id", "fpv-storage-request-0001", "--change-id", "FPV-STORAGE-0001"]
    assert_success(run_nmc(args, home_dir), "Typed FPV storage repair")
    records = server.records()
    assert_true(len(records) == 1 and records[0].path == "/k8s/aarnn/fpv-storage", "Repair must use the fixed Continuum route")
    assert_true(json.loads(records[0].body) == {"cluster_id": "rk1", "deployment": "aarnn-web-ui",
        "expected_image": "ghcr.io/neuralmimicry/aarnn_rust:previous", "image": image, "request_id": "fpv-storage-request-0001",
        "change_id": "FPV-STORAGE-0001"}, "Caller cannot supply an arbitrary storage path")
    server.clear_records()
    args[args.index("aarnn-web-ui")] = "unrelated-workload"
    assert_failure(run_nmc(args, home_dir), "Unrelated FPV deployment")
    assert_true(not server.records(), "Invalid workload must fail before network access")


def test_k8s_configure_octobot_serializes_explicit_policy(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "--output", "json",
            "k8s", "configure-octobot",
            "--cluster-id", "rk1",
            "--request-id", "octobot-config-20261010-01",
            "--expected-request-id", "",
            "--change-id", "octobot-live-true-services-false",
            "--live-execution", "true",
            "--service-integrations-enabled", "false",
        ],
        home_dir,
    )
    assert_success(result, "Continuum OctoBot configuration")
    output = json.loads(result.stdout)
    assert_true(output.get("success") is True, "OctoBot configuration must emit a successful JSON envelope")
    records = server.records()
    assert_true(len(records) == 1, f"OctoBot configuration expected one request, got {len(records)}")
    assert_true(records[0].method == "POST" and records[0].path == "/k8s/octobot/configuration",
                "OctoBot configuration must use the Continuum route")
    assert_true(
        json.loads(records[0].body) == {
            "cluster_id": "rk1",
            "namespace": "octobot",
            "deployment": "octobot",
            "request_id": "octobot-config-20261010-01",
            "expected_request_id": "",
            "change_id": "octobot-live-true-services-false",
            "live_execution": True,
            "service_integrations_enabled": False,
        },
        "OctoBot configuration must preserve the complete typed policy intent",
    )


def test_k8s_configure_octobot_rejects_implicit_or_invalid_policy_before_network(
    server: MockServer,
    home_dir: pathlib.Path,
) -> None:
    server.clear_records()
    base_args = [
        "k8s", "configure-octobot",
        "--cluster-id", "rk1",
        "--request-id", "octobot-config-20261010-01",
        "--expected-request-id", "",
        "--change-id", "octobot-live-true-services-false",
        "--live-execution", "yes",
        "--service-integrations-enabled", "false",
    ]
    result = run_nmc(base_args, home_dir)
    assert_failure(result, "invalid OctoBot live-execution boolean")
    assert_true(len(server.records()) == 0,
                "invalid OctoBot configuration must fail before contacting Continuum")


def test_k8s_image_rollout_rejects_mutable_tag_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "k8s", "rollout-image",
            "--cluster-id", "rk1",
            "--namespace", "octobot",
            "--deployment", "octobot",
            "--container", "octobot",
            "--image", "ghcr.io/neuralmimicry/octobot:latest",
            "--expected-image", "ghcr.io/neuralmimicry/octobot:previous",
            "--request-id", "octobot-image-rollout-0001",
            "--change-id", "OCTOBOT-ROLLOUT-0001",
        ],
        home_dir,
    )
    assert_failure(result, "mutable-tag image rollout")
    assert_true(len(server.records()) == 0, "mutable image tags must fail before contacting Continuum")


def test_recovery_history_command_is_read_only(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["--output", "json", "device", "recovery-history"], home_dir)
    assert_success(result, "Warm-restart recovery history")
    output = json.loads(result.stdout)
    assert_true(output["data"]["data"]["schema_version"] == 1, "CLI must preserve the typed recovery history")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET" and records[0].path == "/devices/recovery-history",
                "Restart history must issue one bounded read and no mutation")


def test_home_assistant_reconciliation_command_is_read_only(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["--output", "json", "device", "home-assistant-reconcile"], home_dir)
    assert_success(result, "Home Assistant device reconciliation")
    try:
        output = json.loads(result.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError(f"Home Assistant reconciliation must emit valid JSON: {exc}: {result.stdout!r}") from exc
    assert_true(output.get("success") is True, "CLI JSON must retain successful reconciliation status")
    assert_true(output.get("data", {}).get("data", {}).get("inventory_revision") == "test-revision",
                "CLI JSON must preserve the typed reconciliation payload")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET",
                "Home Assistant inventory reconciliation must use one read-only request")
    assert_true(records[0].path == "/devices/home-assistant/reconciliation",
                f"Home Assistant reconciliation used the wrong endpoint: {records[0].path}")


def test_k8s_restart_preflights_and_uses_idempotency_key(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "k8s", "restart-deployment",
            "--cluster-id", "rk1",
            "--namespace", "gail",
            "--deployment", "gail",
            "--request-id", "incident-20261007-01",
        ],
        home_dir,
    )
    assert_success(result, "k8s Deployment restart")
    records = server.records()
    assert_true(len(records) == 2, f"restart must preflight once and submit once, got {len(records)} requests")
    assert_true(records[0].method == "GET" and records[0].path.startswith("/k8s/deployment/recovery-status?"),
                "restart must first retrieve live recovery eligibility")
    assert_true(records[1].method == "POST" and records[1].path == "/k8s/deployment/restart",
                "eligible restart must submit one guarded action")
    payload = json.loads(records[1].body)
    assert_true(
        payload == {
            "cluster_id": "rk1",
            "namespace": "gail",
            "deployment": "gail",
            "request_id": "incident-20261007-01",
        },
        f"restart request should preserve the explicit idempotency scope: {payload}",
    )


def test_k8s_restart_rejects_invalid_id_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "k8s", "restart-deployment",
            "--cluster-id", "rk1",
            "--namespace", "gail",
            "--deployment", "gail",
            "--request-id", "bad",
        ],
        home_dir,
    )
    assert_failure(result, "k8s Deployment restart with invalid id")
    assert_true(len(server.records()) == 0, "invalid recovery request IDs must fail before network activity")


def test_vcluster_create_serializes_advanced_config_file(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    advanced_config = {
        "placement": {"nodeSelector": {"neuralmimicry.ai/env": "uat"}},
        "ha": {"enabled": True, "replicas": 3},
        "monitoring": {"enabled": True},
    }
    config_path = home_dir / "vcluster-config.json"
    config_path.write_text(json.dumps(advanced_config), encoding="utf-8")

    result = run_nmc(
        [
            "vcluster", "create", "evelyn-uat",
            "--namespace", "vcluster-evelyn-uat",
            "--config-file", str(config_path),
        ],
        home_dir,
    )
    assert_success(result, "vcluster create with advanced config")
    records = server.records()
    assert_true(len(records) == 1, f"vcluster create expected one request, got {len(records)}")
    request = records[0]
    assert_true(request.method == "POST" and request.path == "/vcluster/create",
                "vcluster create must use the create route")
    assert_true(request.content_type == "application/json", "vcluster create must send JSON")
    assert_true(
        json.loads(request.body)
        == {
            "name": "evelyn-uat",
            "namespace": "vcluster-evelyn-uat",
            "config": advanced_config,
        },
        f"vcluster advanced configuration was not preserved: {request.body}",
    )


def test_vcluster_create_rejects_invalid_config_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    config_path = home_dir / "invalid-vcluster-config.json"
    for content, expected_error in (
        ('{"private_value":"DO_NOT_ECHO', "valid JSON"),
        ("[]", "JSON object"),
    ):
        server.clear_records()
        config_path.write_text(content, encoding="utf-8")
        result = run_nmc(
            ["vcluster", "create", "invalid-vcluster", "--config-file", str(config_path)],
            home_dir,
        )
        assert_failure(result, "vcluster create with invalid config")
        assert_true(expected_error in result.stderr, f"expected safe config error, got: {result.stderr}")
        assert_true("DO_NOT_ECHO" not in result.stderr, "config parsing must not echo file contents")
        assert_true(len(server.records()) == 0, "invalid vcluster config must fail before network activity")

    server.clear_records()
    missing_path = home_dir / "missing-vcluster-config.json"
    result = run_nmc(
        ["vcluster", "create", "missing-config-vcluster", "--config-file", str(missing_path)],
        home_dir,
    )
    assert_failure(result, "vcluster create with missing config")
    assert_true("readable regular file" in result.stderr, f"expected missing-file error, got: {result.stderr}")
    assert_true(len(server.records()) == 0, "missing config must fail before network activity")

    server.clear_records()
    config_path.write_text(" " * (1024 * 1024 + 1), encoding="utf-8")
    result = run_nmc(
        ["vcluster", "create", "oversized-vcluster", "--config-file", str(config_path)],
        home_dir,
    )
    assert_failure(result, "vcluster create with oversized config")
    assert_true("must not exceed 1 MiB" in result.stderr, f"expected bounded-file error, got: {result.stderr}")
    assert_true(len(server.records()) == 0, "oversized config must fail before network activity")


def test_agent_analysis_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "analysis",
            "agent-1",
            "--window-seconds",
            "60",
            "--bucket-seconds",
            "30",
            "--log-limit",
            "9",
        ],
        home_dir,
    )
    assert_success(result, "tracey analysis")

    records = server.records()
    assert_true(len(records) == 1, f"tracey analysis expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey analysis expected GET, got {req.method}")
    assert_true(
        req.path == "/tracey/agents/agent-1/analysis?window_seconds=60&bucket_seconds=30&log_limit=9",
        f"tracey analysis wrong path: {req.path}",
    )


def test_adaptive_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["tracey", "adaptive"], home_dir)
    assert_success(result, "tracey adaptive")

    records = server.records()
    assert_true(len(records) == 1, f"tracey adaptive expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey adaptive expected GET, got {req.method}")
    assert_true(req.path == "/tracey/adaptive", f"tracey adaptive wrong path: {req.path}")


def test_adaptive_policy_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["tracey", "adaptive", "--policy", "risk"], home_dir)
    assert_success(result, "tracey adaptive --policy risk")

    records = server.records()
    assert_true(len(records) == 1, f"tracey adaptive --policy risk expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey adaptive --policy risk expected GET, got {req.method}")
    assert_true(
        req.path == "/tracey/adaptive?policy=risk",
        f"tracey adaptive --policy risk wrong path: {req.path}",
    )


def test_fleet_simulation_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "fleet",
            "--sim-nodes",
            "24",
            "--sim-gpus",
            "192",
            "--sim-cores",
            "384",
            "--sim-strategy",
            "collective",
        ],
        home_dir,
    )
    assert_success(result, "tracey fleet simulation")

    records = server.records()
    assert_true(len(records) == 1, f"tracey fleet simulation expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey fleet simulation expected GET, got {req.method}")
    assert_true(
        req.path == "/tracey/fleet?simulation_nodes=24&simulation_gpus=192&simulation_cores=384&simulation_strategy=collective",
        f"tracey fleet simulation wrong path: {req.path}",
    )


def test_rack_simulation_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "rack",
            "R09",
            "--sim-nodes",
            "8",
            "--sim-gpus",
            "64",
            "--sim-cores",
            "128",
            "--sim-strategy",
            "throughput",
        ],
        home_dir,
    )
    assert_success(result, "tracey rack simulation")

    records = server.records()
    assert_true(len(records) == 1, f"tracey rack simulation expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey rack simulation expected GET, got {req.method}")
    assert_true(
        req.path == "/tracey/racks/R09?simulation_nodes=8&simulation_gpus=64&simulation_cores=128&simulation_strategy=throughput",
        f"tracey rack simulation wrong path: {req.path}",
    )


def test_server_simulation_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "server",
            "agent-1",
            "--sim-nodes",
            "4",
            "--sim-gpus",
            "16",
            "--sim-cores",
            "64",
            "--sim-strategy",
            "balanced",
        ],
        home_dir,
    )
    assert_success(result, "tracey server simulation")

    records = server.records()
    assert_true(len(records) == 1, f"tracey server simulation expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey server simulation expected GET, got {req.method}")
    assert_true(
        req.path == "/tracey/agents/agent-1/server?simulation_nodes=4&simulation_gpus=16&simulation_cores=64&simulation_strategy=balanced",
        f"tracey server simulation wrong path: {req.path}",
    )


def test_gpu_simulation_query_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "gpu",
            "agent-1",
            "nvidia:0",
            "--sim-nodes",
            "2",
            "--sim-gpus",
            "32",
            "--sim-cores",
            "96",
            "--sim-strategy",
            "collective",
        ],
        home_dir,
    )
    assert_success(result, "tracey gpu simulation")

    records = server.records()
    assert_true(len(records) == 1, f"tracey gpu simulation expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"tracey gpu simulation expected GET, got {req.method}")
    assert_true(
        req.path == "/tracey/agents/agent-1/gpus/nvidia:0/telemetry?simulation_nodes=2&simulation_gpus=32&simulation_cores=96&simulation_strategy=collective",
        f"tracey gpu simulation wrong path: {req.path}",
    )


def test_control_payload_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "control",
            "agent-2",
            "--action",
            "clear_quarantine",
            "--reason",
            "maintenance",
        ],
        home_dir,
    )
    assert_success(result, "tracey control")

    records = server.records()
    assert_true(len(records) == 1, f"tracey control expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"tracey control expected POST, got {req.method}")
    assert_true(req.path == "/tracey/agents/agent-2/control", f"tracey control wrong path: {req.path}")
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("action") == "clear_quarantine", "tracey control missing action field")
    assert_true(payload.get("reason") == "maintenance", "tracey control missing reason field")


def test_heartbeat_payload_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "tracey",
            "heartbeat",
            "--agent-id",
            "edge-1",
            "--status",
            "healthy",
            "--cluster",
            "cluster-a",
            "--metrics",
            '{"gpu_util":0.92}',
            "--score",
            "7",
            "--is-coordinator",
        ],
        home_dir,
    )
    assert_success(result, "tracey heartbeat")

    records = server.records()
    assert_true(len(records) == 1, f"tracey heartbeat expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"tracey heartbeat expected POST, got {req.method}")
    assert_true(req.path == "/tracey/agents/heartbeat", f"tracey heartbeat wrong path: {req.path}")
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("agent_id") == "edge-1", "tracey heartbeat missing agent_id")
    assert_true(payload.get("status") == "healthy", "tracey heartbeat missing status")
    assert_true(payload.get("cluster") == "cluster-a", "tracey heartbeat missing cluster")
    assert_true(payload.get("score") == 7, "tracey heartbeat missing score")
    assert_true(payload.get("is_coordinator") is True, "tracey heartbeat missing coordinator flag")
    assert_true(isinstance(payload.get("metrics"), dict), "tracey heartbeat metrics should be object")


def test_invalid_json_fails_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["tracey", "control", "agent-3", "--payload", "{bad-json"],
        home_dir,
    )
    assert_failure(result, "tracey control invalid-json")
    assert_true(
        "Invalid JSON in --payload" in result.stderr,
        f"expected invalid payload parse error, got stderr:\n{result.stderr}",
    )
    assert_true(len(server.records()) == 0, "invalid payload should not perform network calls")


def test_invalid_flag_fails_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    invalid_flags = (
        ("long option", ["--window-seconds", "not-a-number"]),
        ("inline long option", ["--window-seconds=not-a-number"]),
        ("short option", ["-w", "not-a-number"]),
        ("trailing characters", ["--window-seconds", "7200seconds"]),
    )
    for label, flag_args in invalid_flags:
        server.clear_records()
        result = run_nmc(["tracey", "analytics", *flag_args], home_dir)
        assert_failure(result, f"tracey analytics invalid-window ({label})")
        assert_true(
            "--window-seconds must be an integer." in result.stderr,
            f"expected window-seconds validation error, got stderr:\n{result.stderr}",
        )
        assert_true(
            len(server.records()) == 0,
            f"invalid window flag ({label}) should not perform network calls",
        )


def test_invalid_adaptive_policy_fails_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["tracey", "adaptive", "--policy", "turbo"], home_dir)
    assert_failure(result, "tracey adaptive invalid-policy")
    assert_true(
        "--policy must be one of: balanced, throughput, risk, energy." in result.stderr,
        f"expected adaptive policy validation error, got stderr:\n{result.stderr}",
    )
    assert_true(len(server.records()) == 0, "invalid adaptive policy should not perform network calls")


def test_invalid_tracey_simulation_strategy_fails_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["tracey", "server", "agent-1", "--sim-strategy", "turbo"], home_dir)
    assert_failure(result, "tracey server invalid sim-strategy")
    assert_true(
        "--sim-strategy must be one of: balanced, throughput, collective." in result.stderr,
        f"expected simulation strategy validation error, got stderr:\n{result.stderr}",
    )
    assert_true(len(server.records()) == 0, "invalid simulation strategy should not perform network calls")


def test_malformed_upstream_response_fails_predictably(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["tracey", "deepdive", "broken"], home_dir)
    assert_failure(result, "tracey deepdive malformed-response")
    assert_true(
        "Failed to parse server response" in result.stderr,
        f"expected upstream parse error, got stderr:\n{result.stderr}",
    )
    records = server.records()
    assert_true(len(records) == 1, f"tracey deepdive expected 1 request, got {len(records)}")
    assert_true(records[0].method == "GET", f"tracey deepdive expected GET, got {records[0].method}")
    assert_true(
        records[0].path == "/tracey/agents/broken/deepdive",
        f"tracey deepdive wrong path: {records[0].path}",
    )


def test_proxmox_request_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "proxmox",
            "request",
            "edge-pve",
            "--org",
            "neuralmimicry",
            "--gpu-count",
            "4",
            "--arch",
            "amd64",
            "--region",
            "edge-1",
            "--provider",
            "proxmox",
        ],
        home_dir,
    )
    assert_success(result, "proxmox request")

    records = server.records()
    assert_true(len(records) == 1, f"proxmox request expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"proxmox request expected POST, got {req.method}")
    assert_true(req.path == "/proxmox/clusters/request", f"proxmox request wrong path: {req.path}")
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("name") == "edge-pve", "proxmox request missing name")
    assert_true(payload.get("organization") == "neuralmimicry", "proxmox request missing organization")
    assert_true(payload.get("gpu_count") == 4, "proxmox request missing gpu_count")
    assert_true(payload.get("architecture") == "amd64", "proxmox request missing architecture")
    assert_true(payload.get("region") == "edge-1", "proxmox request missing region")
    assert_true(payload.get("provider") == "proxmox", "proxmox request missing provider")


def test_proxmox_status_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["proxmox", "status", "edge-pve"], home_dir)
    assert_success(result, "proxmox status")

    records = server.records()
    assert_true(len(records) == 1, f"proxmox status expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"proxmox status expected GET, got {req.method}")
    assert_true(req.path == "/proxmox/details/edge-pve", f"proxmox status wrong path: {req.path}")


def test_proxmox_invalid_provider_fails_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "proxmox",
            "request",
            "edge-pve",
            "--org",
            "neuralmimicry",
            "--gpu-count",
            "4",
            "--arch",
            "amd64",
            "--region",
            "edge-1",
            "--provider",
            "vmware",
        ],
        home_dir,
    )
    assert_failure(result, "proxmox request invalid-provider")
    assert_true(
        "provider must be one of: proxmox, proxmox-ve, hybrid-burst." in result.stderr,
        f"expected proxmox provider validation error, got stderr:\n{result.stderr}",
    )
    assert_true(len(server.records()) == 0, "invalid proxmox provider should not perform network calls")


def test_provider_action_waits_for_job_and_job_command(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    request_id = "client-provider-restart-0001"
    job_id = "a" * 32
    result = run_nmc(
        [
            "provider",
            "compute",
            "action",
            "--provider",
            "aws",
            "--scope",
            "123456789012",
            "--region",
            "eu-west-2",
            "--instance-id",
            "i-0123456789abcdef0",
            "--action",
            "restart",
            "--request-id",
            request_id,
        ],
        home_dir,
    )
    assert_success(result, "provider action waits for its asynchronous job")
    records = server.records()
    assert_true(len(records) == 3, f"provider action should submit once and poll twice, got {len(records)} requests")
    submission = records[0]
    assert_true(submission.method == "POST" and submission.path == "/providers/compute/instances/action",
                "provider action should use the asynchronous server route")
    request_payload = json.loads(submission.body or "{}")
    assert_true(request_payload.get("request_id") == request_id,
                "provider action must transmit the stable idempotency key")
    assert_true(all(record.path == f"/providers/compute/jobs/{job_id}" for record in records[1:]),
                "provider action should poll the job returned by the server")

    server.clear_records()
    result = run_nmc(["provider", "compute", "job", "--job-id", job_id], home_dir)
    assert_success(result, "provider job command")
    records = server.records()
    assert_true(len(records) == 1 and records[0].method == "GET"
                and records[0].path == f"/providers/compute/jobs/{job_id}",
                "provider job command should retrieve the supplied job identifier")


def test_aarnn_endpoints_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["aarnn", "endpoints"], home_dir)
    assert_success(result, "aarnn endpoints")

    records = server.records()
    assert_true(len(records) == 1, f"aarnn endpoints expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"aarnn endpoints expected GET, got {req.method}")
    assert_true(req.path == "/aarnn/endpoints", f"aarnn endpoints wrong path: {req.path}")


def test_aarnn_inventory_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["aarnn", "inventory", "--cluster", "aarnn-cluster-edge-1-50051"], home_dir)
    assert_success(result, "aarnn inventory")

    records = server.records()
    assert_true(len(records) == 1, f"aarnn inventory expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"aarnn inventory expected GET, got {req.method}")
    assert_true(
        req.path == "/aarnn/inventory?cluster_id=aarnn-cluster-edge-1-50051",
        f"aarnn inventory wrong path: {req.path}",
    )


def test_aarnn_network_status_inventory_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["aarnn", "network", "status"], home_dir)
    assert_success(result, "aarnn network status")

    records = server.records()
    assert_true(len(records) == 1, f"aarnn network status expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"aarnn network status expected GET, got {req.method}")
    assert_true(req.path == "/aarnn/inventory", f"aarnn network status wrong path: {req.path}")


def test_aarnn_network_control_proxy_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["aarnn", "network", "control", "tenant-aarnn", "--action", "start"],
        home_dir,
    )
    assert_success(result, "aarnn network control")

    records = server.records()
    assert_true(len(records) == 1, f"aarnn network control expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"aarnn network control expected POST, got {req.method}")
    assert_true(req.path == "/aarnn/proxy/control", f"aarnn network control wrong path: {req.path}")
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("method") == "POST", "aarnn network control missing proxy method")
    assert_true(payload.get("path") == "/api/control_network", "aarnn network control wrong upstream path")
    upstream_json = payload.get("json", {})
    assert_true(upstream_json.get("network_id") == "tenant-aarnn", "aarnn network control missing network_id")
    assert_true(upstream_json.get("action") == "start", "aarnn network control missing action")


def test_aarnn_network_targeted_proxy_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "aarnn",
            "network",
            "snapshot",
            "tenant-aarnn",
            "--orchestrator",
            "aarnn-orchestrator-edge-1-50051",
        ],
        home_dir,
    )
    assert_success(result, "aarnn network snapshot targeted")

    records = server.records()
    assert_true(len(records) == 1, f"aarnn targeted snapshot expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"aarnn targeted snapshot expected POST, got {req.method}")
    assert_true(req.path == "/aarnn/proxy/control", f"aarnn targeted snapshot wrong path: {req.path}")
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("method") == "GET", "aarnn targeted snapshot missing proxy method")
    assert_true(payload.get("path") == "/api/snapshot?network_id=tenant-aarnn", "aarnn targeted snapshot wrong upstream path")
    assert_true(
        payload.get("orchestrator_id") == "aarnn-orchestrator-edge-1-50051",
        "aarnn targeted snapshot missing orchestrator_id",
    )


def test_aarnn_runtime_create_control_plane_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "aarnn",
            "runtime",
            "create",
            "--plane",
            "control",
            "--workspace-id",
            "ws-1",
            "--name",
            "demo",
            "--config-json",
            '{"num_sensory_neurons":4,"num_hidden_layers":1,"num_output_neurons":2}',
            "--auto-start",
        ],
        home_dir,
    )
    assert_success(result, "aarnn runtime create")

    records = server.records()
    assert_true(len(records) == 1, f"aarnn runtime create expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"aarnn runtime create expected POST, got {req.method}")
    assert_true(req.path == "/aarnn/proxy/control", f"aarnn runtime create wrong path: {req.path}")
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("method") == "POST", "aarnn runtime create missing proxy method")
    assert_true(payload.get("path") == "/api/runtime/workspaces", "aarnn runtime create wrong upstream path")
    upstream_json = payload.get("json", {})
    assert_true(upstream_json.get("workspace_id") == "ws-1", "aarnn runtime create missing workspace_id")
    assert_true(upstream_json.get("name") == "demo", "aarnn runtime create missing name")
    assert_true(upstream_json.get("auto_start") is True, "aarnn runtime create missing auto_start")
    assert_true(isinstance(upstream_json.get("config_json"), str), "aarnn runtime create config_json should be string")


def test_aarnn_runtime_resources_uses_continuum_proxy(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["aarnn", "runtime", "resources"], home_dir)
    assert_success(result, "aarnn runtime resources")

    records = server.records()
    assert_true(len(records) == 1, f"aarnn runtime resources expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"aarnn runtime resources expected GET, got {req.method}")
    assert_true(req.path == "/aarnn/runtime/resources", f"aarnn runtime resources wrong Continuum route: {req.path}")


def test_aarnn_runtime_invalid_plane_fails_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["aarnn", "runtime", "status", "--plane", "bogus"], home_dir)
    assert_failure(result, "aarnn runtime invalid-plane")
    assert_true(
        "--plane must be either 'runtime' or 'control'." in result.stderr,
        f"expected invalid plane error, got stderr:\n{result.stderr}",
    )
    assert_true(len(server.records()) == 0, "invalid plane should not perform network calls")


def test_gail_health_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["gail", "health"],
        home_dir,
        extra_env={"NMC_GAIL_BASE_URL": server.base_url},
    )
    assert_success(result, "gail health")

    records = server.records()
    assert_true(len(records) == 1, f"gail health expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail health expected GET, got {req.method}")
    assert_true(req.path == "/healthz", f"gail health wrong path: {req.path}")


def test_gail_status_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["gail", "status", "--limit", "7", "--probe-engines", "--probe-providers"],
        home_dir,
        extra_env={"NMC_GAIL_BASE_URL": server.base_url},
    )
    assert_success(result, "gail status")

    records = server.records()
    assert_true(len(records) == 1, f"gail status expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail status expected GET, got {req.method}")
    assert_true(
        req.path == "/v1/status/orchestration?limit=7&probe_engines=true&probe_providers=true",
        f"gail status wrong path: {req.path}",
    )


def test_gail_health_uses_config_fallback(server: MockServer, home_dir: pathlib.Path) -> None:
    write_gail_config(home_dir, server.base_url, "config-secret")

    server.clear_records()
    result = run_nmc(["gail", "health"], home_dir)
    assert_success(result, "gail health config fallback")

    records = server.records()
    assert_true(len(records) == 1, f"gail health config fallback expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail health config fallback expected GET, got {req.method}")
    assert_true(req.path == "/healthz", f"gail health config fallback wrong path: {req.path}")
    assert_true(
        req.authorization == "Bearer config-secret",
        f"gail health config fallback missing authorization header: {req.authorization!r}",
    )


def test_gail_complete_serialization_and_auth_header(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "gail",
            "complete",
            "--json",
            '{"workflow":"assistant_requirements","role":"assistant","messages":[{"role":"user","content":"Hello Gail"}]}',
        ],
        home_dir,
        extra_env={
            "NMC_GAIL_BASE_URL": server.base_url,
            "NMC_GAIL_API_TOKEN": "gail-secret",
        },
    )
    assert_success(result, "gail complete")

    records = server.records()
    assert_true(len(records) == 1, f"gail complete expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"gail complete expected POST, got {req.method}")
    assert_true(req.path == "/v1/llm/complete", f"gail complete wrong path: {req.path}")
    assert_true(
        req.authorization == "Bearer gail-secret",
        f"gail complete missing authorization header: {req.authorization!r}",
    )
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("workflow") == "assistant_requirements", "gail complete missing workflow")
    assert_true(payload.get("role") == "assistant", "gail complete missing role")
    assert_true(payload.get("messages", [{}])[0].get("content") == "Hello Gail", "gail complete wrong payload")


def test_gail_transcribe_multipart_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    audio_path = home_dir / "sample.wav"
    audio_path.write_bytes(b"RIFFTESTDATA")

    server.clear_records()
    result = run_nmc(
        [
            "gail",
            "transcribe",
            "--provider",
            "openai",
            "--file",
            str(audio_path),
            "--model",
            "gpt-4o-mini-transcribe",
        ],
        home_dir,
        extra_env={"NMC_GAIL_BASE_URL": server.base_url},
    )
    assert_success(result, "gail transcribe")

    records = server.records()
    assert_true(len(records) == 1, f"gail transcribe expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"gail transcribe expected POST, got {req.method}")
    assert_true(req.path == "/v1/llm/transcribe", f"gail transcribe wrong path: {req.path}")
    assert_true(
        req.content_type.startswith("multipart/form-data;"),
        f"gail transcribe expected multipart content-type, got {req.content_type!r}",
    )
    assert_true('name="provider"' in req.body, "gail transcribe missing provider field")
    assert_true("openai" in req.body, "gail transcribe missing provider value")
    assert_true('name="model"' in req.body, "gail transcribe missing model field")
    assert_true("gpt-4o-mini-transcribe" in req.body, "gail transcribe missing model value")
    assert_true('filename="sample.wav"' in req.body, "gail transcribe missing filename")


def test_gail_request_raw_body_serialization(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "gail",
            "request",
            "/v1/testing/raw",
            "--method",
            "PATCH",
            "--body",
            "hello from nmc",
            "--content-type",
            "text/plain",
        ],
        home_dir,
        extra_env={"NMC_GAIL_BASE_URL": server.base_url},
    )
    assert_success(result, "gail request raw")

    records = server.records()
    assert_true(len(records) == 1, f"gail request expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "PATCH", f"gail request expected PATCH, got {req.method}")
    assert_true(req.path == "/v1/testing/raw", f"gail request wrong path: {req.path}")
    assert_true(req.body == "hello from nmc", f"gail request wrong body: {req.body!r}")
    assert_true(req.content_type == "text/plain", f"gail request wrong content-type: {req.content_type!r}")


def test_gail_api_issues_uses_server_route_by_default(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["gail", "api-issues"], home_dir)
    assert_success(result, "gail api-issues")

    records = server.records()
    assert_true(len(records) == 1, f"gail api-issues expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail api-issues expected GET, got {req.method}")
    assert_true(req.path == "/gail/status/api-issues", f"gail api-issues wrong path: {req.path}")


def test_gail_trainer_status_uses_continuum_route_and_bounds_limit(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["gail", "trainer-status", "--limit", "5"], home_dir)
    assert_success(result, "gail trainer status")

    records = server.records()
    assert_true(len(records) == 1, f"gail trainer status expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail trainer status expected GET, got {req.method}")
    assert_true(
        req.path == "/gail/status/training?limit=5",
        f"gail trainer status wrong path: {req.path}",
    )

    server.clear_records()
    invalid = run_nmc(["gail", "trainer-status", "--limit", "26"], home_dir)
    assert_failure(invalid, "gail trainer status oversized limit")
    assert_true(not server.records(), "invalid trainer-status limit must not send a request")


def test_gail_api_issues_direct_mode_uses_gail_endpoint(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["gail", "api-issues", "--direct", "--base-url", server.base_url],
        home_dir,
    )
    assert_success(result, "gail api-issues direct")

    records = server.records()
    assert_true(len(records) == 1, f"gail api-issues direct expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail api-issues direct expected GET, got {req.method}")
    assert_true(req.path == "/v1/status/api-issues", f"gail api-issues direct wrong path: {req.path}")


def test_gail_trading_status_uses_server_route_by_default(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(["gail", "trading", "status"], home_dir)
    assert_success(result, "gail trading status")

    records = server.records()
    assert_true(len(records) == 1, f"gail trading status expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail trading status expected GET, got {req.method}")
    assert_true(req.path == "/gail/trading/status", f"gail trading status wrong path: {req.path}")


def test_gail_trading_overview_uses_server_route_with_limits(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["gail", "trading", "overview", "--history-limit", "75", "--log-limit", "125"],
        home_dir,
    )
    assert_success(result, "gail trading overview")

    records = server.records()
    assert_true(len(records) == 1, f"gail trading overview expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail trading overview expected GET, got {req.method}")
    assert_true(
        req.path == "/gail/trading/overview?history_limit=75&log_limit=125",
        f"gail trading overview wrong path: {req.path}",
    )


def test_gail_trading_override_uses_server_route_and_payload(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        [
            "gail",
            "trading",
            "override",
            "--action",
            "buy",
            "--symbol",
            "BTC/USDT",
            "--amount",
            "10.5",
            "--exchange",
            "binance",
        ],
        home_dir,
    )
    assert_success(result, "gail trading override")

    records = server.records()
    assert_true(len(records) == 1, f"gail trading override expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "POST", f"gail trading override expected POST, got {req.method}")
    assert_true(req.path == "/gail/trading/override", f"gail trading override wrong path: {req.path}")
    payload = json.loads(req.body or "{}")
    assert_true(payload.get("action") == "buy", "gail trading override missing action")
    assert_true(payload.get("symbol") == "BTC/USDT", "gail trading override missing symbol")
    assert_true(payload.get("amount_usd") == 10.5, "gail trading override missing amount_usd")
    assert_true(payload.get("exchange") == "binance", "gail trading override missing exchange")


def test_gail_trading_direct_mode_uses_gail_endpoint(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["gail", "trading", "status", "--direct", "--base-url", server.base_url],
        home_dir,
    )
    assert_success(result, "gail trading direct status")

    records = server.records()
    assert_true(len(records) == 1, f"gail trading direct status expected 1 request, got {len(records)}")
    req = records[0]
    assert_true(req.method == "GET", f"gail trading direct status expected GET, got {req.method}")
    assert_true(req.path == "/v1/trading/status", f"gail trading direct status wrong path: {req.path}")


def test_gail_invalid_json_fails_before_network(server: MockServer, home_dir: pathlib.Path) -> None:
    server.clear_records()
    result = run_nmc(
        ["gail", "complete", "--json", "{bad-json"],
        home_dir,
        extra_env={"NMC_GAIL_BASE_URL": server.base_url},
    )
    assert_failure(result, "gail invalid-json")
    assert_true(
        "Invalid JSON in --json" in result.stderr,
        f"expected Gail invalid JSON error, got stderr:\n{result.stderr}",
    )
    assert_true(len(server.records()) == 0, "invalid Gail payload should not perform network calls")


def main() -> int:
    if not NMC_BIN.exists():
        print(
            f"[functional-test] nmc binary not found at {NMC_BIN}. "
            "Build with: cmake -S nmc_client -B nmc_client/build && cmake --build nmc_client/build",
            file=sys.stderr,
        )
        return 1

    server = MockServer()
    server.start()
    try:
        with tempfile.TemporaryDirectory(prefix="nmc-functional-home-") as tmp_home:
            home_dir = pathlib.Path(tmp_home)
            write_connection_config(home_dir, server.base_url)

            test_root_help_handles_long_command_names(home_dir)
            test_platform_catalogue_compatibility(server, home_dir)
            test_github_actions_workflow_command_accepts_operation_and_uses_continuum(server, home_dir)
            test_analytics_query_serialization(server, home_dir)
            test_k8s_recovery_status_serialization(server, home_dir)
            test_k8s_recovery_status_json_output(server, home_dir)
            test_k8s_workload_logs_serialization(server, home_dir)
            test_k8s_workload_logs_rejects_out_of_bounds_before_network(server, home_dir)
            test_k8s_deployment_status_uses_continuum_read_route(server, home_dir)
            test_k8s_deployment_events_use_bounded_continuum_read_route(server, home_dir)
            test_k8s_deployment_events_reject_out_of_bounds_before_network(server, home_dir)
            test_k8s_statefulset_status_uses_continuum_read_route(server, home_dir)
            test_k8s_image_rollout_uses_exact_digest_and_compare_and_swap_request(server, home_dir)
            test_k8s_configure_octobot_serializes_explicit_policy(server, home_dir)
            test_refiner_scale_shows_the_reason_of_the_server(server, home_dir)
            test_k8s_configure_aarnn_fpv_uses_only_the_typed_storage_operation(server, home_dir)
            test_k8s_configure_octobot_rejects_implicit_or_invalid_policy_before_network(server, home_dir)
            test_k8s_image_rollout_rejects_mutable_tag_before_network(server, home_dir)
            test_home_assistant_reconciliation_command_is_read_only(server, home_dir)
            test_recovery_history_command_is_read_only(server, home_dir)
            test_k8s_restart_preflights_and_uses_idempotency_key(server, home_dir)
            test_k8s_restart_rejects_invalid_id_before_network(server, home_dir)
            test_vcluster_create_serializes_advanced_config_file(server, home_dir)
            test_vcluster_create_rejects_invalid_config_before_network(server, home_dir)
            test_agent_analysis_query_serialization(server, home_dir)
            test_adaptive_query_serialization(server, home_dir)
            test_adaptive_policy_query_serialization(server, home_dir)
            test_fleet_simulation_query_serialization(server, home_dir)
            test_rack_simulation_query_serialization(server, home_dir)
            test_server_simulation_query_serialization(server, home_dir)
            test_gpu_simulation_query_serialization(server, home_dir)
            test_control_payload_serialization(server, home_dir)
            test_heartbeat_payload_serialization(server, home_dir)
            test_invalid_json_fails_before_network(server, home_dir)
            test_invalid_flag_fails_before_network(server, home_dir)
            test_invalid_adaptive_policy_fails_before_network(server, home_dir)
            test_invalid_tracey_simulation_strategy_fails_before_network(server, home_dir)
            test_malformed_upstream_response_fails_predictably(server, home_dir)
            test_proxmox_request_serialization(server, home_dir)
            test_proxmox_status_serialization(server, home_dir)
            test_proxmox_invalid_provider_fails_before_network(server, home_dir)
            test_provider_action_waits_for_job_and_job_command(server, home_dir)
            test_aarnn_endpoints_serialization(server, home_dir)
            test_aarnn_inventory_serialization(server, home_dir)
            test_aarnn_network_status_inventory_serialization(server, home_dir)
            test_aarnn_network_control_proxy_serialization(server, home_dir)
            test_aarnn_network_targeted_proxy_serialization(server, home_dir)
            test_aarnn_runtime_create_control_plane_serialization(server, home_dir)
            test_aarnn_runtime_resources_uses_continuum_proxy(server, home_dir)
            test_aarnn_runtime_invalid_plane_fails_before_network(server, home_dir)
            test_gail_health_serialization(server, home_dir)
            test_gail_status_serialization(server, home_dir)
            test_gail_health_uses_config_fallback(server, home_dir)
            test_gail_complete_serialization_and_auth_header(server, home_dir)
            test_gail_transcribe_multipart_serialization(server, home_dir)
            test_gail_request_raw_body_serialization(server, home_dir)
            test_gail_api_issues_uses_server_route_by_default(server, home_dir)
            test_gail_trainer_status_uses_continuum_route_and_bounds_limit(server, home_dir)
            test_gail_api_issues_direct_mode_uses_gail_endpoint(server, home_dir)
            test_gail_trading_status_uses_server_route_by_default(server, home_dir)
            test_gail_trading_overview_uses_server_route_with_limits(server, home_dir)
            test_gail_trading_override_uses_server_route_and_payload(server, home_dir)
            test_gail_trading_direct_mode_uses_gail_endpoint(server, home_dir)
            test_gail_invalid_json_fails_before_network(server, home_dir)
    except AssertionError as exc:
        print(f"[functional-test] FAILED: {exc}", file=sys.stderr)
        return 1
    finally:
        server.stop()

    print("[functional-test] OK: validated CLI request precision and failure behavior against mock server.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

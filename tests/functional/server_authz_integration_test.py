#!/usr/bin/env python3
"""
Focused end-to-end server authorisation test with a real nmc_server process.

Coverage goals:
- central-session identity normalisation on /auth/session
- Continuum observe/control route enforcement
- Tracey observe/use/control route enforcement
- AARNN observe/use/control route enforcement
- static admin-token fallback for protected routes
"""

from __future__ import annotations

import base64
from contextlib import contextmanager
import hashlib
import http.client
import json
import os
import pathlib
import re
import shlex
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import parse_qs, urlsplit
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Iterator


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_SERVER_BIN = REPO_ROOT / "nmc_server" / "build" / "nmc_server"
NMC_SERVER_BIN = pathlib.Path(os.getenv("NMC_SERVER_BIN", str(DEFAULT_SERVER_BIN)))
STATIC_ADMIN_TOKEN = "static-admin-token"


def build_service_access_entry(
    service_key: str,
    access_level: str,
    public_access_level: str,
) -> dict[str, Any]:
    return {
        "service_key": service_key,
        "access_level": access_level,
        "public_access_level": public_access_level,
    }


def build_identity(
    user: str,
    *,
    service_access: dict[str, dict[str, Any]],
    role: str = "user",
    groups: list[str] | None = None,
    identity_type: str | None = None,
) -> dict[str, Any]:
    resolved_groups = list(groups) if isinstance(groups, list) else [role]
    return {
        "authenticated": True,
        "user": user,
        "role": role,
        "groups": resolved_groups,
        "identity_type": identity_type,
        "service_access": service_access,
    }


TOKEN_IDENTITIES: dict[str, dict[str, Any]] = {
    "continuum-observe-token": build_identity(
        "continuum-observer",
        service_access={
            "continuum": build_service_access_entry("continuum", "none", "observe"),
        },
    ),
    "continuum-request-only-token": build_identity(
        "continuum-requester",
        service_access={"continuum": build_service_access_entry("continuum", "none", "request")},
    ),
    "continuum-control-token": build_identity(
        "continuum-controller",
        service_access={
            "continuum": build_service_access_entry("continuum", "control", "observe"),
        },
    ),
    "github-actions-observe-token": build_identity(
        "workflow-observer",
        service_access={
            "github_actions": build_service_access_entry("github_actions", "observe", "none"),
        },
    ),
    "github-actions-control-token": build_identity(
        "workflow-controller",
        service_access={
            "github_actions": build_service_access_entry("github_actions", "control", "none"),
        },
    ),
    "tracey-observe-token": build_identity(
        "tracey-observer",
        service_access={
            "tracey": build_service_access_entry("tracey", "none", "observe"),
        },
    ),
    "tracey-use-token": build_identity(
        "tracey-operator",
        service_access={
            "tracey": build_service_access_entry("tracey", "use", "observe"),
        },
    ),
    "tracey-control-token": build_identity(
        "tracey-controller",
        service_access={
            "tracey": build_service_access_entry("tracey", "control", "observe"),
        },
    ),
    "gail-trading-observe-token": build_identity(
        "gail-trading-observer",
        service_access={
            "gail_trading": build_service_access_entry("gail_trading", "observe", "none"),
        },
    ),
    "gail-trading-control-token": build_identity(
        "gail-trading-controller",
        service_access={
            "gail_trading": build_service_access_entry("gail_trading", "control", "none"),
        },
    ),
    "gail-observe-token": build_identity(
        "gail-observer",
        service_access={
            "gail": build_service_access_entry("gail", "observe", "none"),
        },
    ),
    "gail-control-token": build_identity(
        "gail-controller",
        service_access={
            "gail": build_service_access_entry("gail", "control", "none"),
        },
    ),
    "aarnn-request-token": build_identity(
        "aarnn-requester",
        service_access={
            "aarnn": build_service_access_entry("aarnn", "request", "request"),
        },
    ),
    "aarnn-observe-token": build_identity(
        "aarnn-observer",
        service_access={
            "aarnn": build_service_access_entry("aarnn", "observe", "request"),
        },
    ),
    "aarnn-use-token": build_identity(
        "aarnn-runtime",
        service_access={
            "aarnn": build_service_access_entry("aarnn", "use", "request"),
        },
    ),
    "aarnn-control-token": build_identity(
        "aarnn-controller",
        service_access={
            "aarnn": build_service_access_entry("aarnn", "control", "request"),
        },
    ),
    "continuum-service-account-token": build_identity(
        "continuum-sync",
        role="service_account",
        groups=["ops"],
        identity_type="service_account",
        service_access={
            "continuum": build_service_access_entry("continuum", "use", "observe"),
        },
    ),
    "line-break-name-token": build_identity(
        'line-break\n[WARN] authz refused: {"account":"someone-else"}\r\nend',
        service_access={
            "continuum": build_service_access_entry("continuum", "none", "observe"),
        },
    ),
    "central-auth-concurrency-token": build_identity(
        "auth-concurrency-user",
        service_access={
            "continuum": build_service_access_entry("continuum", "observe", "observe"),
        },
    ),
    "central-auth-outage-token": build_identity(
        "auth-outage-user",
        service_access={
            "continuum": build_service_access_entry("continuum", "observe", "observe"),
        },
    ),
}


@dataclass(frozen=True)
class RequestRecord:
    method: str
    path: str
    authorization: str
    body: str


class MockBackend:
    def __init__(self) -> None:
        self._records: list[RequestRecord] = []
        self._lock = threading.Lock()
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None
        self.k8s_request_delay_seconds = 0.025
        self.active_k8s_requests = 0
        self.max_concurrent_k8s_requests = 0
        self.k8s_pod_log_accept_headers: list[str] = []
        self.k8s_pod_log_queries: list[dict[str, list[str]]] = []
        self.k8s_event_field_selectors: list[str] = []
        self.k8s_event_message = "0/1 nodes are available: 1 Insufficient memory."
        self.k8s_pod_list_queries: list[dict[str, Any]] = []
        self.k8s_pod_status_override: dict[str, Any] | None = None
        self.k8s_image_id_overrides: dict[str, str] = {}
        self.k8s_patch_status_override: int | None = None
        self.home_assistant_status = 200
        self.home_assistant_states = [
            {"entity_id": "sensor.authz_device", "state": "online", "last_changed": "2026-10-07T10:00:00Z"},
            {"entity_id": "person.operator", "state": "home"},
        ]
        self.provider_health_status: dict[str, int] = {}
        self.provider_health_sequences: dict[str, list[int]] = {}
        self.provider_policy_update_on_health: tuple[str, pathlib.Path, bytes] | None = None
        self.central_auth_status = 200
        self.central_auth_delay_seconds = 0.0
        self.central_auth_payload: object | None = None
        self.k8s_deployments: dict[str, dict[str, Any]] = {
            "refiner/refiner": {
                "apiVersion": "apps/v1",
                "kind": "Deployment",
                "metadata": {
                    "name": "refiner",
                    "namespace": "refiner",
                    "uid": "test-refiner-uid",
                    "resourceVersion": "3",
                    "generation": 1,
                    "labels": {},
                },
                "spec": {"replicas": 1, "template": {"spec": {"containers": [{"name": "refiner"}]}}},
                "status": {
                    "observedGeneration": 1,
                    "updatedReplicas": 1,
                    "readyReplicas": 1,
                    "availableReplicas": 1,
                },
            },
            "octobot/octobot": {
                "apiVersion": "apps/v1",
                "kind": "Deployment",
                "metadata": {
                    "name": "octobot",
                    "namespace": "octobot",
                    "uid": "test-octobot-uid",
                    "resourceVersion": "7",
                    "generation": 1,
                    "labels": {
                        "neuralmimicry.ai/continuum-rollout": "enabled",
                        "neuralmimicry.ai/continuum-configuration": "enabled",
                    },
                },
                "spec": {
                    "replicas": 1,
                    "selector": {"matchLabels": {"app.kubernetes.io/name": "octobot"}},
                    "template": {
                        "metadata": {
                            "annotations": {},
                            "labels": {"app.kubernetes.io/name": "octobot"},
                        },
                        "spec": {"containers": [
                            {
                                "name": "octobot",
                                "image": "ghcr.io/neuralmimicry/octobot:previous",
                                "env": [
                                    {"name": "OCTOBOT_LIVE_EXECUTION_ENABLED", "value": "false"},
                                    {"name": "OCTOBOT_SERVICE_INTEGRATIONS_ENABLED", "value": "false"},
                                ],
                            },
                            {"name": "metrics", "image": "ghcr.io/neuralmimicry/metrics:stable"},
                        ], "initContainers": [
                            {"name": "bootstrap-runtime", "image": "busybox:1.36"},
                            {"name": "bootstrap-python-dependencies", "image": "ghcr.io/neuralmimicry/octobot:previous"},
                            {"name": "bootstrap-tentacles", "image": "ghcr.io/neuralmimicry/octobot:previous"},
                            {
                                "name": "bootstrap-gail-authority",
                                "image": "ghcr.io/neuralmimicry/octobot:previous",
                                "env": [
                                    {"name": "OCTOBOT_LIVE_EXECUTION_ENABLED", "value": "false"},
                                    {"name": "OCTOBOT_SERVICE_INTEGRATIONS_ENABLED", "value": "false"},
                                ],
                            },
                        ]},
                    },
                },
                "status": {
                    "observedGeneration": 1,
                    "updatedReplicas": 1,
                    "readyReplicas": 1,
                    "availableReplicas": 1,
                },
            }
        }
        self.k8s_statefulsets: dict[str, dict[str, Any]] = {
            "postgres/postgres": {
                "apiVersion": "apps/v1",
                "kind": "StatefulSet",
                "metadata": {
                    "name": "postgres",
                    "namespace": "postgres",
                    "uid": "test-postgres-uid",
                    "resourceVersion": "19",
                    "generation": 4,
                },
                "spec": {
                    "replicas": 1,
                    "selector": {"matchLabels": {"app.kubernetes.io/name": "postgres"}},
                    "template": {
                        "metadata": {"labels": {"app.kubernetes.io/name": "postgres"}},
                        "spec": {"containers": [{"name": "postgres", "image": "postgres:16"}]},
                    },
                },
                "status": {
                    "observedGeneration": 4,
                    "currentReplicas": 1,
                    "updatedReplicas": 1,
                    "readyReplicas": 1,
                    "currentRevision": "postgres-revision-a",
                    "updateRevision": "postgres-revision-a",
                },
            }
        }

        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt: str, *args: object) -> None:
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
            raise RuntimeError("mock backend is not started")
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

    def set_provider_health_status(self, endpoint: str, status: int) -> None:
        with self._lock:
            self.provider_health_status[endpoint] = status

    def set_provider_health_sequence(self, endpoint: str, statuses: list[int]) -> None:
        with self._lock:
            self.provider_health_sequences[endpoint] = list(statuses)

    def set_provider_policy_update_on_health(
        self,
        endpoint: str,
        policy_path: pathlib.Path,
        contents: bytes,
    ) -> None:
        with self._lock:
            self.provider_policy_update_on_health = (endpoint, policy_path, contents)

    def clear_provider_policy_update_on_health(self) -> None:
        with self._lock:
            self.provider_policy_update_on_health = None

    def count_requests(self, path: str, method: str | None = None) -> int:
        wanted_path = path.strip()
        wanted_method = method.upper() if method else None
        with self._lock:
            return sum(
                1
                for record in self._records
                if record.path == wanted_path and (wanted_method is None or record.method == wanted_method)
            )

    def set_central_auth_response(
        self,
        *,
        status: int,
        delay_seconds: float = 0.0,
        payload: object | None = None,
    ) -> None:
        with self._lock:
            self.central_auth_status = status
            self.central_auth_delay_seconds = max(0.0, delay_seconds)
            self.central_auth_payload = payload

    def set_home_assistant_response(self, status: int, states: list[dict[str, object]]) -> None:
        with self._lock:
            self.home_assistant_status = status
            self.home_assistant_states = states

    @contextmanager
    def _track_k8s_request(self):
        with self._lock:
            self.active_k8s_requests += 1
            self.max_concurrent_k8s_requests = max(
                self.max_concurrent_k8s_requests,
                self.active_k8s_requests,
            )
            delay = self.k8s_request_delay_seconds
        try:
            if delay:
                time.sleep(delay)
            yield
        finally:
            with self._lock:
                self.active_k8s_requests -= 1

    def _record(self, method: str, path: str, authorization: str, body: str) -> None:
        with self._lock:
            self._records.append(
                RequestRecord(
                    method=method,
                    path=path,
                    authorization=authorization,
                    body=body,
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

    def _handle(self, handler: BaseHTTPRequestHandler) -> None:
        try:
            length = int(handler.headers.get("Content-Length", "0"))
        except ValueError:
            length = 0
        raw_body = handler.rfile.read(length) if length > 0 else b""
        body = raw_body.decode("utf-8")
        path_only = handler.path.split("?", 1)[0]
        authorization = handler.headers.get("Authorization", "")
        self._record(handler.command, path_only, authorization, body)

        k8s_deployment_match = re.fullmatch(
            r"/apis/apps/v1/namespaces/([a-z0-9-]+)/deployments/([a-z0-9-]+)", path_only
        )
        if k8s_deployment_match:
            with self._track_k8s_request():
                key = f"{k8s_deployment_match.group(1)}/{k8s_deployment_match.group(2)}"
                with self._lock:
                    deployment = self.k8s_deployments.get(key)
                    if deployment is None:
                        self._send_json(handler, 404, {"message": "deployment not found"})
                        return
                    if handler.command == "GET":
                        self._send_json(handler, 200, json.loads(json.dumps(deployment)))
                        return
                    if handler.command == "PATCH":
                        if handler.headers.get("Content-Type", "").split(";", 1)[0] != "application/merge-patch+json":
                            self._send_json(handler, 415, {"kind": "Status", "status": "Failure", "code": 415,
                                "message": "Kubernetes requires an explicit supported patch content type"})
                            return
                        if self.k8s_patch_status_override is not None:
                            self._send_json(handler, self.k8s_patch_status_override, {"kind": "Status", "status": "Failure",
                                "code": self.k8s_patch_status_override, "message": "conditional patch rejected"})
                            return
                        patch = parse_json(body)
                        expected_version = patch.get("metadata", {}).get("resourceVersion")
                        if expected_version != deployment.get("metadata", {}).get("resourceVersion"):
                            self._send_json(handler, 409, {"message": "resourceVersion conflict"})
                            return
                        template_patch = patch.get("spec", {}).get("template", {})
                        template = deployment.setdefault("spec", {}).setdefault("template", {})
                        metadata_patch = patch.get("metadata", {})
                        for metadata_key, metadata_value in metadata_patch.items():
                            if metadata_key != "resourceVersion":
                                deployment.setdefault("metadata", {})[metadata_key] = metadata_value
                        if "metadata" in template_patch:
                            template["metadata"] = template_patch["metadata"]
                        if "spec" in template_patch:
                            template.setdefault("spec", {}).update(template_patch["spec"])
                        metadata = deployment.setdefault("metadata", {})
                        metadata["resourceVersion"] = str(int(metadata["resourceVersion"]) + 1)
                        if "spec" in patch:
                            metadata["generation"] = int(metadata.get("generation", 0)) + 1
                        status = deployment.setdefault("status", {})
                        status["observedGeneration"] = metadata["generation"]
                        self._send_json(handler, 200, json.loads(json.dumps(deployment)))
                        return
            self._send_json(handler, 405, {"message": "method not supported"})
            return

        k8s_statefulset_match = re.fullmatch(
            r"/apis/apps/v1/namespaces/([a-z0-9-]+)/statefulsets/([a-z0-9-]+)", path_only
        )
        if k8s_statefulset_match:
            with self._track_k8s_request():
                key = f"{k8s_statefulset_match.group(1)}/{k8s_statefulset_match.group(2)}"
                with self._lock:
                    statefulset = self.k8s_statefulsets.get(key)
                    if statefulset is None:
                        self._send_json(handler, 404, {"message": "statefulset not found"})
                        return
                    if handler.command == "GET":
                        self._send_json(handler, 200, json.loads(json.dumps(statefulset)))
                        return
            self._send_json(handler, 405, {"message": "method not supported"})
            return

        k8s_pod_list_match = re.fullmatch(r"/api/v1/namespaces/([a-z0-9-]+)/pods", path_only)
        if k8s_pod_list_match and handler.command == "GET":
            with self._track_k8s_request():
                namespace = k8s_pod_list_match.group(1)
                query = parse_qs(urlsplit(handler.path).query)
                label_selector = query.get("labelSelector", [""])[0]
                try:
                    limit = int(query.get("limit", ["0"])[0])
                except ValueError:
                    limit = 0
                if not label_selector or limit < 1 or limit > 1000:
                    self._send_json(handler, 400, {"message": "bounded labelSelector and limit are required"})
                    return
                with self._lock:
                    self.k8s_pod_list_queries.append({
                        "namespace": namespace,
                        "label_selector": label_selector,
                        "limit": limit,
                    })
                with self._lock:
                    workload = self.k8s_deployments.get(f"{namespace}/{namespace}")
                    owner_kind = "Deployment"
                    if workload is None:
                        workload = self.k8s_statefulsets.get(f"{namespace}/{namespace}")
                        owner_kind = "StatefulSet"
                    if workload is None:
                        workload = next((candidate for key, candidate in self.k8s_deployments.items()
                            if key.startswith(f"{namespace}/") and label_selector == ",".join(
                                f"{label}={value}" for label, value in sorted(candidate.get("spec", {}).get(
                                    "template", {}).get("metadata", {}).get("labels", {}).items()))), None)
                        owner_kind = "Deployment"
                    if workload is None:
                        self._send_json(handler, 200, {"apiVersion": "v1", "kind": "PodList", "items": []})
                        return
                    pod_spec = workload.get("spec", {}).get("template", {}).get("spec", {})
                    containers = pod_spec.get("containers", [])
                    init_containers = pod_spec.get("initContainers", [])
                    labels = workload.get("spec", {}).get("template", {}).get("metadata", {}).get("labels", {})
                    owner_uid = workload.get("metadata", {}).get("uid", "")
                    pod_status_override = (
                        json.loads(json.dumps(self.k8s_pod_status_override))
                        if self.k8s_pod_status_override is not None
                        else None
                    )
                expected_selector = ",".join(f"{key}={value}" for key, value in sorted(labels.items()))
                items = []
                if label_selector == expected_selector:
                    items.append({
                        "apiVersion": "v1",
                        "kind": "Pod",
                        "metadata": {
                            "name": f"{namespace}-test-pod",
                            "namespace": namespace,
                            "labels": labels,
                            "uid": f"{namespace}-test-pod-uid",
                            "ownerReferences": [{"kind": owner_kind, "uid": owner_uid, "controller": True}],
                        },
                        "spec": {
                            "nodeName": "qc01",
                            "containers": [{"name": item.get("name", "")}
                                            for item in containers if item.get("name")],
                            "initContainers": [{"name": item.get("name", "")}
                                               for item in init_containers if item.get("name")],
                        },
                        "status": pod_status_override or {
                            "phase": "Running",
                            "conditions": [{
                                "type": "Ready",
                                "status": "True",
                                "reason": "ContainersReady",
                                "message": "All selected containers are ready.",
                                "lastTransitionTime": "2026-10-11T00:00:00Z",
                            }],
                            "containerStatuses": [
                                {"name": item.get("name", ""), "ready": True,
                                 "image": item.get("image", ""), "restartCount": 0,
                                 "imageID": self.k8s_image_id_overrides.get(
                                     f"{namespace}/{workload.get('metadata', {}).get('name', namespace)}", item.get("image", "")),
                                 "state": {"running": {"startedAt": "2026-10-11T00:00:00Z"}}}
                                for item in containers if item.get("name")
                            ],
                            # Newer Kubernetes fields must not make a bounded
                            # raw PodList unreadable by an older generated model.
                            "ephemeralContainerStatuses": [],
                        },
                    })
                self._send_json(handler, 200, {
                    "apiVersion": "v1",
                    "kind": "PodList",
                    "metadata": {"resourceVersion": "pod-list-resource-version"},
                    "items": items[:limit],
                })
                return

        k8s_event_list_match = re.fullmatch(r"/api/v1/namespaces/([a-z0-9-]+)/events", path_only)
        if k8s_event_list_match and handler.command == "GET":
            with self._track_k8s_request():
                query = parse_qs(urlsplit(handler.path).query)
                field_selector = query.get("fieldSelector", [""])[0]
                try:
                    limit = int(query.get("limit", ["0"])[0])
                except ValueError:
                    limit = 0
                with self._lock:
                    self.k8s_event_field_selectors.append(field_selector)
                if not field_selector.startswith("involvedObject.uid=") or limit < 1 or limit > 10:
                    self._send_json(handler, 400, {"message": "bounded Pod UID fieldSelector and limit are required"})
                    return
                target_uid = field_selector.removeprefix("involvedObject.uid=")
                # Include a stale unrelated Event to verify Continuum checks the
                # involvedObject UID itself as well as relying on the API selector.
                items = [
                    {
                        "apiVersion": "v1",
                        "kind": "Event",
                        "metadata": {
                            "name": "octobot-test-pod.19f0",
                            "creationTimestamp": "2026-10-11T20:00:00Z",
                        },
                        "involvedObject": {"kind": "Pod", "name": "octobot-test-pod", "uid": target_uid},
                        "type": "Warning",
                        "reason": "FailedScheduling",
                        "message": self.k8s_event_message,
                        "count": 3,
                        "firstTimestamp": "2026-10-11T19:58:00Z",
                        "lastTimestamp": "2026-10-11T20:00:00Z",
                        "source": {"component": "default-scheduler"},
                    },
                    {
                        "apiVersion": "v1",
                        "kind": "Event",
                        "metadata": {"name": "unrelated-pod.19f1"},
                        "involvedObject": {"kind": "Pod", "name": "unrelated-pod", "uid": "other-pod-uid"},
                        "type": "Normal",
                        "reason": "Scheduled",
                        "message": "This event belongs to an unrelated Pod.",
                    },
                ]
                self._send_json(handler, 200, {
                    "apiVersion": "v1",
                    "kind": "EventList",
                    "metadata": {"resourceVersion": "event-list-resource-version"},
                    "items": items[:limit],
                })
                return

        k8s_pod_log_match = re.fullmatch(
            r"/api/v1/namespaces/([a-z0-9-]+)/pods/([a-z0-9-]+)/log", path_only
        )
        if k8s_pod_log_match and handler.command == "GET":
            with self._track_k8s_request():
                accept_header = handler.headers.get("Accept", "")
                query = parse_qs(urlsplit(handler.path).query)
                with self._lock:
                    self.k8s_pod_log_accept_headers.append(accept_header)
                    self.k8s_pod_log_queries.append(query)
                if accept_header.strip().lower() != "application/json":
                    self._send_json(handler, 406, {"message": "pod log negotiation requires Accept: application/json"})
                    return
                content = b"2026-10-11T00:00:00Z bounded mock workload log\n"
                handler.send_response(200)
                handler.send_header("Content-Type", "text/plain; charset=utf-8")
                handler.send_header("Content-Length", str(len(content)))
                handler.end_headers()
                handler.wfile.write(content)
                return

        if path_only == "/api/session":
            with self._lock:
                central_auth_status = self.central_auth_status
                central_auth_delay_seconds = self.central_auth_delay_seconds
                central_auth_payload = self.central_auth_payload
            if central_auth_delay_seconds:
                time.sleep(central_auth_delay_seconds)
            if central_auth_status != 200:
                self._send_json(handler, central_auth_status, {"error": "central_auth_unavailable"})
                return
            if central_auth_payload is not None:
                self._send_json(handler, central_auth_status, central_auth_payload)
                return
            token = extract_bearer_token(authorization)
            payload = TOKEN_IDENTITIES.get(token or "")
            if not payload:
                self._send_json(handler, 401, {"authenticated": False, "error": "invalid_token"})
                return
            self._send_json(handler, 200, payload)
            return

        if path_only == "/ha/api/states":
            if authorization != "Bearer authz-home-assistant-token":
                self._send_json(handler, 401, {"error": "unauthorized"})
                return
            with self._lock:
                status = self.home_assistant_status
                states = list(self.home_assistant_states)
            self._send_json(handler, status, states)
            return

        if path_only.startswith("/provider-health/"):
            policy_update: tuple[str, pathlib.Path, bytes] | None = None
            with self._lock:
                sequence = self.provider_health_sequences.get(path_only, [])
                status = sequence.pop(0) if sequence else self.provider_health_status.get(path_only, 200)
                update = self.provider_policy_update_on_health
                if update is not None and update[0] == path_only:
                    policy_update = update
                    self.provider_policy_update_on_health = None
            if policy_update is not None:
                _, policy_path, contents = policy_update
                policy_path.write_bytes(contents)
                policy_path.chmod(0o600)
            self._send_json(handler, status, {"healthy": status == 200})
            return

        if path_only == "/dhcp/api/v1/dhcp/leases":
            if authorization != "Bearer authz-dhcp-token":
                self._send_json(handler, 401, {"error": "unauthorized"})
                return
            self._send_json(
                handler,
                200,
                {
                    "schema_version": 1,
                    "server_id": "vega-dhcp",
                    "observed_at_unix_ms": int(time.time() * 1000),
                    "leases": [
                        {
                            "address": "192.168.1.44",
                            "mac_address": "AA-BB-CC-DD-EE-FF",
                            "client_id": "01:aabbccddeeff",
                            "hostname": "authz-device",
                            "lease_expires_at_unix_ms": int((time.time() + 3600) * 1000),
                            "options": [
                                {"code": 1, "name": "subnet-mask", "value": "255.255.255.0", "source": "dhcp_ack", "observed_at_unix_ms": int(time.time() * 1000)},
                                {"code": 3, "name": "router", "value": ["192.168.1.1"], "source": "dhcp_ack", "observed_at_unix_ms": int(time.time() * 1000)},
                                {"code": 6, "name": "domain-name-server", "value": ["192.168.1.1"], "source": "server_policy", "observed_at_unix_ms": int(time.time() * 1000)},
                                {"code": 55, "name": "parameter-request-list", "value": [1, 3, 6, 15, 119], "source": "client_request", "observed_at_unix_ms": int(time.time() * 1000)},
                            ],
                        },
                        {
                            "address": "192.168.1.88",
                            "mac_address": "02:00:00:00:00:88",
                            "client_id": "unknown-client-88",
                            "hostname": "unregistered-device",
                            "lease_expires_at_unix_ms": int((time.time() + 3600) * 1000),
                            "options": [],
                        },
                    ],
                },
            )
            return

        if path_only == "/runtime/echo":
            request_payload = parse_json(body)
            self._send_json(
                handler,
                200,
                {
                    "plane": "runtime",
                    "method": handler.command,
                    "path": path_only,
                    "payload": request_payload,
                },
            )
            return

        if path_only == "/runtime/api/runtime/resources":
            self._send_json(
                handler,
                200,
                {
                    "process_rss_bytes": 4096,
                    "memory_current_bytes": 8192,
                    "memory_limit_bytes": 16384,
                },
            )
            return

        if path_only == "/control/echo":
            request_payload = parse_json(body)
            self._send_json(
                handler,
                200,
                {
                    "plane": "control",
                    "method": handler.command,
                    "path": path_only,
                    "payload": request_payload,
                },
            )
            return

        if path_only.startswith("/v1/trading/"):
            request_payload = parse_json(body)
            if path_only == "/v1/trading/status":
                upstream_payload = {
                    "enabled": True,
                    "paused": False,
                    "evaluation_count": 4,
                    "trade_count": 1,
                    "last_trade_at": 1_700_000_123,
                }
            elif path_only == "/v1/trading/history":
                upstream_payload = {
                    "trades": [
                        {
                            "symbol": "BTC/USDT",
                            "action": "buy",
                            "ts": 1_700_000_123,
                            "amount_usd": 25.5,
                            "exchange": "binance",
                        }
                    ]
                }
            else:
                upstream_payload = {}
            self._send_json(
                handler,
                200,
                {
                    "ok": True,
                    "path": path_only,
                    "method": handler.command,
                    "payload": upstream_payload if handler.command == "GET" else request_payload,
                },
            )
            return

        if path_only == "/tracey-target/control/tracey_guard":
            request_payload = parse_json(body)
            self._send_json(
                handler,
                200,
                {
                    "control": request_payload,
                    "summary": {"enabled": request_payload.get("enabled", True)},
                    "updated_ms": int(time.time() * 1000),
                },
            )
            return

        self._send_json(handler, 404, {"error": "not_found", "path": path_only})


class RedfishBmcMock:
    """HTTPS Redfish endpoint with vendor-shaped IDs and manager resources."""

    PROFILES: dict[str, dict[str, Any]] = {
        "hp_ilo": {
            "target": "1",
            "manufacturer": "Hewlett Packard Enterprise",
            "product": "HPE Integrated Lights-Out",
            "system_model": "ProLiant DL380 Gen10",
            "manager_id": "1",
            "manager_name": "HPE iLO 6",
            "firmware": "1.60",
        },
        "dell_idrac": {
            "target": "System.Embedded.1",
            "manufacturer": "Dell Inc.",
            "product": "iDRAC9",
            "system_model": "PowerEdge R750",
            "manager_id": "iDRAC.Embedded.1",
            "manager_name": "Dell iDRAC",
            "firmware": "7.10.30.00",
        },
        "ami_megarac": {
            "target": "BMC",
            "manufacturer": "American Megatrends International",
            "product": "MegaRAC SP-X",
            "system_model": "AMI Server Platform",
            "manager_id": "BMC",
            "manager_name": "AMI MegaRAC BMC",
            "firmware": "12.34.5",
        },
    }

    def __init__(self, parent_dir: pathlib.Path) -> None:
        self._parent_dir = parent_dir
        self._cert_path = parent_dir / "redfish-test-cert.pem"
        self._key_path = parent_dir / "redfish-test-key.pem"
        self._records: list[tuple[str, str]] = []
        self._lock = threading.Lock()
        self._profile_name = "hp_ilo"
        self._unsafe_systems_link = False
        self._subscriptions: dict[str, dict[str, Any]] = {}
        self._event_service_enabled = True
        self._reset_capabilities = ["GracefulRestart", "PowerCycle"]
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None

        subprocess.run(
            [
                "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                "-keyout", str(self._key_path), "-out", str(self._cert_path),
                "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1",
            ],
            check=True,
            capture_output=True,
            timeout=20,
        )

        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt: str, *args: object) -> None:
                return

            def do_GET(self) -> None:
                outer._handle(self)

            def do_POST(self) -> None:
                outer._handle(self)

        self._handler_cls = Handler

    @property
    def base_url(self) -> str:
        if not self._httpd:
            raise RuntimeError("mock Redfish service is not started")
        host, port = self._httpd.server_address
        return f"https://{host}:{port}"

    @property
    def ca_file(self) -> pathlib.Path:
        return self._cert_path

    def start(self) -> None:
        self._httpd = ThreadingHTTPServer(("127.0.0.1", 0), self._handler_cls)
        tls_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls_context.load_cert_chain(str(self._cert_path), str(self._key_path))
        self._httpd.socket = tls_context.wrap_socket(self._httpd.socket, server_side=True)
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

    def select_profile(self, profile_name: str) -> None:
        self._profile_name = profile_name
        self._unsafe_systems_link = False
        with self._lock:
            self._records.clear()

    def enable_unsafe_systems_link(self) -> None:
        self._unsafe_systems_link = True
        with self._lock:
            self._records.clear()

    def set_reset_capabilities(self, values: list[str]) -> None:
        self._reset_capabilities = list(values)
        with self._lock:
            self._records.clear()

    def records(self) -> list[tuple[str, str]]:
        with self._lock:
            return list(self._records)

    def _send_json(self, handler: BaseHTTPRequestHandler, status: int, payload: object) -> None:
        data = json.dumps(payload).encode("utf-8")
        handler.send_response(status)
        handler.send_header("Content-Type", "application/json")
        handler.send_header("Content-Length", str(len(data)))
        handler.end_headers()
        handler.wfile.write(data)

    def _handle(self, handler: BaseHTTPRequestHandler) -> None:
        path = handler.path.split("?", 1)[0]
        with self._lock:
            self._records.append((handler.command, path))
        expected_auth = "Basic " + base64.b64encode(b"test-bmc-user:test-bmc-password").decode("ascii")
        if handler.headers.get("Authorization") != expected_auth:
            self._send_json(handler, 401, {"error": "unauthorized"})
            return
        profile = self.PROFILES[self._profile_name]
        target = str(profile["target"])
        system_path = f"/redfish/v1/Systems/{target}"
        manager_path = f"/redfish/v1/Managers/{profile['manager_id']}"
        if path == "/redfish/v1/":
            systems_link = "https://attacker.invalid/redfish/v1/Systems" if self._unsafe_systems_link else "/redfish/v1/Systems"
            self._send_json(
                handler,
                200,
                {
                    "RedfishVersion": "1.15.0",
                    "Vendor": profile["manufacturer"],
                    "Product": profile["product"],
                    "Systems": {"@odata.id": systems_link},
                    "Managers": {"@odata.id": "/redfish/v1/Managers"},
                    "EventService": {"@odata.id": "/redfish/v1/EventService"},
                },
            )
        elif path == "/redfish/v1/EventService":
            self._send_json(handler, 200, {"ServiceEnabled": self._event_service_enabled,
                "EventFormatTypes": ["Event"], "Subscriptions": {"@odata.id": "/redfish/v1/EventService/Subscriptions"}})
        elif path == "/redfish/v1/EventService/Subscriptions":
            if handler.command == "POST":
                length = int(handler.headers.get("Content-Length", "0"))
                value = json.loads(handler.rfile.read(length))
                resource = f"/redfish/v1/EventService/Subscriptions/{len(self._subscriptions) + 1}"
                self._subscriptions[resource] = value
                data = json.dumps(value).encode("utf-8")
                handler.send_response(201); handler.send_header("Location", resource)
                handler.send_header("Content-Length", str(len(data))); handler.end_headers(); handler.wfile.write(data)
            else:
                self._send_json(handler, 200, {"Members": [{"@odata.id": key} for key in self._subscriptions]})
        elif path in self._subscriptions:
            self._send_json(handler, 200, self._subscriptions[path])
        elif path.endswith("/LogServices"):
            self._send_json(handler, 200, {"Members": [{"@odata.id": "/redfish/v1/Managers/BMC/LogServices/SEL"}]})
        elif path == "/redfish/v1/Managers/BMC/LogServices/SEL":
            self._send_json(handler, 200, {"Entries": {"@odata.id": "/redfish/v1/Managers/BMC/LogServices/SEL/Entries"}})
        elif path == "/redfish/v1/Managers/BMC/LogServices/SEL/Entries":
            self._send_json(handler, 200, {"Members": [{"Id": "1", "Created": "2026-10-13T10:00:00Z", "Severity": "Warning", "MessageId": "Hardware.Fault", "Message": "do-not-project-secret-message"}]})
        elif path == "/redfish/v1/Systems":
            self._send_json(handler, 200, {"Members": [{"@odata.id": system_path}]})
        elif path == system_path:
            self._send_json(
                handler,
                200,
                {
                    "Id": target,
                    "Name": "Managed test host",
                    "Manufacturer": profile["manufacturer"],
                    "Model": profile["system_model"],
                    "PowerState": "On",
                    "Status": {"State": "Enabled", "Health": "OK"},
                    "Actions": {
                        "#ComputerSystem.Reset": {
                            "target": f"/redfish/v1/Systems/{target}/Actions/ComputerSystem.Reset",
                            "ResetType@Redfish.AllowableValues": self._reset_capabilities,
                        }
                    },
                },
            )
        elif path == "/redfish/v1/Managers":
            self._send_json(handler, 200, {"Members": [{"@odata.id": manager_path}]})
        elif path == manager_path:
            self._send_json(
                handler,
                200,
                {
                    "Id": str(profile["manager_id"]),
                    "Name": profile["manager_name"],
                    "ManagerType": "BMC",
                    "Manufacturer": profile["manufacturer"],
                    "Model": profile["product"],
                    "FirmwareVersion": profile["firmware"],
                    "LogServices": {"@odata.id": manager_path + "/LogServices"},
                    "Status": {"State": "Enabled", "Health": "OK"},
                },
            )
        elif path == f"/redfish/v1/Systems/{target}/Actions/ComputerSystem.Reset" and handler.command == "POST":
            self._send_json(handler, 202, {"success": True})
        else:
            self._send_json(handler, 404, {"error": "not_found", "path": path})


class TuringPiBmcMock:
    """HTTPS mock for the Turing Pi BMC authentication, power and reset API."""

    def __init__(self, parent_dir: pathlib.Path) -> None:
        self._cert_path = parent_dir / "turingpi-test-cert.pem"
        self._key_path = parent_dir / "turingpi-test-key.pem"
        self._states = {1: True, 2: False, 3: True, 4: False}
        self._action_acknowledged = True
        self._records: list[tuple[str, str, dict[str, str]]] = []
        self._lock = threading.Lock()
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None
        subprocess.run(
            [
                "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                "-keyout", str(self._key_path), "-out", str(self._cert_path),
                "-subj", "/CN=Turing-Pi",
            ],
            check=True,
            capture_output=True,
            timeout=20,
        )

        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt: str, *args: object) -> None:
                return

            def do_GET(self) -> None:
                outer._handle(self)

            def do_POST(self) -> None:
                outer._handle(self)

        self._handler_cls = Handler

    @property
    def base_url(self) -> str:
        if not self._httpd:
            raise RuntimeError("mock Turing Pi BMC is not started")
        host, port = self._httpd.server_address
        return f"https://{host}:{port}"

    @property
    def ca_file(self) -> pathlib.Path:
        return self._cert_path

    @property
    def spki_sha256(self) -> str:
        """Return the certificate public-key pin used by the HTTPS client."""
        public_key = subprocess.run(
            ["openssl", "x509", "-in", str(self._cert_path), "-pubkey", "-noout"],
            check=True,
            capture_output=True,
            timeout=10,
        ).stdout
        der_key = subprocess.run(
            ["openssl", "pkey", "-pubin", "-outform", "DER"],
            input=public_key,
            check=True,
            capture_output=True,
            timeout=10,
        ).stdout
        return hashlib.sha256(der_key).hexdigest()

    def start(self) -> None:
        self._httpd = ThreadingHTTPServer(("127.0.0.1", 0), self._handler_cls)
        tls_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls_context.load_cert_chain(str(self._cert_path), str(self._key_path))
        self._httpd.socket = tls_context.wrap_socket(self._httpd.socket, server_side=True)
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

    def set_action_acknowledged(self, acknowledged: bool) -> None:
        with self._lock:
            self._action_acknowledged = acknowledged

    def records(self) -> list[tuple[str, str, dict[str, str]]]:
        with self._lock:
            return [(method, path, dict(params)) for method, path, params in self._records]

    def _send_json(self, handler: BaseHTTPRequestHandler, status: int, payload: object) -> None:
        data = json.dumps(payload).encode("utf-8")
        handler.send_response(status)
        handler.send_header("Content-Type", "application/json")
        handler.send_header("Content-Length", str(len(data)))
        handler.end_headers()
        handler.wfile.write(data)

    def _handle(self, handler: BaseHTTPRequestHandler) -> None:
        parsed = urlsplit(handler.path)
        params = {key: values[-1] for key, values in parse_qs(parsed.query).items() if values}
        with self._lock:
            self._records.append((handler.command, parsed.path, params))

        if handler.command == "POST" and parsed.path == "/api/bmc/authenticate":
            body_length = int(handler.headers.get("Content-Length", "0"))
            request_body = json.loads(handler.rfile.read(body_length) or b"{}")
            if request_body != {"username": "test-bmc-user", "password": "test-bmc-password"}:
                self._send_json(handler, 401, {"error": "unauthorized"})
                return
            self._send_json(handler, 200, {"id": "turingpi-test-token"})
            return

        if (
            handler.command != "GET"
            or parsed.path != "/api/bmc"
            or handler.headers.get("Authorization") != "Bearer turingpi-test-token"
        ):
            self._send_json(handler, 401, {"error": "unauthorized"})
            return

        if params.get("opt") == "get" and params.get("type") == "power":
            with self._lock:
                state = {f"node{slot}": "1" if powered else "0" for slot, powered in self._states.items()}
            self._send_json(handler, 200, {"response": state})
            return

        if params.get("opt") != "set":
            self._send_json(handler, 400, {"error": "invalid_operation"})
            return

        if params.get("type") == "power":
            slot_name = next((key for key in params if key in {"node1", "node2", "node3", "node4"}), "")
            if not slot_name or params[slot_name] not in {"0", "1"}:
                self._send_json(handler, 400, {"error": "invalid_power_request"})
                return
            slot = int(slot_name[-1])
            with self._lock:
                self._states[slot] = params[slot_name] == "1"
                acknowledged = self._action_acknowledged
            self._send_json(handler, 200, {"success": acknowledged})
            return

        if params.get("type") == "reset" and params.get("node", "").isdigit():
            slot = int(params["node"]) + 1
            if slot not in self._states:
                self._send_json(handler, 400, {"error": "invalid_slot"})
                return
            with self._lock:
                acknowledged = self._action_acknowledged
            self._send_json(handler, 200, {"success": acknowledged})
            return

        self._send_json(handler, 400, {"error": "invalid_operation"})


class NmcServerProcess:
    def __init__(
        self,
        backend_base_url: str,
        cluster_id: str | None = "authz-test-cluster",
        load_kubeconfig: bool = True,
        device_power_control_enabled: bool | None = None,
        recovery_enabled: bool | str | None = None,
        image_rollout_enabled: bool | str | None = None,
        octobot_configuration_enabled: bool | str | None = None,
        k8s_server_url: str | None = None,
        provider_environment: dict[str, str] | None = None,
        device_management_environment: dict[str, str] | None = None,
    ) -> None:
        self._backend_base_url = backend_base_url
        self._cluster_id = cluster_id
        self._load_kubeconfig = load_kubeconfig
        self._device_power_control_enabled = device_power_control_enabled
        self._recovery_enabled = recovery_enabled
        self._image_rollout_enabled = image_rollout_enabled
        self._octobot_configuration_enabled = octobot_configuration_enabled
        self._k8s_server_url = k8s_server_url
        self._provider_environment = dict(provider_environment or {})
        self._device_management_environment = dict(device_management_environment or {})
        self._tmp_dir = tempfile.TemporaryDirectory(prefix="nmc-server-authz-")
        self._home_dir = pathlib.Path(self._tmp_dir.name)
        self._log_path = self._home_dir / "nmc_server.log"
        self.inventory_path: pathlib.Path | None = None
        self._port = reserve_port()
        self._process: subprocess.Popen[str] | None = None

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self._port}"

    @property
    def log_path(self) -> pathlib.Path:
        return self._log_path

    def start(self) -> None:
        write_k8s_config(
            self._home_dir,
            load_kubeconfig=self._load_kubeconfig,
            server_url=self._k8s_server_url or "https://127.0.0.1:6443",
        )
        inventory_path = write_device_inventory(self._home_dir, self._backend_base_url)
        self.inventory_path = inventory_path
        env = os.environ.copy()
        env.update(
            {
                "HOME": str(self._home_dir),
                "NMC_LOG_FILE": str(self._log_path),
                "NMC_AUTH_MODE": "token",
                "NMC_AUTH_TOKEN": STATIC_ADMIN_TOKEN,
                "NMC_CENTRAL_AUTH_SESSION_URL": f"{self._backend_base_url}/api/session",
                "NMC_CENTRAL_AUTH_TIMEOUT_MS": "1000",
                "NMC_CENTRAL_AUTH_CACHE_TTL_MS": "1000",
                "NMC_DOCS_ENABLED": "1",
                "NMC_DOCS_DIR": str(REPO_ROOT / "nmc_server" / "build" / "docs"),
                "NMC_TRACEY_DISCOVERY_ENABLED": "0",
                "NMC_TRACEY_CVE_ENABLED": "0",
                "NMC_AARNN_DISCOVERY_ENABLED": "0",
                "NMC_AARNN_RUNTIME_URL": f"{self._backend_base_url}/runtime",
                "NMC_AARNN_CONTROL_URL": f"{self._backend_base_url}/control",
                "NMC_GAIL_BASE_URL": self._backend_base_url,
                "NMC_GAIL_API_TOKEN": "gail-backend-token",
                "NMC_GITHUB_ACTIONS_STATE_ROOT": str(self._home_dir / "github-actions-state"),
                "NMC_DEVICE_INVENTORY_PATH": str(inventory_path),
                "NMC_BMC_EVENT_DESTINATION_BASE": "https://continuum-events.example.test/events",
                "NMC_TEST_BMC_EVENTS": "isolated-test-event-token-01234567890123456789",
                "NMC_DEVICE_ACTION_AUDIT_PATH": str(self._home_dir / ".nmc" / "device-actions.jsonl"),
                "NMC_HOST_MAINTENANCE_STATE_PATH": str(self._home_dir / ".nmc" / "host-maintenance-state.json"),
                "AUTHZ_DHCP_TOKEN": "authz-dhcp-token",
                "AUTHZ_BMC_USERNAME": "test-bmc-user",
                "AUTHZ_BMC_PASSWORD": "test-bmc-password",
                "AUTHZ_HA_TOKEN": "authz-home-assistant-token",
            }
        )
        env.pop("NMC_PROVIDER_DEPENDENCY_POLICY_PATH", None)
        env.pop("NMC_HOST_MAINTENANCE_ENABLED", None)
        env.pop("NMC_HOST_MAINTENANCE_CONFIG", None)
        env.pop("NMC_PROVIDER_HEALTH_TIMEOUT_SECONDS", None)
        env.pop("NMC_GITHUB_ACTIONS_TOKEN", None)
        env.update(self._provider_environment)
        env.update(self._device_management_environment)
        env.pop("NMC_DEVICE_POWER_CONTROL_ENABLED", None)
        if self._device_power_control_enabled is not None:
            env["NMC_DEVICE_POWER_CONTROL_ENABLED"] = str(self._device_power_control_enabled).lower()
        env.pop("NMC_K8S_CLUSTER_ID", None)
        if self._cluster_id is not None:
            env["NMC_K8S_CLUSTER_ID"] = self._cluster_id
        env.pop("NMC_RECOVERY_ENABLED", None)
        if self._recovery_enabled is not None:
            env["NMC_RECOVERY_ENABLED"] = str(self._recovery_enabled).lower()
        env.pop("NMC_K8S_IMAGE_ROLLOUT_ENABLED", None)
        if self._image_rollout_enabled is not None:
            env["NMC_K8S_IMAGE_ROLLOUT_ENABLED"] = str(self._image_rollout_enabled).lower()
        env.pop("NMC_K8S_OCTOBOT_CONFIGURATION_ENABLED", None)
        if self._octobot_configuration_enabled is not None:
            env["NMC_K8S_OCTOBOT_CONFIGURATION_ENABLED"] = str(self._octobot_configuration_enabled).lower()
        log_file = self._log_path.open("w", encoding="utf-8")
        self._process = subprocess.Popen(
            [str(NMC_SERVER_BIN), "--port", str(self._port)],
            cwd=REPO_ROOT,
            env=env,
            text=True,
            stdout=log_file,
            stderr=subprocess.STDOUT,
        )
        wait_for_server_ready(self.base_url, self._process, self._log_path)

    def stop(self) -> None:
        if self._process is not None and self._process.poll() is None:
            self._process.terminate()
            try:
                self._process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self._process.kill()
                self._process.wait(timeout=10)
        self._process = None
        self._tmp_dir.cleanup()


class K8sRecoveryAPIMock:
    """Minimal authenticated kube API fixture for the recovery heartbeat gate."""

    def __init__(self) -> None:
        self._lease_age_seconds = 0
        self._metrics_delay_seconds = 0
        self.patch_status = 200
        self.metrics_started = threading.Event()
        self._lock = threading.Lock()
        owner = self

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
                path = urlsplit(self.path).path
                payload = owner._response_for(path)
                if payload is None:
                    self.send_response(404)
                    self.send_header("Content-Type", "application/json")
                    self.end_headers()
                    self.wfile.write(b'{"message":"not found"}')
                    return
                body = json.dumps(payload).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_PATCH(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
                self.rfile.read(int(self.headers.get("Content-Length", "0")))
                status = owner.patch_status
                body = json.dumps(owner._response_for(urlsplit(self.path).path) if status == 200
                                  else {"kind": "Status", "status": "Failure", "code": status}).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, fmt: str, *args: Any) -> None:
                return

        self._server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._server.daemon_threads = True
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)

    @property
    def base_url(self) -> str:
        host, port = self._server.server_address
        return f"http://{host}:{port}"

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()
        self._thread.join(timeout=5)

    def set_lease_age(self, age_seconds: int) -> None:
        with self._lock:
            self._lease_age_seconds = age_seconds

    def _response_for(self, path: str) -> dict[str, Any] | None:
        now = int(time.time())
        old_node_heartbeat = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(now - 300))
        with self._lock:
            lease_renew_time = time.strftime(
                "%Y-%m-%dT%H:%M:%SZ", time.gmtime(now - self._lease_age_seconds)
            )
        if path == "/apis/metrics.k8s.io/v1beta1/nodes/qc01":
            self.metrics_started.set()
            time.sleep(self._metrics_delay_seconds)
            return {"timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(now)), "window": "10s", "usage": {"cpu": "1", "memory": "1Gi"}}
        if path == "/apis/apps/v1/namespaces/gail/deployments/gail":
            return {
                "metadata": {
                    "name": "gail", "namespace": "gail", "uid": "deployment-uid",
                    "resourceVersion": "10", "generation": 1,
                    "labels": {"neuralmimicry.ai/recovery": "enabled"},
                },
                "spec": {
                    "replicas": 1,
                    "selector": {"matchLabels": {"app": "gail"}},
                    "strategy": {"type": "RollingUpdate", "rollingUpdate": {"maxUnavailable": 0, "maxSurge": 1}},
                    "template": {"metadata": {"labels": {"app": "gail"}}},
                },
                "status": {
                    "observedGeneration": 1, "readyReplicas": 1, "availableReplicas": 1,
                    "updatedReplicas": 1,
                    "conditions": [
                        {"type": "Available", "status": "True", "reason": "MinimumReplicasAvailable"},
                        {"type": "Progressing", "status": "True", "reason": "NewReplicaSetAvailable"},
                    ],
                },
            }
        if path == "/apis/apps/v1/namespaces/gail/replicasets":
            return {"items": [{
                "metadata": {
                    "name": "gail-abc", "uid": "replicaset-uid",
                    "ownerReferences": [{"uid": "deployment-uid", "kind": "Deployment", "controller": True}],
                },
                "spec": {"replicas": 1, "template": {"metadata": {"labels": {"app": "gail"}}}},
                "status": {"readyReplicas": 1},
            }]}
        if path == "/api/v1/namespaces/gail/pods":
            return {"items": [{
                "metadata": {
                    "name": "gail-abc-123", "uid": "pod-uid", "namespace": "gail",
                    "labels": {"app": "gail"},
                    "ownerReferences": [{"uid": "replicaset-uid", "kind": "ReplicaSet", "controller": True}],
                },
                "spec": {"nodeName": "qc01"},
                "status": {"phase": "Running", "conditions": [{"type": "Ready", "status": "True"}]},
            }]}
        if path == "/api/v1/nodes":
            return {"items": [{
                "metadata": {"name": "qc01", "labels": {"kubernetes.io/hostname": "qc01"}},
                "spec": {"unschedulable": False, "taints": []},
                "status": {"conditions": [
                    {"type": "Ready", "status": "True", "lastHeartbeatTime": old_node_heartbeat},
                    {"type": "MemoryPressure", "status": "False"},
                    {"type": "DiskPressure", "status": "False"},
                    {"type": "PIDPressure", "status": "False"},
                ]},
            }]}
        if path == "/api/v1/nodes/qc01":
            return self._response_for("/api/v1/nodes")["items"][0]
        if path == "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases/qc01":
            return {
                "metadata": {"name": "qc01", "namespace": "kube-node-lease"},
                "spec": {"leaseDurationSeconds": 40, "renewTime": lease_renew_time},
            }
        if path == "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases":
            return {"items": [{
                "metadata": {"name": "qc01", "namespace": "kube-node-lease"},
                "spec": {"leaseDurationSeconds": 40, "renewTime": lease_renew_time},
            }]}
        return None


def reserve_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def write_k8s_config(
    home_dir: pathlib.Path,
    *,
    load_kubeconfig: bool = True,
    server_url: str = "https://127.0.0.1:6443",
) -> None:
    config_dir = home_dir / ".nmc"
    config_dir.mkdir(parents=True, exist_ok=True)
    config_path = config_dir / "config.json"
    config_path.write_text(
        json.dumps(
            {
                "server": "127.0.0.1",
                "port": 6443,
                "token": "integration-token",
            },
            indent=2,
        ),
        encoding="utf-8",
    )
    if load_kubeconfig:
        kubeconfig_dir = home_dir / ".kube"
        kubeconfig_dir.mkdir(parents=True, exist_ok=True)
        (kubeconfig_dir / "config").write_text(
            f"""apiVersion: v1
kind: Config
clusters:
- cluster:
    insecure-skip-tls-verify: true
    server: {server_url}
  name: authz-test-cluster
contexts:
- context:
    cluster: authz-test-cluster
    user: authz-test-user
  name: authz-test-cluster
current-context: authz-test-cluster
users:
- name: authz-test-user
  user:
    token: integration-token
""",
            encoding="utf-8",
        )


def write_device_inventory(home_dir: pathlib.Path, backend_base_url: str) -> pathlib.Path:
    inventory_path = home_dir / ".nmc" / "device-inventory.json"
    inventory_path.parent.mkdir(parents=True, exist_ok=True)
    inventory_path.write_text(
        json.dumps(
            {
                "schema_version": 1,
                "revision": "authz-device-inventory-v1",
                "dependency_graph_revision": "authz-dependency-graph-v1",
                "generated_at_unix_ms": int(time.time() * 1000),
                "max_age_ms": 300000,
                "devices": [
                    {
                        "id": "authz-device",
                        "kind": "compute_host",
                        "environment": "test",
                        "criticality": "low",
                        "addresses": ["127.0.0.1", "192.168.1.88"],
                        "mac_addresses": ["aa:bb:cc:dd:ee:ff"],
                        "dhcp_client_ids": ["01:aabbccddeeff"],
                        "services": ["authz-test-service"],
                        "depends_on": [],
                        "affected_services": ["authz-test-service"],
                        "home_assistant_entity": "sensor.authz_device",
                        "controller_id": "authz-bmc",
                        "controller_target": "system-1",
                    }
                ],
                "controllers": [
                    {
                        "id": "authz-bmc",
                        "protocol": "redfish",
                        "endpoint": "https://127.0.0.1:9443",
                        "mac_address": "aa:bb:cc:dd:ee:00",
                        "username_env": "AUTHZ_BMC_USERNAME",
                        "password_env": "AUTHZ_BMC_PASSWORD",
                        "manages": ["authz-device"],
                    }
                ],
                "home_assistant": {
                    "base_url": f"{backend_base_url}/ha",
                    "token_env": "AUTHZ_HA_TOKEN",
                    "allow_http": True,
                    "entities": ["sensor.authz_device"],
                },
                "dhcp_servers": [
                    {
                        "id": "authz-vega-dhcp",
                        "server_id": "vega-dhcp",
                        "endpoint": f"{backend_base_url}/dhcp",
                        "allow_http": True,
                        "token_env": "AUTHZ_DHCP_TOKEN",
                    }
                ],
            }
        ),
        encoding="utf-8",
    )
    # Match Ansible's protected runtime file rather than the process umask.
    inventory_path.chmod(0o600)
    return inventory_path


def write_mock_ipmitool(home_dir: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path, pathlib.Path]:
    """Create an isolated executable that models only the IPMI commands under test."""
    executable = home_dir / "mock-ipmitool"
    state_path = home_dir / "ipmi-power-state"
    calls_path = home_dir / "ipmi-command-log"
    state_path.write_text("on\n", encoding="utf-8")
    state_path.chmod(0o600)
    executable.write_text(
        f"""#!/bin/sh
set -eu
if [ "${{IPMI_PASSWORD:-}}" != "test-bmc-password" ]; then
  exit 90
fi
printf 'PASSWORD_PRESENT=1 %s\\n' "$*" >> {shlex.quote(str(calls_path))}
state_file={shlex.quote(str(state_path))}
current_state=$(cat "$state_file")
case "$*" in
  *"chassis power status")
    printf 'Chassis Power is %s\\n' "$current_state"
    ;;
  *"chassis status")
    printf 'System Power : %s\\n' "$current_state"
    ;;
  *"chassis power on")
    printf 'on\\n' > "$state_file"
    printf 'Chassis Power Control: Up/On\\n'
    ;;
  *"chassis power off")
    printf 'off\\n' > "$state_file"
    printf 'Chassis Power Control: Down/Off\\n'
    ;;
  *"chassis power reset"|*"chassis power cycle")
    printf 'on\\n' > "$state_file"
    printf 'Chassis Power Control: Reset\\n'
    ;;
  *"sensor list")
    printf 'CPU Temp | 40 degrees C | ok\\n'
    ;;
  *"sel list last 20")
    printf 'No entries\\n'
    ;;
  *"sel info")
    printf 'Entries: 0\\nPercent Used: 0%%\\n'
    ;;
  *)
    exit 64
    ;;
esac
""",
        encoding="utf-8",
    )
    executable.chmod(0o700)
    return executable, state_path, calls_path


def write_mock_aws_cli(home_dir: pathlib.Path) -> pathlib.Path:
    """Install a deterministic fake AWS CLI for provider adapter integration tests."""
    executable = home_dir / "mock-aws"
    executable.write_text(
        """#!/bin/sh
set -eu
if [ -n "${NMC_AUTH_TOKEN:-}" ]; then
  exit 90
fi
printf '%s\\n' "$*" >> "$HOME/aws-provider-calls.txt"
if [ "$1" = "sts" ] && [ "$2" = "get-caller-identity" ]; then
  printf '%s\\n' '{"Account":"123456789012","Arn":"arn:aws:iam::123456789012:role/nmc-test"}'
elif [ "$1" = "ec2" ] && [ "$2" = "describe-instances" ]; then
  if [ -f "$HOME/aws-created-instance" ]; then
    printf '%s\\n' '{"Reservations":[{"Instances":[{"InstanceId":"i-0123456789abcdef0","InstanceType":"t3.small","State":{"Name":"running"},"Placement":{"AvailabilityZone":"eu-west-2a"},"PrivateIpAddress":"10.10.0.7","Tags":[{"Key":"Name","Value":"authz-cloud-vm"}]},{"InstanceId":"i-0abcdef1234567890","InstanceType":"t3.small","State":{"Name":"running"},"Placement":{"AvailabilityZone":"eu-west-2a"},"PrivateIpAddress":"10.10.0.8","Tags":[{"Key":"Name","Value":"authz-created-vm"}]}]}]}'
  else
    printf '%s\\n' '{"Reservations":[{"Instances":[{"InstanceId":"i-0123456789abcdef0","InstanceType":"t3.small","State":{"Name":"running"},"Placement":{"AvailabilityZone":"eu-west-2a"},"PrivateIpAddress":"10.10.0.7","Tags":[{"Key":"Name","Value":"authz-cloud-vm"}]}]}]}'
  fi
elif [ "$1" = "ec2" ] && [ "$2" = "reboot-instances" ]; then
  if [ -f "$HOME/delay-provider-operations" ]; then
    printf '%s\\n' "$*" >> "$HOME/provider-cli-sleepers.txt"
    while [ -f "$HOME/delay-provider-operations" ]; do sleep 0.05; done
  fi
  printf '%s\\n' '{"RebootingInstances":[]}'
elif [ "$1" = "ec2" ] && [ "$2" = "run-instances" ]; then
  touch "$HOME/aws-created-instance"
  printf '%s\\n' '{"Instances":[{"InstanceId":"i-0abcdef1234567890","InstanceType":"t3.small","State":{"Name":"pending"},"Placement":{"AvailabilityZone":"eu-west-2a"},"Tags":[{"Key":"Name","Value":"authz-created-vm"}]}]}'
else
  exit 64
fi
""",
        encoding="utf-8",
    )
    executable.chmod(0o700)
    return executable


def write_mock_provider_cli(home_dir: pathlib.Path, name: str, body: str) -> pathlib.Path:
    """Write a fixture-only provider command executable with no real cloud access."""
    executable = home_dir / f"mock-{name}"
    executable.write_text(body, encoding="utf-8")
    executable.chmod(0o700)
    return executable


def wait_for_server_ready(
    base_url: str,
    process: subprocess.Popen[str],
    log_path: pathlib.Path,
) -> None:
    deadline = time.time() + 20
    last_error: Exception | None = None
    while time.time() < deadline:
        if process.poll() is not None:
            log_output = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
            raise AssertionError(
                f"nmc_server exited early with code {process.returncode}.\n{log_output}"
            )
        try:
            status, payload = request_json(base_url, "GET", "/health")
            if status == 200 and isinstance(payload, dict) and payload.get("success") is True:
                return
        except Exception as exc:  # noqa: BLE001
            last_error = exc
        time.sleep(0.25)
    raise AssertionError(f"nmc_server did not become ready in time: {last_error}")


def extract_bearer_token(header_value: str) -> str | None:
    raw = str(header_value or "").strip()
    if raw.startswith("Bearer "):
        return raw[7:].strip()
    if raw.startswith("bearer "):
        return raw[7:].strip()
    return None


def parse_json(raw: str) -> Any:
    if not raw:
        return {}
    try:
        return json.loads(raw)
    except json.JSONDecodeError:
        return {"raw_body": raw}


def request_json(
    base_url: str,
    method: str,
    path: str,
    *,
    token: str | None = None,
    payload: Any | None = None,
) -> tuple[int, Any]:
    url = f"{base_url}{path}"
    body = json.dumps(payload).encode("utf-8") if payload is not None else None
    request = urllib.request.Request(url, data=body, method=method)
    request.add_header("Accept", "application/json")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    if payload is not None:
        request.add_header("Content-Type", "application/json")

    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            raw_body = response.read().decode("utf-8")
            parsed = parse_json(raw_body)
            return response.status, parsed
    except urllib.error.HTTPError as exc:
        raw_body = exc.read().decode("utf-8")
        parsed = parse_json(raw_body)
        return exc.code, parsed


def test_docs_routes_are_uncached_and_base_path_aware(server: NmcServerProcess) -> None:
    prefix = "/services/health/monitoring"
    for path in (f"{prefix}/", f"{prefix}/login", f"{prefix}/dashboard.js"):
        request = urllib.request.Request(f"{server.base_url}{path}", method="GET")
        with urllib.request.urlopen(request, timeout=10) as response:
            assert_status(response.status, 200, f"Continuum docs route {path}")
            cache_control = response.headers.get("Cache-Control", "").lower()
            assert_true("no-store" in cache_control, f"docs route {path} must not be cached")
            body = response.read().decode("utf-8", errors="replace")
            if path.endswith("/"):
                assert_true(f'href="{prefix}/login"' in body, "dashboard sign-in must use the monitoring base path")
                assert_true(f'{prefix}/dashboard.js?v=20261010-auth-redirect' in body,
                            "dashboard JavaScript must carry the authentication fix cache version")

    class NoRedirectHandler(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, req, fp, code, msg, headers, newurl):
            return None

    opener = urllib.request.build_opener(NoRedirectHandler)
    try:
        opener.open(f"{server.base_url}/logout", timeout=10)
        raise AssertionError("/logout should return a redirect response")
    except urllib.error.HTTPError as exc:
        assert_status(exc.code, 302, "Continuum logout route")
        assert_true(exc.headers.get("Location") == f"{prefix}/login",
                    "logout must return to the monitoring-base-path login page")


def assert_true(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def assert_status(status: int, expected: int, label: str) -> None:
    assert_true(status == expected, f"{label} expected HTTP {expected}, got {status}")


def wait_for_provider_job(server: NmcServerProcess, job_id: str, *, token: str) -> dict[str, Any]:
    deadline = time.monotonic() + 20
    latest: dict[str, Any] = {}
    while time.monotonic() < deadline:
        status, payload = request_json(
            server.base_url,
            "GET",
            f"/providers/compute/jobs/{job_id}",
            token=token,
        )
        assert_status(status, 200, f"provider job {job_id} status")
        latest = payload.get("data", {})
        if latest.get("status") in {"succeeded", "failed", "cancelled", "outcome_unknown"}:
            return latest
        time.sleep(0.05)
    raise AssertionError(f"provider job {job_id} did not reach a terminal state: {latest!r}")


def submit_provider_job(
    server: NmcServerProcess,
    method: str,
    path: str,
    *,
    token: str,
    payload: Any | None = None,
    label: str,
) -> dict[str, Any]:
    status, response = request_json(server.base_url, method, path, token=token, payload=payload)
    assert_status(status, 202, label)
    job = response.get("data", {})
    job_id = job.get("job_id")
    assert_true(
        isinstance(job_id, str) and len(job_id) == 32 and job.get("status_url") == f"/providers/compute/jobs/{job_id}",
        f"{label} should return a pollable job resource; response was {response!r}",
    )
    return job


def test_auth_session_reflects_central_identity(server: NmcServerProcess) -> None:
    status, payload = request_json(server.base_url, "GET", "/auth/session", token="tracey-use-token")
    assert_status(status, 200, "auth/session central identity")
    assert_true(payload.get("authenticated") is True, "auth/session should mark identity authenticated")
    assert_true(payload.get("user") == "tracey-operator", "auth/session should preserve the central user")
    service_access = payload.get("service_access") or {}
    tracey = service_access.get("tracey") or {}
    assert_true(tracey.get("can_use") is True, "auth/session should resolve tracey use access")
    assert_true("tracey" in (payload.get("visible_services") or []), "auth/session should expose visible tracey service")


def test_auth_session_preserves_service_account_groups(server: NmcServerProcess) -> None:
    status, payload = request_json(server.base_url, "GET", "/auth/session", token="continuum-service-account-token")
    assert_status(status, 200, "auth/session service-account identity")
    assert_true(payload.get("authenticated") is True, "service-account auth/session should be authenticated")
    assert_true(payload.get("identity_type") == "service_account", "identity_type should be preserved")
    assert_true(payload.get("role") == "service_account", "role should be preserved for service accounts")
    assert_true(payload.get("groups") == ["ops"], "service-account groups should remain explicit only")
    continuum = ((payload.get("service_access") or {}).get("continuum") or {})
    assert_true(continuum.get("can_use") is True, "service-account session should preserve explicit continuum use access")


def test_auth_session_supports_static_admin_token(server: NmcServerProcess) -> None:
    status, payload = request_json(server.base_url, "GET", "/auth/session", token=STATIC_ADMIN_TOKEN)
    assert_status(status, 200, "auth/session static admin token")
    assert_true(payload.get("user") == "service-token", "static admin token should resolve service-token identity")
    assert_true("admin" in (payload.get("groups") or []), "static admin token should resolve admin group membership")
    continuum = ((payload.get("service_access") or {}).get("continuum") or {})
    assert_true(continuum.get("can_control") is True, "static admin token should resolve continuum control access")


def test_static_admin_token_never_waits_on_central_auth(
    server: NmcServerProcess,
    backend: MockBackend,
) -> None:
    """NMC-G04: the static token is checked locally before Customers is asked."""
    # Let any cached central-auth verdict from earlier tests expire (the
    # harness cache TTL is 1 s) so a lookup would be visible here.
    time.sleep(1.2)
    before = backend.count_requests("/api/session")
    backend.set_central_auth_response(status=200, delay_seconds=0.8)
    try:
        started = time.monotonic()
        for path in ("/auth/session", "/tracey/agents", "/tracey/fleet", "/auth/session"):
            status, _payload = request_json(server.base_url, "GET", path, token=STATIC_ADMIN_TOKEN)
            assert_true(status == 200, f"static admin token should authorise {path}, got {status}")
        elapsed = time.monotonic() - started
    finally:
        backend.set_central_auth_response(status=200)
    assert_true(
        backend.count_requests("/api/session") == before,
        "static admin token requests must not trigger central-auth lookups",
    )
    assert_true(elapsed < 3.0, f"static admin token requests waited on central auth ({elapsed:.2f}s)")


def test_central_auth_parallel_requests_share_one_validation(
    server: NmcServerProcess,
    backend: MockBackend,
) -> None:
    token = "central-auth-concurrency-token"
    before = backend.count_requests("/api/session")
    backend.set_central_auth_response(status=200, delay_seconds=0.2)
    try:
        with ThreadPoolExecutor(max_workers=16) as executor:
            results = list(executor.map(
                lambda _index: request_json(server.base_url, "GET", "/auth/session", token=token),
                range(16),
            ))
    finally:
        backend.set_central_auth_response(status=200)

    assert_true(all(status == 200 for status, _payload in results), "parallel session refreshes should all retain access")
    assert_true(
        backend.count_requests("/api/session") - before == 1,
        "parallel refreshes with one bearer token should produce one central-auth lookup",
    )


def test_central_auth_outage_returns_503_and_invalid_token_stays_401(
    server: NmcServerProcess,
    backend: MockBackend,
) -> None:
    token = "central-auth-outage-token"
    before = backend.count_requests("/api/session")
    backend.set_central_auth_response(status=503)
    try:
        status, _payload = request_json(server.base_url, "GET", "/server/version", token=token)
        assert_status(status, 503, "temporary central-auth outage")
        status, _payload = request_json(server.base_url, "GET", "/auth/session", token=token)
        assert_status(status, 503, "dashboard session check during central-auth outage")
    finally:
        backend.set_central_auth_response(status=200)

    assert_true(
        backend.count_requests("/api/session") - before == 1,
        "short-lived unavailable cache should prevent repeated validation during one refresh burst",
    )
    status, _payload = request_json(server.base_url, "GET", "/auth/session", token="invalid-central-auth-token")
    assert_status(status, 401, "rejected central-auth token")

    try:
        for token, payload in (
            ("central-auth-malformed-response-token", {"error": "malformed_session_response"}),
            ("central-auth-malformed-state-token", {"authenticated": "maybe", "user": "invalid-state"}),
        ):
            backend.set_central_auth_response(status=200, payload=payload)
            status, _payload = request_json(server.base_url, "GET", "/auth/session", token=token)
            assert_status(status, 503, "malformed central-auth session response")
    finally:
        backend.set_central_auth_response(status=200)


def test_controller_action_rejects_malformed_body_shapes(server: NmcServerProcess) -> None:
    """Malformed JSON values and fields must return structured HTTP 400 errors."""
    for body in ([], 7, {"controller_id": 7}):
        status, payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=body,
        )
        assert_status(status, 400, "controller action malformed body")
        assert_true(
            (payload.get("error") or {}).get("code") in {"controller_action_invalid", "controller_id_invalid"},
            "malformed controller action bodies must return a structured client error",
        )


def test_host_maintenance_routes_require_control(server: NmcServerProcess) -> None:
    """Planned host maintenance drains and can reboot hosts: reads are observe, actions control."""
    status, _ = request_json(server.base_url, "GET", "/hosts/maintenance")
    assert_status(status, 401, "host maintenance overview rejects unauthenticated requests")
    status, payload = request_json(server.base_url, "GET", "/hosts/maintenance", token="continuum-observe-token")
    assert_status(status, 200, "host maintenance overview needs only observe")
    view = payload.get("data", {})
    assert_true(view.get("enabled") is False, "host maintenance is off unless NMC_HOST_MAINTENANCE_ENABLED=true")
    assert_true(view.get("state_available") is True, "a missing state file is an empty estate")
    assert_true(view.get("hosts") == [] and view.get("under_maintenance") == [],
                "no host is maintainable or held without a configuration")
    request = {"host_id": "authz-device", "action": "reboot", "reason": "authorisation test only",
               "request_id": "authz-hm-0001"}
    for path in ("/hosts/maintenance/start", "/hosts/maintenance/abort", "/hosts/maintenance/resume"):
        status, _ = request_json(server.base_url, "POST", path, token="continuum-observe-token", payload=request)
        assert_status(status, 403, f"{path} requires continuum:control")
    status, payload = request_json(server.base_url, "POST", "/hosts/maintenance/start",
                                   token="continuum-control-token", payload=request)
    assert_status(status, 404, "an unconfigured host is never put into maintenance")
    assert_true(payload.get("data", {}).get("error") == "host_not_configured", f"unexpected refusal: {payload}")
    status, payload = request_json(server.base_url, "POST", "/hosts/maintenance/resume",
                                   token="continuum-control-token", payload={"host_id": "authz-device"})
    assert_status(status, 423, "resume is refused while host maintenance is disabled")
    status, _ = request_json(server.base_url, "GET", "/hosts/maintenance/status?host_id=authz-device",
                             token="continuum-observe-token")
    assert_status(status, 404, "status of an unconfigured host")


def test_continuum_writes_need_control(server: NmcServerProcess) -> None:
    """G5: writes that used to fall through to continuum:use now need control."""
    use_token = "continuum-service-account-token"  # continuum:use, not control
    raised = (
        ("POST", "/vm/create", {"name": "authz-vm"}),
        ("DELETE", "/vm/delete/authz-vm", None),
        ("POST", "/vm/restart/authz-vm", {}),
        ("POST", "/k8s/create", {"name": "authz-cluster"}),
        ("DELETE", "/k8s/delete/authz-cluster", None),
        ("POST", "/k8s/suspend/authz-cluster", {}),
        ("POST", "/bucket/create", {"name": "authz-bucket"}),
        ("DELETE", "/bucket/delete/authz-bucket", None),
        ("POST", "/bucket/reset-key/authz-bucket", {}),
        ("POST", "/ssh/create", {"name": "authz-key", "publicKey": "ssh-ed25519 AAAA authz"}),
        ("DELETE", "/ssh/delete/authz-key", None),
        ("POST", "/model/upload", {"filePath": "m", "sku": "s", "registryName": "r", "tag": "t"}),
        ("POST", "/openshift/clusters/request", {}),
        ("POST", "/openstack/clusters/request", {}),
        ("POST", "/proxmox/clusters/request", {}),
    )
    for method, path, payload in raised:
        status, _ = request_json(server.base_url, method, path, token=use_token, payload=payload)
        assert_status(status, 403, f"{method} {path} needs continuum:control, continuum:use is refused")

    status, _ = request_json(server.base_url, "GET", "/k8s/get-config/authz-cluster", token="continuum-observe-token")
    assert_status(status, 403, "a cluster kubeconfig needs continuum:control")

    status, payload = request_json(
        server.base_url, "POST", "/model/upload", token="continuum-control-token",
        payload={"filePath": "m", "sku": "s", "registryName": "r", "tag": "t"},
    )
    assert_status(status, 200, "continuum:control may upload a model")
    assert_true(payload.get("success") is True, f"model upload with control should succeed: {payload}")

    status, _ = request_json(server.base_url, "HEAD", "/server/version", token="continuum-observe-token")
    assert_status(status, 200, "HEAD needs what GET needs (observe)")
    status, _ = request_json(server.base_url, "HEAD", "/k8s/list", token="continuum-observe-token")
    assert_true(status != 403, f"HEAD on an observe route must not be refused for scope, got {status}")


def refused_request_lines(server: NmcServerProcess) -> list[dict[str, Any]]:
    """The fields of each "authz refused" line in the server's log."""
    prefix = "[WARN] authz refused: "
    log_text = server.log_path.read_text(encoding="utf-8", errors="replace")
    return [json.loads(line[len(prefix):]) for line in log_text.splitlines() if line.startswith(prefix)]


def change_records(server: NmcServerProcess, label: str) -> list[dict[str, Any]]:
    """The recorded changes with this label in the server's log, without the
    request ids, which are different each time."""
    prefix = f"[{label}] "
    log_text = server.log_path.read_text(encoding="utf-8", errors="replace")
    records = [json.loads(line[len(prefix):]) for line in log_text.splitlines() if line.startswith(prefix)]
    for record in records:
        assert_true(isinstance(record.pop("request_id", None), str), f"a change names its request: {record}")
    return records


def test_refused_requests_are_logged(backend: MockBackend) -> None:
    """A request refused for its access level gives one log line, an allowed one gives none."""
    log_server = NmcServerProcess(backend.base_url)
    try:
        log_server.start()
        status, _ = request_json(log_server.base_url, "GET", "/server/version", token="continuum-observe-token")
        assert_status(status, 200, "observe may read the version")
        status, _ = request_json(log_server.base_url, "GET", "/server/version", token="not-a-known-token")
        assert_status(status, 401, "an unknown token is not signed in")
        assert_true(refused_request_lines(log_server) == [],
                    "an allowed request and one that is not signed in give no refusal line")

        for attempt in range(3):
            status, _ = request_json(
                log_server.base_url, "DELETE", f"/k8s/delete/cluster-{attempt}?note=query-text",
                token="continuum-observe-token", payload={"note": "body-text"},
            )
            assert_status(status, 403, "observe may not delete a cluster")
        lines = refused_request_lines(log_server)
        assert_true(len(lines) == 1, f"the same refusal is written once, got {lines}")
        assert_true(
            {key: lines[0].get(key) for key in ("account", "method", "required", "held")} == {
                "account": "continuum-observer",
                "method": "DELETE",
                "required": "continuum:control",
                "held": "continuum:observe",
            },
            f"the line names the account, the method and both levels: {lines[0]}",
        )
        assert_true(lines[0].get("route", "").startswith("/k8s/delete/("),
                    f"the line has the route as registered: {lines[0]}")
        assert_true(set(lines[0]) == {"account", "method", "route", "required", "held"},
                    f"the line has no other field: {lines[0]}")
        for text in ("cluster-", "query-text", "body-text", "continuum-observe-token"):
            assert_true(text not in json.dumps(lines), f"{text} must not be in the line: {lines}")

        status, _ = request_json(log_server.base_url, "DELETE", "/k8s/delete/cluster-0",
                                 token="line-break-name-token")
        assert_status(status, 403, "observe may not delete a cluster, whatever the account's name")
        lines = refused_request_lines(log_server)
        assert_true(len(lines) == 2, f"a line break in the name must not start another line: {lines}")
        assert_true(lines[1].get("account") == TOKEN_IDENTITIES["line-break-name-token"]["user"],
                    f"the name is kept, with its line breaks escaped: {lines[1]}")
    finally:
        log_server.stop()


def access_log_lines(server: NmcServerProcess, start: str, count: int) -> list[str]:
    """The access log lines that begin with start. Waits for count of them, because the
    server writes the line after the answer."""
    deadline = time.monotonic() + 5
    while True:
        log_text = server.log_path.read_text(encoding="utf-8", errors="replace")
        lines = [line for line in log_text.splitlines() if line.startswith(start)]
        if len(lines) >= count or time.monotonic() >= deadline:
            return lines
        time.sleep(0.05)


def test_access_log_has_one_line_per_request(backend: MockBackend) -> None:
    """Line breaks in the path, the request id or a field name do not start another log line."""
    forged = "[WARN] authz refused: {}"
    log_server = NmcServerProcess(backend.base_url)
    try:
        log_server.start()
        for path, token, wanted in (
            (f"/no-such-path%0A{urllib.parse.quote(forged)}%0Dpath-end", None, 404),
            ("/bucket/create", "continuum-control-token", 400),
        ):
            request = urllib.request.Request(
                f"{log_server.base_url}{path}",
                data=json.dumps({f"field\n{forged}\r\nfield-end": 1}).encode("utf-8"),
                method="POST",
                headers={"X-Request-ID": f"id%0A{urllib.parse.quote(forged)}%0Aid-end"},
            )
            if token:
                request.add_header("Authorization", f"Bearer {token}")
            try:
                with urllib.request.urlopen(request, timeout=10) as response:
                    status = response.status
            except urllib.error.HTTPError as exc:
                status = exc.code
            assert_status(status, wanted, path)

        lines = access_log_lines(log_server, "[POST] ", 2)
        assert_true(len(lines) == 2, f"each request gives one line: {lines}")
        assert_true("path-end" in lines[0] and all("id-end" in line for line in lines),
                    f"path and request id are on that line: {lines}")
        assert_true(refused_request_lines(log_server) == [], "text from a request must not start a line")
    finally:
        log_server.stop()


def test_access_log_lines_do_not_mix(backend: MockBackend) -> None:
    """Requests that are answered at the same time each keep a line of their own."""
    threads, each = 8, 150
    # A long path takes the server longer to write, so lines written in pieces do meet.
    path = "/no-such-path-" + "x" * 4000
    log_server = NmcServerProcess(backend.base_url)

    def send(number: int) -> None:
        address = urlsplit(log_server.base_url)
        connection = http.client.HTTPConnection(address.hostname, address.port, timeout=10)
        try:
            for count in range(each):
                connection.request("GET", path, headers={"X-Request-ID": f"mix-{number}-{count}"})
                connection.getresponse().read()
        finally:
            connection.close()

    try:
        log_server.start()
        with ThreadPoolExecutor(max_workers=threads) as pool:
            list(pool.map(send, range(threads)))
        wanted = {f"[GET] {path} request_id=mix-{number}-{count}"
                  for number in range(threads) for count in range(each)}
        lines = access_log_lines(log_server, "[GET] /no-such-path-", threads * each)
        damaged = sorted(set(lines) - wanted)
        assert_true(len(lines) == len(wanted) and set(lines) == wanted,
                    f"{len(wanted)} requests gave {len(lines)} lines, {len(damaged)} of them mixed: {[line[:60] + '...' + line[-60:] for line in damaged[:3]]}")
    finally:
        log_server.stop()


def test_access_log_has_no_body_values(backend: MockBackend) -> None:
    """The log gives the size of a body and, for a caller that was let through, its field names."""
    control = "continuum-control-token"
    bucket = {"name": "log-bucket", "location": "value-2", "type": "value-3"}
    many = {f"field-{number:02}": "value-4" for number in range(25)}
    twenty = ",".join(f'"field-{number:02}"' for number in range(20))
    proxied = {"method": "POST", "path": "/api/login?next=value-5", "json": {"password": "value-6"}}
    requests = (
        # path, token, body, status (None: any), what follows the size
        ("/bucket/create", control, bucket, 200, ' fields=["location","name","type"]'),
        ("/bucket/create", "continuum-observe-token", bucket, 403, ""),
        ("/bucket/create", None, bucket, 401, ""),
        ("/bucket/create", control, many, 400, f" fields=[{twenty}] +5 more"),
        ("/no-such-path", control, bucket, 404, ""),
        ("/aarnn/proxy/runtime", "aarnn-use-token", proxied, None,
         ' fields=["json","method","path"] upstream="POST /api/login"'),
        ("/auth/login", None, {"username": "value-7", "password": "value-8"}, None, ""),
        ("/bucket/create", control, ["value-9"], None, ""),
    )
    log_server = NmcServerProcess(backend.base_url)
    try:
        log_server.start()
        address = urlsplit(log_server.base_url)
        # All on one connection, which one server thread answers: the outcome
        # of one request must not show up in the line of the next.
        connection = http.client.HTTPConnection(address.hostname, address.port, timeout=10)
        try:
            for number, (path, token, body, wanted, _) in enumerate(requests):
                headers = {"Content-Type": "application/json", "X-Request-ID": f"body-{number}"}
                if token:
                    headers["Authorization"] = f"Bearer {token}"
                connection.request("POST", path, body=json.dumps(body).encode("utf-8"), headers=headers)
                response = connection.getresponse()
                response.read()
                assert_true(wanted is None or response.status == wanted,
                            f"request {number} to {path}: got {response.status}, wanted {wanted}")
        finally:
            connection.close()

        lines = access_log_lines(log_server, "[POST] ", len(requests))
        expected = [
            f"[POST] {path} request_id=body-{number} size={len(json.dumps(body))}{summary}"
            for number, (path, _, body, _, summary) in enumerate(requests)
        ]
        assert_true(lines == expected, f"access log lines:\n{lines}\nwanted:\n{expected}")
        log_text = log_server.log_path.read_text(encoding="utf-8", errors="replace")
        assert_true("value-" not in log_text, "no value of a body or a query may be in the log")
    finally:
        log_server.stop()


def test_bucket_and_connection_changes_are_recorded(backend: MockBackend) -> None:
    """By name only: an endpoint can hold a password or a key."""
    endpoint = "https://user:value-1@endpoint.example.test/?key=value-2"
    control = "continuum-control-token"
    requests = (
        # token, method, path, body, status, label and record of an accepted change
        ("continuum-observe-token", "POST", "/bucket/create", {"name": "b1"}, 403, None),
        (control, "POST", "/bucket/create", {"name": "b1", "location": "value-3", "type": "value-4"}, 200,
         ("bucket", "created", "b1")),
        (control, "POST", "/bucket/create", {"name": "b1", "location": "value-3", "type": "value-4"}, 409, None),
        (STATIC_ADMIN_TOKEN, "DELETE", "/bucket/delete/b1", None, 200, ("bucket", "deleted", "b1")),
        (control, "DELETE", "/bucket/delete/b1", None, 404, None),
        (control, "POST", "/connections/make", {"name": "c1", "endpoint": endpoint}, 201, ("connection", "created", "c1")),
        (STATIC_ADMIN_TOKEN, "POST", "/connections/select", {"name": "c1"}, 200, ("connection", "selected", "c1")),
        (control, "POST", "/connections/select", {"name": "c2"}, 404, None),
        (control, "DELETE", "/connections/c1", None, 200, ("connection", "dropped", "c1")),
    )
    actors = {control: TOKEN_IDENTITIES[control]["user"], STATIC_ADMIN_TOKEN: "nmc-static-admin-service-token"}
    wanted: dict[str, list[dict[str, Any]]] = {"bucket": [], "connection": []}
    server = NmcServerProcess(backend.base_url)
    try:
        server.start()
        address = urlsplit(server.base_url)
        # On one connection, so one server thread answers for both accounts.
        connection = http.client.HTTPConnection(address.hostname, address.port, timeout=10)
        try:
            for token, method, path, body, status, change in requests:
                connection.request(method, path, body=None if body is None else json.dumps(body),
                                   headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json"})
                response = connection.getresponse()
                answer = response.read()
                assert_true(response.status == status, f"{method} {path}: {response.status}, wanted {status}: {answer!r}")
                if change:
                    label, action, name = change
                    wanted[label].append({"action": action, label: name, "actor": actors[token]})
        finally:
            connection.close()
        for label, records in wanted.items():
            changes = change_records(server, label)
            assert_true(changes == records, f"recorded {label} changes:\n{changes}\nwanted:\n{records}")
        assert_true("value-" not in server.log_path.read_text(encoding="utf-8", errors="replace"),
                    "nothing but the name of a bucket or a connection may be in the log")
    finally:
        server.stop()


def test_tightened_routes_warn_phase(backend: MockBackend) -> None:
    """G5 rollout: NMC_AUTHZ_TIGHTENED_ROUTES=warn lets a caller with a raised route's
    old level through and logs it; nothing else is loosened."""
    warn_server = NmcServerProcess(backend.base_url, provider_environment={"NMC_AUTHZ_TIGHTENED_ROUTES": "warn"})
    try:
        warn_server.start()
        upload = {"filePath": "m", "sku": "s", "registryName": "r", "tag": "t"}
        status, _ = request_json(warn_server.base_url, "POST", "/model/upload",
                                 token="continuum-service-account-token", payload=upload)
        assert_status(status, 200, "warn phase lets continuum:use reach a route raised from use")
        status, _ = request_json(warn_server.base_url, "POST", "/model/upload",
                                 token="continuum-observe-token", payload=upload)
        assert_status(status, 403, "warn phase never lets in a caller below the old level")
        status, _ = request_json(warn_server.base_url, "GET", "/connections",
                                 token="continuum-service-account-token")
        assert_status(status, 403, "warn phase leaves routes that were control before G5 alone")
        log_text = warn_server.log_path.read_text(encoding="utf-8", errors="replace")
        assert_true("POST /model/upload now needs continuum:control" in log_text
                    and "NMC_AUTHZ_TIGHTENED_ROUTES=warn" in log_text,
                    "warn phase must log each caller it lets through")
    finally:
        warn_server.stop()


def test_continuum_route_authorisation(server: NmcServerProcess, backend: MockBackend) -> None:
    status, payload = request_json(server.base_url, "GET", "/server/version", token="continuum-observe-token")
    assert_status(status, 200, "continuum observe route")
    assert_true(payload.get("success") is True, "continuum observe route should succeed")

    status, _ = request_json(server.base_url, "GET", "/connections", token="continuum-observe-token")
    assert_status(status, 403, "continuum control route denied")

    status, payload = request_json(server.base_url, "GET", "/connections", token="continuum-control-token")
    assert_status(status, 200, "continuum control route allowed")
    assert_true(payload.get("success") is True, "continuum control route should succeed with control access")

    status, payload = request_json(server.base_url, "GET", "/devices/inventory", token="continuum-observe-token")
    assert_true(status == 200, f"device inventory observe route expected HTTP 200, got {status}: {payload}")
    inventory = payload.get("data", {})
    assert_true(inventory.get("revision") == "authz-device-inventory-v1", "inventory should expose its active revision")
    assert_true(inventory.get("max_age_ms", 0) > 0, "inventory must expose its expiry policy for authenticated evidence collectors")
    assert_true(len(inventory.get("devices", [])) == 1, "inventory should include the registered host")
    assert_true(len(inventory.get("controllers", [])) == 1, "inventory should include the registered BMC")
    assert_true(
        inventory["controllers"][0].get("mac_address") == "aa:bb:cc:dd:ee:00",
        "inventory should expose the registered controller MAC",
    )
    assert_true(
        inventory["controllers"][0].get("power_actions_enabled") is True,
        "an omitted controller flag should expose the enabled default",
    )
    assert_true("AUTHZ_BMC_PASSWORD" not in json.dumps(inventory), "inventory must not reveal credential references")

    status, payload = request_json(server.base_url, "GET", "/devices/home-assistant", token="continuum-observe-token")
    assert_status(status, 200, "Home Assistant supplemental device data")
    entities = payload.get("data", {}).get("entities", [])
    assert_true([item.get("entity_id") for item in entities] == ["sensor.authz_device"], "Home Assistant results must be limited to explicitly allowlisted device entities")
    assert_true(all(item.get("entity_id") != "person.operator" for item in entities), "unrelated Home Assistant personal entities must not be exposed")

    status, payload = request_json(
        server.base_url, "GET", "/devices/home-assistant/reconciliation", token="continuum-observe-token"
    )
    assert_status(status, 200, "read-only Home Assistant inventory reconciliation")
    ha_reconciliation = payload.get("data", {})
    assert_true(ha_reconciliation.get("inventory_revision") == "authz-device-inventory-v1",
                "Home Assistant reconciliation must identify the inventory snapshot it used")
    assert_true(ha_reconciliation.get("summary", {}).get("matched") == 1,
                "the exact allowlisted entity mapping should reconcile to one device")
    assert_true(ha_reconciliation.get("devices", [])[0].get("device_id") == "authz-device"
                and ha_reconciliation.get("devices", [])[0].get("status") == "matched"
                and ha_reconciliation.get("devices", [])[0].get("state") == "online",
                "a matched HA state must be associated only by the configured exact entity id")
    assert_true(not ha_reconciliation.get("unmapped_entities"),
                "personal or otherwise unallowlisted Home Assistant entities must not enter reconciliation")

    status, _ = request_json(server.base_url, "GET", "/devices/home-assistant/reconciliation")
    assert_status(status, 401, "Home Assistant reconciliation must reject unauthenticated requests")

    status, payload = request_json(server.base_url, "GET", "/devices/dhcp", token="continuum-observe-token")
    assert_status(status, 200, "read-only DHCP lease and option observations")
    dhcp = payload.get("data", {})
    dhcp_servers = dhcp.get("servers", [])
    assert_true(len(dhcp_servers) == 1 and dhcp_servers[0].get("available") is True, f"verified DHCP collector should be queried: {dhcp_servers}")
    leases = dhcp_servers[0].get("leases", [])
    assert_true(len(leases) == 2, "DHCP collector leases should be returned")
    verified_lease = leases[0]
    assert_true(verified_lease.get("identity_status") == "verified" and verified_lease.get("device_id") == "authz-device", "verified MAC/client ID should reconcile to the registered device")
    assert_true(verified_lease.get("mac_address") == "aa:bb:cc:dd:ee:ff", "lease MAC should be canonicalized")
    assert_true([option.get("code") for option in verified_lease.get("received_options", [])] == [1, 3], "only captured DHCPACK options should be reported as received")
    assert_true([option.get("code") for option in verified_lease.get("advertised_options", [])] == [6], "server policy options must remain distinct from options proven in the DHCPACK")
    assert_true([option.get("code") for option in verified_lease.get("requested_options", [])] == [55], "client-requested options must remain distinct from received options")
    assert_true(leases[1].get("identity_status") == "unknown" and "device_id" not in leases[1], "unknown clients must not be identified from IP address or hostname")
    assert_true("authz-dhcp-token" not in json.dumps(dhcp), "DHCP collector credentials must not be returned")
    assert_true(server.inventory_path is not None, "integration server should retain its inventory path for source identity checks")
    inventory_document = json.loads(server.inventory_path.read_text(encoding="utf-8"))
    inventory_document["dhcp_servers"][0]["server_id"] = "unverified-dhcp-server"
    server.inventory_path.write_text(json.dumps(inventory_document), encoding="utf-8")
    status, payload = request_json(server.base_url, "GET", "/devices/dhcp", token="continuum-observe-token")
    assert_status(status, 200, "mismatched DHCP server identity remains a read-only observation")
    mismatched_sources = payload.get("data", {}).get("servers", [])
    assert_true(
        len(mismatched_sources) == 1 and mismatched_sources[0].get("available") is False
        and mismatched_sources[0].get("error", {}).get("code") == "dhcp_response_invalid",
        "collector responses with a server identifier different from the verified inventory must be rejected",
    )
    assert_true(backend.count_requests("/dhcp/api/v1/dhcp/leases", "GET") == 2, "Continuum must only issue the expected read-only DHCP collector GET requests")
    assert_true(backend.count_requests("/dhcp/api/v1/dhcp/leases", "POST") == 0, "Continuum must not mutate DHCP server state")

    controller_action = {
        "controller_id": "authz-bmc",
        "device_id": "authz-device",
        "action": "warm_restart",
        "request_id": "authz-controller-action-0001",
        "change_id": "AUTHZ-CHANGE-1",
        "reason": "Exercise explicit per-controller action opt-out safety.",
        "expected_inventory_revision": "authz-device-inventory-v1",
        "preflight": {
            "observed_at_unix_ms": int(time.time() * 1000),
            "inventory_revision": "authz-device-inventory-v1",
            "dependency_graph_revision": "authz-dependency-graph-v1",
            "expected_power_state": "On",
            "target_identity_verified": True,
            "dependencies_healthy": True,
            "dependents_known": True,
            "affected_services_healthy": True,
            "monitoring_healthy": True,
            "affected_services": ["authz-test-service"],
            "dependency_ids": [],
        },
    }
    assert_true(server.inventory_path is not None, "controller action test should retain its inventory path")
    inventory_document = json.loads(server.inventory_path.read_text(encoding="utf-8"))
    inventory_document["controllers"][0]["power_actions_enabled"] = False
    server.inventory_path.write_text(json.dumps(inventory_document), encoding="utf-8")
    server.inventory_path.chmod(0o600)
    status, _ = request_json(
        server.base_url,
        "POST",
        "/devices/controllers/actions",
        token="continuum-observe-token",
        payload=controller_action,
    )
    assert_status(status, 403, "controller power actions require Continuum control access")
    status, payload = request_json(
        server.base_url,
        "POST",
        "/devices/controllers/actions",
        token="continuum-control-token",
        payload=controller_action,
    )
    assert_status(status, 423, "an explicitly disabled controller rejects power actions")
    assert_true(
        payload.get("error", {}).get("code") == "controller_actions_disabled",
        "an explicitly disabled controller must fail closed before contacting hardware",
    )

    status, payload = request_json(server.base_url, "GET", "/connections", token=STATIC_ADMIN_TOKEN)
    assert_status(status, 200, "continuum static admin control route")
    assert_true(payload.get("success") is True, "static admin token should pass continuum control route")

    restart_payload = {
        "namespace": "gail",
        "deployment": "gail",
        "request_id": "authz-test-request-0001",
    }
    status, _ = request_json(
        server.base_url,
        "POST",
        "/k8s/deployment/restart",
        token="continuum-observe-token",
        payload=restart_payload,
    )
    assert_status(status, 403, "deployment restart requires Continuum control access")

    status, payload = request_json(
        server.base_url,
        "GET",
        "/k8s/deployment/recovery-status?cluster_id=authz-test-cluster&namespace=gail&deployment=gail",
        token="continuum-observe-token",
    )
    assert_status(status, 200, "read-only deployment recovery preflight")
    assert_true(payload.get("success") is True, "preflight should return structured state even when blocked")
    assert_true(
        isinstance(payload.get("data", {}).get("eligible"), bool),
        "preflight should report an explicit eligibility decision",
    )
    assert_true(
        payload.get("data", {}).get("cluster_id") == "authz-test-cluster",
        "preflight should identify the active cluster context",
    )
    assert_true(
        payload.get("data", {}).get("recovery_enabled") is False
        and any(item.get("code") == "recovery_disabled" for item in payload.get("data", {}).get("blockers", [])),
        "the default-off recovery policy must be visible in the read-only preflight",
    )

    status, payload = request_json(
        server.base_url,
        "POST",
        "/k8s/deployment/restart",
        token="continuum-control-token",
        payload={
            "namespace": "recovery-authorization-test",
            "cluster_id": "authz-test-cluster",
            "deployment": "definitely-absent",
            "request_id": "recovery-absent-target-0001",
        },
    )
    assert_true(
        status == 403
        and payload.get("success") is not True
        and "disabled by policy" in payload.get("message", ""),
        f"a restart must be suppressed by the default-off recovery policy (HTTP {status})",
    )

    status, _ = request_json(
        server.base_url,
        "POST",
        "/k8s/deployment/restart",
        token="continuum-control-token",
        payload={
            "namespace": "gail",
            "cluster_id": "different-cluster",
            "deployment": "gail",
            "request_id": "recovery-wrong-cluster-0001",
        },
    )
    assert_status(status, 409, "deployment restart rejects a mismatched cluster identity")


def test_provider_mutations_require_dependency_policy(
    backend: MockBackend,
    provider_environment: dict[str, str],
) -> None:
    """Prove a missing policy blocks a privileged cloud command before queueing."""
    environment = dict(provider_environment)
    environment.pop("NMC_PROVIDER_DEPENDENCY_POLICY_PATH", None)
    server = NmcServerProcess(backend.base_url, provider_environment=environment)
    try:
        server.start()
        status, payload = request_json(server.base_url, "GET", "/providers/compute", token="continuum-observe-token")
        assert_status(status, 200, "provider status exposes an absent dependency policy")
        assert_true(all(not item.get("dependency_preflight_configured") for item in payload.get("data", [])),
                    "provider status must show that dependency preflight is not configured")
        request = {
            "provider": "aws", "scope": "123456789012", "region": "eu-west-2",
            "instance_id": "i-0123456789abcdef0", "action": "restart",
            "request_id": "authz-provider-no-policy-01",
        }
        status, payload = request_json(
            server.base_url, "POST", "/providers/compute/instances/action",
            token="continuum-control-token", payload=request,
        )
        assert_status(status, 423, "provider mutation must fail closed without dependency policy")
        assert_true(payload.get("error", {}).get("dependency_preflight") == "not-configured"
                    or payload.get("message", "").find("not configured") >= 0,
                    "missing provider dependency policy must be explicit to the operator")
        calls = server._home_dir / "aws-provider-calls.txt"
        assert_true(not calls.exists(), "a missing dependency policy must prevent any provider CLI invocation")
    finally:
        server.stop()

    source_path = pathlib.Path(provider_environment["NMC_PROVIDER_DEPENDENCY_POLICY_PATH"])
    insecure_path = source_path.with_name("provider-dependency-policy-insecure.json")
    insecure_path.write_text(source_path.read_text(encoding="utf-8"), encoding="utf-8")
    insecure_path.chmod(0o644)
    insecure_environment = dict(provider_environment, NMC_PROVIDER_DEPENDENCY_POLICY_PATH=str(insecure_path))
    insecure_server = NmcServerProcess(backend.base_url, provider_environment=insecure_environment)
    try:
        insecure_server.start()
        status, payload = request_json(
            insecure_server.base_url, "POST", "/providers/compute/instances/action",
            token="continuum-control-token",
            payload={
                "provider": "aws", "scope": "123456789012", "region": "eu-west-2",
                "instance_id": "i-0123456789abcdef0", "action": "restart",
                "request_id": "authz-provider-insecure-policy-01",
            },
        )
        assert_status(status, 503, "a group/world-readable dependency policy must be rejected")
        assert_true("insecure" in payload.get("message", "").lower(),
                    "policy file ownership and mode failures should be visible without disclosing its path")
        assert_true(not (insecure_server._home_dir / "aws-provider-calls.txt").exists(),
                    "an insecure policy file must not allow provider CLI execution")
    finally:
        insecure_server.stop()
        insecure_path.unlink(missing_ok=True)


def test_provider_compute_lifecycle(server: NmcServerProcess, backend: MockBackend) -> None:
    """Exercise the three scoped adapters against executable-only provider fixtures."""
    status, _ = request_json(server.base_url, "GET", "/providers/compute")
    assert_status(status, 401, "provider adapter status requires authentication")

    status, payload = request_json(
        server.base_url, "GET", "/providers/compute", token="continuum-observe-token"
    )
    assert_status(status, 200, "provider adapter readiness")
    providers = payload.get("data", [])
    assert_true(
        {item.get("provider") for item in providers if item.get("cli_available")} == {"aws", "gcp", "azure"},
        "the configured AWS, GCP and Azure command fixtures should all be recognised",
    )
    assert_true(all(item.get("dependency_preflight_configured") is True and item.get("mutation_ready") is True for item in providers),
                "provider readiness must include the server-owned dependency policy")

    inventory_job = submit_provider_job(
        server,
        "GET",
        "/providers/compute/instances?provider=aws&scope=123456789012&region=eu-west-2",
        token="continuum-observe-token",
        label="AWS live inventory is accepted as a background job",
    )
    inventory_result = wait_for_provider_job(server, inventory_job["job_id"], token="continuum-observe-token")
    assert_true(inventory_result.get("status") == "succeeded", f"AWS inventory job failed: {inventory_result!r}")
    aws_instances = inventory_result.get("result", {}).get("data", {}).get("instances", [])
    assert_true(
        isinstance(aws_instances, list) and len(aws_instances) == 1,
        f"AWS inventory should contain the exact fixture instance; response was {payload!r}",
    )
    assert_true(
        aws_instances[0].get("id") == "i-0123456789abcdef0"
        and aws_instances[0].get("name") == "authz-cloud-vm"
        and aws_instances[0].get("state") == "running"
        and aws_instances[0].get("private_ip") == "10.10.0.7",
        "AWS inventory should be normalised from the provider response",
    )

    aws_call_log = server._home_dir / "aws-provider-calls.txt"
    call_count_before_scope_rejection = len(aws_call_log.read_text(encoding="utf-8").splitlines())
    status, _ = request_json(
        server.base_url,
        "GET",
        "/providers/compute/instances?provider=aws&scope=999999999999&region=eu-west-2",
        token="continuum-observe-token",
    )
    assert_status(status, 403, "provider scopes outside the server allow-list are rejected")
    assert_true(
        len(aws_call_log.read_text(encoding="utf-8").splitlines()) == call_count_before_scope_rejection,
        "a rejected provider scope must not launch a provider command",
    )

    restart_request = {
        "provider": "aws",
        "scope": "123456789012",
        "region": "eu-west-2",
        "instance_id": "i-0123456789abcdef0",
        "action": "restart",
        "request_id": "authz-provider-restart-0001",
    }
    call_count_before_observe_denial = len(aws_call_log.read_text(encoding="utf-8").splitlines())
    status, _ = request_json(
        server.base_url,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-observe-token",
        payload=restart_request,
    )
    assert_status(status, 403, "provider lifecycle actions require Continuum control access")
    assert_true(
        len(aws_call_log.read_text(encoding="utf-8").splitlines()) == call_count_before_observe_denial,
        "an unauthorised provider action must not launch a provider command",
    )

    calls_before_unhealthy_preflight = sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines())
    backend.set_provider_health_status("/provider-health/host-aws", 503)
    unhealthy_restart = dict(restart_request, request_id="authz-provider-host-unhealthy-01")
    unhealthy_job = submit_provider_job(
        server, "POST", "/providers/compute/instances/action", token="continuum-control-token",
        payload=unhealthy_restart, label="an unhealthy target host blocks AWS restart before provider mutation",
    )
    unhealthy_terminal = wait_for_provider_job(server, unhealthy_job["job_id"], token="continuum-control-token")
    assert_true(unhealthy_terminal.get("status") == "failed", "an unhealthy host must fail its provider preflight")
    unhealthy_data = unhealthy_terminal.get("result", {}).get("data", {})
    assert_true(unhealthy_data.get("dependency_preflight") == "blocked" and unhealthy_data.get("host_health") == "failed",
                "failed host health evidence must be explicit in the provider job result")
    assert_true(sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines()) == calls_before_unhealthy_preflight,
                "a failed host health gate must not launch the provider lifecycle command")
    backend.set_provider_health_status("/provider-health/host-aws", 200)

    policy_path = pathlib.Path(server._provider_environment["NMC_PROVIDER_DEPENDENCY_POLICY_PATH"])
    original_policy = policy_path.read_bytes()
    try:
        changed_policy = json.loads(original_policy)
        changed_policy["resources"][0]["host_health"]["id"] = "host-aws-changed-during-preflight"
        backend.set_provider_policy_update_on_health(
            "/provider-health/database", policy_path, json.dumps(changed_policy).encode("utf-8")
        )
        calls_before_policy_race = sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines())
        policy_race_job = submit_provider_job(
            server, "POST", "/providers/compute/instances/action", token="continuum-control-token",
            payload=dict(restart_request, request_id="authz-provider-policy-race-01"),
            label="a policy edit during live preflight invalidates the queued restart",
        )
        policy_race_terminal = wait_for_provider_job(server, policy_race_job["job_id"], token="continuum-control-token")
        assert_true(policy_race_terminal.get("status") == "failed",
                    "a policy edit during dependency probes must fail the provider job")
        assert_true(policy_race_terminal.get("result", {}).get("data", {}).get("dependency_preflight") == "stale",
                    "a policy edit during dependency probes must be reported as a stale binding")
        assert_true(sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines()) == calls_before_policy_race,
                    "a policy edit during dependency probes must prevent the provider restart")
    finally:
        backend.clear_provider_policy_update_on_health()
        policy_path.write_bytes(original_policy)
        policy_path.chmod(0o600)

    try:
        policy = json.loads(original_policy)
        policy["resources"][0]["host_health"]["url"] = backend.base_url.replace("http://", "HTTPS://", 1) + "/provider-health/host-aws"
        policy_path.write_text(json.dumps(policy), encoding="utf-8")
        policy_path.chmod(0o600)
        calls_before_uppercase_https = sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines())
        uppercase_https_job = submit_provider_job(
            server, "POST", "/providers/compute/instances/action", token="continuum-control-token",
            payload=dict(restart_request, request_id="authz-provider-uppercase-https-01"),
            label="uppercase HTTPS health probes must retain certificate validation",
        )
        uppercase_https_terminal = wait_for_provider_job(server, uppercase_https_job["job_id"], token="continuum-control-token")
        assert_true(uppercase_https_terminal.get("status") == "failed",
                    "uppercase HTTPS to a plaintext test endpoint must fail its TLS health check")
        assert_true(sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines()) == calls_before_uppercase_https,
                    "an uppercase HTTPS probe must not downgrade to plaintext and launch the restart")
    finally:
        policy_path.write_bytes(original_policy)
        policy_path.chmod(0o600)

    calls_before_unhealthy_service = sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines())
    backend.set_provider_health_status("/provider-health/service-aws", 503)
    unhealthy_service_restart = dict(restart_request, request_id="authz-provider-service-down-01")
    unhealthy_service_job = submit_provider_job(
        server, "POST", "/providers/compute/instances/action", token="continuum-control-token",
        payload=unhealthy_service_restart, label="an unhealthy dependent service blocks AWS restart before provider mutation",
    )
    unhealthy_service_terminal = wait_for_provider_job(server, unhealthy_service_job["job_id"], token="continuum-control-token")
    assert_true(unhealthy_service_terminal.get("status") == "failed", "an unhealthy dependent service must fail its preflight")
    unhealthy_service_data = unhealthy_service_terminal.get("result", {}).get("data", {})
    assert_true(unhealthy_service_data.get("dependency_preflight") == "blocked"
                and unhealthy_service_data.get("dependent_service_health") == "failed",
                "failed dependent-service health evidence must be explicit")
    assert_true(sum("ec2 reboot-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines()) == calls_before_unhealthy_service,
                "an unhealthy dependent service must prevent the provider command")
    backend.set_provider_health_status("/provider-health/service-aws", 200)

    restart_job = submit_provider_job(
        server,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=restart_request,
        label="approved AWS restart is accepted as a background job",
    )
    restart_terminal = wait_for_provider_job(server, restart_job["job_id"], token="continuum-control-token")
    assert_true(restart_terminal.get("status") == "succeeded", f"AWS restart job failed: {restart_terminal!r}")
    action_result = restart_terminal.get("result", {}).get("data", {})
    assert_true(action_result.get("provider_state_verified") is True,
                "a successful provider action must report its provider-state verification")
    assert_true(action_result.get("host_health") == "healthy"
                and action_result.get("dependent_service_health") == "healthy"
                and action_result.get("dependency_preflight") == "passed",
                "a successful provider restart must include live dependency, host and dependent-service health")
    assert_true("ec2 reboot-instances" in aws_call_log.read_text(encoding="utf-8"),
                "AWS restart must invoke the provider CLI operation")

    calls_before_blocked_stop = sum("ec2 stop-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines())
    status, payload = request_json(
        server.base_url, "POST", "/providers/compute/instances/action", token="continuum-control-token",
        payload=dict(restart_request, action="stop", request_id="authz-provider-stop-dependency-01"),
    )
    assert_status(status, 409, "stopping a host with registered dependent services requires an approved maintenance plan")
    assert_true(sum("ec2 stop-instances" in line for line in aws_call_log.read_text(encoding="utf-8").splitlines()) == calls_before_blocked_stop,
                "a blocked stop must not invoke the provider CLI")

    backend.set_provider_health_status("/provider-health/service-aws", 503)
    backend.set_provider_health_sequence("/provider-health/service-aws", [200])
    service_recovery_job = submit_provider_job(
        server, "POST", "/providers/compute/instances/action", token="continuum-control-token",
        payload=dict(restart_request, request_id="authz-provider-post-service-failure-01"),
        label="provider restart is not successful while a dependent service fails to recover",
    )
    service_recovery_terminal = wait_for_provider_job(server, service_recovery_job["job_id"], token="continuum-control-token")
    assert_true(service_recovery_terminal.get("status") == "failed",
                "a provider-state success with an unhealthy dependent service must remain a failed job")
    service_recovery_data = service_recovery_terminal.get("result", {}).get("data", {})
    assert_true(service_recovery_data.get("provider_state_verified") is True
                and service_recovery_data.get("host_health") == "healthy"
                and service_recovery_data.get("dependent_service_health") == "failed",
                "the terminal result must distinguish verified provider state from failed service recovery")
    backend.set_provider_health_status("/provider-health/service-aws", 200)
    backend.set_provider_health_sequence("/provider-health/service-aws", [])

    aws_call_count_after_restart = len(aws_call_log.read_text(encoding="utf-8").splitlines())
    replay = submit_provider_job(
        server,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=restart_request,
        label="replaying an AWS request returns its existing job",
    )
    assert_true(replay.get("job_id") == restart_job.get("job_id"),
                "an idempotent retry must return the original provider job")
    assert_true(len(aws_call_log.read_text(encoding="utf-8").splitlines()) == aws_call_count_after_restart,
                "an idempotent retry must not invoke AWS a second time")

    case_normalised_replay = submit_provider_job(
        server,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=dict(restart_request, provider="AWS", action="RESTART"),
        label="case-normalised AWS retry returns its existing job",
    )
    assert_true(case_normalised_replay.get("job_id") == restart_job.get("job_id"),
                "provider and action casing must not bypass mutation idempotency")
    assert_true(len(aws_call_log.read_text(encoding="utf-8").splitlines()) == aws_call_count_after_restart,
                "case-normalised retries must not invoke AWS a second time")

    original_policy = policy_path.read_bytes()
    try:
        policy = json.loads(original_policy)
        policy["resources"][0]["host_health"]["id"] = "host-aws-revised-without-revision-bump"
        policy_path.write_text(json.dumps(policy), encoding="utf-8")
        policy_path.chmod(0o600)
        status, unchanged_revision_replay = request_json(
            server.base_url,
            "POST",
            "/providers/compute/instances/action",
            token="continuum-control-token",
            payload=restart_request,
        )
        assert_status(status, 409, "an unchanged revision label cannot conceal changed policy contents")
        assert_true(unchanged_revision_replay.get("success") is not True,
                    "changed policy contents must invalidate an idempotent replay even when the revision label is unchanged")
        assert_true(len(aws_call_log.read_text(encoding="utf-8").splitlines()) == aws_call_count_after_restart,
                    "a policy-content mismatch must not repeat the provider mutation")
    finally:
        policy_path.write_bytes(original_policy)
        policy_path.chmod(0o600)

    conflicting_restart = dict(restart_request, instance_id="i-1123456789abcdef0")
    status, _ = request_json(
        server.base_url,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=conflicting_restart,
    )
    assert_status(status, 409, "reusing an AWS idempotency key for different work is rejected")
    malformed_idempotency = dict(restart_request, request_id=123)
    status, _ = request_json(
        server.base_url,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=malformed_idempotency,
    )
    assert_status(status, 400, "non-string provider idempotency fields are rejected")
    calls_before_oversized_request = len(aws_call_log.read_text(encoding="utf-8").splitlines())
    status, _ = request_json(
        server.base_url,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=dict(restart_request, note="x" * (256 * 1024)),
    )
    assert_status(status, 413, "provider operation payloads above 256 KiB are rejected")
    assert_true(len(aws_call_log.read_text(encoding="utf-8").splitlines()) == calls_before_oversized_request,
                "an oversized provider operation must not launch a provider command")

    state_path = server.inventory_path.parent / "provider-compute-jobs.json"
    assert_true(state_path.exists(), "provider job state should be persisted beside the device inventory")
    assert_true(state_path.stat().st_mode & 0o777 == 0o600,
                "provider job history should be owner-readable only")
    durable_state = json.loads(state_path.read_text(encoding="utf-8"))
    assert_true(any(item.get("job_id") == restart_job["job_id"] for item in durable_state.get("jobs", [])),
                "completed provider jobs should survive process restarts")

    reload_environment = dict(server._provider_environment)
    # A copy, because the first server still runs and keeps its own file to itself.
    reloaded_state_path = state_path.with_name("provider-compute-reloaded.json")
    shutil.copy2(state_path, reloaded_state_path)
    reload_environment["NMC_PROVIDER_JOB_STATE_PATH"] = str(reloaded_state_path)
    restarted_server = NmcServerProcess(server._backend_base_url, provider_environment=reload_environment)
    try:
        restarted_server.start()
        reloaded_job = wait_for_provider_job(
            restarted_server,
            restart_job["job_id"],
            token="continuum-observe-token",
        )
        assert_true(reloaded_job.get("status") == "succeeded",
                    "a completed provider job should remain inspectable after a server restart")
    finally:
        restarted_server.stop()

    interrupted_job_id = "c" * 32
    interrupted_state_path = server.inventory_path.parent / "provider-compute-interrupted.json"
    interrupted_state_path.write_text(
        json.dumps(
            {
                "schema_version": 1,
                "updated_at_ms": int(time.time() * 1000),
                "jobs": [
                    {
                        "job_id": interrupted_job_id,
                        "operation": "action",
                        "provider": "aws",
                        "scope": "123456789012",
                        "idempotency_key": "authz-provider-interrupted-01",
                        "request_fingerprint": "0" * 64,
                        "status": "running",
                        "created_at_ms": int(time.time() * 1000),
                        "started_at_ms": int(time.time() * 1000),
                        "completed_at_ms": 0,
                        "result": {},
                    }
                ],
                "idempotency": [],
            }
        ),
        encoding="utf-8",
    )
    interrupted_state_path.chmod(0o600)
    recovery_environment = dict(server._provider_environment)
    recovery_environment["NMC_PROVIDER_JOB_STATE_PATH"] = str(interrupted_state_path)
    recovery_server = NmcServerProcess(server._backend_base_url, provider_environment=recovery_environment)
    try:
        recovery_server.start()
        recovered = wait_for_provider_job(
            recovery_server,
            interrupted_job_id,
            token="continuum-observe-token",
        )
        assert_true(recovered.get("status") == "outcome_unknown",
                    "a provider operation interrupted while running must be marked outcome-unknown, never replayed")
    finally:
        recovery_server.stop()

    call_count_before_delete_gate = len(aws_call_log.read_text(encoding="utf-8").splitlines())
    delete_request = dict(restart_request, action="delete", request_id="authz-provider-delete-0001")
    status, _ = request_json(
        server.base_url,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=delete_request,
    )
    assert_status(status, 423, "provider deletion requires its separate destructive-action gate")
    assert_true(
        "terminate-instances" not in aws_call_log.read_text(encoding="utf-8")
        and len(aws_call_log.read_text(encoding="utf-8").splitlines()) == call_count_before_delete_gate,
        "a disabled delete must not reach AWS",
    )

    created_spec = {
        "name": "authz-created-vm",
        "region": "eu-west-2",
        "health_profile": "authz-create-profile",
        "image_id": "ami-01234567",
        "instance_type": "t3.small",
        "subnet_id": "subnet-01234567",
        "security_group_ids": ["sg-01234567"],
    }
    create_job = submit_provider_job(
        server,
        "POST",
        "/providers/compute/instances/create",
        token="continuum-control-token",
        payload={
            "provider": "aws",
            "scope": "123456789012",
            "spec": created_spec,
            "idempotency_key": "authz-provider-create-0001",
        },
        label="AWS create is accepted as a background job",
    )
    create_terminal = wait_for_provider_job(server, create_job["job_id"], token="continuum-control-token")
    assert_true(create_terminal.get("status") == "succeeded", f"AWS create job failed: {create_terminal!r}")
    create_result = create_terminal.get("result", {}).get("data", {})
    assert_true(create_result.get("provider_state_verified") is True
                and create_result.get("host_health") == "healthy"
                and create_result.get("dependent_service_health") == "healthy"
                and create_result.get("dependency_preflight") == "passed",
                "provider creation must finish only after provider state and configured health checks pass")
    assert_true("ec2 run-instances" in aws_call_log.read_text(encoding="utf-8"),
                "AWS create must invoke the provider CLI operation")

    gcp_scope = "demo-project-123"
    gcp_inventory_job = submit_provider_job(
        server,
        "GET",
        f"/providers/compute/instances?provider=gcp&scope={gcp_scope}&region=europe-west2",
        token="continuum-observe-token",
        label="GCP inventory is accepted as a background job",
    )
    gcp_inventory = wait_for_provider_job(server, gcp_inventory_job["job_id"], token="continuum-observe-token")
    assert_true(gcp_inventory.get("status") == "succeeded", f"GCP inventory job failed: {gcp_inventory!r}")
    gcp_instances = gcp_inventory.get("result", {}).get("data", {}).get("instances", [])
    assert_true(len(gcp_instances) == 1 and gcp_instances[0].get("id") == "worker-01"
                and gcp_instances[0].get("zone") == "europe-west2-a",
                "GCP inventory should map project instances and zones")
    gcp_action_job = submit_provider_job(
        server,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload={
            "provider": "gcp",
            "scope": gcp_scope,
            "zone": "europe-west2-a",
            "instance_id": "worker-01",
            "action": "restart",
            "request_id": "authz-provider-gcp-restart-01",
        },
        label="GCP restart is accepted as a background job",
    )
    gcp_action = wait_for_provider_job(server, gcp_action_job["job_id"], token="continuum-control-token")
    assert_true(gcp_action.get("status") == "succeeded", f"GCP action job failed: {gcp_action!r}")
    assert_true(gcp_action.get("result", {}).get("data", {}).get("provider_state_verified") is True,
                "GCP lifecycle completion must include a provider-state check")

    azure_scope = "00000000-0000-0000-0000-000000000000"
    azure_id = f"/subscriptions/{azure_scope}/resourceGroups/rg-test/providers/Microsoft.Compute/virtualMachines/worker-az"
    azure_inventory_job = submit_provider_job(
        server,
        "GET",
        f"/providers/compute/instances?provider=azure&scope={azure_scope}&region=uksouth",
        token="continuum-observe-token",
        label="Azure inventory is accepted as a background job",
    )
    azure_inventory = wait_for_provider_job(server, azure_inventory_job["job_id"], token="continuum-observe-token")
    assert_true(azure_inventory.get("status") == "succeeded", f"Azure inventory job failed: {azure_inventory!r}")
    azure_instances = azure_inventory.get("result", {}).get("data", {}).get("instances", [])
    assert_true(len(azure_instances) == 1 and azure_instances[0].get("id") == azure_id,
                "Azure inventory should preserve the canonical resource identifier")
    azure_action_job = submit_provider_job(
        server,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload={
            "provider": "azure",
            "scope": azure_scope,
            "region": "uksouth",
            "instance_id": azure_id,
            "action": "restart",
            "request_id": "authz-provider-azure-restart-01",
        },
        label="Azure restart is accepted as a background job",
    )
    azure_action = wait_for_provider_job(server, azure_action_job["job_id"], token="continuum-control-token")
    assert_true(azure_action.get("status") == "succeeded", f"Azure action job failed: {azure_action!r}")
    assert_true(azure_action.get("result", {}).get("data", {}).get("provider_state_verified") is True,
                "Azure lifecycle completion must include a provider-state check")

    delay_flag = server._home_dir / "delay-provider-operations"
    sleepers_path = server._home_dir / "provider-cli-sleepers.txt"
    delay_flag.write_text("hold provider workers while checking queue bounds\n", encoding="utf-8")
    active_jobs: list[dict[str, Any]] = []
    for index in range(2):
        active_jobs.append(
            submit_provider_job(
                server,
                "POST",
                "/providers/compute/instances/action",
                token="continuum-control-token",
                payload=dict(restart_request, request_id=f"authz-provider-active-{index:04d}"),
                label=f"slow AWS worker {index} is accepted promptly",
            )
        )

    # Each worker must verify provider identity and inventory before reaching
    # the held lifecycle command; allow the slower self-hosted CI runner time
    # to start both process trees before concluding that execution is serial.
    sleep_deadline = time.monotonic() + 20
    while time.monotonic() < sleep_deadline:
        if sleepers_path.exists() and len(sleepers_path.read_text(encoding="utf-8").splitlines()) >= 2:
            break
        time.sleep(0.02)
    sleeper_count = len(sleepers_path.read_text(encoding="utf-8").splitlines()) if sleepers_path.exists() else 0
    assert_true(
        sleeper_count >= 2,
        "both provider workers should be occupied by the slow fixture; "
        f"delay_flag={delay_flag.exists()}, sleepers={sleeper_count}, "
        f"provider_calls={aws_call_log.read_text(encoding='utf-8').splitlines()[-12:]!r}",
    )
    for job in active_jobs:
        active_http_status, active_payload = request_json(
            server.base_url,
            "GET",
            f"/providers/compute/jobs/{job['job_id']}",
            token="continuum-control-token",
        )
        assert_status(active_http_status, 200, "active provider operation remains inspectable")
        active_status = active_payload.get("data", {})
        assert_true(active_status.get("status") == "running",
                    f"accepted provider worker entered an unexpected state: {active_status!r}")

    health_status, health_payload = request_json(server.base_url, "GET", "/health")
    assert_status(health_status, 200, "health stays responsive while provider workers are occupied")
    assert_true(health_payload.get("success") is True, "health response remains valid during provider work")

    queued_jobs: list[dict[str, Any]] = []
    for index in range(32):
        queued_jobs.append(
            submit_provider_job(
                server,
                "POST",
                "/providers/compute/instances/action",
                token="continuum-control-token",
                payload=dict(restart_request, request_id=f"authz-provider-queued-{index:04d}"),
                label=f"bounded provider queue item {index}",
            )
        )
    overflow = dict(restart_request, request_id="authz-provider-overflow-0001")
    overflow_status, _ = request_json(
        server.base_url,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=overflow,
    )
    assert_status(overflow_status, 429, "provider queue rejects work beyond its configured bound")

    delay_flag.unlink()
    for job in active_jobs + queued_jobs:
        terminal = wait_for_provider_job(server, job["job_id"], token="continuum-control-token")
        assert_true(terminal.get("status") == "succeeded",
                    f"accepted bounded-queue operation should finish successfully: {terminal!r}")

    status, _ = request_json(
        server.base_url,
        "POST",
        "/providers/compute/instances/action",
        token="continuum-control-token",
        payload=dict(restart_request, instance_id="i-0123456789abcdef0;touch"),
    )
    assert_status(status, 400, "provider identifiers reject shell-style input")

    status, _ = request_json(
        server.base_url,
        "POST",
        "/vm/create",
        token="continuum-control-token",
        payload={"name": "legacy-fake-vm"},
    )
    assert_status(status, 410, "legacy in-memory VM create no longer reports provider success")


def test_redfish_event_subscription(server: NmcServerProcess, redfish: RedfishBmcMock) -> None:
    inventory_path = server.inventory_path
    original = inventory_path.read_bytes()
    try:
        redfish.select_profile("hp_ilo")
        inv = json.loads(original)
        controller = inv["controllers"][0]
        controller.update({"endpoint": redfish.base_url, "tls_ca_file": str(redfish.ca_file),
            "vendor_profile": "hp_ilo", "event_push_enabled": True, "event_push_token_env": "NMC_TEST_BMC_EVENTS"})
        inv["devices"][0]["controller_target"] = "1"
        inventory_path.write_text(json.dumps(inv), encoding="utf-8")
        request = {"controller_id": controller["id"], "request_id": "authz-events-1", "change_id": "authz-events-1",
            "reason": "Isolated event subscription regression", "expected_inventory_revision": inv["revision"]}
        route = "/devices/controllers/event-subscriptions"
        before = sum(method == "POST" for method, _ in redfish.records())
        status, _ = request_json(server.base_url, "POST", route, token="continuum-observe-token", payload=request)
        assert_status(status, 403, "observer must not configure event delivery")
        status, _ = request_json(server.base_url, "POST", route, token="continuum-control-token", payload={**request, "expected_inventory_revision": "other"})
        assert_status(status, 409, "inventory drift blocks subscription")
        redfish._event_service_enabled = False
        status, _ = request_json(server.base_url, "POST", route, token="continuum-control-token", payload=request)
        assert_status(status, 422, "disabled EventService must not be enabled as a side effect")
        redfish._event_service_enabled = True
        status, payload = request_json(server.base_url, "POST", route, token="continuum-control-token", payload=request)
        assert_status(status, 200, "operator configured callback should be enrolled")
        assert_true(payload.get("data", {}).get("delivery_validated") is False, "creation is not delivery validation")
        assert_true("isolated-test-event-token" not in json.dumps(payload), "response must redact event credential")
        status, _ = request_json(server.base_url, "POST", route, token="continuum-control-token", payload=request)
        assert_status(status, 200, "repeated request must reconcile existing subscription")
        after = sum(method == "POST" for method, _ in redfish.records())
        assert_true(after == before + 1, "repeated or rejected requests must not create extra subscriptions")
        subscription = next(iter(redfish._subscriptions.values()))
        assert_true(subscription["Destination"] == "https://continuum-events.example.test/events/" + controller["id"], "callback must come from operator configuration")
        subscription["Destination"] = "https://unexpected.example.test/events"
        status, _ = request_json(server.base_url, "POST", route, token="continuum-control-token", payload={**request, "request_id": "authz-events-2"})
        assert_status(status, 409, "existing subscription destination drift requires investigation")
        audit = (server._home_dir / ".nmc" / "device-actions.jsonl").read_text(encoding="utf-8")
        assert_true("isolated-test-event-token" not in audit, "audit must not contain event credentials")
    finally:
        redfish._subscriptions.clear()
        redfish._event_service_enabled = True
        inventory_path.write_bytes(original)


def test_redfish_vendor_diagnostics(server: NmcServerProcess, redfish: RedfishBmcMock) -> None:
    assert_true(server.inventory_path is not None, "integration server should expose its active device inventory")
    inventory_path = server.inventory_path
    original_inventory = json.loads(inventory_path.read_text(encoding="utf-8"))
    try:
        for profile_name, sample in redfish.PROFILES.items():
            redfish.select_profile(profile_name)
            inventory = json.loads(json.dumps(original_inventory))
            inventory["devices"][0]["controller_target"] = sample["target"]
            inventory["controllers"][0].update(
                {
                    "endpoint": redfish.base_url,
                    "tls_ca_file": str(redfish.ca_file),
                    "vendor_profile": profile_name,
                }
            )
            inventory_path.write_text(json.dumps(inventory), encoding="utf-8")

            status, payload = request_json(
                server.base_url,
                "GET",
                "/devices/controllers/diagnostics?controller_id=authz-bmc",
                token="continuum-observe-token",
            )
            assert_status(status, 200, f"{profile_name} Redfish diagnostics")
            data = payload.get("data", {})
            assert_true(data.get("vendor_profile") == profile_name, f"{profile_name} inventory profile should be reported")
            assert_true(data.get("detected_vendor") == profile_name, f"{profile_name} should be identified from Redfish data")
            assert_true(data.get("redfish_version") == "1.15.0", "service-root Redfish version should be exposed")
            assert_true(data.get("managers_available") is True, "BMC manager links should be discovered from the service root")
            managers = data.get("managers", [])
            assert_true(len(managers) == 1, f"{profile_name} should expose the linked BMC manager")
            assert_true(managers[0].get("firmware_version") == sample["firmware"], f"{profile_name} firmware should be reported")
            assert_true(managers[0].get("model") == sample["product"], f"{profile_name} manager model should be reported")
            assert_true(data.get("event_service", {}).get("push_supported") is True, "advertised Redfish EventService must be detected")
            assert_true(data.get("logs", [{}])[0].get("available") is True, "advertised log service must be collected")
            assert_true("do-not-project-secret-message" not in json.dumps(data), "raw Redfish log messages must not leak into diagnostics")
            systems = data.get("systems", [])
            assert_true(len(systems) == 1 and systems[0].get("id") == sample["target"], f"{profile_name} system IDs should follow advertised links")
            assert_true(systems[0].get("reset_types") == ["GracefulRestart", "PowerCycle"], "advertised reset capabilities should be reported")
            records = redfish.records()
            assert_true(records and all(method == "GET" for method, _ in records), "read-only vendor diagnostics must issue GET requests only")
            assert_true(all(path.startswith("/redfish/v1/") for _, path in records), "Redfish traversal must stay on validated local service paths")

        redfish.select_profile("hp_ilo")
        redfish.enable_unsafe_systems_link()
        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_status(status, 502, "untrusted Redfish resource link")
        assert_true(payload.get("error", {}).get("code") == "redfish_response_invalid", "unsafe Redfish links must fail closed")
        assert_true(redfish.records() == [("GET", "/redfish/v1/")], "Continuum must not follow an absolute external Redfish link")

        inventory = json.loads(json.dumps(original_inventory))
        inventory["controllers"][0].update({"endpoint": redfish.base_url, "vendor_profile": "hp_ilo"})
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        redfish.select_profile("hp_ilo")
        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_status(status, 502, "untrusted BMC certificate")
        assert_true(payload.get("error", {}).get("code") == "redfish_unavailable", "untrusted certificates must not be bypassed")

        inventory["controllers"][0]["vendor_profile"] = "unsupported_vendor"
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/inventory",
            token="continuum-observe-token",
        )
        assert_status(status, 503, "unsupported BMC vendor profile")
        assert_true(payload.get("error", {}).get("code") == "device_inventory_unavailable", "unknown vendor profiles must invalidate the inventory")
    finally:
        inventory_path.write_text(json.dumps(original_inventory), encoding="utf-8")


def test_redfish_vendor_actions(backend_base_url: str, redfish: RedfishBmcMock) -> None:
    # Neither gate is set: all Redfish profiles must inherit the enabled default.
    server = NmcServerProcess(backend_base_url)
    server.start()
    try:
        assert_true(server.inventory_path is not None, "action integration server should expose its device inventory")
        inventory_path = server.inventory_path
        original_inventory = json.loads(inventory_path.read_text(encoding="utf-8"))
        try:
            for index, (profile_name, sample) in enumerate(redfish.PROFILES.items(), start=1):
                redfish.select_profile(profile_name)
                redfish.set_reset_capabilities(["GracefulRestart", "PowerCycle"])
                inventory = json.loads(json.dumps(original_inventory))
                inventory["devices"][0]["controller_target"] = sample["target"]
                inventory["controllers"][0].update(
                    {
                        "endpoint": redfish.base_url,
                        "tls_ca_file": str(redfish.ca_file),
                        "vendor_profile": profile_name,
                    }
                )
                inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
                reset_path = f"/redfish/v1/Systems/{sample['target']}/Actions/ComputerSystem.Reset"
                action_payload = {
                    "controller_id": "authz-bmc",
                    "device_id": "authz-device",
                    "action": "warm_restart",
                    "request_id": f"redfish-vendor-action-{index:04d}",
                    "change_id": f"REDFISH-TEST-{index}",
                    "reason": "Exercise Redfish vendor link resolution against an HTTPS mock.",
                    "expected_inventory_revision": "authz-device-inventory-v1",
                    "preflight": {
                        "observed_at_unix_ms": int(time.time() * 1000),
                        "inventory_revision": "authz-device-inventory-v1",
                        "dependency_graph_revision": "authz-dependency-graph-v1",
                        "expected_power_state": "On",
                        "target_identity_verified": True,
                        "dependencies_healthy": True,
                        "dependents_known": True,
                        "affected_services_healthy": True,
                        "monitoring_healthy": True,
                        "affected_services": ["authz-test-service"],
                        "dependency_ids": [],
                    },
                }
                status, payload = request_json(
                    server.base_url,
                    "POST",
                    "/devices/controllers/actions",
                    token="continuum-control-token",
                    payload=action_payload,
                )
                assert_true(status == 200, f"{profile_name} mock Redfish warm restart expected HTTP 200, got {status}: {payload}")
                assert_true(payload.get("success") is True and payload.get("data", {}).get("verified") is True,
                            f"{profile_name} Redfish action should be verified")
                action_records = redfish.records()
                assert_true(action_records.count(("POST", reset_path)) == 1,
                            f"{profile_name} should post to its advertised reset action path")
                assert_true(all(path.startswith("/redfish/v1/") for _, path in action_records),
                            f"{profile_name} action traversal must remain within validated Redfish paths")

            redfish.select_profile("dell_idrac")
            redfish.set_reset_capabilities(["On"])
            inventory = json.loads(json.dumps(original_inventory))
            inventory["devices"][0]["controller_target"] = redfish.PROFILES["dell_idrac"]["target"]
            inventory["controllers"][0].update(
                {
                    "endpoint": redfish.base_url,
                    "tls_ca_file": str(redfish.ca_file),
                    "vendor_profile": "dell_idrac",
                }
            )
            inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
            unsupported_payload = {
                "controller_id": "authz-bmc",
                "device_id": "authz-device",
                "action": "warm_restart",
                "request_id": "redfish-unsupported-reset-0001",
                "change_id": "REDFISH-TEST-CAPABILITY",
                "reason": "Verify unsupported reset types fail before contacting the BMC.",
                "expected_inventory_revision": "authz-device-inventory-v1",
                "preflight": {
                    "observed_at_unix_ms": int(time.time() * 1000),
                    "inventory_revision": "authz-device-inventory-v1",
                    "dependency_graph_revision": "authz-dependency-graph-v1",
                    "expected_power_state": "On",
                    "target_identity_verified": True,
                    "dependencies_healthy": True,
                    "dependents_known": True,
                    "affected_services_healthy": True,
                    "monitoring_healthy": True,
                    "affected_services": ["authz-test-service"],
                    "dependency_ids": [],
                },
            }
            status, payload = request_json(
                server.base_url,
                "POST",
                "/devices/controllers/actions",
                token="continuum-control-token",
                payload=unsupported_payload,
            )
            assert_status(status, 502, "unsupported Redfish reset capability")
            assert_true(payload.get("error", {}).get("code") == "controller_action_failed",
                        "unsupported reset types must be rejected")
            assert_true(all(method == "GET" for method, _ in redfish.records()),
                        "Continuum must not post a reset when the BMC does not advertise GracefulRestart")
        finally:
            inventory_path.write_text(json.dumps(original_inventory), encoding="utf-8")
    finally:
        server.stop()


def build_controller_action_payload(
    action: str,
    *,
    request_id: str,
    change_id: str,
    expected_power_state: str,
) -> dict[str, Any]:
    return {
        "controller_id": "authz-bmc",
        "device_id": "authz-device",
        "action": action,
        "request_id": request_id,
        "change_id": change_id,
        "reason": "Exercise the isolated controller protocol mock.",
        "expected_inventory_revision": "authz-device-inventory-v1",
        "preflight": {
            "observed_at_unix_ms": int(time.time() * 1000),
            "inventory_revision": "authz-device-inventory-v1",
            "dependency_graph_revision": "authz-dependency-graph-v1",
            "expected_power_state": expected_power_state,
            "target_identity_verified": True,
            "dependencies_healthy": True,
            "dependents_known": True,
            "affected_services_healthy": True,
            "monitoring_healthy": True,
            "affected_services": ["authz-test-service"],
            "dependency_ids": [],
        },
    }


def test_global_controller_power_gate_can_be_explicitly_disabled(backend_base_url: str) -> None:
    server = NmcServerProcess(backend_base_url, device_power_control_enabled=False)
    server.start()
    try:
        status, payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=build_controller_action_payload(
                "warm_restart",
                request_id="global-power-gate-disabled-0001",
                change_id="GLOBAL-POWER-GATE-TEST",
                expected_power_state="On",
            ),
        )
        assert_status(status, 423, "explicit global power-control opt-out")
        assert_true(
            payload.get("error", {}).get("code") == "controller_actions_disabled",
            "an explicit global false must reject controller actions before hardware contact",
        )
        recovery_payload = build_controller_action_payload(
            "cold_restart",
            request_id="global-power-gate-disabled-recovery-0001",
            change_id="GLOBAL-POWER-GATE-RECOVERY-TEST",
            expected_power_state="On",
        )
        recovery_payload["preflight"]["affected_services_healthy"] = False
        recovery_payload["preflight"]["outage_recovery"] = {
            "outage_id": "authz-test-outage-0001",
            "affected_services": [
                {
                    "service": "authz-test-service",
                    "state": "unavailable",
                    "observed_at_unix_ms": int(time.time() * 1000),
                    "source": "host_probe",
                    "reference": "test evidence: host unreachable",
                }
            ],
        }
        recovery_status, recovery_response = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=recovery_payload,
        )
        assert_status(recovery_status, 423, "outage recovery must retain the global power-control gate")
        assert_true(
            recovery_response.get("error", {}).get("code") == "controller_actions_disabled",
            "an outage-recovery record must not override an explicit global power-control opt-out",
        )
    finally:
        server.stop()


def test_ipmi_diagnostics_and_actions(backend_base_url: str) -> None:
    mock_dir = tempfile.TemporaryDirectory(prefix="nmc-ipmi-mock-")
    mock_home = pathlib.Path(mock_dir.name)
    executable, state_path, calls_path = write_mock_ipmitool(mock_home)
    server = NmcServerProcess(
        backend_base_url,
        device_management_environment={"NMC_IPMITOOL_PATH": str(executable)},
    )
    try:
        server.start()
        assert_true(server.inventory_path is not None, "IPMI integration server should expose its inventory")
        inventory_path = server.inventory_path
        original_inventory = json.loads(inventory_path.read_text(encoding="utf-8"))
        inventory = json.loads(json.dumps(original_inventory))
        inventory["controllers"][0].update(
            {"protocol": "ipmi", "endpoint": "127.0.0.1"}
        )
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        inventory_path.chmod(0o600)

        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_true(status == 200,
                    f"IPMI mock diagnostics expected HTTP 200, got {status}: {payload.get('error')}")
        diagnostics = payload.get("data", {})
        assert_true("System Power : on" in diagnostics.get("chassis_status", ""),
                    "IPMI chassis state should be collected")
        assert_true(diagnostics.get("sensors", {}).get("available") is True,
                    "IPMI sensor diagnostics should be available")
        assert_true(diagnostics.get("system_event_log", {}).get("available") is True,
                    "IPMI SEL diagnostics should be available")
        assert_true(diagnostics.get("system_event_log", {}).get("info_available") is True,
                    "IPMI SEL capacity must be observable independently of event-list output")

        actions = [
            ("warm_restart", "On", "ipmi-warm-restart-0001"),
            ("power_off", "On", "ipmi-power-off-0001"),
        ]
        for action_index, (action, expected_state, request_id) in enumerate(actions):
            action_request = build_controller_action_payload(
                action,
                request_id=request_id,
                change_id=f"IPMI-{request_id}",
                expected_power_state=expected_state,
            )
            action_status, action_payload = request_json(
                server.base_url,
                "POST",
                "/devices/controllers/actions",
                token="continuum-control-token",
                payload=action_request,
            )
            assert_status(action_status, 200, f"IPMI {action}")
            assert_true(action_payload.get("data", {}).get("verified") is True,
                        f"IPMI {action} must verify the resulting chassis state")
            if action_index == 0:
                calls_after_action = calls_path.read_text(encoding="utf-8").splitlines()
                replay_status, replay_payload = request_json(
                    server.base_url,
                    "POST",
                    "/devices/controllers/actions",
                    token="continuum-control-token",
                    payload=action_request,
                )
                assert_status(replay_status, 200, "IPMI exact idempotent replay")
                assert_true(replay_payload == action_payload,
                            "an exact controller-action retry should return the original response")
                assert_true(calls_path.read_text(encoding="utf-8").splitlines() == calls_after_action,
                            "an exact controller-action retry must not contact the BMC again")

                changed_intent = dict(action_request)
                changed_intent["action"] = "power_off"
                changed_status, changed_payload = request_json(
                    server.base_url,
                    "POST",
                    "/devices/controllers/actions",
                    token="continuum-control-token",
                    payload=changed_intent,
                )
                assert_status(changed_status, 409, "IPMI request id reused for changed intent")
                assert_true(changed_payload.get("error", {}).get("code") == "controller_action_idempotency_conflict",
                            "changed controller-action intent must return a clear idempotency conflict")
                assert_true(calls_path.read_text(encoding="utf-8").splitlines() == calls_after_action,
                            "changed intent with an existing request id must be rejected before contacting the BMC")

        state_after_power_off = state_path.read_text(encoding="utf-8").strip()
        assert_true(state_after_power_off == "off", "IPMI power-off should change only the mock chassis state")
        calls_before_mismatch = calls_path.read_text(encoding="utf-8").splitlines()
        mismatch_status, mismatch_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=build_controller_action_payload(
                "warm_restart",
                request_id="ipmi-state-mismatch-0001",
                change_id="IPMI-STATE-MISMATCH",
                expected_power_state="On",
            ),
        )
        assert_status(mismatch_status, 502, "IPMI actual state must match preflight evidence")
        assert_true(mismatch_payload.get("error", {}).get("code") == "controller_action_failed",
                    "a mismatched IPMI state must fail the action")
        calls_after_mismatch = calls_path.read_text(encoding="utf-8").splitlines()
        assert_true(len(calls_after_mismatch) == len(calls_before_mismatch) + 1,
                    "state mismatch should perform one status query and no IPMI mutation")

        for action, expected_state, request_id in [
            ("power_on", "Off", "ipmi-power-on-0001"),
            ("cold_restart", "On", "ipmi-cold-restart-0001"),
        ]:
            action_status, action_payload = request_json(
                server.base_url,
                "POST",
                "/devices/controllers/actions",
                token="continuum-control-token",
                payload=build_controller_action_payload(
                    action,
                    request_id=request_id,
                    change_id=f"IPMI-{request_id}",
                    expected_power_state=expected_state,
                ),
            )
            assert_status(action_status, 200, f"IPMI {action}")
            assert_true(action_payload.get("data", {}).get("verified") is True,
                        f"IPMI {action} must verify the resulting chassis state")

        recorded_calls = calls_path.read_text(encoding="utf-8").splitlines()
        assert_true(recorded_calls and all("PASSWORD_PRESENT=1" in line for line in recorded_calls),
                    "IPMI password must reach the child only through its environment")
        assert_true(all("-I lanplus -H 127.0.0.1 -U test-bmc-user -E" in line for line in recorded_calls),
                    "IPMI must use the fixed LANplus argument vector and exact registered target")
        assert_true("test-bmc-password" not in "\n".join(recorded_calls),
                    "IPMI password must never appear in child argv or diagnostic logs")
        assert_true(sum("chassis power reset" in line for line in recorded_calls) == 1,
                    "only the requested warm restart may issue an IPMI reset")
        assert_true(sum("chassis power off" in line for line in recorded_calls) == 1
                    and sum("chassis power on" in line for line in recorded_calls) == 1
                    and sum("chassis power cycle" in line for line in recorded_calls) == 1,
                    "IPMI power-on, power-off and cold-restart commands must map to fixed argv")

        recovery_request = build_controller_action_payload(
            "cold_restart",
            request_id="ipmi-outage-recovery-0001",
            change_id="IPMI-OUTAGE-RECOVERY-1",
            expected_power_state="On",
        )
        recovery_preflight = recovery_request["preflight"]
        recovery_preflight["affected_services_healthy"] = False
        recovery_preflight["outage_recovery"] = {
            "outage_id": "IPMI-QC00-OUTAGE-20261011",
            "affected_services": [
                {
                    "service": "authz-test-service",
                    "state": "unavailable",
                    "observed_at_unix_ms": int(time.time() * 1000),
                    "source": "host_probe",
                    "reference": "test evidence: host unreachable over SSH",
                }
            ],
        }
        partial_recovery = json.loads(json.dumps(recovery_request))
        partial_recovery["preflight"]["outage_recovery"]["affected_services"] = []
        calls_before_recovery = calls_path.read_text(encoding="utf-8").splitlines()
        partial_status, partial_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=partial_recovery,
        )
        assert_status(partial_status, 409, "incomplete affected-service outage evidence")
        assert_true(partial_payload.get("error", {}).get("code") == "controller_preflight_blocked",
                    "incomplete outage evidence must block recovery")
        assert_true(calls_path.read_text(encoding="utf-8").splitlines() == calls_before_recovery,
                    "an invalid outage record must fail before BMC contact")

        recovery_status, recovery_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=recovery_request,
        )
        assert_status(recovery_status, 200, "IPMI restart with a complete existing-outage record")
        assert_true(recovery_payload.get("data", {}).get("verified") is True,
                    "an outage-recovery restart must still verify the BMC power state")
        recovery_calls = calls_path.read_text(encoding="utf-8").splitlines()
        assert_true(sum("chassis power cycle" in line for line in recovery_calls) == 2,
                    "the complete outage-recovery record should issue exactly one additional cold restart")
        audit_path = server._home_dir / ".nmc" / "device-actions.jsonl"
        audit_records = [json.loads(line) for line in audit_path.read_text(encoding="utf-8").splitlines()]
        recovery_intent = next(
            record for record in audit_records
            if record.get("request_id") == "ipmi-outage-recovery-0001" and record.get("phase") == "intent"
        )
        assert_true(
            recovery_intent.get("outage_recovery", {}).get("outage_id") == "IPMI-QC00-OUTAGE-20261011"
            and recovery_intent.get("outage_recovery", {}).get("affected_services", [])[0].get("state") == "unavailable",
            "the durable intent must preserve the outage identifier and each affected-service state",
        )

        inventory_document = json.loads(inventory_path.read_text(encoding="utf-8"))
        inventory_document["dependency_graph_revision"] = "authz-dependency-graph-v2"
        inventory_document["devices"][0]["depends_on"] = ["authz-parent"]
        inventory_document["devices"].append(
            {
                "id": "authz-parent",
                "kind": "platform_device",
                "services": [],
                "depends_on": [],
                "affected_services": [],
                "addresses": [],
                "mac_addresses": [],
                "dhcp_client_ids": [],
            }
        )
        inventory_path.write_text(json.dumps(inventory_document), encoding="utf-8")
        inventory_path.chmod(0o600)
        host_recovery_request = build_controller_action_payload(
            "warm_restart",
            request_id="ipmi-host-recovery-0001",
            change_id="IPMI-HOST-RECOVERY-1",
            expected_power_state="On",
        )
        host_recovery_preflight = host_recovery_request["preflight"]
        host_recovery_preflight["affected_services_healthy"] = False
        host_recovery_preflight["dependency_graph_revision"] = "authz-dependency-graph-v2"
        host_recovery_preflight["dependency_ids"] = ["authz-parent"]
        observed_at = int(time.time() * 1000)
        host_recovery_preflight["host_recovery"] = {
            "outage_id": "IPMI-QC00-DEGRADED-20261011",
            "target": {
                "device_id": "authz-device",
                "state": "unreachable",
                "observed_at_unix_ms": observed_at,
                "source": "host_probe",
                "reference": "test evidence: host unreachable over SSH",
            },
            "hosted_services": [
                {
                    "service": "authz-test-service",
                    "state": "unavailable",
                    "observed_at_unix_ms": observed_at,
                    "source": "host_probe",
                    "reference": "test evidence: hosted service unavailable with target",
                }
            ],
            "dependencies": [
                {
                    "dependency_id": "authz-parent",
                    "state": "healthy",
                    "observed_at_unix_ms": observed_at,
                    "source": "continuum_mock",
                    "reference": "test evidence: configured prerequisite healthy",
                }
            ],
            "monitoring": {
                "state": "healthy",
                "observed_at_unix_ms": observed_at,
                "source": "continuum_mock",
                "reference": "test evidence: independent monitoring endpoint healthy",
            },
        }
        incomplete_host_recovery = json.loads(json.dumps(host_recovery_request))
        incomplete_host_recovery["preflight"]["host_recovery"]["hosted_services"] = []
        calls_before_host_recovery = calls_path.read_text(encoding="utf-8").splitlines()
        incomplete_status, incomplete_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=incomplete_host_recovery,
        )
        assert_status(incomplete_status, 409, "incomplete hosted-service recovery evidence")
        assert_true(incomplete_payload.get("error", {}).get("code") == "controller_preflight_blocked",
                    "incomplete host recovery evidence must block the action")
        assert_true(calls_path.read_text(encoding="utf-8").splitlines() == calls_before_host_recovery,
                    "incomplete host recovery evidence must fail before BMC contact")

        missing_dependency = json.loads(json.dumps(host_recovery_request))
        missing_dependency["request_id"] = "ipmi-host-recovery-missing-dependency-0001"
        missing_dependency["preflight"]["host_recovery"]["dependencies"] = []
        missing_dependency_status, missing_dependency_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=missing_dependency,
        )
        assert_status(missing_dependency_status, 409, "missing host recovery dependency evidence")
        assert_true(missing_dependency_payload.get("error", {}).get("code") == "controller_preflight_blocked",
                    "host recovery without every healthy dependency must be blocked")
        assert_true(calls_path.read_text(encoding="utf-8").splitlines() == calls_before_host_recovery,
                    "missing dependency evidence must fail before BMC contact")

        # A fresh prior controller action must fence fallback recovery even
        # when another caller invents a different request/outage identity.
        cooldown_status, cooldown_payload = request_json(
            server.base_url, "POST", "/devices/controllers/actions",
            token="continuum-control-token", payload=host_recovery_request,
        )
        assert_status(cooldown_status, 409, "cross-request host recovery cooldown")
        assert_true(cooldown_payload.get("error", {}).get("code") == "host_recovery_history_blocked",
                    "independent recovery must consult the durable controller history")
        assert_true(calls_path.read_text(encoding="utf-8").splitlines() == calls_before_host_recovery,
                    "cooldown must suppress BMC contact")
        # Advance only the mock action history; fresh observation timestamps stay current.
        old_records = [json.loads(line) for line in audit_path.read_text(encoding="utf-8").splitlines()]
        for record in old_records:
            record["started_at_unix_ms"] = int(time.time() * 1000) - 7200000
        audit_path.write_text("".join(json.dumps(record) + "\n" for record in old_records), encoding="utf-8")

        host_recovery_status, host_recovery_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=host_recovery_request,
        )
        assert_status(host_recovery_status, 200, "host recovery with complete hosted-service and dependency evidence")
        assert_true(host_recovery_payload.get("data", {}).get("verified") is True,
                    "a host recovery restart must still verify the BMC power state")
        host_recovery_calls = calls_path.read_text(encoding="utf-8").splitlines()
        assert_true(sum("chassis power reset" in line for line in host_recovery_calls) == 2,
                    "a verified host recovery should issue exactly one additional warm restart")
        audit_records = [json.loads(line) for line in audit_path.read_text(encoding="utf-8").splitlines()]
        host_recovery_intent = next(
            record for record in audit_records
            if record.get("request_id") == "ipmi-host-recovery-0001" and record.get("phase") == "intent"
        )
        assert_true(
            host_recovery_intent.get("host_recovery", {}).get("target", {}).get("state") == "unreachable"
            and host_recovery_intent.get("host_recovery", {}).get("hosted_services", [])[0].get("state") == "unavailable"
            and host_recovery_intent.get("host_recovery", {}).get("monitoring", {}).get("state") == "healthy",
            "the durable intent must retain the verified target, hosted-service and monitoring evidence",
        )

        # Reusing an outage with a new request is not a second recovery decision.
        duplicate_outage = json.loads(json.dumps(host_recovery_request))
        duplicate_outage["request_id"] = "ipmi-duplicate-outage-0001"
        cooldown_status, _ = request_json(server.base_url, "POST", "/devices/controllers/actions",
            token="continuum-control-token", payload=duplicate_outage)
        assert_status(cooldown_status, 409, "a second reset is blocked across request IDs")
        old_records = [json.loads(line) for line in audit_path.read_text(encoding="utf-8").splitlines()]
        for record in old_records:
            record["started_at_unix_ms"] = int(time.time() * 1000) - 7200000
        audit_path.write_text("".join(json.dumps(record) + "\n" for record in old_records), encoding="utf-8")
        duplicate_status, _ = request_json(server.base_url, "POST", "/devices/controllers/actions",
            token="continuum-control-token", payload=duplicate_outage)
        assert_status(duplicate_status, 409, "the same outage remains fenced beyond cooldown")

        monitoring_outage_request = json.loads(json.dumps(host_recovery_request))
        monitoring_outage_request["request_id"] = "ipmi-host-recovery-monitor-down-0001"
        monitoring_outage_request["change_id"] = "IPMI-HOST-RECOVERY-MONITOR-DOWN-1"
        monitoring_outage_preflight = monitoring_outage_request["preflight"]
        monitoring_outage_preflight["monitoring_healthy"] = False
        monitoring_outage_observed_at = int(time.time() * 1000)
        monitoring_outage_preflight["observed_at_unix_ms"] = monitoring_outage_observed_at
        monitoring_outage_evidence = monitoring_outage_preflight["host_recovery"]
        monitoring_outage_evidence["outage_id"] = "IPMI-QC00-DIFFERENT-OUTAGE-20261013"
        monitoring_outage_evidence["target"]["observed_at_unix_ms"] = monitoring_outage_observed_at
        for evidence_list in ("hosted_services", "dependencies"):
            for observation in monitoring_outage_evidence[evidence_list]:
                observation["observed_at_unix_ms"] = monitoring_outage_observed_at
        monitoring_outage_evidence["monitoring"] = {
            "state": "unavailable",
            "observed_at_unix_ms": monitoring_outage_observed_at,
            "source": "independent_monitoring_probe",
            "reference": "test evidence: monitoring endpoints unavailable",
        }
        monitoring_unavailable_status, monitoring_unavailable_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=monitoring_outage_request,
        )
        assert_status(monitoring_unavailable_status, 200,
                      "host recovery with complete outage evidence and unavailable monitoring")
        assert_true(monitoring_unavailable_payload.get("data", {}).get("verified") is True,
                    "monitoring outage recovery must still verify the BMC power state")
        monitoring_unavailable_calls = calls_path.read_text(encoding="utf-8").splitlines()
        assert_true(sum("chassis power reset" in line for line in monitoring_unavailable_calls) == 3,
                    "monitoring outage recovery must issue exactly one guarded warm restart")

        inconsistent_monitoring_request = json.loads(json.dumps(monitoring_outage_request))
        inconsistent_monitoring_request["request_id"] = "ipmi-host-recovery-monitor-flag-0001"
        inconsistent_monitoring_request["change_id"] = "IPMI-HOST-RECOVERY-MONITOR-FLAG-1"
        inconsistent_monitoring_request["preflight"]["monitoring_healthy"] = True
        calls_before_inconsistent_monitoring = calls_path.read_text(encoding="utf-8").splitlines()
        inconsistent_monitoring_status, inconsistent_monitoring_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=inconsistent_monitoring_request,
        )
        assert_status(inconsistent_monitoring_status, 409, "inconsistent monitoring health assertion")
        assert_true(inconsistent_monitoring_payload.get("error", {}).get("code") == "controller_preflight_blocked",
                    "an unavailable monitoring observation must match monitoring_healthy=false")
        assert_true(calls_path.read_text(encoding="utf-8").splitlines() == calls_before_inconsistent_monitoring,
                    "inconsistent monitoring evidence must fail before BMC contact")

        audit_records = [json.loads(line) for line in audit_path.read_text(encoding="utf-8").splitlines()]
        monitoring_outage_intent = next(
            record for record in audit_records
            if record.get("request_id") == "ipmi-host-recovery-monitor-down-0001"
            and record.get("phase") == "intent"
        )
        assert_true(
            monitoring_outage_intent.get("host_recovery", {}).get("monitoring", {}).get("state") == "unavailable",
            "the durable intent must distinguish an evidenced monitoring outage",
        )
        calls_before_history = calls_path.read_text(encoding="utf-8")
        status, _ = request_json(server.base_url, "GET", "/devices/recovery-history")
        assert_status(status, 401, "recovery history requires authentication")
        status, _ = request_json(server.base_url, "GET", "/devices/recovery-history", token="continuum-request-only-token")
        assert_status(status, 403, "host recovery history requires Continuum observation scope")
        status, history = request_json(server.base_url, "GET", "/devices/recovery-history", token="continuum-observe-token")
        assert_status(status, 200, "Conductor can read warm-restart history independently of host action policy")
        entries = history["data"]["entries"]
        assert_true(any(entry["request_id"] == "ipmi-host-recovery-0001" and entry["phase"] == "complete" for entry in entries),
                    "startup review must discover independently recorded warm restarts")
        assert_true(all(entry["action"] in {"warm_restart", "cold_restart"} for entry in entries), "history must contain scoped reset episodes")
        assert_true(calls_path.read_text(encoding="utf-8") == calls_before_history, "history reads must not contact the BMC")
        audit_backup = audit_path.read_text(encoding="utf-8")
        audit_path.write_text(audit_backup + "invalid-json\n", encoding="utf-8")
        status, _ = request_json(server.base_url, "GET", "/devices/recovery-history", token="continuum-observe-token")
        assert_status(status, 503, "missing/corrupt history is an evidence gap, never a clean review")
        audit_path.write_text(audit_backup, encoding="utf-8")

        # Catch-up includes cold resets and independent boot observations,
        # while correlating an observed boot with its audited reset once.
        boot_path = audit_path.parent / "host-boot-observations.jsonl"
        stamp = int(time.time() * 1000) - 100
        cold = {"request_id": "cold-catchup-0001", "device_id": "qc01", "controller_id": "qc01-bmc",
                "action": "cold_restart", "phase": "complete", "started_at_unix_ms": stamp}
        audit_path.write_text(audit_backup + json.dumps(cold) + "\n", encoding="utf-8")
        observations = [{"request_id": f"boot-catchup-{i:04d}", "device_id": "qc01", "controller_id": "qc01-bmc",
                         "action": "reboot", "phase": "observed", "verified": True,
                         "started_at_unix_ms": stamp - 100000 - i, "observed_at_unix_ms": stamp - 100000 - i,
                         "previous_observed_at_unix_ms": stamp - 100001 - i, "boot_id": f"boot-{i}"} for i in range(35)]
        observations.append({**observations[0], "request_id": "boot-correlated-0001", "started_at_unix_ms": stamp + 1,
                             "observed_at_unix_ms": stamp + 1, "previous_observed_at_unix_ms": stamp - 1})
        boot_path.write_text("".join(json.dumps(row) + "\n" for row in observations), encoding="utf-8")
        boot_path.chmod(0o600)
        status, legacy = request_json(server.base_url, "GET", "/devices/recovery-history", token="continuum-observe-token")
        assert_status(status, 200, "legacy bounded history")
        assert_true(legacy["data"]["truncated"], "legacy client must see incomplete catch-up")
        caught_up, cursor = [], ""
        for _ in range(4):
            route = "/devices/recovery-history?page=true" + ("&cursor=" + cursor if cursor else "")
            status, page = request_json(server.base_url, "GET", route, token="continuum-observe-token")
            assert_status(status, 200, "paged reset history")
            assert_true(not page["data"]["truncated"], "each page must be complete")
            caught_up.extend(page["data"]["entries"])
            if not page["data"]["has_more"]:
                break
            cursor = page["data"]["next_cursor"]
        assert_true(len(caught_up) == len(entries) + 36, "pagination must retain every independent episode")
        assert_true(len({row["request_id"] for row in caught_up}) == len(caught_up), "catch-up must not duplicate episodes")
        assert_true(any(row["action"] == "cold_restart" and "boot_observation" in row for row in caught_up),
                    "observed boot must enrich its audited reset")
        for cursor in [":bad", "9999999999999999999:bad"]:
            status, _ = request_json(server.base_url, "GET", "/devices/recovery-history?page=true&cursor=" + cursor,
                                     token="continuum-observe-token")
            assert_status(status, 400, "invalid reset cursor")
        boot_path.chmod(0o644)
        status, _ = request_json(server.base_url, "GET", "/devices/recovery-history", token="continuum-observe-token")
        assert_status(status, 503, "unsafe boot audit must fail closed")
        boot_path.unlink()
        audit_path.write_text(audit_backup, encoding="utf-8")
        assert_true(calls_path.read_text(encoding="utf-8") == calls_before_history, "catch-up never contacts BMC")

    finally:
        server.stop()
        mock_dir.cleanup()

    rejected_dir = tempfile.TemporaryDirectory(prefix="nmc-ipmi-symlink-")
    rejected_home = pathlib.Path(rejected_dir.name)
    trusted_executable, _, trusted_calls_path = write_mock_ipmitool(rejected_home)
    symlink_path = rejected_home / "untrusted-ipmitool"
    symlink_path.symlink_to(trusted_executable)
    rejected_server = NmcServerProcess(
        backend_base_url,
        device_management_environment={"NMC_IPMITOOL_PATH": str(symlink_path)},
    )
    try:
        rejected_server.start()
        assert_true(rejected_server.inventory_path is not None, "IPMI path-policy server should expose its inventory")
        inventory = json.loads(rejected_server.inventory_path.read_text(encoding="utf-8"))
        inventory["controllers"][0].update({"protocol": "ipmi", "endpoint": "127.0.0.1"})
        rejected_server.inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        rejected_server.inventory_path.chmod(0o600)
        status, payload = request_json(
            rejected_server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_status(status, 503, "IPMI executable symlink must fail closed")
        assert_true(payload.get("error", {}).get("code") == "ipmitool_unavailable",
                    "an unsafe configured IPMI executable should be reported unavailable")
        assert_true(not trusted_calls_path.exists() or not trusted_calls_path.read_text(encoding="utf-8").strip(),
                    "Continuum must not follow an NMC_IPMITOOL_PATH symlink")
    finally:
        rejected_server.stop()

    unsafe_parent = rejected_home / "world-writable-parent"
    unsafe_parent.mkdir(mode=0o700)
    unsafe_parent.chmod(0o777)
    unsafe_executable, _, unsafe_calls_path = write_mock_ipmitool(unsafe_parent)
    unsafe_server = NmcServerProcess(
        backend_base_url,
        device_management_environment={"NMC_IPMITOOL_PATH": str(unsafe_executable)},
    )
    try:
        unsafe_server.start()
        assert_true(unsafe_server.inventory_path is not None,
                    "IPMI directory-policy server should expose its inventory")
        inventory = json.loads(unsafe_server.inventory_path.read_text(encoding="utf-8"))
        inventory["controllers"][0].update({"protocol": "ipmi", "endpoint": "127.0.0.1"})
        unsafe_server.inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        unsafe_server.inventory_path.chmod(0o600)
        status, payload = request_json(
            unsafe_server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_status(status, 503, "IPMI executable under a writable directory must fail closed")
        assert_true(payload.get("error", {}).get("code") == "ipmitool_unavailable",
                    "an IPMI executable under an unsafe parent should be reported unavailable")
        assert_true(not unsafe_calls_path.exists() or not unsafe_calls_path.read_text(encoding="utf-8").strip(),
                    "Continuum must reject an IPMI executable under a writable directory")
    finally:
        unsafe_server.stop()
        unsafe_parent.chmod(0o700)
        rejected_dir.cleanup()


def test_turingpi_diagnostics_and_actions(backend_base_url: str) -> None:
    mock_dir = tempfile.TemporaryDirectory(prefix="nmc-turingpi-mock-")
    mock = TuringPiBmcMock(pathlib.Path(mock_dir.name))
    mock.start()
    # Turing Pi must inherit the same default as IPMI and Redfish.
    server = NmcServerProcess(backend_base_url)
    try:
        server.start()
        assert_true(server.inventory_path is not None, "Turing Pi integration server should expose its inventory")
        inventory_path = server.inventory_path
        original_inventory = json.loads(inventory_path.read_text(encoding="utf-8"))
        inventory = json.loads(json.dumps(original_inventory))
        inventory["devices"][0]["turingpi_slot"] = 3
        inventory["controllers"][0].update(
            {
                "protocol": "turingpi",
                "endpoint": mock.base_url,
                "tls_spki_sha256": mock.spki_sha256,
                "cold_restart_mode": "bmc_reset",
            }
        )
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        inventory_path.chmod(0o600)

        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "Turing Pi HTTPS diagnostics")
        nodes = payload.get("data", {}).get("nodes", {})
        assert_true(nodes == {"slot1": "On", "slot2": "Off", "slot3": "On", "slot4": "Off"},
                    "Turing Pi diagnostics should expose all four authenticated slot states")
        records_before_unsupported = mock.records()

        unsupported_status, unsupported_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=build_controller_action_payload(
                "warm_restart",
                request_id="turingpi-warm-restart-0001",
                change_id="TURINGPI-WARM-RESTART",
                expected_power_state="On",
            ),
        )
        assert_status(unsupported_status, 502, "Turing Pi must not invent warm-restart semantics")
        assert_true(unsupported_payload.get("error", {}).get("code") == "controller_action_failed",
                    "unsupported Turing Pi warm restart must fail explicitly")
        assert_true(mock.records() == records_before_unsupported,
                    "unsupported Turing Pi warm restart must not contact the controller")

        for action, expected_state, request_id in [
            ("power_off", "On", "turingpi-power-off-0001"),
            ("power_on", "Off", "turingpi-power-on-0001"),
            ("cold_restart", "On", "turingpi-cold-restart-0001"),
        ]:
            action_status, action_payload = request_json(
                server.base_url,
                "POST",
                "/devices/controllers/actions",
                token="continuum-control-token",
                payload=build_controller_action_payload(
                    action,
                    request_id=request_id,
                    change_id=f"TURINGPI-{request_id}",
                    expected_power_state=expected_state,
                ),
            )
            assert_status(action_status, 200, f"Turing Pi {action}")
            assert_true(action_payload.get("data", {}).get("verified") is True,
                        f"Turing Pi {action} must verify the targeted slot state")

        writes = [params for method, path, params in mock.records()
                  if method == "GET" and path == "/api/bmc" and params.get("opt") == "set"]
        assert_true(
            {tuple(sorted(params.items())) for params in writes} == {
                tuple(sorted({"opt": "set", "type": "power", "node3": "0"}.items())),
                tuple(sorted({"opt": "set", "type": "power", "node3": "1"}.items())),
                tuple(sorted({"opt": "set", "type": "reset", "node": "2"}.items())),
            },
            "Turing Pi actions must target only slot 3 with the exact supported API semantics",
        )

        mock.set_action_acknowledged(False)
        failed_status, failed_payload = request_json(
            server.base_url,
            "POST",
            "/devices/controllers/actions",
            token="continuum-control-token",
            payload=build_controller_action_payload(
                "power_off",
                request_id="turingpi-no-ack-0001",
                change_id="TURINGPI-NO-ACK",
                expected_power_state="On",
            ),
        )
        assert_status(failed_status, 502, "Turing Pi HTTP success without application acknowledgement")
        assert_true(failed_payload.get("error", {}).get("code") == "controller_action_failed",
                    "an unacknowledged Turing Pi operation must not be reported as successful")

        records_before_bad_pin = mock.records()
        inventory["controllers"][0]["tls_spki_sha256"] = "0" * 64
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        inventory_path.chmod(0o600)
        bad_pin_status, bad_pin_payload = request_json(
            server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_status(bad_pin_status, 502, "Turing Pi must reject an unrecognised public-key pin")
        assert_true(bad_pin_payload.get("error", {}).get("code") == "turingpi_authentication_failed",
                    "a TLS pin mismatch must fail before Turing Pi authentication")
        assert_true(mock.records() == records_before_bad_pin,
                    "a TLS pin mismatch must not send credentials or an API request to the controller")

        inventory["controllers"][0]["tls_spki_sha256"] = "not-a-sha256-pin"
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        inventory_path.chmod(0o600)
        malformed_pin_status, malformed_pin_payload = request_json(
            server.base_url,
            "GET",
            "/devices/controllers/diagnostics?controller_id=authz-bmc",
            token="continuum-observe-token",
        )
        assert_status(malformed_pin_status, 503, "Turing Pi must reject malformed public-key pins")
        assert_true(malformed_pin_payload.get("error", {}).get("code") == "device_inventory_unavailable",
                    "a malformed TLS pin must invalidate the controller inventory")
        assert_true(mock.records() == records_before_bad_pin,
                    "a malformed TLS pin must not send credentials or an API request to the controller")
    finally:
        server.stop()
        mock.stop()
        mock_dir.cleanup()


def test_home_assistant_rejects_plain_http_hostnames(
    server: NmcServerProcess,
    backend: MockBackend,
) -> None:
    assert_true(server.inventory_path is not None, "integration server should expose its active device inventory")
    inventory_path = server.inventory_path
    original_inventory = inventory_path.read_bytes()
    try:
        inventory = json.loads(original_inventory)
        inventory["home_assistant"]["base_url"] = "http://ha.homeassistant.local:8123"
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        previous_requests = backend.count_requests("/ha/api/states", "GET")
        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/home-assistant",
            token="continuum-observe-token",
        )
        assert_status(status, 503, "plain HTTP to an inventory hostname must be rejected")
        assert_true(
            payload.get("error", {}).get("code") == "home_assistant_config_invalid",
            "plain HTTP hostnames must fail closed before address resolution",
        )
        assert_true(
            backend.count_requests("/ha/api/states", "GET") == previous_requests,
            "rejected HTTP hostnames must not trigger an outbound request",
        )
    finally:
        inventory_path.write_bytes(original_inventory)


def test_home_assistant_reconciliation_reports_mapping_drift(
    server: NmcServerProcess,
    backend: MockBackend,
) -> None:
    assert_true(server.inventory_path is not None, "integration server should expose its active device inventory")
    inventory_path = server.inventory_path
    original_inventory = inventory_path.read_bytes()
    original_status = backend.home_assistant_status
    original_states = list(backend.home_assistant_states)
    try:
        unconfigured_inventory = json.loads(original_inventory)
        unconfigured_inventory.pop("home_assistant", None)
        inventory_path.write_text(json.dumps(unconfigured_inventory), encoding="utf-8")
        inventory_path.chmod(0o600)
        previous_ha_requests = backend.count_requests("/ha/api/states", "GET")
        status, payload = request_json(
            server.base_url, "GET", "/devices/home-assistant/reconciliation", token="continuum-observe-token"
        )
        assert_status(status, 200, "unconfigured Home Assistant reconciliation")
        unconfigured_data = payload.get("data", {})
        assert_true(unconfigured_data.get("configured") is False and unconfigured_data.get("available") is False,
                    "missing HA credentials/configuration must be reported explicitly")
        assert_true(unconfigured_data.get("devices", [])[0].get("status") == "not_configured",
                    "registered HA mappings without a configured source must not appear matched")
        assert_true(backend.count_requests("/ha/api/states", "GET") == previous_ha_requests,
                    "unconfigured HA reconciliation must not make an outbound request")

        inventory = json.loads(original_inventory)
        source_device = inventory["devices"][0]
        for device_id, entity_id in (
            ("authz-device-duplicate-map", "sensor.authz_device"),
            ("authz-device-missing-state", "sensor.missing_device"),
            ("authz-device-not-allowlisted", "sensor.not_allowlisted"),
        ):
            device = {
                "id": device_id,
                "kind": "home_device",
                "environment": "test",
                "criticality": "low",
                "addresses": [],
                "mac_addresses": [],
                "dhcp_client_ids": [],
                "services": [],
                "depends_on": [],
                "affected_services": [],
                "home_assistant_entity": entity_id,
            }
            inventory["devices"].append(device)
        inventory["home_assistant"]["entities"].extend(
            ["sensor.missing_device", "sensor.unmapped", "sensor.unmapped_duplicate"]
        )
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        inventory_path.chmod(0o600)
        backend.set_home_assistant_response(
            200,
            [
                {"entity_id": "sensor.authz_device", "state": "online"},
                {"entity_id": "sensor.orphan", "state": "private-data-must-not-leak"},
                {"entity_id": "sensor.unmapped", "state": "private-data-must-not-leak"},
                {"entity_id": "sensor.unmapped_duplicate", "state": "duplicate-private-data-must-not-leak"},
                {"entity_id": "sensor.unmapped_duplicate", "state": "duplicate-private-data-must-not-leak"},
                {"entity_id": "person.operator", "state": "home"},
            ],
        )

        status, payload = request_json(
            server.base_url, "GET", "/devices/home-assistant/reconciliation", token="continuum-observe-token"
        )
        assert_status(status, 200, "Home Assistant mapping-drift reconciliation")
        data = payload.get("data", {})
        statuses = {item.get("device_id"): item.get("status") for item in data.get("devices", [])}
        assert_true(statuses.get("authz-device") == "ambiguous"
                    and statuses.get("authz-device-duplicate-map") == "ambiguous",
                    "duplicate inventory mappings must be reported as ambiguous")
        assert_true(statuses.get("authz-device-missing-state") == "missing",
                    "an allowlisted entity with no current HA state must be reported missing")
        assert_true(statuses.get("authz-device-not-allowlisted") == "not_configured",
                    "an inventory mapping outside the explicit HA allowlist must be reported not_configured")
        assert_true(all("state" not in item for item in data.get("devices", [])
                        if item.get("status") == "ambiguous"),
                    "ambiguous mappings must not expose a state assigned to an uncertain device")
        assert_true(data.get("unmapped_entities") == [{"entity_id": "sensor.unmapped", "status": "unmapped"}],
                    "allowlisted but unregistered entities must be reported without their state")
        assert_true(data.get("ambiguous_entities") == [{"entity_id": "sensor.unmapped_duplicate", "status": "ambiguous"}],
                    "duplicated allowlisted but unregistered entities must be reported as ambiguous without state values")
        assert_true("private-data-must-not-leak" not in json.dumps(data)
                    and "duplicate-private-data-must-not-leak" not in json.dumps(data),
                    "unmapped Home Assistant states must not expose state values")

        backend.set_home_assistant_response(503, [])
        status, payload = request_json(
            server.base_url, "GET", "/devices/home-assistant/reconciliation", token="continuum-observe-token"
        )
        assert_status(status, 503, "unavailable Home Assistant reconciliation source")
        assert_true(payload.get("error", {}).get("code") == "home_assistant_unavailable",
                    "source outages must propagate as unavailable, never as an empty successful reconciliation")
    finally:
        inventory_path.write_bytes(original_inventory)
        backend.set_home_assistant_response(original_status, original_states)


def test_device_inventory_rejects_hard_and_symbolic_links(server: NmcServerProcess) -> None:
    assert_true(server.inventory_path is not None, "integration server should expose its active device inventory")
    inventory_path = server.inventory_path
    saved_path = inventory_path.with_suffix(".saved")
    inventory_path.replace(saved_path)
    try:
        inventory_path.hardlink_to(saved_path)
        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/inventory",
            token="continuum-observe-token",
        )
        assert_status(status, 503, "hard-linked inventory must be rejected")
        assert_true(
            payload.get("error", {}).get("code") == "device_inventory_unavailable",
            "the registry loader must reject hard-linked files",
        )
        inventory_path.unlink()

        inventory_path.symlink_to(saved_path)
        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/inventory",
            token="continuum-observe-token",
        )
        assert_status(status, 503, "symbolic-link inventory must be rejected")
        assert_true(
            payload.get("error", {}).get("code") == "device_inventory_unavailable",
            "the registry loader must fail closed instead of following a symbolic link",
        )
    finally:
        if inventory_path.is_symlink():
            inventory_path.unlink()
        saved_path.replace(inventory_path)


def test_device_inventory_rejects_invalid_controller_mac(server: NmcServerProcess) -> None:
    """Controller identities must not be projected from malformed MAC values."""
    assert_true(server.inventory_path is not None, "integration server should expose its active device inventory")
    inventory_path = server.inventory_path
    original_inventory = inventory_path.read_bytes()
    inventory = json.loads(original_inventory)
    inventory["controllers"][0]["mac_address"] = "not-a-mac"
    try:
        inventory_path.write_text(json.dumps(inventory), encoding="utf-8")
        status, payload = request_json(
            server.base_url,
            "GET",
            "/devices/inventory",
            token="continuum-observe-token",
        )
        assert_status(status, 503, "invalid controller MAC must block inventory")
        assert_true(
            payload.get("error", {}).get("code") == "device_inventory_unavailable",
            "invalid controller MAC must fail closed",
        )
    finally:
        inventory_path.write_bytes(original_inventory)


def test_recovery_fails_closed_without_configured_cluster_identity(backend_base_url: str) -> None:
    server = NmcServerProcess(backend_base_url, cluster_id=None)
    try:
        server.start()
        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/deployment/recovery-status?cluster_id=authz-test-cluster&namespace=gail&deployment=gail",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "unconfigured cluster preflight remains read-only")
        blockers = payload.get("data", {}).get("blockers", [])
        assert_true(
            payload.get("data", {}).get("eligible") is False
            and any(item.get("code") == "cluster_identity_unconfigured" for item in blockers),
            "preflight must explain that recovery is blocked when Continuum has no cluster identity",
        )

        status, payload = request_json(
            server.base_url,
            "POST",
            "/k8s/deployment/restart",
            token="continuum-control-token",
            payload={
                "namespace": "gail",
                "cluster_id": "authz-test-cluster",
                "deployment": "gail",
                "request_id": "recovery-no-cluster-0001",
            },
        )
        assert_true(
            status == 503 and payload.get("success") is not True,
            "restart must fail closed before Kubernetes mutation without a configured cluster identity",
        )
    finally:
        server.stop()


def test_recovery_fails_closed_without_authenticated_kubeconfig(backend_base_url: str) -> None:
    server = NmcServerProcess(backend_base_url, load_kubeconfig=False)
    try:
        server.start()
        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/deployment/recovery-status?cluster_id=authz-test-cluster&namespace=gail&deployment=gail",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "fallback-client preflight remains read-only")
        blockers = payload.get("data", {}).get("blockers", [])
        assert_true(
            payload.get("data", {}).get("eligible") is False
            and any(item.get("code") == "kubeconfig_unavailable" for item in blockers),
            "recovery preflight must reject the unauthenticated direct-URL fallback",
        )

        status, payload = request_json(
            server.base_url,
            "POST",
            "/k8s/deployment/restart",
            token="continuum-control-token",
            payload={
                "namespace": "gail",
                "cluster_id": "authz-test-cluster",
                "deployment": "gail",
                "request_id": "recovery-no-kubeconfig-0001",
            },
        )
        assert_true(
            status == 503 and payload.get("success") is not True,
            "restart must refuse the unauthenticated direct-URL fallback",
        )
    finally:
        server.stop()


def test_recovery_requires_an_explicit_valid_enable_value(backend_base_url: str) -> None:
    for configured_value, expected_enabled in (("true", True), ("yes", False)):
        server = NmcServerProcess(backend_base_url, recovery_enabled=configured_value)
        try:
            server.start()
            status, payload = request_json(
                server.base_url,
                "GET",
                "/k8s/deployment/recovery-status?cluster_id=authz-test-cluster&namespace=gail&deployment=gail",
                token="continuum-observe-token",
            )
            assert_status(status, 200, "read-only recovery policy preflight")
            data = payload.get("data", {})
            assert_true(
                data.get("recovery_enabled") is expected_enabled,
                f"NMC_RECOVERY_ENABLED={configured_value!r} should resolve to {expected_enabled}",
            )
            blockers = data.get("blockers", [])
            has_policy_blocker = any(item.get("code") == "recovery_disabled" for item in blockers)
            assert_true(
                has_policy_blocker is (not expected_enabled),
                "the read-only preflight should explain policy suppression when the recovery gate is closed",
            )
            restart_status, restart_payload = request_json(
                server.base_url,
                "POST",
                "/k8s/deployment/restart",
                token="continuum-control-token",
                payload={
                    "namespace": "recovery-authorization-test",
                    "cluster_id": "authz-test-cluster",
                    "deployment": "definitely-absent",
                    "request_id": "recovery-absent-target-0002",
                },
            )
            if expected_enabled:
                assert_true(
                    restart_status in {404, 409, 502, 503} and restart_payload.get("success") is not True,
                    "an enabled recovery policy must still reject an absent or unavailable Deployment",
                )
            else:
                assert_true(
                    restart_status == 403 and restart_payload.get("success") is not True,
                    "an invalid enable value must refuse restart before contacting Kubernetes",
                )
        finally:
            server.stop()


def test_recovery_uses_fresh_nodelease_not_node_status_heartbeat(backend_base_url: str) -> None:
    kube_api = K8sRecoveryAPIMock()
    kube_api.start()
    server = NmcServerProcess(
        backend_base_url,
        recovery_enabled=True,
        k8s_server_url=kube_api.base_url,
    )
    try:
        server.start()
        status, payload = request_json(server.base_url, "GET", "/k8s/node-resources?node=qc01", token="continuum-observe-token")
        assert_status(status, 200, "direct node liveness is independent of pod placement")
        assert_true(payload["data"]["lease"]["available"] is True and payload["data"]["lease"]["healthy"] is True,
                    "direct node resources must return the authenticated fresh NodeLease")
        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/deployment/recovery-status?cluster_id=authz-test-cluster&namespace=gail&deployment=gail",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "fresh NodeLease recovery preflight")
        data = payload.get("data", {})
        hosts = data.get("hosts", [])
        assert_true(
            data.get("eligible") is True
            and len(hosts) == 1
            and hosts[0].get("node_lease_healthy") is True
            and hosts[0].get("healthy") is True,
            "a current NodeLease must permit a healthy node whose unchanged Node status heartbeat is five minutes old",
        )

        kube_api.set_lease_age(240)
        status, payload = request_json(server.base_url, "GET", "/k8s/node-resources?node=qc01", token="continuum-observe-token")
        assert_status(status, 200, "direct expired lease remains observable")
        assert_true(payload["data"]["lease"]["available"] is True and payload["data"]["lease"]["healthy"] is False,
                    "direct host evidence must expose expiry even when application pods have been evicted")
        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/deployment/recovery-status?cluster_id=authz-test-cluster&namespace=gail&deployment=gail",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "stale NodeLease recovery preflight remains read-only")
        data = payload.get("data", {})
        blockers = data.get("blockers", [])
        hosts = data.get("hosts", [])
        assert_true(
            data.get("eligible") is False
            and any(item.get("code") == "node_lease_stale" for item in blockers)
            and len(hosts) == 1
            and hosts[0].get("node_lease_healthy") is False,
            "a stale NodeLease must block recovery even when the Node Ready condition remains True",
        )
        # A failed aggregated metrics API must not occupy the host-recovery
        # client's request state or mutex. Exercise real simultaneous HTTP calls.
        kube_api._metrics_delay_seconds = 10
        kube_api.metrics_started.clear()
        normal = threading.Thread(target=lambda: request_json(server.base_url, "GET", "/k8s/node-resources?node=qc01", token="continuum-observe-token"), daemon=True)
        normal.start()
        assert_true(kube_api.metrics_started.wait(timeout=3), "normal resource request must enter the blocked Metrics API")
        started = time.monotonic()
        status, payload = request_json(server.base_url, "GET", "/k8s/node-resources?node=qc01&liveness_only=true", token="continuum-observe-token")
        assert_status(status, 200, "liveness-only evidence bypasses blocked metrics")
        assert_true(time.monotonic() - started < 2 and payload["data"]["lease"]["available"] is True,
                    "host recovery must retain direct Lease evidence while Metrics API is blocked")
        normal.join(timeout=12)
        assert_true(not normal.is_alive(), "normal metrics observation must also have a bounded deadline")
    finally:
        server.stop()
        kube_api.stop()


def test_accepted_deployment_restart_is_recorded(backend_base_url: str) -> None:
    kube_api = K8sRecoveryAPIMock()
    kube_api.start()
    server = NmcServerProcess(backend_base_url, recovery_enabled=True, k8s_server_url=kube_api.base_url)
    try:
        server.start()
        for patch_status, request_id in ((409, "restart-refused-0001"), (200, "restart-accepted-0001")):
            kube_api.patch_status = patch_status
            status, payload = request_json(
                server.base_url, "POST", "/k8s/deployment/restart", token="continuum-control-token",
                payload={"cluster_id": "authz-test-cluster", "namespace": "gail", "deployment": "gail",
                         "request_id": request_id},
            )
            assert_status(status, patch_status, f"restart request: {payload}")
        changes = change_records(server, "deployment-restart")
        assert_true(changes == [{
            "actor": TOKEN_IDENTITIES["continuum-control-token"]["user"],
            "cluster_id": "authz-test-cluster", "namespace": "gail", "deployment": "gail",
            "recovery_request_id": "restart-accepted-0001",
        }], f"only the accepted restart is recorded: {changes}")
    finally:
        server.stop()
        kube_api.stop()


def test_k8s_image_rollout_requires_control_scope_and_explicit_policy(backend_base_url: str) -> None:
    image = "ghcr.io/neuralmimicry/octobot@sha256:" + "a" * 64
    request = {
        "cluster_id": "authz-test-cluster",
        "namespace": "octobot",
        "deployment": "octobot",
        "container": "octobot",
        "image": image,
        "expected_image": "ghcr.io/neuralmimicry/octobot:previous",
        "request_id": "octobot-image-rollout-0001",
        "change_id": "OCTOBOT-ROLLOUT-0001",
    }

    server = NmcServerProcess(backend_base_url)
    try:
        server.start()
        status, _ = request_json(server.base_url, "POST", "/k8s/deployment/image-rollout", payload=request)
        assert_status(status, 401, "image rollout requires authentication")
        status, _ = request_json(
            server.base_url, "POST", "/k8s/deployment/image-rollout",
            token="continuum-observe-token", payload=request,
        )
        assert_status(status, 403, "image rollout requires Continuum control scope")
        status, _ = request_json(
            server.base_url, "POST", "/k8s/deployment/image-rollout",
            token="continuum-control-token", payload=request,
        )
        assert_status(status, 403, "image rollout is disabled unless explicitly enabled")
    finally:
        server.stop()

    # Unknown truthy-looking values must not open the mutation gate, even when
    # the caller has control access and the Kubernetes fallback is available.
    server = NmcServerProcess(
        backend_base_url,
        load_kubeconfig=False,
        image_rollout_enabled="yes",
    )
    try:
        server.start()
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/deployment/image-rollout",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 403, "unrecognised image rollout policy values must stay disabled")
    finally:
        server.stop()


def test_aarnn_fpv_storage_is_scoped_persistent_conditional_and_idempotent(backend: MockBackend) -> None:
    image = "ghcr.io/neuralmimicry/aarnn_rust:previous"
    pinned_image = "ghcr.io/neuralmimicry/aarnn_rust@sha256:" + "a" * 64
    def fixture(name: str, container: str) -> dict[str, Any]:
        return {
            "metadata": {"name": name, "namespace": "aarnn", "uid": name,
                "resourceVersion": "1", "generation": 1,
                "labels": {"neuralmimicry.ai/continuum-rollout": "enabled"}},
            "spec": {"replicas": 1, "selector": {"matchLabels": {"app": name}}, "template": {"metadata": {"labels": {"app": name}}, "spec": {
                "volumes": [{"name": "web-ui-data", "persistentVolumeClaim": {"claimName": "retained-brain"}}],
                "containers": [{"name": container, "image": image,
                    "env": [{"name": "NM_FPV_JOB_ROOT", "value": "/data/fpv-jobs"}, {"name": "KEEP", "value": "unchanged"}],
                    "volumeMounts": [{"name": "web-ui-data", "mountPath": "/var/lib/aarnn"}]}]}}},
            "status": {"observedGeneration": 1, "readyReplicas": 1, "availableReplicas": 1, "updatedReplicas": 1},
        }
    with backend._lock:
        backend.k8s_deployments["aarnn/aarnn-web-ui"] = fixture("aarnn-web-ui", "web-ui")
        backend.k8s_deployments["aarnn/aarnn-fpv-workers"] = fixture("aarnn-fpv-workers", "fpv-worker")
        backend.k8s_image_id_overrides["aarnn/aarnn-web-ui"] = "docker-pullable://" + pinned_image
        backend.k8s_image_id_overrides["aarnn/aarnn-fpv-workers"] = pinned_image
    request = {"cluster_id": "authz-test-cluster", "deployment": "aarnn-web-ui", "expected_image": image,
        "image": pinned_image,
        "request_id": "fpv-storage-test-0001", "change_id": "FPV-STORAGE-TEST-0001"}
    server = NmcServerProcess(backend.base_url, image_rollout_enabled=True, k8s_server_url=backend.base_url)
    path = "/k8s/aarnn/fpv-storage"
    try:
        server.start()
        for token, expected in [(None, 401), ("continuum-observe-token", 403)]:
            status, _ = request_json(server.base_url, "POST", path, token=token, payload=request)
            assert_status(status, expected, "FPV storage repair requires control scope")
        for invalid in [dict(request, deployment="octobot"), dict(request, job_root="/tmp/arbitrary"),
                        dict(request, request_id="short")]:
            status, _ = request_json(server.base_url, "POST", path, token="continuum-control-token", payload=invalid)
            assert_status(status, 400, "FPV storage rejects arbitrary scope and fields")
        status, _ = request_json(server.base_url, "POST", path, token="continuum-control-token",
            payload=dict(request, expected_image="stale-image"))
        assert_status(status, 409, "FPV repair is conditional on current image")
        before = backend.count_requests("/apis/apps/v1/namespaces/aarnn/deployments/aarnn-web-ui", "PATCH")
        status, _ = request_json(server.base_url, "POST", path, token="continuum-control-token",
            payload=dict(request, image="ghcr.io/neuralmimicry/aarnn_rust@sha256:" + "b" * 64))
        assert_status(status, 409, "Storage repair cannot promote different image content")
        assert_true(backend.count_requests("/apis/apps/v1/namespaces/aarnn/deployments/aarnn-web-ui", "PATCH") == before,
            "Different running content must be rejected without patching")
        for pod_status in [
            {"phase": "Pending", "containerStatuses": [{"name": "web-ui", "ready": True, "imageID": pinned_image}]},
            {"phase": "Running", "containerStatuses": [{"name": "web-ui", "ready": False, "imageID": pinned_image}]},
            {"phase": "Running", "containerStatuses": [{"name": "web-ui", "ready": True}]},
        ]:
            with backend._lock: backend.k8s_pod_status_override = pod_status
            status, _ = request_json(server.base_url, "POST", path, token="continuum-control-token", payload=request)
            assert_status(status, 409, "Incomplete or unready running content must block storage repair")
            assert_true(backend.count_requests("/apis/apps/v1/namespaces/aarnn/deployments/aarnn-web-ui", "PATCH") == before,
                "Unsafe Pod observations must not cause a patch")
        with backend._lock: backend.k8s_pod_status_override = None
        for rejected_status in [409, 415, 422, 503]:
            with backend._lock: backend.k8s_patch_status_override = rejected_status
            status, payload = request_json(server.base_url, "POST", path, token="continuum-control-token", payload=request)
            assert_status(status, rejected_status, "FPV repair must preserve a non-null Kubernetes Status rejection")
            assert_true(payload.get("success") is False, "Rejected Kubernetes patch cannot be reported as applied")
            with backend._lock:
                assert_true(backend.k8s_deployments["aarnn/aarnn-web-ui"]["spec"]["template"]["spec"]["containers"][0]["image"] == image,
                    "Rejected patch must preserve the running workload declaration")
        with backend._lock: backend.k8s_patch_status_override = None
        status, payload = request_json(server.base_url, "POST", path, token="continuum-control-token", payload=request)
        assert_status(status, 200, "FPV root is repaired inside the shared claim")
        assert_true(payload["data"]["job_root"] == "/var/lib/aarnn/fpv-jobs", "FPV root must be derived from the mounted PVC")
        with backend._lock:
            stored = backend.k8s_deployments["aarnn/aarnn-web-ui"]
            env = {item["name"]: item["value"] for item in stored["spec"]["template"]["spec"]["containers"][0]["env"]}
            assert_true(stored["spec"]["template"]["spec"]["containers"][0]["image"] == pinned_image,
                "Repair must pin the current content rather than restart an Always-pulled mutable tag")
        assert_true(env == {"NM_FPV_JOB_ROOT": "/var/lib/aarnn/fpv-jobs", "KEEP": "unchanged"}, "Repair must preserve unrelated settings")
        patch_path = "/apis/apps/v1/namespaces/aarnn/deployments/aarnn-web-ui"
        patches = backend.count_requests(patch_path, "PATCH")
        status, payload = request_json(server.base_url, "POST", path, token="continuum-control-token", payload=request)
        assert_status(status, 200, "Duplicate FPV storage request")
        assert_true(payload["data"]["already_applied"] is True and backend.count_requests(patch_path, "PATCH") == patches,
            "Duplicate repair must not restart or patch again")
        status, _ = request_json(server.base_url, "POST", path, token="continuum-control-token",
            payload=dict(request, change_id="FPV-CONFLICT-0001"))
        assert_status(status, 409, "Repair request id cannot be reused for another intent")
        worker_request = dict(request, deployment="aarnn-fpv-workers", request_id="fpv-storage-workers-0001")
        worker_path = "/apis/apps/v1/namespaces/aarnn/deployments/aarnn-fpv-workers"
        for invalid_kind in ["different-claim", "read-only", "traversal", "duplicate-env", "missing-env", "subpath"]:
            worker = fixture("aarnn-fpv-workers", "fpv-worker")
            spec = worker["spec"]["template"]["spec"]
            if invalid_kind == "different-claim": spec["volumes"][0]["persistentVolumeClaim"]["claimName"] = "unrelated-data"
            elif invalid_kind == "read-only": spec["containers"][0]["volumeMounts"][0]["readOnly"] = True
            elif invalid_kind == "traversal": spec["containers"][0]["volumeMounts"][0]["mountPath"] = "/var/lib/aarnn/../private"
            elif invalid_kind == "duplicate-env": spec["containers"][0]["env"].append({"name": "NM_FPV_JOB_ROOT", "value": "/tmp"})
            elif invalid_kind == "missing-env": spec["containers"][0]["env"] = []
            elif invalid_kind == "subpath": spec["containers"][0]["volumeMounts"][0]["subPath"] = "private"
            with backend._lock: backend.k8s_deployments["aarnn/aarnn-fpv-workers"] = worker
            before = backend.count_requests(worker_path, "PATCH")
            status, _ = request_json(server.base_url, "POST", path, token="continuum-control-token", payload=worker_request)
            assert_status(status, 409, "Unsafe or unrelated FPV storage must be rejected")
            assert_true(backend.count_requests(worker_path, "PATCH") == before, "Rejected storage must not be patched")
        with backend._lock: backend.k8s_deployments["aarnn/aarnn-fpv-workers"] = fixture("aarnn-fpv-workers", "fpv-worker")
        status, payload = request_json(server.base_url, "POST", path, token="continuum-control-token", payload=worker_request)
        assert_status(status, 200, "FPV consumers receive the same shared path")
        assert_true(payload["data"]["job_root"] == "/var/lib/aarnn/fpv-jobs", "Workers must read producer storage")
        changes = change_records(server, "aarnn-fpv-storage")
        wanted = [{
            "actor": TOKEN_IDENTITIES["continuum-control-token"]["user"],
            "cluster_id": sent["cluster_id"], "namespace": "aarnn", "deployment": sent["deployment"],
            "container": container, "image_before": image, "image_after": pinned_image,
            "job_root_before": "/data/fpv-jobs", "job_root_after": "/var/lib/aarnn/fpv-jobs",
            "fpv_storage_request_id": sent["request_id"], "change_id": sent["change_id"],
        } for sent, container in ((request, "web-ui"), (worker_request, "fpv-worker"))]
        assert_true(changes == wanted, f"only the two accepted repairs are recorded:\n{changes}\nwanted:\n{wanted}")
    finally:
        with backend._lock: backend.k8s_pod_status_override = None
        with backend._lock: backend.k8s_patch_status_override = None
        server.stop()
    disabled = NmcServerProcess(backend.base_url, image_rollout_enabled=False)
    try:
        disabled.start()
        status, _ = request_json(disabled.base_url, "POST", path, token="continuum-control-token", payload=request)
        assert_status(status, 403, "Disabled rollout policy must prohibit configuration")
    finally:
        disabled.stop()
        with backend._lock:
            backend.k8s_image_id_overrides.clear()


def test_octobot_image_rollout_rejects_incomplete_or_divergent_bootstrap(backend: MockBackend) -> None:
    with backend._lock:
        original = json.loads(json.dumps(backend.k8s_deployments["octobot/octobot"]))
    request = {"cluster_id": "authz-test-cluster", "namespace": "octobot", "deployment": "octobot",
        "container": "octobot", "expected_image": original["spec"]["template"]["spec"]["containers"][0]["image"],
        "image": "ghcr.io/neuralmimicry/octobot@sha256:" + "b" * 64,
        "request_id": "bootstrap-rollout-0001", "change_id": "BOOTSTRAP-ROLLOUT-0001"}
    server = NmcServerProcess(backend.base_url, image_rollout_enabled=True, k8s_server_url=backend.base_url)
    try:
        server.start()
        for invalid_kind in ["missing", "duplicate", "different-image"]:
            deployment = json.loads(json.dumps(original))
            spec = deployment["spec"]["template"]["spec"]
            target = next(item for item in spec["initContainers"] if item["name"] == "bootstrap-gail-authority")
            if invalid_kind == "missing": spec["initContainers"].remove(target)
            elif invalid_kind == "duplicate": spec["initContainers"].append(dict(target))
            else: target["image"] = "ghcr.io/neuralmimicry/octobot:unrelated-code"
            with backend._lock: backend.k8s_deployments["octobot/octobot"] = deployment
            before = backend.count_requests("/apis/apps/v1/namespaces/octobot/deployments/octobot", "PATCH")
            status, _ = request_json(server.base_url, "POST", "/k8s/deployment/image-rollout",
                token="continuum-control-token", payload=request)
            assert_status(status, 409, "OctoBot bootstrap identity and image coherence must be verified before rollout")
            assert_true(backend.count_requests("/apis/apps/v1/namespaces/octobot/deployments/octobot", "PATCH") == before,
                "Divergent or incomplete bootstrap must be rejected without mutation")
    finally:
        with backend._lock: backend.k8s_deployments["octobot/octobot"] = original
        server.stop()



def test_production_image_rollout_requires_stateless_zero_unavailability(backend: MockBackend) -> None:
    key = "octobot/octobot"
    with backend._lock:
        original = json.loads(json.dumps(backend.k8s_deployments[key]))
    fixture = json.loads(json.dumps(original))
    fixture["metadata"]["labels"]["neuralmimicry.ai/surge-safe"] = "enabled"
    fixture["spec"]["minReadySeconds"] = 10
    fixture["spec"]["strategy"] = {"type": "RollingUpdate", "rollingUpdate": {"maxUnavailable": 0, "maxSurge": 1}}
    pod = fixture["spec"]["template"]["spec"]
    pod["volumes"] = []
    for container in pod["containers"]:
        container["readinessProbe"] = {"httpGet": {"path": "/health", "port": 8080}}
    request = {"cluster_id": "authz-test-cluster", "namespace": "octobot", "deployment": "octobot",
        "container": "octobot", "expected_image": pod["containers"][0]["image"],
        "image": "ghcr.io/neuralmimicry/octobot@sha256:" + "c" * 64,
        "request_id": "qualified-production-0001", "change_id": "QUALIFIED-PRODUCTION-0001", "require_zero_unavailable": True}
    patch_path = "/apis/apps/v1/namespaces/octobot/deployments/octobot"
    server = NmcServerProcess(backend.base_url, image_rollout_enabled=True, k8s_server_url=backend.base_url)
    try:
        server.start()
        for fault in ["missing-policy", "recreate", "unavailable", "zero-surge", "missing-probe", "shared-state", "host-port", "no-ready-window"]:
            deployment = json.loads(json.dumps(fixture))
            spec = deployment["spec"]
            if fault == "missing-policy": deployment["metadata"]["labels"].pop("neuralmimicry.ai/surge-safe")
            elif fault == "recreate": spec["strategy"]["type"] = "Recreate"
            elif fault == "unavailable": spec["strategy"]["rollingUpdate"]["maxUnavailable"] = 1
            elif fault == "zero-surge": spec["strategy"]["rollingUpdate"]["maxSurge"] = 0
            elif fault == "missing-probe": spec["template"]["spec"]["containers"][0].pop("readinessProbe")
            elif fault == "shared-state": spec["template"]["spec"]["volumes"] = [{"name": "data", "persistentVolumeClaim": {"claimName": "production"}}]
            elif fault == "host-port": spec["template"]["spec"]["containers"][0]["ports"] = [{"containerPort": 8080, "hostPort": 8080}]
            elif fault == "no-ready-window": spec["minReadySeconds"] = 0
            with backend._lock: backend.k8s_deployments[key] = deployment
            before = backend.count_requests(patch_path, "PATCH")
            status, _ = request_json(server.base_url, "POST", "/k8s/deployment/image-rollout",
                token="continuum-control-token", payload=request)
            assert_status(status, 409, "unsafe production transition " + fault)
            assert_true(backend.count_requests(patch_path, "PATCH") == before, "unsafe rollout must not patch Kubernetes")
        with backend._lock: backend.k8s_deployments[key] = fixture
        status, payload = request_json(server.base_url, "POST", "/k8s/deployment/image-rollout",
            token="continuum-control-token", payload=request)
        assert_status(status, 200, "explicitly qualified stateless production transition")
        assert_true(payload["data"]["zero_unavailable_rollout_ready"] is True, "status must expose the supported strategy")
    finally:
        server.stop()
        with backend._lock: backend.k8s_deployments[key] = original

def test_k8s_image_rollout_updates_only_allowlisted_container_and_deduplicates(
    backend_base_url: str,
    backend: MockBackend,
) -> None:
    image = "ghcr.io/neuralmimicry/octobot@sha256:" + "b" * 64
    request = {
        "cluster_id": "authz-test-cluster",
        "namespace": "octobot",
        "deployment": "octobot",
        "container": "octobot",
        "image": image,
        "expected_image": "ghcr.io/neuralmimicry/octobot:previous",
        "request_id": "octobot-rollout-request-0001",
        "change_id": "OCTOBOT-ROLLOUT-20261010-01",
    }
    server = NmcServerProcess(
        backend_base_url,
        image_rollout_enabled=True,
        k8s_server_url=backend_base_url,
    )
    try:
        server.start()
        status, payload = request_json(
            server.base_url,
            "POST",
            "/k8s/deployment/image-rollout",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 200, "allowlisted immutable Deployment image rollout")
        data = payload.get("data", {})
        assert_true(data.get("changed") is True and data.get("image") == image,
                    "image rollout must return the exact changed digest without claiming readiness")
        assert_true(data.get("rollout_complete") is True,
                    "the mock controller should report observed, ready replicas after the patch")

        with backend._lock:
            stored = json.loads(json.dumps(backend.k8s_deployments["octobot/octobot"]))
        containers = stored["spec"]["template"]["spec"]["containers"]
        images = {item["name"]: item["image"] for item in containers}
        assert_true(images == {
            "octobot": image,
            "metrics": "ghcr.io/neuralmimicry/metrics:stable",
        }, "rollout must preserve unrelated sidecar images")
        init_images = {item["name"]: item["image"] for item in stored["spec"]["template"]["spec"]["initContainers"]}
        assert_true(init_images == {"bootstrap-runtime": "busybox:1.36", "bootstrap-python-dependencies": image,
            "bootstrap-tentacles": image, "bootstrap-gail-authority": image},
            "One conditional rollout must update the OctoBot bootstrap code while preserving BusyBox")

        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/deployment/status?cluster_id=authz-test-cluster&namespace=octobot&deployment=octobot",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "Continuum Deployment readiness status")
        status_data = payload.get("data", {})
        assert_true(status_data.get("rollout_complete") is True,
                    "status must report completion only after generation and ready replicas converge")
        assert_true(any(item.get("name") == "octobot" and item.get("image") == image
                        for item in status_data.get("containers", [])),
                    "status must return the image actually recorded in the Deployment")

        status, payload = request_json(
            server.base_url,
            "POST",
            "/k8s/deployment/image-rollout",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 200, "duplicate image rollout request")
        assert_true(payload.get("data", {}).get("already_applied") is True,
                    "replaying the same request id and intent must be deduplicated")
        patch_path = "/apis/apps/v1/namespaces/octobot/deployments/octobot"
        assert_true(backend.count_requests(patch_path, "PATCH") == 1,
                    "a duplicate request must not issue a second Kubernetes patch")
        with backend._lock:
            changed = backend.k8s_deployments["octobot/octobot"]["spec"]["template"]["spec"]["initContainers"]
            next(item for item in changed if item["name"] == "bootstrap-gail-authority")["image"] = "stale-bootstrap"
        status, _ = request_json(server.base_url, "POST", "/k8s/deployment/image-rollout",
            token="continuum-control-token", payload=request)
        assert_status(status, 409, "A replay cannot hide bootstrap image drift")
        assert_true(backend.count_requests(patch_path, "PATCH") == 1, "A conflicting replay must not mutate bootstrap")
        with backend._lock: backend.k8s_deployments["octobot/octobot"] = stored

        conflicting = dict(request, request_id="octobot-rollout-request-0002")
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/deployment/image-rollout",
            token="continuum-control-token",
            payload=conflicting,
        )
        assert_status(status, 409, "stale expected image must block another rollout")
        assert_true(backend.count_requests(patch_path, "PATCH") == 1,
                    "a stale expected-image conflict must not reach Kubernetes as a patch")
        changes = change_records(server, "image-rollout")
        assert_true(changes == [{
            "actor": TOKEN_IDENTITIES["continuum-control-token"]["user"],
            "cluster_id": "authz-test-cluster", "namespace": "octobot", "deployment": "octobot",
            "container": "octobot", "image_before": request["expected_image"], "image_after": image,
            "rollout_request_id": request["request_id"], "change_id": request["change_id"],
        }], f"only the accepted rollout is recorded, with the image before and after: {changes}")
    finally:
        server.stop()

    server = NmcServerProcess(backend_base_url, image_rollout_enabled=True)
    try:
        server.start()
        invalid = dict(request, image="ghcr.io/neuralmimicry/octobot:latest")
        status, _ = request_json(
            server.base_url, "POST", "/k8s/deployment/image-rollout",
            token="continuum-control-token", payload=invalid,
        )
        assert_status(status, 400, "image rollout rejects mutable image tags")

        mismatched = dict(request, cluster_id="another-cluster")
        status, _ = request_json(
            server.base_url, "POST", "/k8s/deployment/image-rollout",
            token="continuum-control-token", payload=mismatched,
        )
        assert_status(status, 409, "image rollout is bound to the active cluster identity")
    finally:
        server.stop()

    server = NmcServerProcess(backend_base_url, load_kubeconfig=False, image_rollout_enabled=True)
    try:
        server.start()
        status, _ = request_json(
            server.base_url, "POST", "/k8s/deployment/image-rollout",
            token="continuum-control-token", payload=request,
        )
        assert_status(status, 503, "image rollout rejects an unauthenticated fallback Kubernetes client")
    finally:
        server.stop()


def test_k8s_image_rollout_preserves_upstream_patch_rejections(backend: MockBackend) -> None:
    with backend._lock:
        original = json.loads(json.dumps(backend.k8s_deployments["octobot/octobot"]))
    request = {"cluster_id": "authz-test-cluster", "namespace": "octobot", "deployment": "octobot",
        "container": "octobot", "expected_image": original["spec"]["template"]["spec"]["containers"][0]["image"],
        "image": "ghcr.io/neuralmimicry/octobot@sha256:" + "c" * 64,
        "request_id": "rejected-rollout-0001", "change_id": "REJECTED-ROLLOUT-0001"}
    server = NmcServerProcess(backend.base_url, image_rollout_enabled=True, k8s_server_url=backend.base_url)
    try:
        server.start()
        for rejected_status in [409, 415, 422, 503]:
            with backend._lock: backend.k8s_patch_status_override = rejected_status
            status, payload = request_json(server.base_url, "POST", "/k8s/deployment/image-rollout",
                token="continuum-control-token", payload=request)
            assert_status(status, rejected_status, "Rollout must return the rejected Kubernetes patch status")
            assert_true(payload.get("success") is False, "Upstream rejection must not claim rollout success")
            with backend._lock:
                assert_true(backend.k8s_deployments["octobot/octobot"] == original,
                    "Rejected rollout must preserve spec, generation and audit annotations")
    finally:
        with backend._lock: backend.k8s_patch_status_override = None
        server.stop()


def test_octobot_configuration_requires_control_scope_and_explicit_policy(backend_base_url: str) -> None:
    request = {
        "cluster_id": "rk1",
        "namespace": "octobot",
        "deployment": "octobot",
        "request_id": "octobot-config-authz-0001",
        "expected_request_id": "",
        "change_id": "octobot-live-true-services-false",
        "live_execution": True,
        "service_integrations_enabled": False,
    }
    server = NmcServerProcess(backend_base_url, cluster_id="rk1")
    try:
        server.start()
        status, _ = request_json(server.base_url, "POST", "/k8s/octobot/configuration", payload=request)
        assert_status(status, 401, "OctoBot configuration requires authentication")
        status, _ = request_json(
            server.base_url, "POST", "/k8s/octobot/configuration",
            token="continuum-observe-token", payload=request,
        )
        assert_status(status, 403, "OctoBot configuration requires Continuum control scope")
        status, _ = request_json(
            server.base_url, "POST", "/k8s/octobot/configuration",
            token="continuum-control-token", payload=request,
        )
        assert_status(status, 403, "OctoBot configuration is disabled unless explicitly enabled")
    finally:
        server.stop()

    server = NmcServerProcess(
        backend_base_url,
        cluster_id="rk1",
        octobot_configuration_enabled="yes",
    )
    try:
        server.start()
        status, _ = request_json(
            server.base_url, "POST", "/k8s/octobot/configuration",
            token="continuum-control-token", payload=request,
        )
        assert_status(status, 403, "unrecognised configuration gate values must stay disabled")
    finally:
        server.stop()


def test_octobot_configuration_is_allowlisted_conditional_and_idempotent(
    backend_base_url: str,
    backend: MockBackend,
) -> None:
    patch_path = "/apis/apps/v1/namespaces/octobot/deployments/octobot"
    patches_before = backend.count_requests(patch_path, "PATCH")
    request = {
        "cluster_id": "rk1",
        "namespace": "octobot",
        "deployment": "octobot",
        "request_id": "octobot-config-20261010-01",
        "expected_request_id": "",
        "change_id": "octobot-live-true-services-false",
        "live_execution": True,
        "service_integrations_enabled": False,
    }
    server = NmcServerProcess(
        backend_base_url,
        cluster_id="rk1",
        octobot_configuration_enabled=True,
        k8s_server_url=backend_base_url,
    )
    try:
        server.start()
        status, payload = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 200, "allowlisted OctoBot policy reconciliation")
        data = payload.get("data", {})
        assert_true(data.get("changed") is True and data.get("live_execution") is True,
                    "configuration must report its desired policy without claiming readiness")
        assert_true(data.get("octobot_config_request_id") == request["request_id"],
                    "Continuum status data must expose the durable current policy request ID")
        assert_true(data.get("octobot_config_change_id") == request["change_id"],
                    "Continuum status data must expose the current reviewed policy change ID")
        assert_true(data.get("rollout_complete") is True,
                    "the mock controller should report ready replicas after the env update")

        with backend._lock:
            stored = json.loads(json.dumps(backend.k8s_deployments["octobot/octobot"]))
        pod_spec = stored["spec"]["template"]["spec"]
        for entries in (pod_spec["containers"], pod_spec["initContainers"]):
            target_name = "octobot" if entries is pod_spec["containers"] else "bootstrap-gail-authority"
            target = next(item for item in entries if item["name"] == target_name)
            values = {item["name"]: item.get("value") for item in target.get("env", [])}
            assert_true(values["OCTOBOT_LIVE_EXECUTION_ENABLED"] == "true",
                        "Continuum must update the active-trader policy in both containers")
            assert_true(values["OCTOBOT_SERVICE_INTEGRATIONS_ENABLED"] == "false",
                        "Continuum must update the optional-service policy in both containers")

        assert_true(backend.count_requests(patch_path, "PATCH") - patches_before == 1,
                    "one configuration intent must issue one conditional Kubernetes patch")
        status, payload = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 200, "duplicate OctoBot configuration intent")
        assert_true(payload.get("data", {}).get("already_applied") is True,
                    "replaying the same configuration intent must be deduplicated")
        assert_true(backend.count_requests(patch_path, "PATCH") - patches_before == 1,
                    "a duplicate configuration request must not issue another patch")

        conflicting = dict(request, service_integrations_enabled=True)
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=conflicting,
        )
        assert_status(status, 409, "a request id cannot be reused for a different OctoBot policy")

        wrong_cluster = dict(request, request_id="octobot-config-20261010-02", cluster_id="another")
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=wrong_cluster,
        )
        assert_status(status, 400, "OctoBot configuration cannot target another cluster identity")

        # A newer policy request advances the Deployment's durable request
        # marker. Replaying an older request with its original expected marker
        # must fail closed and must not restore the older live-execution value.
        newer = {
            "cluster_id": "rk1",
            "namespace": "octobot",
            "deployment": "octobot",
            "request_id": "octobot-config-20261010-02",
            "expected_request_id": "octobot-config-20261010-01",
            "change_id": "octobot-live-false-services-false",
            "live_execution": False,
            "service_integrations_enabled": False,
        }
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=newer,
        )
        assert_status(status, 200, "newer OctoBot policy request")
        assert_true(backend.count_requests(patch_path, "PATCH") - patches_before == 2,
                    "a compare-and-swap policy change must issue one additional patch")

        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 409, "stale OctoBot request replay")
        assert_true(backend.count_requests(patch_path, "PATCH") - patches_before == 2,
                    "stale request replay must not issue another Kubernetes patch")
        with backend._lock:
            stored = json.loads(json.dumps(backend.k8s_deployments["octobot/octobot"]))
        values = {
            item["name"]: item.get("value")
            for item in stored["spec"]["template"]["spec"]["containers"][0]["env"]
        }
        assert_true(values["OCTOBOT_LIVE_EXECUTION_ENABLED"] == "false",
                    "stale replay must not restore live execution after a newer disable request")

        # Reusing a historical request ID for a newly authorised change must
        # record its new precondition. The original request body then remains
        # distinguishable and cannot masquerade as a retry of the latest one.
        reused_id = dict(request, expected_request_id=newer["request_id"])
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=reused_id,
        )
        assert_status(status, 200, "historical request ID with current compare-and-swap marker")
        assert_true(backend.count_requests(patch_path, "PATCH") - patches_before == 3,
                    "a new request with the current expected marker must be applied")

        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 409, "replay of the old body after its request ID was reused")
        assert_true(backend.count_requests(patch_path, "PATCH") - patches_before == 3,
                    "replaying an old expected marker must not patch Kubernetes")

        # A change id that is no plain identifier is recorded by its length.
        worded = dict(newer, request_id="octobot-config-20261010-03", expected_request_id=reused_id["request_id"],
                      change_id="note:words/of-a-person", service_integrations_enabled=True)
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=worded,
        )
        assert_status(status, 200, "OctoBot policy request with a change id that is no plain identifier")
        common = {
            "actor": TOKEN_IDENTITIES["continuum-control-token"]["user"],
            "cluster_id": request["cluster_id"], "namespace": "octobot", "deployment": "octobot",
        }
        wanted = [
            dict(common, octobot_config_request_id=sent["request_id"],
                 live_execution_before=before[0], live_execution_after=sent["live_execution"],
                 service_integrations_before=before[1],
                 service_integrations_after=sent["service_integrations_enabled"], **change_id)
            for sent, before, change_id in (
                (request, (False, False), {"change_id": request["change_id"]}),
                (newer, (True, False), {"change_id": newer["change_id"]}),
                (reused_id, (False, False), {"change_id": reused_id["change_id"]}),
                (worded, (True, False), {"change_id_length": len(worded["change_id"])}),
            )
        ]
        changes = change_records(server, "octobot-configuration")
        assert_true(changes == wanted, f"each accepted change is recorded:\n{changes}\nwanted:\n{wanted}")
    finally:
        server.stop()

    server = NmcServerProcess(
        backend_base_url,
        cluster_id="rk1",
        load_kubeconfig=False,
        octobot_configuration_enabled=True,
    )
    try:
        server.start()
        status, _ = request_json(
            server.base_url,
            "POST",
            "/k8s/octobot/configuration",
            token="continuum-control-token",
            payload=request,
        )
        assert_status(status, 503, "OctoBot configuration rejects the unauthenticated fallback Kubernetes client")
    finally:
        server.stop()

def test_tracey_route_authorisation(server: NmcServerProcess, backend: MockBackend) -> None:
    status, payload = request_json(server.base_url, "GET", "/tracey/analytics", token="tracey-observe-token")
    assert_status(status, 200, "tracey observe route")
    assert_true(payload.get("success") is True, "tracey observe route should succeed")

    heartbeat_payload = {
        "agent_id": "authz-agent-1",
        "status": "healthy",
        "cluster": "authz-cluster",
        "status_addr": f"{backend.base_url}/tracey-target",
    }

    status, _ = request_json(
        server.base_url,
        "POST",
        "/tracey/agents/heartbeat",
        token="tracey-observe-token",
        payload=heartbeat_payload,
    )
    assert_status(status, 403, "tracey use route denied")

    status, payload = request_json(
        server.base_url,
        "POST",
        "/tracey/agents/heartbeat",
        token="tracey-use-token",
        payload=heartbeat_payload,
    )
    assert_status(status, 200, "tracey use route allowed")
    assert_true(payload.get("success") is True, "tracey heartbeat should succeed with use access")

    backend.clear_records()
    status, _ = request_json(
        server.base_url,
        "POST",
        "/tracey/agents/authz-agent-1/control",
        token="tracey-use-token",
        payload={"enabled": False},
    )
    assert_status(status, 403, "tracey control route denied")
    assert_true(
        backend.count_requests("/tracey-target/control/tracey_guard", "POST") == 0,
        "denied tracey control requests should not reach the upstream status endpoint",
    )

    status, payload = request_json(
        server.base_url,
        "POST",
        "/tracey/agents/authz-agent-1/control",
        token="tracey-control-token",
        payload={"enabled": False},
    )
    assert_status(status, 200, "tracey control route allowed")
    assert_true(payload.get("success") is True, "tracey control should succeed with control access")
    assert_true(
        backend.count_requests("/tracey-target/control/tracey_guard", "POST") == 1,
        "allowed tracey control requests should reach the upstream status endpoint exactly once",
    )

    unreachable = dict(heartbeat_payload, agent_id="authz-agent-2",
                       status_addr=f"http://127.0.0.1:{reserve_port()}/tracey-target")
    status, _ = request_json(server.base_url, "POST", "/tracey/agents/heartbeat", token="tracey-use-token",
                             payload=unreachable)
    assert_status(status, 200, "heartbeat of an agent that does not answer")
    status, _ = request_json(server.base_url, "POST", "/tracey/agents/authz-agent-2/control",
                             token="tracey-control-token",
                             payload={"overhead_budget_pct": 2.5, "enabled": "words of a person", "note": "more words"})
    assert_status(status, 502, "control request without an answer")
    actor = TOKEN_IDENTITIES["tracey-control-token"]["user"]
    changes = change_records(server, "tracey-control")
    assert_true(changes == [
        {"actor": actor, "agent_id": "authz-agent-1", "enabled": False, "upstream_status": 200},
        {"actor": actor, "agent_id": "authz-agent-2", "overhead_budget_pct": 2.5, "enabled_length": 17,
         "other_fields": 1, "upstream_status": None},
    ], f"each control request that was sent is recorded, by named fields: {changes}")


def test_aarnn_route_authorisation(server: NmcServerProcess, backend: MockBackend) -> None:
    status, _ = request_json(server.base_url, "GET", "/aarnn/endpoints", token="aarnn-request-token")
    assert_status(status, 403, "aarnn observe route denied")

    status, payload = request_json(server.base_url, "GET", "/aarnn/endpoints", token="aarnn-observe-token")
    assert_status(status, 200, "aarnn observe route allowed")
    assert_true(payload.get("success") is True, "aarnn endpoints should succeed with observe access")

    runtime_payload = {
        "method": "POST",
        "path": "/echo",
        "json": {"mode": "runtime"},
    }

    backend.clear_records()
    status, _ = request_json(
        server.base_url,
        "POST",
        "/aarnn/proxy/runtime",
        token="aarnn-observe-token",
        payload=runtime_payload,
    )
    assert_status(status, 403, "aarnn runtime route denied")
    assert_true(
        backend.count_requests("/runtime/echo", "POST") == 0,
        "denied aarnn runtime requests should not reach the upstream runtime endpoint",
    )

    status, payload = request_json(
        server.base_url,
        "POST",
        "/aarnn/proxy/runtime",
        token="aarnn-use-token",
        payload=runtime_payload,
    )
    assert_status(status, 200, "aarnn runtime route allowed")
    assert_true(payload.get("success") is True, "aarnn runtime proxy should succeed with use access")
    assert_true(
        backend.count_requests("/runtime/echo", "POST") == 1,
        "allowed aarnn runtime requests should reach the upstream runtime endpoint exactly once",
    )

    backend.clear_records()
    status, _ = request_json(
        server.base_url,
        "GET",
        "/aarnn/runtime/resources",
        token="aarnn-request-token",
    )
    assert_status(status, 403, "aarnn runtime resources denied without observe access")
    assert_true(
        backend.count_requests("/runtime/api/runtime/resources", "GET") == 0,
        "denied aarnn runtime resource reads must not reach the upstream endpoint",
    )

    status, payload = request_json(
        server.base_url,
        "GET",
        "/aarnn/runtime/resources",
        token="aarnn-observe-token",
    )
    assert_status(status, 200, "aarnn runtime resources allowed with observe access")
    assert_true(payload.get("success") is True, "aarnn runtime resource read should succeed with observe access")
    assert_true(
        backend.count_requests("/runtime/api/runtime/resources", "GET") == 1,
        "allowed aarnn resource reads should reach the fixed upstream GET exactly once",
    )

    control_payload = {
        "method": "POST",
        "path": "/echo",
        "json": {"mode": "control"},
    }

    backend.clear_records()
    status, _ = request_json(
        server.base_url,
        "POST",
        "/aarnn/proxy/control",
        token="aarnn-use-token",
        payload=control_payload,
    )
    assert_status(status, 403, "aarnn control route denied")
    assert_true(
        backend.count_requests("/control/echo", "POST") == 0,
        "denied aarnn control requests should not reach the upstream control endpoint",
    )

    status, payload = request_json(
        server.base_url,
        "POST",
        "/aarnn/proxy/control",
        token="aarnn-control-token",
        payload=control_payload,
    )
    assert_status(status, 200, "aarnn control route allowed")
    assert_true(payload.get("success") is True, "aarnn control proxy should succeed with control access")
    assert_true(
        backend.count_requests("/control/echo", "POST") == 1,
        "allowed aarnn control requests should reach the upstream control endpoint exactly once",
    )


def test_gail_trading_route_authorisation(server: NmcServerProcess, backend: MockBackend) -> None:
    backend.clear_records()
    status, _ = request_json(server.base_url, "GET", "/gail/trading/status", token="continuum-observe-token")
    assert_status(status, 403, "gail trading observe route denied without gail_trading access")
    assert_true(
        backend.count_requests("/v1/trading/status", "GET") == 0,
        "denied Gail Trading status requests should not reach Gail",
    )

    status, payload = request_json(
        server.base_url,
        "GET",
        "/gail/trading/status",
        token="gail-trading-observe-token",
    )
    assert_status(status, 200, "gail trading observe route allowed")
    assert_true(
        (((payload.get("data") or {}).get("payload") or {}).get("ok")) is True,
        "Gail Trading status should proxy with observe access",
    )
    assert_true(
        backend.count_requests("/v1/trading/status", "GET") == 1,
        "allowed Gail Trading status requests should reach Gail exactly once",
    )

    status, payload = request_json(
        server.base_url,
        "GET",
        "/gail/trading/status",
        token="gail-observe-token",
    )
    assert_status(status, 200, "gail trading observe route allowed with Gail service access")
    assert_true(
        (((payload.get("data") or {}).get("payload") or {}).get("ok")) is True,
        "Gail Trading status should proxy with Gail observe access",
    )
    assert_true(
        backend.count_requests("/v1/trading/status", "GET") == 2,
        "Gail service access should reach Gail status exactly once",
    )

    backend.clear_records()
    status, payload = request_json(
        server.base_url,
        "GET",
        "/gail/trading/overview",
        token="gail-trading-observe-token",
    )
    assert_status(status, 200, "gail trading overview route allowed with observe access")
    assert_true(
        isinstance((payload.get("data") or {}).get("bridge"), dict),
        "Gail Trading overview should return an aggregated bridge payload with observe access",
    )
    recent_trades = ((payload.get("data") or {}).get("trades") or {}).get("recent") or []
    assert_true(len(recent_trades) == 1, "Gail Trading overview should expose recent trades")
    recent_trade = recent_trades[0]
    assert_true(recent_trade.get("timestamp") == 1_700_000_123, "recent trade timestamp should be canonical epoch seconds")
    assert_true(recent_trade.get("side") == "buy", "recent trade side should be canonicalized from Gail action")
    assert_true(recent_trade.get("action") == "buy", "recent trade action should remain available")
    assert_true(
        backend.count_requests("/v1/trading/status", "GET") == 1
        and backend.count_requests("/v1/trading/portfolio", "GET") == 1
        and backend.count_requests("/v1/trading/positions", "GET") == 1
        and backend.count_requests("/v1/trading/history", "GET") == 1
        and backend.count_requests("/v1/trading/logs", "GET") == 1
        and backend.count_requests("/v1/status/api-issues", "GET") == 1,
        "allowed Gail Trading overview requests should gather each upstream source exactly once",
    )

    backend.clear_records()
    status, _ = request_json(
        server.base_url,
        "POST",
        "/gail/trading/pause",
        token="gail-trading-observe-token",
        payload={},
    )
    assert_status(status, 403, "gail trading control route denied with observe access")
    assert_true(
        backend.count_requests("/v1/trading/pause", "POST") == 0,
        "denied Gail Trading control requests should not reach Gail",
    )

    status, payload = request_json(
        server.base_url,
        "POST",
        "/gail/trading/pause",
        token="gail-trading-control-token",
        payload={},
    )
    assert_status(status, 200, "gail trading control route allowed")
    assert_true(
        (((payload.get("data") or {}).get("payload") or {}).get("ok")) is True,
        "Gail Trading control should proxy with control access",
    )
    assert_true(
        backend.count_requests("/v1/trading/pause", "POST") == 1,
        "allowed Gail Trading control requests should reach Gail exactly once",
    )

    status, payload = request_json(
        server.base_url,
        "POST",
        "/gail/trading/pause",
        token="gail-control-token",
        payload={},
    )
    assert_status(status, 200, "gail trading control route allowed with Gail service access")
    assert_true(
        (((payload.get("data") or {}).get("payload") or {}).get("ok")) is True,
        "Gail Trading control should proxy with Gail control access",
    )
    assert_true(
        backend.count_requests("/v1/trading/pause", "POST") == 2,
        "Gail service control access should reach Gail pause exactly once",
    )


@contextmanager
def server_that_hangs_up() -> Iterator[tuple[str, list[bytes]]]:
    """Takes each request and closes the connection without an answer. Gives
    its address and the first line of each request it got."""
    received: list[bytes] = []
    with socket.create_server(("127.0.0.1", 0)) as listener:
        def serve() -> None:
            while True:
                try:
                    connection, _ = listener.accept()
                except OSError:
                    return
                with connection, connection.makefile("rb") as stream:
                    received.append(stream.readline().strip())
                    length = 0
                    for header in iter(stream.readline, b"\r\n"):
                        name, _, value = header.partition(b":")
                        if name.lower() == b"content-length":
                            length = int(value)
                    stream.read(length)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{listener.getsockname()[1]}", received
        finally:
            listener.shutdown(socket.SHUT_RDWR)
            thread.join(timeout=5)


def test_gail_trading_request_without_an_answer_is_recorded(backend: MockBackend) -> None:
    """Gail got the request and may have acted on it, so there must be a record."""
    with server_that_hangs_up() as (gail_url, received):
        server = NmcServerProcess(backend.base_url, provider_environment={"NMC_GAIL_BASE_URL": gail_url})
        try:
            server.start()
            status, _ = request_json(server.base_url, "POST", "/gail/trading/pause",
                                     token="gail-trading-control-token", payload={})
            assert_status(status, 502, "a pause that Gail got but did not answer")
            assert_true(received == [b"POST /v1/trading/pause HTTP/1.1"], f"Gail got the request once: {received}")
            changes = change_records(server, "gail-trading")
            assert_true(changes == [{"actor": TOKEN_IDENTITIES["gail-trading-control-token"]["user"],
                                     "operation": "pause", "upstream_status": None}],
                        f"the pause is recorded, without a status: {changes}")
        finally:
            server.stop()


def test_gail_trading_changes_are_recorded(backend: MockBackend) -> None:
    override = {"action": "hold", "exchange": "test", "symbol": "BTC/USDT", "amount_usd": 5.5,
                "reason": "words of a person", "note": "more words"}
    override_record = {"action": "hold", "exchange": "test", "symbol": "BTC/USDT", "amount_usd": 5.5,
                       "reason_length": 17, "other_fields": 1}
    config = {"evaluation_interval_seconds": 60, "target_currencies": ["BTC", "ETH"], "fuzzy_weight": None}
    actor = TOKEN_IDENTITIES["gail-trading-control-token"]["user"]
    for gail_url, wanted, upstream in (
        (backend.base_url, 200, 200),
        (f"http://127.0.0.1:{reserve_port()}", 502, None),  # sent, no answer
        ("", 503, None),  # Gail not configured, nothing sent
    ):
        environment = {"NMC_GAIL_BASE_URL": gail_url, "GAIL_BASE_URL": "", "NMC_GAIL_URL": "", "GAIL_URL": ""}
        server = NmcServerProcess(backend.base_url, provider_environment=environment)
        try:
            server.start()
            expected = []
            for operation, body, fields in (
                ("config", config, config), ("override", override, override_record),
                ("pause", {}, {}), ("resume", {}, {}), ("evaluate", {}, {}),
            ):
                path = f"/gail/trading/{operation}"
                status, _ = request_json(server.base_url, "POST", path, token="gail-trading-observe-token", payload=body)
                assert_status(status, 403, f"{path} with observe access")
                status, _ = request_json(server.base_url, "POST", path, token="gail-trading-control-token", payload=body)
                assert_status(status, wanted, f"{path} with control access")
                if wanted != 503:
                    expected.append(dict(fields, actor=actor, operation=operation, upstream_status=upstream))
            changes = change_records(server, "gail-trading")
            assert_true(changes == expected, f"recorded Gail trading changes:\n{changes}\nwanted:\n{expected}")
            assert_true("words" not in server.log_path.read_text(encoding="utf-8", errors="replace"),
                        "text written by a person may not be in the log")
        finally:
            server.stop()


def test_k8s_workload_logs_require_control_and_enforce_bounds(server: NmcServerProcess) -> None:
    valid_path = "/k8s/workload/logs?namespace=octobot&deployment=octobot"
    status, _ = request_json(server.base_url, "GET", valid_path)
    assert_status(status, 401, "workload logs require authentication")

    status, _ = request_json(
        server.base_url,
        "GET",
        valid_path,
        token="continuum-observe-token",
    )
    assert_status(status, 403, "workload logs require Continuum control access")

    status, _ = request_json(
        server.base_url,
        "GET",
        valid_path + "&since_seconds=86401",
        token="continuum-control-token",
    )
    assert_status(status, 400, "workload log age is capped at one day")

    status, _ = request_json(
        server.base_url,
        "GET",
        "/k8s/workload/logs?namespace=octobot&deployment=OctoBot",
        token="continuum-control-token",
    )
    assert_status(status, 400, "workload log target must be a Kubernetes DNS label")

    status, _ = request_json(
        server.base_url,
        "GET",
        valid_path + "&init_container=true",
        token="continuum-control-token",
    )
    assert_status(status, 400, "init-container logs require an explicit container name")

    status, _ = request_json(
        server.base_url,
        "GET",
        valid_path + "&container=bootstrap-gail-authority&init_container=maybe",
        token="continuum-control-token",
    )
    assert_status(status, 400, "init-container selection must be an explicit boolean")


def test_k8s_workload_logs_can_select_a_bounded_init_container(backend: MockBackend) -> None:
    server = NmcServerProcess(
        backend.base_url,
        cluster_id="authz-test-cluster",
        k8s_server_url=backend.base_url,
    )
    try:
        server.start()
        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/workload/logs?namespace=octobot&deployment=octobot"
            "&container=bootstrap-gail-authority&init_container=true"
            "&since_seconds=1200&tail_lines=20&previous=true",
            token="continuum-control-token",
        )
        assert_status(status, 200, "targeted bounded init-container logs through Continuum")
        data = payload.get("data", {})
        items = data.get("items", [])
        assert_true(data.get("container") == "bootstrap-gail-authority" and data.get("init_container") is True,
                    "the response must identify the exact requested init container")
        assert_true(len(items) == 1 and items[0].get("container_type") == "init",
                    "only the selected init-container stream should be returned")
        assert_true("bounded mock workload log" in items[0].get("logs", ""),
                    "the selected terminated init-container output must be returned")
        assert_true(len(backend.k8s_pod_log_queries) == 1
                    and backend.k8s_pod_log_queries[0].get("container") == ["bootstrap-gail-authority"]
                    and backend.k8s_pod_log_queries[0].get("previous") == ["1"],
                    "Continuum must fetch only the named previous init-container instance")
    finally:
        server.stop()


def test_k8s_deployment_events_use_observe_scope_and_enforce_bounds(backend_base_url: str) -> None:
    server = NmcServerProcess(
        backend_base_url,
        cluster_id="authz-test-cluster",
        load_kubeconfig=False,
    )
    try:
        server.start()
        path = (
            "/k8s/deployment/events?cluster_id=authz-test-cluster"
            "&namespace=octobot&deployment=octobot"
        )
        status, _ = request_json(server.base_url, "GET", path)
        assert_status(status, 401, "Deployment Events require authentication")

        status, _ = request_json(
            server.base_url,
            "GET",
            path,
            token="continuum-observe-token",
        )
        assert_status(status, 503, "observe scope reaches the read-only Deployment Events handler")

        status, _ = request_json(
            server.base_url,
            "GET",
            path + "&max_events=101",
            token="continuum-observe-token",
        )
        assert_status(status, 400, "Deployment Events enforce the 100-item bound")

        status, _ = request_json(
            server.base_url,
            "GET",
            path + "&max_events=1invalid",
            token="continuum-observe-token",
        )
        assert_status(status, 400, "Deployment Events reject malformed item bounds")

        wrong_cluster = path.replace("authz-test-cluster", "other-cluster")
        status, _ = request_json(
            server.base_url,
            "GET",
            wrong_cluster,
            token="continuum-observe-token",
        )
        assert_status(status, 409, "Deployment Events must match the configured Continuum context")
    finally:
        server.stop()


def test_deployment_events_report_bounded_scheduler_diagnostics(backend: MockBackend) -> None:
    server = NmcServerProcess(
        backend.base_url,
        cluster_id="authz-test-cluster",
        k8s_server_url=backend.base_url,
    )
    try:
        server.start()
        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/deployment/events?cluster_id=authz-test-cluster"
            "&namespace=octobot&deployment=octobot&max_events=20",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "bounded Deployment Events read through Continuum")
        data = payload.get("data", {})
        events = data.get("events", [])
        assert_true(data.get("event_count") == 1 and len(events) == 1,
                    "only the Event for the exact Deployment Pod UID may be returned")
        assert_true(events[0].get("reason") == "FailedScheduling"
                    and "Insufficient memory" in events[0].get("message", ""),
                    "the bounded result must preserve the scheduler's actionable reason")
        assert_true(events[0].get("pod") == "octobot-test-pod"
                    and events[0].get("node") == "qc01",
                    "each returned Event must be attributed to its Pod and node")
        assert_true(backend.k8s_event_field_selectors == ["involvedObject.uid=octobot-test-pod-uid"],
                    "Kubernetes Events must be queried with the exact Pod UID field selector")
        assert_true(backend.count_requests("/api/v1/namespaces/octobot/events", "GET") == 1,
                    "the event reader must perform one bounded namespaced Events request")
    finally:
        server.stop()


def test_deployment_events_reject_oversized_upstream_event_lists(backend: MockBackend) -> None:
    backend.k8s_event_message = "x" * (128 * 1024)
    server = NmcServerProcess(
        backend.base_url,
        cluster_id="authz-test-cluster",
        k8s_server_url=backend.base_url,
    )
    try:
        server.start()
        status, payload = request_json(
            server.base_url,
            "GET",
            "/k8s/deployment/events?cluster_id=authz-test-cluster"
            "&namespace=octobot&deployment=octobot&max_events=20",
            token="continuum-observe-token",
        )
        assert_status(status, 200, "oversized event data is reported as a bounded partial diagnostic")
        data = payload.get("data", {})
        assert_true(data.get("event_count") == 0 and data.get("error_count") == 1,
                    "oversized upstream Event lists must be dropped rather than returned")
        assert_true(data.get("truncated") is True, "oversized upstream Event lists must report truncation")
        assert_true(data.get("pods", [{}])[0].get("status_code") == 502,
                    "oversized upstream Event lists must be attributed as a safe upstream error")
    finally:
        server.stop()


def test_github_actions_routes_require_dedicated_scope_and_backend_credential(server: NmcServerProcess) -> None:
    path = "/github/actions/workflow"
    status, _ = request_json(server.base_url, "GET", path)
    assert_status(status, 401, "GitHub workflow inspection requires authentication")

    status, _ = request_json(
        server.base_url,
        "GET",
        path,
        token="continuum-control-token",
    )
    assert_status(status, 403, "general Continuum control does not imply GitHub Actions access")

    status, _ = request_json(
        server.base_url,
        "GET",
        path,
        token="github-actions-observe-token",
    )
    assert_status(status, 503, "GitHub operations remain unavailable without a protected backend credential")

    status, _ = request_json(
        server.base_url,
        "POST",
        "/github/actions/dispatch",
        token="github-actions-observe-token",
        payload={},
    )
    assert_status(status, 403, "GitHub workflow dispatch requires the dedicated control level")


def test_refiner_status_serializes_shared_kubernetes_client(backend: MockBackend) -> None:
    server = NmcServerProcess(backend.base_url, k8s_server_url=backend.base_url)
    with backend._lock:
        backend.active_k8s_requests = 0
        backend.max_concurrent_k8s_requests = 0
    try:
        server.start()
        path = "/k8s/refiner/status"
        with ThreadPoolExecutor(max_workers=12) as pool:
            responses = list(
                pool.map(
                    lambda _: request_json(
                        server.base_url,
                        "GET",
                        path,
                        token=STATIC_ADMIN_TOKEN,
                    ),
                    range(24),
                )
            )

        assert all(status == 200 for status, _ in responses), (
            "concurrent Refiner status requests must all complete successfully: "
            + repr([status for status, _ in responses])
        )
        assert all(payload.get("success") is True for _, payload in responses), (
            "concurrent Refiner status responses must retain their parsed payloads"
        )
        assert backend.count_requests(
            "/apis/apps/v1/namespaces/refiner/deployments/refiner",
            method="GET",
        ) == 24, "each Refiner status request must reach the Kubernetes API once"
        assert backend.max_concurrent_k8s_requests == 1, (
            "the shared generated Kubernetes C client must not serve overlapping requests"
        )
    finally:
        server.stop()


def test_workload_status_and_logs_use_bounded_raw_pod_lists_and_serialize(
    backend: MockBackend,
) -> None:
    deployment_path = "/apis/apps/v1/namespaces/octobot/deployments/octobot"
    pod_list_path = "/api/v1/namespaces/octobot/pods"
    container_logs_path = "/api/v1/namespaces/octobot/pods/octobot-test-pod/log"
    request_counts_before = {
        deployment_path: backend.count_requests(deployment_path, "GET"),
        pod_list_path: backend.count_requests(pod_list_path, "GET"),
        container_logs_path: backend.count_requests(container_logs_path, "GET"),
    }
    log_accept_headers_before = len(backend.k8s_pod_log_accept_headers)
    server = NmcServerProcess(
        backend.base_url,
        cluster_id="authz-test-cluster",
        k8s_server_url=backend.base_url,
    )
    with backend._lock:
        backend.active_k8s_requests = 0
        backend.max_concurrent_k8s_requests = 0
    try:
        server.start()
        status_path = (
            "/k8s/deployment/status?cluster_id=authz-test-cluster"
            "&namespace=octobot&deployment=octobot"
        )
        logs_path = "/k8s/workload/logs?namespace=octobot&deployment=octobot&tail_lines=20"

        def invoke(kind: str) -> tuple[str, int, dict[str, Any]]:
            path = status_path if kind == "status" else logs_path
            status, payload = request_json(
                server.base_url,
                "GET",
                path,
                token=STATIC_ADMIN_TOKEN,
            )
            return kind, status, payload

        kinds = ["status", "logs"] * 6
        with ThreadPoolExecutor(max_workers=12) as pool:
            responses = list(pool.map(invoke, kinds))

        assert all(status == 200 and payload.get("success") is True
                   for _, status, payload in responses), (
            "concurrent workload status/log requests must complete: "
            + repr([(kind, status) for kind, status, _ in responses])
        )
        status_payloads = [payload for kind, _, payload in responses if kind == "status"]
        assert all(payload.get("data", {}).get("container_readiness_available") is True
                   for payload in status_payloads), (
            "Deployment status must derive container readiness from a complete PodList"
        )
        assert all(payload.get("data", {}).get("continuum_configuration_enabled") is True
                   and payload.get("data", {}).get("continuum_rollout_enabled") is True
                   for payload in status_payloads), (
            "status must expose both OctoBot Continuum opt-in labels"
        )
        assert all(len(payload.get("data", {}).get("containers", [])) == 2
                   and all(item.get("ready") is True
                           for item in payload.get("data", {}).get("containers", []))
                   for payload in status_payloads), (
            "container readiness must come from Pod status, not Deployment status"
        )
        assert all(payload.get("data", {}).get("pod_diagnostics_available") is True
                   and payload.get("data", {}).get("pods", [{}])[0].get("name") == "octobot-test-pod"
                   and payload.get("data", {}).get("pods", [{}])[0].get("node") == "qc01"
                   and payload.get("data", {}).get("pods", [{}])[0].get("conditions", [{}])[0].get("reason") == "ContainersReady"
                   for payload in status_payloads), (
            "bounded deployment status must include matching pod placement and conditions"
        )
        log_payloads = [payload for kind, _, payload in responses if kind == "logs"]
        assert all(any("bounded mock workload log" in item.get("logs", "")
                       for item in payload.get("data", {}).get("items", []))
                   for payload in log_payloads), (
            "raw PodList handling must still retrieve bounded container logs"
        )
        deployment_reads = backend.count_requests(deployment_path, "GET") - request_counts_before[deployment_path]
        assert deployment_reads == 12, "each status/log request must read the selected Deployment once"
        pod_lists = backend.count_requests(pod_list_path, "GET") - request_counts_before[pod_list_path]
        assert pod_lists == 12, (
            "each request must use a bounded label-selected raw PodList"
        )
        container_log_streams = (
            backend.count_requests(container_logs_path, "GET")
            - request_counts_before[container_logs_path]
        )
        assert container_log_streams == 12, "the six log requests must read both selected container streams"
        with backend._lock:
            pod_log_accept_headers = list(backend.k8s_pod_log_accept_headers[log_accept_headers_before:])
        assert len(pod_log_accept_headers) == container_log_streams and all(
            header.strip().lower() == "application/json"
            for header in pod_log_accept_headers
        ), "pod log requests must negotiate an API representation accepted by Kubernetes"
        assert backend.max_concurrent_k8s_requests == 1, (
            "isolated generated-client response state must remain serialized across status and logs"
        )

        long_message = "image registry denied access; " * 40
        with backend._lock:
            backend.k8s_pod_status_override = {
                "phase": "Pending",
                "reason": "Unschedulable",
                "message": long_message,
                "conditions": [{
                    "type": "PodScheduled",
                    "status": "False",
                    "reason": "Unschedulable",
                    "message": long_message,
                    "lastTransitionTime": "2026-10-11T00:00:00Z",
                }],
                "containerStatuses": [{
                    "name": "octobot",
                    "ready": False,
                    "restartCount": 0,
                    "state": {"waiting": {
                        "reason": "ImagePullBackOff",
                        "message": long_message,
                    }},
                }],
                "initContainerStatuses": [],
            }
        status, payload = request_json(
            server.base_url,
            "GET",
            status_path,
            token=STATIC_ADMIN_TOKEN,
        )
        assert_status(status, 200, "pending Deployment pod diagnostic status")
        pending_pod = payload.get("data", {}).get("pods", [{}])[0]
        waiting_container = pending_pod.get("containers", [{}])[0]
        condition = pending_pod.get("conditions", [{}])[0]
        assert pending_pod.get("phase") == "Pending" and condition.get("reason") == "Unschedulable", (
            "Deployment status must return pod phase and scheduling failure reason"
        )
        assert waiting_container.get("state") == "waiting" and waiting_container.get("reason") == "ImagePullBackOff", (
            "Deployment status must return a pending container's waiting reason"
        )
        assert len(waiting_container.get("message", "")) <= 512
        assert waiting_container.get("message_truncated") is True, (
            "container state messages must be bounded and report truncation"
        )
    finally:
        server.stop()
        with backend._lock:
            backend.k8s_pod_status_override = None


def test_statefulset_status_uses_bounded_owned_pods_and_serialized_reads(backend: MockBackend) -> None:
    statefulset_path = "/apis/apps/v1/namespaces/postgres/statefulsets/postgres"
    pod_list_path = "/api/v1/namespaces/postgres/pods"
    statefulset_reads_before = backend.count_requests(statefulset_path, "GET")
    pod_lists_before = backend.count_requests(pod_list_path, "GET")
    query_count_before = len(backend.k8s_pod_list_queries)
    server = NmcServerProcess(
        backend.base_url,
        cluster_id="authz-test-cluster",
        k8s_server_url=backend.base_url,
    )
    with backend._lock:
        backend.active_k8s_requests = 0
        backend.max_concurrent_k8s_requests = 0
    try:
        server.start()
        path = (
            "/k8s/statefulset/status?cluster_id=authz-test-cluster"
            "&namespace=postgres&statefulset=postgres"
        )
        with ThreadPoolExecutor(max_workers=12) as pool:
            responses = list(
                pool.map(
                    lambda _: request_json(
                        server.base_url,
                        "GET",
                        path,
                        token="continuum-observe-token",
                    ),
                    range(12),
                )
            )

        assert all(status == 200 and payload.get("success") is True
                   for status, payload in responses), (
            "Continuum observe access must return StatefulSet status: "
            + repr([status for status, _ in responses])
        )
        data = [payload.get("data", {}) for _, payload in responses]
        for field, expected in (
            ("kind", "StatefulSet"),
            ("cluster_id", "authz-test-cluster"),
            ("healthy", True),
            ("desired_replicas", 1),
            ("ready_replicas", 1),
            ("current_revision", "postgres-revision-a"),
        ):
            actual = [item.get(field) for item in data]
            assert all(value == expected for value in actual), (
                f"StatefulSet status field {field!r} must be {expected!r}; "
                f"observed {actual!r} in {data[0]!r}"
            )
        assert all(item.get("pod_diagnostics_available") is True
                   and item.get("pod_diagnostics_truncated") is False
                   and item.get("pods", [{}])[0].get("node") == "qc01"
                   and item.get("pods", [{}])[0].get("ready") is True
                   and item.get("pods", [{}])[0].get("containers", [{}])[0].get("ready") is True
                   for item in data), "pod detail must be limited to the target StatefulSet's owned, selected Pods"
        assert backend.count_requests(statefulset_path, "GET") - statefulset_reads_before == 12
        assert backend.count_requests(pod_list_path, "GET") - pod_lists_before == 12
        with backend._lock:
            queries = list(backend.k8s_pod_list_queries[query_count_before:])
        assert len(queries) == 12 and all(
            item.get("namespace") == "postgres"
            and item.get("label_selector") == "app.kubernetes.io/name=postgres"
            and item.get("limit") == 64
            for item in queries
        ), "StatefulSet pod inspection must use its validated selector and the fixed 64-Pod bound"
        assert backend.max_concurrent_k8s_requests == 1, (
            "StatefulSet status must serialize generated Kubernetes C client reads"
        )
    finally:
        server.stop()


def main() -> int:
    if not NMC_SERVER_BIN.exists():
        print(
            f"[server-authz-test] nmc_server binary not found at {NMC_SERVER_BIN}. "
            "Build with: cmake -S nmc_server -B nmc_server/build && cmake --build nmc_server/build -j4",
            file=sys.stderr,
        )
        return 1

    backend = MockBackend()
    backend.start()
    provider_tmp_dir = tempfile.TemporaryDirectory(prefix="nmc-provider-mocks-")
    provider_home = pathlib.Path(provider_tmp_dir.name)
    aws_cli = write_mock_aws_cli(provider_home)
    gcp_cli = write_mock_provider_cli(
        provider_home,
        "gcloud",
        """#!/bin/sh
set -eu
if [ -n "${NMC_AUTH_TOKEN:-}" ]; then exit 90; fi
if [ "$1" = "projects" ] && [ "$2" = "describe" ]; then
  printf '%s\\n' '{"projectId":"demo-project-123"}'
elif [ "$1" = "compute" ] && [ "$2" = "instances" ] && [ "$3" = "list" ]; then
  printf '%s\\n' '[{"name":"worker-01","machineType":"zones/europe-west2-a/machineTypes/e2-standard-2","zone":"https://compute.googleapis.com/compute/v1/projects/demo-project-123/zones/europe-west2-a","status":"RUNNING","networkInterfaces":[{"networkIP":"10.20.0.7"}]}]'
elif [ "$1" = "compute" ] && [ "$2" = "instances" ] && [ "$3" = "describe" ]; then
  printf '%s\\n' '{"name":"worker-01","machineType":"zones/europe-west2-a/machineTypes/e2-standard-2","zone":"https://compute.googleapis.com/compute/v1/projects/demo-project-123/zones/europe-west2-a","status":"RUNNING","networkInterfaces":[{"networkIP":"10.20.0.7"}]}'
elif [ "$1" = "compute" ] && [ "$2" = "instances" ] && [ "$3" = "reset" ]; then
  printf '%s\\n' '{}'
else
  exit 64
fi
""",
    )
    azure_cli = write_mock_provider_cli(
        provider_home,
        "az",
        """#!/bin/sh
set -eu
if [ -n "${NMC_AUTH_TOKEN:-}" ]; then exit 90; fi
if [ "$1" = "account" ] && [ "$2" = "show" ]; then
  printf '%s\\n' '{"id":"00000000-0000-0000-0000-000000000000","name":"NMC test"}'
elif [ "$1" = "vm" ] && [ "$2" = "list" ]; then
  printf '%s\\n' '[{"id":"/subscriptions/00000000-0000-0000-0000-000000000000/resourceGroups/rg-test/providers/Microsoft.Compute/virtualMachines/worker-az","name":"worker-az","location":"uksouth","hardwareProfile":{"vmSize":"Standard_B2s"},"powerState":"VM running","resourceGroup":"rg-test","privateIps":"10.30.0.7"}]'
elif [ "$1" = "vm" ] && [ "$2" = "restart" ]; then
  printf '%s\\n' '{"status":"Accepted"}'
else
  exit 64
fi
""",
    )
    health_probe = lambda name: {
        "id": name,
        "url": f"{backend.base_url}/provider-health/{name}",
        "expected_status": 200,
    }
    dependency_policy = {
        "schema_version": 1,
        "dependency_graph_revision": "authz-provider-graph-v1",
        "resources": [
            {
                "provider": "aws", "scope": "123456789012", "instance_id": "i-0123456789abcdef0",
                "location": "eu-west-2", "host_health": health_probe("host-aws"),
                "dependencies": [health_probe("database")],
                "dependent_services": [health_probe("service-aws")], "allowed_actions": ["restart", "stop"],
            },
            {
                "provider": "gcp", "scope": "demo-project-123", "instance_id": "worker-01",
                "location": "europe-west2-a", "host_health": health_probe("host-gcp"),
                "dependencies": [health_probe("database")],
                "dependent_services": [health_probe("service-gcp")], "allowed_actions": ["restart"],
            },
            {
                "provider": "azure", "scope": "00000000-0000-0000-0000-000000000000",
                "instance_id": "/subscriptions/00000000-0000-0000-0000-000000000000/resourceGroups/rg-test/providers/Microsoft.Compute/virtualMachines/worker-az",
                "location": "uksouth", "host_health": health_probe("host-azure"),
                "dependencies": [], "dependent_services": [health_probe("service-azure")],
                "allowed_actions": ["restart"],
            },
        ],
        "create_profiles": [
            {
                "provider": "aws", "scope": "123456789012", "profile_id": "authz-create-profile",
                "location": "eu-west-2", "host_health": health_probe("host-created"),
                "dependencies": [health_probe("database")],
                "dependent_services": [health_probe("service-created")],
            }
        ],
    }
    policy_path = provider_home / "provider-dependency-policy.json"
    policy_path.write_text(json.dumps(dependency_policy), encoding="utf-8")
    policy_path.chmod(0o600)
    provider_environment = {
        "NMC_PROVIDER_AWS_CLI_PATH": str(aws_cli),
        "NMC_PROVIDER_GCP_CLI_PATH": str(gcp_cli),
        "NMC_PROVIDER_AZURE_CLI_PATH": str(azure_cli),
        "NMC_AWS_ALLOWED_SCOPES": "123456789012",
        "NMC_GCP_ALLOWED_SCOPES": "demo-project-123",
        "NMC_AZURE_ALLOWED_SCOPES": "00000000-0000-0000-0000-000000000000",
        "NMC_PROVIDER_MUTATIONS_ENABLED": "true",
        "NMC_PROVIDER_ALLOW_DELETE": "false",
        "NMC_PROVIDER_DEPENDENCY_POLICY_PATH": str(policy_path),
        "NMC_PROVIDER_HEALTH_TIMEOUT_SECONDS": "2",
    }
    test_provider_mutations_require_dependency_policy(backend, provider_environment)
    test_refused_requests_are_logged(backend)
    test_access_log_has_one_line_per_request(backend)
    test_access_log_lines_do_not_mix(backend)
    test_access_log_has_no_body_values(backend)
    test_bucket_and_connection_changes_are_recorded(backend)
    test_tightened_routes_warn_phase(backend)
    server = NmcServerProcess(backend.base_url, provider_environment=provider_environment)
    redfish_tmp_dir = tempfile.TemporaryDirectory(prefix="nmc-redfish-mock-")
    redfish = RedfishBmcMock(pathlib.Path(redfish_tmp_dir.name))
    redfish.start()
    try:
        server.start()
        test_auth_session_reflects_central_identity(server)
        test_auth_session_preserves_service_account_groups(server)
        test_auth_session_supports_static_admin_token(server)
        test_docs_routes_are_uncached_and_base_path_aware(server)
        test_static_admin_token_never_waits_on_central_auth(server, backend)
        test_central_auth_parallel_requests_share_one_validation(server, backend)
        test_central_auth_outage_returns_503_and_invalid_token_stays_401(server, backend)
        test_continuum_route_authorisation(server, backend)
        test_host_maintenance_routes_require_control(server)
        test_continuum_writes_need_control(server)
        test_k8s_workload_logs_require_control_and_enforce_bounds(server)
        test_k8s_workload_logs_can_select_a_bounded_init_container(backend)
        test_k8s_deployment_events_use_observe_scope_and_enforce_bounds(backend.base_url)
        test_github_actions_routes_require_dedicated_scope_and_backend_credential(server)
        test_refiner_status_serializes_shared_kubernetes_client(backend)
        test_provider_compute_lifecycle(server, backend)
        test_controller_action_rejects_malformed_body_shapes(server)
        test_global_controller_power_gate_can_be_explicitly_disabled(backend.base_url)
        test_redfish_vendor_diagnostics(server, redfish)
        test_redfish_event_subscription(server, redfish)
        test_redfish_vendor_actions(backend.base_url, redfish)
        test_ipmi_diagnostics_and_actions(backend.base_url)
        test_turingpi_diagnostics_and_actions(backend.base_url)
        test_home_assistant_reconciliation_reports_mapping_drift(server, backend)
        test_home_assistant_rejects_plain_http_hostnames(server, backend)
        test_device_inventory_rejects_hard_and_symbolic_links(server)
        test_tracey_route_authorisation(server, backend)
        test_aarnn_route_authorisation(server, backend)
        test_gail_trading_route_authorisation(server, backend)
        test_gail_trading_changes_are_recorded(backend)
        test_gail_trading_request_without_an_answer_is_recorded(backend)
        test_recovery_fails_closed_without_configured_cluster_identity(backend.base_url)
        test_recovery_fails_closed_without_authenticated_kubeconfig(backend.base_url)
        test_recovery_requires_an_explicit_valid_enable_value(backend.base_url)
        test_recovery_uses_fresh_nodelease_not_node_status_heartbeat(backend.base_url)
        test_accepted_deployment_restart_is_recorded(backend.base_url)
        test_k8s_image_rollout_requires_control_scope_and_explicit_policy(backend.base_url)
        test_octobot_image_rollout_rejects_incomplete_or_divergent_bootstrap(backend)
        test_k8s_image_rollout_updates_only_allowlisted_container_and_deduplicates(backend.base_url, backend)
        test_aarnn_fpv_storage_is_scoped_persistent_conditional_and_idempotent(backend)
        test_k8s_image_rollout_preserves_upstream_patch_rejections(backend)
        test_octobot_configuration_requires_control_scope_and_explicit_policy(backend.base_url)
        test_octobot_configuration_is_allowlisted_conditional_and_idempotent(backend.base_url, backend)
        test_workload_status_and_logs_use_bounded_raw_pod_lists_and_serialize(backend)
        test_deployment_events_report_bounded_scheduler_diagnostics(backend)
        test_deployment_events_reject_oversized_upstream_event_lists(backend)
        test_statefulset_status_uses_bounded_owned_pods_and_serialized_reads(backend)
        test_production_image_rollout_requires_stateless_zero_unavailability(backend)
    except AssertionError as exc:
        log_output = server.log_path.read_text(encoding="utf-8", errors="replace") if server.log_path.exists() else ""
        print(f"[server-authz-test] FAILED: {exc}", file=sys.stderr)
        if log_output:
            print("[server-authz-test] nmc_server log:", file=sys.stderr)
            print(log_output, file=sys.stderr)
        return 1
    finally:
        server.stop()
        provider_tmp_dir.cleanup()
        redfish.stop()
        redfish_tmp_dir.cleanup()
        backend.stop()

    print(
        "[server-authz-test] OK: validated end-to-end Continuum device inventory, DHCP, HP iLO/Dell iDRAC/MegaRAC Redfish, IPMI and Turing Pi diagnostics/actions, "
        "plus Tracey, Gail Trading and AARNN route authorisation against the real nmc_server process."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

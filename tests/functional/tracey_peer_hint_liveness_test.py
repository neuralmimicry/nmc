#!/usr/bin/env python3
"""
Peer hints are discovery, not liveness (8 Dec 2026 qc00 outage).

A Tracey agent's /status lists its peers. Continuum used to mark every listed
peer reachable and "seen now", so a dead host stayed fresh for as long as any
agent still listed it. One agent kept listing qc00 for 15 hours after it hung,
and the availability watchdog never saw the outage.

A real nmc_server polls a verified agent ("tracey-live") whose status keeps
listing three peers:
- tracey-peer: alive but never announced; a hint must still discover it and
  Continuum's own poll must prove it alive;
- tracey-gone: alive, then stopped; once its own polls fail it must go stale,
  unreachable and offline with its last-seen frozen, although it is still
  listed, and its polls must back off instead of restarting on every hint;
- tracey-ghost: never answered; it must never look seen or reachable.

It also checks the liveness-only fleet view used by the watchdog.
"""

from __future__ import annotations

import json
import pathlib
import socket
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Callable

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from tracey_discovery_security_test import (  # noqa: E402
    FLEET_KEY,
    NMC_SERVER_BIN,
    Server,
    assert_true,
    build_announcement,
    encode,
    wait_until,
)

STALE_SECONDS = 5  # the server minimum
MAX_BACKOFF_MS = 4000


class MockStatus:
    def __init__(self, host: str, body: Callable[[], dict[str, Any]]) -> None:
        self.hits = 0
        parent = self

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802
                parent.hits += 1
                payload = json.dumps(body()).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *_args: Any) -> None:
                return

        self._server = ThreadingHTTPServer((host, 0), Handler)
        self.url = f"http://{host}:{self._server.server_address[1]}"
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._server.shutdown()
        self._server.server_close()


def closed_url(host: str) -> str:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind((host, 0))
        port = sock.getsockname()[1]
    return f"http://{host}:{port}"


def main() -> int:
    if not NMC_SERVER_BIN.exists():
        print(f"[tracey-peer-hint-test] nmc_server binary not found at {NMC_SERVER_BIN}", file=sys.stderr)
        return 1
    peer = MockStatus("127.0.0.3", lambda: {"agent_id": "tracey-peer", "status": "healthy"})
    gone = MockStatus("127.0.0.5", lambda: {"agent_id": "tracey-gone", "status": "healthy"})
    ghost_url = closed_url("127.0.0.4")
    peers = [
        {"agent_id": "tracey-peer", "status_addr": peer.url},
        {"agent_id": "tracey-gone", "status_addr": gone.url},
        {"agent_id": "tracey-ghost", "status_addr": ghost_url},
    ]
    live = MockStatus("127.0.0.2", lambda: {"agent_id": "tracey-live", "status": "healthy", "peer_locations": peers})
    server = Server({
        "NMC_TRACEY_DISCOVERY_SHARED_KEYS": FLEET_KEY,
        "NMC_TRACEY_STALE_SECONDS": str(STALE_SECONDS),
        "NMC_TRACEY_STATUS_MAX_BACKOFF_MS": str(MAX_BACKOFF_MS),
    })
    try:
        server.start()
        server.send_datagram(encode(build_announcement("tracey-live", live.url)))

        # Hints still discover peers; Continuum's own poll proves them alive.
        def peer_alive() -> bool:
            agents = server.agents()
            return all(
                agents.get(a, {}).get("status") == "healthy" and agents[a].get("status_reachable") is True
                for a in ("tracey-live", "tracey-peer", "tracey-gone")
            )
        wait_until(peer_alive, 10, f"hinted peers were not discovered and polled: {server.agents()}")
        seen_alive = server.agents()["tracey-gone"]["last_seen_epoch_ms"]
        assert_true(seen_alive > 0, "a polled peer must have a last-seen time")

        # tracey-gone dies while tracey-live keeps listing it.
        gone.stop()
        stopped_at_ms = int(time.time() * 1000)

        def gone_offline() -> bool:
            agent = server.agents()["tracey-gone"]
            return (agent.get("stale") is True and agent.get("status_reachable") is False
                    and agent.get("status") == "offline" and agent.get("query_failures", 0) >= 3)
        wait_until(gone_offline, STALE_SECONDS + 15,
                   f"a listed but dead peer never went stale/unreachable: {server.agents().get('tracey-gone')}")
        agents = server.agents()
        gone_record = agents["tracey-gone"]
        assert_true(gone_record["last_seen_epoch_ms"] <= stopped_at_ms,
                    f"hints refreshed a dead peer's last-seen: {gone_record}")
        assert_true(gone_record["next_query_epoch_ms"] - gone_record["last_query_epoch_ms"] >= 2000,
                    f"hints reset a dead peer's poll backoff: {gone_record}")
        assert_true(live.hits > 5, "tracey-live must have kept listing the dead peer during the test")

        ghost = agents["tracey-ghost"]
        assert_true(ghost["last_seen_epoch_ms"] == 0 and ghost["status_reachable"] is False
                    and ghost["status"] != "healthy",
                    f"a peer that never answered looks seen or reachable: {ghost}")
        assert_true(agents["tracey-peer"]["status"] == "healthy" and agents["tracey-peer"]["stale"] is False,
                    f"a live hinted peer must stay healthy: {agents['tracey-peer']}")

        # The watchdog's liveness-only view agrees and carries no telemetry.
        status, payload = server.get("/tracey/agents?liveness_only=true")
        assert_true(status == 200, f"liveness-only view returned {status}")
        data = payload.get("data", {})
        assert_true(data.get("liveness_only") is True and data.get("status_max_backoff_ms") == MAX_BACKOFF_MS
                    and data.get("stale_after_seconds") == STALE_SECONDS, f"liveness-only header wrong: {data}")
        slim = {a["agent_id"]: a for a in data.get("agents", [])}
        assert_true(set(slim) == set(server.agents()), "liveness-only view lists different agents")
        assert_true(all("metrics" not in a and "capabilities" not in a for a in slim.values()),
                    "liveness-only view carries telemetry")
        assert_true(slim["tracey-gone"]["stale"] is True and slim["tracey-gone"]["status"] == "offline"
                    and slim["tracey-gone"]["status_reachable"] is False,
                    f"liveness-only view disagrees on the dead peer: {slim['tracey-gone']}")
        print("[tracey-peer-hint-test] passed")
        return 0
    except Exception:
        print(server.log_path.read_text(errors="replace")[-4000:], file=sys.stderr)
        raise
    finally:
        server.stop()
        live.stop()
        peer.stop()


if __name__ == "__main__":
    raise SystemExit(main())

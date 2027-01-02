#!/usr/bin/env python3
"""
Two servers never share a port or a state file, and a restart is never held up
by what the server before it left behind.

A second server would answer a part of the requests from a state of its own,
overwrite the state file of the first, cancel its provider jobs and go on with
its host maintenance. Runs real servers only; the provider command and ssh are
stand-ins that note each call.
"""

from __future__ import annotations

import json
import os
import pathlib
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.request
from typing import Any, Callable

from server_concurrency_test import ADMIN_TOKEN, NMC_SERVER_BIN, REPO_ROOT, Server, request, write_minimal_k8s_config

UNUSED_URL = "http://127.0.0.1:9"
JOBS = "/providers/compute/instances?provider=aws&scope=123456789012&region=eu-west-2"
TIME_WAIT = "06"


def new_server(**settings: str) -> Server:
    server = Server(UNUSED_URL, {"NMC_RELEASE_CHECK_URL": UNUSED_URL, "NMC_SERVER_PERSIST_FLUSH_MS": "250",
                                 "NMC_TRACEY_PERSIST_FLUSH_MS": "250", **settings})
    server._env["NMC_LOG_FILE"] = str(log_file(server))  # apart from its output, so that neither writes over the other
    return server


def log_file(server: Server) -> pathlib.Path:
    return home(server) / "nmc.log"


def wait_for(what: str, condition: Callable[[], Any], seconds: float = 10) -> Any:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        found = condition()
        if found:
            return found
        time.sleep(0.05)
    raise AssertionError(f"not within {seconds} s: {what}")


def home(server: Server) -> pathlib.Path:
    return pathlib.Path(server._env["HOME"])


def script(path: pathlib.Path, body: str) -> str:
    path.write_text("#!/bin/sh\n" + body, encoding="utf-8")
    path.chmod(0o700)
    return str(path)


def read_json(path: pathlib.Path) -> Any:
    return json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}


class FirstServer:
    """A server with saved state, two running and one waiting provider job, and a host that is being drained."""

    def __init__(self) -> None:
        self.server = new_server()
        self.guard: subprocess.Popen[bytes] | None = None
        folder, env = home(self.server), self.server._env
        self.calls = folder / "ssh-calls.txt"
        self.commands = folder / "provider-pids.txt"
        ssh = script(folder / "ssh", f"echo call >> {self.calls}\nexit 10\n")
        env["NMC_PROVIDER_AWS_CLI_PATH"] = script(
            folder / "aws", f"echo $$ >> {self.commands}\nexec sleep 60\n")
        env["NMC_AWS_ALLOWED_SCOPES"] = "123456789012"
        config = folder / "host-maintenance-config.json"
        config.write_text(json.dumps({
            "tick_seconds": 300,
            "ssh": {"path": ssh, "identity_file": str(folder / "key"), "known_hosts_file": str(folder / "known_hosts")},
            "host_wrapper": {"pending_exit_codes": [10]},
            "hosts": [{"id": "host-1", "address": "192.0.2.1"}],
        }), encoding="utf-8")
        config.chmod(0o600)
        env["NMC_HOST_MAINTENANCE_CONFIG"] = str(config)
        env["NMC_HOST_MAINTENANCE_ENABLED"] = "true"
        self.files = {
            "server state": pathlib.Path(env["NMC_SERVER_STATE_ROOT"]) / "server_state_snapshot.json",
            "Tracey state": pathlib.Path(env["NMC_TRACEY_STATE_ROOT"]) / "tracey_state_snapshot.json",
            "provider jobs": pathlib.Path(env["NMC_PROVIDER_JOB_STATE_PATH"]),
            "host maintenance": pathlib.Path(env["NMC_HOST_MAINTENANCE_STATE_PATH"]),
        }
        self.files["host maintenance"].write_text(json.dumps({"schema_version": 1, "records": [
            {"maintenance_id": "maintenance-1", "host_id": "host-1", "action": "manual_hold", "state": "draining"},
        ]}), encoding="utf-8")
        self.files["host maintenance"].chmod(0o600)

    def start(self) -> None:
        self.server.start()
        for path, body in (("/bucket/create", {"name": "kept", "location": "here", "type": "test"}),
                           ("/tracey/agents/heartbeat", {"agent_id": "kept", "status": "healthy"})):
            status = request("POST", self.server.port, path, token=ADMIN_TOKEN, payload=body)[0]
            assert status == 200, (path, status)
        for _ in range(3):
            status = request("GET", self.server.port, JOBS, token=ADMIN_TOKEN)[0]
            assert status == 202, (JOBS, status)
        wait_for("two running jobs and one that waits", lambda: self.jobs() == ["queued", "running", "running"])
        wait_for("the provider command", lambda: len(self.provider_pids()) == 2)
        wait_for("the first step of the maintenance", self.calls.exists)
        for name in ("server state", "Tracey state"):
            wait_for(f"the saved {name}", lambda: '"kept"' in self.files[name].read_text(encoding="utf-8")
                     if self.files[name].exists() else False)
        wait_for("quiet files", self.quiet)

    def jobs(self) -> list[str]:
        return sorted(job["status"] for job in read_json(self.files["provider jobs"]).get("jobs", []))

    def provider_pids(self) -> list[int]:
        return [int(line) for line in self.commands.read_text().split()] if self.commands.exists() else []

    def contents(self) -> dict[str, bytes]:
        return {name: path.read_bytes() for name, path in self.files.items()}

    def quiet(self) -> bool:
        before = self.contents()
        time.sleep(1)
        return before == self.contents()

    def signal(self, number: int) -> None:
        self.server._process.send_signal(number)

    def freeze(self) -> None:
        """Until SIGCONT. Should this test be killed before that, its pipe closes and the server is killed too."""
        self.guard = subprocess.Popen(["sh", "-c", f"read _ || kill -KILL {self.server._process.pid}"],
                                      stdin=subprocess.PIPE, start_new_session=True)
        self.signal(signal.SIGSTOP)

    def stop(self) -> None:
        pids = self.provider_pids()
        self.server.stop()
        if self.guard:
            self.guard.communicate(b"\n")
        for pid in pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass


def start_again(server: Server, port: int, *, seconds: float = 6) -> tuple[int | None, str]:
    """Starts a server with the settings of this one. Returns its exit code, None if it stayed up, and its output."""
    write_minimal_k8s_config(home(server))
    log = home(server) / "second.log"
    with log.open("w", encoding="utf-8") as output:
        process = subprocess.Popen([str(NMC_SERVER_BIN), "--port", str(port)], cwd=REPO_ROOT,
                                   env={**server._env, "NMC_LOG_FILE": str(home(server) / "second-nmc.log")},
                                   stdout=output, stderr=subprocess.STDOUT)
        try:
            code = process.wait(timeout=seconds)
        except subprocess.TimeoutExpired:
            code = None
            process.kill()  # nothing may be saved on the way out
            process.wait()
    return code, log.read_text(encoding="utf-8", errors="replace")


def connections(port: int, state: str) -> int:
    """Connections on this local port in this state, as the kernel lists them."""
    found = 0
    for line in pathlib.Path("/proc/net/tcp").read_text().splitlines()[1:]:
        fields = line.split()
        found += fields[1].endswith(f":{port:04X}") and fields[3] == state
    return found


def leave_old_connections(port: int) -> socket.socket:
    """One connection that the server closed and the client too, and one that only the server will close."""
    for closed in (True, False):
        client = socket.create_connection(("127.0.0.1", port), timeout=10)
        client.sendall(b"GET /health HTTP/1.1\r\nHost: nmc\r\n\r\n")
        assert client.recv(65536).startswith(b"HTTP/1.1 200")
        if closed:
            while client.recv(65536):  # until the server ends the idle connection
                pass
            client.close()
    wait_for("an old connection on the port", lambda: connections(port, TIME_WAIT))
    return client


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return int(probe.getsockname()[1])


# --- a second server -------------------------------------------------------

def second_start(same_port: bool) -> list[str]:
    """All that a second start with the same settings does wrong beside a running server."""
    first = FirstServer()
    wrong = []
    try:
        first.start()
        pid = first.server._process.pid
        before, calls = first.contents(), first.calls.read_text()
        first.freeze()  # so that every change comes from the second one
        code, output = start_again(first.server, first.server.port if same_port else free_port())
        after = first.contents()
        if code != 1:
            wrong.append("it stayed up" if code is None else f"it ended with {code}")
        if f"is already in use by pid {pid}." not in output:
            wrong.append(f"it did not say who uses the state: {output[-400:]!r}")
        wrong += [f"it changed the file with the {name}" for name in before if before[name] != after[name]]
        if first.jobs() != ["queued", "running", "running"]:
            wrong.append(f"the provider jobs are now {first.jobs()}")
        if first.calls.read_text() != calls:
            wrong.append("it took a step of the host maintenance")
        first.signal(signal.SIGCONT)
        if request("GET", first.server.port, "/health")[0] != 200:
            wrong.append("the first server does not answer any more")
    finally:
        first.signal(signal.SIGCONT)
        first.stop()
    return wrong


def test_second_start_on_the_same_port() -> None:
    wrong = second_start(same_port=True)
    assert not wrong, "; ".join(wrong)


def test_second_start_on_another_port() -> None:
    wrong = second_start(same_port=False)
    assert not wrong, "; ".join(wrong)


def test_one_server_per_port() -> None:
    """Also for servers that share nothing but the port."""
    first, second = new_server(), new_server()
    try:
        first.start()
        code, output = start_again(second, first.port)
        assert code == 1, "both servers run on the port" if code is None else code
        assert f"Port {first.port} could not be taken: a server answers on it." in output, output
        saved = pathlib.Path(second._env["NMC_SERVER_STATE_ROOT"]) / "server_state_snapshot.json"
        assert not saved.exists(), "the refused server had already saved a state"
    finally:
        second.stop()
        first.stop()


def test_port_that_does_not_answer() -> None:
    server = new_server()
    with socket.socket() as busy:
        busy.bind(("127.0.0.1", 0))
        busy.listen(0)
        waiting = []
        try:
            for _ in range(3):  # fills the queue of a program that takes no connection
                client = socket.socket()
                client.setblocking(False)
                client.connect_ex(busy.getsockname())
                waiting.append(client)
            time.sleep(0.2)
            code, output = start_again(server, busy.getsockname()[1])
            assert code == 1, code
            assert "no answer within 2 s, port not free." in output, output
        finally:
            for client in waiting:
                client.close()
            server.stop()


# --- what an earlier server leaves behind ----------------------------------

def restart_after(signal_number: int) -> None:
    server = new_server()
    client = None
    try:
        server.start()
        client = leave_old_connections(server.port)
        locks = list(pathlib.Path(server._env["NMC_SERVER_STATE_ROOT"]).glob("*.lock"))
        assert len(locks) == 2, f"lock files that would be left over: {locks}"
        server._process.send_signal(signal_number)
        server._process.wait(timeout=10)
        assert connections(server.port, TIME_WAIT), "no old connection is left: this would show nothing"
        server.start()  # fails when this one start is refused
    finally:
        if client:
            client.close()
        server.stop()


def test_restart_after_a_stop() -> None:
    restart_after(signal.SIGTERM)


def test_restart_after_a_kill() -> None:
    restart_after(signal.SIGKILL)


def test_start_after_an_earlier_version() -> None:
    """Earlier versions shared their port, and the kernel remembers that for their old connections."""
    server = new_server()
    try:
        with socket.socket() as earlier:
            earlier.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            earlier.bind(("0.0.0.0", server.port))
            earlier.listen()
            with socket.create_connection(("127.0.0.1", server.port)) as client:
                earlier.accept()[0].close()
                client.recv(1)
        assert connections(server.port, TIME_WAIT), "no old connection is left: this would show nothing"
        server.start()
        code, output = start_again(server, server.port)
        assert code == 1, f"a second server started beside it: {code} {output}"
    finally:
        server.stop()


def test_restart_beside_a_command_that_still_runs() -> None:
    """A provider command outlives a killed server. It must hold neither the lock nor the port."""
    first = FirstServer()
    try:
        first.start()
        first.signal(signal.SIGKILL)
        first.server._process.wait(timeout=10)
        for pid in first.provider_pids():
            os.kill(pid, 0)  # raises when the command has ended: this would show nothing
        first.server.start()
        for pid in first.provider_pids():
            os.kill(pid, 0)
    finally:
        first.stop()


# --- between the port and the first answer ---------------------------------

def test_requests_wait_until_the_state_is_loaded() -> None:
    server = new_server()
    state = pathlib.Path(server._env["NMC_SERVER_STATE_ROOT"])
    state.mkdir()
    saved = state / "server_state_snapshot.json"
    os.mkfifo(saved)  # reading it lasts until this test has written it
    answer: list[Any] = []

    def ask() -> None:
        query = urllib.request.Request(f"http://127.0.0.1:{server.port}/bucket/list",
                                       headers={"Authorization": f"Bearer {ADMIN_TOKEN}"})
        with urllib.request.urlopen(query, timeout=30) as response:
            answer.append(response.read().decode("utf-8"))

    starting = threading.Thread(target=server.start, daemon=True)
    try:
        starting.start()
        wait_for("the port", lambda: connections(server.port, "0A"))
        asking = threading.Thread(target=ask, daemon=True)
        asking.start()
        asking.join(timeout=2)
        assert asking.is_alive() and not answer, f"answered before the state was loaded: {answer}"
        saved.write_text(json.dumps({"updated_epoch_ms": 1, "payload": {"buckets": [{"name": "kept"}]}}))
        asking.join(timeout=20)
        assert answer and "kept" in answer[0], f"answered without the saved state: {answer}"
        starting.join(timeout=20)
        assert "ms after it took the port" in log_file(server).read_text(errors="replace")
    finally:
        server.stop()


def test_state_that_cannot_be_loaded_ends_the_start() -> None:
    server = new_server()
    state = pathlib.Path(server._env["NMC_SERVER_STATE_ROOT"])
    state.mkdir()
    saved = state / "server_state_snapshot.json"
    content = json.dumps({"updated_epoch_ms": 1, "payload": {"connections": [{"name": 5}]}})
    saved.write_text(content)
    try:
        code, output = start_again(server, server.port)
        assert code == 1, "it stays half up" if code is None else code
        assert "The server does not start: " in output, output
        assert saved.read_text() == content, "the state file was changed"
        assert not connections(server.port, "0A"), "the port is still taken"
    finally:
        server.stop()


# --- the folders -----------------------------------------------------------

def test_lock_files() -> None:
    first = FirstServer()
    try:
        first.start()
        for name, path in first.files.items():
            lock = path.with_name(path.name + ".lock")
            assert lock.read_text() == f"{first.server._process.pid}\n", (name, lock.read_text())
            assert lock.stat().st_mode & 0o777 == 0o600, name
    finally:
        first.stop()


def test_folder_that_cannot_be_locked() -> None:
    server = new_server()
    (home(server) / "file").write_text("")
    server._env["NMC_SERVER_STATE_ROOT"] = str(home(server) / "file" / "state")
    try:
        code, output = start_again(server, server.port)
        assert code == 1, code
        assert "file/state is missing or not writable: Not a directory." in output, output
    finally:
        server.stop()


def test_closed_without_their_folder() -> None:
    """Provider operations and host maintenance stay closed, and the server runs."""
    nowhere = pathlib.Path("/nonexistent")
    server = new_server(NMC_PROVIDER_JOB_STATE_PATH=str(nowhere / "jobs.json"),
                        NMC_HOST_MAINTENANCE_STATE_PATH=str(nowhere / "maintenance.json"))
    server._env["NMC_PROVIDER_AWS_CLI_PATH"] = script(home(server) / "aws", "exit 0\n")
    server._env["NMC_AWS_ALLOWED_SCOPES"] = "123456789012"
    try:
        server.start()
        log = server.log_path.read_text(errors="replace")
        for name in ("Provider operations", "Host maintenance"):
            line = f"[WARN] {name} stays closed: The folder {nowhere} is missing or not writable: No such file or directory."
            assert log.count(line) == 1, log
        assert request("GET", server.port, JOBS, token=ADMIN_TOKEN)[0] == 503
    finally:
        server.stop()


def main() -> int:
    if not NMC_SERVER_BIN.exists():
        print(f"[single-start-test] nmc_server binary not found at {NMC_SERVER_BIN}", file=sys.stderr)
        return 1
    failed = 0
    for test in (
        test_second_start_on_the_same_port,
        test_second_start_on_another_port,
        test_one_server_per_port,
        test_port_that_does_not_answer,
        test_restart_after_a_stop,
        test_restart_after_a_kill,
        test_start_after_an_earlier_version,
        test_restart_beside_a_command_that_still_runs,
        test_requests_wait_until_the_state_is_loaded,
        test_state_that_cannot_be_loaded_ends_the_start,
        test_lock_files,
        test_folder_that_cannot_be_locked,
        test_closed_without_their_folder,
    ):
        try:
            test()
            print(f"[single-start-test] ok: {test.__name__}", flush=True)
        except (AssertionError, OSError) as error:
            failed += 1
            print(f"[single-start-test] FAILED: {test.__name__}: {error!r}", file=sys.stderr, flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())

# NMC Testing Strategy

This repository uses a mix of static contract tests and executable CLI/server tests to protect the command surface, server safety invariants, and release workflow assumptions.

## 1. Goals

The current test suite focuses on:
- client/server interface drift
- command-to-route coverage drift
- bounded Kubernetes Deployment Event diagnostics and read-only authorisation
- adaptive loop contract drift
- Tracey per-agent status identity and follower-proxy attribution regressions
- Tracey network simulation and CLI simulation drift
- recruited-node capacity contract drift
- server guard, redaction, and route authorisation regressions
- CLI payload serialisation and failure behaviour

## 2. Test Layers

### 2.1 Contract tests

Location: `tests/contracts/`

Current tests:
- `api_route_contract_test.py`
  - extracts client endpoints from `CloudAPIClient.cpp`
  - extracts server routes from `APIRoutes.cpp`
  - fails if either side exposes routes the other side cannot address
- `command_coverage_contract_test.py`
  - walks the command graph from `nmc_client/src/main.cpp`
  - maps command implementations to `CloudAPIClient` methods
  - verifies that addressable server routes remain reachable from at least one registered CLI path
- `tracey_adaptive_contract_test.py`
  - ensures `GET /tracey/adaptive` stays registered on the server
  - checks that fallback loop synthesis, placement-policy selection, and the stable response envelope remain wired in
  - verifies that the adaptive summary still exposes the keys required by the CLI and dashboard surfaces
- `tracey_cli_simulation_contract_test.py`
  - ensures Tracey CLI simulation flags, validation, and client query wiring remain aligned
- `tracey_network_simulation_contract_test.py`
  - ensures Tracey network expansion payloads and dashboard simulation controls remain wired end to end
- `tracey_status_identity_contract_test.py`
  - ensures status polling requests the local snapshot past Tracey's follower proxy
  - verifies missing or mismatched agent identities fail closed before telemetry is stored
- `node_recruit_capacity_contract_test.py`
  - ensures recruited-node capacity and Tracey metadata remain represented in the node recruitment flow
- `change_record_account_contract_test.py`
  - Follows each use of `requestActor()` back to its routes: every one has the guard as its first statement and answers on the same thread, so a record can't have the account of another request.
- `server_safety_contract_test.py`
  - ensures guarded routes use the shared request guard
  - ensures no log statement of the server writes a request body

### 2.2 Functional CLI tests

Location: `tests/functional/`

Current test file:
- `client_cli_integration_test.py`

Covered behaviours:
- Tracey analytics query serialisation
- Tracey adaptive query serialisation
- Tracey adaptive policy query serialisation
- Tracey agent analysis query serialisation
- Tracey control payload serialisation
- Tracey heartbeat payload serialisation
- invalid adaptive policy rejection before network execution
- invalid JSON rejection before network execution
- invalid flag rejection before network execution
- malformed upstream response handling
- bounded Deployment Events query serialisation and rejection before network execution
- AARNN runtime resource reads use a dedicated Continuum observe route and reach only the fixed upstream `GET /api/runtime/resources` endpoint

The functional suite runs the real `nmc` binary against a local mock HTTP server and inspects the emitted HTTP method, path, and body.

### 2.3 Functional server authorisation tests

Location: `tests/functional/`

Current test file:
- `server_authz_integration_test.py`

Covered behaviours:
- `/auth/session` central-session identity normalisation
- static admin-token fallback for protected server routes
- Continuum observe/control route authorisation
- real-server IPMI diagnostics and controller actions against a fake `ipmitool` executable, including password/argv separation, exact target and command selection, preflight state mismatch, complete-outage recovery, host-unreachable recovery with complete hosted-service/dependency/monitoring evidence, rejection before BMC contact when that evidence is incomplete, symlink rejection, and writable-directory rejection
- real-server Turing Pi diagnostics and controller actions against a local HTTPS BMC mock, including certificate verification, slot scoping, unsupported warm-restart rejection, explicit action acknowledgement, and post-action power-state verification
- Tracey observe/use/control route authorisation
- AARNN observe/use/control route authorisation
- denied Tracey and AARNN control/runtime requests do not reach guarded upstream targets

This harness starts a real `nmc_server` process, points it at local mock HTTP dependencies, and validates the shared `service_access` contract end to end without requiring a live Kubernetes cluster.

### 2.3.1 Tracey discovery trust tests

- `tests/unit/tracey_discovery_auth_test.cpp` (CMake target `nmc_tracey_discovery_auth_test`, built with the server unless `-DNMC_SERVER_BUILD_TESTS=OFF`). It checks the BLAKE3 known-answer vectors, verifies announcements serialised and signed by Tracey's own code path (the fixtures were produced with the Rust `blake3` crate and `serde_json`), and refuses wrong keys, a redirected `status_addr`, tampered nested advertisements, re-formatted JSON, a downgrade to the legacy format, duplicate keys, a missing signature and trailing data. It also covers the bearer CIDR allowlist and address pinning.
- `tests/functional/tracey_discovery_security_test.py` runs a real `nmc_server` with discovery enabled and two mock Tracey status endpoints, one inside and one outside `NMC_TRACEY_STATUS_BEARER_CIDRS`. Forged, unsigned, wrong-key and replayed datagrams never create an agent or cause a request; a forged redirect cannot move a verified agent; the bearer token reaches only the allowlisted endpoint; and with no trusted key the UDP listener stays unbound. `tests/functional/blake3_reference.py` is a pure-Python BLAKE3 used only to sign the test datagrams.

### 2.3.2 Central-auth cache tests

- `tests/unit/bounded_lru_cache_test.cpp` (CMake target `nmc_bounded_lru_cache_test`) checks LRU eviction and that a flood of refused tokens cannot evict an accepted session.

### 2.3.3 Planned host maintenance tests

- `tests/unit/refused_request_log_test.cpp` (CMake target `nmc_refused_request_log_test`) checks the log line for a refused request: its fields, one line for repeats within 10 minutes, and that a name with a line break stays on one line. `test_refused_requests_are_logged` in `server_authz_integration_test.py` checks the same against the running server.
- `tests/unit/request_body_summary_test.cpp` (CMake target `nmc_request_body_summary_test`) checks what the access log says about a request body: the size, the field names with their limits, and never a value. `test_access_log_has_no_body_values` in `server_authz_integration_test.py` checks the same against the running server.
- `tests/unit/named_fields_test.cpp` (CMake target `nmc_named_fields_test`) checks which request fields go into the record of a change: named fields only, and the length of a text instead of the text. `server_authz_integration_test.py` checks the records of image rollouts, OctoBot settings, FPV storage, Deployment restarts, Tracey control, Gail trading, buckets and connections against the running server, and that a refused change gives none.
- `tests/unit/host_maintenance_test.cpp` (CMake target `nmc_host_maintenance_test`) drives the maintenance state machine with fake scheduler, host and AARNN ports and a simulated clock. It never reaches a host. It covers:
  - the reboot happy path and the order of cordon, drain, reboot, health, undrain and release
  - drain timeout leading to rollback
  - a wrapper refusal (exit 12) escalating to the operator, then `resume --force --reason` or `resume --from rollback`; force refused where it does not apply
  - undrain exit 13 failing at once
  - review regressions: UTF-8-safe text and state; a failed write stops steps; a throwing step frees the host; force scoped to the refused verb; residual holds keep the slot; the BMC guard across a controller's devices and inventory ids; `--from action` re-checks; the Kubernetes cordon write-ahead; file owners and state validation; lost-state marker and bounded size; process groups and the host lock
  - health failure leading to `failed`, with no undrain and no further steps
  - bounded undrain retries
  - rollback that survives a restart
  - one host at a time
  - capacity refusal
  - BMC power actions held during maintenance
  - persistence across restarts with no repeated drain or reboot
  - corrupt state holding every host
  - pre-existing drains left alone
  - automation off by default
  - parsing of `packaging/host-maintenance.example.json`
- `tests/functional/availability-watchdog.test.mjs` checks that the watchdog never treats a host under planned maintenance as an outage, and holds when the maintenance view is missing.
- `test_host_maintenance_routes_require_control` in `server_authz_integration_test.py` checks the observe and control gates of `/hosts/maintenance*`.
- `test_static_admin_token_never_waits_on_central_auth` in `server_authz_integration_test.py` makes Customers slow and asserts that static-token requests trigger no central-auth lookup.

### 2.3.4 Start, second start and restart

- `tests/unit/state_file_lock_test.cpp` (CMake target `nmc_state_file_lock_test`) checks the lock on a state file: one owner, a lock file that was left over, a folder that is missing or not writable, a file system without locks, and that child processes do not inherit the lock.
- `tests/functional/server_single_start_test.py` runs real servers. A second start with the same settings, on the same port or another one, ends with exit code 1 and leaves the state files byte for byte as they were, cancels no provider job and takes no step of the host maintenance. A restart after a stop, after a kill, after an earlier version and beside a provider command that still runs works at the first attempt. Requests wait until the state is loaded, and a state that cannot be loaded ends the start.

### 2.4 Continuum dashboard browser safety tests

Location: `tests/functional/`

Run `node tests/functional/dashboard_device_safety_browser_test.mjs` to exercise the monitoring dashboard in headless Firefox through geckodriver. The local fixture server supplies authenticated inventory and Tracey responses, then covers stale inventory, inventory HTTP 503, Tracey HTTP 503, the combined network graph/table with an exact Tracey match, and ambiguous Tracey identity handling. The tests check visible warning/empty states, graph and table drilldown, device-specific DHCP evidence, mapped controller diagnostics, and that no controller mutation request is sent without server-issued preflight.

The canonical preflight runs these browser tests when Node.js, Firefox and geckodriver are available; other build hosts report a clear skip. Set `FIREFOX_BIN` or `WEBDRIVER_BIN` to override executable discovery. Set `NMC_BROWSER_PROFILE_ROOT` when a confined browser such as Firefox Snap requires profiles to live in a specific writable directory. These tests use mock API responses and do not validate production credentials or live inventory contents.

### 2.5 vcluster safety tests

`tests/functional/vcluster_safety_test.py` runs a real `nmc_server` against a mock Kubernetes API with two NMC-managed namespaces, only one of which holds the requested StatefulSet. It checks that metrics no longer crash on a 404 namespace (the old handler freed the StatefulSet client twice), that resources and get-config use the right namespace, that get-config needs control and decodes the kubeconfig, that create needs control and refuses unmanaged namespaces, non-allowlisted images and invalid names, that a forbidden Role create fails and rolls back the namespace, and that the created Role has no wildcard or RBAC rules.

## 3. Build Validation

### 3.1 CLI build

The functional suite requires a built CLI binary.

```bash
cmake -S nmc_client -B nmc_client/build
cmake --build nmc_client/build -j4
```

Binary resolution order in the functional test is:
1. `NMC_BIN`
2. `nmc_client/build/nmc`

### 3.2 Server build

The functional server-authorisation harness requires a built server binary:

```bash
cmake -S nmc_server -B nmc_server/build
cmake --build nmc_server/build -j4
```

Binary resolution order in the server functional test is:
1. `NMC_SERVER_BIN`
2. `nmc_server/build/nmc_server`

The harness runs without a live Kubernetes cluster, but the build path is still heavier than the CLI because `nmc_server` embeds the Kubernetes C client and fetches several dependencies at configure/build time.

### 3.3 HTTP concurrency regression test

`tests/functional/server_concurrency_test.py` runs right after the server build. It starts a real `nmc_server` and holds 120 silent TCP connections, 16 idle keep-alive connections and 12 slow (3 s) Gail calls open at once. `/health` and the authenticated Tracey heartbeat must answer in under 500 ms; Gail calls over the bulkhead must get a fast 503 with `Retry-After`. It also runs the old settings (8 workers, 5 s keep-alive, no deferred accept, no bulkheads) and requires them to stall, so the test proves it can still detect the regression. A final case uses a Kubernetes mock that answers after 15 s and requires the per-handler Kubernetes deadline to bound two concurrent `/vcluster/list` calls. See `docs/ARCHITECTURE.md` section 3.3.

## 4. How To Run

From the repository root:

```bash
bash scripts/preflight.sh
```

For faster client-only local checks:

```bash
bash scripts/preflight.sh --skip-server
```

## 5. Recommended CI Gate

Minimum CI gate for this repository:
1. derive version metadata with `scripts/derive-version.sh`
2. run `scripts/preflight.sh --ci` on self-hosted Linux `X64` and `ARM64`
3. package client artifacts for Linux, Windows, and macOS across `amd64` and `arm64`
4. package server artifacts for Linux `amd64` and `arm64`
5. create the immutable release tag only after all packaging jobs succeed

## 6. What These Tests Protect

- API route additions cannot silently drift between client and server.
- Registered commands cannot stop reaching the routes they are expected to cover.
- The Tracey adaptive loop cannot quietly lose its placement-policy controls, fallback synthesis, or dashboard-facing response keys.
- Sensitive endpoints cannot quietly lose request-body redaction.
- CLI query strings and JSON payloads are checked against real process execution rather than mocked command objects.
- Shared `service_access` authorisation is validated end to end for Continuum, Tracey, and AARNN routes.
- Kubernetes Deployment Event reads require authenticated Continuum observe access, match the configured cluster identity, and verify exact Pod UID attribution.
- Denied Tracey and AARNN guarded requests are checked to ensure they do not reach protected upstream targets.
- Release tags are generated from the same build version compiled into the client and server binaries.

## 7. Current Gaps

- No automated end-to-end server-runtime test harness around a real Kubernetes cluster; the current server harness uses a real `nmc_server` process with mock upstreams.
- No property/fuzz testing for CLI parsing.
- No automated coverage today for the local `kubectl` Refiner workflows or the SSH/SCP recruitment execution path.
- No executable end-to-end test today for the full Tracey assessment plan/report cycle against a live multi-agent deployment; the current server harness covers route authorisation and guarded forwarding only.
- Dashboard browser behaviour is exercised against local mock APIs, including its combined inventory/Tracey overview; no automated browser test currently authenticates to production or exercises live device management.
- No persistence-focused tests for server restart behaviour because several server-side stores are intentionally in-memory.

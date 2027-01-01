# Security Notes

This document describes the security controls that are implemented in the current codebase and the operational controls still required outside the repository.

## 1. Scope

In scope:
- `nmc_client`
- `nmc_server`
- built-in docs served by `nmc_server`
- deployment automation in `deploy.sh` and `ansible/`

Out of scope:
- reverse proxies and TLS termination layers
- external OpenShift, OpenStack, and Proxmox portal services
- CI/CD platforms and secret stores
- organisation-level access review, monitoring, and incident response processes

## 2. Implemented Technical Controls

### 2.1 Authentication and authorisation

Server auth modes:
- `NMC_AUTH_MODE=token`: shared secret validation using `Authorization: Bearer <token>` or `X-NMC-Token`
- `NMC_AUTH_MODE=oidc`: bearer token introspection via `OIDCValidator`
- `NMC_AUTH_MODE=off`: explicit no-auth mode

Additional details:
- OIDC mode fails closed when validation is not configured correctly.
- In token mode the static `NMC_AUTH_TOKEN` is compared first, in constant
  time, so callers using it (observers, Conductor) never wait on Customers.
- Other bearer tokens are validated against `NMC_CENTRAL_AUTH_SESSION_URL`.
  Results are cached by the SHA-256 of the token in two bounded LRU caches,
  one for accepted and one for refused tokens, so a flood of random tokens
  can only churn the refused cache and never evicts a valid session.
  Concurrent requests with the same token share one lookup; waiters give up
  after three lookup timeouts. At most `NMC_CENTRAL_AUTH_MAX_INFLIGHT`
  distinct tokens are looked up at once, and further unknown tokens get 503
  immediately. The Customers host name is resolved with the lookup's own
  deadline (cpp-httplib has no DNS timeout) and the connection is pinned to
  the result. Point `NMC_CENTRAL_AUTH_SESSION_URL` at the internal Customers
  service rather than the public ingress.
- `/health` remains intentionally unauthenticated for liveness probing.
- docs routes are public when docs are enabled.

### 2.2 Request identity and request sizing

- guarded routes receive `X-Request-ID`
- caller-supplied `X-Request-ID` values are preserved
- `NMC_MAX_BODY_BYTES` limits request-body size

### 2.3 Request bodies in the access log

The access log has one line per request. For a request with a body it gives the size in bytes and, when the caller was let through, the names of the top-level JSON fields:

```
[POST] /bucket/create request_id=req-1 size=61 fields=["location","name","type"]
```

- Values are not logged, for any route.
- At most 20 names of at most 64 bytes are written, then `+N more`. A request that is refused, a sign-in, and a path the server does not have give the size only.
- For `/aarnn/proxy/*` the method and path of the proxied request are added as `upstream="POST /api/..."`, without the query.

### 2.4 Secret handling

Client-side:
- connection profiles are stored in `~/.nmc/config.json`
- file permissions are reset to owner read/write only on save
- warnings are emitted when the file is readable by group or others
- per-connection tokens can be stored locally and are used in token resolution precedence

Server-side:
- shared auth secrets and OIDC credentials are read from environment variables
- recruitment diagnostics redact sensitive runtime values before being returned

### 2.5 Input validation and execution boundaries

`node recruit` validates:
- host, user, port, node type
- tenant identifiers and environment labels
- script, binary, SSH key, and password-file paths
- Ansible extra-var keys
- binary args and other user-controlled strings for control characters

`tracey` CLI commands validate:
- JSON flags before a network call is attempted
- positive integer analytics-window flags
- required agent identifiers

`refiner` commands validate:
- manifest paths
- namespace/context strings
- rollout timeout and tail values

`k8s logs` validates DNS-label namespace/Deployment names and bounds the query
to at most 24 hours, 2,000 lines per container, 20 matching pods, 40 containers,
128 KiB per container, 1 MiB total log content and an 8 MiB serialised response.
Init-container logs are opt-in and require a validated `container` name; a
request reads only that init-container stream and may select its previous
terminated instance. They share the same bounds and access scope.
It reads one bounded pod-list page and marks the result truncated when
Kubernetes reports another page. The server derives its label selector from
the named Deployment and rejects selector expressions it cannot apply exactly.
The route requires `continuum:control`; logs are sensitive and are returned to
the caller without being stored by NMC. Workload logs use an isolated,
serialised Kubernetes client so concurrent routes cannot overwrite its response
status while a log query is in progress.

`k8s deployment-events` requires `continuum:observe`. It reads events only for
Pods selected by the named Deployment and scopes each Kubernetes Events query
to that Pod's UID, then verifies the UID again before returning an event. The
read is capped at 20 Pods, 10 Events per Pod, 100 returned Events, 128 KiB per
Kubernetes Event-list response and a 512 KiB serialised response; returned
messages are limited to 1 KiB. Kubernetes API errors are summarised without
including raw response bodies. Event data is returned to the caller and is not
stored by NMC.

`POST /k8s/deployment/image-rollout` requires `continuum:control`, an explicit
server-side policy switch, the active cluster identity and a Deployment label
opt-in. It accepts only immutable NeuralMimicry GHCR digests, uses the
caller's expected image and Kubernetes resource version as compare-and-swap
preconditions, and changes only the named container. The request and change
IDs are persisted as Pod-template annotations for deduplication and audit.
The status route is read-only and requires an authenticated kubeconfig; it
reports readiness independently from request acceptance.

### 2.5.1 vcluster

vcluster mutations and `GET /vcluster/get-config/{id}` require
`continuum:control`. Create validates names and namespaces as DNS-1123
labels, refuses existing namespaces that Continuum did not create, allows only
images listed in `NMC_VCLUSTER_ALLOWED_IMAGES` (default
`ghcr.io/loft-sh/vcluster`), and binds a namespaced Role without wildcard or
RBAC rules. Failed create steps return 502 and roll back a namespace created
by the same request. See `VCLUSTER_IMPLEMENTATION_STATUS.md`.

### 2.6 Tracey network safety

The server applies extra controls around Tracey status and control-plane communication:
- optional managed-resource enforcement via `NMC_TRACEY_ENFORCE_MANAGED_RESOURCES`
- stale-agent windows via `NMC_TRACEY_STALE_SECONDS`
- requirement grace windows via `NMC_TRACEY_REQUIREMENT_GRACE_SECONDS`
- optional discovery disable via `NMC_TRACEY_DISCOVERY_ENABLED`
- local/private address enforcement unless `NMC_TRACEY_ALLOW_PUBLIC_ADDR=true`
- optional TLS verification control via `NMC_TRACEY_TLS_VERIFY`
- optional dedicated bearer token for Tracey status polling via `NMC_TRACEY_STATUS_BEARER_TOKEN`; in shared Customers-backed auth deployments this should be Continuum's own service-account bearer token, never the static admin token

#### Discovery announcement verification

Continuum listens for Tracey discovery announcements on UDP
`NMC_TRACEY_DISCOVERY_PORT` (default 47991). Each announcement must carry the
keyed BLAKE3 signature that Tracey's gossip uses (`tracey/src/discovery.rs`):
the key is `BLAKE3(discovery.shared_key)` and the MAC covers agent ID,
version, timestamp, announce and status addresses, capabilities, coordinator
role and the digests of the nested ban, fault and probe advertisements.
Continuum recomputes the MAC from the raw datagram with the upstream BLAKE3 C
implementation and compares it in constant time against every configured key.

- `NMC_TRACEY_DISCOVERY_SHARED_KEYS`: comma-separated trusted keys (the same
  value as Tracey's `discovery.shared_key`). Several keys can be listed during
  a rotation. `NMC_TRACEY_DISCOVERY_SHARED_KEY` (one key) and
  `NMC_TRACEY_DISCOVERY_SHARED_KEY_FILE` (one key per line, `#` comments) are
  also read. Use a dedicated key, never the admin token.
- `NMC_TRACEY_REQUIRE_SIGNATURE` defaults to `true`. With no trusted key
  configured, the UDP listener is not bound at all; status polling of agents
  registered by heartbeat or provisioning continues. Setting it to `false`
  with no keys accepts unsigned announcements for display only.
- Refused datagrams (malformed, bad signature, replayed, too far in the
  future, over capacity) are counted in `GET /tracey/agents` under
  `data.discovery.rejected` and logged at most once every 10 s.
- Only signed fields are kept. Unsigned keys in the datagram (aliases such as
  `statusAddr`, Slurm snapshots, extra capability keys) are discarded, and
  duplicate top-level keys are refused.
- Verified timestamps must increase per agent, so a captured announcement
  cannot be replayed. Announcements more than 30 s in the future or older than
  `NMC_TRACEY_DISCOVERY_MAX_AGE_MS` are dropped.
- `NMC_TRACEY_MAX_AGENTS` (default 2048) caps how many agents discovery and
  peer hints may create.

#### Where the status bearer token may go

Each agent records whether its status address is trusted and where it came
from (`status_addr_trusted`, `status_addr_origin`). Trusted sources are a
verified announcement, an authenticated heartbeat, operator provisioning or
the bootstrap sidecar configuration, and peer hints reported by an already
trusted agent. An untrusted source can never replace a trusted address.

`NMC_TRACEY_STATUS_BEARER_TOKEN` is attached to a status poll or deep-dive
only when all of these hold:
1. the agent's status address is trusted;
2. every address the host resolves to lies inside
   `NMC_TRACEY_STATUS_BEARER_CIDRS` (default `127.0.0.0/8,::1/128`, the local
   sidecar only; list the fleet subnets explicitly, for example
   `127.0.0.0/8,::1/128,192.168.1.0/24`);
3. the connection is made to the address that was checked, so DNS cannot be
   rebound between the check and the connect.

Requests that fail any condition are still sent, without the token, so
unprotected status endpoints keep working. TraceyGuard control requests are
refused outright for an untrusted address. Responses are capped at
`NMC_TRACEY_STATUS_MAX_BODY_BYTES` (default 1 MiB).

### 2.7 Local command execution safety

- `refiner` shells out through quoted command arguments rather than interpolating raw command strings.
- `node recruit --direct` validates local paths and generated arguments before executing SSH/SCP.
- `--dry-run` is available for node recruitment to inspect generated commands before execution.
- Planned host maintenance ([HOST_MAINTENANCE.md](HOST_MAINTENANCE.md)) is off unless `NMC_HOST_MAINTENANCE_ENABLED=true`, and needs `continuum:control` to start, abort or resume.
  - **How commands run.** They are spawned with `posix_spawn`, never a shell. Each has an absolute path, a minimal environment, a deadline and bounded output.
  - **What a request can name.** Hosts, units, Slurm and Kubernetes node names come only from the operator's policy file, which must not be group- or world-writable. A request can name only a configured host and its listed units.
  - **SSH.** It uses `-F /dev/null`, `BatchMode`, `StrictHostKeyChecking=yes`, a pinned known_hosts file, `IdentitiesOnly` and a dedicated key read at runtime. Remote commands are absolute paths under `sudo -n`, with every argument single-quoted.
  - **Force.** The wrapper's `--force` is passed only after an operator's `resume --force` with a recorded reason, right after a refusal (exit 12), for the refused verb only, and only until that call succeeds. It never skips the wrapper's busy and failover checks.
  - **Files.** The policy, the state file and its marker must be owned by root or the server's user and not be group- or world-writable. Units and Slurm reasons read back from the state are validated like a request. A lost state file (the marker remains) holds every device.
  - **No overlapping runs.** Unit restarts, apt and the reboot run under the host-wide lock the SwarmHPC wrapper uses (`flock -n`). A busy lock or a lost SSH session waits; it never starts a second run.
  - **No BMC.** Planned maintenance never issues a BMC power action. While a host is held, the server refuses power actions for it, and for any device its controller also manages (`423 host_under_maintenance`). Maintenance host ids must be inventory device ids.

### 2.8 Records of changes

The server records who changed what for these operations. Each record is one line in the server's log, `[<label>] {<JSON>}`, and also goes to the server's event store if PostgreSQL is configured.

| Label | Route | Recorded besides `actor` and `request_id` |
|---|---|---|
| `refiner-scale` | `POST /k8s/refiner/scale` | target, `replicas_before`, `replicas_after` |
| `image-rollout` | `POST /k8s/deployment/image-rollout` | target, container, `image_before`, `image_after`, rollout request id, change id |
| `octobot-configuration` | `POST /k8s/octobot/configuration` | target, both settings before and after, configuration request id, change id |
| `aarnn-fpv-storage` | `POST /k8s/aarnn/fpv-storage` | target, container, image and job folder before and after, storage request id, change id |
| `deployment-restart` | `POST /k8s/deployment/restart` | target, recovery request id |
| `tracey-control` | `POST /tracey/agents/{id}/control` | agent id, the control fields, `upstream_status` |
| `gail-trading` | `POST /gail/trading/{config,pause,resume,override,evaluate}` | operation, the configuration or override fields, `upstream_status` |
| `bucket` | `POST /bucket/create`, `DELETE /bucket/delete/{name}` | name, action |
| `connection` | `POST /connections/make`, `POST /connections/select`, `DELETE /connections/{name}` | name, action |

- A change of a Deployment is recorded when Kubernetes has accepted it. A request to a Tracey agent or to Gail is recorded whenever it was sent; `upstream_status` is the status of the answer, or `null` if none came.
- The line is written before the caller gets the answer. The event store takes the record from a queue in its own thread, so a slow or missing database does not hold up a change or its answer.
- Only named fields are recorded. A field that is free text, such as the reason of an override, is recorded by its length (`reason_length`), and fields with other names are only counted (`other_fields`).

## 3. Public Surfaces

Public by design:
- `GET /health`
- built-in docs routes when `NMC_DOCS_ENABLED=true`

Protected by the shared guard unless auth is disabled:
- `/server/version`
- resource CRUD routes
- provider portal routes
- Tracey routes
- `/node/recruit`

## 4. Operational Controls Required Outside The Repo

These controls are still required in deployment:
- TLS termination for `nmc_server` and any proxied upstreams
- secret storage and rotation for shared tokens and OIDC credentials
- network segmentation and firewall policy
- centralised log collection and retention
- dependency scanning and patch management
- incident response procedures and evidence collection
- backup and restore testing for any persisted deployment state

## 5. Configuration Reference

### 5.1 Server auth and HTTP behaviour

- `NMC_AUTH_MODE`: `token`, `oidc`, or `off`
- `NMC_AUTH_TOKEN`: shared secret for token mode
- `NMC_CENTRAL_AUTH_SESSION_URL`, `NMC_CENTRAL_AUTH_TIMEOUT_MS` (default 3000), `NMC_CENTRAL_AUTH_CACHE_TTL_MS` (accepted tokens, default 15000)
- `NMC_CENTRAL_AUTH_NEGATIVE_CACHE_TTL_MS`: how long a refused token stays refused (default 15000)
- `NMC_CENTRAL_AUTH_CACHE_MAX_ENTRIES`: LRU bound for each of the accepted and refused caches (default 4096)
- `NMC_CENTRAL_AUTH_MAX_INFLIGHT`: distinct tokens looked up at once before callers get 503 (default 32)
- `NMC_DOCS_ENABLED`: enable/disable built-in docs routes
- `NMC_MAX_BODY_BYTES`: request body size cap
- `NMC_RELEASE_CHECK_URL`: override release-check endpoint
- HTTP worker pool and timeouts (see `docs/ARCHITECTURE.md`, "HTTP server concurrency"): `NMC_HTTP_THREADS`, `NMC_HTTP_MAX_QUEUED`, `NMC_HTTP_KEEPALIVE_TIMEOUT_SECONDS`, `NMC_HTTP_KEEPALIVE_MAX_REQUESTS`, `NMC_HTTP_READ_TIMEOUT_SECONDS`, `NMC_HTTP_WRITE_TIMEOUT_SECONDS`, `NMC_HTTP_DEFER_ACCEPT_SECONDS`, `NMC_HTTP_BULKHEADS_ENABLED`, `NMC_HTTP_BULKHEAD_WAIT_MS`, `NMC_HTTP_BULKHEAD_<DOMAIN>`
- Compatibility aliases: `NM_AUTH_MODE`, `NM_AUTH_TOKEN`, and `NM_OIDC_*`

### 5.2 OIDC validation

- `NMC_OIDC_INTROSPECTION_URL`
- `NMC_OIDC_CLIENT_ID`
- `NMC_OIDC_CLIENT_SECRET`
- `NMC_OIDC_ISSUER`
- `NMC_OIDC_AUDIENCE`
- `NMC_OIDC_ALLOWED_AUDIENCES`
- `NMC_OIDC_AUDIENCES`
- `NMC_OIDC_REQUIRED_SCOPE`
- `NMC_OIDC_REQUIRED_SCOPES`

### 5.3 Kubernetes and provider integrations

- `KUBECONFIG` or `NMC_KUBECONFIG`
- `NMC_K8S_API_URL`
- `NMC_K8S_REQUEST_TIMEOUT_SECONDS`: deadline for all Kubernetes calls one handler makes on the shared client (default 20)
- `NMC_REFINER_NAMESPACE`, `NMC_REFINER_DEPLOYMENT`: the one Deployment that `POST /k8s/refiner/scale` may change (default `refiner` in `refiner`; blank means the default)
- `NMC_REFINER_MAX_REPLICAS`: highest number of replicas that route accepts (default 1; the server does not start with a value that is not a whole number of at least 1)
- `NMC_OSHIFT_API_URL`
- `NMC_OPENSTACK_API_URL`
- `NMC_PROXMOX_API_URL`

### 5.4 Tracey behaviour

- `NMC_TRACEY_STALE_SECONDS`
- `NMC_TRACEY_ENFORCE_MANAGED_RESOURCES`
- `NMC_TRACEY_DISCOVERY_ENABLED`
- `NMC_TRACEY_ALLOW_PUBLIC_ADDR`
- `NMC_TRACEY_TLS_VERIFY`
- `NMC_TRACEY_REQUIRE_SIGNATURE` (default `true`)
- `NMC_TRACEY_DISCOVERY_SHARED_KEYS`, `NMC_TRACEY_DISCOVERY_SHARED_KEY`, `NMC_TRACEY_DISCOVERY_SHARED_KEY_FILE`
- `NMC_TRACEY_STATUS_BEARER_CIDRS` (default `127.0.0.0/8,::1/128`)
- `NMC_TRACEY_MAX_AGENTS` (default 2048)
- `NMC_TRACEY_STATUS_MAX_BODY_BYTES` (default 1048576)
- `NMC_TRACEY_REQUIREMENT_GRACE_SECONDS`
- `NMC_TRACEY_DISCOVERY_BIND_ADDR`
- `NMC_TRACEY_DISCOVERY_PORT`
- `NMC_TRACEY_DISCOVERY_MAX_AGE_MS`
- `NMC_TRACEY_STATUS_POLL_MS`
- `NMC_TRACEY_STATUS_TIMEOUT_MS`
- `NMC_TRACEY_STATUS_MAX_BACKOFF_MS`
- `NMC_TRACEY_HISTORY_MAX_SAMPLES`
- `NMC_TRACEY_AGENT_LOG_MAX_ENTRIES`
- `NMC_TRACEY_STATUS_BEARER_TOKEN`
- `NMC_TRACEY_BOOTSTRAP_LOCAL_AGENT`
- `NMC_TRACEY_LOCAL_AGENT_ID`
- `NMC_TRACEY_LOCAL_STATUS_ADDR`
- `NMC_TRACEY_CVE_ROOT`
- Compatibility aliases: `NM_TRACEY_*`

### 5.5 Recruitment and automation

- `NMC_RECRUIT_TOKEN`
- `NMC_RECRUIT_ANSIBLE_PLAYBOOK`
- `NMC_SUDO_PASSWORD`
- `NMC_BECOME_PASSWORD`

### 5.6 Client token resolution

- `NMC_OIDC_ACCESS_TOKEN`
- `NM_OIDC_ACCESS_TOKEN`
- `NMC_BEARER_TOKEN`
- `NM_BEARER_TOKEN`
- active connection token in `~/.nmc/config.json`
- `NMC_AUTH_TOKEN`
- `NM_AUTH_TOKEN`

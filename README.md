# NeuralMimicry Continuum (NMC)

## Sponsor NeuralMimicry

NMC is the open-source release and operate control plane for the NeuralMimicry platform — a C++ CLI and HTTP server providing Kubernetes management, virtual cluster orchestration, Tracey fleet telemetry, and provider portal integration for OpenShift, OpenStack, and Proxmox. NeuralMimicry is an independent open-source initiative and we rely on community support to sustain this work.

**[☕ Support us on Crowdfunder](https://www.crowdfunder.co.uk/p/qr/aWggxwPW?utm_campaign=sharemodal&utm_medium=referral&utm_source=shortlink)**

---

[![Build and Release](https://github.com/neuralmimicry/nmc/actions/workflows/build-and-release.yml/badge.svg)](https://github.com/neuralmimicry/nmc/actions/workflows/build-and-release.yml)

NeuralMimicry Continuum ships two C++ binaries:
- `nmc`: the operator CLI
- `nmc_server`: the HTTP control plane and built-in operator docs host

Together they provide connection management, Kubernetes and virtual-cluster operations, portal orchestration for OpenShift, OpenStack, and Proxmox, Tracey fleet telemetry/control plus the adaptive plan/ramp/optimise/repeat loop, Refiner deployment workflows, and Continuum node recruitment.

Within the wider NeuralMimicry estate, Continuum is the `release` and `operate` control plane. It should own deployment automation, runtime capacity, platform telemetry, cluster and VM management, and operator-facing control surfaces. Backlog governance and change planning belong in Conductor, while engineering execution belongs in Refiner.

## Lifecycle Ownership

| Lifecycle segment | Product | Expected ownership |
|---|---|---|
| `plan`, `govern` | Conductor (`../conductor`) | backlog intake, prioritisation, policy gates, release intent, and governed change orchestration |
| `code`, `build`, `test`, `iterate` | Refiner (`../rag_demo`) | assisted engineering execution, implementation plans, coding loops, validation, and iteration |
| `release`, `operate` | Continuum / NMC (`.`) | runtime provisioning, deployment, platform control, scaling, health, telemetry, and operational intervention |

## Feature Inventory

| Area | Surface | Notes |
|---|---|---|
| Connectivity | `connection`, `server`, `version` | Local connection profiles live in `~/.nmc/config.json`; selected commands also support a server-side connection registry via `--server`. |
| Core resources | `bucket`, `ssh`, `vm`, `model` | CRUD-style resource endpoints exposed through the CLI and HTTP API. Several of these server-side resources are currently in-memory and non-persistent. |
| Kubernetes | `k8s` | Cluster create/get/get-config/list/list-locations/health, bounded Deployment status/logs (including explicitly selected init containers), gated image rollout and typed OctoBot runtime-policy reconciliation through the authenticated server API. |
| Virtual clusters | `vcluster` | Create/delete/get/get-config/list plus backup/restore/config-get/config-update/metrics/health/resources. Pause, resume and upgrade are not supported yet: the server answers with an error and changes nothing. The same holds for `k8s suspend` and `k8s resume`. Advanced create configuration exists on the server API via a `config` JSON payload; the CLI create command currently exposes `name` and optional `namespace`. |
| Provider portals | `openshift`, `openstack`, `proxmox` | Capacity listing, cluster listing, cluster request, and polling status workflows against external portal APIs. |
| Tracey | `tracey` | Heartbeat ingestion, fleet inventory, analytics, the adaptive plan/ramp/optimise/repeat loop, operator-selectable placement policies, CVE status, compromise assessment, per-agent assessment plan/report flows, rack views, agent telemetry, control, deep-dive diagnostics, debounced snapshot persistence, and optional PostgreSQL history storage. |
| Node onboarding | `node recruit` | API mode through `POST /node/recruit` or direct SSH/SCP execution from the CLI host, with optional post-recruit Ansible auto-configuration. |
| Refiner | `refiner` | Local `kubectl` deploy/status/scale/logs/remove workflows; `status` and `scale` can also use the server API via `--server`. |
| Deployment | `deploy.sh`, `ansible/deploy.yml`, `scripts/install-server.sh`, `scripts/install-client.sh` | Ubuntu/systemd deployment automation plus package-native installers for the private GitHub release assets. |
| Documentation | `docs/`, `nmc_server/src/docs/` | Markdown project docs plus built-in web docs served by `nmc_server` when `NMC_DOCS_ENABLED=true`. |
| Quality gates | `tests/contracts/`, `tests/functional/` | Static client/server contract checks, route safety checks, dedicated adaptive-loop contract checks, CLI functional tests against a mock HTTP server, and a focused server authorisation harness against a real `nmc_server` process. |

## Repository Layout

- `nmc_client/`: CLI parser, commands, transport client, and models.
- `nmc_server/`: HTTP routes, Kubernetes handlers, portal clients, Tracey support, and built-in docs.
- `docs/`: architecture, workflow, security, testing, and compliance notes.
- `ansible/`: deployment playbooks, templates, and recruited-node automation.
- `tests/`: contract and functional tests.
- `deploy.sh`: local Ubuntu/systemd deployment bootstrap script.
- `scripts/install-server.sh` and `scripts/install-client.sh`: package-native Linux installers for private GitHub releases.
- `scripts/package-release.sh` and `scripts/package-release.ps1`: packaging helpers.
- `VERSION`: shared client/server release version source of truth.

## Modularisation Priority

The current `APIRoutes` split is:
- `nmc_server/src/Core/APIRoutes_DocsAuth.cpp` owns docs, login, session, health, and server-metadata route registration.
- `nmc_server/src/Core/APIRoutes_ReleaseOperate.cpp` owns release/operate registration for Refiner runtime control, VM lifecycle, and node recruitment.
- `nmc_server/src/Core/APIRoutes_ReleaseOperateExecution.cpp` owns the VM lifecycle handlers plus same-hardware capacity assessment and `/node/recruit` execution.
- `nmc_server/src/Core/APIRoutes_Tracey.cpp` owns Tracey route registration for fleet telemetry, adaptive control, assessment, and per-agent operations.
- `nmc_server/src/Core/APIRoutes_ControlSurface.cpp` owns request logging, auth/session flows, access checks, and server-metadata handlers.
- `nmc_server/src/Core/APIRoutes_TraceyAdaptiveAssessment.cpp` owns adaptive placement assembly and compromise-assessment handlers.
- `nmc_server/src/Core/APIRoutes_DomainCrud.cpp` owns bucket/connection/k8s/vcluster/model/ssh route registration, the server-side CRUD handlers, and server snapshot serialisation.
- `nmc_server/src/Core/APIRoutes_DomainProxy.cpp` owns AARNN discovery/proxy handlers, provider-portal handlers, Gail trainer/trading/status proxy handlers, and their route registration.
- `nmc gail api-issues` reads the Continuum-proxied Gail issue registry at `/gail/status/api-issues`; add `--direct --base-url <gail-url>` to call Gail's `/v1/status/api-issues` endpoint directly.
- `nmc gail trainer-status [--limit 1..25]` reads Gail's bounded active trainer, Slurm job and recent result status through Continuum's `/gail/status/training` route. The Continuum server uses its configured Gail service credential; the CLI does not connect directly to Gail.
- `nmc_server/src/Core/APIRoutes_TraceyRuntime.cpp` owns Tracey discovery, polling, state snapshots, fleet/runtime detail, analytics, and per-agent control/runtime handlers.
- `nmc_server/src/Core/APIRoutes_InternalHelpers.inl` now holds the shared internal helper layer reused by the remaining route units.

`nmc_server/src/Core/APIRoutes.cpp` is now thin bootstrap/glue: constructor/bootstrap wiring, common response helpers, and the shared `buildTraceyFleetViewFromAgents(...)` wrapper.

The large operational clusters are now split by lifecycle/domain boundary. Any further extraction from `APIRoutes.cpp` is incremental rather than structural.

## Building

### CLI (`nmc`)

```bash
cmake -S nmc_client -B nmc_client/build
cmake --build nmc_client/build -j4
```

### Server (`nmc_server`)

The server build pulls several dependencies with CMake `FetchContent` and also expects system packages such as OpenSSL, `spdlog`, `libwebsockets`, `libpq`/`libpqxx` for PostgreSQL-backed Tracey persistence, autotools, and standard build tooling.

```bash
cmake -S nmc_server -B nmc_server/build
cmake --build nmc_server/build -j4
```

If you want the host prepared end-to-end, prefer `deploy.sh` or the [Ansible deployment guide](./ansible/README.md).

## Running

### CLI basics

```bash
./nmc_client/build/nmc --help
./nmc_client/build/nmc --version
./nmc_client/build/nmc -x json connection list
./nmc_client/build/nmc -x yaml tracey fleet
```

Global output formats currently implemented are:
- default human-readable output
- `json`
- `yaml`

### Connection and server checks

```bash
./nmc_client/build/nmc connection make local http://127.0.0.1:8080 --default
./nmc_client/build/nmc connection status
./nmc_client/build/nmc server health
./nmc_client/build/nmc server version
```

### Kubernetes and vcluster workflows

```bash
./nmc_client/build/nmc k8s list
./nmc_client/build/nmc k8s health
./nmc_client/build/nmc k8s node-resources qc05
./nmc_client/build/nmc --output json k8s deployment-status --cluster-id rk1 --namespace octobot --deployment octobot
./nmc_client/build/nmc --output json k8s deployment-events --cluster-id rk1 --namespace octobot --deployment octobot --max-events 50
./nmc_client/build/nmc vcluster create demo --namespace vcluster-demo
./nmc_client/build/nmc vcluster create demo-uat --config-file ./vcluster-config.json
./nmc_client/build/nmc vcluster health demo
./nmc_client/build/nmc vcluster config-get demo
./nmc_client/build/nmc vcluster backup demo --name demo-backup
```

`vcluster-config.json` is a JSON object containing the advanced server-side vcluster configuration, such as placement, HA, ingress, security/RBAC, sync, monitoring, or Tracey metadata. The CLI validates the file locally, limits it to 1 MiB, and sends it as the nested `config` field without printing its contents.

`k8s node-resources NODE_NAME` is a read-only Continuum observation for one
named node. It reports Kubernetes capacity and allocatable quantities plus the
Metrics API usage sample, its timestamp, age and freshness. Missing Metrics API
data is returned as explicitly unavailable rather than zero. The response
does not sum scheduled Pod requests, so it does not claim scheduler request
headroom; use it as a capacity observation, not placement approval.

`k8s deployment-events` reads bounded scheduling and lifecycle Events for the
Pods selected by one Deployment. It is useful when a Pod is Pending or logs are
not yet available. Continuum checks the configured cluster identity, queries
by the exact Pod UID, and returns at most 100 Events without storing them.

OctoBot policy changes must use `nmc k8s configure-octobot` with a new
request ID, the current `octobot_config_request_id` from Deployment status as
`--expected-request-id` (empty only before the first managed change), a
reviewed change ID, and both explicit booleans. The expected request ID is a
compare-and-swap guard; stale requests are rejected.

### Provider portal workflows

```bash
./nmc_client/build/nmc openshift resources
./nmc_client/build/nmc openshift request hpc-example --org neuralmimicry --gpu-count 8 --arch amd64 --region us-east-1 --provider rosa
./nmc_client/build/nmc openshift status hpc-example --watch --until Ready --interval 10 --timeout 900

./nmc_client/build/nmc openstack resources
./nmc_client/build/nmc openstack request hpc-os --org neuralmimicry --gpu-count 8 --arch amd64 --region uk1 --provider openstack
./nmc_client/build/nmc openstack status hpc-os --watch --until Ready --interval 10 --timeout 900

./nmc_client/build/nmc proxmox resources
./nmc_client/build/nmc proxmox request hpc-pve --org neuralmimicry --gpu-count 8 --arch amd64 --region edge-1 --provider proxmox
./nmc_client/build/nmc proxmox status hpc-pve --watch --until Ready --interval 10 --timeout 900
```

### Tracey workflows

```bash
./nmc_client/build/nmc tracey fleet
./nmc_client/build/nmc tracey adaptive
./nmc_client/build/nmc tracey adaptive --policy risk
./nmc_client/build/nmc tracey agents
./nmc_client/build/nmc tracey assessment
./nmc_client/build/nmc tracey assessment-plan tracey-1
./nmc_client/build/nmc tracey assessment-report tracey-1 --payload '{"slice_id":0,"result":"ok"}'
./nmc_client/build/nmc tracey analytics --window-seconds 3600 --bucket-seconds 60
./nmc_client/build/nmc tracey analysis tracey-1 --window-seconds 7200
./nmc_client/build/nmc tracey server tracey-1
./nmc_client/build/nmc tracey gpu tracey-1 nvidia:0
./nmc_client/build/nmc tracey control tracey-1 --action clear_quarantine --reason maintenance
./nmc_client/build/nmc tracey deepdive tracey-1
```

### AARNN runtime diagnostics

```bash
./nmc_client/build/nmc aarnn runtime status
./nmc_client/build/nmc aarnn runtime resources
```

`runtime resources` reads the web-ui process RSS and available cgroup memory
counters through Continuum's dedicated observe-authorised route. It is
intended for bounded operational measurement; unavailable kernel counters are
returned as null. It does not require mutation-capable AARNN access.

### Node recruitment and Refiner workflows

```bash
./nmc_client/build/nmc node recruit \
  --host 192.168.1.60 \
  --user ubuntu \
  --ssh-key /home/me/.ssh/id_ed25519 \
  --auto-configure \
  --tenant-id acme \
  --capability apps \
  --capability kubernetes

./nmc_client/build/nmc refiner deploy --manifest ./refiner-k8s.yaml --namespace refiner
./nmc_client/build/nmc refiner status --namespace refiner
./nmc_client/build/nmc refiner scale --replicas 1 --namespace refiner --server
./nmc_client/build/nmc k8s logs --namespace octobot --deployment octobot --since-seconds 1200 --tail-lines 1000
./nmc_client/build/nmc k8s logs --namespace octobot --deployment octobot --container bootstrap-gail-authority --init-container --previous
```

`k8s logs` calls Continuum's read-only workload-log API; it does not invoke
local `kubectl`. The route requires `continuum:control` because application
logs can contain sensitive data. It selects pods from the named Deployment's
own labels and caps age, lines, pods, containers, total log content and the
serialised response. It reads one bounded pod-list page and sets `truncated`
when more matching pods remain.
For a failed init container, select exactly one by name with `--container NAME
--init-container`; add `--previous` to read its last terminated instance.

### Server

```bash
./nmc_server/build/nmc_server --port 8080 -k /etc/nmc/kubeconfig
```

When docs are enabled, `nmc_server` serves the built-in operator site from its configured docs directory (`./docs` during local builds, `/usr/share/nmc-server/docs` for packaged installs) at:
- `/`
- `/docs`
- `/login`
- `/services/health/monitoring`

The lightweight unauthenticated liveness route is `GET /health`.

## Authentication and Configuration Notes

- Server auth modes: `NMC_AUTH_MODE=token` (default), `oidc`, or `off`.
- Token mode accepts `Authorization: Bearer <token>` and `X-NMC-Token`.
- In token mode, `nmc_server` can resolve the shared Customers session payload from `service_access` and apply route-level authorisation for `continuum`, `tracey`, and `aarnn`.
- Customers-issued service-account bearer tokens are supported for backend-to-backend calls. Those principals keep only their explicit groups and do not inherit any human fallback grants.
- Every route has an explicit rule in `nmc_server/src/Core/RouteAccess.cpp`, and `nmc_route_access_test` fails when a registered route has none. A route without a rule needs `continuum:observe` for GET/HEAD and `continuum:control` for any other method. HEAD needs what GET needs.
- Current server-side service gates are:
  - `continuum:observe` for read-only Continuum routes
  - `continuum:control` for every mutating Continuum route. This covers `/connections*`, `/node/recruit` and `/k8s/refiner/scale`, and since G5 also VM, Kubernetes cluster, bucket and SSH-key create/delete/lifecycle, `/model/upload`, the OpenShift/OpenStack/Proxmox cluster requests and `GET /k8s/get-config/` (a kubeconfig). Before G5 these needed only `continuum:use`.
  - `POST /k8s/refiner/scale` changes one configured Deployment and no other. A request may leave out `namespace` and `deployment`; any other name is refused with 403. The settings are read at the start:
    - `NMC_REFINER_NAMESPACE` and `NMC_REFINER_DEPLOYMENT` (both `refiner` by default). A blank value means the default.
    - `NMC_REFINER_MAX_REPLICAS` (default `1`) is the highest number of replicas the route accepts; `0` stops Refiner. Raise it only for a Refiner that can run as several processes: its jobs and file stores expect one. The server does not start with a value that is not a whole number of at least 1.
  - A request refused with 403 because the caller's level is too low is logged as `[WARN] authz refused: {...}`, with the account, method, route pattern, required level and held level. The path as sent, headers, tokens and bodies are not in that line. The same refusal is written at most once in 10 minutes; `left_out` in the next line says how many were not written. Search for it at the start of a line (`^\[WARN\] authz refused:`): an access log line can contain the same words, because it has the path and body as the caller sent them.
  - `NMC_AUTHZ_TIGHTENED_ROUTES=warn` is the G5 rollout phase. A caller holding only a raised route's old level is let through, and the server logs a `[WARN] authz:` line naming the user and route. The default, `enforce`, refuses them with 403.
  - `continuum:control` for `POST /hosts/maintenance/{start,abort,resume}`. The reads `GET /hosts/maintenance` and `/hosts/maintenance/status` need `continuum:observe`; see [docs/HOST_MAINTENANCE.md](docs/HOST_MAINTENANCE.md).
  - `tracey:observe` for Tracey read routes, `tracey:use` for heartbeat and assessment report ingest, and `tracey:control` for other Tracey mutations
  - `aarnn:observe` for `GET /aarnn/endpoints`, `/aarnn/inventory`, and
    `/aarnn/runtime/resources`; `aarnn:use` for `/aarnn/proxy/runtime`; and
    `aarnn:control` for `/aarnn/proxy/control` and registered non-read routes
- `GET /auth/session` returns the normalised identity payload consumed by the built-in docs dashboard, including `service_access`, `visible_services`, and group visibility metadata.
- Client bearer token precedence is:
  1. `NMC_OIDC_ACCESS_TOKEN`
  2. `NM_OIDC_ACCESS_TOKEN`
  3. `NMC_BEARER_TOKEN`
  4. `NM_BEARER_TOKEN`
  5. active connection token from `~/.nmc/config.json`
  6. `NMC_AUTH_TOKEN`
  7. `NM_AUTH_TOKEN`
- Connection config permissions are hardened to owner read/write only.
- Optional node recruitment hardening:
  - `NMC_RECRUIT_TOKEN` on the server to require a second shared secret.
  - `NMC_RECRUIT_ANSIBLE_PLAYBOOK` on recruiter hosts to override the default post-recruit playbook.
  - `NMC_SUDO_PASSWORD` or `NMC_BECOME_PASSWORD` on the CLI host for non-interactive `sudo -S` / Ansible become.

## Deployment and Release

- GitHub Actions automation lives in `.github/workflows/build-and-release.yml`; the older standalone CI workflow has been folded into this single verification, packaging, version-tag, and release path.
- Every pull request and branch push runs `scripts/preflight.sh --ci` on the self-hosted Linux `X64` and `ARM64` runners.
- Default-branch pushes package release artifacts first, then create an immutable annotated tag from `scripts/derive-version.sh`, for example `v0.0.0134`, and create or update the matching GitHub release.
- Non-default branch pushes verify only, avoiding release-tag collisions across divergent branch histories.
- Manual `workflow_dispatch` runs can package any selected ref, and publish only when `publish_release` is enabled.
- Linux releases now publish `nmc-client_<version>_<arch>.deb` and `nmc-server_<version>_<arch>.deb` for `amd64` and `arm64`.
- Release packaging emits client archives for Linux, Windows, and macOS across `amd64` and `arm64`; server release artifacts are Linux-only for `amd64` and `arm64`.
- Linux client/server artifacts build on self-hosted Ubuntu runners labelled `self-hosted`, `Linux`, and either `X64` or `ARM64`; those runners must provide passwordless `sudo` for dependency installation.
- `scripts/install-client.sh` installs the private-release CLI package on Linux.
- `scripts/install-server.sh` installs the private-release server package, writes the systemd unit, and configures packaged docs/log paths.
- `deploy.sh` remains the source-build/bootstrap path for full host provisioning.
- `ansible/deploy.yml` provides the same deployment path in Ansible form.
- `VERSION` drives the shared semantic version for client and server builds.
- `scripts/derive-version.sh` turns `VERSION`, git history, and optional environment overrides into the build version, tag, commit metadata, and workflow outputs.
- `scripts/package-release.sh` and `scripts/package-release.ps1` build versioned release archives and checksum files, and Linux builds also emit Debian packages.

## Documentation Map

- [`docs/ARCHITECTURE.md`](./docs/ARCHITECTURE.md)
- [`docs/WORKFLOWS.md`](./docs/WORKFLOWS.md)
- [`docs/SECURITY.md`](./docs/SECURITY.md)
- [`docs/TESTING.md`](./docs/TESTING.md)
- [`docs/COMPLIANCE.md`](./docs/COMPLIANCE.md)
- [`IMPLEMENTATION_COMPLETE_SUMMARY.md`](./IMPLEMENTATION_COMPLETE_SUMMARY.md)
- [`VCLUSTER_IMPLEMENTATION_STATUS.md`](./VCLUSTER_IMPLEMENTATION_STATUS.md)
- [`ansible/README.md`](./ansible/README.md)

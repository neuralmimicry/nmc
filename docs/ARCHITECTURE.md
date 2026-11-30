# NMC Architecture

This document describes the runtime structure and control-plane boundaries of the NeuralMimicry Continuum codebase.

## Estate Lifecycle Role

Continuum is the estate's `release` and `operate` product. In the target split:
- Conductor owns `plan` and `govern`.
- Refiner owns `code`, `build`, `test`, and `iterate`.
- Continuum owns `release` and `operate`.

That means NMC should expose deployment, scaling, capacity, telemetry, runtime health, and platform-control contracts. It should not become the place where backlog governance or engineering change-planning logic accumulates.

## 1. Runtime Surfaces

### 1.1 `nmc_client`

The CLI is responsible for:
- command discovery and help output
- global flag handling (`--help`, `--version`, `--output`)
- argument and flag validation before network or shell execution
- HTTP transport through `CloudAPIClient`
- local-only operational workflows such as direct `node recruit` and most `refiner` commands

Primary modules:
- `nmc_client/src/CLI/`: parser, command graph, flag normalization
- `nmc_client/src/Commands/`: top-level command families and subcommands
- `nmc_client/src/Core/CloudAPIClient.*`: HTTP client, connection persistence, auth header resolution
- `nmc_client/src/Models/`: shared request/response data structures

### 1.2 `nmc_server`

The server is responsible for:
- HTTP route registration and request guards
- Kubernetes-backed handlers for `k8s` and `vcluster`
- in-memory resource handlers for several CRUD-style surfaces
- OpenShift, OpenStack, and Proxmox portal proxying
- Tracey discovery, status polling, fleet views, adaptive loop synthesis, compromise-assessment brokering, and control forwarding
- release/operate control-plane workflows consumed by operators and sibling products
- built-in operator web docs when `NMC_DOCS_ENABLED=true`

Primary modules:
- `nmc_server/src/Core/APIRoutes.*`: route registration, guards, resource handlers, Tracey state
- `nmc_server/src/Core/APIRoutes_DocsAuth.cpp`: docs, login/session, and server-metadata route registration
- `nmc_server/src/Core/APIRoutes_DomainCrud.cpp`: bucket/connection/k8s/vcluster/model/ssh route registration, CRUD handlers, and server snapshot persistence glue
- `nmc_server/src/Core/APIRoutes_DomainProxy.cpp`: AARNN discovery/proxy, provider portal handlers, Gail trading/status/API-issue proxy handlers, and their route registration
- `nmc_server/src/Core/APIRoutes_ReleaseOperate.cpp`: release/operate route registration for Refiner runtime control, VM lifecycle, and node recruitment
- `nmc_server/src/Core/APIRoutes_ReleaseOperateExecution.cpp`: VM lifecycle handlers, same-hardware recruit-capacity assessment, and node recruitment execution
- `nmc_server/src/Core/APIRoutes_Tracey.cpp`: Tracey route registration for fleet telemetry, adaptive control, assessment, and per-agent operations
- `nmc_server/src/Core/APIRoutes_ControlSurface.cpp`: request logging, auth/session flows, access checks, and server-metadata handlers
- `nmc_server/src/Core/APIRoutes_TraceyAdaptiveAssessment.cpp`: Tracey adaptive placement assembly and compromise-assessment handlers
- `nmc_server/src/Core/APIRoutes_TraceyRuntime.cpp`: Tracey discovery, polling, runtime state snapshots, analytics, fleet detail, and per-agent runtime/control handlers
- `nmc_server/src/Core/APIRoutes_InternalHelpers.inl`: shared internal helper layer used by the split route translation units
- `nmc_server/src/Core/K8sHandlers*`: Kubernetes and vcluster handlers
- `nmc_server/src/Core/K8sHandlers_Recovery.cpp`: scoped, opt-in Kubernetes workload recovery; disabled by default
- `nmc_server/src/Core/OpenShiftClient.*`: OpenShift portal transport
- `nmc_server/src/Core/OpenStackClient.*`: OpenStack portal transport
- `nmc_server/src/Core/ProxmoxClient.*`: Proxmox portal transport
- `nmc_server/src/Core/OIDCValidator.*`: RFC 7662 bearer-token introspection
- `nmc_server/src/Core/TraceyCVEIntel.*`: Tracey CVE mirror state
- `nmc_server/src/docs/`: web documentation copied into the server build directory

### 1.3 Deployment and Support Assets

- `deploy.sh`: opinionated Ubuntu/systemd bootstrap for `nmc_server`
- `ansible/`: deployment playbooks, service templates, recruited-node automation
- `tests/`: static contract checks and CLI functional tests

## 2. Control-Plane Matrix

| Surface | Primary entrypoints | Backing implementation | Current state model |
|---|---|---|---|
| Local connection profiles | `nmc connection *` | `CloudAPIClient` + `~/.nmc/config.json` | persisted locally |
| Server-side connection registry | `nmc connection status|make|drop|list|select --server` | `/connections/*` routes | in-memory on the server |
| Bucket | `nmc bucket *` | `/bucket/*` routes | in-memory |
| SSH keys | `nmc ssh *` | `/ssh/*` routes | in-memory |
| VM | `nmc vm *` | `/vm/*` routes | in-memory plus Tracey requirement hooks |
| Model upload | `nmc model upload` | `/model/upload` | request/response only; no durable model registry in this repo |
| Kubernetes clusters | `nmc k8s *` | `/k8s/*` + `K8sHandlers` | Kubernetes-backed |
| Virtual clusters | `nmc vcluster *` | `/vcluster/*` + `K8sHandlers_VCluster_*` | Kubernetes-backed workload plus in-memory config registry |
| OpenShift portal | `nmc openshift *` | `/openshift/*` + `OpenShiftClient` | proxied to external portal |
| OpenStack portal | `nmc openstack *` | `/openstack/*` + `OpenStackClient` | proxied to external portal |
| Proxmox portal | `nmc proxmox *` | `/proxmox/*` + `ProxmoxClient` | proxied to external portal |
| Tracey | `nmc tracey *` | `/tracey/*` routes | in-memory server state with debounced snapshot persistence, optional PostgreSQL history storage, discovery, status polling, adaptive-loop synthesis, and assessment handoff |
| Refiner runtime operations | `nmc refiner *` | local `kubectl` plus limited `/k8s/refiner/*` routes | release/operate platform actions against running Refiner infrastructure |
| Node recruitment | `nmc node recruit` | direct SSH/SCP or `POST /node/recruit` | imperative execution with optional Ansible follow-up |

## 3. Request Lifecycle

### 3.1 CLI to API path

1. `CLIParser` normalises global flags and resolves the command/subcommand path.
2. The selected command validates required arguments and flags.
3. The command either:
   - calls `CloudAPIClient`, or
   - executes a local workflow (`refiner`, direct `node recruit`).
4. `CloudAPIClient` resolves the active endpoint and bearer token, sends the HTTP request, and normalises the response to the shared envelope.
5. The CLI prints human-readable output by default, or JSON/YAML when requested.

### 3.2 Server request path

1. `APIRoutes` registers public docs routes, the public `/health` route, and all guarded API routes.
2. The shared guard:
   - assigns or propagates `X-Request-ID`
   - enforces `NMC_MAX_BODY_BYTES`
   - applies token or OIDC auth unless auth is disabled
3. The route handler validates payload and path parameters.
4. The handler returns the common envelope: `success`, `message`, `data`.

## 4. Authentication and Identity

Server auth modes:
- `token`: shared secret via `Authorization: Bearer` or `X-NMC-Token`
- `oidc`: bearer token introspection through `OIDCValidator`
- `off`: explicit no-auth mode

Client token precedence:
1. `NMC_OIDC_ACCESS_TOKEN`
2. `NM_OIDC_ACCESS_TOKEN`
3. `NMC_BEARER_TOKEN`
4. `NM_BEARER_TOKEN`
5. active connection token in `~/.nmc/config.json`
6. `NMC_AUTH_TOKEN`
7. `NM_AUTH_TOKEN`

Request identity:
- every guarded route gets an `X-Request-ID`
- the server preserves a caller-supplied `X-Request-ID` when present

## 5. Feature-Specific Architecture Notes

### 5.1 VCluster

The vcluster implementation is split across:
- `K8sHandlers_VCluster_Advanced.cpp`
- `K8sHandlers_VCluster_Lifecycle.cpp`
- `K8sHandlers_VCluster_Monitoring.cpp`
- `Models/VClusterConfig.h`

Important distinctions:
- the server API supports advanced create-time configuration through a nested `config` JSON payload
- the CLI exposes lifecycle, config, and monitoring subcommands; `nmc vcluster create --config-file PATH` forwards a bounded JSON object as the server's nested advanced configuration
- config metadata is stored in the server's in-memory `vclusterConfigsRef` map
- backups are stored as `ConfigMap` objects in the `vcluster-backups` namespace
- mutations and `get-config` need `continuum:control`; names, namespaces and path identifiers must be DNS-1123 labels; images must be in `NMC_VCLUSTER_ALLOWED_IMAGES`; the Role is namespaced and has no wildcard or RBAC rules (see `VCLUSTER_IMPLEMENTATION_STATUS.md`, "Access and safety rules")
- generic-client calls go through `K8sHandlers::callGeneric`, which judges success by HTTP status and frees the client and response on every path

### 5.2 Tracey

Tracey now spans four internal units plus a shared helper layer:
- `APIRoutes_Tracey.cpp` for `/tracey/*` route registration
- `APIRoutes_TraceyAdaptiveAssessment.cpp` for adaptive placement and assessment workflows
- `APIRoutes_TraceyRuntime.cpp` for discovery, polling, state snapshots, fleet/runtime detail, analytics, and agent-control plumbing
- `APIRoutes_InternalHelpers.inl` for the shared helper layer reused by the split route units

Together they provide:
- heartbeat ingestion (`/tracey/agents/heartbeat`)
- fleet summaries and analytics (`/tracey/agents`, `/tracey/fleet`, `/tracey/analytics`)
- adaptive plan/ramp/optimise/repeat synthesis (`/tracey/adaptive`)
- rack, server, GPU, and compromise views
- compromise-assessment fleet and per-agent handoff (`/tracey/assessment/fleet`, `/tracey/agents/{id}/assessment/plan`, `/tracey/agents/{id}/assessment/report`)
- control forwarding and deep-dive retrieval for individual agents
- optional local bootstrap requirement for a sidecar agent using `NMC_TRACEY_BOOTSTRAP_LOCAL_AGENT`

The adaptive loop is built server-side from cached Tracey status snapshots. When newer agents expose `continuum_loop` data directly, Continuum consumes that state. When older agents do not, `APIRoutes` synthesises a fallback loop from the available telemetry, assessment, TraceyGuard, loader-threat, and Slurm fields so the CLI and dashboards still get a stable control-plane contract.

Placement intent is operator-tunable through the `policy` query on `/tracey/adaptive` and `nmc tracey adaptive --policy ...`. The current built-in modes are:
- `balanced`
- `throughput`
- `risk`
- `energy`

That same adaptive contract drives the CLI, the built-in docs, and dashboard-facing Continuum operator views, so closed-loop behaviour is native to the existing control plane rather than a separate service.

Managed-resource enforcement is route-driven for several server-side create flows (`vm`, `k8s`, `openshift`, `openstack`, `proxmox`, `node`). The vcluster server path stores Tracey metadata in config/create responses but does not currently register the same managed-resource requirement hook.

### 5.3 Refiner

Refiner is intentionally hybrid:
- `deploy`, `logs`, and `remove` are local CLI workflows that shell out to `kubectl`
- `status` and `scale` can run locally or call server routes with `--server`

Those Continuum-backed routes are part of the `release`/`operate` lifecycle. Governed change planning belongs upstream in Conductor and Refiner, with Refiner then calling Continuum for runtime capacity, deployment, workspace, and scaling operations.

### 5.4 Built-In Docs

When enabled, `nmc_server` serves static docs from `./docs` in the server build directory. Public docs routes are intentionally unauthenticated.

## 6. State and Persistence

Persisted:
- CLI connection profiles and connection-scoped tokens in `~/.nmc/config.json`
- Kubernetes resources created in the target cluster
- vcluster backup ConfigMaps in the cluster
- Tracey CVE mirror state on disk
- Tracey snapshot state on disk (`NMC_TRACEY_STATE_ROOT`, defaulting under the server state directory)
- Tracey samples/logs and latest snapshot in PostgreSQL when `NMC_TRACEY_POSTGRES_DSN` or `NMC_POSTGRES_DSN` is configured

Non-persistent inside this repo's server process:
- bucket, SSH, VM, and several other CRUD-style resource collections
- server-side connection registry
- vcluster configuration registry (`vclusterConfigsRef`)

This means a server restart can drop some control-plane metadata even when underlying Kubernetes resources continue to exist.

## 7. Safety and Reliability Patterns

Implemented patterns include:
- request size limits
- structured error responses
- request-id propagation
- route-level auth guards
- body redaction for sensitive endpoints
- local CLI validation before network or shell execution
- connection health fallbacks (`/health`, then `/server/version`, then `/connections/status`)
- server startup release check and CLI `nmc version` release check

## 8. Current Boundaries

- Several resource families are demo-style or in-memory rather than durable services.
- The server build has a heavier dependency chain than the CLI because it embeds the Kubernetes C client.
- OpenShift, OpenStack, and Proxmox flows depend on external portal API contracts.
- Vcluster `config-update` stores new configuration metadata but does not hot-apply most changes to running workloads.
- Vcluster metrics are pod/state summaries, not full Prometheus resource telemetry.

## 9. Next Modularisation Priority

The large Tracey runtime, CRUD/proxy clusters, and release/operate execution logic are now out of `nmc_server/src/Core/APIRoutes.cpp`. The file is down to constructor/bootstrap wiring, shared response helpers, and the fleet-view glue wrapper.

That finishes the main route-level ownership split around Continuum's `release` and `operate` lifecycle. Any further breakup is optional cleanup rather than a required structural move.

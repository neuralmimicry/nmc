# NMC Workflows

This document summarizes the end-to-end workflows implemented by the CLI, the server, and the deployment automation.

## Lifecycle Positioning

Within the wider estate:
- Conductor owns `plan` and `govern`.
- Refiner owns `code`, `build`, `test`, and `iterate`.
- Continuum owns `release` and `operate`.

The workflows in this document are therefore runtime-control workflows. They provision, deploy, scale, inspect, and operate systems after change intent has already been decided elsewhere.

## 1. CLI Parsing and Output

1. `CLIParser` removes global flags from the argument stream before command dispatch.
2. Global flags currently implemented are:
   - `--help` / `-h`
   - `--version` / `-V`
   - `--output` / `-x` with default human-readable output, `json`, or `yaml`
3. Root commands are resolved from the registry built in `nmc_client/src/main.cpp`.
4. Subcommands are traversed until no deeper match exists.
5. Final-command flags are normalised to long names, so short and long flags map to the same lookup key.
6. Commands validate arguments before network or shell execution.

For `--output json` and `--output json-line`, the CLI writes one compact JSON object to stdout with `format`, `success`, `message`, and typed `data` fields. Diagnostic connection messages are written to stderr so the stdout stream can be parsed directly by scripts.

## 2. Connection Management

### 2.1 Local profile workflow

1. `CloudAPIClient` loads `~/.nmc/config.json` on startup.
2. `connection make` adds a local endpoint and optional token.
3. `connection select` changes the default endpoint.
4. `connection unset-default` clears the default and falls back to `127.0.0.1:8080`.
5. `connection set-token` and `connection clear-token` mutate the persisted per-connection token.
6. Any change is written back to disk and the file permissions are reset to owner read/write only.

### 2.2 Server-side registry workflow

The following commands accept `--server` and operate on `/connections/*` instead of the local config file:
- `connection status`
- `connection make`
- `connection drop`
- `connection list`
- `connection select`

The server-side registry is in-memory and does not currently expose token persistence or `unset-default`.

### 2.3 Connection health probe workflow

1. `nmc connection status` probes `GET /health` first.
2. If `/health` is unavailable, it falls back to `GET /server/version`.
3. If that also fails for compatibility reasons, it falls back to `GET /connections/status`.
4. `401` and `403` responses are reported as reachable endpoints that require authentication.

## 3. Server Guard Workflow

All guarded routes follow the same sequence:
1. ensure or generate `X-Request-ID`
2. reject over-sized bodies with `413`
3. apply token or OIDC auth unless auth is disabled
4. dispatch to the route handler
5. return the standard JSON envelope

Public routes:
- `/health`
- docs routes (`/`, `/docs`, `/login`, legacy `/services/health/monitoring*`) when docs are enabled

## 4. Kubernetes and VCluster Workflows

### 4.1 Kubernetes cluster workflow

1. `nmc k8s *` commands call `/k8s/*` routes.
2. `K8sHandlers` reads cluster state through the Kubernetes C client.
3. `k8s health` maps to `/k8s/healthz`.
4. `k8s suspend` and `k8s resume` are not supported yet: the routes answer with 501 and change nothing.
5. `k8s get-config` retrieves kubeconfig material for a cluster.
6. The read-only recovery preflight inspects one explicitly scoped Deployment and its Pods and Nodes; `POST /k8s/deployment/restart` remains unavailable unless `NMC_RECOVERY_ENABLED=true` is explicitly configured, the request matches `NMC_K8S_CLUSTER_ID`, and every other live safety gate passes. The switch defaults off.

### 4.2 VCluster workflow

Basic CLI workflow:
1. `vcluster create` sends `name` and optional `namespace`; `--config-file PATH` additionally sends an advanced JSON object as the nested `config` payload (maximum 1 MiB).
2. `vcluster list/get/get-config` inspect the created virtual cluster.
3. The lifecycle commands `backup` and `restore` use dedicated `/vcluster/*` routes. `pause`, `resume` and `upgrade` are not supported yet: their routes answer with 501 and change nothing.
4. Monitoring/config commands (`config-get`, `config-update`, `metrics`, `health`, `resources`) query or update vcluster metadata.

Server-side advanced workflow:
1. `POST /vcluster/create` accepts an optional nested `config` JSON payload. The CLI exposes this through `nmc vcluster create NAME --config-file PATH` and rejects unreadable files, invalid JSON, non-object JSON and oversized input before making a request.
2. The server stores a `VClusterConfig` object in memory.
3. The handler creates:
   - a namespace
   - a ServiceAccount and Role/RoleBinding when enabled
   - a StatefulSet
   - a Service
   - an optional Ingress
   - an optional PodDisruptionBudget
4. `backup` writes the stored config into a `ConfigMap` in `vcluster-backups`. It reports success only when Kubernetes returned the stored object.
5. `restore` recreates a vcluster from that saved config.
6. `config-update` replaces stored config metadata but does not fully hot-apply the change set to a running vcluster.

## 5. Provider Portal Workflows

### 5.1 OpenShift

1. The server uses `NMC_OSHIFT_API_URL` for portal communication.
2. `openshift resources` and `openshift clusters` proxy read operations.
3. `openshift request` validates the provisioning payload and forwards it.
4. `openshift status` polls cluster state until the requested target status or timeout.
5. Portal statuses are normalised to `Pending`, `Provisioning`, `Ready`, `Failed`, or `Unknown`.

### 5.2 OpenStack

1. The server uses `NMC_OPENSTACK_API_URL` or falls back to `NMC_OSHIFT_API_URL`.
2. `openstack resources` and `openstack clusters` proxy read operations.
3. `openstack request` validates and forwards the provisioning payload.
4. `openstack status` performs the same poll/until workflow as OpenShift.
5. Status values are normalised to the same common state set.

### 5.3 Proxmox

1. The server uses `NMC_PROXMOX_API_URL` or falls back to `NMC_OPENSTACK_API_URL`.
2. `proxmox resources` and `proxmox clusters` proxy read operations.
3. `proxmox request` validates and forwards the provisioning payload.
4. `proxmox status` performs the same poll/until workflow as OpenShift and OpenStack.
5. Status values are normalised to the same common state set.

## 6. Tracey Workflows

### 6.1 Ingestion and inventory

1. `tracey heartbeat` submits an agent heartbeat payload to `/tracey/agents/heartbeat`.
2. `tracey agents`, `tracey fleet`, `tracey racks`, and `tracey rack` inspect the server's fleet view.
3. The server can bootstrap a required local Tracey sidecar entry using `NMC_TRACEY_BOOTSTRAP_LOCAL_AGENT`, `NMC_TRACEY_LOCAL_AGENT_ID`, and `NMC_TRACEY_LOCAL_STATUS_ADDR`.
4. The server debounces full-state snapshot writes to `NMC_TRACEY_STATE_ROOT` and, when configured, mirrors snapshots plus samples/logs into PostgreSQL using `NMC_TRACEY_POSTGRES_DSN` or `NMC_POSTGRES_DSN`.

### 6.2 Adaptive plan/ramp/optimise/repeat workflow

- `tracey adaptive` queries `/tracey/adaptive` and returns the always-on fleet control loop used by Continuum dashboards and operator workflows.
- `tracey adaptive --policy balanced|throughput|risk|energy` applies an operator-selected placement bias before the server ranks placement candidates and recommendations.
- The server merges per-agent `continuum_loop` snapshots when agents expose them directly.
- For older agents, the server synthesises a fallback loop from the available telemetry, assessment, TraceyGuard, loader-threat, and Slurm state so the response contract stays stable.
- The response is organised around:
  - `summary` for overall mode, scores, policy, counts, and next action
  - `plan`, `ramp`, `optimise`, and `repeat` for normalised phase state
  - `recommendations`, `placement_candidates`, `gpu_candidates`, and `recent_actions` for the next scheduling cycle

### 6.3 Analytics and compromise-assessment views

- `tracey analytics` queries fleet-wide analytics with optional `window-seconds`, `bucket-seconds`, and `log-limit` parameters.
- `tracey analysis` does the same for a single agent.
- `tracey cve` exposes CVE mirror status.
- `tracey assessment` exposes fleet-wide compromise posture and assessment progress.
- `tracey assessment-plan AGENT_ID` fetches the server-generated work assignment for one agent.
- `tracey assessment-report AGENT_ID --payload JSON` submits a slice report back to the same assessment cycle.
- `tracey compromise` exposes compromise posture summaries for one agent.
- `tracey server` and `tracey gpu` inspect deeper telemetry views.

### 6.4 Control and deep-dive

1. `tracey control` submits a JSON control payload or `action`/`reason` fields.
2. `tracey deepdive` requests detailed diagnostics from the selected agent.
3. The server validates agent endpoints before proxying status, control, or deep-dive requests.
4. Tracey networking can be hardened with settings such as `NMC_TRACEY_ALLOW_PUBLIC_ADDR` and `NMC_TRACEY_TLS_VERIFY`. Discovery announcements must be signed with a key in `NMC_TRACEY_DISCOVERY_SHARED_KEYS`, and the status bearer token only goes to trusted addresses inside `NMC_TRACEY_STATUS_BEARER_CIDRS` (see `docs/SECURITY.md` section 2.6).

### 6.5 Managed-resource tracking

The server records Tracey requirements for several create/recruit flows so fleet compliance can be compared against expected managed resources. This is wired for:
- `k8s`
- `vm`
- `openshift`
- `openstack`
- `proxmox`
- `node recruit`
- local server bootstrap sidecar requirement

The vcluster server create path currently stores Tracey metadata in its config/response but does not register the same managed-resource requirement.

## 7. Node Recruitment Workflow

### 7.1 Shared validation

Before execution, `node recruit` validates:
- host, user, port, node type
- local file paths for script, binary, SSH key, and password files
- tenant metadata
- requested capabilities
- Ansible extra-var keys and values
- password-file consistency and environment fallback rules

### 7.2 API mode

1. The CLI builds a JSON payload and submits `POST /node/recruit`.
2. In script mode, the CLI uploads the script contents.
3. In binary mode, the binary path is interpreted on the server host.
4. The server performs SSH/SCP steps and optional Ansible follow-up.
5. Sensitive values are redacted from diagnostics before they are returned.

### 7.3 Direct mode

1. `--direct` keeps execution on the CLI host.
2. The CLI performs SSH/SCP directly to the target host.
3. `--dry-run` prints the generated commands without executing them.
4. `--no-sudo` disables `sudo` for remote artifact execution.

### 7.4 Auto-configure workflow

When `--auto-configure` is enabled:
1. Ansible playbook resolution order is:
   - explicit `--ansible-playbook`
   - `NMC_RECRUIT_ANSIBLE_PLAYBOOK`
   - `ansible/recruited-node.yml`
2. Capabilities are mapped into `nmc_enable_*` Ansible vars.
3. `--no-become` disables Ansible privilege escalation.
4. `--sudo-password`, `--sudo-password-file`, `NMC_SUDO_PASSWORD`, or `NMC_BECOME_PASSWORD` can provide a non-interactive become password.
5. If Tracey metadata is supplied, the server registers a managed-node requirement for later compliance checks.

## 8. Refiner Workflow

### 8.1 Local mode

1. `refiner deploy` validates the manifest path, ensures the namespace exists, runs `kubectl apply`, and waits for rollout completion.
2. `refiner status` fetches deployment, pod, and service state and summarizes replica health.
3. `refiner scale` applies a scale change and waits for rollout completion.
4. `refiner logs` fetches recent logs from `deployment/refiner`.
5. `refiner remove` deletes deployment resources and optionally the `refiner-job-data` PVC.

### 8.2 Server-backed mode

`refiner status --server` and `refiner scale --server` call dedicated `/k8s/refiner/*` routes instead of running local `kubectl`.

The server scales only the configured Deployment, up to a configured number of replicas (`NMC_REFINER_NAMESPACE`, `NMC_REFINER_DEPLOYMENT` and `NMC_REFINER_MAX_REPLICAS`, see the [README](../README.md#authentication-and-configuration-notes)). By default that is one replica, because Refiner's jobs and file stores expect a single process. The answer reports the number of replicas that Kubernetes returned, and a change that Kubernetes refuses is an error. Each accepted change writes one `[refiner-scale]` line with the account, the target, and the numbers before and after to the server's log, and the same record to the server's event store if PostgreSQL is configured.

These routes are intentionally operational. They belong in Continuum because they manipulate deployed runtime state rather than deciding what code change should be made.

### 8.3 Continuum workload log reads

`nmc k8s logs --namespace <namespace> --deployment <name>` requests recent logs
from the configured cluster through `/k8s/workload/logs`. The server resolves
the Deployment, applies its `matchLabels` selector, and returns bounded logs
from matching pods and containers. It reads one pod-list page and reports
`truncated` if Kubernetes has more matching pods. Use `--previous` for the last
terminated container instance. The route requires `continuum:control`, and it
rejects queries outside the documented time, line, pod, container, content and
serialised-response limits.

### 8.4 Continuum-managed image rollouts

`nmc k8s deployment-status --cluster-id <id> --namespace <ns> --deployment <name>`
reads bounded Deployment readiness, container image state, and up to 64 matching
Pod summaries. Each summary includes node placement, phase, scheduling conditions,
and bounded container/init-container waiting or termination details. Pod and
condition messages are capped at 512 bytes; `pod_diagnostics_available` and
`pod_diagnostics_truncated` state whether the returned diagnostics are complete.
Use this response to distinguish scheduling, image-pull, init-container, and
readiness failures before considering recovery. To change one
container, `nmc k8s rollout-image` requires the desired immutable NeuralMimicry
GHCR digest, its expected current image, and stable request/change IDs. The
server checks its active cluster context, authenticated kubeconfig, explicit
rollout policy and Deployment label opt-in before applying a conditional
patch. A successful request means Kubernetes accepted the desired image; poll
`deployment-status` until observed generation and ready replicas converge.
Both commands call Continuum rather than invoking `kubectl` on the caller.

### 8.5 Gail trainer status through Continuum

`nmc gail trainer-status --limit 10` reads the active Gail trainer snapshot,
worker and Slurm heartbeat state, exact scheduler job ID, and a bounded list of
recent training-result summaries through Continuum's `/gail/status/training`
route. The Continuum server forwards only the bounded `limit` to Gail's
`/v1/status/training` endpoint and requires both an authenticated Continuum
request and its configured Gail service credential. The result does not include
trainer logs or scan historical snapshots. Use the returned snapshot and job
identity to reconcile the actual scheduler run; an HTTP success alone does not
mean training completed or a model was promoted.

## 9. Version Check Workflow

- `nmc version` reports the local client version and, unless `--no-check` is used, checks the latest GitHub release.
- `nmc_server` performs the same release check at startup.
- `GET /server/version` exposes the server version, release-check status, and latest-version metadata through the API.
- `scripts/derive-version.sh` derives the build version, build number, commit, and release tag from `VERSION`, git history, and optional environment overrides.
- GitHub Actions compiles that derived build version into both client and server binaries.
- Default-branch pushes run verification and packaging before creating an immutable `v<build-version>` tag and publishing release assets.
- The release matrix packages client artifacts for Linux, Windows, and macOS across `amd64` and `arm64`; server artifacts are Linux-only across `amd64` and `arm64`.

## 10. Current Split State

The current structural workflow breakup inside `nmc_server/src/Core/APIRoutes.cpp` is:
- docs/auth/session/server-metadata route registration now lives in `APIRoutes_DocsAuth.cpp`
- bucket/connection/k8s/vcluster/model/ssh route registration plus CRUD/server-snapshot handlers now live in `APIRoutes_DomainCrud.cpp`
- AARNN/provider/Gail route registration and proxy handlers now live in `APIRoutes_DomainProxy.cpp`
- release/operate route registration for Refiner runtime control, VM lifecycle, and node recruitment now lives in `APIRoutes_ReleaseOperate.cpp`
- VM lifecycle implementation and node recruitment execution now live in `APIRoutes_ReleaseOperateExecution.cpp`
- Tracey route registration now lives in `APIRoutes_Tracey.cpp`
- auth/session/server-metadata request handling and access policy now live in `APIRoutes_ControlSurface.cpp`
- Tracey adaptive/assessment handler assembly now lives in `APIRoutes_TraceyAdaptiveAssessment.cpp`
- Tracey discovery, polling, state snapshots, analytics, fleet detail, and agent-control/runtime handlers now live in `APIRoutes_TraceyRuntime.cpp`

`APIRoutes.cpp` is now thin bootstrap and shared-response glue rather than a mixed operational hotspot.

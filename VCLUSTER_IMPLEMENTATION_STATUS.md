# VCluster Implementation Status

This is the current-state status for the vcluster surface in this repository.

## Capability Matrix

| Capability | Server API | CLI | Notes |
|---|---|---|---|
| Basic create | yes | yes | CLI requires `name` and accepts optional `namespace` and advanced JSON configuration. |
| Advanced create config payload | yes | yes | Available through `POST /vcluster/create` and `nmc vcluster create --config-file PATH`; the CLI accepts a JSON object up to 1 MiB and validates it before network access. |
| Delete / get / list / kubeconfig | yes | yes | Fully wired through `CloudAPIClient` and `VClusterCommands.cpp`. |
| Pause / resume | no | no | Not supported yet: the routes answer with 501 and change nothing. |
| Backup / restore | yes | yes | Backup uses `ConfigMap` storage in `vcluster-backups` and reports success only when Kubernetes returned the stored object. |
| Upgrade | no | no | Not supported yet: the route answers with 501 and changes nothing. |
| Config get / update | yes | yes | Update replaces stored config metadata but does not fully hot-apply changes. |
| Metrics / health / resources | yes | yes | Metrics are pod/state summaries, not full usage telemetry. |
| Config persistence across server restart | no | no | Config registry is in-memory. |
| PVC snapshot backup | no | no | Not implemented. |
| Managed-resource Tracey hook on vcluster create | no | no | Other resource families have this; vcluster create currently does not. |

## Route Inventory

Registered vcluster routes:
- `POST /vcluster/create`
- `DELETE /vcluster/delete/{id}`
- `GET /vcluster/get/{id}`
- `GET /vcluster/list`
- `GET /vcluster/get-config/{id}`
- `POST /vcluster/pause/{id}`
- `POST /vcluster/resume/{id}`
- `POST /vcluster/backup/{id}`
- `POST /vcluster/restore`
- `POST /vcluster/upgrade/{id}`
- `GET /vcluster/config/{id}`
- `PUT /vcluster/config/{id}`
- `GET /vcluster/metrics/{id}`
- `GET /vcluster/health/{id}`
- `GET /vcluster/resources/{id}`

## Access and safety rules

- Every non-GET vcluster route and `GET /vcluster/get-config/{id}` require
  `continuum:control`; the other GET routes require `continuum:observe`.
  `get-config` returns the decoded vcluster admin kubeconfig with
  `Cache-Control: no-store`.
- `{id}`, `name`, `namespace` and `service_account_name` must be DNS-1123
  labels (lower-case letters, digits and `-`, at most 63 characters);
  anything else is refused with 400 before Kubernetes is called.
- `create` reuses an existing namespace only when it carries
  `vcluster.loft.sh/managed-by=nmc-server`; any other existing namespace is
  refused with 409.
- The vcluster image repository must be in `NMC_VCLUSTER_ALLOWED_IMAGES`
  (comma separated; an entry ending in `/` allows that prefix). The default
  is `ghcr.io/loft-sh/vcluster`.
- The ServiceAccount's Role is limited to workload objects in its own host
  namespace (pods, services, endpoints, configmaps, secrets, PVCs, service
  accounts, events, endpoint slices, ingresses; read-only apps objects). It
  grants nothing in the RBAC API group and no wildcards. A Role left by an
  older Continuum is replaced on the next create.
- Each create step is judged by its Kubernetes HTTP status. If a step fails,
  the request returns 502 and a namespace created by that request is deleted.
- Lookups (`metrics`, `resources`, `get-config`) only consider namespaces and
  StatefulSets labelled as NMC-managed and only count a 200 read as found.

## CLI Inventory

Registered CLI subcommands:
- `create`
- `delete`
- `get`
- `get-config`
- `list`
- `pause`
- `resume`
- `backup`
- `restore`
- `upgrade`
- `config-get`
- `config-update`
- `metrics`
- `health`
- `resources`

## Current Operational Guidance

Use the CLI for day-to-day vcluster lifecycle, inspection, and configuration metadata workflows.

Use `nmc vcluster create NAME --config-file PATH` for advanced create-time settings such as:
- placement
- HA
- ingress/service settings
- security/RBAC options
- sync configuration
- monitoring configuration
- embedded Tracey metadata

Use the raw server API only when integrating a caller that already constructs the nested configuration request.

## Known Follow-On Improvements

The most natural next implementation steps would be:
1. make `vclusterConfigsRef` durable across server restarts
2. hot-apply more config changes in `config-update`
3. integrate real metrics backends for richer `metrics` output
4. add the same Tracey managed-resource hook that exists for other server-side create flows

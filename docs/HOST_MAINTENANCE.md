# Planned host maintenance

Continuum (`nmc_server`) can take one host out of service on purpose, maintain it
and bring it back:

1. Cordon the host in every scheduler.
2. Drain its work to the rest of the estate.
3. Run the maintenance action: restart units, reboot, upgrade, or hold.
4. Wait until the host is healthy.
5. Undrain the host, release the schedulers and let the services rebalance.

This is planned maintenance. It is separate from outage recovery
([RECOVERY.md](RECOVERY.md)), which power-cycles a host that is proven down.
The two never act on the same host at once (see
[The IPMI watchdog](#the-ipmi-watchdog)).

The owner set these rules on 10 Dec 2026:

- **No unattended restart.** A host is restarted only when it is quiet and its
  services' own failover picks up the work.
- **Drain, maintain, rejoin.** Continuum evicts, migrates or fails over the
  services to free the host, so it can be restarted, upgraded or repaired.
  It then rejoins the estate and the load rebalances.
- **Never BMC/IPMI for planned maintenance.** A reboot is `systemctl reboot` on
  the host itself.

## Contents

- [Using it](#using-it)
- [The state machine](#the-state-machine)
- [How each step reaches the hosts](#how-each-step-reaches-the-hosts)
- [Per service: drain, rejoin, rebalance and gaps](#per-service-drain-rejoin-rebalance-and-gaps)
- [Capacity check](#capacity-check)
- [The IPMI watchdog](#the-ipmi-watchdog)
- [Configuration](#configuration)
- [API](#api)
- [Observability](#observability)
- [Automation (off by default)](#automation-off-by-default)
- [When an operation fails](#when-an-operation-fails)
- [Tests](#tests)
- [Decisions left to the owner](#decisions-left-to-the-owner)

## Using it

```bash
# What would happen, without starting anything: blockers, capacity, exact commands.
nmc host maintenance start --host qc03 --action reboot \
  --reason 'kernel 6.8 security update' --dry-run

# Start it. The request id makes retries safe.
nmc host maintenance start --host qc03 --action reboot \
  --reason 'kernel 6.8 security update' --request-id chg-20261210-qc03

nmc host maintenance status --host qc03      # state, phase, evidence, events, history
nmc host maintenance list                    # every configured host, metrics, recent events

nmc host maintenance abort  --host qc03 --reason 'postponed: training run started'
nmc host maintenance resume --host qc03      # after a failure, or to end a manual hold

# After the host's wrapper refused (exit 12), the owner decides:
nmc host maintenance resume --host sm00 --force --reason 'owner approved: world paused for the window'
nmc host maintenance resume --host sm00 --from rollback
```

The four actions are:

| Action | What runs on the host |
|---|---|
| `restart_units` | `systemctl try-restart -- <units>`. Each unit must be listed for the host. Units the drain stopped start again at undrain. |
| `reboot` | `systemctl reboot`. Completion is a new `/proc/sys/kernel/random/boot_id`. |
| `upgrade` | 1. `apt-get update`.<br>2. `apt-get upgrade` with `DEBIAN_FRONTEND=noninteractive`, `NEEDRESTART_MODE=l` and `--force-confdef --force-confold`. needrestart only lists; it never restarts.<br>3. A reboot, only if `/var/run/reboot-required` exists afterwards. |
| `manual_hold` | Nothing. The host stays drained until an operator runs `resume`, for repairs by hand. |

Reads need `continuum:observe`. `start`, `abort` and `resume` need
`continuum:control`.

## The state machine

Each configured host has at most one open operation. The operation is persisted
in a local file, so a restart of Continuum resumes it where it stopped.

```text
           start (202)
               |
               v
  active --cordon--> cordoned --drain--> draining --verified--> drained
  (cordon_pending)   (drain_pending)     (waiting: ...)             |
     |                   |                   |                      v
     |   abort, any failure, or the drain timeout                maintenance
     +-------------------+-------------------+--> rollback    (action_pending, holding,
                                                     |          restarting_units, upgrading,
                                                     v          reboot_pending/issued, rebooting)
                                                  aborted                   |
                                       (rolled_back, aborted_rolled_back)   v
                                                                        rejoining
                                                          (health_check, releasing)
                                                                            |
                                                                            v
                                                               active (completed), or
                                                       aborted (aborted_after_maintenance)

  Any step that cannot be undone safely goes to failed. Failed keeps everything
  held, takes no further step, and waits for an operator to resume or abort.
```

### Steps

| State and phase | Step | Next |
|---|---|---|
| `active` / `cordon_pending` | 1. Slurm drain with reason `<prefix>:nmc:<maintenance_id>`.<br>2. Read the Kubernetes node. If it is schedulable, write-ahead `cordon_pending`, then `kubectl cordon`. A restart between the two still knows the cordon is Continuum's.<br>3. AARNN exclusion (unsupported today: recorded as a gap event).<br>A node that someone else already drained or cordoned is marked `pre_existing` and left as it was at release. | `cordoned` |
| `cordoned` / `drain_pending` | 1. Write-ahead `host_drain_invoked`.<br>2. Host wrapper `drain`.<br>3. `kubectl drain --ignore-daemonsets --timeout=600s`. PodDisruptionBudgets apply.<br>A wrapper refusal (exit 12) stops in `failed` / `drain_refused` for an operator. | `draining` |
| `draining` / `waiting: ...` | Every tick checks:<br>1. The wrapper `drain` again. It continues from the first unit it could not drain, and re-checks AARNN ownership even for a worker already stopped.<br>2. Slurm `State` shows `DRAIN` and no job runs.<br>3. The Kubernetes drain completed.<br>4. No AARNN network has active layers on the host's workers.<br>The drain timeout (30 min) leads to rollback. Exit 12 escalates (`drain_refused`). | `drained` |
| `drained` | Abort leads to rollback. Otherwise the action starts. | `maintenance` |
| `maintenance` | The action. For a reboot:<br>1. Read the boot id.<br>2. Write-ahead `reboot_issued`.<br>3. `systemctl reboot`, under the host lock.<br>4. Wait for a new boot id.<br>If the host lock is busy, the reboot did not run: it is tried again (`reboot_deferred`), not counted. If the boot id is unchanged after the grace period (3 min), the reboot is issued once more. The reboot deadline (15 min) leads to `failed`.<br>Unit restarts and apt also run under the host lock. A busy lock, apt's own lock, or a lost SSH session is Pending until the action deadline, so a second run never starts beside one still in flight. | `rejoining` |
| `rejoining` / `health_check` | The host answers over SSH and `systemctl is-system-running` reports `running` or `degraded`. The health deadline (15 min) leads to `failed`; nothing is undrained. | `releasing` |
| `rejoining` / `releasing` | 1. Wrapper `undrain`. It starts the units in reverse order and waits for each to be healthy within the unit's budget. Exit 10, 11 or 14 is retried until the health deadline, then `failed` / `rejoin_health`. Exit 13 (unhealthy), 12 (refused) or an error goes straight to `failed` / `release`.<br>2. Slurm resume, only while the node is still drained with this operation's reason.<br>3. `kubectl uncordon`, unless the node was cordoned before.<br>4. AARNN rebalance (unsupported today: the worker's Join triggers it). | `active`, outcome `completed` |

### Concurrency, idempotency and persistence

- **One host at a time by default** (`max_concurrent_hosts`, 1 to 8). A second
  `start` gets `409 maintenance_slot_busy`. A failed operation still holds its
  slot. So does a failed operation an operator released while it still left
  something drained or cordoned: until `abort --confirm-cleanup`, that host
  keeps its slot and counts as no capacity.
- **A step that raises an error** is reported as a `tick_error` event. The host
  is released for `resume`, other hosts still advance, and the next tick
  retries from the last persisted step.
- **Steps run in one background worker**, every `tick_seconds` (10 s) or at
  once after an API call. A step on a host runs without the engine lock.
  `resume` on a host whose step is running returns `409 step_in_progress`.
- **Every external step is idempotent or write-ahead.**
  - Cordon marks (including `cordon_pending` before `kubectl cordon`),
    `host_drain_invoked`, `reboot_issued` and `rolling_back` are persisted
    before the call they protect.
  - A restart of Continuum therefore never drains twice, never reboots twice
    and never resumes an operation it was rolling back.
- **`request_id` is the idempotency key.** The same request returns
  `200 Maintenance request already accepted`. Reusing the key for a different
  request returns `409 request_id_conflict`.
- **State file** (`NMC_HOST_MAINTENANCE_STATE_PATH`, default
  `/var/lib/nmc/host-maintenance-state.json`).
  - It is written atomically: an `O_EXCL|O_NOFOLLOW` 0600 temp file, `fsync`,
    `rename`, then a directory `fsync`. It is compact JSON, and every string in
    it is valid UTF-8: text is cut on code-point boundaries, host output is
    sanitised, and serialisation replaces anything invalid instead of failing.
  - It is local on purpose. Postgres runs on qc01, which may itself be the host
    under maintenance.
  - Its size is bounded: per-event detail (4 KiB), evidence (16 KiB), 32
    history entries of 16 events each, and 256 recent events. A write that
    would exceed 16 MiB sheds history first. It never writes a file it would
    refuse to load.
  - **The marker.** With the first write, Continuum also writes a marker
    (`NMC_HOST_MAINTENANCE_MARKER_PATH`, default `<state>.marker`) that names
    the state file. While the marker exists, a missing state file, or a marker
    that names another state path, is lost state, not an empty estate. Put the
    marker in another directory to also catch a wiped state directory. Remove
    it only deliberately, once no host is drained.
  - Only a missing file with no marker is an empty estate (the first run).
  - Continuum refuses a file that is a symlink, has more than one link, is
    group- or world-writable, is owned by anyone but root or the server's
    user, exceeds 16 MiB, is not schema version 1, or names an unsafe unit or
    Slurm reason. In that state it starts nothing (`503`) and holds BMC power
    actions on **every** device, configured or not, because it cannot tell
    which hosts are down on purpose.
  - Only one server uses the file: Continuum locks it at the start, and before
    the first write or step if the directory becomes writable only later (see
    "One server per state file" in `ARCHITECTURE.md`).
- **A write that fails stops the step.** Continuum takes no further external
  step until the state persists again, and reports `state_error` in the list
  view.

## How each step reaches the hosts

`nmc_server` runs on spirit, the k3s server. It reaches the estate by four paths:

| Target | Path | Credentials |
|---|---|---|
| The host | `ssh -F /dev/null -o BatchMode=yes -o StrictHostKeyChecking=yes -o UserKnownHostsFile=<pinned> -o IdentitiesOnly=yes -i <key> -l nmc-maint <address> -- /usr/bin/sudo -n <absolute command>` | Read at runtime from the configured identity and known_hosts files. Nothing else in `~/.ssh` is used. |
| Slurm | The same SSH to the Slurm controller (qc01), then `sudo -n /usr/bin/scontrol ...`. `slurm.via: local` runs scontrol on spirit instead. | The same key. |
| Kubernetes | `kubectl --kubeconfig <file> [--context <name>] --request-timeout=20s cordon/drain/uncordon <node>` on spirit. | The configured kubeconfig. |
| AARNN, Tracey | Continuum's existing views: the AARNN orchestrator inventory (`/aarnn/inventory`) and the Tracey fleet (`/tracey/agents`). | Continuum's existing configuration. |

Processes are started with `posix_spawn`, never a shell. Each has an absolute
path, a minimal environment, a deadline (then `SIGKILL`) and bounded output.
Every remote argument is single-quoted for the remote shell.

### The SwarmHPC host wrapper

The host side is the SwarmHPC role `needrestart_protect`. It is documented in
`docs/runbooks/quiet-service-restart.md` in SwarmHPC, section "NMC host
maintenance integration". Continuum calls:

```text
/usr/local/sbin/swarmhpc-host-maintenance drain     # repeated until it exits 0
/usr/local/sbin/swarmhpc-host-maintenance undrain   # reverse order, waits for health
/usr/local/sbin/swarmhpc-host-maintenance status    # quiet + health of every unit (plan/evidence)
/usr/local/sbin/swarmhpc-service-hook <unit> stale  # automation only
```

- **Output.** One JSON object: `{host, action, dry_run, maintenance, result,
  exit, units: [...]}`. Continuum stores it as evidence and names the units
  that are not done in its messages.
- **Exit codes.**

  | Code | Meaning | Continuum treats it as |
  |---|---|---|
  | 0 | done | Ok |
  | 10 | busy | Pending: run again until the step's deadline |
  | 11 | failover unavailable now | Pending |
  | 14 | pending (jobs still running, AARNN ownership not yet moved) | Pending |
  | 12 | refused by the host's policy | Refused: operator escalation (see below) |
  | 13 | unhealthy | Failed |
  | 1 | error | Failed |

  SSH exit 255 and a timeout are also Pending. The codes are configurable
  (`host_wrapper.pending_exit_codes`, `refused_exit_codes`).
- **Refusals escalate.** Exit 12 comes from a unit without failover or with
  the policy `never`: sim units and Webots on sm00, the slurm-controller on
  qc01, or a Slurm node someone else drained. The operation stops in `failed`
  (stage `drain_refused`, or `release` for undrain) with everything held. It is
  not rolled back on its own. An operator decides with one of:
  - `resume --force --reason '...'`: the decision is recorded. `--force` goes
    to the refused verb only (drain or undrain), and only until that call
    succeeds; later calls run without it. Force is refused (`409
    force_not_applicable`) unless the wrapper's last run of a verb exited 12.
  - `resume --from rollback`: undrain and release.
  - `abort`: release as it stands.

  `--force` overrides only exit 12. The wrapper still waits on 10 (busy) and
  11 (no failover), so force never skips the quiet and failover checks.
- **The wrapper serialises its mutating verbs with a host-wide lock.** A drain
  may wait behind the quiet-restart timer. Continuum calls one verb at a time
  per host, with a 15-minute SSH deadline (`host_wrapper.timeout_seconds`).
  A wait shows up as Pending.
- **Drain order.** Slurm first, then the simulation and Webots units, the AARNN
  worker, Gail's advisors, Ollama, ames-web, and Tracey last. Undrain runs in
  reverse, with Slurm resumed last.
- **The wrapper marks the host as in maintenance**
  (`/var/lib/swarmhpc-quiet-restart/maintenance`). The quiet-restart timer then
  leaves the host alone until undrain clears the mark.
- **Slurm drain reason.** Continuum uses `swarmhpc-maintenance:nmc:<id>`. The
  prefix is `slurm.reason_prefix` and must equal SwarmHPC's
  `needrestart_protect_quiet_restart_slurm_drain_reason`. The hook's undrain
  only resumes a node whose reason starts with that prefix. So the wrapper's
  undrain resumes Continuum's drain, and refuses (exit 12) a node someone else
  drained.

#### Differences from the brief

This integration follows the wrapper's code, which differs from the contract in
the task brief:

| The brief said | The wrapper's code does |
|---|---|
| A `health` verb, and JSON via `--json`. | The verbs are `drain`, `undrain` and `status`. JSON is always printed, and `--json` is rejected as a usage error. |
| `health` before `undrain`. | The units are stopped while drained, so their health is only known after `undrain` starts them. Continuum checks the host itself first (`systemctl is-system-running`), then treats `undrain` as the unit health gate. |
| A separate "drained?" query. | `status` reports quiet and health, not drain progress. Drain progress is "re-run `drain` until it exits 0". |
| A pending-work report. | None exists. Automation reads `/var/run/reboot-required` and `swarmhpc-service-hook <unit> stale` per configured unit instead. |

### Host prerequisites (SwarmHPC to provide)

- `flock` at `/usr/bin/flock` (util-linux), and the host lock
  `/run/lock/swarmhpc-service-hook.lock` that the SwarmHPC timer, hook and
  wrapper share.
- A `nmc-maint` user with Continuum's public key. Restrict it with a forced
  command or a dedicated `authorized_keys` options line (`restrict`,
  `from="<spirit>"`).
- Pin the host keys in the configured known_hosts file on spirit.
- sudoers, `NOPASSWD`, absolute paths only:
  - `/usr/local/sbin/swarmhpc-host-maintenance drain`, `undrain` and `status`
  - `/usr/local/sbin/swarmhpc-host-maintenance --force drain` and
    `--force undrain`. These are used only after an operator's
    `resume --force`. Leave them out to make force impossible on a host.
  - `/usr/local/sbin/swarmhpc-service-hook * stale`
  - The actions, each under the host lock (`flock -n -E 75`; 75 means the lock
    is busy):
    - `/usr/bin/flock -n -E 75 /run/lock/swarmhpc-service-hook.lock /usr/bin/systemctl try-restart -- *`
    - `/usr/bin/flock -n -E 75 /run/lock/swarmhpc-service-hook.lock /usr/bin/systemctl reboot`
    - `/usr/bin/flock -n -E 75 /run/lock/swarmhpc-service-hook.lock /usr/bin/apt-get -q update`
    - `/usr/bin/flock -n -E 75 /run/lock/swarmhpc-service-hook.lock /usr/bin/env DEBIAN_FRONTEND=noninteractive NEEDRESTART_MODE=l /usr/bin/apt-get -q -y -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold upgrade`
  - On the Slurm controller: `/usr/bin/scontrol update NodeName=* State=DRAIN Reason=*` and `/usr/bin/scontrol update NodeName=* State=RESUME`.
- No sudo is needed for `cat /proc/sys/kernel/random/boot_id`,
  `systemctl is-system-running`, `test -e /var/run/reboot-required` or
  `scontrol show node`.

## Per service: drain, rejoin, rebalance and gaps

| Service | Drain | Rejoin and rebalance | Gaps (outside Continuum) |
|---|---|---|---|
| **Slurm jobs** (slurmd) | Continuum drains the node at the controller with its own reason. Running jobs finish; nothing new is placed. Drained means `DRAIN` with no `ALLOCATED`, `MIXED` or `COMPLETING` state. The wrapper's slurmd step sees the node already drained and only waits for the jobs. | The wrapper's undrain resumes the node (the reason prefix matches). Continuum's release then finds it resumed. Slurm schedules new jobs there at once. | Running jobs are not migrated or checkpointed. A long job holds the drain until the drain timeout, then Continuum rolls back. |
| **Kubernetes Pods** | `kubectl cordon`, then `kubectl drain --ignore-daemonsets`. Evictions respect PodDisruptionBudgets. A Pod with emptyDir data blocks the drain unless `delete_emptydir_data` is true. | `kubectl uncordon`. Existing Pods do not move back. New Pods and rescheduled ones may land on the node. | No descheduler or rebalancer is deployed, so load returns only as Pods restart. Stateful Pods pinned by local volumes cannot move. On qc01 that means Postgres and the NFS-backed workloads. |
| **AARNN worker** (aarnn-node) | 1. The wrapper's gate needs enough workers, no peer loading, and an owner for every network.<br>2. It stops the worker.<br>3. The orchestrator drops it after `PEER_STALE_AFTER` (20 s, hard-coded) and replans. Warm backups are promoted. Other targets import the orchestrator's held snapshot.<br>Continuum waits until the orchestrator shows no active layers on the host. | The worker starts and Joins. Join runs `rebalance_networks`, which also runs every 10 s. | **No exclusion API:** the orchestrator could place layers on the host between cordon and the stop.<br>**No drain or Leave RPC:** the departing worker's learned state since the last snapshot is lost, unless `NM_NODE_SNAPSHOT_ON_EXIT_DIR` is set.<br>**No explicit rebalance RPC.**<br>**Single-target networks do not move back,** because of affinity.<br>**`GetSystemStatus` has no schedulable or heartbeat-age field.**<br>The minimal API is listed in [Decisions left to the owner](#decisions-left-to-the-owner). |
| **Gail advisors** (llama-cpp, llama-cpp-trained) | The wrapper's gate needs the advisor idle on two samples and enough healthy peers. It stops the unit (and the trained model's watch timer). Gail's health probe stops routing to it. | Undrain starts it and waits for health (up to 420 s). Gail's health checks re-admit it; Gail rebalances its own routing. | No Gail admission or drain API: Continuum cannot ask Gail to stop routing first. The idle samples are the safeguard. |
| **Ollama** (qc01) | The wrapper's idle check, then stop. | Start and health check. | It runs only on qc01, which is not maintainable through Continuum (see below). |
| **ames-web** | Stop. | Start and health check. | None known. |
| **Tracey** | Stopped last. Gossip roles fail over in about 9 s, and quorum is counted over local workers. | Started first at undrain. | Continuum's capacity check uses the other hosts' Tracey agents. The maintained host's own Tracey liveness is ignored while it is under maintenance (the watchdog sees `maintenance`, not `unknown`). |
| **Webots and simulation** (sm00) | Policy `never`: the hook refuses (exit 12). Continuum stops in `drain_refused` for an operator. | After `resume --force`: undrain starts the world and the sim units again. | Draining sm00 needs an operator's `--force`, because the shared world has no failover. Continuum never forces on its own. |
| **qc01** (slurm-controller, Postgres, NFS, Ollama) | The slurm-controller refuses (exit 12, no failover). Continuum escalates. Postgres and NFS are not in the wrapper's list at all. | Not applicable. | qc01 is the estate's single point of failure. Planned maintenance of qc01 needs a manual window. Do not add qc01 to `hosts` until failover exists. |

## Capacity check

`start` refuses with `409 capacity_insufficient`, and touches nothing, unless
both of the following hold:

- **Capacity rules.** For each rule whose service the host runs, at least
  `min_remaining` other configured hosts that run the service are healthy and
  not under maintenance.
  - Healthy means the host's Tracey agent reports healthy, is not stale, and
    was seen within `NMC_TRACEY_STALE_SECONDS`.
  - Unknown never counts as healthy.
- **AARNN.** If the host runs an AARNN worker, at least
  `aarnn.min_workers_remaining` workers remain on hosts that are neither this
  one nor under maintenance.
  - The count uses the orchestrator status.
  - An unreadable orchestrator blocks the start while `aarnn.require_status` is
    true.

`--dry-run` shows every blocker, the capacity evidence and the exact commands.

The wrapper repeats its own failover gates per unit at drain time, so the
capacity check is a first filter, not the only one.

## The IPMI watchdog

The availability watchdog (`scripts/availability-watchdog.mjs`) power-cycles
hosts that are proven down. A host that Continuum drained or is rebooting looks
down. Two independent layers stop the watchdog from treating maintenance as an
outage.

### Layer 1: the server

`DeviceManagement` asks the maintenance engine before every controller power
action. This applies to every requester, not only the watchdog.

- **The refusal.** It returns `423 host_under_maintenance` while the device id
  has an open operation, including a `failed` one. It also refuses when any
  other device the same controller manages has one, because a chassis action
  powers every device behind the BMC.
- **Matching ids.** The guard matches maintenance host ids to inventory device
  ids, so a host id the inventory does not know is refused: at load (the policy
  is rejected) and at `start` (`409 host_not_in_inventory`). An inventory that
  is configured but unreadable refuses `start` (`503
  device_inventory_unavailable`). With no inventory configured at all, no
  power action can run, and `start` notes that in an
  `inventory_not_configured` event.
- **When the hold ends.** Only when the operation completes or is aborted, or
  when an operator releases it. A released host with residual holds keeps its
  slot (see above), but no longer holds power actions: an operator owns it
  then.
- **When the state file is unavailable,** every device is held, including
  when the policy also failed to load.
- **The refusal is checked before any audit intent is written.** Each
  suppression increments `watchdog_suppressed_total` and emits one
  `power_action_suppressed` event per run of suppressions.

### Layer 2: the watchdog

The watchdog reads `GET /hosts/maintenance` (local API, liveness-only) on every
collection:

- **A host listed as under maintenance** is in state `maintenance`. It is never
  eligible, and its outage streak ends. So is a host whose controller also
  manages a device under maintenance.
- **A missing, stale or unreadable view,** or `state_available: false,** puts
  every host in `unknown`. The watchdog holds; it never acts on missing
  evidence.
- **The final preflight before an action** re-reads the view. Maintenance that
  starts between the decision and the action cancels the action.

Layer 2 exists so that a refused action never becomes an unresolved intent.
An unresolved intent would open the watchdog's circuit breaker for every host.

The inhibit file (`inhibit_path`) remains the estate-wide switch for rolling
delivery. Host maintenance does not need it.

The watchdog and the server ship in the same release. An older server without
`/hosts/maintenance` makes a newer watchdog hold, which fails safe.

## Configuration

Environment of `nmc_server`:

| Variable | Default | Meaning |
|---|---|---|
| `NMC_HOST_MAINTENANCE_ENABLED` | unset (off) | Only `true` allows `start` and `resume`. Reads, `abort` and the power-action hold work regardless. |
| `NMC_HOST_MAINTENANCE_CONFIG` | unset | Path to the JSON policy. It must be a regular file of at most 1 MiB, owned by root or the server's user, and not group- or world-writable. Every host id must be a device id in the inventory. A rejected file disables the feature and its worker, but persisted operations keep holding their hosts. |
| `NMC_HOST_MAINTENANCE_STATE_PATH` | `/var/lib/nmc/host-maintenance-state.json` | The persisted state. The directory must exist and be writable only by the server's user (for example `StateDirectory=nmc`). |
| `NMC_HOST_MAINTENANCE_MARKER_PATH` | `<state path>.marker` | The lost-state marker (see State file). Put it outside the state directory to also detect a wiped directory. Policy key: `marker_path`. |

The policy file is [`packaging/host-maintenance.example.json`](../packaging/host-maintenance.example.json).

| Key | Default | Meaning |
|---|---|---|
| `max_concurrent_hosts` | 1 | 1 to 8. |
| `tick_seconds` | 10 | Worker interval (2 to 300). |
| `timeouts.drain_seconds` | 1800 | Cordon until drained; then roll back. |
| `timeouts.action_seconds` | 3600 | `restart_units` or `upgrade`. |
| `timeouts.reboot_seconds` | 900 | Reboot until a new boot id. |
| `timeouts.reboot_grace_seconds` | 180 | Before the single re-issue of the reboot. |
| `timeouts.health_seconds` | 900 | Applies separately to the host health check and to the undrain, and also bounds a rollback that waits for undrain. |
| `timeouts.upgrade_seconds` | 3600 | Per apt command. |
| `slurm.enabled`, `kubernetes.enabled`, `aarnn.enabled` | true | Per-integration switches. |
| `slurm.reason_prefix` | `swarmhpc-maintenance` | Must equal the hook's `slurm.drain_reason`. |
| `slurm.via`, `slurm.controller_address`, `slurm.controller_port`, `slurm.scontrol` | `ssh`, (none), 22, `/usr/bin/scontrol` | How scontrol is reached. |
| `kubernetes.kubectl`, `kubernetes.kubeconfig`, `kubernetes.context` | `/usr/local/bin/kubectl`, (none), (none) | kubectl invocation. |
| `kubernetes.drain_timeout_seconds` | 600 | kubectl drain timeout. |
| `kubernetes.delete_emptydir_data` | false | Whether emptyDir data may be deleted. |
| `aarnn.min_workers_remaining` | 1 | Capacity check. |
| `aarnn.require_status` | true | Capacity check. |
| `ssh.path`, `ssh.user` | `/usr/bin/ssh`, `nmc-maint` | SSH client and remote user. |
| `ssh.identity_file`, `ssh.known_hosts_file` | (none) | Required to reach hosts; read by ssh at runtime. |
| `ssh.connect_timeout_seconds` | 10 | |
| `ssh.use_sudo` | true | |
| `host_wrapper.path`, `host_wrapper.service_hook_path` | the SwarmHPC paths | |
| `host_wrapper.drain`, `drained`, `undrain`, `status` | `["drain"]`, `["drain"]`, `["undrain"]`, `["status"]` | Argument lists (safe tokens only). |
| `host_wrapper.pending_exit_codes` | `[10, 11, 14]` | Retried until the step's deadline. |
| `host_wrapper.refused_exit_codes` | `[12]` | Operator escalation. |
| `host_wrapper.flock_path` | `/usr/bin/flock` | Runs unit restarts, apt and the reboot under the host lock. |
| `host_wrapper.lock_file` | `/run/lock/swarmhpc-service-hook.lock` | The lock the SwarmHPC timer, hook and wrapper share. |
| `host_wrapper.timeout_seconds` | 900 | |
| `tracey_agent_prefix` | `tracey-` | Agent id = prefix + host id. |
| `capacity_rules[]` | none | `{service, min_remaining}`. |
| `hosts[]` | none | See the fields below. Only listed hosts can be maintained. |
| `automation` | off | See [Automation](#automation-off-by-default). |

Each entry in `hosts[]` has these fields:

- `id`: equals the device inventory id, which the watchdog uses.
- `address`
- `ssh_port`
- `slurm_node`
- `k8s_node`
- `aarnn_node_ids` (`NM_NODE_ID` values)
- `services`: names used by the capacity rules.
- `units`: allowed for `restart_units` and the automation stale check.
- `allowed_actions`

Configuration examples are illustrative. Put real keys and kubeconfigs only in
the referenced files, never in the JSON.

## API

| Method and path | Access | Body or query | Responses |
|---|---|---|---|
| `GET /hosts/maintenance` | observe | none | 200: `{enabled, state_available, max_concurrent_hosts, hosts[], under_maintenance[], metrics, recent_events[], automation, config_error}` |
| `GET /hosts/maintenance/status` | observe | `?host_id=` | 200: `{state, under_maintenance, maintenance (the record), history[], host}`<br>404: not configured |
| `POST /hosts/maintenance/start` | control | `{host_id, action, reason, request_id, units?, dry_run?}` | 202: accepted<br>200: dry run or idempotent repeat<br>400: invalid<br>404: not configured<br>409: `host_already_in_maintenance`, `maintenance_slot_busy`, `capacity_insufficient`, `capacity_check_stale` or `request_id_conflict`<br>423: disabled<br>503: state unavailable |
| `POST /hosts/maintenance/abort` | control | `{host_id, reason, maintenance_id?, confirm_cleanup?}` | 202: rollback or early rejoin recorded<br>200: a failed operation was released as it stands (`still_held[]`), or `confirm_cleanup` freed a released host's slot<br>409: `not_in_maintenance` or `nothing_to_confirm` |
| `POST /hosts/maintenance/resume` | control | `{host_id, from?: rejoin\|action\|rollback, force?, reason?, maintenance_id?}` | 202: resumed<br>400: `force` without a reason<br>409: `nothing_to_resume`, `not_resumable`, `force_not_applicable`, `capacity_insufficient` (from action) or `step_in_progress`<br>423: disabled |

What `abort` does depends on the state:

- **Before the action:** it rolls back. The steps are undrain, uncordon, AARNN
  release and Slurm resume, each only if this operation set it.
- **During a manual hold, or before a pending action runs:** it skips to the
  rejoin.
- **During a reboot that is already issued:** the reboot finishes, then the
  host rejoins. The outcome is `aborted_after_maintenance`.
- **On a failed operation:** it releases the record without touching the host.
  It lists what is still held so that an operator can undo it by hand. Until
  then the host keeps its maintenance slot and counts as no capacity; `abort
  --confirm-cleanup --reason '...'` records that the holds were undone.

`start` also returns `409 host_not_in_inventory`, `409 cleanup_unconfirmed`
(the host was released with residual holds) and `503
device_inventory_unavailable`.

## Observability

- **Events.** Each transition is one JSON event `{ts_ms, host_id,
  maintenance_id, type, state, phase, message, detail?}`.
  - Types: `started`, `slurm_cordoned`, `k8s_cordoned`,
    `aarnn_exclusion_unsupported`, `host_drain_started`, `k8s_drained`,
    `drained`, `drain_timeout`, `manual_hold`, `units_restarted`, `upgraded`,
    `reboot_issued`, `reboot_not_observed`, `rebooted`, `healthy`,
    `host_undrained`, `slurm_released`, `k8s_released`, `rebalance`,
    `completed`, `rollback`, `rolled_back`, `failed`, `drain_refused`,
    `force_granted`, `force_consumed`, `abort_requested`, `released`,
    `cleanup_confirmed`, `resumed`, `drain_reverify`, `reboot_deferred`,
    `inventory_not_configured`,
    `action_skipped`, `power_action_suppressed`,
    `automation_refused` and `tick_error`.
  - Where they go:
    - stdout as `[host-maintenance] {json}`, so they reach the journal.
    - Continuum's server-state event log in Postgres (`entity_type =
      host_maintenance`), when one is configured.
    - The last 50 appear in `list` and the last 64 per operation in `status`.
- **Metrics.** `list.data.metrics` reports:
  - `started_total`, `completed_total`, `rolled_back_total`, `aborted_total`,
    `failed_total`
  - `refused_capacity_total`, `refused_busy_total`
  - `watchdog_suppressed_total`, `automation_started_total`
  - `open_operations`, and `hosts_by_state.{active,cordoned,...}`

  The counters persist across restarts. nmc_server has no Prometheus endpoint;
  the estate exporter can scrape this JSON. Alert on any `failed` host and on a
  host that has been open longer than the sum of its timeouts.

## Automation (off by default)

With `automation.enabled: true`, Continuum checks each listed host every
`interval_seconds` inside `window_utc`, one host at a time and only when no
operation is open:

- **`/var/run/reboot-required` exists:** Continuum starts a `reboot`, if
  `allow_reboot` is set and the host allows the action.
- **The quiet-restart timer could not restart a configured unit** (`stale`
  verb): Continuum starts `restart_units` for those units, if
  `allow_unit_restart` is set.

Automated starts go through the same capacity check and state machine
(`requested_by: automation`). A refusal is an `automation_refused` event, not a
retry loop. It is off by default because it is an unattended restart, which the
owner allows only under the quiet and failover gates. Turning it on is the
owner's decision.

## When an operation fails

`failed` is the stop state. Nothing runs, nothing loops and the host stays held,
including its BMC power actions.

| `failure_stage` | Meaning | Recovery |
|---|---|---|
| `drain_refused` | The wrapper refused to drain (exit 12): a unit without failover or with policy `never`. Part of the host may already be drained. | `resume --force --reason '...'` (the owner's call), `resume --from rollback`, or `abort` (release as is). |
| `rollback` | The rollback could not undo something. | Fix the cause, then `resume` (retries the rollback; `--force` is allowed), or `abort` (release as is) and undo by hand. |
| `action`, `action_timeout`, `reboot_timeout` | The action failed or overran. The host is drained. | `resume` (rejoin as is), `resume --from action` (re-checks capacity, re-verifies the drain, then runs the action again), or `abort`. |
| `rejoin_health` | The host or its units did not become healthy. | Repair the host, then `resume`. |
| `release` | Undrain reported unhealthy units (13), was refused (12, for example a Slurm node someone else drained), errored, or the Slurm or Kubernetes release failed. | Fix the cause, then `resume`, or `resume --force --reason '...'` after a refusal. |
| `config` | The host is no longer in the policy. | Restore it, or `abort` and undo by hand. |

`status` shows `last_evidence` (the wrapper's per-unit JSON, Slurm state and
AARNN ownership) and the event trail.

## Tests

- `tests/unit/host_maintenance_test.cpp` (CMake target
  `nmc_host_maintenance_test`, run by `scripts/preflight.sh`) drives the engine
  with fake ports and a simulated clock. It covers:
  - the reboot happy path and its call order
  - drain timeout leading to rollback
  - wrapper refusal (exit 12) escalating to the operator, with no automatic
    rollback or force; then `resume --force` (needs a reason) or
    `resume --from rollback`
  - force only right after a refusal, for that verb only, ended by the forced
    call's success (an exit-13 failure cannot be forced)
  - undrain exit 13 failing at once
  - text that splits a multibyte character, and invalid UTF-8 from a host,
    never break the state, the API or events
  - a failed state write stops further steps; a step that throws releases the
    host and is retried
  - a released host with residual holds keeps its slot and gives no capacity
    until `confirm_cleanup`
  - the BMC guard across a controller's devices, and inventory id validation
  - `resume --from action` re-checking capacity and the drain
  - the Kubernetes cordon write-ahead across a crash
  - file owners, unsafe units in the state file, lost state (marker, moved
    state path), and bounded state size
  - the process runner: a lingering child is not a timeout, a timeout kills
    the process group, output is valid UTF-8; the host lock (via a stand-in
    for ssh) and its busy, Pending handling
  - host health failure leading to `failed`, with no undrain and no further steps
  - unhealthy units leading to bounded undrain, then `failed`
  - a rollback that waits for undrain and survives a restart
  - one host at a time
  - capacity refusal: rules, AARNN count, AARNN status
  - power actions held during maintenance, one event, counters
  - persistence across two restarts, including mid-reboot, with no repeated step
  - corrupt state holding every device
  - nodes that someone else drained, left alone
  - abort during drain, manual hold, upgrade with reboot, a reboot not taken
  - validation, and a persist failure that touches nothing
  - automation off by default, and opt-in
  - configuration and example parsing
  - process runner bounds
- `tests/functional/availability-watchdog.test.mjs`: maintenance hosts are never
  eligible, and a missing view holds. Maintenance ends a streak and cancels a
  pending action at final preflight. The view is read over the local API.
- `tests/functional/server_authz_integration_test.py`: observe can read; observe
  cannot start, abort or resume; and an unconfigured host or a disabled
  feature is refused.

## Decisions left to the owner

1. **Enable it.** Set `NMC_HOST_MAINTENANCE_ENABLED=true` and the policy file,
   and decide which hosts and capacity rules. The example lists qc00 and qc02.
   qc01 and sm00 are excluded.
2. **SwarmHPC prerequisites.** The `nmc-maint` user, key, sudoers, pinned host
   keys, and Slurm controller sudoers. The wrapper role is not merged yet
   (`feat/quiet-service-restart`).
3. **`--force`.** Continuum passes it only after an operator's
   `resume --force --reason`, right after a refusal, for the refused verb, and
   only until that call succeeds. It overrides only the wrapper's exit 12; busy
   and failover checks still apply. Decide who may grant it, and whether sm00
   (Webots/simulation `never`) may ever be drained this way.
4. **Automation.** It stays off unless enabled.
5. **AARNN API.** To make AARNN drains and rebalances first-class, aarnn_rust
   needs:
   - `Cordon`/`Uncordon` (or `OperationKind DRAIN_NODE`) with a persisted
     cordoned set, honoured in `rebalance_networks_locked`. It removes the node
     from `node_capacities` and `node_capacity_map`.
   - A drain that fetches live snapshots (`fetch_live_network_snapshot`) before
     rebalancing.
   - `NodeStatus.schedulable`, `last_heartbeat_age_ms` and drain phase in
     `GetSystemStatus`.
   - A `RebalanceNetworks` RPC.
   - An option for single-target networks to move back.
   - A `Leave` RPC on SIGTERM.

   Continuum's ports `aarnnExclude`, `aarnnRelease` and `aarnnRebalance` return
   Unsupported until then.
6. **Kubernetes.** Whether to deploy a descheduler (or equivalent) so that Pods
   return to a rejoined node, and whether `delete_emptydir_data` is acceptable.
7. **Gail.** Whether Gail should expose an advisor drain and admission API, so
   that Continuum can stop routing before the wrapper's idle check.

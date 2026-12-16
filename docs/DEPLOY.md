# Deploying applications through Continuum

Continuum can run an allowlisted SwarmHPC site playbook, for example the one
that deploys Day2Day, without anyone running Ansible from a laptop.

The work is split between two parts:

* **nmc-server** never runs Ansible and never sees the secret store. It
  checks the request against the allowlist and writes a small request file
  into a queue.
* **The deploy runner** is a separate systemd service and user, set up by
  SwarmHPC's `continuum_nmc_deploy_runner` role. It owns three things: the
  SwarmHPC checkout, the secret store and the estate SSH key. It takes each
  request, brings the checkout to `origin/main`, and runs the playbook.

nmc-server can therefore queue only playbooks the allowlist names, and it can
neither change what a playbook does nor read its credentials.

## Using it

```sh
nmc deploy playbooks                    # what may be run
nmc deploy run day2day                  # a rehearsal: ansible-playbook --check
nmc deploy run day2day --apply          # deploy
nmc deploy runs                         # newest first: queued, running, succeeded, failed, refused
nmc deploy status <run-id>
nmc deploy log <run-id>                 # the last 64 KiB of the playbook output
```

On the runner host, the same works without nmc-server, which is useful
before a release with these routes is running:

```sh
sudo nmc-deploy playbooks
sudo nmc-deploy request day2day [--apply]
sudo nmc-deploy status [<run-id>]
sudo nmc-deploy log <run-id>
```

Rehearsals use `--check` without `--diff`, because a diff of a rendered
manifest would print its Kubernetes Secret into the log. Many tasks, such as
`kubectl apply`, are skipped in check mode. A rehearsal therefore proves the
inventory, variables, templates and connections, not the rollout.

## API

| Route | Access | Purpose |
|---|---|---|
| `GET /deploy/playbooks` | `continuum:observe` | The allowlist, and whether deploys are enabled |
| `GET /deploy/runs?limit=N` | `continuum:observe` | Queued and finished runs, newest first (default 20, at most 200) |
| `POST /deploy/runs` | `continuum:control` | Body `{"playbook": "day2day", "apply": false}`. Returns 202 with the run id. Without `"apply": true` the run is a rehearsal |
| `GET /deploy/runs/<id>` | `continuum:observe` | One run's status |
| `GET /deploy/runs/<id>/log` | `continuum:control` | The end of the run's log |

`POST /deploy/runs` refuses requests in these cases:

| Status | Reason |
|---|---|
| 400 | Any field other than `playbook` and `apply`. There is no way to pass Ansible arguments or extra variables. |
| 404 | A playbook that is not in the allowlist. |
| 429 | Ten requests are already queued. |
| 503 | Deploys are disabled. |

Each queued run is recorded as a `deploy` server-state event with the
requester and request id.

## Server configuration

| Variable | Default | |
|---|---|---|
| `NMC_DEPLOY_ENABLED` | unset (off) | `true` to accept runs |
| `NMC_DEPLOY_SPOOL_DIR` | `/var/lib/nmc-deploy` | The runner's spool |
| `NMC_DEPLOY_PLAYBOOKS` | `/etc/nmc/deploy-playbooks.json` | The allowlist |

The allowlist must be a regular file owned by root (or the server's user) and
writable by no one else. If it is not, or if it does not parse, deploys stay
off and `GET /deploy/playbooks` reports `config_error`. See
`packaging/deploy-playbooks.example.json`. The server reads only
`playbooks`; the other keys belong to the runner.

## Spool contract

```
<spool>/queue/<id>.json         request, written by nmc-server or `nmc-deploy request`
<spool>/runs/<id>/request.json  the request, once the runner takes it
<spool>/runs/<id>/status.json   written by the runner
<spool>/runs/<id>/log.txt       ansible-playbook output
```

Run ids sort by time, for example `20261216T093000Z-1a2b3c4d`. A request is
`{"id", "playbook", "file", "check", "requested_by", "requested_at_ms",
"source"}`. It is written to a dot-file and renamed, so the runner never reads
half a request.

The runner re-checks every request against the root-owned allowlist and uses
the allowlist's file, never the request's. It also checks that:

* the request file is a regular file, at most 8 KiB;
* the file is owned by root, the runner, or a `requester_users` account.

It runs one request at a time, under a lock, and keeps the last 200 runs.

`status.json` holds `{"id", "playbook", "file", "check", "state", "exit_code",
"commit", "requested_by", "requested_at_ms", "started_at_ms",
"finished_at_ms", "detail"}`. `state` is one of:

| `state` | Meaning |
|---|---|
| `running` | The runner is carrying it out. |
| `succeeded` | The playbook exited 0. |
| `failed` | The playbook exited non-zero. `exit_code` is 124 when the runner's time limit stopped it. |
| `refused` | One of these: a playbook outside the allowlist, a malformed request, or a checkout with hand-edited tracked files. The runner will not overwrite those files. |

Permissions:

| Path | Owner | Mode |
|---|---|---|
| `queue/` | the requester (`nmc`), group `nmc-deploy` | `2770` |
| `runs/` | `nmc-deploy`, group `nmc` | `2750` |

So nmc-server can write requests and read results, and the runner can take
requests. Neither user needs the other's group.

## Setting up the runner

Run `continuum_nmc_deploy_runner_site.yml` once, from the SwarmHPC controller
that holds the secret store (see that role's defaults). It:

* creates the `nmc-deploy` user, its estate SSH key and its GitHub deploy
  key;
* authorises the estate key for the Ansible user on the hosts the
  allowlisted playbooks touch, accepted only from the runner host;
* clones SwarmHPC to `/srv/swarmhpc`. If GitHub refuses, it prints the deploy
  key to add, read-only, on `neuralmimicry/swarmhpc`;
* copies new files from the controller's secret store, never overwriting
  the runner's copies;
* installs `nmc-deploy.path` and `nmc-deploy.service`;
* sets the three `NMC_DEPLOY_*` variables in `/etc/nmc/nmc.env`. They take
  effect when nmc-server next starts on a release with these routes.

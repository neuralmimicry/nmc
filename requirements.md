Overview: Improve Continuum through the Conductor execution loop.

Delivery Context:
- Current stage: development
- Validated stages: none
- Rollout strategy: direct

Requirements Register:
- REQ-001: Inspect and record current repository, runtime, or job evidence before selecting an operation.
- REQ-002: Implement only the scoped change, job update, or progress-monitoring action supported by that evidence.
- REQ-003: Preserve secure, resilient behaviour and avoid destructive commands.
- REQ-004: Update or add tests covering the changed path, or provide the relevant live operational check.
- REQ-005: Run verification commands and report the outcome.
- REQ-006: Leave unrelated files untouched.
- REQ-007: Record rollback/recovery steps and the acceptance signal proving the gap is closed.
- REQ-008: Preserve staged progression and rollout governance metadata.
- REQ-013: When runtime rollout or restart work is needed, use the available Ansible automation context: {"ansible_root":"/srv/swarmhpc/ansible","config_path":"/srv/swarmhpc/ansible/ansible.cfg","host_targets":[],"hosts":[],"inventory_path":"/srv/swarmhpc/ansible/inventory/hosts.ini","playbooks":["host_vars"],"repo_root":"/srv/swarmhpc","roles_path":"/srv/swarmhpc/ansible/roles","secrets_root":"/srv/swarmhpc/ansible/.secrets"}.

Work Item Summary:
Analyze the 'Independent Continuum recovery' logic to ensure it does not trigger resets for transient network blips. Implement a grace period or heartbeat threshold adjustment if appropriate.

Authoritative delivery constraints (mandatory; implement and verify these, do not merely describe them):
- No structured delivery constraints were supplied; follow the work-item summary exactly.

Plan JSON:
{"acceptance":["Verify that transient network interruptions do not trigger a host reset within the new grace period.","Confirm that the recovery logic correctly distinguishes between host failure and network partition."],"action":"resolve_reset_cause","evidence":"Host qc01 underwent a physical reset (boot ID change) triggered by an 'Independent Continuum recovery' due to a stale NodeLease and unreachable state. Hardware sensors (power, cooling, fans) and voltages are nominal. However, critical evidence is missing: no correlated host logs, kernel logs, or storage (NFS) logs exist for the restart window. Prometheus metrics show gaps around the event and cannot confirm outage health or root cause. The restart was a recovery action, not necessarily a resolution of the underlying issue causing the 'unreachable' state.","hardware_action_authorized":false,"host":"qc01","kind":"code","parent_incident":"continuum-ec44e6b1-0287-49e4-befe-8d0e81d9e64e","requirements_text":"Analyze the 'Independent Continuum recovery' logic to ensure it does not trigger resets for transient network blips. Implement a grace period or heartbeat threshold adjustment if appropriate.","root_cause_confirmed":false}
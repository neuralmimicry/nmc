#!/usr/bin/env node
// Continuum's independent, bounded observer. Mutations use its typed API only.
import fs from 'node:fs';
import net from 'node:net';
import {execFile} from 'node:child_process';
import {promisify} from 'node:util';
import {randomUUID} from 'node:crypto';
import {pathToFileURL} from 'node:url';
import {gzipSync} from 'node:zlib';
import {BootJournal} from './host-boot-journal.mjs';
const execute = promisify(execFile);
const fresh = (at, now) => Number.isSafeInteger(at) && now - at >= 0 && now - at <= 60000;
const sameSet = (a, b) => Array.isArray(a) && Array.isArray(b) && a.length === b.length && new Set(a).size === a.length && a.every(x => b.includes(x));
const ready = s => s?.rollout_complete === true && s.desired_replicas > 0 && s.ready_replicas === s.desired_replicas && s.pod_diagnostics_available === true && s.pod_diagnostics_truncated === false && s.pods?.length > 0 && s.pods.every(p => p.conditions?.some(c => c.type === 'Ready' && c.status === 'True'));
export function unwrap(stdout) {
  const start = stdout.indexOf('{');
  if (start < 0) throw Error('Missing typed response');
  let value = JSON.parse(stdout.slice(start));
  for (let depth = 0; depth < 8; depth++) {
    if (!Object.hasOwn(value ?? {}, 'success')) {
      if (!value || typeof value !== 'object' || (Object.hasOwn(value, 'upstream_status') && (value.upstream_status < 200 || value.upstream_status >= 300))) throw Error('Invalid typed payload');
      return value;
    }
    if (value.success !== true || !Object.hasOwn(value, 'data')) throw Error('Typed API rejected operation');
    value = value.data;
  }
  throw Error('Typed response exceeds nesting bound');
}
export function validateConfig(c) {
  const safe = s => typeof s === 'string' && /^[a-zA-Z0-9][a-zA-Z0-9._-]{0,126}$/.test(s);
  if (![false, true].includes(c.enabled) || !safe(c.cluster_id) || !safe(c.conductor?.namespace) || !safe(c.conductor?.deployment)) throw Error('Explicit policy and cluster/Conductor identity required');
  if (!Array.isArray(c.hosts) || c.hosts.length > 16 || !Array.isArray(c.services) || c.services.length > 32) throw Error('Bounded explicit targets required');
  if (new Set(c.hosts.map(h => h.device_id)).size !== c.hosts.length || new Set(c.services.map(s => `${s.namespace}/${s.deployment}`)).size !== c.services.length) throw Error('Duplicate targets');
  for (const h of c.hosts) {
    // A host is either a Kubernetes node (direct NodeLease evidence) or a
    // native host whose independent liveness evidence is its Tracey agent.
    if ((h.node === undefined) === (h.tracey_agent === undefined)) throw Error('Exactly one of node or tracey_agent is required per host');
    if (![h.device_id, h.controller_id, h.node ?? h.tracey_agent].every(safe) || !net.isIP(h.address) || !Number.isInteger(h.port) || h.port < 1 || h.port > 65535 || !net.isIP(h.controller_endpoint) || !/^[0-9a-f:]{17}$/.test(h.controller_mac) || !Array.isArray(h.dependencies) || h.dependencies.length < 1) throw Error('Pinned host/controller/dependency identities required');
    for (const d of h.dependencies) if (!safe(d.device_id) || !net.isIP(d.address) || !Number.isInteger(d.port) || d.port < 1 || d.port > 65535) throw Error('Invalid dependency probe');
  }
  for (const s of c.services) if (![s.namespace, s.deployment].every(safe)) throw Error('Invalid service target');
  for (const [key, min, max] of [['inventory_max_age_seconds', 300, 86400], ['interval_seconds', 10, 60], ['failure_samples', 3, 20], ['outage_seconds', 120, 3600], ['cooldown_seconds', 3600, 86400], ['recovery_seconds', 300, 3600], ['daily_action_budget', 1, 4]]) if (!Number.isInteger(c[key]) || c[key] < min || c[key] > max) throw Error(`Invalid ${key}`);
  if (c.evidence_gap_seconds !== undefined && (!Number.isInteger(c.evidence_gap_seconds) || c.evidence_gap_seconds < 60 || c.evidence_gap_seconds > 3600)) throw Error('Invalid evidence_gap_seconds');
  if (!Array.isArray(c.acceptance_urls) || !c.acceptance_urls.length || c.acceptance_urls.length > 16 || c.acceptance_urls.some(u => !/^https:\/\/[a-z0-9.-]+\.neuralmimicry\.ai\//.test(u))) throw Error('Explicit bounded HTTPS estate acceptance URLs required');
  if (typeof c.journal !== 'string' || !c.journal.startsWith('/') || typeof c.inhibit_path !== 'string' || !c.inhibit_path.startsWith('/')) throw Error('Absolute local journal/inhibit paths required');
  return c;
}
// Build one commissioned host from the verified inventory: an IPMI controller
// that manages only this host with power actions enabled, registered services
// and resolvable registered dependencies. Kubernetes nodes use NodeLease
// evidence; native hosts use their Tracey agent (tracey-<id>).
export function recoveryHost(inv, id, kubernetes) {
  const d = inv.devices?.find(x => x.id === id), b = inv.controllers?.find(x => x.id === d?.controller_id);
  if (!d || !b || b.protocol !== 'ipmi' || b.power_actions_enabled !== true || !b.mac_address || b.manages?.length !== 1 || b.manages[0] !== id || !d.addresses?.length) throw Error('Verified IPMI target required: ' + id);
  if (!d.services?.length) throw Error('Registered services required: ' + id);
  if (!d.depends_on?.length) throw Error('Registered dependencies required: ' + id);
  const dependencies = d.depends_on.map(dep => {
    const x = inv.devices.find(y => y.id === dep);
    if (!x?.addresses?.length) throw Error('Unresolved dependency ' + dep);
    return {device_id: dep, address: x.addresses[0], port: dep === 'spirit' ? 6443 : 80};
  });
  return {device_id: id, controller_id: b.id, ...(kubernetes ? {node: id} : {tracey_agent: `tracey-${id}`}), address: d.addresses[0], port: 22, controller_endpoint: b.endpoint, controller_mac: b.mac_address, dependencies};
}
// A refused connection proves the host's network stack answers. A timeout is
// proof it does not, and so is the kernel's "no route to host" (EHOSTUNREACH,
// or EHOSTDOWN): on the local segment that is what a connect returns once ARP
// for a dead host has failed, and it then fails at once instead of timing out.
// ENETUNREACH stays inconclusive, since it describes this host's own routing.
export function tcpErrorState(code) {
  if (code === 'ECONNREFUSED') return 'reachable';
  if (code === 'ETIMEDOUT' || code === 'EHOSTUNREACH' || code === 'EHOSTDOWN') return 'unreachable';
  return 'unknown';
}
export async function tcp(address, port, now = Date.now) {
  return new Promise(resolve => {
    const socket = net.createConnection({host: address, port});
    let settled = false;
    const finish = state => { if (!settled) { settled = true; socket.destroy(); resolve({state, observed_at_unix_ms: now(), source: 'continuum_tcp', reference: `${address}:${port} ${state}`}); } };
    socket.setTimeout(2500, () => finish('unreachable'));
    socket.once('connect', () => finish('healthy'));
    socket.once('error', error => finish(tcpErrorState(error.code)));
  });
}
// Read typed liveness evidence straight from the local Continuum API, using the
// same protected profile as the CLI. Liveness reads ask the server for the
// liveness fields only, so telemetry published by healthy hosts (or missing
// from a failed one) can neither block nor bloat a recovery decision.
async function localLiveness(path, params) {
  const profilePath = `${process.env.HOME}/.nmc/config.json`;
  const st = fs.lstatSync(profilePath);
  if (!st.isFile() || st.isSymbolicLink() || st.uid !== process.getuid() || (st.mode & 0o077)) throw Error('Private local Continuum profile required');
  const profile = JSON.parse(fs.readFileSync(profilePath,'utf8'));
  const connection = profile.connections.find(c=>c.name===profile.default_connection);
  const endpoint = new URL(connection.endpoint);
  if (!['127.0.0.1','localhost','[::1]'].includes(endpoint.hostname) || !['http:','https:'].includes(endpoint.protocol) || !connection.token) throw Error('Authenticated local Continuum connection required');
  const url = new URL(path,endpoint);
  for (const [k, v] of Object.entries({...params, liveness_only: 'true'})) url.searchParams.set(k, v);
  const response = await fetch(url,{headers:{Authorization:`Bearer ${connection.token}`},signal:AbortSignal.timeout(8000)});
  if (!response.ok) throw Error(`Liveness request ${path} failed: HTTP ${response.status}`);
  return unwrap(JSON.stringify(await response.json()));
}
// Bound for CLI output. Generous because a refused read is silent loss of
// evidence: on 8 Dec 2026 the 3 MB Tracey fleet overflowed a 1 MiB bound and
// hid a hung native host from recovery for 15 hours.
export const CLI_MAX_BUFFER_BYTES = 32 * 1024 * 1024;
export async function nmc(args) {
  if (args[0] === 'k8s' && args[1] === 'node-resources') return localLiveness('/k8s/node-resources', {node: args[2]});
  if (args[0] === 'tracey' && args[1] === 'agents') return localLiveness('/tracey/agents', {});
  if (args[0] === 'host' && args[1] === 'maintenance' && args[2] === 'list') return localLiveness('/hosts/maintenance', {});
  return unwrap((await execute('/usr/bin/nmc', [...args, '--output', 'json'], {timeout: args[0] === 'device' && args[1] === 'diagnostics' ? 35000 : 15000, maxBuffer: CLI_MAX_BUFFER_BYTES})).stdout);
}
const targetArgs = (c, t) => ['--cluster-id', c.cluster_id, '--namespace', t.namespace, '--deployment', t.deployment];
// A failed read is recorded with its cause: silent loss of evidence hid the
// 8 Dec 2026 qc00 outage behind an unexplained 'observation unavailable'.
async function observed(call) { try { return {value: await call(), observed_at_unix_ms: Date.now()}; } catch (error) { return {value: null, observed_at_unix_ms: Date.now(), error: String(error?.code ?? error?.message ?? error).slice(0, 160)}; } }
// Select one agent's record from the fleet read; a missing agent is unknown.
export function traceyAgent(fleet, agentId) {
  const agents = fleet?.value?.agents;
  const record = Array.isArray(agents) ? agents.find(a => a?.agent_id === agentId) ?? null : null;
  const error = fleet?.error ? `fleet read failed: ${fleet.error}` : !Array.isArray(agents) ? 'fleet read returned no agent list' : record ? undefined : `${agentId} absent from the fleet`;
  return {value: record, observed_at_unix_ms: fleet?.observed_at_unix_ms, stale_after_seconds: fleet?.value?.stale_after_seconds, status_max_backoff_ms: fleet?.value?.status_max_backoff_ms ?? fleet?.value?.discovery?.status_max_backoff_ms, ...(error ? {error} : {})};
}
export async function collect(c, api = nmc, probe = tcp) {
  const s = {observed_at_unix_ms: Date.now(), hosts: [], services: []};
  const probes = new Map();
  const probeOnce = (address, port) => {
    const key = `${address}:${port}`;
    if (!probes.has(key)) probes.set(key, probe(address, port));
    return probes.get(key);
  };
  // One fleet read serves every native host's Tracey liveness evidence.
  const tracey = c.hosts.some(h => h.tracey_agent) ? observed(() => api(['tracey', 'agents'])) : null;
  await Promise.all([
    (async () => { s.health = await observed(() => api(['server', 'health'])); })(),
    (async () => { s.inventory = await observed(() => api(['device', 'inventory'])); })(),
    // Planned maintenance owns its hosts: a host NMC drained or is rebooting
    // must never be power-cycled as an outage.
    (async () => { s.maintenance = await observed(() => api(['host', 'maintenance', 'list'])); })(),
    (async () => { s.conductor = await observed(() => api(['k8s', 'deployment-status', ...targetArgs(c, c.conductor)])); })(),
    (async () => { s.conductor_recovery = await observed(() => api(['k8s', 'recovery-status', ...targetArgs(c, c.conductor)])); })(),
    ...c.hosts.map(async h => {
      const [liveness, network, dependencies] = await Promise.all([
        h.node ? observed(() => api(['k8s', 'node-resources', h.node])) : tracey.then(t => traceyAgent(t, h.tracey_agent)),
        probeOnce(h.address, h.port),
        Promise.all(h.dependencies.map(async d => ({id: d.device_id, ...(await probeOnce(d.address, d.port))})))
      ]);
      // BMC diagnostics are only evidence for a host that does not answer TCP.
      // Skipping them for live hosts keeps ipmitool load and server request
      // concurrency bounded as the commissioned estate grows.
      const diagnostics = network.state === 'healthy' || network.state === 'reachable'
        ? {value: null, skipped: 'host answers TCP', observed_at_unix_ms: Date.now()}
        : await observed(() => api(['device', 'diagnostics', '--controller-id', h.controller_id]));
      s.hosts.push({id: h.device_id, ...(h.node ? {node: liveness} : {agent: liveness}), network, diagnostics, dependencies});
    }),
    ...c.services.map(async t => {
      const [status, recovery] = await Promise.all([
        observed(() => api(['k8s', 'deployment-status', ...targetArgs(c, t)])),
        observed(() => api(['k8s', 'recovery-status', ...targetArgs(c, t)]))
      ]);
      s.services.push({namespace: t.namespace, deployment: t.deployment, status, recovery});
    })
  ]);
  s.acceptance = await Promise.all(c.acceptance_urls.map(async url => { try { const response = await fetch(url, {redirect: 'manual', signal: AbortSignal.timeout(5000)}); await response.body?.cancel(); return {url, status: response.status, observed_at_unix_ms: Date.now()}; } catch { return {url, status: null, observed_at_unix_ms: Date.now()}; } }));
  return s;
}
// Classify one commissioned host from a snapshot:
// - eligible: independently proven down (liveness evidence expired, TCP timed
//   out, BMC reports power on without faults, dependencies healthy);
// - healthy: positive evidence the host is alive (TCP answers, or a fresh
//   Ready/renewing Lease or healthy Tracey agent);
// - unknown: evidence missing, stale or not yet conclusive;
// - ineligible: the inventory no longer matches the commissioned identity;
// - maintenance: NMC holds the host for planned maintenance (drain, reboot,
//   upgrade or a manual hold), so it is down on purpose.
// Only eligible ever authorizes an action. Unknown is never proof of failure,
// but neither is it proof of recovery (see Watchdog.tick).
// Planned maintenance view for one host: 'maintenance' while NMC holds it,
// or any other device its controller powers (a chassis action reaches them
// all); null when it does not; 'unknown' when the view is missing or stale,
// because a host that may be rebooting on purpose is never proven down.
export function maintenanceEvidence(s, h, now = Date.now(), inv = null) {
  const m = s.maintenance;
  if (!m?.value || !fresh(m.observed_at_unix_ms, now) || !Array.isArray(m.value.hosts)) return {state: 'unknown', reason: `Planned maintenance view unavailable${m?.error ? ` (${m.error})` : ''}`};
  if (m.value.state_available === false) return {state: 'unknown', reason: 'Planned maintenance state unavailable on Continuum'};
  const held = id => {
    const entry = m.value.hosts.find(x => x?.host_id === id);
    return {entry, held: entry?.under_maintenance === true || (Array.isArray(m.value.under_maintenance) && m.value.under_maintenance.includes(id))};
  };
  const own = held(h.device_id);
  if (own.held) return {state: 'maintenance', reason: `Under planned maintenance${own.entry?.maintenance_id ? ` ${own.entry.maintenance_id}` : ''} (${own.entry?.state ?? 'held'})`};
  const controller = inv?.controllers?.find(x => x.id === h.controller_id);
  for (const id of Array.isArray(controller?.manages) ? controller.manages : []) {
    if (id !== h.device_id && held(id).held) return {state: 'maintenance', reason: `Controller ${h.controller_id} also powers ${id}, which is under planned maintenance`};
  }
  return null;
}
export function hostEvidence(c, s, h, inv, now = Date.now()) {
  const observedFresh = o => o?.value && fresh(o.observed_at_unix_ms, now);
  const unknown = reason => ({state: 'unknown', reason});
  const healthy = reason => ({state: 'healthy', reason});
  const maintenance = maintenanceEvidence(s, h, now, inv);
  if (maintenance) return maintenance;
  const o = s.hosts?.find(x => x.id === h.device_id);
  const dev = inv.devices?.find(x => x.id === h.device_id);
  const controller = inv.controllers?.find(x => x.id === h.controller_id);
  if (!dev || dev.controller_id !== h.controller_id || !dev.addresses?.includes(h.address) || !controller?.manages?.includes(h.device_id) || controller.endpoint !== h.controller_endpoint || controller.mac_address !== h.controller_mac || controller.power_actions_enabled !== true || !dev.services?.length || !sameSet(dev.depends_on, h.dependencies.map(d => d.device_id))) return {state: 'ineligible', reason: 'Inventory identity, controller or power policy differs from the commissioned host'};
  if (!o) return unknown('No observation');
  const tcpFresh = o.network && fresh(o.network.observed_at_unix_ms, now);
  if (tcpFresh && (o.network.state === 'healthy' || o.network.state === 'reachable')) return healthy('Host answers TCP');
  if (h.node) {
    // Require a fresh direct node/Lease query plus independently timed-out TCP.
    // Missing/malformed Lease evidence is unknown, never proof of failure.
    const n = o.node?.value;
    if (observedFresh(o.node) && n.node === h.node && fresh(n.observed_at_unix_ms, now) && (n.ready === true || n.lease?.healthy === true)) return healthy('Node Ready or Lease renewing');
    const lease = n?.lease;
    const leaseAt = typeof lease?.renew_time === 'string' && /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?Z$/.test(lease.renew_time) ? Date.parse(lease.renew_time) : NaN;
    if (!Number.isFinite(leaseAt) || !Number.isInteger(lease.duration_seconds) || lease.duration_seconds < 1 || lease.duration_seconds > 3600 || now - leaseAt < Math.max(c.outage_seconds * 1000, lease.duration_seconds * 1000 + 30000)) return unknown('Node Lease unavailable or not yet expired');
    if (lease.available !== true || lease.healthy !== false || !observedFresh(o.node) || n.node !== h.node || n.ready !== false || !fresh(n.observed_at_unix_ms, now)) return unknown('Node liveness evidence unavailable');
  } else {
    // Native host: NMC polls the host's own Tracey agent directly. Require a
    // current poll that has failed for longer than both the outage window and
    // the fleet's staleness bound.
    const a = o.agent, r = a?.value;
    if (!r || !fresh(a.observed_at_unix_ms, now)) return unknown(`Tracey agent observation unavailable${a?.error ? ` (${a.error})` : ''}`);
    if (r.status === 'healthy' && r.stale === false) return healthy('Tracey agent healthy');
    const staleAfter = Number.isInteger(a.stale_after_seconds) && a.stale_after_seconds > 0 && a.stale_after_seconds <= 3600 ? a.stale_after_seconds : 90;
    const lastSeen = r.last_seen_epoch_ms, lastQuery = r.last_query_epoch_ms;
    if (!Number.isSafeInteger(lastSeen) || lastSeen <= 0 || lastSeen > now || now - lastSeen < Math.max(c.outage_seconds * 1000, (staleAfter + 30) * 1000)) return unknown('Tracey agent not seen before, or not yet past the outage window');
    // Continuum backs off polling an unreachable agent up to its configured
    // maximum, so a current poll is one within that backoff (at least 120 s).
    const backoff = a.status_max_backoff_ms;
    const queryBound = Number.isSafeInteger(backoff) && backoff > 0 && backoff <= 600000 ? Math.max(120000, backoff + 30000) : 120000;
    if (r.stale !== true || r.status_reachable !== false || r.status === 'healthy' || !Number.isSafeInteger(lastQuery) || now - lastQuery < -5000 || now - lastQuery > queryBound) return unknown('Tracey agent is not being polled, or not proven offline');
  }
  if (o.network?.state !== 'unreachable' || !tcpFresh) return unknown(`TCP probe ${o.network?.state ?? 'missing'}`);
  if (!observedFresh(o.diagnostics) || !fresh(o.diagnostics.value.observed_at_unix_ms, now) || !/System Power\s*:\s*on/.test(o.diagnostics.value.chassis_status ?? '') || /Power Overload\s*:\s*true|Main Power Fault\s*:\s*true|Cooling\/Fan Fault\s*:\s*true/.test(o.diagnostics.value.chassis_status ?? '')) return unknown('BMC power-on/fault evidence unavailable');
  if (!sameSet(o.dependencies?.map(d => d.id), dev.depends_on)) return unknown('Dependency observations incomplete');
  const failed = o.dependencies.find(d => d.state !== 'healthy' || !fresh(d.observed_at_unix_ms, now));
  if (failed) return unknown(`Dependency ${failed.id} ${failed.state}`);
  return {state: 'eligible', reason: 'Independently proven unreachable', decision: {action: 'warm_restart', target: h, key: `host/${h.device_id}`, device: dev, controller, observation: o, inventory: inv}};
}
export function assess(c, s, now = Date.now()) {
  const observedFresh = o => o?.value && fresh(o.observed_at_unix_ms, now);
  const summary = states => Object.fromEntries(Object.entries(states).filter(([, v]) => v.state !== 'healthy').map(([k, v]) => [k, v.reason]));
  const blocked = (reason, states) => { const hosts = summary(states); return {action: 'hold', reason, states, ...(Object.keys(hosts).length ? {hosts} : {})}; };
  if (!observedFresh(s.health) || s.health.value.status !== 'ok' || !observedFresh(s.inventory) || s.inventory.value.stale !== false || (!Number.isSafeInteger(s.inventory.value.generated_at_unix_ms) || now - s.inventory.value.generated_at_unix_ms < 0 || now - s.inventory.value.generated_at_unix_ms > c.inventory_max_age_seconds * 1000)) {
    const reason = 'Continuum or inventory evidence unavailable/stale';
    return {action: 'hold', reason, states: Object.fromEntries(c.hosts.map(h => [h.device_id, {state: 'unknown', reason}]))};
  }
  // Host recovery is independent of application health and Pod placement. A
  // Deployment may have lost every old Pod five minutes into a node outage.
  const conductorOutage = observedFresh(s.conductor) && observedFresh(s.conductor_recovery) && s.conductor.value.pod_diagnostics_available === true && s.conductor.value.pod_diagnostics_truncated === false && s.conductor.value.ready_replicas === 0 && s.conductor.value.desired_replicas >= 1;
  const inv = s.inventory.value;
  const states = Object.fromEntries(c.hosts.map(h => [h.device_id, hostEvidence(c, s, h, inv, now)]));
  // Prioritise service recovery on healthy hosts. Server preflight rechecks
  // policy, placement, NodeLease, strategy and resource version before patch.
  for (const t of conductorOutage ? c.services : []) {
    const o = s.services.find(x => x.namespace === t.namespace && x.deployment === t.deployment);
    if (observedFresh(o?.status) && observedFresh(o?.recovery) && !ready(o.status.value) && o.recovery.value.eligible === true && o.recovery.value.recovery_enabled === true && o.recovery.value.readiness_degraded === true && o.recovery.value.hosts?.length && o.recovery.value.hosts.every(h => h.healthy === true && h.node_lease_healthy === true)) return {action: 'service_restart', target: t, key: `service/${t.namespace}/${t.deployment}`, preflight: o.recovery.value, states};
  }
  for (const h of c.hosts) if (states[h.device_id].state === 'eligible') return {...states[h.device_id].decision, states};
  return blocked('No independently proven eligible recovery target', states);
}
export function allowedByHistory(c, records, decision, now) {
  const intents = records.filter(r => r.phase === 'intent');
  if (intents.some(r => !records.some(x => x.phase === 'recovered' && x.request_id === r.request_id))) return false;
  if (intents.some(r => !Number.isSafeInteger(r.observed_at_unix_ms) || r.observed_at_unix_ms > now)) return false;
  const recent = intents.filter(r => now - r.observed_at_unix_ms < 86400000);
  return recent.length < c.daily_action_budget && !recent.some(r => r.key === decision.key && now - r.observed_at_unix_ms < c.cooldown_seconds * 1000);
}
export class Journal {
  constructor(path) {
    this.path = path;
    const flags = fs.constants.O_RDWR | fs.constants.O_CREAT | fs.constants.O_APPEND | fs.constants.O_NOFOLLOW;
    this.fd = fs.openSync(path, flags, 0o600);
    const st = fs.fstatSync(this.fd);
    if (!st.isFile() || (st.mode & 0o077) || st.uid !== process.getuid() || st.size > 16 * 1024 * 1024) throw Error('Unsafe or oversized availability journal');
    this.records = fs.readFileSync(this.fd, 'utf8').split('\n').filter(Boolean).map(line => JSON.parse(line));
    if (this.records.some(r => !['intent', 'submitted', 'recovered', 'failed'].includes(r.phase) || typeof r.request_id !== 'string' || !Number.isSafeInteger(r.observed_at_unix_ms))) throw Error('Invalid journal; recovery disabled');
  }
  compact(now = Date.now()) {
    const retired = new Set(this.records.filter(r => r.phase === 'recovered' && r.observed_at_unix_ms < now - 7 * 86400000).map(r => r.request_id));
    if (!retired.size) return;
    // Never retire an unresolved/failed intent or the cooldown/budget window.
    const old = this.records.filter(r => retired.has(r.request_id));
    const keep = this.records.filter(r => !retired.has(r.request_id));
    for (let i = 3; i >= 1; i--) if (fs.existsSync(`${this.path}.${i}.gz`)) fs.renameSync(`${this.path}.${i}.gz`, `${this.path}.${i+1}.gz`);
    fs.writeFileSync(`${this.path}.1.gz`, gzipSync(old.map(r=>JSON.stringify(r)+'\n').join('')), {mode:0o600});
    const archive = fs.openSync(`${this.path}.1.gz`, 'r'); try { fs.fsyncSync(archive); } finally { fs.closeSync(archive); }
    const temp = `${this.path}.${randomUUID()}.tmp`;
    const fd = fs.openSync(temp, fs.constants.O_WRONLY | fs.constants.O_CREAT | fs.constants.O_EXCL | fs.constants.O_NOFOLLOW, 0o600);
    try { fs.writeFileSync(fd, keep.map(r=>JSON.stringify(r)+'\n').join('')); fs.fsyncSync(fd); } finally { fs.closeSync(fd); }
    fs.renameSync(temp,this.path);
    const parent = fs.openSync(new URL('.',pathToFileURL(this.path)), 'r'); try { fs.fsyncSync(parent); } finally { fs.closeSync(parent); }
    fs.closeSync(this.fd);
    this.fd=fs.openSync(this.path,fs.constants.O_RDWR|fs.constants.O_APPEND|fs.constants.O_NOFOLLOW);
    this.records=keep;
  }
  append(record) {
    if (fs.fstatSync(this.fd).size > 4*1024*1024) this.compact();
    const bytes=Buffer.from(`${JSON.stringify(record)}\n`);
    if (fs.fstatSync(this.fd).size + bytes.length > 16*1024*1024) throw Error('Recovery audit bound reached; retained unresolved evidence, mutation held');
    let offset=0; while(offset<bytes.length) offset+=fs.writeSync(this.fd,bytes,offset);
    fs.fsyncSync(this.fd); this.records.push(record);
  }
}
export function requestFor(decision, requestId, now) {
  if (decision.action === 'service_restart') return {cluster_id: decision.cluster_id, namespace: decision.target.namespace, deployment: decision.target.deployment, request_id: requestId};
  const {device: d, controller: b, observation: o, inventory: inv} = decision;
  const evidence = (state, reference, at = now) => ({state, observed_at_unix_ms: at, source: 'continuum_availability_watchdog', reference});
  const reference = decision.target.node
    ? `Fresh Kubernetes NodeLease and NotReady observation for ${decision.target.node}; independent TCP timeout ${o.network.reference}`
    : `Fresh Tracey agent ${decision.target.tracey_agent} offline observation (last seen ${Math.round((now - o.agent.value.last_seen_epoch_ms) / 1000)}s ago); independent TCP timeout ${o.network.reference}`;
  return {controller_id: b.id, device_id: d.id, action: 'warm_restart', request_id: requestId, change_id: requestId, reason: decision.target.node ? 'Independent Continuum recovery: repeated direct stale host NodeLease and unreachable host; fresh controller/dependency proof.' : 'Independent Continuum recovery: repeated offline host Tracey agent and unreachable host; fresh controller/dependency proof.', expected_inventory_revision: inv.revision,
    preflight: {observed_at_unix_ms: now, inventory_revision: inv.revision, dependency_graph_revision: inv.dependency_graph_revision, expected_power_state: 'On', target_identity_verified: true, dependencies_healthy: true, dependents_known: true, affected_services_healthy: false, monitoring_healthy: false, affected_services: d.affected_services, dependency_ids: d.depends_on,
      host_recovery: {outage_id: requestId, target: {device_id: d.id, ...evidence('unreachable', reference)}, hosted_services: d.services.map(service => ({service, ...evidence('unavailable', `Registered local service on independently unreachable host ${d.id}; ${reference}`)})), dependencies: o.dependencies.map(dep => ({dependency_id: dep.id, ...evidence('healthy', dep.reference, dep.observed_at_unix_ms)})), monitoring: evidence('unavailable', `Host ${d.id} is independently unreachable; its local monitoring cannot provide evidence. Independent Continuum, Kubernetes and BMC observations remain available`)}}};
}
// Positive live-host evidence after an action: liveness proof plus TCP and
// healthy dependencies, for either kind of host.
function hostRecovered(c, snapshot, key, now) {
  const h = c.hosts.find(x => `host/${x.device_id}` === key);
  const o = snapshot.hosts.find(x => `host/${x.id}` === key);
  if (!h || !o) return false;
  const nowFresh = v => v?.value && fresh(v.observed_at_unix_ms, now);
  const live = h.node
    ? nowFresh(o.node) && o.node.value?.ready === true && o.node.value.lease?.available === true && o.node.value.lease.healthy === true && fresh(o.node.value.observed_at_unix_ms, now)
    : nowFresh(o.agent) && o.agent.value.status === 'healthy' && o.agent.value.stale === false;
  return live && o.network.state === 'healthy' && fresh(o.network.observed_at_unix_ms, now) && o.dependencies.every(d => d.state === 'healthy' && fresh(d.observed_at_unix_ms, now));
}
export class Watchdog {
  constructor(c, journal, api = nmc, collector = collect, clock = Date.now, boots = null) { this.config = validateConfig(c); this.journal = journal; this.api = api; this.collector = collector; this.streak = null; this.hostStreaks = new Map(); this.recoveryStreak = 0; this.clock = clock; this.boots=boots; }
  resetStreaks() { this.streak = null; this.hostStreaks.clear(); }
  // Per-host failure streaks. A proven-down sample extends a host's streak;
  // positive live evidence or an identity change ends it. A sample without
  // conclusive evidence (a timed-out API read, a busy BMC, a stale fleet view)
  // neither counts nor erases the streak, up to evidence_gap_seconds since the
  // last proven sample. Without this, one failed read in any tick restarted
  // the count and a hung host waited hours for enough clean ticks in a row.
  updateHostStreaks(states, now) {
    const gap = (this.config.evidence_gap_seconds ?? 600) * 1000;
    for (const h of this.config.hosts) {
      const key = `host/${h.device_id}`, state = states?.[h.device_id]?.state ?? 'unknown', streak = this.hostStreaks.get(key);
      if (state === 'eligible') this.hostStreaks.set(key, streak ? {...streak, samples: streak.samples + 1, last: now} : {samples: 1, since: now, last: now});
      else if (!(state === 'unknown' && streak && now - streak.last <= gap)) this.hostStreaks.delete(key);
    }
  }
  async tick(now = this.clock()) {
    const c = this.config;
    const snapshot = await this.collector(c, this.api);
    now = Math.max(now, this.clock());
    this.boots?.observe(c,snapshot,now);
    const unresolved = this.journal.records.find(r => r.phase === 'intent' && !this.journal.records.some(x => x.request_id === r.request_id && x.phase === 'recovered'));
    if (unresolved) {
      // Reconcile actual state after process restart or a lost response. Never
      // resubmit an acknowledged or ambiguous mutation, even with a new ID.
      const nowFresh = o => o?.value && fresh(o.observed_at_unix_ms, now);
      const healthy = unresolved.action === 'warm_restart'
        ? hostRecovered(c, snapshot, unresolved.key, now)
        : nowFresh(snapshot.conductor) && ready(snapshot.conductor.value) && snapshot.services.every(s => nowFresh(s.status) && ready(s.status.value)) && snapshot.acceptance?.length === c.acceptance_urls.length && snapshot.acceptance.every(p => fresh(p.observed_at_unix_ms, now) && [200, 302, 401].includes(p.status));
      this.recoveryStreak = healthy ? this.recoveryStreak + 1 : 0;
      if (this.recoveryStreak >= c.failure_samples) this.journal.append({phase: 'recovered', request_id: unresolved.request_id, observed_at_unix_ms: now, key: unresolved.key});
      else if (now - unresolved.observed_at_unix_ms > c.recovery_seconds * 1000 && !this.journal.records.some(r=>r.phase==='failed' && r.request_id===unresolved.request_id)) this.journal.append({phase: 'failed', request_id: unresolved.request_id, observed_at_unix_ms: now, key: unresolved.key, reason: 'Recovery deadline exceeded; circuit remains open until sustained live recovery is proven'});
      return {action: 'reconcile', request_id: unresolved.request_id};
    }
    if (fs.existsSync(c.inhibit_path)) { this.resetStreaks(); return {action: 'hold', reason: 'Maintenance inhibition active'}; }
    const decision = assess(c, snapshot, now);
    this.updateHostStreaks(decision.states, now);
    let chosen = null;
    if (decision.action === 'service_restart') {
      if (this.streak?.key === decision.key) this.streak.samples++; else this.streak = {key: decision.key, samples: 1, since: now};
      if (this.streak.samples < c.failure_samples || now - this.streak.since < c.outage_seconds * 1000) return {action: 'observe', target: decision.key};
      chosen = decision;
    } else {
      this.streak = null;
      for (const h of c.hosts) {
        const key = `host/${h.device_id}`, streak = this.hostStreaks.get(key), st = decision.states?.[h.device_id];
        if (st?.state === 'eligible' && streak.samples >= c.failure_samples && now - streak.since >= c.outage_seconds * 1000) { chosen = st.decision; break; }
      }
      if (!chosen) {
        // Report the most advanced open streak, or why nothing is eligible.
        const open = [...this.hostStreaks.entries()].sort((x, y) => y[1].samples - x[1].samples)[0];
        if (open) {
          const id = open[0].slice('host/'.length), st = decision.states?.[id];
          return {action: 'observe', target: open[0], samples: open[1].samples, ...(st?.state === 'eligible' ? {} : {evidence: 'unavailable', reason: st?.reason ?? decision.reason})};
        }
        return {action: 'hold', reason: decision.reason, ...(decision.hosts ? {hosts: decision.hosts} : {})};
      }
    }
    if (!c.enabled || !allowedByHistory(c, this.journal.records, chosen, now)) return {action: 'hold', reason: 'Mutation disabled or action budget/circuit breaker open', target: chosen.key};
    // Recollect every signal immediately before intent. Conductor returning,
    // inventory drift, dependency loss or a healthy host cancels the decision;
    // an inconclusive final read retries on the next tick without a new count.
    const finalSnapshot = await this.collector(c, this.api);
    const finalAssessment = assess(c, finalSnapshot, this.clock());
    let final;
    if (chosen.action === 'service_restart') final = finalAssessment.action === 'service_restart' && finalAssessment.key === chosen.key ? finalAssessment : null;
    else {
      const st = finalAssessment.states?.[chosen.target.device_id];
      if (st?.state === 'unknown' && !fs.existsSync(c.inhibit_path)) return {action: 'hold', reason: 'Final preflight evidence unavailable; retrying', target: chosen.key};
      final = st?.state === 'eligible' ? st.decision : null;
    }
    if (!final || fs.existsSync(c.inhibit_path)) { if (chosen.action === 'service_restart') this.streak = null; else this.hostStreaks.delete(chosen.key); return {action: 'hold', reason: 'Preflight changed'}; }
    const id = `continuum-${randomUUID()}`;
    final.cluster_id = c.cluster_id;
    const request = requestFor(final, id, this.clock());
    this.journal.append({phase: 'intent', observed_at_unix_ms: this.clock(), request_id: id, key: final.key, action: final.action, request, snapshot: finalSnapshot});
    try {
      const result = await this.api(final.action === 'warm_restart' ? ['device', 'action', '--request-json', JSON.stringify(request)] : ['k8s', 'restart-deployment', ...targetArgs(c, final.target), '--request-id', id]);
      this.journal.append({phase: 'submitted', observed_at_unix_ms: this.clock(), request_id: id, result});
    } catch { this.journal.append({phase: 'submitted', observed_at_unix_ms: this.clock(), request_id: id, outcome: 'ambiguous; inspect actual state; no resubmission'}); }
    this.resetStreaks();
    return {action: final.action, request_id: id, target: final.key};
  }
}
if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const config = validateConfig(JSON.parse(fs.readFileSync(process.argv[2], 'utf8')));
  const bootPath=new URL('./host-boot-observations.jsonl',pathToFileURL(config.journal));
  const watchdog = new Watchdog(config, new Journal(config.journal),nmc,collect,Date.now,new BootJournal(bootPath.pathname));
  for (;;) { try { process.stdout.write(`${JSON.stringify(await watchdog.tick())}\n`); } catch (error) { watchdog.resetStreaks(); process.stderr.write(`Availability observation blocked: ${error.message}\n`); } await new Promise(resolve => setTimeout(resolve, config.interval_seconds * 1000)); }
}

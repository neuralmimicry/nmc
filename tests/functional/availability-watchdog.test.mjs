import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import {assess, allowedByHistory, Watchdog, Journal, unwrap, validateConfig, requestFor, collect, recoveryHost, traceyAgent, tcpErrorState, nmc, maintenanceEvidence} from '../../scripts/availability-watchdog.mjs';
import {BootJournal} from '../../scripts/host-boot-journal.mjs';
const stamp = Date.now();
const observed = value => ({value, observed_at_unix_ms: stamp});
const evidence = (state, reference = 'observed') => ({state, source: 'test', reference, observed_at_unix_ms: stamp});
const config = () => ({enabled: true, cluster_id: 'rk1', conductor: {namespace:'conductor', deployment:'conductor'}, hosts:[{device_id:'qc01', controller_id:'qc01-bmc', node:'qc01', address:'192.168.1.61', port:22, controller_endpoint:'192.168.1.51', controller_mac:'70:e2:84:1b:a3:dc', dependencies:[{device_id:'spirit', address:'192.168.1.2', port:6443}]}], services:[], acceptance_urls:['https://octobot.neuralmimicry.ai/'], inventory_max_age_seconds:86400, interval_seconds:10, failure_samples:3, outage_seconds:120, cooldown_seconds:3600, recovery_seconds:600, daily_action_budget:2, journal:'/var/lib/nmc/test-journal', inhibit_path:'/nonexistent-watchdog-test-inhibit'});
test('boot history survives observer restarts and records boot changes once',()=>{
 const dir=fs.mkdtempSync(path.join(os.tmpdir(),'boot-history-')),file=path.join(dir,'boots');
 try {
  const s=snapshot(),c=config(),h=s.hosts[0];h.node.value.ready=true;h.node.value.lease.healthy=true;h.network.state='healthy';h.node.value.boot_id='boot-before';
  new BootJournal(file).observe(c,s,stamp);assert.equal(fs.existsSync(file),false);
  h.node.value.boot_id='boot-after';new BootJournal(file).observe(c,s,stamp+1000);
  new BootJournal(file).observe(c,s,stamp+2000);
  const records=fs.readFileSync(file,'utf8').trim().split('\n').map(JSON.parse);
  assert.equal(records.length,1);assert.equal(records[0].previous_boot_id,'boot-before');assert.equal(records[0].boot_id,'boot-after');assert.equal(records[0].action,'reboot');assert.equal(records[0].previous_observed_at_unix_ms,stamp);
  assert.equal(fs.statSync(file).mode&0o077,0);
 } finally {fs.rmSync(dir,{recursive:true,force:true});}
});
test('stale or mismatched evidence cannot establish a boot baseline',()=>{
 const dir=fs.mkdtempSync(path.join(os.tmpdir(),'boot-evidence-'));
 try {for(const mutate of [s=>s.inventory.value.stale=true,s=>s.inventory.value.controllers[0].mac_address='wrong',s=>s.hosts[0].node.value.node='other',s=>s.hosts[0].network.observed_at_unix_ms=stamp-60001,s=>s.hosts[0].node.value.observed_at_unix_ms=stamp+1]){
  const s=snapshot(),h=s.hosts[0];h.node.value.ready=true;h.node.value.lease.healthy=true;h.network.state='healthy';h.node.value.boot_id='boot-baseline';mutate(s);
  const journal=new BootJournal(path.join(dir,'boots'));journal.observe(config(),s,stamp);assert.deepEqual(journal.state,{});
 }} finally {fs.rmSync(dir,{recursive:true,force:true});}
});
test('boot history rotation is bounded and unsafe audit files are rejected',()=>{
 const dir=fs.mkdtempSync(path.join(os.tmpdir(),'boot-rotation-')),file=path.join(dir,'boots'),j=new BootJournal(file);
 try {for(let i=0;i<7;i++){fs.writeFileSync(file,' '.repeat(1024*1024+1),{mode:0o600});j.append({request_id:'boot-'+i});}
  assert(fs.existsSync(file+'.4'));assert(!fs.existsSync(file+'.5'));
  fs.chmodSync(file,0o644);assert.throws(()=>j.append({}));
  fs.unlinkSync(file);fs.symlinkSync(file+'.1',file);assert.throws(()=>j.append({}));
 } finally {fs.rmSync(dir,{recursive:true,force:true});}
});
function snapshot() { return {health:observed({status:'ok'}), inventory:observed({stale:false, generated_at_unix_ms:stamp, revision:'revision', dependency_graph_revision:'graph', devices:[{id:'qc01', addresses:['192.168.1.61'], controller_id:'qc01-bmc', services:['NFS','pod:conductor'], affected_services:['NFS','pod:conductor','octobot'], depends_on:['spirit']}], controllers:[{id:'qc01-bmc', endpoint:'192.168.1.51', mac_address:'70:e2:84:1b:a3:dc', manages:['qc01'], power_actions_enabled:true}]}), conductor:observed({ready_replicas:0,desired_replicas:1,pod_diagnostics_available:true,pod_diagnostics_truncated:false,pods:[{node:'qc01'}]}), conductor_recovery:observed({hosts:[{name:'qc01',node_lease_healthy:false,healthy:false,node_lease_renew_time:new Date(stamp-300000).toISOString(),node_lease_duration_seconds:40}]}), maintenance:observed({enabled:true,state_available:true,hosts:[{host_id:'qc01',state:'active',under_maintenance:false}],under_maintenance:[]}), hosts:[{id:'qc01',node:observed({node:'qc01',ready:false,observed_at_unix_ms:stamp,lease:{available:true,healthy:false,renew_time:new Date(stamp-300000).toISOString(),duration_seconds:40}}),network:evidence('unreachable'),diagnostics:observed({observed_at_unix_ms:stamp,chassis_status:'System Power : on\nMain Power Fault : false'}),dependencies:[{id:'spirit',...evidence('healthy')}]}],services:[]}; }
test('warm recovery requires independent, complete, fresh evidence', () => {
  assert.equal(assess(config(),snapshot(),stamp).action,'warm_restart');
  for (const mutate of [s=>s.hosts[0].network.state='reachable',s=>s.hosts[0].network.state='unknown',s=>s.hosts[0].node.value.ready=true,s=>s.hosts[0].node.value.lease.healthy=true,s=>s.hosts[0].dependencies[0].state='unknown',s=>s.inventory.value.stale=true,s=>s.inventory.value.controllers[0].endpoint='192.168.1.52',s=>s.inventory.value.devices[0].depends_on.push('swrack'),s=>s.hosts[0].diagnostics.value.chassis_status='System Power : on\nMain Power Fault : true',s=>s.hosts[0].node.value.lease.available=false,s=>s.hosts[0].node.value.lease.renew_time='bad-time']) {
    const s=snapshot(); mutate(s); assert.equal(assess(config(),s,stamp).action,'hold');
  }
  assert.equal(assess(config(),snapshot(),stamp+60001).action,'hold');
});
test('request preserves complete registered local impacts and dependency observations',()=>{
  const d=assess(config(),snapshot(),stamp); const r=requestFor(d,'recovery-0001',stamp);
  assert.equal(r.action,'warm_restart'); assert.deepEqual(r.preflight.affected_services,d.device.affected_services);
  assert.deepEqual(r.preflight.host_recovery.hosted_services.map(s=>s.service),d.device.services);
  assert.equal(r.preflight.host_recovery.dependencies[0].dependency_id,'spirit');
});
test('service restart has priority and does not reboot a healthy host',()=>{
  const c=config(); c.services=[{namespace:'customers',deployment:'customers'}];
  const s=snapshot(); s.hosts[0].node.value.ready=true; s.services=[{...c.services[0], status:observed({ready_replicas:0}), recovery:observed({eligible:true,recovery_enabled:true,readiness_degraded:true,hosts:[{healthy:true,node_lease_healthy:true}]})}];
  assert.equal(assess(c,s,stamp).action,'service_restart');
  s.services[0].recovery.value.recovery_enabled=false; s.hosts[0].node.value.ready=true;
  assert.equal(assess(c,s,stamp).action,'hold');
});
test('durable budgets and unresolved replies survive process restart',()=>{
  const c=config(), d=assess(c,snapshot(),stamp);
  const intent={phase:'intent',request_id:'one',key:d.key,observed_at_unix_ms:stamp-1};
  assert.equal(allowedByHistory(c,[intent],d,stamp),false);
  assert.equal(allowedByHistory(c,[intent,{phase:'failed',request_id:'one'}],d,stamp),false);
  assert.equal(allowedByHistory(c,[intent,{phase:'recovered',request_id:'one'}],d,stamp),false);
  assert.equal(allowedByHistory(c,[intent,{phase:'recovered',request_id:'one'}],d,stamp+86400001),true);
});
test('a recovered host may recover a later independent outage after cooldown within the daily budget',()=>{
 const c=config(),d=assess(c,snapshot(),stamp);
 const records=[{phase:'intent',request_id:'prior',key:d.key,action:'warm_restart',observed_at_unix_ms:stamp-3600001},{phase:'recovered',request_id:'prior',observed_at_unix_ms:stamp-3500000}];
 assert.equal(allowedByHistory(c,records,d,stamp),true);
 assert.equal(allowedByHistory(c,[...records,{phase:'intent',request_id:'second',key:'host/other',observed_at_unix_ms:stamp-3600001},{phase:'recovered',request_id:'second'}],d,stamp),false);
});
test('journal is owner-only, fsynced, and rejects symlinks/corruption',()=>{
  const dir=fs.mkdtempSync(path.join(os.tmpdir(),'watchdog-'));
  try { const p=path.join(dir,'audit');const j=new Journal(p);j.append({phase:'intent',request_id:'one',observed_at_unix_ms:stamp});assert.equal(new Journal(p).records.length,1);fs.symlinkSync(p,path.join(dir,'link'));assert.throws(()=>new Journal(path.join(dir,'link')));fs.appendFileSync(p,'bad-json\n');assert.throws(()=>new Journal(p)); } finally {fs.rmSync(dir,{recursive:true,force:true});}
});
test('journal compaction retains unresolved intents and the live cooldown window',()=>{
 const dir=fs.mkdtempSync(path.join(os.tmpdir(),'watchdog-rotation-'));
 try {
  const p=path.join(dir,'audit'),j=new Journal(p),old=stamp-8*86400000;
  j.append({phase:'intent',request_id:'retired',observed_at_unix_ms:old});
  j.append({phase:'recovered',request_id:'retired',observed_at_unix_ms:old+1});
  j.append({phase:'intent',request_id:'unresolved',observed_at_unix_ms:old});
  j.append({phase:'intent',request_id:'recent',observed_at_unix_ms:stamp-1000});
  j.append({phase:'recovered',request_id:'recent',observed_at_unix_ms:stamp});
  j.compact(stamp);
  assert.deepEqual(new Journal(p).records.map(r=>r.request_id),['unresolved','recent','recent']);
  assert(fs.existsSync(p+'.1.gz'));
 } finally {fs.rmSync(dir,{recursive:true,force:true});}
});
test('inconclusive evidence neither counts nor erases a host streak until the evidence gap expires',async()=>{
  const c=config(); const calls=[]; const j={records:[],append:r=>j.records.push(r)};
  const w=new Watchdog(c,j,async args=>calls.push(args),async()=>snapshot());
  assert.equal((await w.tick(stamp)).action,'observe');
  assert.equal((await w.tick(stamp+30000)).action,'observe');
  // The fixed snapshot is now stale: nothing is proven either way.
  const held=await w.tick(stamp+120000);
  assert.equal(held.action,'observe');assert.equal(held.evidence,'unavailable');assert.equal(held.samples,2);
  assert.equal(calls.length,0);
  // Past the gap since the last proven sample, the streak ends.
  assert.equal((await w.tick(stamp+30000+600001)).action,'hold');
  assert.equal(w.hostStreaks.size,0);assert.equal(calls.length,0);
});
const refresh=(s,now)=>{const walk=v=>{if(v&&typeof v==='object')for(const k of Object.keys(v))if(k==='observed_at_unix_ms'||k==='generated_at_unix_ms')v[k]=now;else walk(v[k]);};walk(s);return s;};
test('a hung host is restarted although every other read fails (the 29 Nov qc05 pattern)',async()=>{
  // On 29 Nov qc05 was down from 09:05; one failed read per tick reset the
  // streak (246 runs of proven samples, none longer than four ticks), and the
  // restart came only at 18:22. With half of all collections inconclusive,
  // about 35 s apart, the restart must now follow within minutes.
  for(const seed of [1,7,42,99,2026]){
    let now=stamp,x=seed;const rand=()=>((x=(x*1103515245+12345)%2147483648)/2147483648);
    const c=config(),calls=[],j={records:[],append:r=>j.records.push(r)};
    const collector=async()=>{const s=refresh(snapshot(),now);if(rand()<0.5)s.hosts[0].node.value=null;return s;};
    const w=new Watchdog(c,j,async args=>{calls.push(args);return {ok:true};},collector,()=>now);
    let ticks=0;for(;ticks<30&&!calls.length;ticks++){await w.tick();now+=35000;}
    assert.equal(calls.length,1,`seed ${seed}`);assert.equal(calls[0][1],'action');assert(ticks<=20,`seed ${seed}: ${ticks} ticks`);
  }
});
test('positive live evidence ends a host streak',async()=>{
  let now=stamp,alive=false;const c=config(),j={records:[],append:r=>j.records.push(r)};
  const collector=async()=>{const s=refresh(snapshot(),now);if(alive)s.hosts[0].network.state='healthy';return s;};
  const w=new Watchdog(c,j,async()=>assert.fail('no action'),collector,()=>now);
  await w.tick();now+=35000;await w.tick();now+=35000;alive=true;
  assert.equal((await w.tick()).action,'hold');assert.equal(w.hostStreaks.size,0);
});
test('an inconclusive final preflight retries instead of cancelling',async()=>{
  let now=stamp,n=0;const c=config(),calls=[],j={records:[],append:r=>j.records.push(r)};
  const collector=async()=>{const s=refresh(snapshot(),now);if(++n===4)s.hosts[0].diagnostics.value=null;return s;};
  const w=new Watchdog(c,j,async args=>{calls.push(args);return {ok:true};},collector,()=>now);
  await w.tick();now+=60000;await w.tick();now+=60000;
  const retry=await w.tick();assert.equal(retry.action,'hold');assert.match(retry.reason,/retrying/);assert.equal(calls.length,0);
  now+=35000;assert.equal((await w.tick()).action,'warm_restart');assert.equal(calls.length,1);
});
function nativeConfig(){const c=config();c.hosts=[{device_id:'qc00',controller_id:'qc00-bmc',tracey_agent:'tracey-qc00',address:'192.168.1.60',port:22,controller_endpoint:'192.168.1.50',controller_mac:'70:e2:84:1b:2f:e2',dependencies:[{device_id:'swrack',address:'192.168.1.18',port:80}]}];return c;}
function nativeSnapshot(){const s=snapshot();s.inventory.value.devices=[{id:'qc00',addresses:['192.168.1.60'],controller_id:'qc00-bmc',services:['Slurm node','aarnn-node'],affected_services:['Slurm node','aarnn-node'],depends_on:['swrack']},{id:'swrack',addresses:['192.168.1.18'],services:['switch'],depends_on:[]}];s.inventory.value.controllers=[{id:'qc00-bmc',protocol:'ipmi',endpoint:'192.168.1.50',mac_address:'70:e2:84:1b:2f:e2',manages:['qc00'],power_actions_enabled:true}];
  s.hosts=[{id:'qc00',agent:{value:{agent_id:'tracey-qc00',status:'offline',stale:true,status_reachable:false,last_seen_epoch_ms:stamp-600000,last_query_epoch_ms:stamp-2000},observed_at_unix_ms:stamp,stale_after_seconds:90},network:evidence('unreachable'),diagnostics:observed({observed_at_unix_ms:stamp,chassis_status:'System Power : on\nMain Power Fault : false'}),dependencies:[{id:'swrack',...evidence('healthy')}]}];return s;}
test('native hosts are recovered on Tracey and TCP evidence; a live agent or stale fleet view never authorizes',()=>{
  const c=validateConfig(nativeConfig());
  const d=assess(c,nativeSnapshot(),stamp);assert.equal(d.action,'warm_restart');assert.equal(d.key,'host/qc00');
  const r=requestFor(d,'recovery-native',stamp);assert.match(r.preflight.host_recovery.target.reference,/Tracey agent tracey-qc00 offline/);assert.match(r.reason,/Tracey/);
  for(const [mutate,state] of [[s=>{s.hosts[0].agent.value.status='healthy';s.hosts[0].agent.value.stale=false;},'healthy'],[s=>s.hosts[0].network.state='reachable','healthy'],[s=>s.hosts[0].agent.observed_at_unix_ms=stamp-60001,'unknown'],[s=>s.hosts[0].agent.value=null,'unknown'],[s=>s.hosts[0].agent.value.last_seen_epoch_ms=stamp-60000,'unknown'],[s=>s.hosts[0].agent.value.last_seen_epoch_ms=0,'unknown'],[s=>s.hosts[0].agent.value.last_query_epoch_ms=stamp-180000,'unknown'],[s=>s.hosts[0].agent.value.status_reachable=true,'unknown'],[s=>s.hosts[0].dependencies[0].state='unreachable','unknown'],[s=>s.hosts[0].diagnostics.value=null,'unknown']]){
    const s=nativeSnapshot();mutate(s);const a=assess(c,s,stamp);assert.equal(a.action,'hold');assert.equal(a.states.qc00.state,state,a.states.qc00.reason);
  }
});
test('two hosts down at once both accumulate their own streaks',async()=>{
  let now=stamp;const c=config(),n=nativeConfig();c.hosts.push(n.hosts[0]);const calls=[],j={records:[],append:r=>j.records.push(r)};
  const collector=async()=>{const s=snapshot(),x=nativeSnapshot();s.inventory.value.devices.push(...x.inventory.value.devices);s.inventory.value.controllers.push(...x.inventory.value.controllers);s.hosts.push(...x.hosts);x.hosts[0].agent.value.last_seen_epoch_ms=stamp-600000;return refresh(s,now);};
  const w=new Watchdog(c,j,async args=>{calls.push(args);return {ok:true};},collector,()=>now);
  await w.tick();now+=60000;await w.tick();assert.equal(w.hostStreaks.get('host/qc01').samples,2);assert.equal(w.hostStreaks.get('host/qc00').samples,2);
});
test('collection shares one Tracey read and skips BMC diagnostics for hosts that answer TCP',async()=>{
  const c=config(),n=nativeConfig();c.hosts.push(n.hosts[0],{...n.hosts[0],device_id:'qc02',controller_id:'qc02-bmc',tracey_agent:'tracey-qc02',address:'192.168.1.62'});
  const calls=[];const api=async args=>{calls.push(args.slice(0,2).join(' '));if(args[0]==='tracey')return {stale_after_seconds:90,agents:[{agent_id:'tracey-qc00',status:'offline'},{agent_id:'tracey-qc02',status:'healthy'}]};return {};};
  const probe=async(address)=>({state:address==='192.168.1.60'?'unreachable':'healthy',observed_at_unix_ms:Date.now(),reference:address});
  const s=await collect(validateConfig(c),api,probe);
  assert.equal(calls.filter(x=>x==='tracey agents').length,1);
  assert.deepEqual(calls.filter(x=>x==='device diagnostics').length,1);
  assert.equal(s.hosts.find(h=>h.id==='qc02').agent.value.status,'healthy');assert.equal(s.hosts.find(h=>h.id==='qc02').diagnostics.skipped,'host answers TCP');
  assert.equal(s.hosts.find(h=>h.id==='qc01').node.value!==undefined,true);
  assert.equal(traceyAgent({value:{agents:[]},observed_at_unix_ms:1},'tracey-x').value,null);
});
test('commissioning builds Kubernetes and native hosts from the verified inventory only',()=>{
  const inv=nativeSnapshot().inventory.value;
  assert.deepEqual(recoveryHost(inv,'qc00',false),{device_id:'qc00',controller_id:'qc00-bmc',tracey_agent:'tracey-qc00',address:'192.168.1.60',port:22,controller_endpoint:'192.168.1.50',controller_mac:'70:e2:84:1b:2f:e2',dependencies:[{device_id:'swrack',address:'192.168.1.18',port:80}]});
  assert.equal(recoveryHost(inv,'qc00',true).node,'qc00');
  inv.devices[0].depends_on=[];assert.throws(()=>recoveryHost(inv,'qc00',false),/dependencies/);
  inv.devices[0].depends_on=['swrack'];inv.controllers[0].power_actions_enabled=undefined;assert.throws(()=>recoveryHost(inv,'qc00',false),/IPMI/);
  assert.throws(()=>validateConfig({...nativeConfig(),hosts:[{...nativeConfig().hosts[0],node:'qc00'}]}),/Exactly one/);
  assert.throws(()=>validateConfig({...nativeConfig(),hosts:[{...nativeConfig().hosts[0],tracey_agent:undefined}]}),/Exactly one/);
  assert.throws(()=>validateConfig({...config(),evidence_gap_seconds:30}),/evidence_gap/);
});
test('disabled policy and incomplete config never open mutation authority',()=>{
  assert.throws(()=>validateConfig({...config(),outage_seconds:0}));
  assert.throws(()=>validateConfig({...config(),hosts:[{...config().hosts[0],dependencies:[]}]}));
  assert.throws(()=>unwrap('{"success":true,"data":{"success":false,"data":{}}}'));
});
test('qualified warm restart submits once; lost reply remains fenced after restart',async()=>{
  let now=stamp; const c=config(); const calls=[]; const j={records:[],append:r=>j.records.push(r)};
  const collectFresh=async()=>{const s=snapshot();const update=v=>{if(v&&typeof v==='object'){for(const k of Object.keys(v)) if(k==='observed_at_unix_ms'||k==='generated_at_unix_ms') v[k]=now; else update(v[k]);}};update(s);return s;};
  const api=async args=>{calls.push(args);throw Error('lost reply');};
  const w=new Watchdog(c,j,api,collectFresh,()=>now);
  assert.equal((await w.tick()).action,'observe');now+=60000;
  assert.equal((await w.tick()).action,'observe');now+=60000;
  assert.equal((await w.tick()).action,'warm_restart');assert.equal(calls.length,1);
  const restarted=new Watchdog(c,j,api,collectFresh,()=>now);now+=30000;
  assert.equal((await restarted.tick()).action,'reconcile');assert.equal(calls.length,1);
  now+=700000;await restarted.tick();assert.equal(j.records.at(-1).phase,'failed');
  for(let i=0;i<4;i++){now+=60000;await restarted.tick();}assert.equal(calls.length,1);
});
test('host returning at final preflight cancels restart',async()=>{
  let now=stamp;const c=config(),j={records:[],append:r=>j.records.push(r)};let collections=0,mutations=0;
  const collector=async()=>{const s=snapshot();const refresh=v=>{if(v&&typeof v==='object')for(const k of Object.keys(v))if(k==='observed_at_unix_ms'||k==='generated_at_unix_ms')v[k]=now;else refresh(v[k]);};refresh(s);if(++collections===4){s.hosts[0].node.value.ready=true;s.hosts[0].node.value.lease.healthy=true;}return s;};
  const w=new Watchdog(c,j,async()=>mutations++,collector,()=>now);
  await w.tick();now+=60000;await w.tick();now+=60000;
  assert.equal((await w.tick()).action,'hold');assert.equal(mutations,0);assert.equal(j.records.length,0);
});

test('host recovery survives Pod eviction, a healthy Conductor, and application-observation failure',()=>{
  for(const mutate of [s=>{s.conductor.value.pods=[];s.conductor_recovery.value.hosts=[];},s=>{s.conductor.value.ready_replicas=1;},s=>{s.conductor.value=null;s.conductor_recovery.value=null;}]){
    const s=snapshot();mutate(s);assert.equal(assess(config(),s,stamp).action,'warm_restart');
  }
});
test('absent, malformed, future, or too-recent direct Lease never authorizes a reset',()=>{
  for(const mutate of [s=>delete s.hosts[0].node.value.lease,s=>s.hosts[0].node.value.lease.renew_time=new Date(stamp+1).toISOString(),s=>s.hosts[0].node.value.lease.renew_time=new Date(stamp-30000).toISOString(),s=>s.hosts[0].node.value.lease.duration_seconds=0]){
    const s=snapshot();mutate(s);assert.equal(assess(config(),s,stamp).action,'hold');
  }
});
test('host recovery reconciles with direct Lease and TCP even while unrelated applications remain broken',async()=>{
  let now=stamp;const c=config(),j={records:[{phase:'intent',request_id:'warm-one',action:'warm_restart',key:'host/qc01',observed_at_unix_ms:stamp-60000}],append:r=>j.records.push(r)};
  const collector=async()=>{const s=snapshot();s.conductor.value=null;s.conductor_recovery.value=null;s.hosts[0].node.value.ready=true;s.hosts[0].node.value.lease.healthy=true;s.hosts[0].network.state='healthy';return s;};
  const w=new Watchdog(c,j,async()=>assert.fail('must never resubmit'),collector,()=>now);
  for(let i=0;i<3;i++)await w.tick();assert.equal(j.records.at(-1).phase,'recovered');
});
test('a timed-out action stays fenced but sustained later recovery automatically reconciles it',async()=>{
 const c=config(),j={records:[{phase:'intent',request_id:'slow',action:'warm_restart',key:'host/qc01',observed_at_unix_ms:stamp-900000},{phase:'failed',request_id:'slow',observed_at_unix_ms:stamp-1000}],append:r=>j.records.push(r)};
 const collector=async()=>{const s=snapshot();s.hosts[0].node.value.ready=true;s.hosts[0].node.value.lease.healthy=true;s.hosts[0].network.state='healthy';return s;};
 const w=new Watchdog(c,j,async()=>assert.fail('ambiguous actions must never be retried'),collector,()=>stamp);
 for(let i=0;i<3;i++)assert.equal((await w.tick()).action,'reconcile');
 assert.equal(j.records.at(-1).phase,'recovered');
});

test('a dead host on the local segment counts as unreachable, not unknown', () => {
  // Once ARP for a dead host fails, connects return EHOSTUNREACH at once
  // instead of timing out; treating that as unknown stalled qc01's streak.
  assert.equal(tcpErrorState('EHOSTUNREACH'), 'unreachable');
  assert.equal(tcpErrorState('EHOSTDOWN'), 'unreachable');
  assert.equal(tcpErrorState('ETIMEDOUT'), 'unreachable');
  assert.equal(tcpErrorState('ECONNREFUSED'), 'reachable');
  assert.equal(tcpErrorState('ENETUNREACH'), 'unknown');
  assert.equal(tcpErrorState('ECONNRESET'), 'unknown');
  assert.equal(tcpErrorState(undefined), 'unknown');
});
test('a failed fleet read names its cause instead of a bare "unavailable" (the 8 Dec qc00 outage)',async()=>{
  // The 3 MB fleet overflowed the CLI's 1 MiB buffer; the hold reason hid why.
  const c=validateConfig(nativeConfig());
  const api=async args=>{if(args[0]==='tracey'){const e=Error('stdout maxBuffer length exceeded');e.code='ERR_CHILD_PROCESS_STDIO_MAXBUFFER';throw e;}return {};};
  const probe=async()=>({state:'unreachable',observed_at_unix_ms:Date.now(),reference:'192.168.1.60:22 unreachable'});
  const s=await collect(c,api,probe);
  const agent=s.hosts.find(h=>h.id==='qc00').agent;
  assert.equal(agent.value,null);assert.match(agent.error,/fleet read failed: ERR_CHILD_PROCESS_STDIO_MAXBUFFER/);
  const x=nativeSnapshot();x.hosts[0].agent=agent;const now=Date.now();
  const a=assess(c,refresh(x,now),now);
  assert.equal(a.action,'hold');assert.match(a.states.qc00.reason,/observation unavailable \(fleet read failed: ERR_CHILD_PROCESS_STDIO_MAXBUFFER\)/);
  assert.match(traceyAgent({value:{agents:[]},observed_at_unix_ms:1},'tracey-x').error,/tracey-x absent from the fleet/);
  assert.equal(traceyAgent({value:{agents:[{agent_id:'a'}]},observed_at_unix_ms:1},'a').error,undefined);
});
test('a dead agent polled at Continuum\'s maximum backoff is still current evidence',()=>{
  // Continuum backs off polling an unreachable agent to status_max_backoff_ms
  // (120 s by default), so a fixed 120 s bound flapped to unknown.
  const c=validateConfig(nativeConfig());
  const at=(age,backoff)=>{const s=nativeSnapshot();s.hosts[0].agent.value.last_query_epoch_ms=stamp-age;if(backoff!==undefined)s.hosts[0].agent.status_max_backoff_ms=backoff;return assess(c,s,stamp);};
  assert.equal(at(140000,120000).action,'warm_restart');
  assert.equal(at(160000,120000).states.qc00.state,'unknown');
  assert.equal(at(140000).states.qc00.state,'unknown');
  assert.equal(at(140000,3600000).states.qc00.state,'unknown');
  assert.equal(traceyAgent({value:{agents:[{agent_id:'a'}],status_max_backoff_ms:120000},observed_at_unix_ms:1},'a').status_max_backoff_ms,120000);
  assert.equal(traceyAgent({value:{agents:[{agent_id:'a'}],discovery:{status_max_backoff_ms:90000}},observed_at_unix_ms:1},'a').status_max_backoff_ms,90000);
});
test('the Tracey fleet is read as a liveness-only view over the local API, with no output bound',async()=>{
  const http=await import('node:http');
  const seen=[];const padding='x'.repeat(2*1024*1024);
  const server=http.createServer((req,res)=>{seen.push({url:req.url,auth:req.headers.authorization});res.setHeader('content-type','application/json');res.end(JSON.stringify({success:true,data:{success:true,data:{liveness_only:true,stale_after_seconds:90,status_max_backoff_ms:120000,agents:[{agent_id:'tracey-qc00',status:'offline'}],padding}}}));});
  await new Promise(r=>server.listen(0,'127.0.0.1',r));
  const home=fs.mkdtempSync(path.join(os.tmpdir(),'watchdog-home-'));fs.mkdirSync(path.join(home,'.nmc'),{mode:0o700});
  fs.writeFileSync(path.join(home,'.nmc','config.json'),JSON.stringify({default_connection:'local',connections:[{name:'local',endpoint:`http://127.0.0.1:${server.address().port}`,token:'t0k'}]}),{mode:0o600});
  const previous=process.env.HOME;process.env.HOME=home;
  try{const fleet=await nmc(['tracey','agents']);assert.equal(fleet.agents[0].agent_id,'tracey-qc00');assert.equal(fleet.status_max_backoff_ms,120000);}
  finally{process.env.HOME=previous;server.close();fs.rmSync(home,{recursive:true,force:true});}
  assert.equal(seen.length,1);assert.equal(seen[0].url,'/tracey/agents?liveness_only=true');assert.equal(seen[0].auth,'Bearer t0k');
});

// Planned host maintenance (docs/HOST_MAINTENANCE.md). NMC drains a host,
// reboots or upgrades it, and holds it until it rejoins; the watchdog must
// never read that as an outage and power-cycle it over IPMI.
const underMaintenance=s=>{s.maintenance.value.hosts=[{host_id:'qc01',state:'maintenance',under_maintenance:true,maintenance_id:'hm-qc01-1-abcd'}];s.maintenance.value.under_maintenance=['qc01'];return s;};
test('a host under planned maintenance is never eligible, however down it looks',()=>{
  const a=assess(config(),underMaintenance(snapshot()),stamp);
  assert.equal(a.action,'hold');assert.equal(a.states.qc01.state,'maintenance');assert.match(a.states.qc01.reason,/hm-qc01-1-abcd/);
  // The top-level list alone is enough, and a failed operation still holds.
  const s=snapshot();s.maintenance.value.under_maintenance=['qc01'];assert.equal(assess(config(),s,stamp).states.qc01.state,'maintenance');
  const f=snapshot();f.maintenance.value.hosts[0]={host_id:'qc01',state:'failed',under_maintenance:true};assert.equal(assess(config(),f,stamp).states.qc01.state,'maintenance');
});
test('a missing, stale or unavailable maintenance view holds instead of acting',()=>{
  for(const mutate of [s=>{s.maintenance.value=null;s.maintenance.error='HTTP 404';},s=>s.maintenance.observed_at_unix_ms=stamp-60001,s=>s.maintenance.value={},s=>s.maintenance.value.state_available=false,s=>delete s.maintenance]){
    const s=snapshot();mutate(s);const a=assess(config(),s,stamp);assert.equal(a.action,'hold');assert.equal(a.states.qc01.state,'unknown',a.states.qc01.reason);
  }
  const s=snapshot();s.maintenance.value=null;s.maintenance.error='HTTP 404';assert.match(maintenanceEvidence(s,{device_id:'qc01'},stamp).reason,/HTTP 404/);
  assert.equal(maintenanceEvidence(snapshot(),{device_id:'qc01'},stamp),null);
  // A controller that also powers a host under maintenance holds its other devices too.
  const sib=snapshot();sib.maintenance.value.hosts.push({host_id:'qc09',state:'draining',under_maintenance:true});sib.maintenance.value.under_maintenance=['qc09'];
  const inv={controllers:[{id:'bmc-shared',manages:['qc01','qc09']}]};
  assert.equal(maintenanceEvidence(sib,{device_id:'qc01',controller_id:'bmc-shared'},stamp,inv).state,'maintenance');
  assert.equal(maintenanceEvidence(sib,{device_id:'qc01',controller_id:'bmc-own'},stamp,{controllers:[{id:'bmc-own',manages:['qc01']}]}),null);
});
test('maintenance ends an outage streak and no power action is sent while it lasts',async()=>{
  let now=stamp,held=false;const c=config(),calls=[],j={records:[],append:r=>j.records.push(r)};
  const collector=async()=>{const s=refresh(snapshot(),now);return held?underMaintenance(s):s;};
  const w=new Watchdog(c,j,async args=>{calls.push(args);return {ok:true};},collector,()=>now);
  await w.tick();now+=60000;await w.tick();assert.equal(w.hostStreaks.get('host/qc01').samples,2);
  held=true;now+=60000;
  for(let i=0;i<20;i++){const r=await w.tick();assert.equal(r.action,'hold');now+=60000;}
  assert.equal(calls.length,0);assert.equal(j.records.length,0);assert.equal(w.hostStreaks.size,0);
  // Released (completed or aborted): an outage after that is recovered as before.
  held=false;let result;for(let i=0;i<6&&!calls.length;i++){result=await w.tick();now+=60000;}
  assert.equal(result.action,'warm_restart');assert.equal(calls.length,1);
});
test('maintenance starting between the decision and the final preflight cancels the restart',async()=>{
  let now=stamp,n=0;const c=config(),calls=[],j={records:[],append:r=>j.records.push(r)};
  const collector=async()=>{const s=refresh(snapshot(),now);return ++n>=4?underMaintenance(s):s;};
  const w=new Watchdog(c,j,async args=>{calls.push(args);return {ok:true};},collector,()=>now);
  await w.tick();now+=60000;await w.tick();now+=60000;
  const r=await w.tick();assert.equal(r.action,'hold');assert.equal(calls.length,0);assert.equal(j.records.length,0);
});
test('the maintenance view is read from the local API',async()=>{
  const http=await import('node:http');
  const seen=[];
  const server=http.createServer((req,res)=>{seen.push(req.url);res.setHeader('content-type','application/json');res.end(JSON.stringify({success:true,message:'ok',data:{enabled:true,state_available:true,hosts:[{host_id:'qc01',state:'draining',under_maintenance:true}],under_maintenance:['qc01']}}));});
  await new Promise(r=>server.listen(0,'127.0.0.1',r));
  const home=fs.mkdtempSync(path.join(os.tmpdir(),'watchdog-home-'));fs.mkdirSync(path.join(home,'.nmc'),{mode:0o700});
  fs.writeFileSync(path.join(home,'.nmc','config.json'),JSON.stringify({default_connection:'local',connections:[{name:'local',endpoint:`http://127.0.0.1:${server.address().port}`,token:'t0k'}]}),{mode:0o600});
  const previous=process.env.HOME;process.env.HOME=home;
  try{const view=await nmc(['host','maintenance','list']);assert.deepEqual(view.under_maintenance,['qc01']);}
  finally{process.env.HOME=previous;server.close();fs.rmSync(home,{recursive:true,force:true});}
  assert.equal(seen.length,1);assert.equal(seen[0],'/hosts/maintenance?liveness_only=true');
});

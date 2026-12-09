import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import {gunzipSync} from 'node:zlib';
import {maintain,parseInfo,archivedRecordIds,MAX_UNREADABLE_RECORDS} from '../../scripts/bmc-log-guard.mjs';
const b={id:'qc01-bmc',protocol:'ipmi',endpoint:'192.168.1.51',mac_address:'70:e2:84:1b:a3:dc',manages:['qc01'],username_env:'BMC_USER',password_env:'BMC_PASS'};
const inventory=()=>({stale:false,generated_at_unix_ms:Date.now(),revision:'verified',controllers:[b]});
function fixture(fn){return async()=>{const dir=fs.mkdtempSync(path.join(os.tmpdir(),'sel-guard-'));try{await fn({state_directory:dir,threshold_percent:80,archive_keep:3});}finally{fs.rmSync(dir,{recursive:true,force:true});}};}
test('capacity evidence must be complete and bounded',()=>{assert.throws(()=>parseInfo('garbage'));assert.throws(()=>parseInfo('Entries: 5\nPercent Used: 101%'));assert.deepEqual(parseInfo('Entries: 3\nPercent Used: 100%'),{entries:3,percent:100});});
test('full log is durably archived before a reservation-fenced clear',fixture(async c=>{
 let cleared=false;const calls=[];
 const run=async(exe,args,opts)=>{calls.push(args);assert.equal(exe,'/usr/bin/ipmitool');assert.equal(opts.env.IPMI_PASSWORD,'test-secret');assert(!args.includes('test-secret'));const cmd=args.slice(12);if(args.includes('writeraw')){fs.writeFileSync(args.at(-1),Buffer.alloc(48,7));return {stdout:''};}if(args.includes('0x42'))return {stdout:'2a 01\n'};if(args.includes('0x47')){assert(args.includes('0x2a')&&args.includes('0x01'));assert(fs.readdirSync(c.state_directory).some(f=>f.endsWith('.sel.gz')));cleared=true;return {stdout:'00'};}return {stdout:`Entries: ${cleared?0:3}\nPercent Used: ${cleared?0:100}%`};};
 const result=await maintain(c,b,inventory(),run,{BMC_USER:'admin',BMC_PASS:'test-secret'});assert.equal(result.action,'archived_and_cleared');assert.equal(gunzipSync(fs.readFileSync(result.archive)).length,48);assert(cleared);
}));
test('partial archive and changing SEL never clear hardware history',fixture(async c=>{
 let clears=0;let short=true;let info=0;
 const run=async(exe,args)=>{if(args.includes('writeraw')){fs.writeFileSync(args.at(-1),Buffer.alloc(short?16:48));return {stdout:''};}if(args.includes('0x42'))return {stdout:'01 00'};if(args.includes('0x47')){clears++;return {stdout:'00'};}return {stdout:`Entries: ${++info>1?4:3}\nPercent Used: 100%`};};
 await assert.rejects(maintain(c,b,inventory(),run,{BMC_USER:'admin',BMC_PASS:'secret'}),/Incomplete/);short=false;info=0;await assert.rejects(maintain(c,b,inventory(),run,{BMC_USER:'admin',BMC_PASS:'secret'}),/changed/);assert.equal(clears,0);
}));
test('stale inventory or changed controller identity blocks before IPMI',fixture(async c=>{
 let calls=0;const run=async()=>{calls++;throw Error('must not execute');};const env={BMC_USER:'admin',BMC_PASS:'secret'};
 await assert.rejects(maintain(c,b,{...inventory(),stale:true},run,env));await assert.rejects(maintain(c,{...b,endpoint:'192.168.1.52'},inventory(),run,env));assert.equal(calls,0);
}));
// A BMC that counts record IDs its chain skips (qc00: 3639 counted, 0x0af1-0x0b04 absent).
function phantomBmc(c,{ids,entries,absent=()=>true,linkNext=(id,next)=>next,lastNext=0xffff}){
 const state={clears:0,cleared:false,queried:[]};
 const hex=n=>[n&0xff,n>>8].map(x=>x.toString(16).padStart(2,'0'));
 const record=(id,next)=>[...hex(next),...hex(id),...Array(14).fill('00')].join(' ');
 const run=async(exe,args)=>{
  if(args.includes('writeraw')){const buf=Buffer.alloc(ids.length*16);ids.forEach((id,i)=>buf.writeUInt16LE(id,i*16));fs.writeFileSync(args.at(-1),buf);return {stdout:''};}
  if(args.includes('0x42'))return {stdout:'2a 01\n'};
  if(args.includes('0x47')){state.clears++;state.cleared=true;return {stdout:'00'};}
  if(args.includes('0x43')){const i=args.indexOf('0x43');const id=parseInt(args[i+3],16)|parseInt(args[i+4],16)<<8;state.queried.push(id);
   const at=id===0?0:id===0xffff?ids.length-1:ids.indexOf(id);
   if(at<0){if(absent(id)){const e=Error('Command failed');e.stderr='Unable to send RAW command (channel=0x0 netfn=0xa lun=0x0 cmd=0x43 rsp=0xcb): Requested sensor, data, or record not found';throw e;}return {stdout:record(id,id+1)};}
   const next=at===ids.length-1?lastNext:linkNext(ids[at],ids[at+1]);return {stdout:record(ids[at],next)};}
  return {stdout:`Entries: ${state.cleared?0:entries}\nPercent Used: ${state.cleared?0:100}%`};};
 return {run,state};
}
const seq=(a,b)=>Array.from({length:b-a+1},(_,i)=>a+i);
const env={BMC_USER:'admin',BMC_PASS:'secret'};
test('IDs the BMC counts but proves absent do not block the archive',fixture(async c=>{
 const ids=[...seq(1,0xaf0),...seq(0xb05,0xe37)];
 const {run,state}=phantomBmc(c,{ids,entries:3639});
 const result=await maintain(c,b,inventory(),run,env);
 assert.equal(result.action,'archived_and_cleared');assert.deepEqual(result.unreadable_record_ids,seq(0xaf1,0xb04));
 assert.equal(gunzipSync(fs.readFileSync(result.archive)).length,3619*16);assert.equal(state.clears,1);
 const intent=JSON.parse(fs.readFileSync(result.archive.replace(/\.sel\.gz$/,'.json'),'utf8'));assert.deepEqual(intent.unreadable_record_ids,seq(0xaf1,0xb04));
}));
test('missing records the BMC cannot prove absent still block the clear',fixture(async c=>{
 const ids=[...seq(1,10),...seq(13,20)];
 for(const bmc of [
  {ids,entries:20,absent:id=>id!==12},                  // a skipped ID is still readable
  {ids,entries:20,linkNext:(id,next)=>id===10?11:next},  // the BMC chain does not skip the gap
  {ids,entries:21},                                      // more missing than the gap explains
  {ids,entries:20,lastNext:21},                          // the archive stops before the last record
  {ids:[...seq(1,10),...seq(10+MAX_UNREADABLE_RECORDS+2,10+MAX_UNREADABLE_RECORDS+9)],entries:18+MAX_UNREADABLE_RECORDS+1},
 ]){const {run,state}=phantomBmc(c,bmc);await assert.rejects(maintain(c,b,inventory(),run,env),/Incomplete/);assert.equal(state.clears,0);}
 assert.throws(()=>archivedRecordIds(Buffer.alloc(20)),/Incomplete/);
}));

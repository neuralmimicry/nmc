#!/usr/bin/env node
// Preserve the complete IPMI SEL before a reservation-fenced clear. This has
// no chassis/power commands and never clears Continuum's recovery audit.
import fs from 'node:fs';
import path from 'node:path';
import {execFile} from 'node:child_process';
import {promisify} from 'node:util';
import {gzipSync} from 'node:zlib';
import {randomUUID} from 'node:crypto';
import {pathToFileURL} from 'node:url';
import {nmc} from './availability-watchdog.mjs';
const execute = promisify(execFile);
export function parseInfo(text) {
  const entries = Number(text.match(/^Entries\s*:\s*(\d+)\s*$/m)?.[1]);
  const percent = Number(text.match(/^Percent Used\s*:\s*(\d+)%/m)?.[1]);
  if (!Number.isSafeInteger(entries) || entries < 0 || entries > 65535 || !Number.isInteger(percent) || percent < 0 || percent > 100) throw Error('Malformed SEL capacity evidence');
  return {entries, percent};
}
// Some BMCs count record IDs in `sel info` that their own record chain skips
// and that Get SEL Entry reports as absent (completion code 0xCB): qc00's
// Centriq BMC counts 3639 entries but links 0x0af0 straight to 0x0b05. Such
// an archive is complete only if the BMC itself proves every missing ID
// absent; anything else stays an incomplete archive and blocks the clear.
export const MAX_UNREADABLE_RECORDS = 64;
const SEL_RECORD_BYTES = 16;
export function archivedRecordIds(bytes) {
  if (bytes.length === 0 || bytes.length % SEL_RECORD_BYTES) throw Error('Incomplete SEL archive; clear refused');
  const ids = [];
  for (let offset = 0; offset < bytes.length; offset += SEL_RECORD_BYTES) ids.push(bytes.readUInt16LE(offset));
  return ids;
}
async function getSelEntry(ipmi, id) {
  try {
    const bytes = (await ipmi(['raw','0x0a','0x43','0x00','0x00','0x'+(id & 0xff).toString(16).padStart(2,'0'),'0x'+(id >> 8).toString(16).padStart(2,'0'),'0x00','0xff'])).trim().split(/\s+/);
    if (bytes.length !== 2 + SEL_RECORD_BYTES || !bytes.every(x=>/^[0-9a-fA-F]{2}$/.test(x))) throw Error('Malformed SEL entry evidence');
    const n = bytes.map(x=>parseInt(x,16));
    return {next: n[0] | n[1] << 8, id: n[2] | n[3] << 8};
  } catch (error) {
    if (/\brsp=0xcb\b/i.test(String(error?.stderr ?? ''))) return null;
    throw error;
  }
}
export async function proveArchive(ipmi, bytes, entries) {
  const ids = archivedRecordIds(bytes);
  if (ids.length === entries) return [];
  const missing = entries - ids.length;
  if (missing < 0 || missing > MAX_UNREADABLE_RECORDS || new Set(ids).size !== ids.length || ids.some(id => id === 0 || id === 0xffff)) throw Error('Incomplete SEL archive; clear refused');
  const first = await getSelEntry(ipmi, 0x0000), last = await getSelEntry(ipmi, 0xffff);
  if (first?.id !== ids[0] || last?.id !== ids.at(-1) || last.next !== 0xffff) throw Error('Incomplete SEL archive; clear refused');
  const unreadable = [];
  for (let i = 0; i + 1 < ids.length; i++) {
    if (ids[i + 1] === ids[i] + 1) continue;
    if (ids[i + 1] < ids[i] || ids[i + 1] - ids[i] - 1 + unreadable.length > missing) throw Error('Incomplete SEL archive; clear refused');
    // The BMC must link the two archived records directly and report every
    // ID between them as absent.
    if ((await getSelEntry(ipmi, ids[i]))?.next !== ids[i + 1]) throw Error('Incomplete SEL archive; clear refused');
    for (let id = ids[i] + 1; id < ids[i + 1]; id++) {
      if (await getSelEntry(ipmi, id) !== null) throw Error('Incomplete SEL archive; clear refused');
      unreadable.push(id);
    }
  }
  if (unreadable.length !== missing) throw Error('Incomplete SEL archive; clear refused');
  return unreadable;
}
function persist(file, bytes) {
  const fd = fs.openSync(file, fs.constants.O_WRONLY | fs.constants.O_CREAT | fs.constants.O_EXCL | fs.constants.O_NOFOLLOW, 0o600);
  try { fs.writeFileSync(fd, bytes); fs.fsyncSync(fd); } finally { fs.closeSync(fd); }
  const directory = fs.openSync(path.dirname(file), 'r'); try { fs.fsyncSync(directory); } finally { fs.closeSync(directory); }
}
export async function maintain(config, pinned, inventory, run = execute, env = process.env) {
  const now = Date.now();
  if (inventory.stale !== false || !Number.isSafeInteger(inventory.generated_at_unix_ms) || now < inventory.generated_at_unix_ms || now - inventory.generated_at_unix_ms > 86400000) throw Error('Fresh inventory required for SEL maintenance');
  const b = inventory.controllers?.find(b => b.id === pinned.id);
  if (!b || b.protocol !== 'ipmi' || b.endpoint !== pinned.endpoint || b.mac_address !== pinned.mac_address || JSON.stringify(b.manages) !== JSON.stringify(pinned.manages)) throw Error('Pinned controller identity changed');
  if (!/^[a-zA-Z0-9][a-zA-Z0-9_.-]{0,126}$/.test(b.id) || !/^192\.168\.1\.\d{1,3}$/.test(b.endpoint)) throw Error('Invalid controller identity');
  // The public inventory projection intentionally omits credential references.
  // Use only the protected policy's references commissioned from private state.
  const usernameRef=pinned.username_env, passwordRef=pinned.password_env;
  if (![usernameRef,passwordRef].every(s=>typeof s==='string' && /^[A-Za-z_][A-Za-z0-9_]{0,127}$/.test(s)) || !env[usernameRef] || !env[passwordRef]) throw Error('Controller credentials unavailable');
  if (!path.isAbsolute(config.state_directory) || !Number.isInteger(config.threshold_percent) || config.threshold_percent < 50 || config.threshold_percent > 90 || !Number.isInteger(config.archive_keep) || config.archive_keep < 2 || config.archive_keep > 16) throw Error('Bounded archive policy required');
  fs.mkdirSync(config.state_directory, {recursive:true, mode:0o700});
  const dir = fs.lstatSync(config.state_directory);
  if (!dir.isDirectory() || dir.isSymbolicLink() || dir.uid !== process.getuid() || (dir.mode & 0o077)) throw Error('Private local SEL archive required');
  const ipmi = async args => (await run('/usr/bin/ipmitool', ['-I','lanplus','-H',b.endpoint,'-U',env[usernameRef],'-E','-N','2','-R','1',...args], {timeout:180000, maxBuffer:1024*1024, env:{PATH:'/usr/bin:/bin',LANG:'C',IPMI_PASSWORD:env[passwordRef]}})).stdout;
  const beforeText = await ipmi(['sel','info']);
  const before = parseInfo(beforeText);
  if (before.percent < config.threshold_percent) return {controller_id:b.id, action:'observe', ...before};
  const free = fs.statfsSync(config.state_directory);
  if (free.bavail * free.bsize < 128*1024*1024) throw Error('Insufficient space to preserve SEL; clear refused');
  const reservation = (await ipmi(['raw','0x0a','0x42'])).trim().split(/\s+/);
  if (reservation.length !== 2 || !reservation.every(x=>/^[0-9a-fA-F]{2}$/.test(x))) throw Error('SEL reservation unavailable; clear refused');
  const prefix = `${b.id}-${now}-${randomUUID()}`;
  const temporary = path.join(config.state_directory, prefix+'.raw');
  persist(temporary, Buffer.alloc(0));
  try {
    await ipmi(['sel','writeraw',temporary]);
    const st = fs.lstatSync(temporary);
    if (!st.isFile() || st.isSymbolicLink() || st.uid !== process.getuid() || (st.mode & 0o077) || st.size === 0) throw Error('Incomplete SEL archive; clear refused');
    const bytes = fs.readFileSync(temporary);
    const unreadable = await proveArchive(ipmi, bytes, before.entries);
    const archive = path.join(config.state_directory, prefix+'.sel.gz');
    persist(archive,gzipSync(bytes));
    // Persist intent and archive before the write. A BMC that changes its SEL
    // after reservation rejects the clear with invalid-reservation status.
    persist(path.join(config.state_directory,prefix+'.json'),JSON.stringify({controller_id:b.id,inventory_revision:inventory.revision,observed_at_unix_ms:now,before,archive:path.basename(archive),unreadable_record_ids:unreadable,phase:'archived'})+'\n');
    // Apply the bounded history policy to failed maintenance attempts too.
    // These are SEL snapshots, never the host-reset intent/cooldown audit.
    const archives=fs.readdirSync(config.state_directory).filter(f=>f.startsWith(b.id+'-') && f.endsWith('.sel.gz')).sort().reverse();
    for(const old of archives.slice(config.archive_keep)) {
      const base=old.slice(0,-'.sel.gz'.length);
      for(const suffix of ['.sel.gz','.json','.cleared.json']) {
        const file=path.join(config.state_directory,base+suffix);
        if(fs.existsSync(file))fs.unlinkSync(file);
      }
    }
    const after = parseInfo(await ipmi(['sel','info']));
    if (after.entries !== before.entries) throw Error('SEL changed during archive; clear postponed');
    await ipmi(['raw','0x0a','0x47',...reservation.map(x=>'0x'+x),'0x43','0x4c','0x52','0xaa']);
    const verified = parseInfo(await ipmi(['sel','info']));
    if (verified.percent >= config.threshold_percent) throw Error('SEL clear not yet verified; archive retained');
    persist(path.join(config.state_directory,prefix+'.cleared.json'),JSON.stringify({controller_id:b.id,observed_at_unix_ms:Date.now(),after:verified,phase:'cleared'})+'\n');
    return {controller_id:b.id,action:'archived_and_cleared',before,after:verified,archive,unreadable_record_ids:unreadable};
  } finally { fs.unlinkSync(temporary); }
}
if(process.argv[1] && import.meta.url===pathToFileURL(process.argv[1]).href){
  const config=JSON.parse(fs.readFileSync(process.argv[2],'utf8'));
  const inventory=await nmc(['device','inventory']);
  let failed=false;
  for(const b of config.controllers){try{console.log(JSON.stringify(await maintain(config,b,inventory)));}catch(error){failed=true;console.error(JSON.stringify({controller_id:b.id,action:'blocked',reason:error.message.slice(0,600)}));}}
  if(failed)process.exitCode=1;
}

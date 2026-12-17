'use strict';

const fs = require('node:fs');
const { spawnSync } = require('node:child_process');
const { performance } = require('node:perf_hooks');

function servers(parent) {
  const args = parent ? ['-P', String(parent), '-x', 'obs64'] : ['-x', 'obs64'];
  const r = spawnSync('/usr/bin/pgrep', args, { encoding: 'utf8' });
  if (r.status === 1) return [];
  if (r.status !== 0) throw Error('pgrep failed');
  return r.stdout.trim().split(/\s+/).map(Number).filter(n => Number.isInteger(n) && n > 1);
}

function running(pid) {
  const r = spawnSync('/bin/ps', ['-p', String(pid), '-o', 'state='], { encoding: 'utf8' });
  if (r.status === 1) return false;
  if (r.status !== 0) throw Error('ps failed');
  return !r.stdout.trim().startsWith('Z');
}

function present(pid) {
  if (!pid) return null;
  try {
    process.kill(pid, 0);
    return true;
  } catch (err) {
    if (err.code !== 'ESRCH') throw err;
    return false;
  }
}

function trace(file, mode, getServers = servers, isRunning = running) {
  const fd = fs.openSync(file, 'a');
  const buffer = new Int32Array(new SharedArrayBuffer(4));
  let attempt = 0, suite, pid, disconnected;
  const now = () => performance.now();
  function log(stage, extra) {
    fs.writeSync(fd, JSON.stringify({ attempt, suite, stage, time: now(), ...extra }) + '\n');
  }
  return {
    start(name) {
      suite = name;
      attempt++;
      // Do not run ps or pgrep between the disconnect and the next host in the control.
      const gapMs = disconnected === undefined ? null : now() - disconnected;
      log('host', { gapMs, previousPidPresent: present(pid) });
    },
    log,
    ready() {
      log('ready');
      const children = getServers(process.pid).filter(isRunning);
      if (children.length !== 1) throw Error('Expected one live obs64, got ' + children.length);
      pid = children[0];
      log('server', { pid });
    },
    disconnected() {
      disconnected = now();
      log('disconnected');
      if (attempt === 4 || mode === 'immediate') return;
      if (mode === 'pause') {
        Atomics.wait(buffer, 0, 0, 2000);
      } else if (mode === 'exit') {
        while (isRunning(pid)) Atomics.wait(buffer, 0, 0, 20);
      } else {
        throw Error('Unknown condition ' + mode);
      }
      log('delay-finished', { delayMs: now() - disconnected, stillRunning: mode === 'pause' && isRunning(pid) });
    },
  };
}

module.exports = { trace, servers, running };

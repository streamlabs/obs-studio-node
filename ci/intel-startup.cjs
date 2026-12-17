'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { spawn, execFile } = require('node:child_process');
const exec = require('node:util').promisify(execFile);
const { setTimeout: sleep } = require('node:timers/promises');
const { servers, running } = require('./restart-timing.cjs');

const root = path.resolve('startup-results');
const modes = ['immediate', 'pause', 'exit'];
const expected = [
  'nodeobs-simple-vod-settings',
  'nodeobs-simple-vod-settings',
  'osn-advanced-streaming-rescale-migration',
  'osn-audio',
];

function events(file) {
  return fs.readFileSync(file, 'utf8').split('\n').slice(0, -1).map(line => JSON.parse(line));
}

async function sample(pid, dir) {
  const hosts = servers(pid).filter(running);
  fs.writeFileSync(path.join(dir, 'processes.json'), JSON.stringify({ electron: pid, hosts }));
  console.log('Stall. Sampling Electron', pid, 'and obs64', hosts);
  await Promise.all([pid, ...hosts].map(async id => {
    const out = path.join(dir, (id === pid ? 'electron-' : 'obs64-') + id);
    try {
      await exec('/usr/bin/sample', [String(id), '8', '1', '-file', out + '.txt'], { timeout: 20000 });
    } catch (error) {
      fs.writeFileSync(out + '-error.txt', error.message);
    }
  }));
}

// Mocha cannot interrupt a synchronous native IPC call. Keep the timer out of Electron.
async function supervise(child, file, dir, capture = sample, limit = 60000, poll = 500) {
  const done = new Promise((resolve, reject) => {
    child.once('exit', (code, signal) => resolve({ code, signal }));
    child.once('error', reject);
  });
  let progress = performance.now(), size = 0;
  while (true) {
    const end = await Promise.race([done, sleep(poll)]);
    if (end) return end;
    const current = fs.statSync(file).size;
    if (size !== current) {
      size = current;
      progress = performance.now();
    } else if (performance.now() - progress > limit) {
      const stage = events(file).at(-1);
      console.log('Last event', stage);
      try {
        await capture(child.pid, dir);
      } finally {
        if (child.exitCode === null && child.signalCode === null) {
          // Freeze the client first. Killing obs64 by itself would unblock the exit
          // wait and let the next test launch a new server during cleanup.
          if (process.platform === 'darwin') {
            child.kill('SIGSTOP');
            for (const id of servers(child.pid).filter(running)) {
              try { process.kill(id, 'SIGKILL'); } catch (e) { if (e.code !== 'ESRCH') throw e; }
            }
          }
          child.kill('SIGKILL');
        }
      }
      return { ...await done, stalled: stage?.stage || 'before host', attempt: stage?.attempt };
    }
  }
}

function resultFor(label, mode, timeline, end) {
  const hosts = timeline.filter(e => e.stage === 'host');
  const ready = timeline.filter(e => e.stage === 'ready');
  const starts = hosts.map(e => {
    const finish = ready.find(r => r.attempt === e.attempt);
    const delay = timeline.find(r => r.stage === 'delay-finished' && r.attempt === e.attempt - 1);
    return { suite: e.suite, gapMs: e.gapMs, priorPid: e.previousPidPresent, stillRunning: delay?.stillRunning,
      startupMs: finish ? finish.time - e.time : null };
  });
  const complete = starts.length === 4 && starts.every((s, i) => s.suite === expected[i] && s.startupMs !== null)
    && timeline.filter(e => e.stage === 'disconnected').length === 4;
  return { label, mode, ...end, starts, success: !end.stalled && end.code === 0 && complete };
}

async function trial(label, mode) {
  for (let i = 0; i < 100 && servers().some(running); i++) await sleep(100);
  if (servers().some(running)) throw Error('A previous obs64 is still running. Stopping to keep sessions separate.');
  const dir = path.join(root, label);
  fs.mkdirSync(dir);
  const trace = path.join(dir, 'events.jsonl');
  fs.writeFileSync(trace, '');
  const stream = fs.openSync(path.join(dir, 'electron.log'), 'w');
  const env = { CI: 'true', STARTUP_TRACE: trace, RESTART_MODE: mode };
  for (const key of ['HOME', 'USER', 'PATH', 'LANG', 'LOGNAME', 'TMPDIR', 'SHELL', '__CF_USER_TEXT_ENCODING']) {
    if (process.env[key]) env[key] = process.env[key];
  }
  console.log('Starting', label);
  const child = spawn(require('electron'), [
    path.resolve('node_modules/electron-mocha/lib/main.js'), '-t', '80000', '--js-flags=--expose-gc',
    '-r', 'ts-node/register', '--reporter', 'tests/osn-tests/util/list-reporter.js',
    'tests/osn-tests/src/test_nodeobs_simple_vod_settings.ts',
    'tests/osn-tests/src/test_osn_advanced_streaming_rescale_migration.ts',
    'tests/osn-tests/src/test_osn_audio.ts',
  ], { env, stdio: ['ignore', stream, stream] });
  fs.closeSync(stream);
  const end = await supervise(child, trace, dir);
  const logs = 'tests/osn-tests/osnData/slobs-client/node-obs/logs';
  if (fs.existsSync(logs)) fs.cpSync(logs, path.join(dir, 'obs-logs'), { recursive: true });
  const result = resultFor(label, mode, events(trace), end);
  console.log(JSON.stringify(result));
  if (!result.success) {
    const output = fs.readFileSync(path.join(dir, 'electron.log'), 'utf8');
    console.log(output.split('\n').filter(s => /Error|FAIL|Exception|Initializing OBS/.test(s)).slice(-8).join('\n'));
  }
  return result;
}

async function main() {
  if (process.platform !== 'darwin' || process.arch !== 'x64' || process.env.GITHUB_ACTIONS !== 'true')
    throw Error('This experiment requires an isolated Intel Mac runner.');
  fs.mkdirSync(root);
  const results = [];
  for (let round = 0; round < 6; round++) {
    const order = round < 3 ? modes : [...modes].reverse();
    for (let i = 0; i < order.length; i++) {
      const mode = order[(i + round) % order.length];
      const result = await trial((round + 1) + '-' + mode, mode);
      results.push(result);
      fs.writeFileSync(path.join(root, 'results.json'), JSON.stringify(results, null, 2));
      if (!result.success) process.exitCode = 1;
      if (!result.starts.length || (results.length >= 3 && results.slice(-3).every(r => !r.success))) {
        throw Error('Stopping repeated failures. Inspect the evidence for the last session.');
      }
    }
  }
}

if (require.main === module) main().catch(error => { console.error(error); process.exitCode = 1; });
module.exports = { supervise, resultFor, events };

#!/usr/bin/env node
// Runs the staged npm packages (npm/dist, see stage.mjs) on this machine the way users do:
//   1. `telehands` started like an MCP client starts it: initialize on stdin must come back from rc-mcp as
//      serverInfo.name "telehands", and rc-mcp must exit by itself once stdin closes;
//   2. `telehands agent --help` must reach rc-agent, `telehands relay --help` rc-relay.
// With --install it first packs the package and installs the tarball into a temporary project, so the test also covers
// what npm itself does: which files end up in the package and the executable bit.
//
//   node npm/smoke-test.mjs [--install] [DIST_DIR]
import { spawn, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import readline from 'node:readline';
import { fileURLToPath } from 'node:url';

const args = process.argv.slice(2);
const install = args[0] === '--install' ? (args.shift(), true) : false;
const distDir = path.resolve(args[0] ?? path.join(path.dirname(fileURLToPath(import.meta.url)), 'dist'));
const cli = install ? installPackages() : path.join(distDir, 'telehands', 'bin', 'telehands.js');

function npm(argv, cwd) {
  // npm is npm.cmd on Windows, which only starts through a shell: quote the arguments ourselves (not the name: a quoted
  // "npm" makes npm.cmd look for its files in the current folder)
  const r = process.platform === 'win32'
    ? spawnSync(`npm ${argv.map((a) => `"${a}"`).join(' ')}`, { cwd, encoding: 'utf8', shell: true })
    : spawnSync('npm', argv, { cwd, encoding: 'utf8' });
  if (r.status !== 0) fail(`npm ${argv.join(' ')}: exit ${r.status}\n${r.stdout}${r.stderr}`);
  return r.stdout.trim();
}

function installPackages() {
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'telehands-smoke-'));
  process.on('exit', () => fs.rmSync(work, { recursive: true, force: true }));
  const pkgDir = path.join(distDir, 'telehands');
  if (!fs.existsSync(path.join(pkgDir, 'package.json'))) fail(`telehands is not staged in ${distDir}`);
  const tarball = path.join(work, npm(['pack', '--silent', '--pack-destination', work], pkgDir).split(/\r?\n/).pop());
  const app = path.join(work, 'app');
  fs.mkdirSync(app);
  fs.writeFileSync(path.join(app, 'package.json'), '{ "name": "smoke-test-app", "private": true }\n');
  npm(['install', '--no-audit', '--no-fund', '--loglevel=error', tarball], app);
  console.log(`ok  npm install ${path.basename(tarball)}`);
  return path.join(app, 'node_modules', 'telehands', 'bin', 'telehands.js');
}

function fail(message) {
  console.error(`smoke test FAILED: ${message}`);
  process.exit(1);
}

async function mcpHandshake() {
  const child = spawn(process.execPath, [cli], { stdio: ['pipe', 'pipe', 'inherit'] });
  child.on('error', (e) => fail(`cannot start ${cli}: ${e.message}`));
  const timer = setTimeout(() => { child.kill(); fail('no answer to initialize within 30 s'); }, 30000);
  child.stdin.write(JSON.stringify({
    jsonrpc: '2.0', id: 1, method: 'initialize',
    params: { protocolVersion: '2025-06-18', capabilities: {}, clientInfo: { name: 'smoke-test', version: '1' } },
  }) + '\n');
  const line = await new Promise((resolve) => readline.createInterface({ input: child.stdout }).once('line', resolve));
  clearTimeout(timer);
  let reply;
  try { reply = JSON.parse(line); } catch { fail(`answer is not JSON: ${line}`); }
  const info = reply?.result?.serverInfo;
  if (info?.name !== 'telehands') fail(`unexpected answer to initialize: ${line}`);

  const exited = new Promise((resolve) => child.on('exit', (code, signal) => resolve(signal ?? code)));
  child.stdin.end();   // the client went away
  const stop = setTimeout(() => { child.kill(); fail('rc-mcp kept running after stdin closed'); }, 20000);
  const result = await exited;
  clearTimeout(stop);
  if (result !== 0) fail(`rc-mcp ended with ${result}`);
  console.log(`ok  MCP initialize -> ${info.name} ${info.version}; exits when stdin closes`);
}

function agentHelp() {
  const r = spawnSync(process.execPath, [cli, 'agent', '--help'], { encoding: 'utf8', timeout: 30000 });
  if (r.status !== 0 || !/Usage: rc-agent/.test(r.stdout)) {
    fail(`telehands agent --help: exit ${r.status}\n${r.stdout}${r.stderr}`);
  }
  console.log('ok  telehands agent --help');
}

function relayHelp() {
  const r = spawnSync(process.execPath, [cli, 'relay', '--help'], { encoding: 'utf8', timeout: 30000 });
  if (r.status !== 0 || !/Usage: rc-relay/.test(r.stdout)) {
    fail(`telehands relay --help: exit ${r.status}\n${r.stdout}${r.stderr}`);
  }
  console.log('ok  telehands relay --help');
}

await mcpHandshake();
agentHelp();
relayHelp();

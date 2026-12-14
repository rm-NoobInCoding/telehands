#!/usr/bin/env node
// Assembles the npm package telehands, ready to publish or test, in npm/dist/telehands (or --out DIR): the commands
// telehands / rc-mcp / rc-agent / rc-relay from npm/telehands, the LICENSE, and the native programs of every platform given:
//   native/win32-x64/rc-mcp.exe, rc-agent.exe, rc-relay.exe   (with --win32-x64)
//   native/linux-x64/rc-mcp, rc-agent, rc-relay               (with --linux-x64; fully static)
// One package for all platforms: npm's spam detection refused platform package names like telehands-win32-x64.
//
//   node npm/stage.mjs <version> [--win32-x64 DIR] [--linux-x64 DIR] [--out DIR]
//
// DIR is a build output folder: bin/Release (rc-agent.exe, rc-mcp.exe, rc-relay.exe) or bin/linux-x64
// (rc-agent-linux-x64, rc-mcp, rc-relay-linux-x64).
// A release stages both platforms; CI stages only the one it built, to test it.
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const npmDir = path.dirname(fileURLToPath(import.meta.url));
const repoDir = path.dirname(npmDir);

// package file -> names it may have in the build output folder
const PLATFORMS = {
  'win32-x64': { 'rc-agent.exe': ['rc-agent.exe'], 'rc-mcp.exe': ['rc-mcp.exe'], 'rc-relay.exe': ['rc-relay.exe'] },
  'linux-x64': {
    'rc-agent': ['rc-agent-linux-x64', 'rc-agent'],
    'rc-mcp': ['rc-mcp'],
    'rc-relay': ['rc-relay-linux-x64', 'rc-relay'],
  },
};

function die(message) {
  console.error(`stage: ${message}`);
  process.exit(1);
}

const args = process.argv.slice(2);
const version = args.shift();
if (!version || !/^\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?$/.test(version)) {
  die('usage: node npm/stage.mjs <version> [--win32-x64 DIR] [--linux-x64 DIR] [--out DIR]');
}
let outDir = path.join(npmDir, 'dist');
const builds = {};
while (args.length) {
  const flag = args.shift();
  const value = args.shift();
  if (!value) die(`${flag} needs a value`);
  if (flag === '--out') outDir = path.resolve(value);
  else if (flag.startsWith('--') && PLATFORMS[flag.slice(2)]) builds[flag.slice(2)] = path.resolve(value);
  else die(`unknown option ${flag}`);
}
if (!Object.keys(builds).length) die('give at least one of --win32-x64 DIR, --linux-x64 DIR');

const dest = path.join(outDir, 'telehands');
fs.rmSync(dest, { recursive: true, force: true });
fs.cpSync(path.join(npmDir, 'telehands'), dest, { recursive: true });
const manifest = path.join(dest, 'package.json');
const pkg = JSON.parse(fs.readFileSync(manifest, 'utf8'));
pkg.version = version;
fs.writeFileSync(manifest, JSON.stringify(pkg, null, 2) + '\n');
fs.copyFileSync(path.join(repoDir, 'LICENSE'), path.join(dest, 'LICENSE'));
console.log(`telehands@${version}`);

for (const [platform, buildDir] of Object.entries(builds)) {
  const nativeDir = path.join(dest, 'native', platform);
  fs.mkdirSync(nativeDir, { recursive: true });
  for (const [target, candidates] of Object.entries(PLATFORMS[platform])) {
    const src = candidates.map((c) => path.join(buildDir, c)).find((p) => fs.existsSync(p));
    if (!src) die(`${candidates.join(' or ')} not found in ${buildDir}`);
    fs.copyFileSync(src, path.join(nativeDir, target));
    fs.chmodSync(path.join(nativeDir, target), 0o755);
  }
  console.log(`  native/${platform}: ${Object.keys(PLATFORMS[platform]).join(', ')} from ${buildDir}`);
}
console.log(`staged in ${dest}`);

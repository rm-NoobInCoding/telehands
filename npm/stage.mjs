#!/usr/bin/env node
// Assembles the npm packages, ready to publish or test, in npm/dist (or --out DIR):
//   telehands            the commands telehands / rc-mcp / rc-agent; they start the binaries of the package below
//   telehands-win32-x64  rc-mcp.exe, rc-agent.exe       (staged only with --win32-x64)
//   telehands-linux-x64  rc-mcp, rc-agent, fully static (staged only with --linux-x64)
// Every package gets the same version (also in telehands' optionalDependencies) and the LICENSE.
//
//   node npm/stage.mjs <version> [--win32-x64 DIR] [--linux-x64 DIR] [--out DIR]
//
// DIR is a build output folder: bin/Release (rc-agent.exe, rc-mcp.exe) or bin/linux-x64 (rc-agent-linux-x64, rc-mcp).
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const npmDir = path.dirname(fileURLToPath(import.meta.url));
const repoDir = path.dirname(npmDir);

// package file -> names it may have in the build output folder
const PLATFORMS = {
  'win32-x64': { 'rc-agent.exe': ['rc-agent.exe'], 'rc-mcp.exe': ['rc-mcp.exe'] },
  'linux-x64': { 'rc-agent': ['rc-agent-linux-x64', 'rc-agent'], 'rc-mcp': ['rc-mcp'] },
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

function stagePackage(srcDir, name, edit) {
  const dest = path.join(outDir, name);
  fs.rmSync(dest, { recursive: true, force: true });
  fs.cpSync(srcDir, dest, { recursive: true });
  const file = path.join(dest, 'package.json');
  const pkg = JSON.parse(fs.readFileSync(file, 'utf8'));
  pkg.version = version;
  if (edit) edit(pkg);
  fs.writeFileSync(file, JSON.stringify(pkg, null, 2) + '\n');
  fs.copyFileSync(path.join(repoDir, 'LICENSE'), path.join(dest, 'LICENSE'));
  return dest;
}

fs.mkdirSync(outDir, { recursive: true });
stagePackage(path.join(npmDir, 'telehands'), 'telehands', (pkg) => {
  for (const dep of Object.keys(pkg.optionalDependencies)) pkg.optionalDependencies[dep] = version;
});
console.log(`telehands@${version}`);

for (const [platform, files] of Object.entries(PLATFORMS)) {
  const name = `telehands-${platform}`;
  fs.rmSync(path.join(outDir, name), { recursive: true, force: true });
  const buildDir = builds[platform];
  if (!buildDir) continue;
  const dest = stagePackage(path.join(npmDir, 'platforms', name), name);
  const binDir = path.join(dest, 'bin');
  fs.mkdirSync(binDir, { recursive: true });
  for (const [target, candidates] of Object.entries(files)) {
    const src = candidates.map((c) => path.join(buildDir, c)).find((p) => fs.existsSync(p));
    if (!src) die(`${candidates.join(' or ')} not found in ${buildDir}`);
    fs.copyFileSync(src, path.join(binDir, target));
    fs.chmodSync(path.join(binDir, target), 0o755);
  }
  console.log(`${name}@${version}: ${Object.keys(files).join(', ')} from ${buildDir}`);
}
console.log(`staged in ${outDir}`);

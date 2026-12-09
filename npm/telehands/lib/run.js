'use strict';
// Starts one of the native Telehands programs (rc-mcp or rc-agent) from the platform package npm installed next to
// this one (telehands-win32-x64 or telehands-linux-x64). Arguments, stdin/stdout/stderr, the exit code and termination
// signals pass straight through, so an MCP client talks to rc-mcp directly.
const { spawn } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');

const PLATFORM_PACKAGES = {
  'win32 x64': 'telehands-win32-x64',
  'linux x64': 'telehands-linux-x64',
};

function fail(message) {
  process.stderr.write(`telehands: ${message}\n`);
  process.exit(1);
}

function packageDir(pkg) {
  try {
    return path.dirname(require.resolve(`${pkg}/package.json`));
  } catch {
    // Staged packages side by side (npm/dist, see npm/stage.mjs), as in CI before publishing.
    const sibling = path.join(__dirname, '..', '..', pkg);
    if (fs.existsSync(path.join(sibling, 'package.json'))) return sibling;
    return null;
  }
}

function binaryPath(program) {
  const platform = `${process.platform} ${process.arch}`;
  const pkg = PLATFORM_PACKAGES[platform];
  if (!pkg) fail(`there is no prebuilt ${program} for ${platform}. Telehands supports Windows x64 and Linux x64.`);
  const dir = packageDir(pkg);
  if (!dir) {
    fail(`the package ${pkg} is not installed. npm installs it as an optional dependency of telehands; ` +
         'reinstall telehands without --omit=optional / --no-optional.');
  }
  const exe = path.join(dir, 'bin', program + (process.platform === 'win32' ? '.exe' : ''));
  if (!fs.existsSync(exe)) fail(`${exe} is missing; reinstall telehands.`);
  if (process.platform !== 'win32') {
    try {
      fs.accessSync(exe, fs.constants.X_OK);
    } catch {
      try { fs.chmodSync(exe, 0o755); } catch { /* spawn reports it */ }
    }
  }
  return exe;
}

function run(program, args) {
  const child = spawn(binaryPath(program), args, { stdio: 'inherit' });
  // Ctrl+C reaches the child directly (same console / process group): just don't die before it does.
  process.on('SIGINT', () => {});
  for (const signal of ['SIGTERM', 'SIGHUP']) {
    process.on(signal, () => {
      if (child.exitCode === null) child.kill(signal);
    });
  }
  child.on('error', (e) => fail(`cannot start ${program}: ${e.message}`));
  child.on('exit', (code, signal) => {
    if (signal) {
      process.removeAllListeners(signal);
      process.kill(process.pid, signal);
    } else {
      process.exit(code === null ? 1 : code);
    }
  });
}

module.exports = { run };

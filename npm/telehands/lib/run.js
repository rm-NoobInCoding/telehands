'use strict';
// Starts one of the native Telehands programs (rc-mcp, rc-agent or rc-relay) for this platform from the package's native/
// folder (see npm/stage.mjs). Arguments, stdin/stdout/stderr, the exit code and termination signals pass straight
// through, so an MCP client talks to rc-mcp directly.
const { spawn } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');

const PLATFORMS = {
  'win32 x64': 'win32-x64',
  'linux x64': 'linux-x64',
};

function fail(message) {
  process.stderr.write(`telehands: ${message}\n`);
  process.exit(1);
}

function binaryPath(program) {
  const platform = `${process.platform} ${process.arch}`;
  const dir = PLATFORMS[platform];
  if (!dir) fail(`there is no prebuilt ${program} for ${platform}. Telehands supports Windows x64 and Linux x64.`);
  const exe = path.join(__dirname, '..', 'native', dir, program + (process.platform === 'win32' ? '.exe' : ''));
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

#!/usr/bin/env node
'use strict';
const { run } = require('../lib/run.js');

const args = process.argv.slice(2);
if (args[0] === 'agent') {
  run('rc-agent', args.slice(1));
} else if (args[0] === 'relay') {
  run('rc-relay', args.slice(1));
} else if (args[0] === '-h' || args[0] === '--help' || args[0] === 'help') {
  process.stdout.write(`telehands - let your AI agent work on another Windows or Linux machine

  telehands                 run the MCP server (rc-mcp) on stdin/stdout: what your AI agent starts
  telehands config          show how to add it to Claude Code, Codex, OpenClaw, ...
  telehands agent [...]     run rc-agent on the machine the AI should work on (telehands agent --help)
  telehands relay [...]     run your own relay on a server with a public address (telehands relay --help)

https://github.com/rm-NoobInCoding/telehands
`);
} else {
  run('rc-mcp', args);
}

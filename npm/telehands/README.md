# telehands

Use the AI coding agent on **your** PC (Claude Code, Codex, OpenClaw, Cursor, any MCP client) to work on **another**
machine, Windows or Linux, without installing the agent or logging into your account there. The agent gets tools to run
commands, start background processes, read/edit/search files, take screenshots and copy files on the remote machine.
Traffic is end-to-end encrypted with a key derived from a one-time ID (PAKE), also through free relays.

This package contains `rc-mcp` (the MCP server your AI agent starts), `rc-agent` (runs on the target) and `rc-relay`
(your own relay server, optional), prebuilt for **Windows x64** and **Linux x64**. Needs Node.js 18 or newer.

## 1. On the machine the AI should work on

```
npx telehands agent
```

It asks how the AI will reach it (local network, internet, a free relay, or your own relay server) and shows what to tell
your agent:

```
Ready. Tell your AI agent:
    Connect to Telehands at https://5331760784f8fe.app.lhr.life, ID 395 168 531
```

No Node.js there? Download the single-file `rc-agent.exe` / `rc-agent-linux-x64` from the
[releases](https://github.com/rm-NoobInCoding/telehands/releases) instead.

## 2. On your PC, add the MCP server to your AI agent

| Client | Setup |
|---|---|
| Claude Code | `claude mcp add --scope user remote -- npx -y telehands` |
| Codex CLI | `codex mcp add remote -- npx -y telehands`, and `tool_timeout_sec = 3700` under `[mcp_servers.remote]` in `~/.codex/config.toml` |
| OpenClaw | `openclaw mcp set remote '{"command":"npx","args":["-y","telehands"]}'` |
| Others (JSON) | `{"mcpServers":{"remote":{"command":"npx","args":["-y","telehands"]}}}` |

On Windows, clients that can't start `npx` directly need `cmd /c npx -y telehands` (command `cmd`, arguments
`/c npx -y telehands`). Or install it once with `npm install -g telehands` and run `telehands config`: it prints the setup
for each client with the installed `rc-mcp` path.

Commands can run for up to an hour, so raise your client's MCP tool timeout (Claude Code: `MCP_TOOL_TIMEOUT=3700000`).

## 3. Tell your agent

> Connect to Telehands at https://5331760784f8fe.app.lhr.life, ID 395 168 531, and run the tests.

## Commands

| Command | |
|---|---|
| `telehands` | the MCP server on stdin/stdout (same as `rc-mcp`) |
| `telehands config` | setup for Claude Code, Codex, OpenClaw and generic JSON clients |
| `telehands agent [options]` | the remote agent (same as `rc-agent`); `--lan`, `--internet`, `--relay`, `--relay-server ADDRESS`, `--port N`, ... see `--help` |
| `telehands relay [options]` | your own relay (same as `rc-relay`), for a server with a public address: targets without one connect out to it with `telehands agent --relay-server ADDRESS --relay-token TOKEN`, and keep the same address. See [Your own relay server](https://github.com/rm-NoobInCoding/telehands#your-own-relay-server-rc-relay) |

The ID works like a password while rc-agent runs: whoever has it (and the address) can act as that user on the target.
Read the [security model](https://github.com/rm-NoobInCoding/telehands#security-model) before using it.

MIT license. Source, issues and docs: https://github.com/rm-NoobInCoding/telehands

# Telehands

Use the AI coding agent on **your** PC (Claude Code, Codex, OpenClaw, or any MCP client) to work on
**another** machine, Windows or Linux, without installing the agent or logging into your account there.

1. On the target machine, run **`rc-agent`**: one portable, statically linked file. It asks how the AI will reach it,
   then shows an ID and, if needed, an address:
   ```
   Ready. Tell your AI agent:
       Connect to Telehands at https://5331760784f8fe.app.lhr.life, ID 395 168 531
   ```
2. Tell your AI agent exactly that. Its **`rc-mcp`** MCP server connects to the target, and the AI gets
   tools for running commands and reading/editing files there.

```
 Your PC                                               Target (Windows or Linux)
┌──────────────────────────┐                         ┌───────────────────────────┐
│ Claude Code / Codex /    │  stdio                  │ rc-agent                  │
│ OpenClaw / ...  ──► rc-mcp ─────────────────────► │  shows ID (+ address),    │
└──────────────────────────┘  LAN, direct IP, a      │  logs every action        │
                              free relay or your     └───────────────────────────┘
                              own relay server
                              (end-to-end encrypted, keyed by the ID)
```

## How the target is reached (the rc-agent menu)

| Option | What happens | What you tell the AI |
|---|---|---|
| **1) Local network** | rc-agent listens on the LAN and answers discovery broadcasts. | `connect to Telehands ID 482 913 607` (the ID alone is enough) |
| **2) Internet** | rc-agent checks whether its public IP reaches it directly (a public/static IP, or a forwarded port). If it does, you get `IP:port`; otherwise it falls back to a free relay as in 3. | `… at 85.12.4.7:8765, ID …` or `… at <relay address>, ID …` |
| **3) Internet via a free relay** | Skips the IP check. Tries **localhost.run** (SSH reverse tunnel through the `ssh` already built into Windows 10+/Linux, no account) and then **bore.pub** (built-in client). `--bore my-server` tries your own `bore server` first. | `… at https://xxxx.lhr.life, ID …` or `… at bore.pub:41234, ID …` |
| **4) Internet via your own relay server** | rc-agent connects out to **rc-relay** on a server of yours (see [Your own relay server](#your-own-relay-server-rc-relay)). Works behind any NAT, and the address stays the same while rc-agent runs. When a relay server is set, mode 2 falls back to it instead of the free relays. | `… at http://203.0.113.5:8766/k3j9x2m4pq, ID …` |

Command-line equivalents: `--lan`, `--internet`, `--relay`, `--relay-server ADDRESS` with `--relay-token TOKEN` (or the
environment variables `TELEHANDS_RELAY_SERVER` and `TELEHANDS_RELAY_TOKEN`), plus `--bore HOST[:PORT]`, `--port N`,
`--name NAME`, `--cwd DIR`, `--no-firewall`.
If a free relay drops, rc-agent reconnects by itself. The address then changes and the new one is shown in a box marked
"The address CHANGED"; give that to the AI (the ID stays the same). Your own relay keeps the address.

## Your own relay server (rc-relay)

The free relays are shared by everyone: they can be slow, drop the connection, and localhost.run gives a new address each
time it reconnects. If you have a server with a public address (a small VPS is plenty), run **`rc-relay`** there. The
targets connect *out* to it, so they still need no public IP, no open port and no router changes:

```
 Your PC                          Your server                     Target (no public IP)
 rc-mcp ─── HTTP(S) ───────►  rc-relay :8766  ◄─── HTTP(S), outgoing ─── rc-agent
                             (only forwards; cannot read or change anything)
```

1. **On the server** (Linux x64 or Windows x64), run `rc-relay` (`rc-relay-linux-x64` from the releases, or
   `npx telehands relay`). On the first start it makes a token and shows the command for the targets:
   ```
   rc-agent --relay-server http://203.0.113.5:8766 --relay-token 3kPq...
   ```
   Open TCP port 8766 in the server's firewall (`ufw allow 8766/tcp`) and in the cloud provider's firewall, if any.
2. **On each target**, run that command (or choose option 4 in the menu, or set `TELEHANDS_RELAY_SERVER` and
   `TELEHANDS_RELAY_TOKEN` once). rc-agent shows what to tell your AI agent, as usual:
   ```
   Connect to Telehands at http://203.0.113.5:8766/k3j9x2m4pq, ID 482 913 607
   ```

Why it holds up better than the free relays:

* **The address stays the same** while rc-agent runs. When the relay restarts or the target's network drops, rc-agent
  reconnects by itself and gets the same address back; the AI agent just carries on.
* **Short drops lose nothing:** requests wait at the relay (up to 30 s) while the target reconnects, and a request whose
  delivery was cut off is delivered again.
* **Only outgoing HTTP(S)**, in long polls of at most 25 s: it works through NAT, routers that drop idle connections,
  proxies (rc-agent uses the system proxy) and firewalls that only let web traffic out.
* The target listens on no port at all: rc-agent answers the forwarded requests in-process.

Options: `--port N` (default 8766), `--bind ADDRESS`, `--public-url URL`, `--token TOKEN`, `--token-file FILE`,
`--no-token` (any rc-agent may use the relay), `--max-agents N` (default 100). Without `--token` the token comes from
`TELEHANDS_RELAY_TOKEN` or the token file, `~/.config/telehands/relay-token` (Windows: `%APPDATA%\Telehands\relay-token`),
made on the first start.

* **As a service (systemd):** [`scripts/telehands-relay.service`](scripts/telehands-relay.service), also in the releases.
  Its header has the install commands; the token is then in `/var/lib/telehands-relay/token`.
* **HTTPS:** plain HTTP is safe (everything is end-to-end encrypted and the token is never sent), but HTTPS also hides
  which machines talk to the relay, and some networks only let HTTPS through. With a domain name pointing at the server,
  put Caddy in front; it gets the certificate by itself:
  ```
  caddy reverse-proxy --from relay.example.com --to 127.0.0.1:8766
  rc-relay --bind 127.0.0.1 --public-url https://relay.example.com
  ```
  Targets then use `--relay-server relay.example.com`. With nginx, allow large requests and long waits:
  `client_max_body_size 100m; proxy_read_timeout 120s; proxy_buffering off; proxy_request_buffering off;` and
  `proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;` so the logs show the real addresses.
* `curl http://<server>:8766/_telehands/status` shows the version and how many agents are connected.

## Tools the AI gets

| Tool | What it does on the target |
|---|---|
| `connect` / `disconnect` / `list_machines` | Connect with the ID (+ address); reports OS, user, default shell. Several machines at once |
| `run_command` | Windows: PowerShell (default), `pwsh`, `cmd`, `bash` (Git Bash). Linux: `bash` (default), `sh`, `zsh`, `pwsh`. Cwd, timeout (≤ 1 h), real exit codes, UTF-8 output, kills the whole process tree on timeout |
| `start_process` / `read_process_output` / `kill_process` / `list_processes` | Background jobs (dev servers, watchers, long builds) |
| `read_file` | Line-numbered, offset/limit, UTF-8/UTF-16/legacy-encoding aware; images come back as images |
| `write_file` / `edit_file` | Exact-string edits with uniqueness check, CRLF-aware, keeps file encoding/BOM, refuses to overwrite files not read or changed since reading |
| `glob` / `grep` | `**` globs, PCRE2 regex, content/count/files modes, context lines |
| `list_dir`, `system_info`, `screenshot` | Directory listing; OS/user/disks/installed dev tools; desktop screenshot (Linux: needs a desktop session and grim/gnome-screenshot/ImageMagick/scrot) |
| `push_file` / `pull_file` | Copy files of any size between your PC and the target |

## Install

* **Download** from [Releases](https://github.com/rm-NoobInCoding/telehands/releases):
  * Target machine: just `rc-agent.exe` (Windows x64) or `rc-agent-linux-x64` (Linux x64, any distribution). On Linux,
    `chmod +x rc-agent-linux-x64` first.
  * Your PC: `telehands-<version>-windows-x64.zip` or `telehands-<version>-linux-x64.tar.gz`, with `rc-mcp`, `rc-agent`,
    `rc-relay` and the Claude Code launcher in `scripts/`.
  * Your own relay server, if you use one: just `rc-relay-linux-x64` (or `rc-relay.exe`), and `telehands-relay.service`
    for systemd.
  * `SHA256SUMS.txt` lists the checksums.
* **npm** (Windows x64 and Linux x64, Node.js 18+): `npm install -g telehands`. Then `telehands config` on your PC
  (setup for each AI agent, like `rc-mcp config`), `telehands agent` on the target (same as `rc-agent`) and
  `telehands relay` on your relay server (same as `rc-relay`). MCP clients can
  also start it straight from npm: command `npx`, arguments `-y telehands` (on Windows, clients that can't start `npx`
  directly need `cmd /c npx -y telehands`). See [npm/telehands/README.md](npm/telehands/README.md).
* **From source:** see [Build](#build).

## Set up your AI agent

* **Claude Code:** `scripts\rc-claude.ps1` on Windows (`-AutoApprove` skips per-call prompts) or `scripts/rc-claude.sh` on Linux
  (`--auto-approve`). Other arguments pass through to `claude`. The launcher registers rc-mcp and **disables Claude's local
  Bash/PowerShell/Read/Edit/Write/Glob/Grep tools**, so every action goes to the target.
* **Codex, OpenClaw, Cursor, VS Code, ...:** run `rc-mcp config`. It prints ready-to-paste setup for each client
  (`codex mcp add remote -- "<path>/rc-mcp"`, `openclaw mcp set remote '{"command":"<path>/rc-mcp"}'`, generic JSON).
  rc-mcp is a plain stdio MCP server, so any client can start it. Start these agents in the workspace folder
  `rc-mcp config` shows: its `AGENTS.md`/`CLAUDE.md` tell the agent to use only the remote tools. Raise the client's tool
  timeout (Codex: `tool_timeout_sec = 3700`) so long commands are not cut off.

## Build

**Windows** (MSBuild): Visual Studio 2026 (v145 toolset) and vcpkg in classic mode with MSBuild integration.

```
vcpkg install cpp-httplib:x64-windows-static nlohmann-json:x64-windows-static libsodium:x64-windows-static pcre2:x64-windows-static
msbuild Telehands.sln /p:Configuration=Release /p:Platform=x64
```

The output is `bin\Release\rc-agent.exe`, `bin\Release\rc-mcp.exe` and `bin\Release\rc-relay.exe`, built with the static CRT
and using only Windows system DLLs.

**Linux** (CMake, also works in WSL): g++ ≥ 13, vcpkg in classic mode (no manifest), and the autotools vcpkg needs
for libsodium (`sudo apt install autoconf autoconf-archive automake libtool` on Debian/Ubuntu).

```
vcpkg install libsodium nlohmann-json pcre2 cpp-httplib openssl --triplet x64-linux
scripts/build-linux.sh          # finds vcpkg in $VCPKG_ROOT, /opt/vcpkg or ~/vcpkg
```

The output is `bin/linux-x64/rc-agent-linux-x64`, `bin/linux-x64/rc-mcp` and `bin/linux-x64/rc-relay-linux-x64`. They are
fully static, so the same file runs on
glibc and musl distributions (tested on Ubuntu 18.04, Ubuntu 26.04 and Alpine 3.20). They resolve host names and look up
users themselves instead of loading the system's glibc NSS modules, which would crash a static binary elsewhere. The
static-glibc linker warnings during the build are expected.

## CI and releases

* **CI** (`.github/workflows/ci.yml`): every push to `main` and every pull request builds both platforms with the same
  tools as above (vcpkg classic mode, pinned commit, static triplets), then installs the npm package built from the new
  binaries and checks it: MCP `initialize` through `npx telehands`, `telehands agent --help` and `telehands relay --help`.
* **Releases** (`.github/workflows/release.yml`):
  1. Set the new version in `kVersion` (`common/protocol.h`), commit and push.
  2. Either Actions > Release > Run workflow with **Publish** checked (it tags `v<kVersion>` on the latest commit of the
     chosen branch), or `git tag v0.3.0 && git push origin v0.3.0` (the tag must match `kVersion`).

  The workflow builds both platforms, creates the GitHub release (the archives, the bare `rc-agent` files and
  `SHA256SUMS.txt`), and publishes the npm package `telehands` with provenance. It is one package with the programs for
  both platforms (`native/win32-x64`, `native/linux-x64`); separate platform packages are not possible, because npm's
  spam detection refuses names like `telehands-win32-x64`. A version like `0.3.0-beta.1` makes a pre-release and goes to
  the npm tag `next`. Run by hand with **Publish** unchecked, it is a dry run: same builds and package, nothing
  published; the release files are kept as the run's `release-dry-run` artifact.
* **npm access:** add a granular npm access token (read and write, **Bypass two-factor authentication** checked) as the
  repository secret `NPM_TOKEN` (Settings > Secrets and variables > Actions). Once `telehands` exists on npm you can
  switch to trusted publishing instead (on npmjs.com, package settings: repository `rm-NoobInCoding/telehands`, workflow
  `release.yml`) and delete the token.

## Security model

This is remote code execution by design, so:

* **The ID is a password for a PAKE** (CPace on ristretto255, libsodium). Client and agent derive a strong session key from
  it without ever sending it. Someone watching the traffic (the LAN, a relay) learns nothing to brute-force offline, and
  each connection attempt is a single online guess at a 9-digit ID. After 3 wrong IDs the agent refuses new attempts for
  5 s, 10 s, 20 s … up to 15 minutes, and logs where they came from. The client also checks that the agent knows the ID,
  so a fake target can't impersonate it.
* **End-to-end encryption:** after the handshake every request and result is sealed with XSalsa20-Poly1305 under that
  session key. Sequence numbers and direction tags stop replayed or reflected messages. Relays only see ciphertext.
* **A new ID every time rc-agent starts.** Nothing persists: no service, no autostart, no install. The one exception is the
  Windows Firewall rule for rc-agent.exe (see Notes), which admits connections only while rc-agent runs.
* **Visible and temporary:** rc-agent runs in a terminal, logs every call, and stops on Ctrl+C or when its window
  closes. Background processes it started are killed with it.
* **Your own relay** (rc-relay) only forwards the sealed requests: it never sees the ID or the session key, so it cannot
  read or change anything, nor try IDs offline. Agents register by answering a challenge with the relay token (HMAC over
  a fresh nonce), so the token is never sent either. Each target gets an unguessable address (50 random bits) on top of
  its ID. After 5 wrong tokens from one address the relay refuses it for 30 s, then doubling up to an hour.
* Treat the ID (+ address) like a password: while rc-agent runs, whoever has it can act as that user on the target.

## Notes

* Free relays have limits. Some reset large requests, so rc-mcp detects that and sends big requests in 32 KB parts; on a
  slow link file transfers can take minutes. localhost.run free addresses change when the connection drops. For a steady
  connection without a public IP, use [your own relay server](#your-own-relay-server-rc-relay).
* Firewall: in modes 1 and 2 rc-agent lets its own connections through this machine's firewall (`--no-firewall` turns that
  off; modes 3 and 4 need no inbound connections).
  * Windows: before listening it checks Windows Firewall, and if no rule allows rc-agent.exe on the current network types it
    adds one, named "Telehands agent", for all network types. That needs administrator rights, so Windows shows a UAC
    prompt once when rc-agent is not elevated. The rule stays for later runs; remove it with
    `netsh advfirewall firewall delete rule name="Telehands agent"`. A block rule for rc-agent (left by pressing Cancel
    when Windows asked) is not removed; rc-agent says so.
  * Linux: it opens the port it listens on (and UDP 8764 for discovery in mode 1) in firewalld (runtime only) or iptables
    (which also covers ufw), and removes the rules when it stops. That needs root or passwordless sudo; otherwise, if ufw or
    firewalld is on, it prints the command to run. Native nftables rulesets are not changed.
  * Firewalls outside the machine (the router, a cloud provider's firewall/security group) still need the port opened there.
* Proxies (Windows system proxy, `http_proxy`/`https_proxy` on Linux): in mode 2 rc-agent asks for its public IP *without*
  the proxy (through it, the answer would be the proxy's address), says which proxy it found, and checks through the proxy
  whether its own public IP reaches it from outside. Behind a router, that needs the port forwarded to this machine; the
  message names the local address to forward to. WSL's default NAT networking cannot accept connections from outside, so
  run `rc-agent.exe` on Windows instead (or use mirrored networking).
* Caches: localhost.run's host key is kept in `%LOCALAPPDATA%\Telehands` / `~/.cache/telehands`, so your own
  `known_hosts` is not touched.

## Layout

```
common/   util, crypto (libsodium: PAKE + sealing), protocol.h (wire protocol), net (interfaces, LAN discovery, TCP),
          transport (WinHTTP / httplib+OpenSSL client with NSS-free DNS)
agent/    rc-agent: server (handshake, sealed calls), network (public IP check), firewall_{win,posix},
          tunnel (localhost.run, bore), relay_client (your own relay), process_{win,posix},
          tools (shell, fs, sys_{win,posix})
mcp/      rc-mcp: stdio MCP server, targets (connect/discovery/retries), tools, config (`rc-mcp config`)
relay/    rc-relay: your own relay server (agent registration, long polls, forwarding)
scripts/  rc-claude.ps1 / rc-claude.cmd / rc-claude.sh launchers for Claude Code, build-linux.sh,
          telehands-relay.service (systemd unit for rc-relay)
build/    common.props (MSBuild: C++20, static CRT, vcpkg static triplet)
npm/      telehands (the npm command: starts the right binary from native/), stage.mjs (assembles the package with
          the binaries of both platforms in npm/dist), smoke-test.mjs (installs it and runs it like an MCP client)
.github/workflows/   build.yml (both platforms), ci.yml, release.yml
CMakeLists.txt   Linux build only
```

MIT license, see [LICENSE](LICENSE).

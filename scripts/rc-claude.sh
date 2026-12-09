#!/usr/bin/env bash
# Start Claude Code with the Telehands MCP server (rc-mcp) and with Claude's local file/shell tools
# disabled, so every action goes to the remote machine.
#   scripts/rc-claude.sh                  interactive session; then tell Claude the ID (and address) rc-agent shows
#   scripts/rc-claude.sh --auto-approve   don't ask permission for each remote tool call
#   scripts/rc-claude.sh -p "connect to Telehands ID 482 913 607 and run the tests"
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(dirname "$here")"

auto_approve=0
user_args=()
for a in "$@"; do
  if [ "$a" = "--auto-approve" ]; then auto_approve=1; else user_args+=("$a"); fi
done

mcp=""
for p in "$here/rc-mcp" "$root/rc-mcp" "$root/bin/linux-x64/rc-mcp"; do [ -x "$p" ] && { mcp="$p"; break; }; done
[ -n "$mcp" ] || { echo "rc-mcp not found. Build it first: scripts/build-linux.sh" >&2; exit 1; }
command -v claude >/dev/null || { echo "claude (Claude Code CLI) is not on PATH." >&2; exit 1; }

cfg_dir="${XDG_CONFIG_HOME:-$HOME/.config}/telehands"
work="$cfg_dir/workspace"   # neutral folder: no local project's CLAUDE.md suggesting local files
mkdir -p "$work"
mcp_cfg="$cfg_dir/claude-mcp.json"
printf '{"mcpServers":{"remote":{"command":"%s","args":[]}}}\n' "$mcp" > "$mcp_cfg"
"$mcp" config >/dev/null    # writes the workspace AGENTS.md / CLAUDE.md

prompt="You work on a REMOTE machine through the 'remote' MCP server (tools named mcp__remote__*).
Claude's own file and shell tools are disabled on purpose: every path and every command refers to the remote machine.
First call mcp__remote__connect with the ID the user gives you (and the address, if they give one). It reports the target's OS.
If the user has not given an ID yet, ask for the ID (and address) shown in the rc-agent window on the target machine.
Use mcp__remote__push_file / pull_file to move files between this computer and the remote machine."

export MCP_TOOL_TIMEOUT=3700000        # run_command may take up to an hour
export MAX_MCP_OUTPUT_TOKENS=50000

# "--flag=value" form: these options are variadic and would otherwise swallow a following prompt argument.
args=("--mcp-config=$mcp_cfg" --strict-mcp-config
      "--disallowedTools=Bash,PowerShell,Read,Edit,Write,Glob,Grep,NotebookEdit"
      --append-system-prompt "$prompt")
[ "$auto_approve" = 1 ] && args+=("--allowedTools=mcp__remote")

cd "$work"
exec claude "${args[@]}" ${user_args[@]+"${user_args[@]}"}

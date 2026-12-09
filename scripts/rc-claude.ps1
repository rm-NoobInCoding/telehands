<#
.SYNOPSIS
  Start Claude Code with the Telehands MCP server (rc-mcp) and with Claude's local file/shell tools
  disabled, so every action goes to the remote machine.

.EXAMPLE
  .\rc-claude.ps1                 # interactive session; then tell Claude the ID (and address) rc-agent shows
  .\rc-claude.ps1 -AutoApprove    # don't ask permission for each remote tool call
  .\rc-claude.ps1 -p "connect to Telehands ID 482 913 607 and run the tests"
#>
# Plain (non-advanced) script on purpose: everything except -AutoApprove lands in $args and is passed
# to claude unchanged (an advanced script would swallow e.g. -p as a PowerShell common parameter).
param([switch]$AutoApprove)
$userArgs = $args
$ErrorActionPreference = 'Stop'

$root = Split-Path $PSScriptRoot -Parent
$mcpExe = @("$PSScriptRoot\rc-mcp.exe", "$root\rc-mcp.exe", "$root\bin\Release\rc-mcp.exe", "$root\bin\Debug\rc-mcp.exe") |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $mcpExe) { throw "rc-mcp.exe not found. Build Telehands.sln first (msbuild Telehands.sln /p:Configuration=Release /p:Platform=x64)." }
if (-not (Get-Command claude -ErrorAction SilentlyContinue)) { throw "claude (Claude Code CLI) is not on PATH." }

$cfgDir = Join-Path $env:APPDATA 'Telehands'
$work = Join-Path $cfgDir 'workspace'      # neutral folder: no local project's CLAUDE.md suggesting local files
New-Item -ItemType Directory -Force -Path $work | Out-Null
$mcpCfg = Join-Path $cfgDir 'claude-mcp.json'
$json = @{ mcpServers = @{ remote = @{ command = (Resolve-Path $mcpExe).Path; args = @() } } } | ConvertTo-Json -Depth 5
[IO.File]::WriteAllText($mcpCfg, $json, [Text.UTF8Encoding]::new($false))   # no BOM: it breaks JSON parsers
& $mcpExe config | Out-Null                # writes the workspace AGENTS.md / CLAUDE.md

$prompt = @"
You work on a REMOTE machine through the 'remote' MCP server (tools named mcp__remote__*).
Claude's own file and shell tools are disabled on purpose: every path and every command refers to the remote machine.
First call mcp__remote__connect with the ID the user gives you (and the address, if they give one). It reports the target's OS.
If the user has not given an ID yet, ask for the ID (and address) shown in the rc-agent window on the target machine.
Use mcp__remote__push_file / pull_file to move files between this computer and the remote machine.
"@

$env:MCP_TOOL_TIMEOUT = '3700000'        # run_command may take up to an hour
$env:MAX_MCP_OUTPUT_TOKENS = '50000'

# "--flag=value" form: these options are variadic and would otherwise swallow a following prompt argument.
$launchArgs = @(
    "--mcp-config=$mcpCfg", '--strict-mcp-config',
    '--disallowedTools=Bash,PowerShell,Read,Edit,Write,Glob,Grep,NotebookEdit',
    '--append-system-prompt', $prompt
)
if ($AutoApprove) { $launchArgs += '--allowedTools=mcp__remote' }
if ($userArgs) { $launchArgs += $userArgs }

Push-Location $work
try { & claude @launchArgs } finally { Pop-Location }

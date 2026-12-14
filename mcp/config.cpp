#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif
#include "config.h"
#include "../common/util.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace rc {

fs::path ConfigDir() {
    fs::path dir;
#ifdef _WIN32
    wchar_t* appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) dir = fs::path(appdata) / L"Telehands";
    CoTaskMemFree(appdata);
#else
    std::string xdg = EnvVar("XDG_CONFIG_HOME");
    dir = xdg.empty() ? fs::path(EnvVar("HOME")) / ".config" / "telehands" : fs::path(xdg) / "telehands";
#endif
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

fs::path WorkspaceDir() {
    fs::path w = ConfigDir() / "workspace";
    std::error_code ec;
    fs::create_directories(w, ec);
    return w;
}

void WriteWorkspaceInstructions() {
    const std::string text =
        "# Telehands workspace\n\n"
        "You are working on a **remote machine** (Windows or Linux) through the `remote` MCP server (Telehands).\n\n"
        "- First call `connect` with the ID the user gives you (plus the address, if they give one).\n"
        "- Do NOT use your built-in shell or file tools: they act on this local computer, not the target.\n"
        "- Every path and command refers to the remote machine. Use the remote tools: `run_command`, `read_file`, `write_file`,\n"
        "  `edit_file`, `glob`, `grep`, `list_dir`, `start_process`/`read_process_output`/`kill_process`, `system_info`, `screenshot`.\n"
        "- `connect` reports the target's OS: PowerShell is the default shell on Windows, bash on Linux.\n"
        "- Read a file with `read_file` before changing it; prefer `edit_file` for changes.\n"
        "- Move files between this computer and the remote machine with `push_file` / `pull_file`.\n"
        "- With several machines connected, pass `machine` to every tool.\n";
    fs::path w = WorkspaceDir();
    for (const char* name : { "AGENTS.md", "CLAUDE.md" }) {
        std::ofstream f(w / name, std::ios::binary | std::ios::trunc);
        f << text;
    }
}

int PrintClientConfig(const fs::path& selfExe) {
    std::string exe = U8(selfExe);
    std::string ws = U8(WorkspaceDir());
    WriteWorkspaceInstructions();
#ifdef _WIN32
    const char* launcher = "scripts\\rc-claude.ps1";
#else
    const char* launcher = "scripts/rc-claude.sh";
#endif
    std::cout <<
        "rc-mcp is a standard stdio MCP server: any MCP client can start it with\n"
        "    command: " << exe << "\n"
        "    (no arguments)\n\n"
        "Then, on the target machine, run rc-agent and tell your AI agent the details it shows, e.g.\n"
        "    \"connect to Telehands ID 482 913 607\"\n"
        "    \"connect to Telehands at https://5331760784f8fe.app.lhr.life, ID 482 913 607\"\n"
        "    \"connect to Telehands at https://relay.example.com/k3j9x2m4pq, ID 482 913 607\"   (your own relay, rc-relay)\n\n"
        "Long commands: set the client's tool timeout to about an hour (run_command allows up to 3600 s).\n"
        "Tip: start your AI agent in " << ws << " - its AGENTS.md / CLAUDE.md tell the agent to use only the remote tools.\n\n"

        "---------------- Claude Code ----------------\n"
        "  " << launcher << "            (recommended: also disables Claude's local file/shell tools)\n"
        "  or register it for every session:\n"
        "  claude mcp add --scope user remote -- \"" << exe << "\"\n\n"

        "---------------- Codex CLI ----------------\n"
        "  codex mcp add remote -- \"" << exe << "\"\n"
        "  or in ~/.codex/config.toml:\n\n"
        "  [mcp_servers.remote]\n"
        "  command = '" << exe << "'\n"
        "  tool_timeout_sec = 3700\n\n"

        "---------------- OpenClaw ----------------\n"
        "  openclaw mcp set remote '" << json{ {"command", exe} }.dump() << "'\n"
        "  Check with: openclaw mcp doctor remote --probe\n\n"

        "---------------- Generic JSON (Cursor, VS Code, Windsurf, Cline, ...) ----------------\n"
        << json{ {"mcpServers", { {"remote", { {"command", exe}, {"args", json::array()} }} }} }.dump(2) << "\n";
    return 0;
}

} // namespace rc

#pragma once
#include <string>
#include <filesystem>

namespace rc {
std::filesystem::path ConfigDir();      // %APPDATA%\Telehands or ~/.config/telehands
std::filesystem::path WorkspaceDir();   // neutral folder to start any AI agent in
void WriteWorkspaceInstructions();      // AGENTS.md / CLAUDE.md telling the agent to use only the remote tools
int PrintClientConfig(const std::filesystem::path& selfExe);   // `rc-mcp config`
} // namespace rc

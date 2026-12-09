#pragma once
// Tool implementations executed on the target machine.
// Every tool returns a JSON object:
//   {"text": "...", "isError": false}                       normal text result
//   {"image": "<base64>", "mimeType": "image/png", ...}      image result
//   plus tool-specific fields (e.g. read_chunk: data/size/eof)
#include <nlohmann/json.hpp>
#include <string>
#include <filesystem>

namespace rc {

using json = nlohmann::json;

void ToolsInit(const std::filesystem::path& root);
void ToolsShutdown();                       // kills background processes
json RunTool(const std::string& tool, const json& args);

// helpers shared between tool files
json TextResult(const std::string& text);
json ErrorResult(const std::string& text);
std::filesystem::path ResolvePath(const std::string& p);
std::filesystem::path WorkingRoot();
std::string PathToUtf8(const std::filesystem::path& p);   // forward slashes kept as-is, native separators

// tool entry points (args already parsed)
json ToolRunCommand(const json& a);
json ToolStartProcess(const json& a);
json ToolReadProcessOutput(const json& a);
json ToolKillProcess(const json& a);
json ToolListProcesses(const json& a);
json ToolReadFile(const json& a);
json ToolWriteFile(const json& a);
json ToolEditFile(const json& a);
json ToolListDir(const json& a);
json ToolGlob(const json& a);
json ToolGrep(const json& a);
json ToolReadChunk(const json& a);
json ToolWriteChunk(const json& a);
json ToolSystemInfo(const json& a);
std::string OsDescription();   // e.g. "Windows 11 Pro 24H2 (build 26100)" or "Ubuntu 24.04 LTS"
json ToolScreenshot(const json& a);
void ShellShutdown();

} // namespace rc

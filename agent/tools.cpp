#include "tools.h"
#include "../common/util.h"
#include <map>
#include <functional>
#include <cctype>

namespace fs = std::filesystem;

namespace rc {

static fs::path g_root;

void ToolsInit(const fs::path& root) { g_root = root; }
void ToolsShutdown() { ShellShutdown(); }
fs::path WorkingRoot() { return g_root; }

json TextResult(const std::string& text) { return json{ {"text", text}, {"isError", false} }; }
json ErrorResult(const std::string& text) { return json{ {"text", text}, {"isError", true} }; }

// Expands ~ and environment variables (%VAR% on Windows, $VAR / ${VAR} on Linux) so the model can
// say %USERPROFILE%\Desktop or ~/src without knowing the user name.
static std::string ExpandVars(const std::string& in) {
    std::string s = in;
#ifdef _WIN32
    std::string home = EnvVar("USERPROFILE");
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        size_t end;
        if (s[i] == '%' && (end = s.find('%', i + 1)) != std::string::npos && end > i + 1) {
            std::string v = EnvVar(s.substr(i + 1, end - i - 1).c_str());
            if (!v.empty()) { out += v; i = end; continue; }
        }
        out += s[i];
    }
    s = out;
#else
    std::string home = EnvVar("HOME");
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '$' && i + 1 < s.size()) {
            size_t start = i + 1, end;
            bool braced = s[start] == '{';
            if (braced) { end = s.find('}', start); if (end == std::string::npos) { out += s[i]; continue; } ++start; }
            else { end = start; while (end < s.size() && (std::isalnum((unsigned char)s[end]) || s[end] == '_')) ++end; }
            if (end > start) {
                out += EnvVar(s.substr(start, end - start).c_str());
                i = braced ? end : end - 1;
                continue;
            }
        }
        out += s[i];
    }
    s = out;
#endif
    if (!s.empty() && s[0] == '~' && (s.size() == 1 || s[1] == '/' || s[1] == '\\')) s = home + s.substr(1);
    return s;
}

fs::path ResolvePath(const std::string& p) {
    fs::path path = FromU8(ExpandVars(p));
    if (path.is_relative()) path = g_root / path;
    return path.lexically_normal();
}

std::string PathToUtf8(const fs::path& p) { return U8(p); }

json RunTool(const std::string& tool, const json& args) {
    static const std::map<std::string, std::function<json(const json&)>> table = {
        {"run_command", ToolRunCommand},
        {"start_process", ToolStartProcess},
        {"read_process_output", ToolReadProcessOutput},
        {"kill_process", ToolKillProcess},
        {"list_processes", ToolListProcesses},
        {"read_file", ToolReadFile},
        {"write_file", ToolWriteFile},
        {"edit_file", ToolEditFile},
        {"list_dir", ToolListDir},
        {"glob", ToolGlob},
        {"grep", ToolGrep},
        {"read_chunk", ToolReadChunk},
        {"write_chunk", ToolWriteChunk},
        {"system_info", ToolSystemInfo},
        {"screenshot", ToolScreenshot},
    };
    auto it = table.find(tool);
    if (it == table.end()) return ErrorResult("Unknown tool: " + tool + " (agent version may be older than the hub)");
    try {
        return it->second(args);
    } catch (const json::exception& e) {
        return ErrorResult(std::string("Invalid arguments: ") + e.what());
    } catch (const fs::filesystem_error& e) {
        return ErrorResult(std::string("Filesystem error: ") + e.what());
    } catch (const std::exception& e) {
        return ErrorResult(std::string("Error: ") + e.what());
    }
}

} // namespace rc

// MCP tool definitions and JSON-RPC handling for rc-mcp.
#include "tools.h"
#include "targets.h"
#include "../common/protocol.h"
#include "../common/util.h"
#include "../common/log.h"
#include <fstream>
#include <filesystem>
#include <chrono>
#include <set>

namespace fs = std::filesystem;

namespace rc {

namespace {

Targets g_targets;

const char* kInstructions =
    "Telehands: these tools act on REMOTE machines (Windows or Linux) running rc-agent, not on the computer this AI agent runs on. "
    "First call connect with the ID the user gives you (and the address, if the user gives one, such as 85.12.4.7:8765, "
    "https://x.lhr.life or a relay address like https://relay.example.com/k3j9x2m4pq; for the local network the ID alone is enough). "
    "connect reports the target's OS: PowerShell is the default shell on Windows targets, bash on Linux targets. "
    "All paths given to these tools are paths on the remote machine; only push_file/pull_file also take a local path. "
    "Work like you would locally: read_file before edit_file/write_file on existing files, prefer edit_file for changes, "
    "glob/grep to find code, run_command for builds and tests, start_process + read_process_output for servers and long jobs. "
    "When several machines are connected, pass `machine` (see list_machines).";

json Prop(const char* type, const char* desc) { return { {"type", type}, {"description", desc} }; }

json Schema(json props, std::vector<std::string> required = {}, bool withMachine = true) {
    if (withMachine) props["machine"] = Prop("string", "Target machine name (only needed when several are connected; see list_machines)");
    json s = { {"type", "object"}, {"properties", props} };
    if (!required.empty()) s["required"] = required;
    return s;
}

json ShellProp() {
    return { {"type", "string"}, {"enum", {"powershell", "pwsh", "cmd", "bash", "sh", "zsh"}},
             {"description", "Shell (default: powershell on Windows targets, bash on Linux targets). cmd is Windows-only; bash on Windows needs Git for Windows."} };
}

json ToolList() {
    json tools = json::array();
    auto add = [&](const char* name, const char* desc, json schema) {
        tools.push_back({ {"name", name}, {"description", desc}, {"inputSchema", schema} });
    };
    add("connect",
        "Connect to a remote machine running rc-agent. The user reads the details off the rc-agent window on that machine: "
        "always a 9-digit ID (e.g. 482 913 607), plus an address for internet connections (e.g. 85.12.4.7:8765, "
        "https://xxxx.lhr.life, or through the user's own relay http://203.0.113.5:8766/k3j9x2m4pq - pass it exactly, path included). "
        "For the local network, the ID alone is enough: the machine is found automatically. "
        "Returns the machine's name, OS, user and default shell.",
        Schema({ {"id", Prop("string", "The 9-digit ID shown by rc-agent (spaces allowed)")},
                 {"address", Prop("string", "Address shown by rc-agent, if any (IP:port or a URL, with its path). Omit on the local network.")} },
               { "id" }, false));
    add("disconnect", "Disconnect from a remote machine.", Schema(json::object()));
    add("list_machines", "List connected remote machines with OS, user, working directory and shells.",
        { {"type", "object"}, {"properties", json::object()} });
    add("run_command",
        "Run a command on the remote machine and return its combined stdout/stderr and exit code. "
        "Default shell: PowerShell on Windows targets, bash on Linux targets. Commands get no interactive input (stdin is empty). "
        "Use start_process instead for servers, watchers, or anything running longer than the timeout.",
        Schema({ {"command", Prop("string", "The command or script to run")},
                 {"shell", ShellProp()},
                 {"cwd", Prop("string", "Working directory on the remote machine (default: the agent's directory)")},
                 {"timeout_seconds", Prop("integer", "Kill the command after this many seconds (default 120, max 3600)")} },
               { "command" }));
    add("start_process", "Start a long-running command in the background on the remote machine (dev server, watcher, long build). Returns an id for read_process_output / kill_process.",
        Schema({ {"command", Prop("string", "The command to run")}, {"shell", ShellProp()},
                 {"cwd", Prop("string", "Working directory on the remote machine")} }, { "command" }));
    add("read_process_output", "Return new output from a background process since the last read, and whether it is still running.",
        Schema({ {"id", Prop("integer", "Id returned by start_process")},
                 {"wait_seconds", Prop("integer", "Wait up to this long for new output or exit (default 0)")} }, { "id" }));
    add("kill_process", "Kill a background process and all its child processes.",
        Schema({ {"id", Prop("integer", "Id returned by start_process")} }, { "id" }));
    add("list_processes", "List background processes started with start_process.", Schema(json::object()));
    add("read_file",
        "Read a text file on the remote machine. Returns lines numbered like `cat -n` (number, tab, text); the numbers are not part of the file. "
        "Reads up to 2000 lines by default; use offset/limit for large files. Images (png/jpg/gif/webp) are returned as images.",
        Schema({ {"path", Prop("string", "Absolute path (or relative to the agent's directory); ~ and environment variables are expanded")},
                 {"offset", Prop("integer", "1-based line to start from")},
                 {"limit", Prop("integer", "Number of lines to read (default 2000)")} }, { "path" }));
    add("write_file", "Create or overwrite a file on the remote machine (parent folders are created). An existing file must be read with read_file first. Keeps the file's existing encoding.",
        Schema({ {"path", Prop("string", "File path on the remote machine")}, {"content", Prop("string", "Full new file content")} }, { "path", "content" }));
    add("edit_file",
        "Replace an exact string in a remote file. old_string must match the file exactly (indentation included, without the line-number prefix from read_file) "
        "and be unique unless replace_all is true. The file must have been read with read_file first. CRLF files are handled automatically.",
        Schema({ {"path", Prop("string", "File path on the remote machine")},
                 {"old_string", Prop("string", "Exact text to replace")},
                 {"new_string", Prop("string", "Replacement text")},
                 {"replace_all", Prop("boolean", "Replace every occurrence (default false)")} }, { "path", "old_string", "new_string" }));
    add("list_dir", "List a directory on the remote machine (dirs first, with size and modification time).",
        Schema({ {"path", Prop("string", "Directory path (default: the agent's directory)")} }));
    add("glob", "Find files by glob pattern on the remote machine, e.g. \"**/*.cpp\" or \"src/**/*.{ts,tsx}\". Newest first. Case-insensitive on Windows. Skips .git, node_modules, .vs.",
        Schema({ {"pattern", Prop("string", "Glob pattern relative to path")},
                 {"path", Prop("string", "Directory to search (default: the agent's directory)")} }, { "pattern" }));
    add("grep",
        "Search file contents with a regular expression (PCRE2) on the remote machine. Skips binary files, .git, node_modules and .vs.",
        Schema({ {"pattern", Prop("string", "Regular expression")},
                 {"path", Prop("string", "File or directory to search (default: the agent's directory)")},
                 {"glob", Prop("string", "Only search files matching this glob, e.g. \"*.cs\" or \"src/**/*.{h,cpp}\"")},
                 {"output_mode", { {"type", "string"}, {"enum", {"files_with_matches", "content", "count"}},
                                   {"description", "files_with_matches (default) lists files, content shows matching lines, count shows counts"} }},
                 {"case_insensitive", Prop("boolean", "Ignore case")},
                 {"context", Prop("integer", "Lines of context around each match (content mode)")},
                 {"before", Prop("integer", "Lines of context before each match")},
                 {"after", Prop("integer", "Lines of context after each match")},
                 {"line_numbers", Prop("boolean", "Show line numbers in content mode (default true)")},
                 {"multiline", Prop("boolean", "Let the pattern span lines ('.' matches newlines)")},
                 {"head_limit", Prop("integer", "Maximum output lines/entries (default 250, 0 = unlimited)")} }, { "pattern" }));
    add("push_file", "Copy a file FROM the local computer (where this AI agent runs) TO the remote machine. Any size; binary safe.",
        Schema({ {"local_path", Prop("string", "Absolute path on the local computer")},
                 {"remote_path", Prop("string", "Destination path on the remote machine")},
                 {"overwrite", Prop("boolean", "Replace the remote file if it exists (default false)")} }, { "local_path", "remote_path" }));
    add("pull_file", "Copy a file FROM the remote machine TO the local computer (where this AI agent runs). Any size; binary safe.",
        Schema({ {"remote_path", Prop("string", "Path on the remote machine")},
                 {"local_path", Prop("string", "Absolute destination path on the local computer")},
                 {"overwrite", Prop("boolean", "Replace the local file if it exists (default false)")} }, { "remote_path", "local_path" }));
    add("system_info", "OS, user (and whether admin/root), CPU/RAM, disks, shells and which developer tools are installed on the remote machine.", Schema(json::object()));
    add("screenshot", "Take a screenshot of the remote machine's desktop (to check a GUI app).",
        Schema({ {"max_width", Prop("integer", "Downscale to this width (default 1600)")},
                 {"primary_only", Prop("boolean", "Capture only the primary monitor (Windows)")} }));
    return tools;
}

json TextContent(const std::string& text, bool isError) {
    return { {"content", json::array({ { {"type", "text"}, {"text", text} } })}, {"isError", isError} };
}

// Converts an agent result object to an MCP tools/call result.
json ToMcp(const json& r) {
    json content = json::array();
    if (r.contains("image")) {
        content.push_back({ {"type", "image"}, {"data", r["image"]}, {"mimeType", r.value("mimeType", "image/png")} });
        if (r.contains("text")) content.push_back({ {"type", "text"}, {"text", r["text"]} });
    } else {
        content.push_back({ {"type", "text"}, {"text", r.value("text", std::string("(no output)"))} });
    }
    return { {"content", content}, {"isError", r.value("isError", false)} };
}

std::string HumanSize(uint64_t n) {
    char buf[32];
    if (n < 1024) snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)n);
    else if (n < 1024 * 1024) snprintf(buf, sizeof(buf), "%.1f KB", n / 1024.0);
    else snprintf(buf, sizeof(buf), "%.1f MB", n / (1024.0 * 1024.0));
    return buf;
}

json PushFile(const json& a) {
    std::string machine = a.value("machine", "");
    fs::path local = FromU8(a.at("local_path").get<std::string>());
    std::string remote = a.at("remote_path").get<std::string>();
    if (!local.is_absolute()) return TextContent("local_path must be an absolute path on the local computer.", true);
    std::error_code ec;
    if (!fs::is_regular_file(local, ec)) return TextContent("Local file not found: " + U8(local), true);
    uint64_t size = fs::file_size(local, ec);
    std::ifstream f(local, std::ios::binary);
    if (!f) return TextContent("Cannot open local file: " + U8(local), true);
    auto t0 = std::chrono::steady_clock::now();
    uint64_t offset = 0;
    std::string buf, err, remotePath = remote;
    do {
        buf.resize(kTransferChunk);
        f.read(buf.data(), (std::streamsize)buf.size());
        buf.resize((size_t)f.gcount());
        json args = { {"path", remote}, {"offset", offset}, {"data", Base64Encode(buf)}, {"overwrite", a.value("overwrite", false)} };
        json r;
        if (!g_targets.Call(machine, "write_chunk", args, 300, r, err)) return TextContent(err, true);
        if (r.value("isError", false)) return ToMcp(r);
        remotePath = r.value("path", remote);
        offset += buf.size();
    } while (offset < size);
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    char took[32]; snprintf(took, sizeof(took), "%.1f s", secs);
    return TextContent("Copied " + U8(local) + " -> " + remotePath + " (" + HumanSize(size) + " in " + took + ")", false);
}

json PullFile(const json& a) {
    std::string machine = a.value("machine", "");
    std::string remote = a.at("remote_path").get<std::string>();
    fs::path local = FromU8(a.at("local_path").get<std::string>());
    if (!local.is_absolute()) return TextContent("local_path must be an absolute path on the local computer.", true);
    std::error_code ec;
    if (fs::exists(local, ec) && !a.value("overwrite", false))
        return TextContent("Local file already exists: " + U8(local) + " (pass overwrite=true to replace it)", true);
    if (local.has_parent_path()) fs::create_directories(local.parent_path(), ec);
    fs::path tmp = local; tmp += ".rcpart";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return TextContent("Cannot write local file: " + U8(local), true);
    uint64_t offset = 0, size = 0, length = kTransferChunk;
    std::string err, remotePath = remote;
    for (;;) {
        json r;
        if (!g_targets.Call(machine, "read_chunk", { {"path", remote}, {"offset", offset}, {"length", length} }, 300, r, err)) {
            if (length > 64 * 1024) { length /= 4; continue; }   // slow or size-limited relay: smaller pieces
            f.close(); fs::remove(tmp, ec); return TextContent(err, true);
        }
        if (r.value("isError", false)) { f.close(); fs::remove(tmp, ec); return ToMcp(r); }
        std::string data;
        Base64Decode(r.value("data", std::string()), data);
        f.write(data.data(), (std::streamsize)data.size());
        offset += data.size();
        size = r.value("size", 0ULL);
        remotePath = r.value("path", remote);
        if (r.value("eof", true) || data.empty()) break;
    }
    f.close();
    fs::rename(tmp, local, ec);
    if (ec) { fs::remove(local, ec); fs::rename(tmp, local, ec); }
    if (ec) return TextContent("Could not move the downloaded file into place: " + ec.message(), true);
    return TextContent("Copied " + remotePath + " -> " + U8(local) + " (" + HumanSize(size) + ")", false);
}

int TimeoutFor(const std::string& tool, const json& a) {
    if (tool == "run_command") return std::min(a.value("timeout_seconds", 120), 3600) + 60;
    if (tool == "read_process_output") return std::min(a.value("wait_seconds", 0), 600) + 60;
    if (tool == "grep" || tool == "glob") return 600;
    return 180;
}

json CallTool(const std::string& name, json args) {
    if (name == "connect") {
        std::string desc, err;
        if (!g_targets.Connect(args.value("address", std::string()), args.value("id", std::string()), desc, err)) return TextContent(err, true);
        return TextContent(desc, false);
    }
    if (name == "disconnect") {
        std::string err;
        if (!g_targets.Disconnect(args.value("machine", std::string()), err)) return TextContent(err, true);
        return TextContent("Disconnected.", false);
    }
    if (name == "list_machines") return TextContent(g_targets.Describe(), false);
    if (name == "push_file") return PushFile(args);
    if (name == "pull_file") return PullFile(args);

    static const std::set<std::string> kRemote = { "run_command", "start_process", "read_process_output", "kill_process",
        "list_processes", "read_file", "write_file", "edit_file", "list_dir", "glob", "grep", "system_info", "screenshot" };
    if (!kRemote.count(name)) return TextContent("Unknown tool: " + name, true);
    std::string machine = args.value("machine", "");
    args.erase("machine");
    json r; std::string err;
    if (!g_targets.Call(machine, name, args, TimeoutFor(name, args), r, err)) return TextContent(err, true);
    return ToMcp(r);
}

json RpcError(const json& id, int code, const std::string& msg) {
    return { {"jsonrpc", "2.0"}, {"id", id}, {"error", { {"code", code}, {"message", msg} }} };
}

} // namespace

json HandleRpc(const json& msg) {
    if (!msg.is_object() || !msg.contains("method")) return RpcError(nullptr, -32600, "Invalid request");
    if (!msg.contains("id")) return json();   // notification
    std::string method = msg["method"].get<std::string>();
    json id = msg["id"];
    json params = msg.value("params", json::object());

    if (method == "initialize") {
        static const std::set<std::string> kSupported = { "2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25" };
        std::string requested = params.value("protocolVersion", std::string("2025-06-18"));
        std::string version = kSupported.count(requested) ? requested : "2025-06-18";
        return { {"jsonrpc", "2.0"}, {"id", id}, {"result", {
            {"protocolVersion", version},
            {"capabilities", { {"tools", { {"listChanged", false} }} }},
            {"serverInfo", { {"name", "telehands"}, {"version", kVersion} }},
            {"instructions", kInstructions} }} };
    }
    if (method == "ping") return { {"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()} };
    if (method == "tools/list") return { {"jsonrpc", "2.0"}, {"id", id}, {"result", { {"tools", ToolList()} }} };
    if (method == "tools/call") {
        std::string name = params.value("name", "");
        json args = params.value("arguments", json::object());
        if (!args.is_object()) args = json::object();
        Log("AI -> " + name);
        json result;
        try { result = CallTool(name, args); }
        catch (const std::exception& e) { result = TextContent(std::string("Invalid arguments: ") + e.what(), true); }
        return { {"jsonrpc", "2.0"}, {"id", id}, {"result", result} };
    }
    if (method == "resources/list") return { {"jsonrpc", "2.0"}, {"id", id}, {"result", { {"resources", json::array()} }} };
    if (method == "prompts/list") return { {"jsonrpc", "2.0"}, {"id", id}, {"result", { {"prompts", json::array()} }} };
    return RpcError(id, -32601, "Method not found: " + method);
}

void ShutdownTargets() { g_targets.DisconnectAll(); }

} // namespace rc

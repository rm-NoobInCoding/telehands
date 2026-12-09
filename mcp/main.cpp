// rc-mcp: the MCP server your AI agent (Claude Code, Codex, OpenClaw, ...) starts over stdio.
// It connects to rc-agent on the target machines with the ID (and address) the user reads off the target.
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <signal.h>
#include <unistd.h>
#endif
#include "tools.h"
#include "config.h"
#include "../common/log.h"
#include "../common/net.h"
#include "../common/util.h"
#include "../common/crypto.h"
#include "../common/protocol.h"
#include <iostream>
#include <thread>
#include <mutex>
#include <atomic>

using namespace rc;

namespace {

std::mutex g_outMu;

void WriteLine(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_outMu);
    fwrite(line.data(), 1, line.size(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

bool StdinIsTerminal() {
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0;
#else
    return isatty(0) != 0;
#endif
}

int Serve() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    LogStream() = &std::cerr;   // stdout belongs to the MCP protocol
    if (StdinIsTerminal())
        std::cerr << "rc-mcp " << kVersion << " is an MCP server: your AI agent starts it and talks JSON-RPC on stdin/stdout.\n"
                     "Run `rc-mcp config` to see how to add it to Claude Code, Codex, OpenClaw and others.\n";
    std::atomic<int> active{ 0 };
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (Trim(line).empty()) continue;
        ++active;
        // Concurrent: clients run several tool calls at once, and a long command must not block the others.
        std::thread([line, &active] {
            json msg = json::parse(line, nullptr, false);
            json out;
            if (msg.is_discarded()) out = { {"jsonrpc", "2.0"}, {"id", nullptr}, {"error", { {"code", -32700}, {"message", "Parse error"} }} };
            else if (msg.is_array()) {
                out = json::array();
                for (auto& m : msg) { json r = HandleRpc(m); if (!r.is_null()) out.push_back(r); }
                if (out.empty()) out = json();
            } else out = HandleRpc(msg);
            if (!out.is_null()) WriteLine(out.dump(-1, ' ', false, json::error_handler_t::replace));
            --active;
        }).detach();
    }
    for (int i = 0; i < 100 && active > 0; ++i) SleepMs(50);
    ShutdownTargets();   // the client went away: tell the agents
    return 0;
}

int Main(const std::vector<std::string>& args) {
    if (!CryptoInit() || !NetInit()) { std::cerr << "initialisation failed\n"; return 1; }
    if (!args.empty() && args[0] == "config") return PrintClientConfig(SelfExePath());
    if (!args.empty() && (args[0] == "-h" || args[0] == "--help" || args[0] == "/?")) {
        std::cout << "rc-mcp " << kVersion << " - Telehands MCP server\n\n"
                     "  rc-mcp           run the MCP server on stdin/stdout (what AI agents start)\n"
                     "  rc-mcp config    show how to add it to Claude Code, Codex, OpenClaw, ...\n";
        return 0;
    }
    return Serve();
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(Narrow(argv[i]));
    return Main(args);
}
#else
int main(int argc, char** argv) { return Main(std::vector<std::string>(argv + 1, argv + argc)); }
#endif

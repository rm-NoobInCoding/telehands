// rc-agent: runs on the target machine (Windows or Linux). Shows a numeric ID (and an address when needed);
// the AI agent on the user's PC connects to it through the rc-mcp MCP server.
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#endif
#include "server.h"
#include "network.h"
#include "tunnel.h"
#include "tools.h"
#include "process.h"
#include "firewall.h"
#include "../common/log.h"
#include "../common/net.h"
#include "../common/util.h"
#include "../common/crypto.h"
#include "../common/protocol.h"
#include "../common/transport.h"
#include <iostream>
#include <thread>
#include <atomic>
#include <memory>

namespace fs = std::filesystem;
using namespace rc;

namespace {

std::atomic<bool> g_stop{ false };
bool g_manageFirewall = true;   // --no-firewall turns it off

[[noreturn]] void Shutdown() {
    g_stop = true;
    ToolsShutdown();   // kill background processes started by the AI
    FirewallCleanup();   // remove the temporary firewall rules (Linux)
    Log("Stopped. The AI agent can no longer reach this machine.");
    std::cout.flush();
    std::_Exit(0);     // relay helpers (ssh) die with us (job object / parent-death signal)
}

#ifdef _WIN32
BOOL WINAPI CtrlHandler(DWORD) { Shutdown(); }
void PlatformInit() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    using Fn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);   // physical pixels for screenshots
    if (auto fn = (Fn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    else SetProcessDPIAware();
    SetConsoleCtrlHandler(CtrlHandler, TRUE);
    SetConsoleTitleW(L"Telehands agent - close this window to disconnect");
}
bool Interactive() { return _isatty(_fileno(stdin)) != 0; }
#else
sigset_t g_stopSignals;
void PlatformInit() {
    // Block the stop signals in every thread; one thread waits for them with sigwait and shuts down cleanly.
    sigemptyset(&g_stopSignals);
    sigaddset(&g_stopSignals, SIGINT);
    sigaddset(&g_stopSignals, SIGTERM);
    sigaddset(&g_stopSignals, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &g_stopSignals, nullptr);
    signal(SIGPIPE, SIG_IGN);
    std::thread([] { int sig = 0; sigwait(&g_stopSignals, &sig); Shutdown(); }).detach();
    if (isatty(1)) std::cout << "\033]0;Telehands agent\007" << std::flush;   // terminal title
}
bool Interactive() { return isatty(0) != 0; }
#endif

std::string OsName() {
#ifdef _WIN32
    return "windows";
#else
    return "linux";
#endif
}

std::string NewId() {
    std::string id;
    for (int i = 0; i < kIdDigits; ++i) id += char('0' + RandomUniform(10));
    return id;
}

std::string FormatId(const std::string& id) { return id.substr(0, 3) + " " + id.substr(3, 3) + " " + id.substr(6); }

void Usage() {
    std::cout <<
        "rc-agent " << kVersion << " - lets an AI agent on another PC work on this machine (Telehands)\n\n"
        "Usage: rc-agent [--lan | --internet | --relay] [--bore HOST[:PORT]] [--port N] [--name NAME] [--cwd DIR]\n"
        "                [--no-firewall]\n\n"
        "  --lan        1) local network: the AI agent finds this machine by its ID\n"
        "  --internet   2) internet: direct address if this machine is reachable, otherwise a free relay\n"
        "  --relay      3) internet through a free relay (localhost.run, then bore.pub); works behind any NAT\n"
        "  --bore HOST  try this bore server first (your own `bore server`, e.g. my-vps.example.com)\n"
        "  --port N     TCP port to listen on (default " << kDefaultPort << ", the next free one is used if taken)\n"
        "  --name NAME  machine name shown to the AI agent (default: host name)\n"
        "  --cwd DIR    directory relative paths resolve against (default: current directory)\n"
        "  --no-firewall  leave this machine's firewall alone (by default rc-agent lets its own connections through:\n"
        "               Windows: a rule for rc-agent.exe; Linux: temporary firewalld/iptables rules, needs root or sudo)\n"
        "Without a mode option you are asked.\n";
}

int AskMode() {
    std::cout <<
        "How will the AI agent reach this machine?\n\n"
        "  1) Local network   - same Wi-Fi / LAN as the AI agent's PC\n"
        "  2) Internet        - from anywhere (uses this machine's public IP if it is reachable,\n"
        "                       otherwise a free relay: localhost.run or bore.pub)\n"
        "  3) Internet via a free relay - skip the IP check (works behind any router/firewall)\n\n";
    for (;;) {
        std::cout << "Choose 1, 2 or 3 [2]: " << std::flush;
        std::string line;
        if (!std::getline(std::cin, line)) return 2;
        line = Trim(line);
        if (line.empty()) return 2;
        if (line == "1" || line == "2" || line == "3") return line[0] - '0';
    }
}

void ShowReady(const std::string& instruction, const std::string& extra, const std::string& user) {
    std::string bar(66, '=');
    std::cout << "\n" << bar << "\n"
              << "  Ready. Tell your AI agent:\n\n"
              << "      " << instruction << "\n\n";
    if (!extra.empty()) std::cout << "  " << extra << "\n\n";
    std::cout << "  Whoever has these details can run commands and change files on this\n"
              << "  machine as " << user << " while this window is open. Ctrl+C / close it to stop.\n"
              << bar << "\n\nActivity:\n" << std::endl;
}

// Why the public address `ip` did not reach us, and what would make it work.
std::string NotReachableText(const std::string& ip, bool seenFromOutside, int port) {
    const std::string p = std::to_string(port), lan = DefaultRouteIPv4();
    const std::string firewall = " (a firewall may block TCP port " + p + ": the hosting provider's, or this machine's if rc-agent "
                                 "could not open it).";
    if (!seenFromOutside)   // a public address on one of our interfaces
        return "Public address " + ip + " of this machine could not be reached from outside" + firewall;
    std::string s = "Public IP " + ip + " does not reach this machine";
    if (RunningInWsl() && !IsPublicIPv4(lan) && lan.rfind("172.", 0) == 0)   // WSL's NAT network is in 172.16/12
        return s + ": under WSL's default NAT networking, connections from outside reach Windows, not this Linux. "
                   "Run rc-agent.exe on Windows instead, or switch WSL to mirrored networking.";
    if (!lan.empty() && !IsPublicIPv4(lan))
        return s + ": it belongs to the router (or the provider), and this machine is " + lan + " behind it. "
                   "For a direct connection, forward TCP port " + p + " on the router to " + lan + ":" + p + ".";
    return s + firewall;
}

// Listens on all interfaces, first letting the connections through this machine's own firewall (unless --no-firewall).
bool ListenOnAll(AgentServer& server, int& port, int udpPort, std::string& err) {
    const bool allowed = g_manageFirewall && FirewallAllowProgram();   // Windows: before listening, so Windows doesn't ask
#ifdef _WIN32
    if (!allowed) std::cout << "If Windows asks whether rc-agent may use the network, allow it on Private and Public networks.\n";
#else
    (void)allowed;
#endif
    if (!server.Listen("0.0.0.0", port, err)) return false;
    if (g_manageFirewall) FirewallAllowPorts(port, udpPort);   // Linux: the port actually used
    return true;
}

// Tries the relays in order until one gives a public address.
std::unique_ptr<Tunnel> StartRelay(int port, const std::string& boreServer, std::string& address) {
    std::vector<std::unique_ptr<Tunnel>> relays;
    if (!boreServer.empty()) relays.push_back(MakeBoreTunnel(boreServer));
    relays.push_back(MakeLocalhostRunTunnel());
    relays.push_back(MakeBoreTunnel("bore.pub"));
    for (auto& t : relays) {
        if (g_stop) break;
        Log("Connecting to relay " + t->Name() + "...");
        std::string err;
        address = t->Start(port, err);
        if (address.empty()) { Log("  " + t->Name() + " unavailable: " + err); continue; }
        if (!ProbePublicAddress(address))
            Log("  (could not reach " + address + " from this machine itself; it usually still works from elsewhere)");
        return std::move(t);
    }
    return nullptr;
}
int Run(const std::vector<std::string>& args) {
    PlatformInit();
    if (!CryptoInit() || !NetInit()) { std::cerr << "initialisation failed\n"; return 1; }

    int mode = 0, port = kDefaultPort;
    std::string name, boreServer;
    fs::path cwd = fs::current_path();
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--lan" || a == "1") mode = 1;
        else if (a == "--internet" || a == "2") mode = 2;
        else if (a == "--relay" || a == "--tunnel" || a == "3") mode = 3;
        else if (a == "--bore" && i + 1 < args.size()) { boreServer = args[++i]; }
        else if (a == "--port" && i + 1 < args.size()) port = std::stoi(args[++i]);
        else if (a == "--name" && i + 1 < args.size()) name = args[++i];
        else if (a == "--cwd" && i + 1 < args.size()) cwd = FromU8(args[++i]);
        else if (a == "--no-firewall") g_manageFirewall = false;
        else if (a == "-h" || a == "--help" || a == "/?") { Usage(); return 0; }
        else { std::cerr << "Unknown option: " << a << "\n\n"; Usage(); return 2; }
    }
    std::error_code ec;
    cwd = fs::absolute(cwd, ec);
    ToolsInit(cwd);

    const std::string user = UserName();
    std::cout << "Telehands agent " << kVersion << "  -  " << OsDescription() << ", user " << user << "\n\n";
    if (mode == 0) mode = Interactive() ? AskMode() : 2;

    const std::string id = NewId();
    json info = { {"name", name.empty() ? HostName() : name}, {"computer", HostName()}, {"user", user}, {"os", OsName()},
                  {"os_name", OsDescription()}, {"cwd", U8(cwd)}, {"version", kVersion}, {"pid", ProcessId()},
                  {"default_shell", DefaultShell()}, {"shells", ShellList()} };
    const std::string agentTag = RandomToken(9);   // lets the client de-duplicate discovery replies

    auto server = std::make_unique<AgentServer>(id, info);
    std::unique_ptr<Tunnel> relay;
    std::string relayAddress, err;

    if (mode == 1) {
        if (!ListenOnAll(*server, port, kDiscoveryPort, err)) { std::cerr << err << "\n"; return 1; }
        server->Start();
        std::thread([&info, port, agentTag] {
            std::string derr;
            json payload = { {"port", port}, {"name", info["name"]}, {"os", info["os"]}, {"agent", agentTag} };
            if (!RunDiscoveryResponder([&] { return payload.dump(); }, g_stop, derr))
                Log("! Local network discovery unavailable: " + derr + ". Give the AI agent the address below.");
        }).detach();
        std::string addrs;
        for (auto& i : LocalIPv4()) addrs += (addrs.empty() ? "" : "  or  ") + i.ip + ":" + std::to_string(port);
        ShowReady("Connect to Telehands ID " + FormatId(id),
                  "If it cannot find this machine, also give it the address: " + (addrs.empty() ? "(no network)" : addrs), user);
    } else {
        std::string direct;
        if (mode == 2) {
            std::cout << "Checking whether this machine can be reached directly from the internet..." << std::endl;
            const PublicIp pub = FindPublicIPv4();
            const bool proxied = !pub.proxyIp.empty();
            if (proxied)
                Log("Internet traffic goes through the proxy " + pub.proxy + ", which the internet sees as " + pub.proxyIp + ". " +
                    (pub.ip.empty() ? "Without it this machine cannot reach the internet." : "This machine's own public IP is " + pub.ip + "."));
            // Addresses to try: the one the internet sees from us without the proxy, then public addresses on our own
            // interfaces (a server whose traffic leaves through another address, or only through the proxy).
            std::vector<std::string> candidates;
            if (!pub.ip.empty()) candidates.push_back(pub.ip);
            for (auto& i : LocalIPv4()) if (i.ip != pub.ip && IsPublicIPv4(i.ip)) candidates.push_back(i.ip);
            if (candidates.empty()) Log("Could not determine the public IP (" + pub.error + ")");
            else {
                if (!ListenOnAll(*server, port, 0, err)) { std::cerr << err << "\n"; return 1; }
                server->Start();
                auto reachable = [&](const std::string& ip) {
                    if (ip == pub.ip && IsLocalAddress(ip)) return true;   // the internet sees an address of our own: no NAT
                    // Through the proxy the check comes from outside, which is the real test: many routers cannot
                    // connect from the inside to their own public address even when the port is forwarded.
                    if (proxied && ProbeOwnServer(ip, port, HttpRoute::Proxy)) return true;
                    // From this machine itself. For an address on our own interfaces that proves nothing.
                    return ip == pub.ip && ProbeOwnServer(ip, port, HttpRoute::Direct);
                };
                for (auto& ip : candidates) if (reachable(ip)) { direct = ip + ":" + std::to_string(port); break; }
                if (direct.empty()) {
                    Log(NotReachableText(pub.ip.empty() ? candidates[0] : pub.ip, !pub.ip.empty(), port) + " Using a relay instead.");
                    server->Stop();
                    FirewallCleanup();   // the relay reaches us on 127.0.0.1: no open port needed
                    server = std::make_unique<AgentServer>(id, info);
                }
            }
        }
        if (!direct.empty()) {
            ShowReady("Connect to Telehands at " + direct + ", ID " + FormatId(id), "", user);
        } else {
            port = kDefaultPort;
            if (!server->Listen("127.0.0.1", port, err)) { std::cerr << err << "\n"; return 1; }   // only the relay reaches it
            server->Start();
            relay = StartRelay(port, boreServer, relayAddress);
            if (!relay) {
                std::cerr << "\nNo relay is reachable from this network. Use option 1 on a local network, or run your own\n"
                             "bore server somewhere reachable and start rc-agent with --bore <host>.\n";
                if (Interactive()) { std::cout << "Press Enter to exit."; std::string l; std::getline(std::cin, l); }
                return 1;
            }
            ShowReady("Connect to Telehands at " + relayAddress + ", ID " + FormatId(id), "", user);
        }
    }

    // Keep the relay up. It counts as down when its process/connection ends, or when the public address stops
    // answering 3 checks in a row (a relay can drop the route while its connection stays open).
    // Reconnecting gives a new address, so it is shown again.
    int failedChecks = 0;
    auto nextCheck = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!g_stop) {
        SleepMs(1000);
        if (!relay || g_stop) continue;
        bool down = !relay->Alive();
        if (!down && std::chrono::steady_clock::now() >= nextCheck) {
            // Only a definite "route gone" answer from the relay counts; a timeout can just mean a busy, slow link,
            // and reconnecting would needlessly change the address.
            Probe p = ProbePublicAddressEx(relayAddress);
            failedChecks = p == Probe::Down ? failedChecks + 1 : (p == Probe::Ok ? 0 : failedChecks);
            nextCheck = std::chrono::steady_clock::now() + std::chrono::seconds(failedChecks ? 20 : 60);
            down = failedChecks >= 3;
        }
        if (!down) continue;
        Log("! The relay stopped working; reconnecting...");
        relay->Stop();
        relay.reset();
        failedChecks = 0;
        while (!g_stop) {
            relay = StartRelay(port, boreServer, relayAddress);
            if (relay) break;
            Log("No relay reachable; retrying in 30 s");
            SleepMs(30000);
        }
        nextCheck = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        if (relay) ShowReady("Connect to Telehands at " + relayAddress + ", ID " + FormatId(id),
                             "The address CHANGED - give your AI agent this new one (the ID stays the same).", user);
    }
    return 0;
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(Narrow(argv[i]));
    return Run(args);
}
#else
int main(int argc, char** argv) { return Run(std::vector<std::string>(argv + 1, argv + argc)); }
#endif

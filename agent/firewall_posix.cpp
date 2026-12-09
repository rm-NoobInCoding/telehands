#include "firewall.h"
#include "../common/log.h"
#include "../common/util.h"
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <chrono>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace rc {

namespace {

using Argv = std::vector<std::string>;

std::mutex g_mu;
std::vector<Argv> g_undo;   // commands that remove the rules we added
Argv g_sudo;                // {} when root, {"/usr/bin/sudo", "-n"} with passwordless sudo

// Absolute path of a tool; the sbin directories are often missing from a normal user's PATH.
std::string Tool(const char* name) {
    for (const char* dir : { "/usr/sbin/", "/sbin/", "/usr/bin/", "/bin/", "/usr/local/sbin/", "/usr/local/bin/" }) {
        std::string p = std::string(dir) + name;
        if (access(p.c_str(), X_OK) == 0) return p;
    }
    return FindOnPath(name).string();
}

// Runs argv without a shell (output merged); returns the exit code, -1 if it could not run or timed out.
int Run(const Argv& args, std::string& out, int timeoutMs = 20000) {
    out.clear();
    int fds[2];
    if (args.empty() || pipe2(fds, O_CLOEXEC) != 0) return -1;
    std::vector<char*> argv;
    for (auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {   // only async-signal-safe calls from here on
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, 0);
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        sigset_t all;
        sigfillset(&all);
        sigprocmask(SIG_UNBLOCK, &all, nullptr);   // the agent blocks its stop signals in every thread
        signal(SIGPIPE, SIG_DFL);
        execv(argv[0], argv.data());
        _exit(127);
    }
    close(fds[1]);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    char buf[4096];
    bool timedOut = false;
    for (;;) {
        int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) { timedOut = true; break; }
        pollfd p{ fds[0], POLLIN, 0 };
        if (poll(&p, 1, left) <= 0) continue;
        ssize_t n = read(fds[0], buf, sizeof(buf));
        if (n <= 0) break;
        if (out.size() < 1 << 20) out.append(buf, (size_t)n);
    }
    close(fds[0]);
    if (timedOut) kill(pid, SIGKILL);
    int st = 0;
    waitpid(pid, &st, 0);
    return !timedOut && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int RunPriv(const Argv& args, std::string& out) {
    Argv full = g_sudo;
    full.insert(full.end(), args.begin(), args.end());
    return Run(full, out);
}

// Root, or sudo that works without a password.
bool GetPrivilege() {
    if (geteuid() == 0) { g_sudo.clear(); return true; }
    std::string sudo = Tool("sudo"), out;
    if (!sudo.empty() && Run({ sudo, "-n", "true" }, out) == 0) { g_sudo = { sudo, "-n" }; return true; }
    return false;
}

struct PortSpec { int port; const char* proto; };   // proto: "tcp" or "udp"

std::string Describe(const std::vector<PortSpec>& ports) {
    std::string s;
    for (auto& p : ports)
        s += (s.empty() ? "" : " and ") + std::string(std::string(p.proto) == "udp" ? "UDP" : "TCP") + " port " + std::to_string(p.port);
    return s;
}

// firewalld: runtime-only rules, gone on reload/reboot even if we could not remove them.
bool OpenFirewalld(const std::string& cmd, const std::vector<PortSpec>& ports) {
    std::vector<PortSpec> opened;
    for (auto& p : ports) {
        std::string spec = std::to_string(p.port) + "/" + p.proto, out;
        if (RunPriv({ cmd, "--query-port=" + spec }, out) == 0) continue;   // already open
        if (RunPriv({ cmd, "--add-port=" + spec }, out) != 0) {
            Log("! Could not open " + spec + " in firewalld: " + Trim(out));
            return false;
        }
        std::lock_guard<std::mutex> lk(g_mu);
        g_undo.push_back({ cmd, "--remove-port=" + spec });
        opened.push_back(p);
    }
    if (!opened.empty()) Log("Opened " + Describe(opened) + " in firewalld until rc-agent stops.");
    return true;
}

// iptables (also what ufw uses): an ACCEPT rule at the top of INPUT, not saved, removed when we stop.
bool OpenIptables(const std::string& cmd, const std::vector<PortSpec>& ports) {
    std::string out;
    if (RunPriv({ cmd, "-w", "-S", "INPUT" }, out) != 0) { Log("! Could not read the iptables rules: " + Trim(out)); return false; }
    bool filtering = false;   // anything besides "-P INPUT ACCEPT"?
    size_t start = 0;
    while (start < out.size()) {
        size_t end = out.find('\n', start);
        std::string line = Trim(out.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (!line.empty() && line != "-P INPUT ACCEPT") filtering = true;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (!filtering) return true;   // INPUT accepts everything: nothing to open
    std::vector<PortSpec> opened;
    for (auto& p : ports) {
        Argv match = { "-p", p.proto, "--dport", std::to_string(p.port) };
        Argv plain = { cmd, "-w", "-C", "INPUT" };
        plain.insert(plain.end(), match.begin(), match.end());
        plain.insert(plain.end(), { "-j", "ACCEPT" });
        if (RunPriv(plain, out) == 0) continue;   // the user already allows it
        Argv rule = match;
        rule.insert(rule.end(), { "-m", "comment", "--comment", "Telehands agent", "-j", "ACCEPT" });
        Argv add = { cmd, "-w", "-I", "INPUT", "1" };
        add.insert(add.end(), rule.begin(), rule.end());
        if (RunPriv(add, out) != 0) {   // no comment module: same rule without the comment
            rule = match;
            rule.insert(rule.end(), { "-j", "ACCEPT" });
            add = { cmd, "-w", "-I", "INPUT", "1" };
            add.insert(add.end(), rule.begin(), rule.end());
            if (RunPriv(add, out) != 0) { Log("! Could not add an iptables rule: " + Trim(out)); return false; }
        }
        Argv del = { cmd, "-w", "-D", "INPUT" };
        del.insert(del.end(), rule.begin(), rule.end());
        std::lock_guard<std::mutex> lk(g_mu);
        g_undo.push_back(del);
        opened.push_back(p);
    }
    if (!opened.empty()) Log("Opened " + Describe(opened) + " in the firewall (iptables) until rc-agent stops.");
    return true;
}

// Without root we can still tell whether ufw or firewalld is switched on, and say what to run.
std::string ActiveFirewallHint(const std::vector<PortSpec>& ports) {
    std::string out, ufwCmds, fwdCmds;
    for (auto& p : ports) {
        std::string spec = std::to_string(p.port) + "/" + p.proto;
        ufwCmds += (ufwCmds.empty() ? "" : " && ") + std::string("sudo ufw allow ") + spec;
        fwdCmds += (fwdCmds.empty() ? "" : " && ") + std::string("sudo firewall-cmd --add-port=") + spec;
    }
    std::ifstream ufw("/etc/ufw/ufw.conf");
    std::string line;
    while (std::getline(ufw, line)) if (Trim(line) == "ENABLED=yes") return "ufw is on: run  " + ufwCmds;
    std::string fwd = Tool("firewall-cmd");
    if (!fwd.empty() && Run({ fwd, "--state" }, out) == 0 && Trim(out) == "running") return "firewalld is on: run  " + fwdCmds;
    return {};
}

} // namespace

bool FirewallAllowProgram() { return true; }

void FirewallAllowPorts(int tcpPort, int udpPort) {
    std::vector<PortSpec> ports{ { tcpPort, "tcp" } };
    if (udpPort > 0) ports.push_back({ udpPort, "udp" });
    if (!GetPrivilege()) {
        std::string hint = ActiveFirewallHint(ports);
        if (!hint.empty())
            Log("! A firewall may block the AI agent (" + hint + "), or start rc-agent with sudo to let it open the port itself.");
        return;
    }
    std::string out, fwd = Tool("firewall-cmd"), ipt = Tool("iptables");
    if (!fwd.empty() && RunPriv({ fwd, "--state" }, out) == 0 && Trim(out) == "running") { OpenFirewalld(fwd, ports); return; }
    if (!ipt.empty()) OpenIptables(ipt, ports);
}

void FirewallCleanup() {
    std::vector<Argv> undo;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        undo.swap(g_undo);
    }
    std::string out;
    for (auto& cmd : undo) RunPriv(cmd, out);
}

} // namespace rc

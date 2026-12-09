#include "process.h"
#include "../common/util.h"
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <cerrno>
#include <cstring>
#include <thread>
#include <vector>
#include <chrono>

extern char** environ;

namespace fs = std::filesystem;

namespace rc {

namespace {

class PosixChild : public Child {
public:
    pid_t pid = -1;
    int fd = -1;
    bool exited = false, killOnDestroy = false;
    int code = 0;

    ~PosixChild() override {
        if (fd >= 0) close(fd);
        if (exited || pid <= 0) return;
        if (killOnDestroy) { KillTree(); WaitExit(2000); }
        if (!exited) { pid_t p = pid; std::thread([p] { int st; waitpid(p, &st, 0); }).detach(); }   // reap later
    }

    void Pump(const std::function<void(const char*, size_t)>& sink, const std::atomic<bool>& stop) override {
        char buf[16384];
        while (!stop) {
            pollfd p{ fd, POLLIN, 0 };
            int r = poll(&p, 1, 100);
            if (r < 0) { if (errno == EINTR) continue; return; }
            if (r == 0) continue;
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; return; }
            if (n == 0) return;   // EOF: every writer closed
            sink(buf, (size_t)n);
        }
    }

    bool WaitExit(int timeoutMs) override {
        if (exited) return true;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            int st = 0;
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid) {
                exited = true;
                code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
                return true;
            }
            if (r < 0 && errno != EINTR) { exited = true; code = -1; return true; }
            if (timeoutMs >= 0 && std::chrono::steady_clock::now() >= deadline) return false;
            usleep(20000);
        }
    }

    void KillTree() override {
        if (pid > 0) { kill(-pid, SIGKILL); kill(pid, SIGKILL); }   // the child leads its own process group (setsid)
    }
    int ExitCode() override { return code; }
    long Pid() override { return (long)pid; }
};

std::string ResolveShell(const std::string& name) { return U8(FindOnPath(name)); }

} // namespace

std::string DefaultShell() { return ResolveShell("bash").empty() ? "sh" : "bash"; }

std::string ShellList() {
    std::string out;
    for (const char* s : { "bash", "sh", "zsh", "pwsh" })
        if (!ResolveShell(s).empty()) out += std::string(out.empty() ? "" : ", ") + s;
    return out;
}

std::unique_ptr<Child> StartShell(const std::string& shellIn, const std::string& command, const fs::path& cwd,
                                  bool killOnDestroy, std::string& err, std::string& shellUsed) {
    std::string sh = ToLowerAscii(shellIn.empty() ? DefaultShell() : shellIn);
    if (sh == "powershell") sh = "pwsh";
    if (sh == "cmd") { err = "cmd is Windows-only; this machine is Linux (available shells: " + ShellList() + ")"; return nullptr; }
    std::string exe = ResolveShell(sh);
    if (exe.empty()) { err = "Shell \"" + sh + "\" is not installed (available: " + ShellList() + ")"; return nullptr; }
    shellUsed = sh;

    std::vector<std::string> args;
    if (sh == "pwsh") args = { exe, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command };
    else args = { exe, "-c", command };

    // environment: inherit, plus settings that keep tools from waiting for a terminal
    std::vector<std::string> env;
    for (char** e = environ; *e; ++e) {
        std::string kv = *e;
        for (const char* k : { "PAGER=", "GIT_PAGER=", "TERM=", "DEBIAN_FRONTEND=" }) if (kv.rfind(k, 0) == 0) { kv.clear(); break; }
        if (!kv.empty()) env.push_back(kv);
    }
    env.push_back("PAGER=cat"); env.push_back("GIT_PAGER=cat"); env.push_back("TERM=dumb"); env.push_back("DEBIAN_FRONTEND=noninteractive");

    // prepare everything before fork: only async-signal-safe calls in the child
    std::vector<char*> argv, envp;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);
    std::string dir = cwd.string();

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) { err = "pipe: " + SysErrorText(); return nullptr; }
    pid_t pid = fork();
    if (pid < 0) { err = "fork: " + SysErrorText(); close(fds[0]); close(fds[1]); return nullptr; }
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, 0);
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        if (chdir(dir.c_str()) != 0) { const char m[] = "rc-agent: cannot chdir to working directory\n"; (void)!write(2, m, sizeof(m) - 1); _exit(126); }
        signal(SIGPIPE, SIG_DFL);
        execve(argv[0], argv.data(), envp.data());
        const char m[] = "rc-agent: exec failed\n";
        (void)!write(2, m, sizeof(m) - 1);
        _exit(127);
    }
    close(fds[1]);
    auto c = std::make_unique<PosixChild>();
    c->pid = pid;
    c->fd = fds[0];
    c->killOnDestroy = killOnDestroy;
    return c;
}

} // namespace rc

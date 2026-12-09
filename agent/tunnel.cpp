#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#endif
#include "tunnel.h"
#include "../common/log.h"
#include "../common/net.h"
#include "../common/util.h"
#include <nlohmann/json.hpp>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <regex>
#include <functional>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace rc {

namespace {

fs::path CacheDir() {
#ifdef _WIN32
    fs::path d = FromU8(EnvVar("LOCALAPPDATA")) / "Telehands";
#else
    std::string xdg = EnvVar("XDG_CACHE_HOME");
    fs::path d = xdg.empty() ? fs::path(EnvVar("HOME")) / ".cache" / "telehands" : fs::path(xdg) / "telehands";
#endif
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

// ---------------------------------------------------------------- child process with line output
// Runs a program with stdout+stderr piped to onLine. The child dies with the agent
// (Windows: job object; Linux: parent-death signal). stdin stays open (some services stop on EOF).
class Watched {
public:
    std::atomic<bool> alive{ false };
    ~Watched() { Kill(); }

    bool Start(const std::vector<std::string>& args, std::function<void(const std::string&)> onLine, std::string& err) {
#ifdef _WIN32
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE outR, outW, inR, inW;
        if (!CreatePipe(&outR, &outW, &sa, 0) || !CreatePipe(&inR, &inW, &sa, 0)) { err = "CreatePipe failed"; return false; }
        SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof(li));
        std::wstring cmd;
        for (auto& a : args) cmd += (cmd.empty() ? L"" : L" ") + std::wstring(L"\"") + Widen(a) + L"\"";
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = outW; si.hStdError = outW; si.hStdInput = inR;
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);
        CloseHandle(outW); CloseHandle(inR);
        if (!ok) { err = "cannot start " + args[0] + ": " + SysErrorText(); CloseHandle(outR); CloseHandle(inW); return false; }
        AssignProcessToJobObject(job_, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        proc_ = pi.hProcess;
        stdin_ = inW;
        alive = true;
        reader_ = std::thread([this, outR, onLine] {
            ReadLines([outR](char* b, size_t n) -> long { DWORD got = 0; return ReadFile(outR, b, (DWORD)n, &got, nullptr) ? (long)got : -1; }, onLine);
            CloseHandle(outR);
            WaitForSingleObject(proc_, 5000);
            alive = false;
        });
#else
        int out[2], in[2];
        if (pipe2(out, O_CLOEXEC) != 0 || pipe2(in, O_CLOEXEC) != 0) { err = "pipe failed"; return false; }
        std::vector<std::string> a = args;
        std::vector<char*> argv;
        for (auto& s : a) argv.push_back(s.data());
        argv.push_back(nullptr);
        pid_t parent = getpid();
        pid_t pid = fork();
        if (pid < 0) { err = "fork failed"; return false; }
        if (pid == 0) {
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (getppid() != parent) _exit(1);
            setsid();   // no controlling terminal: ssh must not prompt
            dup2(in[0], 0); dup2(out[1], 1); dup2(out[1], 2);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        close(out[1]); close(in[0]);
        pid_ = pid;
        stdinFd_ = in[1];
        alive = true;
        int rd = out[0];
        reader_ = std::thread([this, rd, onLine] {
            ReadLines([rd](char* b, size_t n) -> long { return (long)read(rd, b, n); }, onLine);
            close(rd);
            int st; waitpid(pid_, &st, 0);
            alive = false;
        });
#endif
        return true;
    }

    void Kill() {
#ifdef _WIN32
        if (job_) TerminateJobObject(job_, 1);
#else
        if (pid_ > 0 && alive) kill(pid_, SIGTERM);
#endif
        if (reader_.joinable()) reader_.join();
#ifdef _WIN32
        if (stdin_) { CloseHandle(stdin_); stdin_ = nullptr; }
        if (proc_) { CloseHandle(proc_); proc_ = nullptr; }
        if (job_) { CloseHandle(job_); job_ = nullptr; }
#else
        if (stdinFd_ >= 0) { close(stdinFd_); stdinFd_ = -1; }
        pid_ = -1;
#endif
    }

private:
    static void ReadLines(const std::function<long(char*, size_t)>& readFn, const std::function<void(const std::string&)>& onLine) {
        std::string pending;
        char buf[4096];
        long got;
        while ((got = readFn(buf, sizeof(buf))) > 0) {
            pending.append(buf, (size_t)got);
            size_t nl;
            while ((nl = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, nl);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                onLine(line);
                pending.erase(0, nl + 1);
            }
        }
        if (!pending.empty()) onLine(pending);
    }
    std::thread reader_;
#ifdef _WIN32
    HANDLE job_ = nullptr, proc_ = nullptr, stdin_ = nullptr;
#else
    pid_t pid_ = -1;
    int stdinFd_ = -1;
#endif
};

// ---------------------------------------------------------------- localhost.run (SSH)
class LocalhostRun : public Tunnel {
public:
    std::string Name() const override { return "localhost.run"; }

    std::string Start(int localPort, std::string& err) override {
        fs::path ssh = FindOnPath("ssh");
#ifdef _WIN32
        if (ssh.empty()) {
            fs::path builtin = FromU8(EnvVar("SystemRoot")) / "System32" / "OpenSSH" / "ssh.exe";
            std::error_code ec;
            if (fs::exists(builtin, ec)) ssh = builtin;
        }
#endif
        if (ssh.empty()) { err = "no ssh client found (Windows: Settings > Optional features > OpenSSH Client)"; return {}; }
        std::string knownHosts = U8(CacheDir() / "known_hosts");
        std::vector<std::string> args = {
            U8(ssh), "-T",
            "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=" + knownHosts,   // keep the user's known_hosts untouched
            "-o", "BatchMode=yes", "-o", "ConnectTimeout=15", "-o", "ExitOnForwardFailure=yes",
            "-o", "ServerAliveInterval=20", "-o", "ServerAliveCountMax=3",
            "-R", "80:127.0.0.1:" + std::to_string(localPort), "nokey@localhost.run" };
        auto st = std::make_shared<LineState>();
        if (!proc_.Start(args, [st](const std::string& line) { st->OnLine(line); }, err)) return {};
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait_for(lk, std::chrono::seconds(30), [&] { return !st->url.empty() || !proc_.alive; });
        if (st->url.empty()) {
            err = "localhost.run did not give an address" + (st->lastLine.empty() ? std::string() : " (" + Trim(st->lastLine) + ")");
            lk.unlock();
            proc_.Kill();
            return {};
        }
        return st->url;
    }
    bool Alive() const override { return proc_.alive; }
    void Stop() override { proc_.Kill(); }

private:
    struct LineState {
        std::mutex mu;
        std::condition_variable cv;
        std::string url, lastLine;
        void OnLine(const std::string& line) {
            static const std::regex re(R"(https://[A-Za-z0-9.-]+\.(lhr\.life|localhost\.run))");
            std::smatch m;
            std::lock_guard<std::mutex> lk(mu);
            if (url.empty() && line.find("tunneled") != std::string::npos && std::regex_search(line, m, re)) { url = m.str(); cv.notify_all(); }
            else if (line.find_first_of("abcdefghijklmnopqrstuvwxyz") != std::string::npos && line.find('\x1b') == std::string::npos) lastLine = line;
        }
    };
    Watched proc_;
};

// ---------------------------------------------------------------- bore
// Protocol (github.com/ekzhang/bore): JSON messages terminated by '\0' on the control port 7835.
//   client {"Hello":0}            -> server {"Hello":<public port>}   | "Heartbeat" | {"Connection":"<uuid>"} | {"Error":"..."}
//   per connection: new TCP to 7835, send {"Accept":"<uuid>"}, then raw bytes are proxied.
class Bore : public Tunnel {
public:
    explicit Bore(std::string server) {
        size_t c = server.rfind(':');
        if (c != std::string::npos) { host_ = server.substr(0, c); controlPort_ = std::atoi(server.c_str() + c + 1); }
        else host_ = server;
    }
    ~Bore() override { Stop(); }
    std::string Name() const override { return host_ == "bore.pub" ? "bore.pub" : "bore server " + host_; }

    std::string Start(int localPort, std::string& err) override {
        localPort_ = localPort;
        buf_.clear();
        ctrl_ = TcpConnect(host_, controlPort_, 10000, err);
        if (ctrl_ < 0) return {};
        auto fail = [&](const std::string& e) { err = e; TcpClose(ctrl_); ctrl_ = -1; return std::string(); };
        if (!SendMsg(ctrl_, json{ {"Hello", 0} })) return fail("bore: send failed");
        json hello;
        if (!ReadMsg(hello, 10000)) return fail("bore: no answer from " + host_);
        if (hello.is_object() && hello.contains("Challenge")) return fail("bore server " + host_ + " requires a secret");
        if (hello.is_object() && hello.contains("Error")) return fail("bore: " + hello["Error"].get<std::string>());
        if (!hello.is_object() || !hello.contains("Hello")) return fail("bore: unexpected reply");
        int port = hello["Hello"].get<int>();
        alive_ = true;
        loop_ = std::thread([this] { Loop(); });
        return host_ + ":" + std::to_string(port);
    }
    bool Alive() const override { return alive_; }
    void Stop() override {
        alive_ = false;
        if (ctrl_ >= 0) { TcpClose(ctrl_); ctrl_ = -1; }
        if (loop_.joinable()) loop_.join();
    }

private:
    static bool SendMsg(long long s, const json& j) {
        std::string m = j.dump();
        m.push_back('\0');
        return TcpSend(s, m.data(), (int)m.size()) == (int)m.size();
    }
    bool ReadMsg(json& out, int timeoutMs) {
        for (;;) {
            size_t z = buf_.find('\0');
            if (z != std::string::npos) {
                out = json::parse(buf_.substr(0, z), nullptr, false);
                buf_.erase(0, z + 1);
                return !out.is_discarded();
            }
            if (buf_.size() > 4096) return false;
            char tmp[1024];
            int n = TcpRecv(ctrl_, tmp, sizeof(tmp), timeoutMs);
            if (n <= 0) return false;
            buf_.append(tmp, (size_t)n);
        }
    }
    void Loop() {
        while (alive_) {
            json m;
            if (!ReadMsg(m, 60000)) break;   // the server sends heartbeats, so silence means the link is gone
            if (m.is_object() && m.contains("Connection")) {
                std::string id = m["Connection"].get<std::string>();
                std::string host = host_;
                int cport = controlPort_, lport = localPort_;
                std::thread([host, cport, lport, id] {
                    std::string err;
                    long long remote = TcpConnect(host, cport, 10000, err);
                    if (remote < 0) return;
                    if (!SendMsg(remote, json{ {"Accept", id} })) { TcpClose(remote); return; }
                    long long local = TcpConnect("127.0.0.1", lport, 5000, err);
                    if (local < 0) { TcpClose(remote); return; }
                    TcpPipe(remote, local);
                }).detach();
            } else if (m.is_object() && m.contains("Error")) {
                Log("bore: " + m["Error"].get<std::string>());
            }
        }
        alive_ = false;
    }
    std::string host_;
    int controlPort_ = 7835, localPort_ = 0;
    long long ctrl_ = -1;
    std::string buf_;
    std::atomic<bool> alive_{ false };
    std::thread loop_;
};

} // namespace

std::unique_ptr<Tunnel> MakeLocalhostRunTunnel() { return std::make_unique<LocalhostRun>(); }
std::unique_ptr<Tunnel> MakeBoreTunnel(const std::string& server) { return std::make_unique<Bore>(server); }

} // namespace rc

// run_command, and background processes (start / read output / kill / list). Platform code lives in process_*.cpp.
#include "tools.h"
#include "process.h"
#include "../common/util.h"
#include "../common/protocol.h"
#include <thread>
#include <mutex>
#include <map>
#include <memory>
#include <atomic>
#include <chrono>

namespace fs = std::filesystem;

namespace rc {

namespace {

bool ResolveCwd(const json& a, fs::path& cwd, std::string& err) {
    cwd = a.contains("cwd") && a["cwd"].is_string() ? ResolvePath(a["cwd"].get<std::string>()) : WorkingRoot();
    std::error_code ec;
    if (!fs::is_directory(cwd, ec)) { err = "Working directory does not exist: " + U8(cwd); return false; }
    return true;
}

struct BgProc {
    int id = 0;
    std::string command, shell;
    std::unique_ptr<Child> child;
    std::mutex mu;
    std::string buffer;        // unread output
    size_t dropped = 0;        // bytes discarded because the buffer was full
    std::atomic<bool> exited{ false }, stop{ false };
    int exitCode = 0;
    std::thread reader;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
};

std::mutex g_bgMu;
std::map<int, std::shared_ptr<BgProc>> g_bg;
int g_nextBg = 1;
constexpr size_t kBgBufferMax = 2 * 1024 * 1024;

void StopReader(BgProc& p) {
    p.stop = true;
    if (p.reader.joinable()) p.reader.join();
}

} // namespace

json ToolRunCommand(const json& a) {
    std::string command = a.at("command").get<std::string>();
    int timeoutSec = a.value("timeout_seconds", 120);
    timeoutSec = std::clamp(timeoutSec, 1, 3600);
    fs::path cwd; std::string err, shellUsed;
    if (!ResolveCwd(a, cwd, err)) return ErrorResult(err);
    auto child = StartShell(a.value("shell", std::string()), command, cwd, false, err, shellUsed);
    if (!child) return ErrorResult(err);

    std::string output;
    std::mutex outMu;
    std::atomic<bool> stop{ false };
    std::thread reader([&] {
        child->Pump([&](const char* d, size_t n) {
            std::lock_guard<std::mutex> lk(outMu);
            output.append(d, n);
            if (output.size() > 64 * 1024 * 1024) output.erase(0, output.size() - 32 * 1024 * 1024);   // hard cap
        }, stop);
    });

    bool timedOut = !child->WaitExit(timeoutSec * 1000);
    if (timedOut) { child->KillTree(); child->WaitExit(5000); }
    int exitCode = child->ExitCode();
    // The reader normally ends at EOF right after the exit. Programs started from the command (e.g. a server
    // put in the background) can keep the pipe open, so give it 2 s to drain and then stop reading.
    std::atomic<bool> readerDone{ false };
    std::thread stopper([&] {
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!readerDone && std::chrono::steady_clock::now() < end) SleepMs(20);
        stop = true;
    });
    reader.join();
    readerDone = true;
    stopper.join();

    std::string text = TruncateMiddle(ConsoleBytesToUtf8(output), kMaxToolOutput);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (timedOut) text += "\n[Command timed out after " + std::to_string(timeoutSec) + " s and was killed. For long-running commands use start_process.]";
    else if (exitCode != 0) text += "\n[Exit code " + std::to_string(exitCode) + "]";
    if (text.empty()) text = "(no output)";
    json r = TextResult(text);
    if (timedOut || exitCode != 0) r["isError"] = true;
    return r;
}

json ToolStartProcess(const json& a) {
    auto p = std::make_shared<BgProc>();
    p->command = a.at("command").get<std::string>();
    fs::path cwd; std::string err;
    if (!ResolveCwd(a, cwd, err)) return ErrorResult(err);
    p->child = StartShell(a.value("shell", std::string()), p->command, cwd, true, err, p->shell);
    if (!p->child) return ErrorResult(err);
    {
        std::lock_guard<std::mutex> lk(g_bgMu);
        p->id = g_nextBg++;
        g_bg[p->id] = p;
    }
    BgProc* raw = p.get();
    p->reader = std::thread([raw] {
        raw->child->Pump([raw](const char* d, size_t n) {
            std::lock_guard<std::mutex> lk(raw->mu);
            raw->buffer.append(d, n);
            if (raw->buffer.size() > kBgBufferMax) {
                size_t cut = raw->buffer.size() - kBgBufferMax;
                raw->buffer.erase(0, cut);
                raw->dropped += cut;
            }
        }, raw->stop);
        while (!raw->stop && !raw->child->WaitExit(200)) {}
        if (raw->child->WaitExit(0)) { raw->exitCode = raw->child->ExitCode(); raw->exited = true; }
    });
    p->child->WaitExit(500);   // give fast-failing commands a moment so the first read is informative
    return TextResult("Started background process id=" + std::to_string(p->id) + " (pid " + std::to_string(p->child->Pid()) +
                      ", " + p->shell + "). Use read_process_output with id=" + std::to_string(p->id) + " to see its output.");
}

static std::shared_ptr<BgProc> FindBg(const json& a) {
    int id = a.at("id").get<int>();
    std::lock_guard<std::mutex> lk(g_bgMu);
    auto it = g_bg.find(id);
    return it == g_bg.end() ? nullptr : it->second;
}

static std::string BgStatus(BgProc& p) {
    if (p.exited) return "exited with code " + std::to_string(p.exitCode);
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - p.started).count();
    return "running for " + std::to_string(secs) + " s";
}

json ToolReadProcessOutput(const json& a) {
    auto p = FindBg(a);
    if (!p) return ErrorResult("No background process with that id. Use list_processes.");
    int waitSec = std::min(a.value("wait_seconds", 0), 600);
    if (waitSec > 0) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(waitSec);
        while (std::chrono::steady_clock::now() < deadline && !p->exited) {
            { std::lock_guard<std::mutex> lk(p->mu); if (!p->buffer.empty()) break; }
            SleepMs(200);
        }
    }
    std::string out; size_t dropped;
    {
        std::lock_guard<std::mutex> lk(p->mu);
        out.swap(p->buffer);
        dropped = p->dropped; p->dropped = 0;
    }
    std::string text = "[Process " + std::to_string(p->id) + " " + BgStatus(*p) + "]\n";
    if (dropped) text += "[" + std::to_string(dropped) + " older bytes were discarded]\n";
    std::string body = TruncateMiddle(ConsoleBytesToUtf8(out), kMaxToolOutput);
    text += body.empty() ? "(no new output)" : body;
    return TextResult(text);
}

json ToolKillProcess(const json& a) {
    auto p = FindBg(a);
    if (!p) return ErrorResult("No background process with that id.");
    if (!p->exited) p->child->KillTree();
    // let the reader drain what is left (up to 3 s)
    for (int i = 0; i < 150 && !p->exited; ++i) SleepMs(20);
    StopReader(*p);
    std::string rest;
    { std::lock_guard<std::mutex> lk(p->mu); rest.swap(p->buffer); }
    { std::lock_guard<std::mutex> lk(g_bgMu); g_bg.erase(p->id); }
    std::string text = "Process " + std::to_string(p->id) + " killed (with its child processes).";
    if (!rest.empty()) text += " Remaining output:\n" + TruncateMiddle(ConsoleBytesToUtf8(rest), kMaxToolOutput);
    return TextResult(text);
}

json ToolListProcesses(const json&) {
    std::lock_guard<std::mutex> lk(g_bgMu);
    if (g_bg.empty()) return TextResult("No background processes.");
    std::string text;
    for (auto& [id, p] : g_bg)
        text += "id=" + std::to_string(id) + "  pid=" + std::to_string(p->child->Pid()) + "  " + BgStatus(*p) +
                "  [" + p->shell + "] " + p->command.substr(0, 200) + "\n";
    return TextResult(text);
}

void ShellShutdown() {
    std::lock_guard<std::mutex> lk(g_bgMu);
    for (auto& [id, p] : g_bg) {
        p->child->KillTree();
        StopReader(*p);
    }
    g_bg.clear();   // destroying the children kills anything left
}

} // namespace rc

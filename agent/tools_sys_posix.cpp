// system_info, screenshot (Linux)
#include "tools.h"
#include "process.h"
#include "../common/util.h"
#include "../common/protocol.h"
#include <sys/utsname.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <fstream>
#include <sstream>
#include <set>
#include <thread>
#include <atomic>

namespace fs = std::filesystem;

namespace rc {

namespace {

std::string ReadFileText(const char* path) {
    std::ifstream f(path);
    std::ostringstream ss; ss << f.rdbuf();
    return ss.str();
}

std::string OsRelease() {
    std::istringstream in(ReadFileText("/etc/os-release"));
    std::string line;
    while (std::getline(in, line))
        if (line.rfind("PRETTY_NAME=", 0) == 0) return Trim(line.substr(12));
    return "Linux";
}

long long MemInfoKb(const std::string& key) {
    std::istringstream in(ReadFileText("/proc/meminfo"));
    std::string line;
    while (std::getline(in, line))
        if (line.rfind(key + ":", 0) == 0) return std::atoll(line.c_str() + key.size() + 1);
    return 0;
}

// Runs a short shell snippet and returns its output (used for screenshots).
std::string RunCapture(const std::string& script, int timeoutSec, int& exitCode) {
    std::string err, used, out;
    auto c = StartShell("sh", script, fs::temp_directory_path(), false, err, used);
    if (!c) { exitCode = -1; return err; }
    std::atomic<bool> stop{ false };
    std::thread t([&] { c->Pump([&](const char* d, size_t n) { out.append(d, n); }, stop); });
    if (!c->WaitExit(timeoutSec * 1000)) c->KillTree();
    c->WaitExit(2000);
    stop = true;
    t.join();
    exitCode = c->ExitCode();
    return out;
}

} // namespace

std::string OsDescription() {
    utsname u{};
    uname(&u);
    return OsRelease() + " (" + u.machine + ")";
}

json ToolSystemInfo(const json&) {
    std::string out;
    utsname u{};
    uname(&u);
    out += "Computer:      " + HostName() + "\n";
    out += "User:          " + UserName() + (geteuid() == 0 ? " (root)" : "") + "\n";
    std::string kernel = u.release;
    bool wsl = ToLowerAscii(ReadFileText("/proc/version")).find("microsoft") != std::string::npos;
    std::error_code ec;
    bool container = fs::exists("/.dockerenv", ec) || fs::exists("/run/.containerenv", ec);
    out += "OS:            " + OsRelease() + " (kernel " + kernel + ", " + u.machine + ")" + (wsl ? " [WSL]" : "") + (container ? " [container]" : "") + "\n";
    out += "CPU / RAM:     " + std::to_string(std::thread::hardware_concurrency()) + " logical cores, " +
           std::to_string(MemInfoKb("MemTotal") / (1024 * 1024)) + " GB RAM (" + std::to_string(MemInfoKb("MemAvailable") / (1024 * 1024)) + " GB available)\n";
    out += "Agent cwd:     " + PathToUtf8(WorkingRoot()) + "\n";
    out += "Agent:         rc-agent " + std::string(kVersion) + " (linux), pid " + std::to_string(ProcessId()) + "\n";
    out += "Shells:        " + ShellList() + " (default " + DefaultShell() + ")\n";
    std::string display = EnvVar("WAYLAND_DISPLAY").empty() ? EnvVar("DISPLAY") : "wayland:" + EnvVar("WAYLAND_DISPLAY");
    out += "Display:       " + (display.empty() ? std::string("none (headless; screenshot unavailable)") : display) + "\n";

    out += "Filesystems:\n";
    static const std::set<std::string> kReal = { "ext2", "ext3", "ext4", "xfs", "btrfs", "zfs", "f2fs", "vfat", "exfat", "ntfs", "ntfs3",
                                                 "fuseblk", "9p", "nfs", "nfs4", "cifs", "overlay", "drvfs", "virtiofs" };
    std::istringstream mounts(ReadFileText("/proc/mounts"));
    std::string dev, mnt, type, rest;
    std::set<std::string> seen;
    int shown = 0;
    while (mounts >> dev >> mnt >> type && std::getline(mounts, rest)) {
        if (!kReal.count(type) || seen.count(mnt) || mnt.rfind("/snap/", 0) == 0 || mnt.rfind("/usr/lib/wsl", 0) == 0) continue;
        seen.insert(mnt);
        struct statvfs st{};
        if (statvfs(mnt.c_str(), &st) != 0 || st.f_blocks == 0) continue;
        unsigned long long total = (unsigned long long)st.f_blocks * st.f_frsize, avail = (unsigned long long)st.f_bavail * st.f_frsize;
        out += "  " + mnt + "  " + std::to_string(avail >> 30) + " GB free of " + std::to_string(total >> 30) + " GB  (" + type + ")\n";
        if (++shown >= 15) { out += "  ...\n"; break; }
    }

    out += "Tools on PATH:\n";
    const char* tools[] = { "git", "gcc", "g++", "clang", "make", "cmake", "ninja", "python3", "pip3", "node", "npm", "go", "cargo",
                            "rustc", "java", "dotnet", "docker", "podman", "kubectl", "sudo", "apt", "dnf", "yum", "pacman", "apk", "zypper",
                            "curl", "wget", "code" };
    std::string missing;
    for (auto t : tools) {
        fs::path p = FindOnPath(t);
        if (!p.empty()) out += std::string("  ") + t + ": " + U8(p) + "\n";
        else missing += std::string(t) + " ";
    }
    if (!missing.empty()) out += "  not found: " + missing + "\n";
    return TextResult(out);
}

json ToolScreenshot(const json& a) {
    int maxWidth = a.value("max_width", 1600);
    if (EnvVar("DISPLAY").empty() && EnvVar("WAYLAND_DISPLAY").empty())
        return ErrorResult("No graphical session: DISPLAY/WAYLAND_DISPLAY are not set for the agent (headless machine, SSH session or service).");
    fs::path file = fs::temp_directory_path() / ("rc-shot-" + std::to_string(ProcessId()) + ".png");
    std::string f = U8(file), w = std::to_string(maxWidth);
    // Try the usual capture tools; ImageMagick also downscales.
    std::string script =
        "f='" + f + "'; rm -f \"$f\"\n"
        "if [ -n \"$WAYLAND_DISPLAY\" ] && command -v grim >/dev/null; then grim \"$f\" && exit 0; fi\n"
        "if [ -n \"$WAYLAND_DISPLAY\" ] && command -v gnome-screenshot >/dev/null; then gnome-screenshot -f \"$f\" && exit 0; fi\n"
        "if [ -n \"$WAYLAND_DISPLAY\" ] && command -v spectacle >/dev/null; then spectacle -b -n -f -o \"$f\" && exit 0; fi\n"
        "if [ -n \"$DISPLAY\" ] && command -v import >/dev/null; then import -window root -resize '" + w + "x>' \"$f\" && exit 0; fi\n"
        "if [ -n \"$DISPLAY\" ] && command -v scrot >/dev/null; then scrot -o \"$f\" && exit 0; fi\n"
        "if [ -n \"$DISPLAY\" ] && command -v maim >/dev/null; then maim \"$f\" && exit 0; fi\n"
        "if [ -n \"$DISPLAY\" ] && command -v gnome-screenshot >/dev/null; then gnome-screenshot -f \"$f\" && exit 0; fi\n"
        "echo 'no screenshot tool found (install one of: grim, gnome-screenshot, imagemagick, scrot, maim)'; exit 3\n";
    int code = 0;
    std::string out = RunCapture(script, 30, code);
    std::error_code ec;
    if (code != 0 || !fs::exists(file, ec)) return ErrorResult("Screenshot failed: " + Trim(out));
    auto size = fs::file_size(file, ec);
    std::ifstream in(file, std::ios::binary);
    std::ostringstream ss; ss << in.rdbuf();
    fs::remove(file, ec);
    if (size > 8 * 1024 * 1024) return ErrorResult("Screenshot is too large (" + std::to_string(size >> 20) + " MB); install ImageMagick so it can be downscaled.");
    return json{ {"image", Base64Encode(ss.str())}, {"mimeType", "image/png"}, {"isError", false}, {"text", "Screenshot"} };
}

} // namespace rc

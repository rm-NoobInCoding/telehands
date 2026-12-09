#pragma once
// Child process running a shell command with stdout+stderr merged into one pipe and stdin empty.
//   Windows: CreateProcess inside a Job Object (whole tree can be killed).
//   Linux:   fork + setsid + exec (whole process group can be killed).
#include <string>
#include <memory>
#include <functional>
#include <atomic>
#include <filesystem>

namespace rc {

class Child {
public:
    virtual ~Child() = default;
    // Delivers output chunks to `sink` until EOF or until `stop` becomes true.
    virtual void Pump(const std::function<void(const char*, size_t)>& sink, const std::atomic<bool>& stop) = 0;
    virtual bool WaitExit(int timeoutMs) = 0;   // timeoutMs < 0 waits forever; true once the process exited
    virtual void KillTree() = 0;
    virtual int ExitCode() = 0;                 // valid after WaitExit returned true
    virtual long Pid() = 0;
};

// shell: powershell | pwsh | cmd | bash | sh | zsh, or "" for the platform default.
// killOnDestroy: destroying the Child kills the whole tree (used for background processes).
std::unique_ptr<Child> StartShell(const std::string& shell, const std::string& command, const std::filesystem::path& cwd,
                                  bool killOnDestroy, std::string& err, std::string& shellUsed);

std::string DefaultShell();
std::string ShellList();   // e.g. "powershell, pwsh, cmd" for messages

} // namespace rc

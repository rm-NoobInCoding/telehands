#include <windows.h>
#include "process.h"
#include "../common/util.h"
#include <fstream>
#include <vector>

namespace fs = std::filesystem;

namespace rc {

namespace {

std::wstring SystemExe(const wchar_t* rel) {
    wchar_t dir[MAX_PATH];
    GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\" + rel;
}

std::wstring GitBash() {
    for (const char* var : { "ProgramFiles", "ProgramW6432", "LOCALAPPDATA" }) {
        std::string base = EnvVar(var);
        if (base.empty()) continue;
        for (const char* rel : { "\\Git\\bin\\bash.exe", "\\Programs\\Git\\bin\\bash.exe" }) {
            std::wstring p = Widen(base + rel);
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
        }
    }
    return {};
}

std::wstring Quote(const std::wstring& s) {
    // CommandLineToArgvW-compatible quoting
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : s) {
        if (c == L'\\') { ++bs; continue; }
        if (c == L'"') out.append(bs * 2 + 1, L'\\');
        else out.append(bs, L'\\');
        bs = 0;
        out += c;
    }
    out.append(bs * 2, L'\\');
    return out + L"\"";
}

bool BuildCommandLine(const std::string& shellIn, const std::string& command, std::wstring& cmdline,
                      std::wstring& tempFile, std::string& err, std::string& shellUsed) {
    std::string sh = ToLowerAscii(shellIn.empty() ? DefaultShell() : shellIn);
    shellUsed = sh;
    if (sh == "cmd") {
        cmdline = L"\"" + SystemExe(L"cmd.exe") + L"\" /d /s /c \"" + Widen(command) + L"\"";
        return true;
    }
    if (sh == "bash" || sh == "sh") {
        std::wstring bash = GitBash();
        if (bash.empty()) { err = "bash is not available on this Windows machine (Git for Windows not found); use powershell or cmd"; return false; }
        cmdline = Quote(bash) + L" -c " + Quote(Widen(command));
        return true;
    }
    std::wstring exe;
    if (sh == "pwsh") {
        fs::path p = FindOnPath("pwsh.exe");
        if (p.empty()) { err = "pwsh (PowerShell 7) is not installed on this machine; use shell=\"powershell\""; return false; }
        exe = p.wstring();
    } else if (sh == "powershell") {
        exe = SystemExe(L"WindowsPowerShell\\v1.0\\powershell.exe");
    } else {
        err = "Unknown shell \"" + shellIn + "\" (available: " + ShellList() + ")";
        return false;
    }
    std::string script =
        "$ProgressPreference='SilentlyContinue'\n"
        "try { [Console]::OutputEncoding=[System.Text.Encoding]::UTF8; $OutputEncoding=[System.Text.Encoding]::UTF8 } catch {}\n" +
        command +
        // PowerShell reports 1 for any failure; pass a failing last native command's real exit code through
        "\nif (-not $?) { if ($LASTEXITCODE) { exit $LASTEXITCODE } else { exit 1 } }\n";
    // Always run from a temp .ps1 (UTF-8 with BOM for Windows PowerShell 5.1): with -EncodedCommand, Windows
    // PowerShell writes errors as unreadable "#< CLIXML" whenever its output is a pipe, and -File does not.
    std::wstring base = L"\"" + exe + L"\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass ";
    wchar_t tmpDir[MAX_PATH], tmpName[MAX_PATH];
    GetTempPathW(MAX_PATH, tmpDir);
    GetTempFileNameW(tmpDir, L"rcs", 0, tmpName);
    // The empty rcsXXXX.tmp stays until the command ends (~WinChild): deleting it now would let a command started at
    // the same moment get the same name and run this script file instead of its own.
    std::wstring ps1 = std::wstring(tmpName) + L".ps1";
    std::ofstream f(fs::path(ps1), std::ios::binary);
    f << "\xEF\xBB\xBF" << script;
    f.close();
    tempFile = ps1;
    cmdline = base + L"-File \"" + ps1 + L"\"";
    return true;
}

class WinChild : public Child {
public:
    HANDLE process = nullptr, job = nullptr, readPipe = nullptr;
    DWORD pid = 0;
    std::wstring tempFile;
    bool killOnDestroy = false;

    ~WinChild() override {
        if (killOnDestroy && job) TerminateJobObject(job, 1);
        if (readPipe) CloseHandle(readPipe);
        if (process) CloseHandle(process);
        if (job) CloseHandle(job);
        if (!tempFile.empty()) {
            DeleteFileW(tempFile.c_str());
            DeleteFileW(tempFile.substr(0, tempFile.size() - 4).c_str());   // the rcsXXXX.tmp placeholder
        }
    }

    void Pump(const std::function<void(const char*, size_t)>& sink, const std::atomic<bool>& stop) override {
        char buf[16384];
        while (!stop) {
            DWORD avail = 0;
            if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr)) return;   // broken pipe = EOF
            if (avail == 0) { Sleep(20); continue; }
            DWORD got = 0;
            if (!ReadFile(readPipe, buf, (DWORD)std::min<size_t>(avail, sizeof(buf)), &got, nullptr) || got == 0) return;
            sink(buf, got);
        }
    }
    bool WaitExit(int timeoutMs) override {
        return WaitForSingleObject(process, timeoutMs < 0 ? INFINITE : (DWORD)timeoutMs) == WAIT_OBJECT_0;
    }
    void KillTree() override { TerminateJobObject(job, 1); }
    int ExitCode() override { DWORD c = 0; GetExitCodeProcess(process, &c); return (int)c; }
    long Pid() override { return (long)pid; }
};

} // namespace

std::string DefaultShell() { return "powershell"; }
std::string ShellList() { return GitBash().empty() ? "powershell, pwsh, cmd" : "powershell, pwsh, cmd, bash (Git Bash)"; }

std::unique_ptr<Child> StartShell(const std::string& shell, const std::string& command, const fs::path& cwd,
                                  bool killOnDestroy, std::string& err, std::string& shellUsed) {
    auto c = std::make_unique<WinChild>();
    c->killOnDestroy = killOnDestroy;
    std::wstring cmdline;
    if (!BuildCommandLine(shell, command, cmdline, c->tempFile, err, shellUsed)) return nullptr;

    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { err = "CreatePipe: " + SysErrorText(); return nullptr; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    c->readPipe = rd;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    c->job = CreateJobObjectW(nullptr, nullptr);
    if (killOnDestroy) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(c->job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
    // The child inherits only its own stdin/stdout handles. With plain inheritance, a command started at the same
    // moment as another would also inherit that one's pipe (its output would not end until both exit) and its open
    // temp script (PowerShell: "cannot access the file because it is being used by another process").
    HANDLE inherit[2] = { wr, nul };
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<char> attrBuf(attrSize);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool haveList = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                              (nul == INVALID_HANDLE_VALUE ? 1 : 2) * sizeof(HANDLE), nullptr, nullptr);
    STARTUPINFOEXW six{};
    six.StartupInfo.cb = sizeof(six);
    six.lpAttributeList = haveList ? attrs : nullptr;
    STARTUPINFOW& si = six.StartupInfo;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul; si.hStdOutput = wr; si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::wstring wcwd = cwd.wstring();
    // Environment without PSModulePath: if the agent was started from PowerShell 7, its module paths would make
    // Windows PowerShell 5.1 load incompatible modules ("Get-FileHash is not recognized"). Each PowerShell
    // rebuilds its default module path when the variable is absent.
    std::wstring env;
    if (LPWCH block = GetEnvironmentStringsW()) {
        for (LPWCH p = block; *p; p += wcslen(p) + 1) {
            if (_wcsnicmp(p, L"PSModulePath=", 13) == 0) continue;
            env.append(p);
            env.push_back(L'\0');
        }
        FreeEnvironmentStringsW(block);
    }
    env.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | (haveList ? EXTENDED_STARTUPINFO_PRESENT : 0),
                             env.data(), wcwd.c_str(), &si, &pi);
    if (!ok) err = "CreateProcess: " + SysErrorText();
    if (haveList) DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);     // so EOF arrives when the children exit
    CloseHandle(nul);
    if (!ok) return nullptr;
    AssignProcessToJobObject(c->job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    c->process = pi.hProcess;
    c->pid = pi.dwProcessId;
    return c;
}

} // namespace rc

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <shellapi.h>
#include <netfw.h>
#include "firewall.h"
#include "../common/log.h"
#include "../common/util.h"
#include <string>
#include <system_error>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")

namespace rc {

namespace {

constexpr const wchar_t* kRuleName = L"Telehands agent";
constexpr const wchar_t* kRuleDescription =
    L"Lets an AI agent connect to rc-agent (Telehands). Added by rc-agent; it admits connections only while rc-agent runs.";

template <class T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { if (p) p->Release(); }
    T* operator->() const { return p; }
    T** operator&() { return &p; }
};

struct Bstr {
    BSTR s;
    explicit Bstr(const std::wstring& w) : s(SysAllocString(w.c_str())) {}
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    ~Bstr() { SysFreeString(s); }
    operator BSTR() const { return s; }
};

struct ComInit {
    bool uninit = false;
    ComInit() { uninit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }   // S_FALSE also needs the uninit
    ~ComInit() { if (uninit) CoUninitialize(); }
};

std::wstring Expand(const wchar_t* s) {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = ExpandEnvironmentStringsW(s, buf, (DWORD)std::size(buf));
    return n && n <= std::size(buf) ? std::wstring(buf) : std::wstring(s);
}

enum class State { Off, Allowed, Blocked, Missing };

// What Windows Firewall does with incoming connections to `exe` on the network types this machine is on now.
State Check(INetFwPolicy2* policy, const std::wstring& exe) {
    long current = 0;
    if (FAILED(policy->get_CurrentProfileTypes(&current)) || current == 0) return State::Missing;
    bool on = false;
    for (long bit : { (long)NET_FW_PROFILE2_DOMAIN, (long)NET_FW_PROFILE2_PRIVATE, (long)NET_FW_PROFILE2_PUBLIC }) {
        VARIANT_BOOL enabled = VARIANT_FALSE;
        if ((current & bit) && SUCCEEDED(policy->get_FirewallEnabled((NET_FW_PROFILE_TYPE2)bit, &enabled)) && enabled) on = true;
    }
    if (!on) return State::Off;

    Com<INetFwRules> rules;
    Com<IUnknown> unk;
    Com<IEnumVARIANT> it;
    if (FAILED(policy->get_Rules(&rules)) || FAILED(rules->get__NewEnum(&unk)) || FAILED(unk->QueryInterface(IID_PPV_ARGS(&it))))
        return State::Missing;
    long allowedOn = 0;
    bool blocked = false;
    VARIANT v;
    VariantInit(&v);
    while (it->Next(1, &v, nullptr) == S_OK) {
        Com<INetFwRule> r;
        if (v.vt == VT_DISPATCH && v.pdispVal && SUCCEEDED(v.pdispVal->QueryInterface(IID_PPV_ARGS(&r)))) {
            BSTR app = nullptr;
            VARIANT_BOOL enabled = VARIANT_FALSE;
            NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
            NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
            long profiles = 0, protocol = 0;
            if (SUCCEEDED(r->get_ApplicationName(&app)) && app && _wcsicmp(Expand(app).c_str(), exe.c_str()) == 0 &&
                SUCCEEDED(r->get_Enabled(&enabled)) && enabled && SUCCEEDED(r->get_Direction(&dir)) && dir == NET_FW_RULE_DIR_IN &&
                SUCCEEDED(r->get_Profiles(&profiles)) && (profiles & current) && SUCCEEDED(r->get_Protocol(&protocol)) &&
                (protocol == NET_FW_IP_PROTOCOL_TCP || protocol == NET_FW_IP_PROTOCOL_ANY) && SUCCEEDED(r->get_Action(&action))) {
                if (action == NET_FW_ACTION_BLOCK) blocked = true;
                else allowedOn |= profiles & current;
            }
            if (app) SysFreeString(app);
        }
        VariantClear(&v);
    }
    if (blocked) return State::Blocked;   // a block rule wins over any allow rule
    return allowedOn == current ? State::Allowed : State::Missing;   // e.g. only "Private" allowed while on a Public network
}

HRESULT AddRule(INetFwPolicy2* policy, const std::wstring& exe) {
    Com<INetFwRule> rule;
    Com<INetFwRules> rules;
    HRESULT hr = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rule));
    if (FAILED(hr)) return hr;
    rule->put_Name(Bstr(kRuleName));
    rule->put_Description(Bstr(kRuleDescription));
    rule->put_ApplicationName(Bstr(exe));
    rule->put_Protocol(NET_FW_IP_PROTOCOL_ANY);   // TCP for the agent port, UDP for local network discovery
    rule->put_Direction(NET_FW_RULE_DIR_IN);
    rule->put_Action(NET_FW_ACTION_ALLOW);
    rule->put_Profiles(NET_FW_PROFILE2_ALL);
    rule->put_Enabled(VARIANT_TRUE);
    if (FAILED(hr = policy->get_Rules(&rules))) return hr;
    return rules->Add(rule.p);   // E_ACCESSDENIED when not elevated
}

// Not elevated: let netsh add the same rule with administrator rights (one UAC prompt).
bool AddRuleAsAdmin(const std::wstring& exe, std::string& err) {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring netsh = std::wstring(sys) + L"\\netsh.exe";
    std::wstring params = std::wstring(L"advfirewall firewall add rule name=\"") + kRuleName + L"\" dir=in action=allow enable=yes"
                          L" profile=any program=\"" + exe + L"\" description=\"" + kRuleDescription + L"\"";
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = netsh.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        err = GetLastError() == ERROR_CANCELLED ? "the administrator prompt was declined" : SysErrorText();
        return false;
    }
    if (!sei.hProcess) { err = "netsh did not start"; return false; }
    DWORD code = 1;
    if (WaitForSingleObject(sei.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (code != 0) { err = "netsh failed (exit code " + std::to_string(code) + ")"; return false; }
    return true;
}

} // namespace

bool FirewallAllowProgram() {
    ComInit com;
    Com<INetFwPolicy2> policy;
    if (FAILED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy)))) {
        Log("! Could not check Windows Firewall.");
        return false;
    }
    const std::wstring exe = SelfExePath().wstring();
    const std::string removeCmd = "netsh advfirewall firewall delete rule name=\"Telehands agent\"";
    switch (Check(policy.p, exe)) {
    case State::Off:
    case State::Allowed:
        return true;
    case State::Blocked:
        Log("! Windows Firewall has a rule that blocks rc-agent (perhaps from pressing Cancel when Windows asked earlier). "
            "Remove it in \"Windows Defender Firewall with Advanced Security\" > Inbound Rules, then start rc-agent again.");
        return false;
    case State::Missing:
        break;
    }
    HRESULT hr = AddRule(policy.p, exe);
    std::string err;
    if (hr == E_ACCESSDENIED) {
        std::cout << "Allowing rc-agent through Windows Firewall: Windows asks for administrator permission..." << std::endl;
        if (!AddRuleAsAdmin(exe, err)) {
            Log("! Could not add a Windows Firewall rule: " + err + ".");
            return false;
        }
    } else if (FAILED(hr)) {
        Log("! Could not add a Windows Firewall rule: " + std::string(std::system_category().message(hr)));
        return false;
    }
    Log("Added the Windows Firewall rule \"Telehands agent\" for this rc-agent.exe (all network types). It admits "
        "connections only while rc-agent runs. To remove it: " + removeCmd);
    return Check(policy.p, exe) != State::Missing;
}

void FirewallAllowPorts(int, int) {}
void FirewallCleanup() {}

} // namespace rc

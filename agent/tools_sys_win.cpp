// system_info, screenshot
#include <windows.h>
#include <wincodec.h>
#include <shlobj.h>
#include "tools.h"
#include "process.h"
#include "../common/util.h"
#include "../common/protocol.h"
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace rc {

static std::string RegString(HKEY root, const wchar_t* key, const wchar_t* value) {
    wchar_t buf[512]; DWORD size = sizeof(buf);
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
    return Narrow(buf);
}

static bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{}; DWORD len = 0;
    BOOL ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &len);
    CloseHandle(token);
    return ok && e.TokenIsElevated;
}

std::string OsDescription() {
    const wchar_t* cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::string product = RegString(HKEY_LOCAL_MACHINE, cv, L"ProductName");
    std::string build = RegString(HKEY_LOCAL_MACHINE, cv, L"CurrentBuild");
    std::string disp = RegString(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion");
    if (!build.empty() && std::stoi(build) >= 22000 && product.find("Windows 10") != std::string::npos)
        product.replace(product.find("Windows 10"), 10, "Windows 11");   // ProductName still says 10 on Windows 11
    return (product.empty() ? std::string("Windows") : product) + (disp.empty() ? "" : " " + disp) + (build.empty() ? "" : " (build " + build + ")");
}

json ToolSystemInfo(const json&) {
    std::string out;
    wchar_t name[256]; DWORD n = 256;
    GetComputerNameW(name, &n); out += "Computer:      " + Narrow(name) + "\n";
    n = 256; GetUserNameW(name, &n); out += "User:          " + Narrow(name) + (IsElevated() ? " (elevated/admin)" : " (not elevated)") + "\n";

    out += "OS:            " + OsDescription() + "\n";

    SYSTEM_INFO si; GetNativeSystemInfo(&si);
    const char* arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64" :
                       si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "ARM64" :
                       si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL ? "x86" : "other";
    MEMORYSTATUSEX ms{ sizeof(ms) }; GlobalMemoryStatusEx(&ms);
    out += std::string("CPU / RAM:     ") + arch + ", " + std::to_string(si.dwNumberOfProcessors) + " logical cores, " +
           std::to_string(ms.ullTotalPhys / (1024 * 1024 * 1024)) + " GB RAM (" + std::to_string(ms.ullAvailPhys / (1024 * 1024 * 1024)) + " GB free)\n";
    out += "Agent cwd:     " + PathToUtf8(WorkingRoot()) + "\n";
    out += "Agent:         rc-agent " + std::string(kVersion) + " (windows), pid " + std::to_string(GetCurrentProcessId()) + "\n";
    out += "Shells:        " + ShellList() + " (default " + DefaultShell() + ")\n";

    out += "Drives:\n";
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1 << i))) continue;
        wchar_t root[] = { wchar_t(L'A' + i), L':', L'\\', 0 };
        UINT type = GetDriveTypeW(root);
        if (type == DRIVE_NO_ROOT_DIR) continue;
        ULARGE_INTEGER freeB{}, total{};
        std::string line = "  " + Narrow(root);
        if (GetDiskFreeSpaceExW(root, &freeB, &total, nullptr))
            line += "  " + std::to_string(freeB.QuadPart >> 30) + " GB free of " + std::to_string(total.QuadPart >> 30) + " GB";
        line += type == DRIVE_REMOTE ? "  (network)" : type == DRIVE_REMOVABLE ? "  (removable)" : type == DRIVE_CDROM ? "  (cd)" : "";
        out += line + "\n";
    }

    out += "Tools on PATH:\n";
    const wchar_t* tools[] = { L"git.exe", L"pwsh.exe", L"python.exe", L"py.exe", L"node.exe", L"npm.cmd", L"dotnet.exe",
                               L"cl.exe", L"msbuild.exe", L"cmake.exe", L"cargo.exe", L"go.exe", L"java.exe", L"code.cmd",
                               L"winget.exe", L"choco.exe", L"vcpkg.exe", L"docker.exe", L"wsl.exe" };
    std::string found, missing;
    for (auto t : tools) {
        wchar_t buf[MAX_PATH];
        std::string tn = Narrow(t); tn = tn.substr(0, tn.rfind('.'));
        if (SearchPathW(nullptr, t, nullptr, MAX_PATH, buf, nullptr)) found += "  " + tn + ": " + Narrow(buf) + "\n";
        else missing += tn + " ";
    }
    out += found;
    // Visual Studio is usually not on PATH; vswhere tells us where it is
    wchar_t pf[MAX_PATH];
    if (SHGetSpecialFolderPathW(nullptr, pf, CSIDL_PROGRAM_FILESX86, FALSE)) {
        std::wstring vswhere = std::wstring(pf) + L"\\Microsoft Visual Studio\\Installer\\vswhere.exe";
        if (GetFileAttributesW(vswhere.c_str()) != INVALID_FILE_ATTRIBUTES)
            out += "  vswhere: " + Narrow(vswhere) + " (Visual Studio installed; run it with -latest -property installationPath)\n";
    }
    if (!missing.empty()) out += "  not found: " + missing + "\n";
    return TextResult(out);
}

// ---------------- screenshot ----------------
template <class T> struct ComPtr {
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() { return p; }
    operator T*() { return p; }
};

json ToolScreenshot(const json& a) {
    int maxWidth = a.value("max_width", 1600);
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (a.value("primary_only", false)) { x = 0; y = 0; w = GetSystemMetrics(SM_CXSCREEN); h = GetSystemMetrics(SM_CYSCREEN); }
    if (w <= 0 || h <= 0) return ErrorResult("No interactive desktop available (is the agent running in a service session?)");

    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB };
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, bmp);
    BOOL ok = BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    ReleaseDC(nullptr, screen);
    DeleteDC(mem);
    if (!ok) { DeleteObject(bmp); return ErrorResult("BitBlt failed (desktop locked or secure desktop active?)"); }

    std::string png, err;
    do {
        ComPtr<IWICImagingFactory> f;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) { err = "WIC unavailable"; break; }
        ComPtr<IWICBitmap> src;
        if (FAILED(f->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, w * h * 4, (BYTE*)bits, &src))) { err = "CreateBitmap failed"; break; }
        IWICBitmapSource* final = src;
        ComPtr<IWICBitmapScaler> scaler;
        UINT ow = w, oh = h;
        if (maxWidth > 0 && w > maxWidth) {
            ow = maxWidth; oh = (UINT)((double)h * maxWidth / w);
            f->CreateBitmapScaler(&scaler);
            scaler->Initialize(src, ow, oh, WICBitmapInterpolationModeFant);
            final = scaler;
        }
        ComPtr<IStream> stream;
        CreateStreamOnHGlobal(nullptr, TRUE, &stream);
        ComPtr<IWICBitmapEncoder> enc;
        f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
        enc->Initialize(stream, WICBitmapEncoderNoCache);
        ComPtr<IWICBitmapFrameEncode> frame;
        enc->CreateNewFrame(&frame, nullptr);
        frame->Initialize(nullptr);
        frame->SetSize(ow, oh);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        frame->SetPixelFormat(&fmt);
        ComPtr<IWICFormatConverter> conv;
        f->CreateFormatConverter(&conv);
        conv->Initialize(final, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
        if (FAILED(frame->WriteSource(conv, nullptr)) || FAILED(frame->Commit()) || FAILED(enc->Commit())) { err = "PNG encode failed"; break; }
        HGLOBAL hg = nullptr;
        GetHGlobalFromStream(stream, &hg);
        STATSTG st{}; stream->Stat(&st, STATFLAG_NONAME);
        void* data = GlobalLock(hg);
        png.assign((const char*)data, (size_t)st.cbSize.QuadPart);
        GlobalUnlock(hg);
    } while (false);
    DeleteObject(bmp);
    if (SUCCEEDED(hrInit)) CoUninitialize();
    if (!err.empty()) return ErrorResult(err);
    return json{ {"image", Base64Encode(png)}, {"mimeType", "image/png"}, {"isError", false},
                 {"text", "Screenshot " + std::to_string(w) + "x" + std::to_string(h)} };
}

} // namespace rc

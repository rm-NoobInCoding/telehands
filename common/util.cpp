#include "util.h"
#include <algorithm>
#include <cstring>
#include <ctime>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <climits>
#endif

namespace fs = std::filesystem;

namespace rc {

// ---------------------------------------------------------------- paths
std::string U8(const fs::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
fs::path FromU8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

#ifdef _WIN32
std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
#endif

// ---------------------------------------------------------------- encodings
static void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += char(cp);
    else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
    else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 0x3F)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
}

// Decodes one UTF-8 sequence at s[i]; returns false if invalid.
static bool DecodeUtf8(const std::string& s, size_t& i, uint32_t& cp) {
    unsigned char c = s[i];
    int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (!len || i + len > s.size()) return false;
    cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
    for (int k = 1; k < len; ++k) {
        unsigned char cc = s[i + k];
        if ((cc & 0xC0) != 0x80) return false;
        cp = (cp << 6) | (cc & 0x3F);
    }
    static const uint32_t minCp[] = { 0, 0, 0x80, 0x800, 0x10000 };
    if (cp < minCp[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += len;
    return true;
}

bool IsValidUtf8(const std::string& s) {
    size_t i = 0; uint32_t cp;
    while (i < s.size()) if (!DecodeUtf8(s, i, cp)) return false;
    return true;
}

std::string Utf16ToUtf8(const std::u16string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;
        AppendUtf8(out, c);
    }
    return out;
}

std::u16string Utf8ToUtf16(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp;
        if (!DecodeUtf8(s, i, cp)) { cp = 0xFFFD; ++i; }
        if (cp >= 0x10000) { cp -= 0x10000; out += char16_t(0xD800 + (cp >> 10)); out += char16_t(0xDC00 + (cp & 0x3FF)); }
        else out += char16_t(cp);
    }
    return out;
}

std::string Latin1ToUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size() + s.size() / 8);
    for (unsigned char c : s) AppendUtf8(out, c);
    return out;
}

std::string Utf8ToLatin1(const std::string& s) {
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp;
        if (!DecodeUtf8(s, i, cp)) { out += '?'; ++i; continue; }
        out += cp < 0x100 ? char(cp) : '?';
    }
    return out;
}

#ifdef _WIN32
static std::string CodePageToUtf8(const std::string& b, UINT cp) {
    if (b.empty()) return {};
    int n = MultiByteToWideChar(cp, 0, b.data(), (int)b.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, b.data(), (int)b.size(), w.data(), n);
    return Narrow(w);
}
std::string LegacyToUtf8(const std::string& s) { return CodePageToUtf8(s, CP_ACP); }
std::string Utf8ToLegacy(const std::string& s) {
    std::wstring w = Widen(s);
    int n = WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}
std::string ConsoleBytesToUtf8(const std::string& b) { return IsValidUtf8(b) ? b : CodePageToUtf8(b, CP_OEMCP); }
#else
std::string LegacyToUtf8(const std::string& s) { return Latin1ToUtf8(s); }
std::string Utf8ToLegacy(const std::string& s) { return Utf8ToLatin1(s); }
std::string ConsoleBytesToUtf8(const std::string& b) {
    if (IsValidUtf8(b)) return b;
    // keep valid sequences, map stray bytes through Latin-1
    std::string out; size_t i = 0; uint32_t cp;
    while (i < b.size()) {
        size_t start = i;
        if (DecodeUtf8(b, i, cp)) out.append(b, start, i - start);
        else { AppendUtf8(out, (unsigned char)b[i]); ++i; }
    }
    return out;
}
#endif

// ---------------------------------------------------------------- base64
static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Encode(const uint8_t* d, size_t len) {
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < len; i += 3) {
        uint32_t v = (d[i] << 16) | (d[i + 1] << 8) | d[i + 2];
        out += kB64[(v >> 18) & 63]; out += kB64[(v >> 12) & 63];
        out += kB64[(v >> 6) & 63];  out += kB64[v & 63];
    }
    if (i < len) {
        uint32_t v = d[i] << 16;
        if (i + 1 < len) v |= d[i + 1] << 8;
        out += kB64[(v >> 18) & 63]; out += kB64[(v >> 12) & 63];
        out += (i + 1 < len) ? kB64[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::string Base64UrlEncode(const uint8_t* d, size_t len) {
    std::string s = Base64Encode(d, len);
    while (!s.empty() && s.back() == '=') s.pop_back();
    for (auto& c : s) { if (c == '+') c = '-'; else if (c == '/') c = '_'; }
    return s;
}

bool Base64Decode(const std::string& in, std::string& out) {
    out.clear();
    out.reserve(in.size() * 3 / 4);
    uint32_t acc = 0; int bits = 0;
    for (char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
        else return false;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out += char((acc >> bits) & 0xFF); }
    }
    return true;
}

// ---------------------------------------------------------------- strings
std::string TruncateMiddle(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t head = maxBytes * 2 / 5, tail = maxBytes - head;
    while (head > 0 && (s[head] & 0xC0) == 0x80) --head;
    size_t tailStart = s.size() - tail;
    while (tailStart < s.size() && (s[tailStart] & 0xC0) == 0x80) ++tailStart;
    return s.substr(0, head) + "\n\n... [" + std::to_string(tailStart - head) +
           " bytes truncated] ...\n\n" + s.substr(tailStart);
}

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::string Trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n\"'"), e = s.find_last_not_of(" \t\r\n\"'");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

// ---------------------------------------------------------------- OS
std::string EnvVar(const char* name) {
#ifdef _WIN32
    wchar_t buf[32767];
    DWORD n = GetEnvironmentVariableW(Widen(name).c_str(), buf, 32767);
    return n ? Narrow(std::wstring(buf, n)) : std::string();
#else
    const char* v = std::getenv(name);
    return v ? v : "";
#endif
}

std::string FormatLocalTime(std::time_t t, const char* fmt) {
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), fmt, &tm);
    return buf;
}
std::string LocalTime(const char* fmt) { return FormatLocalTime(std::time(nullptr), fmt); }

#ifdef _WIN32
std::string SysErrorText() {
    DWORD err = GetLastError();
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, (LPWSTR)&buf, 0, nullptr);
    std::string msg = buf ? Narrow(buf) : "unknown error";
    if (buf) LocalFree(buf);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == '.')) msg.pop_back();
    return msg + " (" + std::to_string(err) + ")";
}
std::string HostName() { wchar_t b[256]; DWORD n = 256; return GetComputerNameW(b, &n) ? Narrow(b) : "unknown"; }
std::string UserName() { wchar_t b[256]; DWORD n = 256; return GetUserNameW(b, &n) ? Narrow(b) : "unknown"; }
long ProcessId() { return (long)GetCurrentProcessId(); }
void SleepMs(unsigned ms) { Sleep(ms); }
fs::path SelfExePath() { wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return fs::path(b); }
fs::path FindOnPath(const std::string& name) {
    wchar_t buf[MAX_PATH];
    std::wstring w = Widen(name);
    const wchar_t* ext = fs::path(w).has_extension() ? nullptr : L".exe";
    DWORD n = SearchPathW(nullptr, w.c_str(), ext, MAX_PATH, buf, nullptr);
    return (n > 0 && n < MAX_PATH) ? fs::path(buf) : fs::path();
}
#else
std::string SysErrorText() { int e = errno; return std::string(std::strerror(e)) + " (errno " + std::to_string(e) + ")"; }
std::string HostName() { char b[256] = {}; return gethostname(b, sizeof(b) - 1) == 0 ? b : "unknown"; }
std::string UserName() {
    // Parse /etc/passwd instead of getpwuid(): in a static glibc binary getpwuid loads the system's
    // NSS modules, which crashes when the system glibc differs from the one we were built with.
    std::string uid = std::to_string(geteuid());
    if (FILE* f = std::fopen("/etc/passwd", "r")) {
        char line[1024];
        while (std::fgets(line, sizeof(line), f)) {
            std::string l = line;
            size_t a = l.find(':'), b = l.find(':', a + 1), c = l.find(':', b + 1);
            if (a == std::string::npos || b == std::string::npos || c == std::string::npos) continue;
            if (l.substr(b + 1, c - b - 1) == uid) { std::fclose(f); return l.substr(0, a); }
        }
        std::fclose(f);
    }
    std::string u = EnvVar("USER");
    return u.empty() ? "uid" + uid : u;
}
long ProcessId() { return (long)getpid(); }
void SleepMs(unsigned ms) { usleep(ms * 1000); }
fs::path SelfExePath() {
    std::error_code ec;
    auto p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path() : p;
}
fs::path FindOnPath(const std::string& name) {
    if (name.find('/') != std::string::npos) return access(name.c_str(), X_OK) == 0 ? fs::path(name) : fs::path();
    std::string path = EnvVar("PATH");
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find(':', start);
        std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            fs::path cand = fs::path(dir) / name;
            std::error_code ec;
            if (fs::is_regular_file(cand, ec) && access(cand.c_str(), X_OK) == 0) return cand;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return {};
}
#endif

} // namespace rc

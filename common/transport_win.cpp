#include <windows.h>
#include <winhttp.h>
#include "transport.h"
#include "../common/util.h"
#include <vector>
#include <atomic>
#include <algorithm>

#pragma comment(lib, "winhttp.lib")

namespace rc {

namespace {

HINTERNET OpenSession(DWORD accessType) {
    HINTERNET s = WinHttpOpen(L"telehands", accessType, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s && accessType == WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY)   // before Windows 8.1
        s = WinHttpOpen(L"telehands", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return nullptr;
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
    return s;
}

// Errors meaning "nothing reached the server": safe to retry over the other route.
bool NotConnected(DWORD e) {
    return e == ERROR_WINHTTP_CANNOT_CONNECT || e == ERROR_WINHTTP_NAME_NOT_RESOLVED ||
           e == ERROR_WINHTTP_CONNECTION_ERROR || e == ERROR_WINHTTP_SECURE_FAILURE ||
           e == ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
}

} // namespace

std::string ConfiguredProxy(const std::string&) {
    // The user's proxy settings (Settings > Network > Proxy), which WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY follows.
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg{};
    if (!WinHttpGetIEProxyConfigForCurrentUser(&cfg)) return {};
    std::string out;
    if (cfg.lpszProxy && *cfg.lpszProxy) out = Narrow(cfg.lpszProxy);
    else if (cfg.lpszAutoConfigUrl && *cfg.lpszAutoConfigUrl) out = "proxy script " + Narrow(cfg.lpszAutoConfigUrl);
    else if (cfg.fAutoDetect) out = "automatic proxy detection";
    for (LPWSTR s : { cfg.lpszProxy, cfg.lpszProxyBypass, cfg.lpszAutoConfigUrl }) if (s) GlobalFree(s);
    return out;
}

struct HttpClient::Impl {
    // Two routes: the system proxy settings (which may point at a local proxy app) and a direct connection.
    // If one route cannot even connect, the other is tried, and the one that worked is used first afterwards.
    HINTERNET viaProxy = nullptr, direct = nullptr;
    std::atomic<bool> preferDirect{ false };
    std::wstring host, basePath;
    INTERNET_PORT port = 0;
    bool https = false;
    ~Impl() {
        if (viaProxy) WinHttpCloseHandle(viaProxy);
        if (direct) WinHttpCloseHandle(direct);
    }

    HttpResult SendOn(HINTERNET session, const wchar_t* verb, const std::string& path, const std::string* body,
                      int timeoutSec, const char* contentType, DWORD& winErr) {
        HttpResult r;
        winErr = 0;
        HINTERNET conn = WinHttpConnect(session, host.c_str(), port, 0);
        if (!conn) { winErr = GetLastError(); r.error = "connect: " + SysErrorText(); return r; }
        std::wstring fullPath = basePath + Widen(path);
        HINTERNET req = WinHttpOpenRequest(conn, verb, fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
        if (!req) { winErr = GetLastError(); r.error = "open request: " + SysErrorText(); WinHttpCloseHandle(conn); return r; }
        int connectMs = std::min(15000, timeoutSec * 1000);
        WinHttpSetTimeouts(req, connectMs, connectMs, 60000, timeoutSec * 1000);
        std::wstring headers = L"Cache-Control: no-store\r\n";
        if (contentType) headers += L"Content-Type: " + Widen(contentType) + L"\r\n";
        BOOL sent = WinHttpSendRequest(req, headers.c_str(), (DWORD)-1L,
                                       body ? (LPVOID)body->data() : WINHTTP_NO_REQUEST_DATA,
                                       body ? (DWORD)body->size() : 0, body ? (DWORD)body->size() : 0, 0);
        if (!sent || !WinHttpReceiveResponse(req, nullptr)) {
            winErr = GetLastError();
            r.error = SysErrorText();
        } else {
            DWORD status = 0, len = sizeof(status);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &len, nullptr);
            r.status = (int)status;
            std::vector<char> buf(64 * 1024);
            for (;;) {
                DWORD got = 0;
                if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &got)) { r.error = SysErrorText(); break; }
                if (got == 0) { r.ok = true; break; }
                r.body.append(buf.data(), got);
            }
        }
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        return r;
    }

    HttpResult Send(const wchar_t* verb, const std::string& path, const std::string* body, int timeoutSec, const char* contentType) {
        bool directFirst = preferDirect;
        HINTERNET first = directFirst ? direct : viaProxy, second = directFirst ? viaProxy : direct;
        DWORD err = 0;
        HttpResult r = SendOn(first, verb, path, body, timeoutSec, contentType, err);
        if (r.ok || !NotConnected(err) || !second) return r;
        HttpResult r2 = SendOn(second, verb, path, body, timeoutSec, contentType, err);
        if (r2.ok) { preferDirect = !directFirst; return r2; }
        return r;
    }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;

bool HttpClient::Init(const std::string& baseUrl, std::string& err, HttpRoute route) {
    base_ = baseUrl;
    std::wstring url = Widen(baseUrl);
    URL_COMPONENTS uc{ sizeof(uc) };
    wchar_t host[256]{}, path[2048]{};
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) { err = "invalid URL: " + baseUrl; return false; }
    impl_->https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    impl_->host = host;
    impl_->port = uc.nPort;
    impl_->basePath = path;
    while (!impl_->basePath.empty() && impl_->basePath.back() == L'/') impl_->basePath.pop_back();
    if (route == HttpRoute::Proxy && ConfiguredProxy(baseUrl).empty()) { err = "no proxy configured"; return false; }
    if (route != HttpRoute::Direct) impl_->viaProxy = OpenSession(WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY);
    if (route != HttpRoute::Proxy) impl_->direct = OpenSession(WINHTTP_ACCESS_TYPE_NO_PROXY);
    if (!impl_->viaProxy && !impl_->direct) { err = "WinHttpOpen failed: " + SysErrorText(); return false; }
    if (!impl_->viaProxy) impl_->preferDirect = true;
    return true;
}

HttpResult HttpClient::Get(const std::string& path, int t) { return impl_->Send(L"GET", path, nullptr, t, nullptr); }
HttpResult HttpClient::Post(const std::string& path, const std::string& body, int t, const char* ct) { return impl_->Send(L"POST", path, &body, t, ct); }

} // namespace rc

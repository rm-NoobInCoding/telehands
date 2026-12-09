// CPPHTTPLIB_OPENSSL_SUPPORT comes from CMakeLists.txt for every file. Defining it here only would give httplib's classes
// two different layouts in one binary (agent/server.cpp includes httplib.h too) and crash the HTTPS client.
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#error "CPPHTTPLIB_OPENSSL_SUPPORT must be defined for the whole Linux build (see CMakeLists.txt)"
#endif
#include <httplib.h>
#include "transport.h"
#include "resolver_posix.h"
#include "../common/util.h"
#include <filesystem>

namespace rc {

namespace {

// OpenSSL built by vcpkg looks for certificates under its own build prefix, so point it at the
// distribution's CA bundle explicitly.
std::string FindCaBundle() {
    std::string env = EnvVar("SSL_CERT_FILE");
    if (!env.empty()) return env;
    const char* candidates[] = {
        "/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu, Arch, Gentoo
        "/etc/pki/tls/certs/ca-bundle.crt",                   // Fedora, RHEL, CentOS
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // RHEL 7+
        "/etc/ssl/ca-bundle.pem",                             // openSUSE
        "/etc/ssl/cert.pem",                                  // Alpine, macOS
        "/etc/pki/tls/cacert.pem",
    };
    std::error_code ec;
    for (auto c : candidates) if (std::filesystem::exists(c, ec)) return c;
    return {};
}

struct ProxyCfg { std::string host; int port = 0; std::string user, pass; };

ProxyCfg ProxyFromEnv(bool https, const std::string& host) {
    ProxyCfg p;
    std::string noProxy = EnvVar("no_proxy"); if (noProxy.empty()) noProxy = EnvVar("NO_PROXY");
    if (!noProxy.empty() && (noProxy == "*" || ("," + noProxy + ",").find("," + host + ",") != std::string::npos)) return p;
    std::string v = https ? EnvVar("https_proxy") : EnvVar("http_proxy");
    if (v.empty()) v = https ? EnvVar("HTTPS_PROXY") : EnvVar("HTTP_PROXY");
    if (v.empty()) return p;
    size_t s = v.find("://");
    if (s != std::string::npos) v = v.substr(s + 3);
    size_t at = v.rfind('@');
    if (at != std::string::npos) {
        std::string cred = v.substr(0, at);
        v = v.substr(at + 1);
        size_t c = cred.find(':');
        p.user = cred.substr(0, c);
        if (c != std::string::npos) p.pass = cred.substr(c + 1);
    }
    while (!v.empty() && v.back() == '/') v.pop_back();
    size_t colon = v.rfind(':');
    p.host = colon == std::string::npos ? v : v.substr(0, colon);
    p.port = colon == std::string::npos ? 8080 : std::atoi(v.c_str() + colon + 1);
    return p;
}

struct UrlParts { bool https = false; std::string schemeHostPort, host, basePath; };

bool ParseUrl(const std::string& url, UrlParts& u, std::string& err) {
    size_t s = url.find("://");
    if (s == std::string::npos) { err = "invalid URL (missing http:// or https://): " + url; return false; }
    std::string scheme = ToLowerAscii(url.substr(0, s));
    if (scheme != "http" && scheme != "https") { err = "unsupported URL scheme: " + scheme; return false; }
    size_t slash = url.find('/', s + 3);
    std::string hostPort = url.substr(s + 3, slash == std::string::npos ? std::string::npos : slash - s - 3);
    u.https = scheme == "https";
    u.schemeHostPort = scheme + "://" + hostPort;
    if (!hostPort.empty() && hostPort[0] == '[') u.host = hostPort.substr(0, hostPort.find(']') + 1);   // [IPv6]:port
    else u.host = hostPort.substr(0, hostPort.rfind(':'));
    u.basePath = slash == std::string::npos ? "" : url.substr(slash);
    while (!u.basePath.empty() && u.basePath.back() == '/') u.basePath.pop_back();
    return true;
}

} // namespace

std::string ConfiguredProxy(const std::string& url) {
    UrlParts u; std::string err;
    if (!ParseUrl(url, u, err)) return {};
    ProxyCfg p = ProxyFromEnv(u.https, u.host);
    return p.host.empty() ? std::string() : p.host + ":" + std::to_string(p.port);
}

struct HttpClient::Impl {
    std::string schemeHostPort, host, basePath, caBundle;
    bool https = false;
    ProxyCfg proxy;

    HttpResult Send(bool post, const std::string& path, const std::string* body, int timeoutSec, const char* contentType) {
        HttpResult r;
        // A fresh client per request: httplib::Client is not safe for concurrent requests.
        httplib::Client c(schemeHostPort);
        // Resolve ourselves: getaddrinfo in a static glibc binary would load the system's NSS modules.
        std::string ip, rerr;
        if (!ResolveHostNoNss(host, ip, rerr)) { r.error = rerr; return r; }
        if (ip != host) c.set_hostname_addr_map({ { host, ip } });   // TLS SNI/verification still use the host name
        c.set_connection_timeout(std::min(15, timeoutSec), 0);
        c.set_read_timeout(timeoutSec, 0);
        c.set_write_timeout(60, 0);
        c.set_follow_location(false);
        if (https) {
            if (!caBundle.empty()) c.set_ca_cert_path(caBundle.c_str());
            c.enable_server_certificate_verification(true);
        }
        if (!proxy.host.empty()) {
            std::string pip;
            if (!ResolveHostNoNss(proxy.host, pip, rerr)) { r.error = "proxy: " + rerr; return r; }
            c.set_proxy(pip, proxy.port);
            if (!proxy.user.empty()) c.set_proxy_basic_auth(proxy.user, proxy.pass);
        }
        httplib::Headers h{ {"Cache-Control", "no-store"}, {"User-Agent", "telehands"} };
        std::string full = basePath + path;
        auto res = post ? c.Post(full, h, *body, contentType) : c.Get(full, h);
        if (!res) {
            r.error = httplib::to_string(res.error());
            if (res.error() == httplib::Error::SSLServerVerification)
                r.error += caBundle.empty() ? " (no CA bundle found; set SSL_CERT_FILE)" : " (CA bundle: " + caBundle + ")";
            return r;
        }
        r.ok = true;
        r.status = res->status;
        r.body = std::move(res->body);
        r.location = res->get_header_value("Location");
        return r;
    }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;

bool HttpClient::Init(const std::string& baseUrl, std::string& err, HttpRoute route) {
    base_ = baseUrl;
    UrlParts u;
    if (!ParseUrl(baseUrl, u, err)) return false;
    impl_->https = u.https;
    impl_->schemeHostPort = u.schemeHostPort;
    impl_->host = u.host;
    impl_->basePath = u.basePath;
    if (impl_->https) impl_->caBundle = FindCaBundle();
    if (route != HttpRoute::Direct) impl_->proxy = ProxyFromEnv(impl_->https, impl_->host);
    if (route == HttpRoute::Proxy && impl_->proxy.host.empty()) {
        err = std::string("no proxy configured (") + (u.https ? "https_proxy" : "http_proxy") + " is not set)";
        return false;
    }
    return true;
}

HttpResult HttpClient::Get(const std::string& path, int t) { return impl_->Send(false, path, nullptr, t, nullptr); }
HttpResult HttpClient::Post(const std::string& path, const std::string& body, int t, const char* ct) { return impl_->Send(true, path, &body, t, ct); }

} // namespace rc

#include "network.h"
#include "../common/transport.h"
#include "../common/net.h"
#include "../common/crypto.h"
#include "../common/util.h"
#include <fstream>
#include <thread>

namespace rc {

namespace {

// Asks several independent services which IPv4 address our request comes from; the first answer wins.
// Short timeouts: on a blocked network we fall back quickly.
std::string AskPublicIPv4(HttpRoute route, std::string& err) {
    struct Source { const char* url; bool trace; };
    const Source sources[] = {
        { "https://1.1.1.1/cdn-cgi/trace", true },          // Cloudflare, no DNS needed
        { "https://api.ipify.org", false },
        { "https://checkip.amazonaws.com", false },
    };
    for (auto& s : sources) {
        HttpResult r = HttpGetUrl(s.url, 5, route);
        if (!r.ok || r.status != 200) { err = r.ok ? "HTTP " + std::to_string(r.status) : Trim(r.error); continue; }
        std::string ip;
        if (s.trace) {
            size_t p = r.body.find("ip=");
            if (p == std::string::npos) continue;
            ip = r.body.substr(p + 3, r.body.find('\n', p) - p - 3);
        } else ip = Trim(r.body);
        if (!ip.empty() && ip.find(':') == std::string::npos && ip.size() <= 15) return ip;   // IPv4 only
    }
    if (err.empty()) err = "no IPv4 address reported";
    return {};
}

} // namespace

PublicIp FindPublicIPv4() {
    // Asked through a proxy, the services report the proxy's address, which never reaches this machine. So ask
    // directly, and (at the same time) through the proxy, if one is set, only to tell the user about it.
    PublicIp p;
    const std::string proxy = ConfiguredProxy("https://api.ipify.org");
    std::string viaProxy, proxyErr;
    std::thread t;
    if (!proxy.empty()) t = std::thread([&] { viaProxy = AskPublicIPv4(HttpRoute::Proxy, proxyErr); });
    p.ip = AskPublicIPv4(HttpRoute::Direct, p.error);
    if (t.joinable()) t.join();
    if (!viaProxy.empty() && viaProxy != p.ip) { p.proxy = proxy; p.proxyIp = viaProxy; }
    if (!p.ip.empty()) p.error.clear();
    else if (!viaProxy.empty()) p.error = "this machine reaches the internet only through the proxy";
    return p;
}

bool IsLocalAddress(const std::string& ip) {
    for (auto& i : LocalIPv4()) if (i.ip == ip) return true;
    return false;
}

static bool Ping(const std::string& baseUrl, int timeoutSec, HttpRoute route) {
    std::string nonce = RandomToken(12), err;
    HttpClient c;
    if (!c.Init(baseUrl, err, route)) return false;
    HttpResult r = c.Get("/rc/ping?n=" + nonce, timeoutSec);
    return r.ok && r.status == 200 && r.body == "rc-pong " + nonce;
}

bool ProbeOwnServer(const std::string& ip, int port, HttpRoute route) {
    return Ping("http://" + ip + ":" + std::to_string(port), 5, route);
}

bool RunningInWsl() {
#ifdef _WIN32
    return false;
#else
    std::ifstream f("/proc/sys/kernel/osrelease");
    std::string release;
    std::getline(f, release);
    return ToLowerAscii(release).find("microsoft") != std::string::npos;
#endif
}

Probe ProbePublicAddressEx(const std::string& address) {
    std::string base = address.find("://") != std::string::npos ? address : "http://" + address;
    std::string nonce = RandomToken(12), err;
    HttpClient c;
    if (!c.Init(base, err)) return Probe::Unknown;
    HttpResult r = c.Get("/rc/ping?n=" + nonce, 15);
    if (r.ok && r.status == 200 && r.body == "rc-pong " + nonce) return Probe::Ok;
    // The relay answered but could not reach us (e.g. localhost.run "no tunnel" 502): the route is really gone.
    if (r.ok && (r.status == 502 || r.status == 503 || r.status == 504 || r.status == 530 || r.status == 404)) return Probe::Down;
    return Probe::Unknown;   // timeout / network trouble on our side: says nothing about the relay
}

} // namespace rc

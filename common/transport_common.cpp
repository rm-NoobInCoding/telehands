#include "transport.h"
#include "util.h"

namespace rc {

bool SplitUrl(const std::string& url, std::string& base, std::string& path) {
    size_t s = url.find("://");
    if (s == std::string::npos) return false;
    size_t slash = url.find('/', s + 3);
    base = url.substr(0, slash);
    path = slash == std::string::npos ? "/" : url.substr(slash);
    return true;
}

std::string NormalizeUrl(std::string a, int defaultPort) {
    a = Trim(a);
    while (!a.empty() && a.back() == '/') a.pop_back();
    if (a.empty() || a.find("://") != std::string::npos) return a;
    size_t slash = a.find('/');
    std::string host = a.substr(0, slash), rest = slash == std::string::npos ? "" : a.substr(slash);
    bool hasPort = host.find(':') != std::string::npos;
    bool numeric = host.find_first_not_of("0123456789.:") == std::string::npos;
    if (numeric || hasPort || host == "localhost") return "http://" + host + (hasPort ? "" : ":" + std::to_string(defaultPort)) + rest;
    return "https://" + a;
}

HttpResult HttpGetUrl(const std::string& url, int timeoutSec, HttpRoute route) {
    std::string cur = url;
    for (int hop = 0; hop < 6; ++hop) {
        std::string base, path, err;
        HttpResult r;
        if (!SplitUrl(cur, base, path)) { r.error = "invalid URL: " + cur; return r; }
        HttpClient c;
        if (!c.Init(base, err, route)) { r.error = err; return r; }
        r = c.Get(path, timeoutSec);
        if (!(r.ok && r.status >= 300 && r.status < 400 && !r.location.empty())) return r;
        // follow the redirect (absolute or host-relative Location)
        cur = r.location.find("://") != std::string::npos ? r.location : base + (r.location[0] == '/' ? "" : "/") + r.location;
    }
    HttpResult r;
    r.error = "too many redirects";
    return r;
}

} // namespace rc

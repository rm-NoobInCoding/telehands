#pragma once
// Minimal HTTP(S) client used by both programs.
//   Windows: WinHTTP (system proxy settings + Windows certificate store, no OpenSSL; follows redirects itself).
//   Linux:   cpp-httplib + static OpenSSL (system CA bundle, HTTPS_PROXY/https_proxy honoured, NSS-free DNS).
#include <string>
#include <memory>

namespace rc {

struct HttpResult {
    bool ok = false;          // transport succeeded (any HTTP status)
    int status = 0;
    std::string body;
    std::string location;     // Location header of a redirect (Linux only; WinHTTP follows redirects)
    std::string error;        // transport error text when !ok
};

// Which way requests go.
//   Auto:   the proxy settings (Windows: system proxy, falling back to direct; Linux: http(s)_proxy), else direct.
//   Direct: never through a proxy.
//   Proxy:  only through the configured proxy; Init fails if there is none.
enum class HttpRoute { Auto, Direct, Proxy };

// The proxy configured for this URL ("host:port", a PAC script, automatic detection); empty if none.
std::string ConfiguredProxy(const std::string& url);

class HttpClient {
public:
    HttpClient();
    ~HttpClient();
    // e.g. https://x.trycloudflare.com or http://10.0.0.5:8765
    bool Init(const std::string& baseUrl, std::string& err, HttpRoute route = HttpRoute::Auto);
    HttpResult Get(const std::string& path, int timeoutSec);
    HttpResult Post(const std::string& path, const std::string& body, int timeoutSec,
                    const char* contentType = "application/octet-stream");   // thread-safe
    const std::string& BaseUrl() const { return base_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string base_;
};

// Splits "https://host:port/a/b?c" into "https://host:port" and "/a/b?c".
bool SplitUrl(const std::string& url, std::string& base, std::string& path);
// Turns an address as people type it into a base URL: a full URL stays as it is; "85.12.4.7" or "host:port" (with a
// path or not) becomes http://...:port (defaultPort when none is given); a bare domain name becomes https://, because
// tunnels and reverse proxies serve HTTPS. Trailing slashes are removed.
std::string NormalizeUrl(std::string address, int defaultPort);
// GET a full URL, following up to 5 redirects.
HttpResult HttpGetUrl(const std::string& url, int timeoutSec, HttpRoute route = HttpRoute::Auto);

} // namespace rc

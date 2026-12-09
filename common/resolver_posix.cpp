#include "resolver_posix.h"
#include "../common/util.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <fstream>
#include <sstream>
#include <vector>
#include <map>
#include <mutex>
#include <chrono>
#include <random>
#include <cstring>

namespace rc {

namespace {

using Clock = std::chrono::steady_clock;

struct CacheEntry { std::string ip; Clock::time_point expires; };
std::mutex g_mu;
std::map<std::string, CacheEntry> g_cache;

bool IsNumeric(const std::string& h) {
    in6_addr a6; in_addr a4;
    return inet_pton(AF_INET, h.c_str(), &a4) == 1 || inet_pton(AF_INET6, h.c_str(), &a6) == 1;
}

bool FromHostsFile(const std::string& host, std::string& ip) {
    std::ifstream f("/etc/hosts");
    std::string line, lhost = ToLowerAscii(host);
    std::string v6;
    while (std::getline(f, line)) {
        line = line.substr(0, line.find('#'));
        std::istringstream in(line);
        std::string addr, name;
        if (!(in >> addr)) continue;
        while (in >> name) {
            if (ToLowerAscii(name) != lhost) continue;
            if (addr.find(':') == std::string::npos) { ip = addr; return true; }
            if (v6.empty()) v6 = addr;
        }
    }
    if (!v6.empty()) { ip = v6; return true; }
    if (lhost == "localhost") { ip = "127.0.0.1"; return true; }
    return false;
}

struct ResolvConf { std::vector<std::string> servers, search; };

ResolvConf ReadResolvConf() {
    ResolvConf rc;
    std::ifstream f("/etc/resolv.conf");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream in(line);
        std::string key, val;
        if (!(in >> key)) continue;
        if (key == "nameserver" && (in >> val)) rc.servers.push_back(val);
        else if (key == "search" || key == "domain") while (in >> val) rc.search.push_back(val);
    }
    if (rc.servers.empty()) rc.servers.push_back("127.0.0.1");
    return rc;
}

std::string BuildQuery(const std::string& name, uint16_t id, uint16_t qtype) {
    std::string q;
    auto u16 = [&](uint16_t v) { q += char(v >> 8); q += char(v & 0xFF); };
    u16(id); u16(0x0100); u16(1); u16(0); u16(0); u16(0);   // recursion desired, one question
    size_t start = 0;
    while (start < name.size()) {
        size_t dot = name.find('.', start);
        std::string label = name.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (label.empty() || label.size() > 63) break;
        q += char(label.size());
        q += label;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    q += '\0';
    u16(qtype); u16(1);
    return q;
}

// Skips a (possibly compressed) domain name; returns false on malformed data.
bool SkipName(const std::string& m, size_t& p) {
    for (int guard = 0; guard < 128 && p < m.size(); ++guard) {
        uint8_t len = (uint8_t)m[p];
        if (len == 0) { ++p; return true; }
        if ((len & 0xC0) == 0xC0) { p += 2; return p <= m.size(); }
        p += 1 + len;
    }
    return false;
}

// Parses a DNS response; returns the first address of type qtype. truncated=true if TC is set.
bool ParseResponse(const std::string& m, uint16_t id, uint16_t qtype, std::string& ip, bool& truncated, bool& nxdomain) {
    truncated = nxdomain = false;
    if (m.size() < 12) return false;
    auto u16 = [&](size_t p) { return (uint16_t)(((uint8_t)m[p] << 8) | (uint8_t)m[p + 1]); };
    if (u16(0) != id) return false;
    uint16_t flags = u16(2);
    truncated = flags & 0x0200;
    int rcode = flags & 0x0F;
    if (rcode == 3) { nxdomain = true; return false; }
    if (rcode != 0) return false;
    uint16_t qd = u16(4), an = u16(6);
    size_t p = 12;
    for (int i = 0; i < qd; ++i) { if (!SkipName(m, p)) return false; p += 4; }
    for (int i = 0; i < an; ++i) {
        if (!SkipName(m, p) || p + 10 > m.size()) return false;
        uint16_t type = u16(p), rdlen = u16(p + 8);
        p += 10;
        if (p + rdlen > m.size()) return false;
        if (type == qtype && ((qtype == 1 && rdlen == 4) || (qtype == 28 && rdlen == 16))) {
            char buf[INET6_ADDRSTRLEN];
            inet_ntop(qtype == 1 ? AF_INET : AF_INET6, m.data() + p, buf, sizeof(buf));
            ip = buf;
            return true;
        }
        p += rdlen;   // CNAMEs etc.: the recursive resolver already included the final records
    }
    return false;
}

bool MakeAddr(const std::string& server, sockaddr_storage& ss, socklen_t& len) {
    std::memset(&ss, 0, sizeof(ss));
    auto* a4 = reinterpret_cast<sockaddr_in*>(&ss);
    auto* a6 = reinterpret_cast<sockaddr_in6*>(&ss);
    if (inet_pton(AF_INET, server.c_str(), &a4->sin_addr) == 1) { a4->sin_family = AF_INET; a4->sin_port = htons(53); len = sizeof(*a4); return true; }
    std::string s = server.substr(0, server.find('%'));
    if (inet_pton(AF_INET6, s.c_str(), &a6->sin6_addr) == 1) { a6->sin6_family = AF_INET6; a6->sin6_port = htons(53); len = sizeof(*a6); return true; }
    return false;
}

bool WaitFd(int fd, short ev, int ms) { pollfd p{ fd, ev, 0 }; return poll(&p, 1, ms) == 1; }

std::string QueryUdp(const std::string& server, const std::string& q) {
    sockaddr_storage ss; socklen_t len;
    if (!MakeAddr(server, ss, len)) return {};
    int fd = socket(ss.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};
    std::string resp;
    if (sendto(fd, q.data(), q.size(), 0, reinterpret_cast<sockaddr*>(&ss), len) == (ssize_t)q.size() && WaitFd(fd, POLLIN, 3000)) {
        char buf[4096];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) resp.assign(buf, (size_t)n);
    }
    close(fd);
    return resp;
}

std::string QueryTcp(const std::string& server, const std::string& q) {
    sockaddr_storage ss; socklen_t len;
    if (!MakeAddr(server, ss, len)) return {};
    int fd = socket(ss.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};
    std::string resp;
    if (connect(fd, reinterpret_cast<sockaddr*>(&ss), len) == 0) {
        std::string msg; msg += char(q.size() >> 8); msg += char(q.size() & 0xFF); msg += q;
        if (send(fd, msg.data(), msg.size(), MSG_NOSIGNAL) == (ssize_t)msg.size()) {
            std::string all; char buf[4096];
            while (WaitFd(fd, POLLIN, 3000)) {
                ssize_t n = recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                all.append(buf, (size_t)n);
                if (all.size() >= 2 && all.size() >= 2u + (((uint8_t)all[0] << 8) | (uint8_t)all[1])) break;
            }
            if (all.size() > 2) resp = all.substr(2);
        }
    }
    close(fd);
    return resp;
}

bool QueryDns(const ResolvConf& conf, const std::string& name, std::string& ip, bool& nxdomain) {
    static std::mt19937 rng((unsigned)Clock::now().time_since_epoch().count());
    nxdomain = false;
    for (uint16_t qtype : { (uint16_t)1, (uint16_t)28 }) {          // A first, then AAAA
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (auto& server : conf.servers) {
                uint16_t id = (uint16_t)rng();
                std::string q = BuildQuery(name, id, qtype);
                std::string r = QueryUdp(server, q);
                bool tc = false, nx = false;
                if (!r.empty() && ParseResponse(r, id, qtype, ip, tc, nx)) return true;
                if (tc) { r = QueryTcp(server, q); if (!r.empty() && ParseResponse(r, id, qtype, ip, tc, nx)) return true; }
                if (nx) { nxdomain = true; goto next_type; }   // authoritative "no such name": don't retry
                if (!r.empty()) goto next_type;                 // answered without this record type
            }
        }
    next_type:;
    }
    return false;
}

} // namespace

bool ResolveHostNoNss(const std::string& hostIn, std::string& ip, std::string& err) {
    std::string host = hostIn;
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    if (IsNumeric(host)) { ip = host; return true; }
    if (FromHostsFile(host, ip)) return true;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_cache.find(host);
        if (it != g_cache.end() && Clock::now() < it->second.expires) { ip = it->second.ip; return true; }
    }
    ResolvConf conf = ReadResolvConf();
    std::vector<std::string> names{ host };
    if (host.find('.') == std::string::npos) for (auto& s : conf.search) names.push_back(host + "." + s);
    if (host.back() == '.') names = { host.substr(0, host.size() - 1) };
    for (auto& n : names) {
        bool nx;
        if (QueryDns(conf, n, ip, nx)) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_cache[host] = { ip, Clock::now() + std::chrono::minutes(5) };
            return true;
        }
    }
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_cache.find(host);
    if (it != g_cache.end()) { ip = it->second.ip; return true; }   // DNS hiccup: keep using the last known address
    err = "cannot resolve host " + host + " (DNS servers: ";
    for (size_t i = 0; i < conf.servers.size(); ++i) err += (i ? ", " : "") + conf.servers[i];
    err += ")";
    return false;
}

} // namespace rc

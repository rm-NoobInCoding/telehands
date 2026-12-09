#include "net.h"
#include "protocol.h"
#include "crypto.h"
#include "util.h"
#include <cstring>
#include <chrono>
#include <set>
#include <algorithm>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
using sock_t = SOCKET;
static void CloseSock(sock_t s) { closesocket(s); }
static bool BadSock(sock_t s) { return s == INVALID_SOCKET; }
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include "resolver_posix.h"
using sock_t = int;
static void CloseSock(sock_t s) { close(s); }
static bool BadSock(sock_t s) { return s < 0; }
#endif

namespace rc {

bool NetInit() {
#ifdef _WIN32
    static bool done = [] { WSADATA w; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    return done;
#else
    return true;
#endif
}

static std::string Ntop(const in_addr& a) {
    char b[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a, b, sizeof(b));
    return b;
}

std::vector<NetIf> LocalIPv4() {
    NetInit();
    std::vector<NetIf> out;
#ifdef _WIN32
    ULONG size = 16 * 1024;
    std::vector<char> buf(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &size) == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        if (GetAdaptersAddresses(AF_INET, flags, nullptr, aa, &size) != NO_ERROR) return out;
    }
    for (auto* a = aa; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            in_addr ip = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr;
            uint32_t host = ntohl(ip.s_addr);
            if ((host >> 16) == 0xA9FE) continue;   // 169.254/16
            uint32_t mask = u->OnLinkPrefixLength == 0 ? 0 : (0xFFFFFFFFu << (32 - u->OnLinkPrefixLength));
            in_addr bc; bc.s_addr = htonl(host | ~mask);
            out.push_back({ Ntop(ip), Ntop(bc) });
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (auto* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || (a->ifa_flags & IFF_LOOPBACK) || !(a->ifa_flags & IFF_UP)) continue;
        in_addr ip = reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr;
        if ((ntohl(ip.s_addr) >> 16) == 0xA9FE) continue;
        std::string bc;
        if ((a->ifa_flags & IFF_BROADCAST) && a->ifa_broadaddr) bc = Ntop(reinterpret_cast<sockaddr_in*>(a->ifa_broadaddr)->sin_addr);
        std::string s = Ntop(ip);
        if (s.rfind("172.17.", 0) == 0) continue;   // docker0
        out.push_back({ s, bc });
    }
    freeifaddrs(list);
#endif
    return out;
}

std::string DefaultRouteIPv4() {
    NetInit();
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (BadSock(s)) return {};
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    inet_pton(AF_INET, "1.1.1.1", &to.sin_addr);
    std::string ip;
    if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) {   // UDP connect only picks the route; sends nothing
        sockaddr_in me{};
        socklen_t len = sizeof(me);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0 && me.sin_addr.s_addr != 0) ip = Ntop(me.sin_addr);
    }
    CloseSock(s);
    return ip;
}

bool IsPublicIPv4(const std::string& ip) {
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return false;
    const uint32_t h = ntohl(a.s_addr);
    auto in = [h](uint32_t net, int bits) { return (h >> (32 - bits)) == (net >> (32 - bits)); };
    return !(in(0x00000000, 8) || in(0x0A000000, 8) || in(0x64400000, 10) || in(0x7F000000, 8) ||   // 0/8 10/8 100.64/10 127/8
             in(0xA9FE0000, 16) || in(0xAC100000, 12) || in(0xC0000000, 24) || in(0xC0000200, 24) || // 169.254 172.16/12 192.0.0 192.0.2
             in(0xC0A80000, 16) || in(0xC6120000, 15) || in(0xC6336400, 24) || in(0xCB007100, 24) || // 192.168 198.18/15 198.51.100 203.0.113
             h >= 0xE0000000);                                                                       // multicast, reserved
}

static bool WaitReadable(sock_t s, int ms) {
#ifdef _WIN32
    WSAPOLLFD p{ s, POLLRDNORM, 0 };
    return WSAPoll(&p, 1, ms) == 1;
#else
    pollfd p{ s, POLLIN, 0 };
    return poll(&p, 1, ms) == 1;
#endif
}

bool RunDiscoveryResponder(const std::function<std::string()>& reply, const std::atomic<bool>& stop, std::string& err) {
    NetInit();
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (BadSock(s)) { err = "cannot create UDP socket"; return false; }
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kDiscoveryPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        err = "UDP port " + std::to_string(kDiscoveryPort) + " is in use (another Telehands agent on this machine?)";
        CloseSock(s);
        return false;
    }
    char buf[512];
    while (!stop) {
        if (!WaitReadable(s, 300)) continue;
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        int n = (int)recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) continue;
        std::string msg(buf, (size_t)n);
        if (msg.rfind("RCDISC1 ", 0) != 0 || msg.size() > 100) continue;
        std::string answer = "RCHERE1 " + msg.substr(8) + " " + reply();
        sendto(s, answer.data(), (int)answer.size(), 0, reinterpret_cast<sockaddr*>(&from), fl);
    }
    CloseSock(s);
    return true;
}

std::vector<DiscoveryReply> DiscoverAgents(int waitMs) {
    NetInit();
    std::vector<DiscoveryReply> out;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (BadSock(s)) return out;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    std::string nonce = RandomToken(9);
    std::string req = "RCDISC1 " + nonce;

    std::set<std::string> targets = { "255.255.255.255", "127.0.0.1" };
    for (auto& i : LocalIPv4()) if (!i.broadcast.empty()) targets.insert(i.broadcast);
    auto sendAll = [&] {
        for (auto& t : targets) {
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(kDiscoveryPort);
            inet_pton(AF_INET, t.c_str(), &to.sin_addr);
            sendto(s, req.data(), (int)req.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        }
    };
    sendAll();
    std::set<std::string> seen;
    auto start = std::chrono::steady_clock::now();
    bool resent = false;
    char buf[1024];
    for (;;) {
        int elapsed = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (elapsed >= waitMs) break;
        if (!resent && elapsed > waitMs / 2) { sendAll(); resent = true; }   // UDP may drop the first one
        if (!WaitReadable(s, std::min(100, waitMs - elapsed))) continue;
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        int n = (int)recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) continue;
        std::string msg(buf, (size_t)n);
        std::string prefix = "RCHERE1 " + nonce + " ";
        if (msg.rfind(prefix, 0) != 0) continue;
        std::string payload = msg.substr(prefix.size());
        std::string key = Ntop(from.sin_addr) + "|" + payload;
        if (!seen.insert(key).second) continue;
        out.push_back({ Ntop(from.sin_addr), payload });
    }
    CloseSock(s);
    return out;
}

// ---------------------------------------------------------------- TCP
long long TcpConnect(const std::string& host, int port, int timeoutMs, std::string& err) {
    NetInit();
    std::string ip;
#ifdef _WIN32
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) { err = "cannot resolve " + host; return -1; }
    ip = Ntop(reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr);
    freeaddrinfo(res);
#else
    if (!ResolveHostNoNss(host, ip, err)) return -1;
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) { err = "IPv4 address needed for " + host; return -1; }
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (BadSock(s)) { err = "socket failed"; return -1; }
    // non-blocking connect with timeout
#ifdef _WIN32
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
#else
    int fl = fcntl(s, F_GETFL, 0); fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
    connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
#ifdef _WIN32
    WSAPOLLFD p{ s, POLLWRNORM, 0 };
    bool ok = WSAPoll(&p, 1, timeoutMs) == 1 && !(p.revents & (POLLERR | POLLHUP));
    nb = 0; ioctlsocket(s, FIONBIO, &nb);
#else
    pollfd p{ s, POLLOUT, 0 };
    bool ok = poll(&p, 1, timeoutMs) == 1;
    int soerr = 0; socklen_t sl = sizeof(soerr);
    if (ok) { getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl); ok = soerr == 0; }
    fcntl(s, F_SETFL, fl);
#endif
    if (!ok) { CloseSock(s); err = "cannot connect to " + host + ":" + std::to_string(port); return -1; }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    return (long long)s;
}

int TcpSend(long long s, const char* data, int len) {
    int sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = send((sock_t)s, data + sent, len - sent, 0);
#else
        int n = (int)send((sock_t)s, data + sent, len - sent, MSG_NOSIGNAL);
#endif
        if (n <= 0) return -1;
        sent += n;
    }
    return len;
}

int TcpRecv(long long s, char* buf, int len, int timeoutMs) {
    if (timeoutMs >= 0 && !WaitReadable((sock_t)s, timeoutMs)) return -2;
    int n = (int)recv((sock_t)s, buf, len, 0);
    return n < 0 ? -1 : n;
}

void TcpShutdownWrite(long long s) {
#ifdef _WIN32
    shutdown((sock_t)s, SD_SEND);
#else
    shutdown((sock_t)s, SHUT_WR);
#endif
}

void TcpClose(long long s) { if (s >= 0) CloseSock((sock_t)s); }

void TcpPipe(long long a, long long b) {
    auto pump = [](long long from, long long to) {
        char buf[32768];
        for (;;) {
            int n = TcpRecv(from, buf, sizeof(buf), -1);
            if (n <= 0 || TcpSend(to, buf, n) < 0) break;
        }
        TcpShutdownWrite(to);
    };
    std::thread t(pump, a, b);
    pump(b, a);
    t.join();
    TcpClose(a);
    TcpClose(b);
}

} // namespace rc

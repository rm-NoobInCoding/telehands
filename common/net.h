#pragma once
// Network helpers shared by rc-agent and rc-mcp: local interfaces and LAN discovery.
#include <string>
#include <vector>
#include <functional>
#include <atomic>

namespace rc {

struct NetIf {
    std::string ip;          // IPv4 address
    std::string broadcast;   // directed broadcast address of its subnet
};

bool NetInit();                          // WSAStartup on Windows
std::vector<NetIf> LocalIPv4();          // up, non-loopback, non-link-local interfaces
std::string DefaultRouteIPv4();          // this machine's address on the interface that leads to the internet
bool IsPublicIPv4(const std::string& ip);   // globally routable (not private, CGNAT/Tailscale, loopback, link-local, ...)

struct DiscoveryReply {
    std::string ip;          // where the reply came from
    std::string payload;     // JSON sent by the agent
};

// Agent side: answers discovery broadcasts until `stop` is set. reply() returns the JSON payload.
// Returns false (with err) if the UDP port cannot be opened.
bool RunDiscoveryResponder(const std::function<std::string()>& reply, const std::atomic<bool>& stop, std::string& err);

// Client side: broadcasts a discovery request on every interface and collects replies for waitMs.
std::vector<DiscoveryReply> DiscoverAgents(int waitMs);

// ---- minimal blocking TCP (used by the bore relay client) ----
// Resolves without glibc NSS on Linux. Returns -1 on failure (err set).
long long TcpConnect(const std::string& host, int port, int timeoutMs, std::string& err);
int TcpSend(long long s, const char* data, int len);          // sends everything; returns len or -1
int TcpRecv(long long s, char* buf, int len, int timeoutMs);  // >0 bytes, 0 = closed, -1 = error, -2 = timeout
void TcpShutdownWrite(long long s);
void TcpClose(long long s);
// Copies bytes both ways until both directions are closed, then closes both sockets.
void TcpPipe(long long a, long long b);

} // namespace rc

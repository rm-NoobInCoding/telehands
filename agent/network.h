#pragma once
#include <string>
#include "../common/transport.h"

namespace rc {

struct PublicIp {
    std::string ip;        // this machine's own public IPv4, asked without any proxy; empty if that failed (see error)
    std::string proxy;     // set when internet traffic goes through a proxy that the internet sees as another address:
    std::string proxyIp;   //   the proxy setting and that address (the proxy's, not ours)
    std::string error;
};
// Finds the public IPv4 address of this machine, and whether a proxy is in use. Takes at most ~15 s.
PublicIp FindPublicIPv4();
// True if one of this machine's own interfaces holds `ip` (no NAT in between).
bool IsLocalAddress(const std::string& ip);
// Connects to http://ip:port/rc/ping and checks our own server answers. Route Proxy sends the request through the
// proxy, so it arrives from outside; Direct connects from this machine itself.
bool ProbeOwnServer(const std::string& ip, int port, HttpRoute route);
// True when running in WSL (its default NAT networking cannot accept connections from outside Windows).
bool RunningInWsl();
// Checks that the agent answers through a public address ("https://..." or "host:port").
enum class Probe { Ok, Down, Unknown };   // Down = the relay itself says the route is gone; Unknown = no answer at all
Probe ProbePublicAddressEx(const std::string& address);
inline bool ProbePublicAddress(const std::string& address) { return ProbePublicAddressEx(address) == Probe::Ok; }

} // namespace rc

#pragma once
// Relays that make the agent reachable from anywhere without a public IP.
// They only forward bytes: everything is end-to-end encrypted with the ID-derived session key.
//   localhost.run  - SSH reverse tunnel through the system's ssh client (Windows 10+/Linux), https://xxxx.lhr.life
//   bore           - built-in client for the bore protocol (bore.pub or a self-hosted `bore server`), host:port
//   your own relay - rc-relay on your own server (relay_client.cpp): http(s)://relay/<slot>
#include <string>
#include <memory>
#include <vector>
#include <functional>
#include "server.h"

namespace rc {

class Tunnel {
public:
    virtual ~Tunnel() = default;
    virtual std::string Name() const = 0;
    // Starts forwarding to 127.0.0.1:localPort. Returns the public address ("https://..." or "host:port"), or empty + err.
    virtual std::string Start(int localPort, std::string& err) = 0;
    virtual bool Alive() const = 0;
    virtual void Stop() = 0;
    // True when the tunnel reconnects by itself and keeps its address; Alive() false then means it gave up for good.
    virtual bool Reconnects() const { return false; }
    // The current public address, when Reconnects() (it changes only in rare cases).
    virtual std::string Address() const { return {}; }
};

std::unique_ptr<Tunnel> MakeLocalhostRunTunnel();
std::unique_ptr<Tunnel> MakeBoreTunnel(const std::string& server);   // "bore.pub" or "host[:port]"
// Your own relay (rc-relay). The agent connects out to it and answers the requests it forwards in-process through
// `handler`, so Start's localPort is not used. server: as typed ("relay.example.com", "203.0.113.5:8766", a URL).
// name: this machine's name, shown in the relay's log.
using ForwardHandler = std::function<void(const ForwardedRequest&, ForwardedResponse&)>;
std::unique_ptr<Tunnel> MakeOwnRelayTunnel(const std::string& server, const std::string& token, const std::string& name,
                                           ForwardHandler handler);

} // namespace rc

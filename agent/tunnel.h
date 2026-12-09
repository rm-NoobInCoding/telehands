#pragma once
// Free public relays that make the agent reachable from anywhere without a public IP.
// They only forward bytes: everything is end-to-end encrypted with the ID-derived session key.
//   localhost.run  - SSH reverse tunnel through the system's ssh client (Windows 10+/Linux), https://xxxx.lhr.life
//   bore           - built-in client for the bore protocol (bore.pub or a self-hosted `bore server`), host:port
#include <string>
#include <memory>
#include <vector>

namespace rc {

class Tunnel {
public:
    virtual ~Tunnel() = default;
    virtual std::string Name() const = 0;
    // Starts forwarding to 127.0.0.1:localPort. Returns the public address ("https://..." or "host:port"), or empty + err.
    virtual std::string Start(int localPort, std::string& err) = 0;
    virtual bool Alive() const = 0;
    virtual void Stop() = 0;
};

std::unique_ptr<Tunnel> MakeLocalhostRunTunnel();
std::unique_ptr<Tunnel> MakeBoreTunnel(const std::string& server);   // "bore.pub" or "host[:port]"

} // namespace rc

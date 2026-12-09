#pragma once
// The agent's HTTP endpoint: PAKE handshake with the numeric ID, then sealed tool calls (common/protocol.h).
#include <nlohmann/json.hpp>
#include "../common/crypto.h"
#include <string>
#include <memory>
#include <thread>

namespace httplib { class Server; }

namespace rc {

using json = nlohmann::json;

class AgentServer {
public:
    AgentServer(const std::string& id, const json& info);
    ~AgentServer();
    // Binds to `bind` on `port`, or the next free port (up to +20). `port` receives the one used.
    bool Listen(const std::string& bind, int& port, std::string& err);
    void Start();    // serve in a background thread
    void Stop();
    int SessionCount();

private:
    struct State;
    std::unique_ptr<State> st_;
    std::unique_ptr<httplib::Server> svr_;
    std::thread thread_;
};

} // namespace rc

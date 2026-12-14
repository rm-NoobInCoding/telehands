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

// A request that reached the agent some other way than its own HTTP port (your own relay, agent/relay_client.cpp).
struct ForwardedRequest {
    std::string method;        // GET, POST
    std::string target;        // path and query, e.g. /rc/ping?n=x
    std::string body, contentType;
    std::string from;          // the client's address, for the log
};
struct ForwardedResponse {
    int status = 200;
    std::string body, contentType;
};

class AgentServer {
public:
    AgentServer(const std::string& id, const json& info);
    ~AgentServer();
    // Binds to `bind` on `port`, or the next free port (up to +20). `port` receives the one used.
    bool Listen(const std::string& bind, int& port, std::string& err);
    void Start();    // serve in a background thread
    void Stop();
    int SessionCount();
    // Answers a request in-process, exactly as the HTTP endpoint would. Thread-safe.
    void Dispatch(const ForwardedRequest& in, ForwardedResponse& out);

private:
    struct State;
    std::unique_ptr<State> st_;
    std::unique_ptr<httplib::Server> svr_;
    std::thread thread_;
};

} // namespace rc

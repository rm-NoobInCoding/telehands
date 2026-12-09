#pragma once
// Connections from rc-mcp to rc-agent instances (one per target machine).
#include <nlohmann/json.hpp>
#include <string>
#include <map>
#include <memory>
#include <mutex>

namespace rc {

using json = nlohmann::json;
struct Target;

class Targets {
public:
    // address: "" (find on the local network by ID), "192.168.1.20:8765", "85.12.4.7:8765" or "https://x.trycloudflare.com".
    // id: the 9-digit ID shown on the target (spaces allowed). Returns a description of the machine.
    bool Connect(const std::string& address, const std::string& id, std::string& description, std::string& err);
    bool Disconnect(const std::string& machine, std::string& err);
    void DisconnectAll();
    // Runs a tool on a machine (`machine` may be empty when exactly one is connected).
    bool Call(const std::string& machine, const std::string& tool, const json& args, int timeoutSec, json& result, std::string& err);
    std::string Describe();

private:
    std::shared_ptr<Target> Find(const std::string& machine, std::string& err);
    std::mutex mu_;
    std::map<std::string, std::shared_ptr<Target>> targets_;   // by lower-case machine name
};

} // namespace rc

#include "targets.h"
#include "../common/transport.h"
#include "../common/crypto.h"
#include "../common/net.h"
#include "../common/protocol.h"
#include "../common/util.h"
#include "../common/log.h"
#include <atomic>
#include <chrono>
#include <set>
#include <cctype>
#include <thread>
#include <vector>

namespace rc {

using Clock = std::chrono::steady_clock;

struct Target {
    std::string name, url, id;
    json info;
    HttpClient http;
    std::mutex mu;              // guards session/key (re-handshakes)
    std::string session;
    Key key{};
    std::atomic<uint64_t> seq{ 0 };
    // Largest request body sent in one piece. Some relays reset requests above ~64 KB; once that is seen,
    // bigger requests are uploaded in parts of kSmallPart bytes.
    std::atomic<size_t> maxBody{ 64u * 1024 * 1024 };
};

constexpr size_t kSmallPart = 32 * 1024;

namespace {

std::string Digits(const std::string& s) {
    std::string d;
    for (char c : s) if (std::isdigit((unsigned char)c)) d += c;
    return d;
}

// "192.168.1.20" -> http://192.168.1.20:8765, "x.trycloudflare.com" -> https://x.trycloudflare.com
std::string NormalizeAddress(std::string a) {
    a = Trim(a);
    while (!a.empty() && a.back() == '/') a.pop_back();
    if (a.find("://") != std::string::npos) return a;
    std::string host = a.substr(0, a.find('/'));
    bool hasPort = host.find(':') != std::string::npos;
    bool numeric = !host.empty() && host.find_first_not_of("0123456789.:") == std::string::npos;
    if (numeric || hasPort || host == "localhost") return "http://" + a + (hasPort ? "" : ":" + std::to_string(kDefaultPort));
    return "https://" + a;   // a domain name: tunnels and reverse proxies serve HTTPS
}

struct Session { std::string session; Key key; json info; };

// PAKE with the ID, then the agent proves it knew the ID too.
bool Handshake(HttpClient& http, const std::string& id, Session& out, std::string& err, bool* transient = nullptr) {
    if (transient) *transient = false;
    auto netFail = [&](const HttpResult& res) {   // network error or tunnel/proxy 5xx: worth retrying
        bool t = !res.ok || res.status >= 500;
        if (transient) *transient = t;
        return t;
    };
    std::string sid = RandomToken(16);
    Bytes32 a, clientPub;
    if (!PakeStart(id, sid, a, clientPub)) { err = "PAKE failure"; return false; }
    HttpResult r = http.Post("/rc/pake1", json{ {"sid", sid}, {"Y", B64(clientPub)} }.dump(), 20, "application/json");
    if (!r.ok) { netFail(r); err = "cannot reach " + http.BaseUrl() + " (" + Trim(r.error) + ")"; return false; }
    auto apiError = [&](const HttpResult& res) {
        json j = json::parse(res.body, nullptr, false);
        if (res.status == 429) return "The target is refusing connections for " + std::to_string(j.is_object() ? j.value("retry_after", 60) : 60) +
                                      " s after several wrong IDs. Wait, then check the ID with the user.";
        if (res.status == 403) return std::string("Wrong ID. Ask the user to check the ID shown on the target machine.");
        if (res.status == 404) return "No Telehands agent at " + http.BaseUrl() + " (HTTP 404).";
        return "Unexpected answer from " + http.BaseUrl() + ": HTTP " + std::to_string(res.status) + (j.is_object() ? " " + j.value("error", std::string()) : "");
    };
    if (r.status != 200) { netFail(r); err = apiError(r); return false; }
    json p1 = json::parse(r.body, nullptr, false);
    Bytes32 serverPub;
    if (!p1.is_object() || !FromB64(p1.value("Y", ""), serverPub)) { err = "No Telehands agent at " + http.BaseUrl(); return false; }
    PakeKeys keys;
    if (!PakeFinish(id, sid, a, clientPub, serverPub, true, keys)) { err = "invalid handshake from " + http.BaseUrl(); return false; }
    r = http.Post("/rc/pake2", json{ {"hs", p1.value("hs", "")}, {"confirm", B64(keys.confirmClient)} }.dump(), 20, "application/json");
    if (!r.ok) { netFail(r); err = "connection lost during handshake (" + Trim(r.error) + ")"; return false; }
    if (r.status != 200) { netFail(r); err = apiError(r); return false; }
    std::string pt;
    if (!Open(keys.enc, r.body, pt)) { err = "handshake verification failed"; return false; }
    json w = json::parse(pt, nullptr, false);
    Bytes32 confirm;
    if (!w.is_object() || w.value("t", "") != "welcome" || !FromB64(w.value("confirm", ""), confirm) || !EqualCT(confirm, keys.confirmServer)) {
        err = "the machine at " + http.BaseUrl() + " could not prove it knows the ID";
        return false;
    }
    out = { w.value("session", ""), keys.enc, w.value("info", json::object()) };
    return true;
}

std::string DescribeInfo(const std::string& name, const std::string& url, const json& i) {
    return name + ": " + i.value("os_name", i.value("os", std::string("?"))) + ", user " + i.value("user", std::string("?")) +
           ", working directory " + i.value("cwd", std::string("?")) + ", default shell " + i.value("default_shell", std::string("?")) +
           " (available: " + i.value("shells", std::string("?")) + "), address " + url;
}

// Uploads a sealed message in parts of t.maxBody bytes (POST /rc/part). On failure `last` holds the failing reply.
// Parts go up 6 at a time: on a slow relay each request is a long round trip, so parallelism is most of the speed.
bool UploadParts(Target& t, const std::string& session, const std::string& sealed, std::string& uid, HttpResult& last) {
    uid = RandomToken(9);
    const size_t part = t.maxBody;
    const int count = (int)((sealed.size() + part - 1) / part);
    std::atomic<int> next{ 0 };
    std::atomic<bool> failed{ false };
    std::mutex lastMu;
    auto worker = [&] {
        for (int i; !failed && (i = next++) < count;) {
            std::string body = session + "\n" + uid + "\n" + std::to_string(i) + "\n" + sealed.substr(i * part, part);
            for (int attempt = 0;; ++attempt) {
                HttpResult r = t.http.Post("/rc/part", body, 60);
                if (r.ok && r.status == 204) break;
                if ((r.ok && r.status < 500) || attempt >= 4 || failed) {   // 410/413: no point retrying
                    std::lock_guard<std::mutex> lk(lastMu);
                    last = r;
                    failed = true;
                    return;
                }
                SleepMs(1000 * (attempt + 1));
            }
        }
    };
    std::vector<std::thread> pool;
    for (int w = 0; w < std::min(6, count); ++w) pool.emplace_back(worker);
    for (auto& th : pool) th.join();
    return !failed;
}

// One sealed request with retries: transport errors are retried, a lost session triggers a new handshake.
bool Exchange(Target& t, const char* path, const char* type, json body, int deadlineSec, json& reply, std::string& err) {
    auto deadline = Clock::now() + std::chrono::seconds(deadlineSec);
    int failures = 0;
    for (;;) {
        std::string session; Key key;
        { std::lock_guard<std::mutex> lk(t.mu); session = t.session; key = t.key; }
        body["dir"] = "m2a";
        body["t"] = type;
        body["seq"] = ++t.seq;
        std::string sealed = Seal(key, body.dump(-1, ' ', false, json::error_handler_t::replace));
        HttpResult r;
        if (sealed.size() > t.maxBody) {
            std::string uid;
            if (UploadParts(t, session, sealed, uid, r))
                r = t.http.Post(path, session + "\n@" + uid + " " + std::to_string((sealed.size() + t.maxBody - 1) / t.maxBody),
                                kCallWaitSeconds + 40);
        } else {
            r = t.http.Post(path, session + "\n" + sealed, kCallWaitSeconds + 40);
            // A big request failing at the network level while small ones work: the relay limits request size
            // (some reset it, some let it hang). Switch to parts.
            if (!r.ok && sealed.size() > kSmallPart && t.maxBody > kSmallPart) {
                t.maxBody = kSmallPart;
                Log("Large requests to " + t.name + " fail; sending them in " + std::to_string(kSmallPart / 1024) + " KB parts from now on");
                continue;
            }
        }
        std::string pt;
        if (r.ok && r.status == 204) { reply = json::object(); return true; }   // bye
        if (r.ok && r.status == 200 && Open(key, r.body, pt)) {
            reply = json::parse(pt, nullptr, false);
            if (reply.is_object() && reply.value("dir", "") == "a2m") return true;
        }
        if (r.ok && (r.status == 410 || r.status == 403)) {
            // The agent forgot us (restarted or dropped the session): handshake again with the same ID.
            std::lock_guard<std::mutex> lk(t.mu);
            if (t.session == session) {
                Session s;
                if (!Handshake(t.http, t.id, s, err)) {
                    err = "Lost the connection to " + t.name + " and could not reconnect: " + err +
                          " If rc-agent was restarted it shows a new ID; ask the user for it and call connect again.";
                    return false;
                }
                t.session = s.session; t.key = s.key; t.seq = 0;
                Log("Re-connected to " + t.name);
            }
            continue;
        }
        if (++failures > 6 || Clock::now() >= deadline) {
            err = "Cannot reach " + t.name + " at " + t.url + " (" + (r.ok ? "HTTP " + std::to_string(r.status) : Trim(r.error)) +
                  "). If rc-agent is still running, its window may show a new address (\"The address CHANGED\"): "
                  "ask the user for it and call connect again with the same ID.";
            return false;
        }
        SleepMs(std::min(1000 * failures, 5000));   // tunnel or network hiccup
    }
}

} // namespace

bool Targets::Connect(const std::string& address, const std::string& idIn, std::string& description, std::string& err) {
    std::string id = Digits(idIn);
    if ((int)id.size() != kIdDigits) { err = "The ID must have " + std::to_string(kIdDigits) + " digits (it is shown on the target, like 482 913 607)."; return false; }

    std::vector<std::string> candidates;
    if (Trim(address).empty()) {
        std::set<std::string> agents;
        for (auto& d : DiscoverAgents(1500)) {
            json p = json::parse(d.payload, nullptr, false);
            if (!p.is_object() || !agents.insert(p.value("agent", d.ip)).second) continue;   // same agent seen on two interfaces
            candidates.push_back("http://" + d.ip + ":" + std::to_string(p.value("port", kDefaultPort)));
        }
        if (candidates.empty()) {
            err = "No Telehands agent answered on the local network. Make sure rc-agent runs on the target in mode 1 "
                  "(local network) on the same network as this PC, or ask the user for the address shown under the ID "
                  "(e.g. 192.168.1.20:8765) and pass it as `address`. A firewall may block discovery.";
            return false;
        }
    } else candidates.push_back(NormalizeAddress(address));

    std::string lastErr;
    for (auto& url : candidates) {
        auto t = std::make_shared<Target>();
        std::string e;
        if (!t->http.Init(url, e)) { lastErr = e; continue; }
        Session s;
        // A fresh tunnel or a flaky network can fail for a while: keep trying for ~40 s on network errors.
        bool ok = false, transient = false;
        for (auto until = Clock::now() + std::chrono::seconds(40);;) {
            ok = Handshake(t->http, id, s, e, &transient);
            if (ok || !transient || Clock::now() >= until) break;
            SleepMs(2000);
        }
        if (!ok) { lastErr = e; continue; }
        t->url = url; t->id = id; t->session = s.session; t->key = s.key; t->info = s.info;
        std::lock_guard<std::mutex> lk(mu_);
        std::string base = s.info.value("name", std::string("machine")), name = base;
        for (int n = 2;; ++n) {
            auto it = targets_.find(ToLowerAscii(name));
            if (it == targets_.end() || it->second->url == url) break;   // free, or a reconnect to the same agent
            name = base + "-" + std::to_string(n);
        }
        t->name = name;
        targets_[ToLowerAscii(name)] = t;
        Log("Connected to " + name + " at " + url);
        description = "Connected to " + DescribeInfo(name, url, s.info) + ".";
        if (targets_.size() > 1) description += " Several machines are connected now: pass machine=\"" + name + "\" to target this one.";
        return true;
    }
    err = candidates.size() > 1 ? "Found " + std::to_string(candidates.size()) + " agents on the network but none accepted the ID: " + lastErr : lastErr;
    return false;
}

std::shared_ptr<Target> Targets::Find(const std::string& machine, std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!machine.empty()) {
        auto it = targets_.find(ToLowerAscii(machine));
        if (it != targets_.end()) return it->second;
        err = "Not connected to a machine named \"" + machine + "\". Use list_machines.";
        return nullptr;
    }
    if (targets_.size() == 1) return targets_.begin()->second;
    if (targets_.empty()) {
        err = "Not connected to any machine yet. Ask the user for the ID (and the address, if one is shown) that rc-agent "
              "displays on the target, then call connect.";
        return nullptr;
    }
    err = "Several machines are connected; pass `machine`:";
    for (auto& [k, t] : targets_) err += " " + t->name;
    return nullptr;
}

bool Targets::Call(const std::string& machine, const std::string& tool, const json& args, int timeoutSec, json& result, std::string& err) {
    auto t = Find(machine, err);
    if (!t) return false;
    std::string callId = RandomToken(9);
    auto deadline = Clock::now() + std::chrono::seconds(timeoutSec);
    json reply;
    if (!Exchange(*t, "/rc/call", "call", { {"id", callId}, {"tool", tool}, {"args", args} }, 120, reply, err)) return false;
    while (!reply.value("done", false)) {   // still running: long-poll until finished
        if (Clock::now() >= deadline) { err = "Timed out after " + std::to_string(timeoutSec) + " s waiting for " + tool + " on " + t->name + "."; return false; }
        if (!Exchange(*t, "/rc/wait", "wait", { {"id", callId} }, 120, reply, err)) return false;
    }
    result = reply.value("result", json::object());
    return true;
}

bool Targets::Disconnect(const std::string& machine, std::string& err) {
    auto t = Find(machine, err);
    if (!t) return false;
    json reply; std::string ignore;
    Exchange(*t, "/rc/bye", "bye", json::object(), 5, reply, ignore);
    std::lock_guard<std::mutex> lk(mu_);
    targets_.erase(ToLowerAscii(t->name));
    return true;
}

void Targets::DisconnectAll() {
    std::map<std::string, std::shared_ptr<Target>> all;
    { std::lock_guard<std::mutex> lk(mu_); all.swap(targets_); }
    for (auto& [k, t] : all) {
        std::string session; Key key;
        { std::lock_guard<std::mutex> lk(t->mu); session = t->session; key = t->key; }
        json bye = { {"dir", "m2a"}, {"t", "bye"}, {"seq", ++t->seq} };
        t->http.Post("/rc/bye", session + "\n" + Seal(key, bye.dump()), 3);
    }
}

std::string Targets::Describe() {
    std::lock_guard<std::mutex> lk(mu_);
    if (targets_.empty()) return "No machines connected. Ask the user for the ID (and address, if shown) from rc-agent on the target, then call connect.";
    std::string out;
    for (auto& [k, t] : targets_) out += DescribeInfo(t->name, t->url, t->info) + "\n";
    return out;
}

} // namespace rc

#include <httplib.h>
#include "server.h"
#include "tools.h"
#include "../common/log.h"
#include "../common/protocol.h"
#include "../common/util.h"
#include <map>
#include <set>
#include <mutex>
#include <condition_variable>
#include <chrono>

namespace rc {

namespace {

using Clock = std::chrono::steady_clock;

struct Handshake { PakeKeys keys; Clock::time_point expires; std::string from; };
// A sealed request too big for a relay arrives in parts (POST /rc/part) and is then referenced as "@<id> <count>".
struct Upload { std::map<int, std::string> parts; size_t total = 0; Clock::time_point created; };
constexpr size_t kMaxUploadBytes = 64ull * 1024 * 1024;
struct Job { bool done = false; json result; Clock::time_point finished; };
struct Session {
    Key key{};
    std::string from;
    int number = 0;
    std::set<uint64_t> seen;
    uint64_t maxSeq = 0;
    Clock::time_point lastUsed;
    std::map<std::string, std::shared_ptr<Job>> jobs;
};

std::string Clip(std::string s, size_t n) {
    for (auto& c : s) if (c == '\r' || c == '\n') c = ' ';
    if (s.size() > n) { size_t cut = n; while (cut > 0 && (s[cut] & 0xC0) == 0x80) --cut; s = s.substr(0, cut) + "..."; }
    return s;
}

std::string Describe(const std::string& tool, const json& a) {
    auto str = [&](const char* k) { return a.contains(k) && a[k].is_string() ? a[k].get<std::string>() : std::string(); };
    if (tool == "run_command" || tool == "start_process") {
        std::string sh = str("shell");
        return tool + (sh.empty() ? "" : " [" + sh + "]") + " " + Clip(str("command"), 160);
    }
    if (tool == "glob" || tool == "grep") return tool + " " + Clip(str("pattern"), 80) + (a.contains("path") ? "  in " + str("path") : "");
    if (tool == "read_chunk" || tool == "write_chunk") return tool + " " + str("path") + " @" + std::to_string(a.value("offset", 0ULL));
    if (a.contains("path")) return tool + " " + str("path");
    if (a.contains("id")) return tool + " id=" + a["id"].dump();
    return tool;
}

std::string ClientAddr(const httplib::Request& req) {
    std::string cf = req.get_header_value("CF-Connecting-IP");   // through a Cloudflare tunnel
    return cf.empty() ? req.remote_addr : cf;
}

void JsonReply(httplib::Response& res, int status, const json& j) {
    res.status = status;
    res.set_header("Cache-Control", "no-store");
    res.set_content(j.dump(), "application/json");
}

} // namespace

struct AgentServer::State {
    std::string id;
    json info;
    std::mutex mu;
    std::condition_variable cv;
    std::map<std::string, Handshake> handshakes;
    std::map<std::string, Session> sessions;
    int failures = 0;
    Clock::time_point lockedUntil{};
    int sessionCounter = 0;
    std::map<std::string, Upload> uploads;   // key: session + "/" + upload id
    std::map<std::string, httplib::Server::Handler> routes;   // "POST /rc/call" -> handler, for Dispatch

    // Splits "session\n<sealed>" (or "session\n@<upload id> <parts>"), opens it and checks dir/type/replay.
    bool OpenRequest(const httplib::Request& req, httplib::Response& res, const char* type,
                     std::string& sessionId, Key& key, json& msg) {
        size_t nl = req.body.find('\n');
        if (nl == std::string::npos || nl > 64) { res.status = 400; return false; }
        sessionId = req.body.substr(0, nl);
        std::string sealed;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto it = sessions.find(sessionId);
            if (it == sessions.end()) { res.status = 410; res.set_content("unknown session", "text/plain"); return false; }
            key = it->second.key;
            if (req.body.compare(nl + 1, 1, "@") == 0) {   // assembled from parts
                std::string ref = req.body.substr(nl + 2);
                size_t sp = ref.find(' ');
                std::string uid = ref.substr(0, sp);
                int count = sp == std::string::npos ? -1 : std::atoi(ref.c_str() + sp + 1);
                auto up = uploads.find(sessionId + "/" + uid);
                if (up == uploads.end() || count <= 0 || (int)up->second.parts.size() != count) { res.status = 400; res.set_content("incomplete upload", "text/plain"); return false; }
                for (int i = 0; i < count; ++i) {
                    auto p = up->second.parts.find(i);
                    if (p == up->second.parts.end()) { res.status = 400; return false; }
                    sealed += p->second;
                }
                uploads.erase(up);
            }
        }
        if (sealed.empty()) sealed = req.body.substr(nl + 1);
        std::string pt;
        if (!Open(key, sealed, pt)) { res.status = 403; return false; }
        try { msg = json::parse(pt); } catch (...) { res.status = 400; return false; }
        if (msg.value("dir", "") != "m2a" || msg.value("t", "") != type) { res.status = 400; return false; }
        uint64_t seq = msg.value("seq", 0ULL);
        std::lock_guard<std::mutex> lk(mu);
        auto it = sessions.find(sessionId);
        if (it == sessions.end()) { res.status = 410; return false; }
        Session& s = it->second;
        const uint64_t window = 4096;
        if (seq == 0 || s.seen.count(seq) || (s.maxSeq > window && seq < s.maxSeq - window)) { res.status = 409; return false; }
        s.seen.insert(seq);
        s.maxSeq = std::max(s.maxSeq, seq);
        while (!s.seen.empty() && s.maxSeq > window && *s.seen.begin() < s.maxSeq - window) s.seen.erase(s.seen.begin());
        s.lastUsed = Clock::now();
        return true;
    }

    void SealedReply(httplib::Response& res, const Key& key, const json& j) {
        res.set_header("Cache-Control", "no-store");
        res.set_content(Seal(key, j.dump(-1, ' ', false, json::error_handler_t::replace)), "application/octet-stream");
    }

    // Waits for a job and builds the reply. Finished jobs are kept for 10 minutes: if the reply is lost on the way
    // (slow relay), the client's retry gets the stored result instead of running the command a second time.
    json WaitJob(const std::string& sessionId, const std::string& jobId, std::shared_ptr<Job> job, uint64_t seq) {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, std::chrono::seconds(kCallWaitSeconds), [&] { return job->done; });
        json reply = { {"dir", "a2m"}, {"t", "result"}, {"seq", seq}, {"id", jobId}, {"done", job->done} };
        if (job->done) reply["result"] = job->result;
        (void)sessionId;
        return reply;
    }
};

AgentServer::AgentServer(const std::string& id, const json& info) : st_(std::make_unique<State>()), svr_(std::make_unique<httplib::Server>()) {
    st_->id = id;
    st_->info = info;
    State* st = st_.get();
    auto& svr = *svr_;
    svr.new_task_queue = [] { return new httplib::ThreadPool(32); };
    svr.set_payload_max_length(64ull * 1024 * 1024);
    svr.set_read_timeout(60, 0);
    svr.set_write_timeout(60, 0);

    // Every route is served on the HTTP port and through Dispatch (requests forwarded by your own relay).
    auto get = [&](const char* path, httplib::Server::Handler h) { st->routes[std::string("GET ") + path] = h; svr.Get(path, std::move(h)); };
    auto post = [&](const char* path, httplib::Server::Handler h) { st->routes[std::string("POST ") + path] = h; svr.Post(path, std::move(h)); };

    get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(std::string("Telehands agent ") + kVersion + ". Connect with the rc-mcp MCP server.\n", "text/plain");
    });
    get("/rc/ping", [](const httplib::Request& req, httplib::Response& res) {
        res.set_content("rc-pong " + req.get_param_value("n"), "text/plain");
    });

    post("/rc/pake1", [st](const httplib::Request& req, httplib::Response& res) {
        json in;
        try { in = json::parse(req.body); } catch (...) { JsonReply(res, 400, { {"error", "bad request"} }); return; }
        std::string sid = in.value("sid", "");
        Bytes32 clientPub;
        if (sid.empty() || sid.size() > 64 || !FromB64(in.value("Y", ""), clientPub)) { JsonReply(res, 400, { {"error", "bad request"} }); return; }
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto now = Clock::now();
            if (now < st->lockedUntil) {
                auto secs = std::chrono::duration_cast<std::chrono::seconds>(st->lockedUntil - now).count() + 1;
                JsonReply(res, 429, { {"error", "too many wrong IDs; try again later"}, {"retry_after", secs} });
                return;
            }
            for (auto it = st->handshakes.begin(); it != st->handshakes.end();)
                it = now > it->second.expires ? st->handshakes.erase(it) : std::next(it);
            if (st->handshakes.size() > 200) { JsonReply(res, 503, { {"error", "busy"} }); return; }
        }
        Bytes32 b, serverPub;
        PakeKeys keys;
        if (!PakeStart(st->id, sid, b, serverPub) || !PakeFinish(st->id, sid, b, clientPub, serverPub, false, keys)) {
            JsonReply(res, 400, { {"error", "bad element"} });
            return;
        }
        std::string hs = RandomToken(16);
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->handshakes[hs] = { keys, Clock::now() + std::chrono::seconds(60), ClientAddr(req) };
        }
        JsonReply(res, 200, { {"hs", hs}, {"Y", B64(serverPub)} });
    });

    post("/rc/pake2", [st](const httplib::Request& req, httplib::Response& res) {
        json in;
        try { in = json::parse(req.body); } catch (...) { JsonReply(res, 400, { {"error", "bad request"} }); return; }
        Bytes32 confirm;
        if (!FromB64(in.value("confirm", ""), confirm)) { JsonReply(res, 400, { {"error", "bad request"} }); return; }
        std::unique_lock<std::mutex> lk(st->mu);
        auto h = st->handshakes.find(in.value("hs", ""));
        if (h == st->handshakes.end()) { JsonReply(res, 400, { {"error", "handshake expired, start again"} }); return; }
        Handshake hs = h->second;
        st->handshakes.erase(h);
        if (!EqualCT(confirm, hs.keys.confirmClient)) {
            ++st->failures;
            int lockSecs = 0;
            if (st->failures >= 3) {   // 3 free tries, then 5 s, 10 s, 20 s ... up to 15 min
                lockSecs = std::min(900, 5 << std::min(st->failures - 3, 8));
                st->lockedUntil = Clock::now() + std::chrono::seconds(lockSecs);
            }
            lk.unlock();
            Log("! Wrong ID entered from " + hs.from + (lockSecs ? " - new attempts blocked for " + std::to_string(lockSecs) + " s" : ""));
            JsonReply(res, 403, { {"error", "wrong ID"} });
            return;
        }
        st->failures = 0;
        std::string sessionId = RandomToken(18);
        Session s;
        s.key = hs.keys.enc;
        s.from = hs.from;
        s.number = ++st->sessionCounter;
        s.lastUsed = Clock::now();
        if (st->sessions.size() >= 32) {   // drop the least recently used session
            auto oldest = st->sessions.begin();
            for (auto it = st->sessions.begin(); it != st->sessions.end(); ++it) if (it->second.lastUsed < oldest->second.lastUsed) oldest = it;
            st->sessions.erase(oldest);
        }
        st->sessions[sessionId] = s;
        json welcome = { {"dir", "a2m"}, {"t", "welcome"}, {"session", sessionId}, {"confirm", B64(hs.keys.confirmServer)}, {"info", st->info} };
        lk.unlock();
        Log("AI agent connected from " + hs.from + " (session " + std::to_string(s.number) + ")");
        st->SealedReply(res, hs.keys.enc, welcome);
    });

    // body: session "\n" upload-id "\n" index "\n" <bytes of the sealed message>
    post("/rc/part", [st](const httplib::Request& req, httplib::Response& res) {
        size_t a = req.body.find('\n');
        size_t b = a == std::string::npos ? a : req.body.find('\n', a + 1);
        size_t c = b == std::string::npos ? b : req.body.find('\n', b + 1);
        if (c == std::string::npos || c > 200) { res.status = 400; return; }
        std::string sessionId = req.body.substr(0, a), uid = req.body.substr(a + 1, b - a - 1);
        int index = std::atoi(req.body.c_str() + b + 1);
        std::lock_guard<std::mutex> lk(st->mu);
        if (!st->sessions.count(sessionId)) { res.status = 410; return; }
        auto now = Clock::now();
        size_t inUse = 0;
        for (auto it = st->uploads.begin(); it != st->uploads.end();) {
            if (now - it->second.created > std::chrono::minutes(10)) { it = st->uploads.erase(it); continue; }
            inUse += it->second.total;
            ++it;
        }
        size_t len = req.body.size() - c - 1;
        if (index < 0 || index > 100000 || inUse + len > kMaxUploadBytes) { res.status = 413; return; }
        Upload& up = st->uploads[sessionId + "/" + uid];
        if (up.parts.empty()) up.created = now;
        auto& part = up.parts[index];
        up.total += len - part.size();
        part = req.body.substr(c + 1);
        res.status = 204;
    });

    post("/rc/call", [st](const httplib::Request& req, httplib::Response& res) {
        std::string sid; Key key; json msg;
        if (!st->OpenRequest(req, res, "call", sid, key, msg)) return;
        std::string jobId = msg.value("id", "");
        std::string tool = msg.value("tool", "");
        json args = msg.value("args", json::object());
        auto job = std::make_shared<Job>();
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto& s = st->sessions[sid];
            auto now = Clock::now();
            for (auto it = s.jobs.begin(); it != s.jobs.end();)   // forget results nobody collected
                it = (it->second->done && now - it->second->finished > std::chrono::minutes(10)) ? s.jobs.erase(it) : std::next(it);
            if (s.jobs.count(jobId)) job = s.jobs[jobId];   // retried call: just wait for the original
            else {
                s.jobs[jobId] = job;
                std::thread([st, job, tool, args] {
                    Log("> " + Describe(tool, args));
                    json result = RunTool(tool, args);
                    if (result.value("isError", false)) Log("  ! " + Clip(result.value("text", std::string("error")), 160));
                    std::lock_guard<std::mutex> lk2(st->mu);
                    job->result = std::move(result);
                    job->done = true;
                    job->finished = Clock::now();
                    st->cv.notify_all();
                }).detach();
            }
        }
        st->SealedReply(res, key, st->WaitJob(sid, jobId, job, msg.value("seq", 0ULL)));
    });

    post("/rc/wait", [st](const httplib::Request& req, httplib::Response& res) {
        std::string sid; Key key; json msg;
        if (!st->OpenRequest(req, res, "wait", sid, key, msg)) return;
        std::string jobId = msg.value("id", "");
        std::shared_ptr<Job> job;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            auto& jobs = st->sessions[sid].jobs;
            auto it = jobs.find(jobId);
            if (it != jobs.end()) job = it->second;
        }
        if (!job) {
            st->SealedReply(res, key, { {"dir", "a2m"}, {"t", "result"}, {"seq", msg.value("seq", 0ULL)}, {"id", jobId}, {"done", true},
                                        {"result", ErrorResult("Unknown call id; its result was already delivered or the agent restarted.")} });
            return;
        }
        st->SealedReply(res, key, st->WaitJob(sid, jobId, job, msg.value("seq", 0ULL)));
    });

    post("/rc/bye", [st](const httplib::Request& req, httplib::Response& res) {
        std::string sid; Key key; json msg;
        if (!st->OpenRequest(req, res, "bye", sid, key, msg)) return;
        int number = 0;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            number = st->sessions[sid].number;
            st->sessions.erase(sid);
        }
        Log("AI agent disconnected (session " + std::to_string(number) + ")");
        res.status = 204;
    });
}

AgentServer::~AgentServer() { Stop(); }

bool AgentServer::Listen(const std::string& bind, int& port, std::string& err) {
    for (int p = port; p < port + 20; ++p) {
        if (svr_->bind_to_port(bind, p)) { port = p; return true; }
    }
    err = "no free TCP port between " + std::to_string(port) + " and " + std::to_string(port + 19);
    return false;
}

void AgentServer::Start() { thread_ = std::thread([this] { svr_->listen_after_bind(); }); }

void AgentServer::Stop() {
    if (svr_) svr_->stop();
    if (thread_.joinable()) thread_.join();
}

void AgentServer::Dispatch(const ForwardedRequest& in, ForwardedResponse& out) {
    const size_t q = in.target.find('?');
    httplib::Request req;
    req.method = in.method;
    req.target = in.target;
    req.path = in.target.substr(0, q);
    req.body = in.body;
    req.remote_addr = in.from;
    if (!in.contentType.empty()) req.headers.emplace("Content-Type", in.contentType);
    if (q != std::string::npos) {   // only /rc/ping has a parameter (n=<url-safe token>): no decoding needed
        std::string query = in.target.substr(q + 1);
        for (size_t pos = 0; pos <= query.size();) {
            size_t amp = query.find('&', pos);
            std::string kv = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
            size_t eq = kv.find('=');
            if (!kv.empty()) req.params.emplace(kv.substr(0, eq), eq == std::string::npos ? "" : kv.substr(eq + 1));
            if (amp == std::string::npos) break;
            pos = amp + 1;
        }
    }
    auto it = st_->routes.find(req.method + " " + req.path);   // routes is only written in the constructor
    if (it == st_->routes.end()) {
        out.status = 404;
        out.body = "Not found";
        out.contentType = "text/plain";
        return;
    }
    httplib::Response res;
    res.status = -1;
    it->second(req, res);
    out.status = res.status == -1 ? 200 : res.status;
    out.body = std::move(res.body);
    out.contentType = res.get_header_value("Content-Type");
}

int AgentServer::SessionCount() {
    std::lock_guard<std::mutex> lk(st_->mu);
    return (int)st_->sessions.size();
}

} // namespace rc

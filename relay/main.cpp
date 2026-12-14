// rc-relay: your own relay for Telehands. Run it on a server that has a public address (a VPS, a cloud VM, a machine
// with a forwarded port). rc-agent on machines without a public IP connects out to it (--relay-server), and AI agents
// reach those machines at <relay address>/<slot>; rc-agent shows the full address. Protocol: common/protocol.h.
//
// The relay only forwards requests. Everything between rc-mcp and rc-agent is end-to-end encrypted with a key derived
// from the ID shown on the target, which the relay never sees. Agents prove that they know the relay token with an HMAC
// over a fresh nonce, so the token never travels either: plain HTTP is safe to use, and HTTPS (a reverse proxy in front)
// also hides who talks to whom.
#include <httplib.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <signal.h>
#include <unistd.h>
#endif
#include <nlohmann/json.hpp>
#include "../common/crypto.h"
#include "../common/log.h"
#include "../common/net.h"
#include "../common/protocol.h"
#include "../common/transport.h"
#include "../common/util.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace rc;

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kClientWaitSeconds = 50;      // longest a client request is held (rc-mcp waits 60 s for a call)
constexpr int kAwayGraceSeconds = 30;       // a request waits this long for an agent that is reconnecting
constexpr int kOnlineSeconds = 10;          // an agent that polled this recently counts as connected
constexpr int kSlotExpiryMinutes = 10;      // a slot is freed after this long without contact
constexpr int kNonceSeconds = 120;
constexpr size_t kMaxQueued = 256;          // requests waiting for one agent
constexpr size_t kMaxQueuedBytes = 256ull * 1024 * 1024;
constexpr int kMaxPollers = 16;
const char kSlotAlphabet[] = "abcdefghijkmnpqrstuvwxyz23456789";   // no l/o/0/1: easy to read out and type
constexpr int kSlotLength = 10;             // 50 bits: nobody finds a slot by guessing

struct Options {
    std::string bind = "0.0.0.0", token, tokenFile, publicUrl;
    int port = kRelayPort;
    int maxAgents = 100;
    bool noToken = false;
};

// A client's request on its way to an agent and back.
struct Pending {
    std::string id, method, target, body, type, client;
    Clock::time_point created = Clock::now();
    bool delivered = false, done = false, abandoned = false;
    int status = 0;
    std::string replyBody, replyType;
};

// One connected rc-agent, reachable at /<name>.
struct Slot {
    std::string name, claim, agent, from;
    std::deque<std::shared_ptr<Pending>> queue;                 // not yet handed to the agent
    size_t queuedBytes = 0;
    std::map<std::string, std::shared_ptr<Pending>> inflight;   // handed to the agent, waiting for its answer
    std::map<int, std::shared_ptr<Pending>> unacked;            // per poller: the request it got last, until confirmed
    int polling = 0;
    Clock::time_point lastSeen = Clock::now();
    bool removed = false, awayLogged = false;
    std::condition_variable cv;                                 // queue, answers, removal
};

struct Lockout { int failures = 0; Clock::time_point until{}, last{}; };

Options g_opt;
std::mutex g_mu;   // guards everything below and every Slot
std::map<std::string, std::shared_ptr<Slot>> g_slots;
std::map<std::string, Lockout> g_lockouts;   // by client address: wrong relay tokens
uint64_t g_requestCounter = 0;
const std::string g_nonceKey = [] { CryptoInit(); return RandomToken(32); }();

// httplib's ThreadPool has a fixed size, and every waiting poll or request holds a thread here: one thread per
// connection instead, up to a limit.
class ThreadPerConnection : public httplib::TaskQueue {
public:
    explicit ThreadPerConnection(int max) : max_(max) {}
    bool enqueue(std::function<void()> fn) override {
        if (active_->fetch_add(1) >= max_) { --*active_; return false; }   // httplib closes the connection
        try {
            std::thread([active = active_, fn = std::move(fn)] { fn(); --*active; }).detach();
        } catch (...) { --*active_; return false; }
        return true;
    }
    void shutdown() override {}
private:
    std::shared_ptr<std::atomic<int>> active_ = std::make_shared<std::atomic<int>>(0);
    int max_;
};

// Strings from requests can hold any bytes: never let invalid UTF-8 make dump() throw.
std::string Dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

void JsonReply(httplib::Response& res, int status, const json& j) {
    res.status = status;
    res.set_header("Cache-Control", "no-store");
    res.set_content(Dump(j), "application/json");
}

bool IsLoopback(const std::string& ip) { return ip == "127.0.0.1" || ip == "::1" || ip.rfind("::ffff:127.", 0) == 0; }

// The client's address. Behind a reverse proxy on this machine, the address the proxy reports.
std::string ClientIp(const httplib::Request& req) {
    if (!IsLoopback(req.remote_addr)) return req.remote_addr;
    for (const char* h : { "CF-Connecting-IP", "X-Real-IP" }) {
        std::string v = Trim(req.get_header_value(h));
        if (!v.empty()) return v;
    }
    std::string xff = req.get_header_value("X-Forwarded-For");   // the last entry is the one our proxy added
    if (!xff.empty()) return Trim(xff.substr(xff.rfind(',') == std::string::npos ? 0 : xff.rfind(',') + 1));
    return req.remote_addr;
}

int64_t UnixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Nonces need no memory: "<time>.<random>.<mac>", valid for kNonceSeconds.
std::string NewNonce() {
    std::string head = std::to_string(UnixNow()) + "." + RandomToken(12);
    return head + "." + Hmac(g_nonceKey, head);
}

bool NonceValid(const std::string& nonce) {
    size_t a = nonce.find('.'), b = a == std::string::npos ? a : nonce.find('.', a + 1);
    if (b == std::string::npos) return false;
    const std::string head = nonce.substr(0, b);
    if (!EqualStringsCT(Hmac(g_nonceKey, head), nonce.substr(b + 1))) return false;
    int64_t t = std::atoll(head.c_str());
    return std::llabs(UnixNow() - t) <= kNonceSeconds;
}

bool ValidSlotName(const std::string& s) {
    if (s.size() < 4 || s.size() > 32) return false;
    for (char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
    return true;
}

std::string NewSlotName() {
    std::string s;
    for (int i = 0; i < kSlotLength; ++i) s += kSlotAlphabet[RandomUniform(sizeof(kSlotAlphabet) - 1)];
    return s;
}

bool Online(const Slot& s) { return s.polling > 0 || Clock::now() - s.lastSeen < std::chrono::seconds(kOnlineSeconds); }

std::string Describe(const Slot& s) { return "\"" + s.agent + "\" (/" + s.name + ")"; }

// The agent's credentials in a poll or reply. Null with the reply set when the relay does not know them.
std::shared_ptr<Slot> FindAgent(const json& meta, httplib::Response& res) {
    if (!meta.is_object()) { JsonReply(res, 400, { {"error", "bad request"} }); return nullptr; }
    auto it = g_slots.find(meta.value("slot", ""));
    if (it == g_slots.end()) { JsonReply(res, 404, { {"error", "unknown slot: register again"} }); return nullptr; }
    if (!EqualStringsCT(it->second->claim, meta.value("claim", ""))) { JsonReply(res, 403, { {"error", "the slot belongs to another agent"} }); return nullptr; }
    return it->second;
}

void RemoveFromQueue(Slot& s, const std::shared_ptr<Pending>& p) {
    for (auto it = s.queue.begin(); it != s.queue.end(); ++it)
        if (*it == p) { s.queuedBytes -= p->body.size(); s.queue.erase(it); return; }
}

// ---------------------------------------------------------------- agent side
void Hello(const httplib::Request&, httplib::Response& res) {
    JsonReply(res, 200, { {"relay", "telehands"}, {"protocol", kRelayProtocol}, {"version", kVersion}, {"nonce", NewNonce()},
                          {"token", !g_opt.token.empty()} });
}

void Register(const httplib::Request& req, httplib::Response& res) {
    const std::string ip = ClientIp(req);
    json in = json::parse(req.body, nullptr, false);
    if (!in.is_object()) { JsonReply(res, 400, { {"error", "bad request"} }); return; }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto l = g_lockouts.find(ip);
        if (l != g_lockouts.end() && Clock::now() < l->second.until) {
            auto secs = std::chrono::duration_cast<std::chrono::seconds>(l->second.until - Clock::now()).count() + 1;
            JsonReply(res, 429, { {"error", "too many wrong tokens; try again in " + std::to_string(secs) + " s"}, {"retry_after", secs} });
            return;
        }
    }
    if (in.value("protocol", 0) != kRelayProtocol) {
        JsonReply(res, 400, { {"error", "this relay speaks protocol " + std::to_string(kRelayProtocol) + " (Telehands " + kVersion + ")"} });
        return;
    }
    const std::string nonce = in.value("nonce", ""), slotName = in.value("slot", ""), claim = in.value("claim", "");
    std::string agent = in.value("name", std::string("?")).substr(0, 64);
    for (auto& c : agent) if ((unsigned char)c < 0x20) c = ' ';
    if (!NonceValid(nonce)) { JsonReply(res, 400, { {"error", "expired nonce: ask /_telehands/hello again"} }); return; }
    if (claim.size() < 16 || claim.size() > 100 || (!slotName.empty() && !ValidSlotName(slotName))) {
        JsonReply(res, 400, { {"error", "bad slot or claim"} });
        return;
    }
    if (!g_opt.token.empty() &&
        !EqualStringsCT(Hmac(g_opt.token, "telehands-relay-v1|" + nonce + "|" + slotName + "|" + claim), in.value("proof", ""))) {
        std::lock_guard<std::mutex> lk(g_mu);
        Lockout& l = g_lockouts[ip];
        l.last = Clock::now();
        int lockSecs = 0;
        if (++l.failures >= 5) {   // 5 free tries, then 30 s, 60 s, 120 s ... up to an hour
            lockSecs = std::min(3600, 30 << std::min(l.failures - 5, 7));
            l.until = Clock::now() + std::chrono::seconds(lockSecs);
        }
        Log("! Wrong relay token from " + ip + " (agent \"" + agent + "\")" +
            (lockSecs ? " - its new attempts are refused for " + std::to_string(lockSecs) + " s" : ""));
        JsonReply(res, 401, { {"error", "wrong relay token"} });
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_lockouts.erase(ip);
    std::shared_ptr<Slot> s;
    if (!slotName.empty()) {
        auto it = g_slots.find(slotName);
        if (it != g_slots.end()) {
            if (!EqualStringsCT(it->second->claim, claim)) { JsonReply(res, 409, { {"error", "slot taken"} }); return; }
            s = it->second;
        }
    }
    if (s) {
        Log("Agent " + Describe(*s) + " attached again from " + ip);
    } else {
        if ((int)g_slots.size() >= g_opt.maxAgents) {
            Log("! Agent \"" + agent + "\" from " + ip + " refused: the relay already serves " + std::to_string(g_slots.size()) +
                " agents (--max-agents)");
            JsonReply(res, 503, { {"error", "the relay is full"} });
            return;
        }
        std::string name = slotName;
        while (name.empty() || g_slots.count(name)) name = NewSlotName();
        s = std::make_shared<Slot>();
        s->name = name;
        s->claim = claim;
        g_slots[name] = s;
        s->agent = agent;   // for the log line below
        Log("Agent " + Describe(*s) + " connected from " + ip + (slotName.empty() ? "" : " (it was here before the relay restarted)"));
    }
    s->agent = agent;
    s->from = ip;
    s->lastSeen = Clock::now();
    JsonReply(res, 200, { {"slot", s->name}, {"url", g_opt.publicUrl} });
}

// Long poll: hands the agent the next request for it, or 204 after kRelayPollSeconds.
void Poll(const httplib::Request& req, httplib::Response& res) {
    json in = json::parse(req.body, nullptr, false);
    std::unique_lock<std::mutex> lk(g_mu);
    auto s = FindAgent(in, res);
    if (!s) return;
    const int poller = in.value("poller", 0);
    const std::string ack = in.value("ack", "");
    if (poller < 0 || poller >= kMaxPollers) { JsonReply(res, 400, { {"error", "bad poller"} }); return; }
    if (s->awayLogged) { s->awayLogged = false; Log("Agent " + Describe(*s) + " is back"); }
    // The request this poller got last: confirmed by `ack`, or its answer to the poll was lost on the way. Then it
    // never reached the agent: deliver it again.
    auto u = s->unacked.find(poller);
    if (u != s->unacked.end()) {
        auto prev = u->second;
        s->unacked.erase(u);
        if (prev->id != ack && !prev->done && !prev->abandoned) {
            prev->delivered = false;
            s->inflight.erase(prev->id);
            s->queue.push_front(prev);
            s->queuedBytes += prev->body.size();
        }
    }
    ++s->polling;
    s->lastSeen = Clock::now();
    const auto until = Clock::now() + std::chrono::seconds(kRelayPollSeconds);
    bool closed = false;
    while (s->queue.empty() && !s->removed && Clock::now() < until && !(closed = req.is_connection_closed()))
        s->cv.wait_for(lk, std::chrono::seconds(1));
    --s->polling;
    s->lastSeen = Clock::now();
    // A request arriving just as the agent went away (process ended, network gone) must not go to its dead connection.
    if (!closed && !s->queue.empty()) closed = req.is_connection_closed();
    if (s->queue.empty() || s->removed || closed) { res.status = 204; return; }
    auto p = s->queue.front();
    s->queue.pop_front();
    s->queuedBytes -= p->body.size();
    p->delivered = true;
    s->inflight[p->id] = p;
    s->unacked[poller] = p;
    std::string out = Dump({ {"id", p->id}, {"method", p->method}, {"target", p->target}, {"type", p->type}, {"client", p->client} });
    out.push_back('\n');
    out += p->body;   // kept in p as well, for a second delivery
    lk.unlock();
    res.set_header("Cache-Control", "no-store");
    res.set_content(out, "application/octet-stream");
}

// The agent's answer to a request: {slot, claim, id, status, type} "\n" body.
void Reply(const httplib::Request& req, httplib::Response& res) {
    const size_t nl = req.body.find('\n');
    json meta = nl == std::string::npos ? json() : json::parse(req.body.substr(0, nl), nullptr, false);
    std::lock_guard<std::mutex> lk(g_mu);
    auto s = FindAgent(meta, res);
    if (!s) return;
    s->lastSeen = Clock::now();
    auto it = s->inflight.find(meta.value("id", ""));
    if (it != s->inflight.end()) {
        auto p = it->second;
        s->inflight.erase(it);
        p->done = true;
        p->status = std::clamp(meta.value("status", 502), 100, 599);
        p->replyType = meta.value("type", "");
        p->replyBody = req.body.substr(nl + 1);
        s->cv.notify_all();
    }
    res.status = 204;   // also when nobody waits for it any more
}

// ---------------------------------------------------------------- client side
// ANY /<slot>/<path>: hands the request to that agent and waits for its answer.
void Forward(const httplib::Request& req, httplib::Response& res) {
    const std::string slotName = req.matches.size() > 1 ? req.matches[1].str() : std::string();
    auto p = std::make_shared<Pending>();
    p->method = req.method;
    p->target = req.target.size() > slotName.size() + 1 ? req.target.substr(slotName.size() + 1) : "/";
    if (p->target[0] != '/') p->target = "/" + p->target;
    p->body = req.body;
    p->type = req.get_header_value("Content-Type");
    p->client = ClientIp(req);
    res.set_header("Cache-Control", "no-store");

    std::unique_lock<std::mutex> lk(g_mu);
    auto it = g_slots.find(slotName);
    if (it == g_slots.end()) {
        JsonReply(res, 404, { {"error", "No Telehands agent at this address: it stopped, or the address is wrong."} });
        return;
    }
    auto s = it->second;
    if (s->queue.size() >= kMaxQueued || s->queuedBytes + p->body.size() > kMaxQueuedBytes) {
        JsonReply(res, 503, { {"error", "too many requests waiting for this agent"} });
        return;
    }
    p->id = std::to_string(++g_requestCounter) + "-" + RandomToken(6);
    s->queue.push_back(p);
    s->queuedBytes += p->body.size();
    s->cv.notify_all();
    const auto deadline = Clock::now() + std::chrono::seconds(kClientWaitSeconds);
    bool closed = false;
    bool away = false;
    while (!p->done && !s->removed && Clock::now() < deadline) {
        // The agent has not polled for a while: it is reconnecting, or gone. Wait a little, then say so.
        if ((away = !Online(*s)) && Clock::now() - p->created > std::chrono::seconds(kAwayGraceSeconds)) break;
        if ((closed = req.is_connection_closed())) break;
        s->cv.wait_for(lk, std::chrono::seconds(1));
    }
    if (!p->done) {
        p->abandoned = true;
        if (p->delivered) s->inflight.erase(p->id);
        else RemoveFromQueue(*s, p);
        if (closed) return;   // the client gave up; nobody reads this answer
        if (p->delivered && !away && !s->removed) JsonReply(res, 504, { {"error", "The Telehands agent did not answer in time."} });
        else JsonReply(res, 502, { {"error", "The Telehands agent is not connected to the relay right now (its network is down, or it stopped)."} });
        return;
    }
    res.status = p->status;
    res.body = std::move(p->replyBody);
    if (!p->replyType.empty()) res.set_header("Content-Type", p->replyType);
}

// ---------------------------------------------------------------- housekeeping
void Janitor() {
    for (;;) {
        SleepMs(15000);
        std::lock_guard<std::mutex> lk(g_mu);
        const auto now = Clock::now();
        for (auto it = g_slots.begin(); it != g_slots.end();) {
            Slot& s = *it->second;
            const auto idle = now - s.lastSeen;
            if (s.polling == 0 && idle > std::chrono::minutes(kSlotExpiryMinutes)) {
                Log("Agent " + Describe(s) + " is gone: no contact for " + std::to_string(kSlotExpiryMinutes) + " minutes");
                s.removed = true;
                s.cv.notify_all();
                it = g_slots.erase(it);
                continue;
            }
            if (s.polling == 0 && idle > std::chrono::seconds(60) && !s.awayLogged) {
                s.awayLogged = true;
                Log("Agent " + Describe(s) + " lost contact; its address stays reserved for " + std::to_string(kSlotExpiryMinutes) + " minutes");
            }
            ++it;
        }
        for (auto it = g_lockouts.begin(); it != g_lockouts.end();)
            it = (now > it->second.until && now - it->second.last > std::chrono::hours(1)) ? g_lockouts.erase(it) : std::next(it);
    }
}

// ---------------------------------------------------------------- startup
fs::path DefaultTokenFile() {
#ifdef _WIN32
    fs::path dir = FromU8(EnvVar("APPDATA"));
    dir = dir.empty() ? fs::current_path() : dir / "Telehands";
#else
    std::string xdg = EnvVar("XDG_CONFIG_HOME"), home = EnvVar("HOME");
    fs::path dir = !xdg.empty() ? fs::path(xdg) / "telehands" : !home.empty() ? fs::path(home) / ".config" / "telehands" : fs::current_path();
#endif
    return dir / "relay-token";
}

// The token from --token, $TELEHANDS_RELAY_TOKEN or the token file; a new one is made and saved on the first start.
bool LoadToken(std::string& where, std::string& err) {
    if (g_opt.noToken) { g_opt.token.clear(); return true; }
    if (!g_opt.token.empty()) { where = "--token"; return true; }
    g_opt.token = Trim(EnvVar("TELEHANDS_RELAY_TOKEN"));
    if (!g_opt.token.empty()) { where = "TELEHANDS_RELAY_TOKEN"; return true; }
    fs::path file = g_opt.tokenFile.empty() ? DefaultTokenFile() : FromU8(g_opt.tokenFile);
    where = U8(file);
    std::error_code ec;
    if (fs::exists(file, ec)) {
        std::ifstream f(file, std::ios::binary);
        std::string t((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        g_opt.token = Trim(t);
        if (!g_opt.token.empty()) return true;
    }
    g_opt.token = RandomToken(18);   // 24 characters
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    {
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        f << g_opt.token << "\n";
        if (!f) { err = "cannot write the token file " + U8(file) + " (choose another with --token-file, or give --token)"; return false; }
    }
#ifndef _WIN32
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
#endif
    Log("Made a new relay token and saved it in " + U8(file));
    return true;
}

// The address agents and AI agents use: --public-url, else this server's public IP.
std::string GuessAddress() {
    if (!g_opt.publicUrl.empty()) return g_opt.publicUrl;
    const std::string port = ":" + std::to_string(g_opt.port);
    if (IsLoopback(g_opt.bind)) return "https://<your reverse proxy's address>";
    if (g_opt.bind != "0.0.0.0" && g_opt.bind != "::") return "http://" + g_opt.bind + port;
    for (auto& i : LocalIPv4()) if (IsPublicIPv4(i.ip)) return "http://" + i.ip + port;
    HttpResult r = HttpGetUrl("https://api.ipify.org", 5);   // a cloud VM's public address is not on its interfaces
    std::string ip = r.ok && r.status == 200 ? Trim(r.body) : std::string();
    if (!ip.empty() && ip.size() <= 15 && ip.find_first_not_of("0123456789.") == std::string::npos) return "http://" + ip + port;
    return "http://<this server's address>" + port;
}

bool StdoutIsTerminal() {
#ifdef _WIN32
    return _isatty(_fileno(stdout)) != 0;
#else
    return isatty(1) != 0;
#endif
}

void Usage() {
    std::cout <<
        "rc-relay " << kVersion << " - your own relay for Telehands\n\n"
        "Run it on a server with a public address. rc-agent on machines without one connects out to it\n"
        "(rc-agent --relay-server ADDRESS --relay-token TOKEN), and your AI agent reaches them through it.\n"
        "Everything is end-to-end encrypted between rc-mcp and rc-agent: the relay cannot read or change it.\n\n"
        "Usage: rc-relay [--port N] [--bind ADDRESS] [--public-url URL] [--token TOKEN | --token-file FILE | --no-token]\n"
        "                [--max-agents N]\n\n"
        "  --port N          TCP port (default " << kRelayPort << ")\n"
        "  --bind ADDRESS    address to listen on (default 0.0.0.0; 127.0.0.1 behind a reverse proxy on this server)\n"
        "  --public-url URL  how agents and AI agents reach the relay, e.g. https://relay.example.com behind a reverse\n"
        "                    proxy with HTTPS (default: http://<public IP>:<port>)\n"
        "  --token TOKEN     the secret agents need to use this relay (default: $TELEHANDS_RELAY_TOKEN, else the token\n"
        "                    file, which is made on the first start: " << U8(DefaultTokenFile()) << ")\n"
        "  --token-file FILE keep the token in FILE instead\n"
        "  --no-token        let any rc-agent use the relay (AI agents still need each machine's ID)\n"
        "  --max-agents N    agents served at once (default 100)\n";
}

int Run(const std::vector<std::string>& args) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleTitleW(L"Telehands relay");
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    if (!CryptoInit() || !NetInit()) { std::cerr << "initialisation failed\n"; return 1; }
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        const bool hasValue = i + 1 < args.size();
        if (a == "--port" && hasValue) g_opt.port = std::atoi(args[++i].c_str());
        else if (a == "--bind" && hasValue) g_opt.bind = args[++i];
        else if (a == "--public-url" && hasValue) g_opt.publicUrl = NormalizeUrl(args[++i], kRelayPort);
        else if (a == "--token" && hasValue) g_opt.token = Trim(args[++i]);
        else if (a == "--token-file" && hasValue) g_opt.tokenFile = args[++i];
        else if (a == "--no-token") g_opt.noToken = true;
        else if (a == "--max-agents" && hasValue) g_opt.maxAgents = std::max(1, std::atoi(args[++i].c_str()));
        else if (a == "-h" || a == "--help" || a == "/?") { Usage(); return 0; }
        else { std::cerr << "Unknown option: " << a << "\n\n"; Usage(); return 2; }
    }
    if (g_opt.port <= 0 || g_opt.port > 65535) { std::cerr << "Invalid --port\n"; return 2; }
    // A numeric address: name lookups in the fully static Linux build would load the system's NSS modules.
    if (g_opt.bind == "localhost") g_opt.bind = "127.0.0.1";
    if (g_opt.bind.find_first_not_of("0123456789.:abcdefABCDEF") != std::string::npos ||
        g_opt.bind.find_first_of(".:") == std::string::npos) {
        std::cerr << "--bind needs an IP address of this machine (like 0.0.0.0, 127.0.0.1 or 10.0.0.5), not a name\n";
        return 2;
    }

    std::cout << "Telehands relay " << kVersion << "\n\n";
    std::string tokenSource, err;
    if (!LoadToken(tokenSource, err)) { std::cerr << err << "\n"; return 1; }

    httplib::Server svr;
    svr.new_task_queue = [] { return new ThreadPerConnection(2000); };
    svr.set_payload_max_length(80ull * 1024 * 1024);
    svr.set_read_timeout(60, 0);
    svr.set_write_timeout(60, 0);
    svr.set_keep_alive_timeout(15);
    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(std::string("Telehands relay ") + kVersion + ". Start rc-agent with --relay-server pointing here.\n", "text/plain");
    });
    svr.Get("/_telehands/hello", Hello);
    svr.Get("/_telehands/status", [](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(g_mu);
        int online = 0;
        for (auto& [name, s] : g_slots) online += Online(*s) ? 1 : 0;
        JsonReply(res, 200, { {"relay", "telehands"}, {"version", kVersion}, {"agents", g_slots.size()}, {"connected", online} });
    });
    svr.Post("/_telehands/register", Register);
    svr.Post("/_telehands/poll", Poll);
    svr.Post("/_telehands/reply", Reply);
    const char* kClientRoute = R"(/([a-z0-9]{4,32})(/.*)?)";
    svr.Get(kClientRoute, Forward);
    svr.Post(kClientRoute, Forward);

    if (!svr.bind_to_port(g_opt.bind, g_opt.port)) {
        std::cerr << "Cannot listen on " << g_opt.bind << ":" << g_opt.port << " (in use, or no permission for ports below 1024).\n";
        return 1;
    }
    const bool plainHttp = g_opt.publicUrl.rfind("https://", 0) != 0;
    std::cout << "Listening on " << g_opt.bind << ":" << g_opt.port << "\n";
    if (IsLoopback(g_opt.bind) && g_opt.publicUrl.empty())
        std::cout << "! Only this machine can reach " << g_opt.bind << ": behind a reverse proxy, also give --public-url with its address.\n";
    const std::string address = GuessAddress();
    const bool showToken = StdoutIsTerminal() || tokenSource == "--token";   // keep it out of service logs
    std::string tokenArg = g_opt.token.empty() ? "" : " --relay-token " + (showToken ? g_opt.token : std::string("<token>"));
    std::string bar(66, '=');
    std::cout << "\n" << bar << "\n"
              << "  On each machine your AI agent should work on (no public IP needed), run:\n\n"
              << "      rc-agent --relay-server " << address << tokenArg << "\n\n"
              << "  (or set TELEHANDS_RELAY_SERVER" << (g_opt.token.empty() ? "" : " and TELEHANDS_RELAY_TOKEN") << " there).\n"
              << "  rc-agent then shows what to tell your AI agent, like\n"
              << "      Connect to Telehands at " << address << "/k3j9x2m4pq, ID 482 913 607\n";
    if (g_opt.token.empty()) std::cout << "\n  No token: any rc-agent may use this relay.\n";
    else if (!showToken) std::cout << "\n  <token>: see " << tokenSource << "\n";
    else if (tokenSource != "--token") std::cout << "\n  The token is kept in " << tokenSource << "\n";
    if (plainHttp)
        std::cout << "\n  Plain HTTP is safe (end-to-end encrypted, the token is never sent). For HTTPS, put a reverse\n"
                     "  proxy in front, e.g. `caddy reverse-proxy --from relay.example.com --to 127.0.0.1:" << g_opt.port << "`,\n"
                     "  and start rc-relay with --bind 127.0.0.1 --public-url https://relay.example.com\n";
    std::cout << bar << "\n\nActivity:\n" << std::endl;

    std::thread(Janitor).detach();
    if (!svr.listen_after_bind()) { std::cerr << "The server stopped unexpectedly.\n"; return 1; }
    return 0;
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(Narrow(argv[i]));
    return Run(args);
}
#else
int main(int argc, char** argv) { return Run(std::vector<std::string>(argv + 1, argv + argc)); }
#endif

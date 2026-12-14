// Client for your own relay (rc-relay, relay/main.cpp; the protocol is in common/protocol.h).
// rc-agent connects OUT to the relay, so the target needs no public IP and no open port. Pollers long-poll the relay for
// the requests AI agents send to <relay>/<slot>/...; the agent server answers each one in-process and the answer is
// posted back. When the relay or the network goes away, the pollers keep retrying and re-attach to the same slot, so the
// address stays the same for the whole run.
#include "tunnel.h"
#include "../common/transport.h"
#include "../common/crypto.h"
#include "../common/protocol.h"
#include "../common/log.h"
#include "../common/util.h"
#include <nlohmann/json.hpp>
#include <atomic>
#include <mutex>
#include <thread>

namespace rc {

namespace {

using json = nlohmann::json;

constexpr int kPollers = 2;        // one keeps waiting at the relay while the other brings in a request
constexpr int kMaxWorkers = 128;   // requests answered at once (a call can take kCallWaitSeconds)

int BackoffMs(int failures) {
    static const int steps[] = { 1000, 2000, 4000, 8000 };
    return failures < 4 ? steps[failures] : 15000;
}

struct RelayState : std::enable_shared_from_this<RelayState> {
    std::string base, token, name, initError;
    ForwardHandler handler;
    HttpClient http;
    std::mutex mu;                  // slot, claim, address, generation
    std::string slot, claim = RandomToken(24), address;
    int generation = 0;             // +1 on every successful registration
    std::mutex registerMu;          // one registration at a time
    std::atomic<bool> stop{ false }, fatal{ false }, online{ true };
    std::atomic<int> workers{ 0 };

    // hello + register. isFatal: trying again cannot help (wrong token, not a relay, incompatible version).
    bool Register(std::string& err, bool& isFatal) {
        isFatal = false;
        try { return RegisterOnce(err, isFatal); }
        catch (const std::exception& e) { err = "unexpected answer from the relay at " + base + " (" + e.what() + ")"; return false; }
    }
    bool RegisterOnce(std::string& err, bool& isFatal) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            HttpResult r = http.Get("/_telehands/hello", 15);
            if (!r.ok) { err = "cannot reach " + base + " (" + Trim(r.error) + ")"; return false; }
            json hello = json::parse(r.body, nullptr, false);
            if (r.status >= 500) { err = base + " answers HTTP " + std::to_string(r.status) + " (is rc-relay running?)"; return false; }
            if (r.status != 200 || !hello.is_object() || hello.value("relay", "") != "telehands") {
                err = base + " is not a Telehands relay (HTTP " + std::to_string(r.status) + "). Give rc-agent the address rc-relay shows when it starts.";
                isFatal = true;
                return false;
            }
            if (hello.value("protocol", 0) != kRelayProtocol) {
                err = "the relay at " + base + " (rc-relay " + hello.value("version", std::string("?")) + ") speaks relay protocol " +
                      std::to_string(hello.value("protocol", 0)) + ", this rc-agent " + kVersion + " speaks " + std::to_string(kRelayProtocol) +
                      ": use the same Telehands version for both";
                isFatal = true;
                return false;
            }
            if (hello.value("token", false) && token.empty()) {
                err = "the relay at " + base + " needs its token: start rc-agent with --relay-token TOKEN (rc-relay shows it when it starts)";
                isFatal = true;
                return false;
            }
            std::string slotNow, claimNow;
            { std::lock_guard<std::mutex> lk(mu); slotNow = slot; claimNow = claim; }
            const std::string nonce = hello.value("nonce", "");
            json body = { {"protocol", kRelayProtocol}, {"nonce", nonce}, {"slot", slotNow}, {"claim", claimNow}, {"name", name},
                          {"version", kVersion},
                          {"proof", token.empty() ? std::string() : Hmac(token, "telehands-relay-v1|" + nonce + "|" + slotNow + "|" + claimNow)} };
            r = http.Post("/_telehands/register", body.dump(), 15, "application/json");
            if (!r.ok) { err = "cannot reach " + base + " (" + Trim(r.error) + ")"; return false; }
            json j = json::parse(r.body, nullptr, false);
            const std::string why = j.is_object() ? j.value("error", std::string()) : std::string();
            if (r.status == 401) { err = "the relay at " + base + " refused the token (" + why + "); check --relay-token"; isFatal = true; return false; }
            if (r.status == 409 && !slotNow.empty()) {   // our slot belongs to someone else now: take a new one
                std::lock_guard<std::mutex> lk(mu);
                slot.clear();
                continue;
            }
            if (r.status != 200 || !j.is_object() || j.value("slot", "").empty()) {
                err = "the relay at " + base + " answered HTTP " + std::to_string(r.status) + (why.empty() ? "" : ": " + why);
                return false;
            }
            std::string url = Trim(j.value("url", std::string()));
            while (!url.empty() && url.back() == '/') url.pop_back();
            std::lock_guard<std::mutex> lk(mu);
            slot = j["slot"].get<std::string>();
            address = (url.empty() ? base : url) + "/" + slot;
            ++generation;
            return true;
        }
        err = "the relay at " + base + " keeps refusing the slot";
        return false;
    }

    void MarkOffline(const std::string& why) {
        if (online.exchange(false)) Log("! Lost the connection to the relay (" + why + "); reconnecting...");
    }
    void MarkOnline() {
        if (!online.exchange(true)) Log("Connected to the relay again.");
    }

    // The relay no longer knows our slot (it restarted, or we were away for long): register again. When several pollers
    // notice at once, only the first one registers; `seen` is the generation the caller polled with.
    void Reattach(int seen) {
        std::lock_guard<std::mutex> rl(registerMu);
        { std::lock_guard<std::mutex> lk(mu); if (generation != seen) return; }
        for (int failures = 0; !stop; ++failures) {
            std::string err;
            bool isFatal = false;
            if (Register(err, isFatal)) { MarkOnline(); return; }
            if (isFatal) { Log("! " + err); fatal = true; stop = true; return; }
            MarkOffline(err);
            SleepMs(BackoffMs(failures));
        }
    }

    // Answers one forwarded request on a worker thread and posts the answer back.
    void Serve(const std::string& id, ForwardedRequest req) {
        auto self = shared_from_this();
        auto work = [self, id, req = std::move(req)] {
            ForwardedResponse out;
            try { self->handler(req, out); }
            catch (const std::exception& e) { out.status = 500; out.body = e.what(); out.contentType = "text/plain"; }
            std::string slotNow, claimNow;
            { std::lock_guard<std::mutex> lk(self->mu); slotNow = self->slot; claimNow = self->claim; }
            std::string frame = json{ {"slot", slotNow}, {"claim", claimNow}, {"id", id}, {"status", out.status}, {"type", out.contentType} }.dump();
            frame.push_back('\n');
            frame += out.body;
            for (int attempt = 0; attempt < 5 && !self->stop; ++attempt) {
                HttpResult r = self->http.Post("/_telehands/reply", frame, 60);
                if (r.ok && r.status < 500) break;   // delivered, or nobody waits for it any more
                SleepMs(1000 * (attempt + 1));
            }
            --self->workers;
        };
        if (workers.fetch_add(1) >= kMaxWorkers) work();   // too busy: answer on the poller itself (back-pressure)
        else std::thread(std::move(work)).detach();
    }

    void Poll(int index) {
        std::string ack;   // the request this poller received last: confirms it to the relay
        int failures = 0;
        while (!stop) {
            std::string slotNow, claimNow;
            int gen;
            { std::lock_guard<std::mutex> lk(mu); slotNow = slot; claimNow = claim; gen = generation; }
            json q = { {"slot", slotNow}, {"claim", claimNow}, {"poller", index}, {"ack", ack} };
            HttpResult r = http.Post("/_telehands/poll", q.dump(), kRelayPollSeconds + 20, "application/json");
            if (stop) break;
            if (r.ok && r.status == 204) { ack.clear(); failures = 0; MarkOnline(); continue; }
            if (r.ok && r.status == 200) {
                failures = 0;
                MarkOnline();
                const size_t nl = r.body.find('\n');
                json meta = nl == std::string::npos ? json() : json::parse(r.body.substr(0, nl), nullptr, false);
                ForwardedRequest req;
                try {
                    if (!meta.is_object() || meta.value("id", "").empty()) throw std::runtime_error("no id");
                    ack = meta["id"].get<std::string>();
                    req = { meta.value("method", "GET"), meta.value("target", "/"), r.body.substr(nl + 1),
                            meta.value("type", ""), meta.value("client", "") };
                } catch (const std::exception&) { ack.clear(); continue; }   // mangled on the way: ignore it
                Serve(ack, std::move(req));
                continue;
            }
            if (r.ok && (r.status == 404 || r.status == 403)) { ack.clear(); Reattach(gen); continue; }
            MarkOffline(r.ok ? "HTTP " + std::to_string(r.status) : Trim(r.error));   // relay or network down
            SleepMs(BackoffMs(failures++));
        }
    }
};

class OwnRelay : public Tunnel {
public:
    OwnRelay(const std::string& server, const std::string& token, const std::string& name, ForwardHandler handler)
        : st_(std::make_shared<RelayState>()) {
        st_->base = NormalizeUrl(server, kRelayPort);
        st_->token = token;
        st_->name = name;
        st_->handler = std::move(handler);
        if (st_->base.empty()) st_->initError = "no relay server address given";
        else st_->http.Init(st_->base, st_->initError);
    }
    ~OwnRelay() override { Stop(); }

    std::string Name() const override { return "your relay " + st_->base; }

    std::string Start(int, std::string& err) override {
        if (!st_->initError.empty()) { err = st_->initError; st_->fatal = true; return {}; }
        bool isFatal = false;
        if (!st_->Register(err, isFatal)) { st_->fatal = isFatal; return {}; }
        for (int i = 0; i < kPollers; ++i) std::thread([st = st_, i] { st->Poll(i); }).detach();
        return Address();
    }
    bool Alive() const override { return !st_->fatal; }
    void Stop() override { st_->stop = true; }   // pollers end after their current request (they own the state)
    bool Reconnects() const override { return true; }
    std::string Address() const override {
        std::lock_guard<std::mutex> lk(st_->mu);
        return st_->address;
    }

private:
    std::shared_ptr<RelayState> st_;
};

} // namespace

std::unique_ptr<Tunnel> MakeOwnRelayTunnel(const std::string& server, const std::string& token, const std::string& name,
                                           ForwardHandler handler) {
    return std::make_unique<OwnRelay>(server, token, name, std::move(handler));
}

} // namespace rc

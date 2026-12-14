#pragma once
// Wire protocol: rc-mcp (next to the AI agent) connects TO rc-agent (on the target).
//
// The target shows "ID 482 913 607" (and, for internet connections, an address such as 85.12.4.7:8765 or
// https://x.trycloudflare.com). The ID is a password for a PAKE; everything after the handshake is sealed
// with the derived session key (crypto.h).
//
// Local network discovery (UDP kDiscoveryPort, broadcast):
//   rc-mcp -> "RCDISC1 <nonce>"          rc-agent -> "RCHERE1 <nonce> {json: port, name, os}"
//
// HTTP on the agent port (plain HTTP; over a Cloudflare tunnel it is HTTPS up to Cloudflare):
//   GET  /rc/ping?n=X                 -> "rc-pong X"     (reachability self-test)
//   POST /rc/pake1  {sid, Y}          -> {hs, Y}         client element -> agent element + handshake id
//   POST /rc/pake2  {hs, confirm}     -> 403 wrong ID | 429 locked out | sealed{t:"welcome", session, confirm, info}
//   POST /rc/call   session "\n" sealed{dir:"m2a", t:"call", seq, id, tool, args}
//                   -> sealed{dir:"a2m", t:"result", seq, id, done, result}   (waits up to kCallWaitSeconds)
//   POST /rc/wait   session "\n" sealed{dir:"m2a", t:"wait", seq, id}  -> same as call (long poll)
//   POST /rc/bye    session "\n" sealed{dir:"m2a", t:"bye", seq}
//   410 = unknown session (agent restarted), 409 = replayed seq.
// seq numbers are unique per session (a sliding window rejects replays); dir stops reflection.
//
// Your own relay (rc-relay, relay/main.cpp) on a server with a public address, for targets without one. rc-agent
// connects OUT to it over HTTP(S); AI agents reach the target at <relay>/<slot>/... and the relay hands those requests to
// the agent, which answers them in-process. The relay only forwards: it never sees the ID or the session keys.
//   GET  /_telehands/hello              -> {relay:"telehands", protocol, version, nonce, token: bool}
//   POST /_telehands/register {protocol, nonce, proof, slot, claim, name, version}
//        proof = HMAC-SHA256(relay token, "telehands-relay-v1|" nonce "|" slot "|" claim): the token itself is never sent.
//        slot "" = give me a new one; a known slot with the same claim re-attaches (the address stays the same).
//        -> {slot, url} | 401 wrong token | 409 slot owned by another claim | 429 too many wrong tokens | 503 full
//   POST /_telehands/poll   {slot, claim, poller, ack}  (held up to kRelayPollSeconds)
//        -> 204 nothing | 200 {id, method, target, type, client} "\n" <request body> | 404 unknown slot: register again
//        ack = id of the request this poller received last. A request the poller never acknowledges (its answer to the
//        poll was lost on the way) is delivered again.
//   POST /_telehands/reply  {slot, claim, id, status, type} "\n" <response body>  -> 204
//   ANY  /<slot>/<path>     the client's request, forwarded as ANY /<path>. 404 unknown slot, 502 the agent is not
//        connected, 504 no answer in time.

namespace rc {
constexpr const char* kVersion = "0.3.0";
constexpr int kDefaultPort = 8765;          // agent TCP port (next free one is used if taken)
constexpr int kDiscoveryPort = 8764;        // agent UDP discovery port (local network mode)
constexpr int kCallWaitSeconds = 20;        // a call/wait request is answered after at most this long
constexpr size_t kMaxToolOutput = 30000;    // bytes of text returned to the AI per call
constexpr size_t kTransferChunk = 1024 * 1024;   // small enough for free relays' request limits
constexpr int kIdDigits = 9;
constexpr int kRelayPort = 8766;            // rc-relay's default TCP port
constexpr int kRelayProtocol = 1;           // version of the /_telehands/ API between rc-agent and rc-relay
constexpr int kRelayPollSeconds = 25;       // the relay answers a poll after at most this long (keeps NATs and proxies awake)
} // namespace rc

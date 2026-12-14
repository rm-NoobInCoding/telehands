#pragma once
// Cryptography (libsodium):
//  * Seal/Open: XSalsa20-Poly1305 authenticated encryption of every message after the handshake.
//  * PAKE: the 9-digit ID shown on the target is a password, far too short to be a key by itself.
//    CPace over ristretto255 turns it into a strong shared session key: an eavesdropper (the LAN, a tunnel
//    provider) learns nothing it could brute-force offline, and an active attacker gets exactly one guess
//    per handshake, which the agent rate-limits.
#include <string>
#include <array>
#include <cstdint>

namespace rc {

using Key = std::array<uint8_t, 32>;
using Bytes32 = std::array<uint8_t, 32>;

bool CryptoInit();
Key RandomKey();
std::string RandomToken(size_t bytes);           // url-safe base64 of random bytes
uint32_t RandomUniform(uint32_t upperBound);
std::string Seal(const Key& key, const std::string& plaintext);
bool Open(const Key& key, const std::string& sealed, std::string& plaintext);

std::string KeyToString(const Key& key);         // url-safe base64
bool KeyFromString(const std::string& s, Key& key);

// ---- PAKE (CPace, ristretto255) ----
struct PakeKeys {
    Key enc;               // session key for Seal/Open
    Bytes32 confirmClient; // proves to the agent that the client knows the ID
    Bytes32 confirmServer; // proves to the client that it reached the real agent
};
// Each side: pick a secret scalar and the public element for (password, sid). sid = client-chosen random string.
bool PakeStart(const std::string& password, const std::string& sid, Bytes32& scalar, Bytes32& pub);
// Both sides derive the same keys from their scalar and the two public elements.
bool PakeFinish(const std::string& password, const std::string& sid, const Bytes32& scalar,
                const Bytes32& clientPub, const Bytes32& serverPub, bool isClient, PakeKeys& out);
bool EqualCT(const Bytes32& a, const Bytes32& b);

// HMAC-SHA256 of `message` under a key of any length, url-safe base64 (the relay token proof).
std::string Hmac(const std::string& key, const std::string& message);
bool EqualStringsCT(const std::string& a, const std::string& b);   // constant time for equal lengths

std::string B64(const Bytes32& b);
bool FromB64(const std::string& s, Bytes32& out);

} // namespace rc

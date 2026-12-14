#include "crypto.h"
#include "util.h"
#include <sodium.h>
#include <cstring>

namespace rc {

bool CryptoInit() { return sodium_init() >= 0; }

Key RandomKey() {
    Key k;
    randombytes_buf(k.data(), k.size());
    return k;
}

uint32_t RandomUniform(uint32_t upperBound) { return randombytes_uniform(upperBound); }

std::string RandomToken(size_t bytes) {
    std::string b(bytes, '\0');
    randombytes_buf(b.data(), b.size());
    return Base64UrlEncode(reinterpret_cast<const uint8_t*>(b.data()), b.size());
}

std::string Seal(const Key& key, const std::string& pt) {
    std::string out(crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES + pt.size(), '\0');
    auto* nonce = reinterpret_cast<unsigned char*>(out.data());
    randombytes_buf(nonce, crypto_secretbox_NONCEBYTES);
    crypto_secretbox_easy(nonce + crypto_secretbox_NONCEBYTES,
                          reinterpret_cast<const unsigned char*>(pt.data()), pt.size(), nonce, key.data());
    return out;
}

bool Open(const Key& key, const std::string& sealed, std::string& pt) {
    if (sealed.size() < crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES) return false;
    auto* nonce = reinterpret_cast<const unsigned char*>(sealed.data());
    size_t clen = sealed.size() - crypto_secretbox_NONCEBYTES;
    pt.assign(clen - crypto_secretbox_MACBYTES, '\0');
    return crypto_secretbox_open_easy(reinterpret_cast<unsigned char*>(pt.data()),
                                      nonce + crypto_secretbox_NONCEBYTES, clen, nonce, key.data()) == 0;
}

std::string KeyToString(const Key& key) { return Base64UrlEncode(key.data(), key.size()); }

bool KeyFromString(const std::string& s, Key& key) {
    std::string raw;
    if (!Base64Decode(s, raw) || raw.size() != key.size()) return false;
    std::copy(raw.begin(), raw.end(), key.begin());
    return true;
}

std::string B64(const Bytes32& b) { return Base64UrlEncode(b.data(), b.size()); }
bool FromB64(const std::string& s, Bytes32& out) { return KeyFromString(s, out); }

// ---------------------------------------------------------------- PAKE
// The "RemoteClaude-..." labels below are wire-protocol constants from the project's former name. They stay as they are:
// changing them makes every agent built earlier fail the handshake (it would look like a wrong ID).
static void Generator(const std::string& password, const std::string& sid, unsigned char G[32]) {
    std::string in = "RemoteClaude-CPace-ristretto255-v1|" + std::to_string(sid.size()) + ":" + sid + "|" + password;
    unsigned char h[crypto_hash_sha512_BYTES];
    crypto_hash_sha512(h, reinterpret_cast<const unsigned char*>(in.data()), in.size());
    crypto_core_ristretto255_from_hash(G, h);
}

bool PakeStart(const std::string& password, const std::string& sid, Bytes32& scalar, Bytes32& pub) {
    unsigned char G[32];
    Generator(password, sid, G);
    crypto_core_ristretto255_scalar_random(scalar.data());
    return crypto_scalarmult_ristretto255(pub.data(), scalar.data(), G) == 0;
}

static void Derive(const unsigned char isk[64], const char* label, unsigned char out[32]) {
    crypto_generichash(out, 32, reinterpret_cast<const unsigned char*>(label), std::strlen(label), isk, 64);
}

bool PakeFinish(const std::string& password, const std::string& sid, const Bytes32& scalar,
                const Bytes32& clientPub, const Bytes32& serverPub, bool isClient, PakeKeys& out) {
    (void)password;
    const Bytes32& peer = isClient ? serverPub : clientPub;
    if (!crypto_core_ristretto255_is_valid_point(peer.data())) return false;
    unsigned char K[32];
    if (crypto_scalarmult_ristretto255(K, scalar.data(), peer.data()) != 0) return false;   // identity element
    // ISK = H(label | sid | client element | server element | K)
    crypto_hash_sha512_state st;
    crypto_hash_sha512_init(&st);
    const std::string label = "RemoteClaude-ISK-v1|" + std::to_string(sid.size()) + ":" + sid;
    crypto_hash_sha512_update(&st, reinterpret_cast<const unsigned char*>(label.data()), label.size());
    crypto_hash_sha512_update(&st, clientPub.data(), 32);
    crypto_hash_sha512_update(&st, serverPub.data(), 32);
    crypto_hash_sha512_update(&st, K, 32);
    unsigned char isk[64];
    crypto_hash_sha512_final(&st, isk);
    sodium_memzero(K, sizeof(K));
    Derive(isk, "session-key", out.enc.data());
    Derive(isk, "confirm-client", out.confirmClient.data());
    Derive(isk, "confirm-server", out.confirmServer.data());
    sodium_memzero(isk, sizeof(isk));
    return true;
}

bool EqualCT(const Bytes32& a, const Bytes32& b) { return sodium_memcmp(a.data(), b.data(), 32) == 0; }

std::string Hmac(const std::string& key, const std::string& message) {
    unsigned char mac[crypto_auth_hmacsha256_BYTES];
    crypto_auth_hmacsha256_state st;
    crypto_auth_hmacsha256_init(&st, reinterpret_cast<const unsigned char*>(key.data()), key.size());
    crypto_auth_hmacsha256_update(&st, reinterpret_cast<const unsigned char*>(message.data()), message.size());
    crypto_auth_hmacsha256_final(&st, mac);
    return Base64UrlEncode(mac, sizeof(mac));
}

bool EqualStringsCT(const std::string& a, const std::string& b) {
    return a.size() == b.size() && sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

} // namespace rc

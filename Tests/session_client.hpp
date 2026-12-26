/**
 * @file session_client.hpp
 * @brief The client side of the command session, for host tests.
 *
 * Talks to the real CommandBridge the way tools/ble-cmd-test and
 * tools/mqtt_crypto_test.py do. It keeps its own key and counters, so a test
 * never opens a device frame with the device's own session state.
 */
#pragma once

#include "ChaCha20.hpp"
#include "FrameCodec.hpp"
#include "Sha256.hpp"

extern "C" {
#include "uECC.h"
}

#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace testclient {

using Bytes = std::vector<uint8_t>;
using arcana::FrameCodec;
using arcana::crypto::ChaCha20;
using arcana::crypto::Sha256;

constexpr uint8_t kSidPlain = 0x00;
constexpr uint8_t kSidEncrypted = 0x10;

inline Bytes frame(const Bytes& payload, uint8_t sid) {
    Bytes out(payload.size() + FrameCodec::kOverhead);
    size_t len = 0;
    if (!FrameCodec::frame(payload.data(), payload.size(), FrameCodec::kFlagFin,
                           sid, out.data(), out.size(), len)) return {};
    out.resize(len);
    return out;
}

inline bool deframe(const Bytes& raw, Bytes& payload, uint8_t& sid) {
    const uint8_t* p = nullptr;
    size_t len = 0;
    uint8_t flags = 0;
    if (!FrameCodec::deframe(raw.data(), raw.size(), p, len, flags, sid)) return false;
    payload.assign(p, p + len);
    return true;
}

inline Bytes fromHex(const std::string& s) {
    Bytes out;
    for (size_t i = 0; i + 1 < s.size(); i += 2) {
        out.push_back(static_cast<uint8_t>(std::stoul(s.substr(i, 2), nullptr, 16)));
    }
    return out;
}

/** `name = hex` lines, '#' comments (Tests/vectors/command_session.txt). */
inline std::map<std::string, Bytes> loadVectors(const char* path) {
    std::map<std::string, Bytes> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find(" = ");
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        out[line.substr(0, eq)] = fromHex(line.substr(eq + 3));
    }
    return out;
}

inline int rng(uint8_t* dest, unsigned size) {
    static uint32_t state = 0x5EED1234u;
    for (unsigned i = 0; i < size; ++i) {
        state = state * 1103515245u + 12345u;
        dest[i] = static_cast<uint8_t>(state >> 16);
    }
    return 1;
}

class SessionClient {
public:
    explicit SessionClient(const uint8_t* deviceKey) : mDeviceKey(deviceKey, deviceKey + 32) {
        uECC_set_rng(rng);
        uECC_make_key(mPub, mPriv, uECC_secp256r1());
    }

    Bytes keyExchangeRequest() const {
        Bytes p = {0x04, 0x01, 0x00};
        p.insert(p.end(), mPub, mPub + 64);
        return frame(p, kSidPlain);
    }

    /** Checks the authentication tag and derives the session key. */
    bool acceptKeyExchange(const Bytes& raw) {
        Bytes p;
        uint8_t sid = 0xFF;
        if (!deframe(raw, p, sid) || sid != kSidPlain || p.size() != 100) return false;
        if (p[0] != 0x04 || p[1] != 0x01 || p[2] != 0 || p[3] != 96) return false;
        uint8_t auth[128], tag[32], shared[32];
        std::memcpy(auth, &p[4], 64);
        std::memcpy(auth + 64, mPub, 64);
        Sha256::hmac(mDeviceKey.data(), 32, auth, sizeof(auth), tag);
        if (std::memcmp(tag, &p[68], 32) != 0) return false;
        if (!uECC_shared_secret(&p[4], mPriv, shared, uECC_secp256r1())) return false;
        uint8_t key[32];
        Sha256::hkdf(shared, 32, mDeviceKey.data(), 32,
                     reinterpret_cast<const uint8_t*>("ARCANA-SESSION"), 14, key, 32);
        setKey(key);
        return true;
    }

    void setKey(const uint8_t* key) {
        std::memcpy(mKey, key, 32);
        mTx = 0;
    }
    const uint8_t* key() const { return mKey; }

    /** [nonce:12][ciphertext][hmac:32] in a sid 0x10 frame. */
    Bytes seal(const Bytes& plain) {
        uint8_t nonce[12] = {};
        std::memcpy(nonce, &mTx, 4);
        ++mTx;
        return sealWithNonce(plain, nonce);
    }

    Bytes sealWithNonce(const Bytes& plain, const uint8_t nonce[12]) const {
        Bytes p(nonce, nonce + 12);
        p.insert(p.end(), plain.begin(), plain.end());
        ChaCha20::crypt(mKey, nonce, 0, p.data() + 12, static_cast<uint16_t>(plain.size()));
        uint8_t mac[32];
        Sha256::hmac(mKey, 32, p.data(), p.size(), mac);
        p.insert(p.end(), mac, mac + 32);
        return frame(p, kSidEncrypted);
    }

    bool open(const Bytes& raw, Bytes& plain, uint8_t nonce[12]) const {
        Bytes p;
        uint8_t sid = 0;
        if (!deframe(raw, p, sid) || sid != kSidEncrypted || p.size() < 45) return false;
        uint8_t mac[32];
        Sha256::hmac(mKey, 32, p.data(), p.size() - 32, mac);
        if (std::memcmp(mac, &p[p.size() - 32], 32) != 0) return false;
        std::memcpy(nonce, p.data(), 12);
        plain.assign(p.begin() + 12, p.end() - 32);
        ChaCha20::crypt(mKey, nonce, 0, plain.data(), static_cast<uint16_t>(plain.size()));
        return true;
    }

private:
    Bytes mDeviceKey;
    uint8_t mPriv[32] = {};
    uint8_t mPub[64] = {};
    uint8_t mKey[32] = {};
    uint32_t mTx = 0;
};

/** The six varint fields of SensorData; sint32 fields 1-4 are zigzag coded. */
inline bool decodeSensor(const Bytes& pb, int32_t out[7]) {
    size_t i = 0;
    int seen = 0;
    while (i < pb.size()) {
        const uint8_t tag = pb[i++];
        const uint8_t field = tag >> 3;
        if ((tag & 7) != 0 || field < 1 || field > 6) return false;
        uint32_t v = 0;
        int shift = 0;
        for (;;) {
            if (i >= pb.size() || shift > 28) return false;
            const uint8_t b = pb[i++];
            v |= static_cast<uint32_t>(b & 0x7F) << shift;
            shift += 7;
            if (!(b & 0x80)) break;
        }
        out[field] = field <= 4 ? static_cast<int32_t>((v >> 1) ^ (~(v & 1) + 1))
                                : static_cast<int32_t>(v);
        ++seen;
    }
    return seen == 6;
}

/** Protobuf bytes of the readings, i.e. what an unencrypted frame would carry. */
inline bool contains(const Bytes& haystack, const Bytes& needle) {
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (std::memcmp(&haystack[i], needle.data(), needle.size()) == 0) return true;
    }
    return false;
}

} // namespace testclient

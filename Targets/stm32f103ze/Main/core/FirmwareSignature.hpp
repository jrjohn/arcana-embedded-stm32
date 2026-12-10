#pragma once

// Signed OTA image — trailer appended by tools/sign_firmware.py.
//
// Download = image bytes || 128-byte trailer (all integers little-endian):
//
//   off  len  field
//     0    8  magic      "ARCFWSG1"
//     8    4  version    uint32, MAJOR*1000000 + MINOR*1000 + PATCH
//    12   16  board      target id, NUL padded ("stm32f103ze")
//    28    4  imageLen   bytes of image before the trailer
//    32   32  sha256     SHA-256(image)
//    64   64  signature  ECDSA-P256 raw r||s over SHA-256(trailer[0..64))
//
// Same format as arcana-embedded-esp32. The App checks it on the SD-card copy before
// it writes ota_meta.bin / sets the BKP flag that makes the bootloader flash the image.

#include "Sha256.hpp"
#include "uECC.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace arcana {
namespace ota {

constexpr size_t kTrailerSize = 128;
constexpr size_t kSignedLen = 64;
constexpr size_t kBoardLen = 16;
constexpr char kTrailerMagic[8] = {'A', 'R', 'C', 'F', 'W', 'S', 'G', '1'};
constexpr const char kBoardId[] = "stm32f103ze";

enum class VerifyResult : uint8_t {
    Ok = 0,
    BadMagic,        // no trailer / unsigned image
    LengthMismatch,
    BoardMismatch,
    BadSignature,    // not signed by the trusted key
    HashMismatch,    // image bytes differ from the signed hash
    Downgrade,       // version <= running version
};

/** "1.2.7" → 1002007; 0 on malformed input. */
constexpr uint32_t parseVersion(const char* s) {
    uint32_t parts[3] = {0, 0, 0};
    int idx = 0;
    bool digit = false;
    for (; *s; ++s) {
        if (*s >= '0' && *s <= '9') {
            parts[idx] = parts[idx] * 10 + static_cast<uint32_t>(*s - '0');
            if (parts[idx] > 999) return 0;
            digit = true;
        } else if (*s == '.' && digit && idx < 2) {
            ++idx;
            digit = false;
        } else {
            return 0;
        }
    }
    if (idx != 2 || !digit) return 0;
    return parts[0] * 1000000u + parts[1] * 1000u + parts[2];
}

inline uint32_t trailerVersion(const uint8_t t[kTrailerSize]) {
    return (uint32_t)t[8] | ((uint32_t)t[9] << 8) | ((uint32_t)t[10] << 16) |
           ((uint32_t)t[11] << 24);
}

/**
 * @param trailer       last 128 bytes of the download
 * @param imageDigest   SHA-256 of the bytes before the trailer
 * @param imageLen      number of bytes before the trailer
 */
inline VerifyResult checkTrailer(const uint8_t trailer[kTrailerSize],
                                 const uint8_t imageDigest[32], uint32_t imageLen,
                                 const uint8_t trustedPub[64], const char* board,
                                 uint32_t runningVersion, bool allowDowngrade) {
    if (memcmp(trailer, kTrailerMagic, sizeof(kTrailerMagic)) != 0) return VerifyResult::BadMagic;
    uint32_t len = (uint32_t)trailer[28] | ((uint32_t)trailer[29] << 8) |
                   ((uint32_t)trailer[30] << 16) | ((uint32_t)trailer[31] << 24);
    if (len != imageLen) return VerifyResult::LengthMismatch;

    char want[kBoardLen] = {};
    size_t bl = board ? strlen(board) : kBoardLen;
    if (bl >= kBoardLen) return VerifyResult::BoardMismatch;
    memcpy(want, board, bl);
    if (memcmp(trailer + 12, want, kBoardLen) != 0) return VerifyResult::BoardMismatch;

    uint8_t h[32];
    crypto::Sha256::hash(trailer, kSignedLen, h);
    const struct uECC_Curve_t* curve = uECC_secp256r1();
    if (!trustedPub || !uECC_valid_public_key(trustedPub, curve) ||
        uECC_verify(trustedPub, h, sizeof(h), trailer + kSignedLen, curve) != 1)
        return VerifyResult::BadSignature;

    if (memcmp(imageDigest, trailer + 32, 32) != 0) return VerifyResult::HashMismatch;
    if (!allowDowngrade && trailerVersion(trailer) <= runningVersion) return VerifyResult::Downgrade;
    return VerifyResult::Ok;
}

} // namespace ota
} // namespace arcana

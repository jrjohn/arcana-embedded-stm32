#pragma once

/**
 * @file HwRandom.hpp
 * @brief Random bytes for keys and nonces. The STM32F103 has no hardware generator.
 *
 * Every call hashes 1024 ADC noise samples together with the chip UID, the timers and the
 * state left by the previous call, and expands the result with ChaCha20. If the noise source
 * is dead or stuck the call fails, and the caller must not go on: a predictable key is worse
 * than none. This is a careful design, not a certified generator (e.g. SP 800-90B).
 */

#include <cstdint>

namespace arcana {

class HwRandom {
public:
    static const uint16_t SAMPLES = 1024;
    static const uint16_t MIN_CHANGES = 64;  // samples that differ from the one before

    static bool fill(uint8_t* dest, uint16_t size);

    /// uECC_RNG_Function: 0 makes uECC_make_key fail.
    static int uecc(uint8_t* dest, unsigned size) {
        return fill(dest, static_cast<uint16_t>(size)) ? 1 : 0;
    }

private:
    friend struct HwRandomTestAccess;
    static uint8_t sState[32];
};

} // namespace arcana

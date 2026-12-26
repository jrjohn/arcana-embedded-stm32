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

#include "AdcNoise.hpp"
#include "ChaCha20.hpp"
#include "Sha256.hpp"
#include "stm32f1xx_hal.h"
#include <cstdint>
#include <cstring>

namespace arcana {

class HwRandom {
public:
    static const uint16_t SAMPLES = 1024;
    static const uint16_t MIN_CHANGES = 64;  // samples that differ from the one before

    static bool fill(uint8_t* dest, uint16_t size) {
        static uint8_t sState[crypto::Sha256::HASH_SIZE] = {};

        crypto::Sha256::Context ctx;
        crypto::Sha256::init(ctx);
        crypto::Sha256::update(ctx, sState, sizeof(sState));
        crypto::Sha256::update(ctx, reinterpret_cast<const uint8_t*>(UID_BASE), 12);

        uint16_t last = 0;
        uint16_t changes = 0;
        for (uint16_t i = 0; i < SAMPLES; i++) {
            uint16_t now = 0;
            if (!AdcNoise::sample(now)) return false;
            if (i > 0 && now != last) changes++;
            last = now;
            const uint32_t mix[2] = { now ^ (DWT->CYCCNT << 12), SysTick->VAL };
            crypto::Sha256::update(ctx, reinterpret_cast<const uint8_t*>(mix), sizeof(mix));
        }
        if (changes < MIN_CHANGES) return false;

        uint8_t seed[crypto::Sha256::HASH_SIZE];
        crypto::Sha256::final(ctx, seed);

        // Separate streams for the caller and for the state that goes into the next call.
        const uint8_t outNonce[12] = {0};
        const uint8_t stateNonce[12] = {1};
        memset(dest, 0, size);
        crypto::ChaCha20::crypt(seed, outNonce, 0, dest, size);
        memset(sState, 0, sizeof(sState));
        crypto::ChaCha20::crypt(seed, stateNonce, 0, sState, sizeof(sState));
        memset(seed, 0, sizeof(seed));
        return true;
    }

    /// uECC_RNG_Function: 0 makes uECC_make_key fail.
    static int uecc(uint8_t* dest, unsigned size) {
        return fill(dest, static_cast<uint16_t>(size)) ? 1 : 0;
    }
};

} // namespace arcana

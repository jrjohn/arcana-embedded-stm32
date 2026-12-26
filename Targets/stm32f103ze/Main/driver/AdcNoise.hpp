#pragma once

#include <cstdint>

namespace arcana {

/**
 * @brief Noise source: the internal temperature sensor on ADC1, sampled too briefly to settle.
 *
 * The low bits of the conversions vary with thermal and supply noise. ADC1 is not used for
 * anything else in this firmware. Register access only, so nothing here runs on the host;
 * HwRandom does the conditioning and the health check.
 */
class AdcNoise {
public:
    /// One conversion, about 4 us with interrupts masked. False if the ADC does not answer.
    static bool sample(uint16_t& out);
};

} // namespace arcana

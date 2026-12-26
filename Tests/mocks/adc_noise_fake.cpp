// Fake noise source for host tests: driver/AdcNoise.cpp is register code. A different value
// on every call, unless a test makes the source stick or stop.
#include "AdcNoise.hpp"
#include <cstdlib>

int g_test_adc_noise = 1;   // 1 = noisy, 0 = stuck, -1 = no answer

bool arcana::AdcNoise::sample(uint16_t& out) {
    out = g_test_adc_noise > 0 ? static_cast<uint16_t>(rand() & 0x0FFF) : 1700;
    return g_test_adc_noise >= 0;
}

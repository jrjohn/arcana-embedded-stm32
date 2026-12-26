// Random bytes for keys and nonces, and the nonces of the sensor streams. The timers of the host
// stub stand still, as they would at the same moment of two boots: only the noise differs.
#include <gtest/gtest.h>
#include <algorithm>
#include <set>
#include <vector>
#include "HwRandom.hpp"
#include "SensorNonce.hpp"

using arcana::HwRandom;
using arcana::SensorNonce;

extern int g_test_adc_noise;

namespace arcana {
struct HwRandomTestAccess {
    static void powerOn() { std::fill(HwRandom::sState, HwRandom::sState + 32, 0); }
};
}

namespace {
struct HwRandomTest : ::testing::Test {
    void TearDown() override { g_test_adc_noise = 1; }
};
using Nonce = std::vector<uint8_t>;
Nonce nonceAt(SensorNonce& n, uint32_t tick) {
    Nonce out(12);
    EXPECT_TRUE(n.next(tick, out.data()));
    return out;
}
bool ones(uint8_t* p, uint16_t n) { std::fill(p, p + n, 0xFF); return true; }
bool noRandom(uint8_t*, uint16_t) { return false; }
}

TEST_F(HwRandomTest, EveryCallGivesOtherBytes) {
    std::set<Nonce> seen;
    for (int i = 0; i < 50; ++i) {
        Nonce v(32);
        ASSERT_TRUE(HwRandom::fill(v.data(), 32));
        EXPECT_TRUE(seen.insert(v).second);
    }
}

TEST_F(HwRandomTest, EveryPowerOnGivesOtherBytes) {
    std::set<Nonce> seen;       // UID, timers and state are the same each time
    for (int boot = 0; boot < 20; ++boot) {
        arcana::HwRandomTestAccess::powerOn();
        Nonce v(32);
        ASSERT_TRUE(HwRandom::fill(v.data(), 32));
        EXPECT_TRUE(seen.insert(v).second) << "boot " << boot;
    }
}

TEST_F(HwRandomTest, StuckOrDeadNoiseSourceGivesNoKey) {
    uint8_t v[32];
    for (int noise : {0, -1}) {
        g_test_adc_noise = noise;
        EXPECT_FALSE(HwRandom::fill(v, sizeof v)) << noise;
        EXPECT_EQ(HwRandom::uecc(v, sizeof v), 0) << noise;
    }
    g_test_adc_noise = 1;
    EXPECT_EQ(HwRandom::uecc(v, sizeof v), 1);
}

TEST_F(HwRandomTest, SensorNonceDiffersAfterARestartAtTheSameTick) {
    SensorNonce first, second;
    ASSERT_TRUE(first.seed(HwRandom::fill));
    ASSERT_TRUE(second.seed(HwRandom::fill));
    const Nonce a = nonceAt(first, 5000), b = nonceAt(second, 5000);
    EXPECT_TRUE(std::equal(a.begin(), a.begin() + 4, b.begin())) << "receivers show the tick";
    EXPECT_NE(a, b);
}

TEST_F(HwRandomTest, SensorNonceNeverRepeatsWithinABoot) {
    SensorNonce n;
    ASSERT_TRUE(n.seed(ones));      // the salt counter overflows into its second word
    std::set<Nonce> seen;
    for (uint32_t tick : {10u, 10u, 20u, 0xFFFFFFFFu, 10u, 20u, 20u}) {
        EXPECT_TRUE(seen.insert(nonceAt(n, tick)).second) << tick;
    }
}

TEST_F(HwRandomTest, NoSaltNoNonce) {
    SensorNonce n;
    uint8_t out[12];
    EXPECT_FALSE(n.next(1, out));
    EXPECT_FALSE(n.seed(noRandom));
    EXPECT_FALSE(n.next(1, out));
}

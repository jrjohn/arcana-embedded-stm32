#pragma once

#include <cstdint>
#include <cstring>

namespace arcana {

/**
 * @brief Nonces for one sensor stream: [tick:4][salt:8].
 *
 * The comm key survives a restart and is shared by BLE and MQTT, while the tick starts again
 * at 0. So each stream draws its own salt once per boot. The receiver takes the nonce from the
 * message as before.
 */
class SensorNonce {
public:
    static const uint8_t SALT_SIZE = 8;

    /// Fills the salt with random(buffer, size). Without a salt next() refuses.
    template <typename Random>
    bool seed(Random random) {
        mReady = random(reinterpret_cast<uint8_t*>(mSalt), static_cast<uint16_t>(sizeof(mSalt)));
        mUsed = false;
        return mReady;
    }

    bool next(uint32_t tick, uint8_t nonce[12]) {
        if (!mReady) return false;
        // Same tick again, or the tick counter wrapped (after 49.7 days): next salt.
        if (mUsed && tick <= mLastTick && ++mSalt[0] == 0) ++mSalt[1];
        mUsed = true;
        mLastTick = tick;
        memcpy(nonce, &tick, 4);
        memcpy(nonce + 4, mSalt, SALT_SIZE);
        return true;
    }

private:
    uint32_t mSalt[SALT_SIZE / 4] = {};
    uint32_t mLastTick = 0;
    bool mReady = false;
    bool mUsed = false;
};

} // namespace arcana

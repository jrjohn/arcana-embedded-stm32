#pragma once

#include "RegistrationService.hpp"
#include "Esp8266.hpp"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "CompanyKey.hpp"
#include <cstddef>
#include <cstdint>

namespace arcana {
namespace reg {

/**
 * Verify the registration server's ephemeral ECDH key.
 *
 * Server side (tools/server/registration_api.py ecdsa_sign_server_pub):
 *   sig = ECDSA-P256-SHA256(company_priv, server_pub[64] || device_id[0:8]), DER.
 * Binding device_id stops a signature captured for one device being replayed
 * to another. Strict DER only; any parse anomaly is a rejection.
 *
 * @param companyPub  64-byte raw x||y company public key (trust anchor)
 * @param serverPub   64-byte raw x||y server public key as received
 * @param deviceId    8 ASCII chars, as sent in RegisterRequest.device_id
 * @return true only if the signature verifies under companyPub
 */
bool verifyServerPubSignature(const uint8_t companyPub[64],
                              const uint8_t serverPub[64],
                              const char* deviceId,
                              const uint8_t* derSig, size_t derLen);

class RegistrationServiceImpl : public RegistrationService {
public:
    static RegistrationServiceImpl& getInstance();

    bool isRegistered() const override { return mCreds.valid; }
    const Credentials& credentials() const override { return mCreds; }

    /**
     * Attempt registration via HTTP POST to server.
     * Uses ESP8266 TCP — caller must ensure WiFi is connected.
     * @param esp  ESP8266 instance
     * @return true if registered (or already was)
     */
    bool doRegistration() override;

    /** Load credentials from device.ats CONFIG. Call at boot. */
    bool loadCredentials();

    /** Save credentials to device.ats CONFIG. */
    bool saveCredentials();

    /** Invalidate cached credentials (force re-register on next attempt) */
    void invalidate() override { mCreds.valid = false; mForceRegister = true; }

    /** Get 8-char device ID (hex of hardware UID) */
    const char* deviceId() const { return mDeviceId; }

    /** Get comm_key (ECDH-derived). Falls back to device_key if not registered. */
    const uint8_t* getCommKey() const override {
        return mCreds.hasCommKey ? mCreds.commKey : mDeviceKey;
    }

private:
    /* Test access — host gtest fixtures populate mCreds for "registered"
     * branches in MqttServiceImpl + HttpUploadServiceImpl. */
    friend struct RegistrationServiceTestAccess;

    RegistrationServiceImpl();

    bool httpRegister(Esp8266& esp);
    bool parseResponse(const uint8_t* payload, uint16_t len);

    Credentials mCreds;
    char mDeviceId[9];    // "32FFD605\0"
    uint8_t mDeviceKey[32]; // derived from UID (used as public_key for TOFU)
    bool mForceRegister = false;

    // Temporary storage for server response (used between parseResponse and comm_key)
    uint8_t mServerPub[64];
    uint8_t mServerPubLen = 0;
    uint8_t mEcdsaSig[72];
    uint8_t mEcdsaSigLen = 0;

    // Trust anchor for server_pub signatures. Only the test-access friend
    // repoints it (to a test key); production always uses kCompanyPub.
    const uint8_t* mTrustAnchor = crypto::kCompanyPub;
};

} // namespace reg
} // namespace arcana

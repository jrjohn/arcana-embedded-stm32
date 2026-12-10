#pragma once

#include <cstdint>

namespace arcana {

/**
 * @brief OTA firmware update service interface
 *
 * Downloads a signed firmware image via ESP8266 (AT+CIPSTART "SSL"; the AT
 * firmware does not verify the server certificate), writes it to SD card,
 * verifies the firmware-key ECDSA signature, board id and version
 * (core/FirmwareSignature.hpp), then sets the OTA flag and resets.
 */
class OtaService {
public:
    virtual ~OtaService() = default;

    /**
     * @brief Start OTA update (blocks until complete or failed)
     * @param host  Server hostname/IP
     * @param port  Server port (typically 443)
     * @param path  HTTP path of the signed image (e.g. "/firmware.signed.bin")
     * @param expectedSize  Size of the signed download (image + 128-byte trailer)
     * @param expectedCrc32 CRC-32 (IEEE) of the download; 0 skips only the CRC,
     *                      never the signature / version checks
     * @return true if download + verify succeeded and system will reset
     */
    virtual bool startUpdate(const char* host, uint16_t port,
                             const char* path, uint32_t expectedSize,
                             uint32_t expectedCrc32) = 0;

    /** @brief Get download progress (0-100) */
    virtual uint8_t getProgress() const = 0;

    /** @brief Check if OTA is currently in progress */
    virtual bool isActive() const = 0;
};

} // namespace arcana

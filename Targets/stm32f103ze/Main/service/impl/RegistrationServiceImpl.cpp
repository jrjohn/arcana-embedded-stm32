#include "RegistrationServiceImpl.hpp"
#include "AtsStorageService.hpp"
#include "DeviceKey.hpp"
#include "ChaCha20.hpp"
#include "CompanyKey.hpp"
#include "Crc32.hpp"
#include "HwRandom.hpp"
#include "Credentials.hpp"
#include "ff.h"
#include "Log.hpp"
#include "EventCodes.hpp"
#include "registration.pb.h"
#include "Crc16.hpp"
#include "FreeRTOS.h"
#include "task.h"
#include <pb_encode.h>
#include <pb_decode.h>
#include <cstdio>
#include <cstring>
extern "C" {
#include "uECC.h"
}
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

namespace arcana {
namespace reg {

static const char* REG_SERVER = "arcana.boo";
static const uint16_t REG_PORT = 8088;

// FrameCodec constants (same as Shared/Inc/FrameCodec.hpp)
static const uint8_t FRAME_MAGIC[] = {0xAC, 0xDA};
static const uint8_t FRAME_VER = 0x01;
static const uint8_t SID_REGISTER = 0x10;

RegistrationServiceImpl::RegistrationServiceImpl()
    : mCreds{}
    , mDeviceId{}
    , mDeviceKey{}
{
    // Derive device ID (8-char hex of first 4 UID bytes)
    uint8_t uid[12];
    crypto::DeviceKey::getUID(uid);
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0; i < 4; i++) {
        mDeviceId[i * 2]     = hex[uid[i] >> 4];
        mDeviceId[i * 2 + 1] = hex[uid[i] & 0x0F];
    }
    mDeviceId[8] = '\0';

    // Derive device key (32 bytes) — used as "public key" for TOFU registration
    crypto::DeviceKey::deriveKey(mDeviceKey);
}

RegistrationServiceImpl& RegistrationServiceImpl::getInstance() {
    static RegistrationServiceImpl sInstance;
    return sInstance;
}

// ---------------------------------------------------------------------------
// Credential persistence — one record in device.ats ch2, and a copy in creds.enc
// ---------------------------------------------------------------------------
// device.ats: packRecord() below; the database encrypts its blocks.
// creds.enc:  [magic "CRD1":4][nonce:12][encrypted packCreds():256][crc32:4] = 276 bytes

static const uint16_t CRED_PLAIN_SIZE = 256;
static const uint8_t  CRED_MAGIC[4] = {'C','R','D','1'};
static const uint16_t CRED_FILE_SIZE = 4 + 12 + CRED_PLAIN_SIZE + 4;  // 276

extern "C" volatile uint8_t g_exfat_ready;

// --- Common: encrypt/decrypt + pack/unpack ---

// Validation magic at plaintext[218..219] — detects corrupt decryption
static const uint8_t CRED_VALID_MAGIC[2] = {0xCE, 0xED};

static void packCreds(uint8_t* plain, const RegistrationService::Credentials& c) {
    memset(plain, 0, CRED_PLAIN_SIZE);
    uint16_t off = 0;
    memcpy(plain + off, c.mqttUser,    36); off += 36;
    memcpy(plain + off, c.mqttPass,    36); off += 36;
    memcpy(plain + off, c.mqttBroker,  36); off += 36;
    memcpy(plain + off, &c.mqttPort,    2); off += 2;
    memcpy(plain + off, c.uploadToken, 72); off += 72;
    memcpy(plain + off, c.topicPrefix, 36); off += 36;  // off=218
    // comm_key (32 bytes) at offset 218
    memcpy(plain + off, c.commKey,     32); off += 32;   // off=250
    plain[off] = c.hasCommKey ? 1 : 0; off += 1;        // off=251
    // Validation magic at offset 254-255
    plain[254] = CRED_VALID_MAGIC[0];
    plain[255] = CRED_VALID_MAGIC[1];
}

static bool unpackCreds(const uint8_t* plain, RegistrationService::Credentials& c) {
    // Check decryption validity — try new format first, then legacy
    bool newFormat = (plain[254] == CRED_VALID_MAGIC[0] && plain[255] == CRED_VALID_MAGIC[1]);
    bool legacyFormat = (plain[218] == CRED_VALID_MAGIC[0] && plain[219] == CRED_VALID_MAGIC[1]);
    if (!newFormat && !legacyFormat) {
        return false;  // corrupt or wrong key
    }

    uint16_t off = 0;
    memcpy(c.mqttUser,    plain + off, 36); off += 36;
    memcpy(c.mqttPass,    plain + off, 36); off += 36;
    memcpy(c.mqttBroker,  plain + off, 36); off += 36;
    memcpy(&c.mqttPort,   plain + off,  2); off += 2;
    memcpy(c.uploadToken, plain + off, 72); off += 72;
    memcpy(c.topicPrefix, plain + off, 36); off += 36;

    if (newFormat) {
        memcpy(c.commKey, plain + off, 32); off += 32;
        c.hasCommKey = (plain[off] == 1);
    } else {
        memset(c.commKey, 0, 32);
        c.hasCommKey = false;
    }

    return c.mqttUser[0] != '\0' && c.mqttBroker[0] != '\0';
}

// --- device.ats record: the fixed layout of packCreds() does not fit, so strings are stored
// one after the other. [magic:2][hasCommKey:1][port:2][commKey:32][5 strings, each ending in 0]

static const uint16_t CRED_RECORD_SIZE = atsstorage::AtsStorageService::CREDENTIALS_MAX;
static const uint8_t  CRED_RECORD_MAGIC[2] = {'C','2'};
static const uint16_t CRED_RECORD_HEADER = 2 + 1 + 2 + 32;
typedef RegistrationService::Credentials Creds;
// The user name is the device id (8 characters); every other string may use its whole field.
static_assert(CRED_RECORD_HEADER + 9 + sizeof(Creds::mqttPass) + sizeof(Creds::mqttBroker)
              + sizeof(Creds::uploadToken) + sizeof(Creds::topicPrefix) <= CRED_RECORD_SIZE,
              "credentials do not fit in one device.ats record");

static bool putString(uint8_t* rec, uint16_t& off, const char* field, size_t fieldSize) {
    size_t len = strnlen(field, fieldSize);
    if (len == fieldSize || off + len + 1 > CRED_RECORD_SIZE) return false;
    memcpy(rec + off, field, len);
    off += (uint16_t)(len + 1);  // the record is zeroed, so the terminator is there
    return true;
}

static bool getString(const uint8_t* rec, uint16_t& off, char* field, size_t fieldSize) {
    size_t len = strnlen((const char*)rec + off, CRED_RECORD_SIZE - off);
    if (off + len >= CRED_RECORD_SIZE || len >= fieldSize) return false;
    memset(field, 0, fieldSize);
    memcpy(field, rec + off, len);
    off += (uint16_t)(len + 1);
    return true;
}

static bool packRecord(uint8_t* rec, const Creds& c) {
    memset(rec, 0, CRED_RECORD_SIZE);
    memcpy(rec, CRED_RECORD_MAGIC, 2);
    rec[2] = c.hasCommKey ? 1 : 0;
    memcpy(rec + 3, &c.mqttPort, 2);
    memcpy(rec + 5, c.commKey, 32);
    uint16_t off = CRED_RECORD_HEADER;
    return putString(rec, off, c.mqttUser, sizeof(c.mqttUser))
        && putString(rec, off, c.mqttPass, sizeof(c.mqttPass))
        && putString(rec, off, c.mqttBroker, sizeof(c.mqttBroker))
        && putString(rec, off, c.uploadToken, sizeof(c.uploadToken))
        && putString(rec, off, c.topicPrefix, sizeof(c.topicPrefix));
}

static bool unpackRecord(const uint8_t* rec, Creds& c) {
    if (memcmp(rec, CRED_RECORD_MAGIC, 2) != 0) return false;
    c.hasCommKey = (rec[2] == 1);
    memcpy(&c.mqttPort, rec + 3, 2);
    memcpy(c.commKey, rec + 5, 32);
    uint16_t off = CRED_RECORD_HEADER;
    return getString(rec, off, c.mqttUser, sizeof(c.mqttUser))
        && getString(rec, off, c.mqttPass, sizeof(c.mqttPass))
        && getString(rec, off, c.mqttBroker, sizeof(c.mqttBroker))
        && getString(rec, off, c.uploadToken, sizeof(c.uploadToken))
        && getString(rec, off, c.topicPrefix, sizeof(c.topicPrefix))
        && c.mqttUser[0] != '\0' && c.mqttBroker[0] != '\0';
}

// --- Try device.ats ch2 ---

static bool loadFromDeviceAts(uint8_t* deviceKey, RegistrationService::Credentials& creds) {
    auto& storage = *RegistrationServiceImpl::getInstance().input.Storage;
    if (!storage.isReady()) return false;

    uint8_t data[CRED_RECORD_SIZE];
    uint16_t dataLen = 0;
    if (!storage.loadCredentials(data, sizeof(data), dataLen) || dataLen < CRED_RECORD_SIZE)
        return false;

    // Block encryption protects the data — no app-level decrypt needed
    return unpackRecord(data, creds);
}

static bool saveToDeviceAts(uint8_t* deviceKey, const RegistrationService::Credentials& creds) {
    auto& storage = *RegistrationServiceImpl::getInstance().input.Storage;
    if (!storage.isReady()) return false;

    // Block encryption protects the data — store plaintext credentials
    uint8_t data[CRED_RECORD_SIZE];
    return packRecord(data, creds) && storage.saveCredentials(data, sizeof(data));
}

// --- Fallback: creds.enc file ---

// Shared static FIL + buffer for creds.enc (saves ~800 bytes stack)
static FIL sCredFil;
static uint8_t sCredFileBuf[CRED_FILE_SIZE];

static bool loadFromFile(uint8_t* deviceKey, RegistrationService::Credentials& creds) {
    if (f_open(&sCredFil, "creds.enc", FA_READ) != FR_OK) return false;
    UINT br;
    FRESULT fr = f_read(&sCredFil, sCredFileBuf, CRED_FILE_SIZE, &br);
    f_close(&sCredFil);
    if (fr != FR_OK || br != CRED_FILE_SIZE) return false;
    if (memcmp(sCredFileBuf, CRED_MAGIC, 4) != 0) return false;

    uint32_t stored, calc;
    memcpy(&stored, sCredFileBuf + CRED_FILE_SIZE - 4, 4);
    calc = ~crc32(0xFFFFFFFF, sCredFileBuf, CRED_FILE_SIZE - 4);
    if (stored != calc) return false;

    uint8_t plain[CRED_PLAIN_SIZE];
    memcpy(plain, sCredFileBuf + 16, CRED_PLAIN_SIZE);
    crypto::ChaCha20::crypt(deviceKey, sCredFileBuf + 4, 0, plain, CRED_PLAIN_SIZE);
    return unpackCreds(plain, creds);
}

static bool saveToFile(uint8_t* deviceKey, const RegistrationService::Credentials& creds) {
    uint8_t plain[CRED_PLAIN_SIZE];
    uint8_t nonce[12];

    packCreds(plain, creds);
    uint32_t tick = xTaskGetTickCount();
    memcpy(nonce, &tick, 4);
    // getUID copies 12 bytes but only 8 remain at nonce+4; copy just 8 bytes
    {
        uint8_t uid[crypto::DeviceKey::UID_SIZE];
        crypto::DeviceKey::getUID(uid);
        memcpy(nonce + 4, uid, 8);
    }
    crypto::ChaCha20::crypt(deviceKey, nonce, 0, plain, CRED_PLAIN_SIZE);

    memcpy(sCredFileBuf, CRED_MAGIC, 4);
    memcpy(sCredFileBuf + 4, nonce, 12);
    memcpy(sCredFileBuf + 16, plain, CRED_PLAIN_SIZE);
    uint32_t crc = ~crc32(0xFFFFFFFF, sCredFileBuf, CRED_FILE_SIZE - 4);
    memcpy(sCredFileBuf + CRED_FILE_SIZE - 4, &crc, 4);

    if (f_open(&sCredFil, "creds.tmp", FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return false;
    UINT bw;
    FRESULT fr = f_write(&sCredFil, sCredFileBuf, CRED_FILE_SIZE, &bw);
    f_close(&sCredFil);
    if (fr != FR_OK || bw != CRED_FILE_SIZE) return false;
    f_unlink("creds.enc");
    f_rename("creds.tmp", "creds.enc");
    return true;
}

// --- Public API ---

bool RegistrationServiceImpl::loadCredentials() {
    auto& storage = *input.Storage;

    // Wait for SD card + device.ats to be ready (ATS task races with MQTT task)
    for (int i = 0; i < 30; i++) {
        if (g_exfat_ready && storage.isReady()) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (!g_exfat_ready) return false;

    // Try device.ats ch2 first (black box)
    if (storage.isReady() && loadFromDeviceAts(mDeviceKey, mCreds)) {
        // Validate: username must match this device's ID
        if (strcmp(mCreds.mqttUser, mDeviceId) == 0) {
            mCreds.valid = true;
            LOG_I(ats::ErrorSource::Reg, evt::REG_LOADED_CH2);
            return true;
        }
        LOG_W(ats::ErrorSource::Reg, evt::REG_CH2_CORRUPT);
    }
    // Fallback: creds.enc (boards registered by older firmware have only this copy)
    if (loadFromFile(mDeviceKey, mCreds)) {
        if (strcmp(mCreds.mqttUser, mDeviceId) == 0) {
            mCreds.valid = true;
            LOG_I(ats::ErrorSource::Reg, evt::REG_LOADED_ENC);
            // Put the missing copy back; the board works without it, so a failure is not an error
            if (saveToDeviceAts(mDeviceKey, mCreds)) LOG_I(ats::ErrorSource::Reg, evt::REG_SAVED_CH2);
            return true;
        }
        LOG_W(ats::ErrorSource::Reg, evt::REG_ENC_CORRUPT);
    }
    mCreds.valid = false;
    return false;
}

bool RegistrationServiceImpl::saveCredentials() {
    // Both copies every time: a stale creds.enc must never be what is left when device.ats is lost
    bool ok = false;
    if (saveToDeviceAts(mDeviceKey, mCreds)) {
        LOG_I(ats::ErrorSource::Reg, evt::REG_SAVED_CH2);
        ok = true;
    }
    if (saveToFile(mDeviceKey, mCreds)) {
        LOG_I(ats::ErrorSource::Reg, evt::REG_SAVED_ENC);
        ok = true;
    }
    if (!ok) LOG_E(ats::ErrorSource::Reg, evt::REG_SAVE_FAIL);
    return ok;
}

// ---------------------------------------------------------------------------
// Registration via HTTP POST
// ---------------------------------------------------------------------------

bool RegistrationServiceImpl::doRegistration() {
    if (mCreds.valid) return true;  // already registered

    // Try loading from storage (skip if invalidated — stale data)
    if (!mForceRegister && loadCredentials() && mCreds.valid) return true;
    mForceRegister = false;

    // Server-side comm_key — no ECDH on device, httpRegister fits in MQTT task stack
    Esp8266& esp = Esp8266::getInstance();
    if (!httpRegister(esp)) return false;

    saveCredentials();
    return true;
}

bool RegistrationServiceImpl::httpRegister(Esp8266& esp) {
    LOG_I(ats::ErrorSource::Reg, evt::REG_START);

    // --- Generate ephemeral EC P-256 keypair (uECC — lightweight) ---
    const struct uECC_Curve_t* curve = uECC_secp256r1();
    uECC_set_rng(HwRandom::uecc);

    uint8_t devPriv[32];
    uint8_t devPub[64];
    if (!uECC_make_key(devPub, devPriv, curve)) {
        LOG_E(ats::ErrorSource::Reg, 0x0D22);  // keypair gen failed
        return false;
    }

    // --- Encode RegisterRequest protobuf ---
    arcana_RegisterRequest req = arcana_RegisterRequest_init_zero;
    strncpy(req.device_id, mDeviceId, sizeof(req.device_id) - 1);
    memcpy(req.public_key.bytes, mDeviceKey, 32);
    memset(req.public_key.bytes + 32, 0, 32);
    req.public_key.size = 64;
    req.firmware_ver = 0x0100;
    // Attach ephemeral ECDH public key
    memcpy(req.ecdh_pub.bytes, devPub, 64);
    req.ecdh_pub.size = 64;

    uint8_t pbBuf[192];  // larger: ecdh_pub adds 66 bytes
    pb_ostream_t stream = pb_ostream_from_buffer(pbBuf, sizeof(pbBuf));
    if (!pb_encode(&stream, arcana_RegisterRequest_fields, &req)) {
        LOG_E(ats::ErrorSource::Reg, evt::REG_PB_FAIL);
        return false;
    }
    uint16_t pbLen = (uint16_t)stream.bytes_written;

    // --- Wrap in FrameCodec ---
    // [magic:2][ver:1][flags:1][sid:1][len:2][payload:N][crc:2]
    uint8_t frame[256];
    uint16_t fIdx = 0;
    frame[fIdx++] = FRAME_MAGIC[0];
    frame[fIdx++] = FRAME_MAGIC[1];
    frame[fIdx++] = FRAME_VER;
    frame[fIdx++] = 0x01;  // FLAG_FIN
    frame[fIdx++] = SID_REGISTER;
    frame[fIdx++] = (uint8_t)(pbLen & 0xFF);
    frame[fIdx++] = (uint8_t)(pbLen >> 8);
    memcpy(frame + fIdx, pbBuf, pbLen);
    fIdx += pbLen;
    // CRC-16 over header + payload
    uint16_t crc = crc16(0,frame, fIdx);
    frame[fIdx++] = (uint8_t)(crc & 0xFF);
    frame[fIdx++] = (uint8_t)(crc >> 8);

    uint16_t frameLen = fIdx;

    // --- TCP connect ---
    char cmd[80];
    snprintf(cmd, sizeof(cmd), "AT+CIPSTART=\"SSL\",\"%s\",%u", REG_SERVER, REG_PORT);
    if (!esp.sendCmd(cmd, "OK", 10000)) {
        if (!esp.responseContains("ALREADY CONNECTED")) {
            LOG_E(ats::ErrorSource::Reg, evt::REG_TCP_FAIL);
            return false;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(200));

    // --- HTTP POST header ---
    char header[256];
    int hLen = snprintf(header, sizeof(header),
        "POST /api/register HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Content-Length: %u\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Connection: close\r\n"
        "\r\n",
        REG_SERVER, frameLen);

    // Send header + body
    uint16_t totalLen = (uint16_t)(hLen + frameLen);
    char cipsend[24];
    snprintf(cipsend, sizeof(cipsend), "AT+CIPSEND=%u", totalLen);
    if (!esp.sendCmd(cipsend, ">", 3000)) {
        LOG_E(ats::ErrorSource::Reg, evt::REG_CIPSEND_FAIL);
        esp.sendCmd("AT+CIPCLOSE", "OK", 1000);
        return false;
    }

    esp.sendData(reinterpret_cast<const uint8_t*>(header), hLen, 3000);
    esp.sendData(frame, frameLen, 3000);

    if (!esp.waitFor("SEND OK", 5000)) {
        LOG_E(ats::ErrorSource::Reg, evt::REG_SEND_FAIL);
        esp.sendCmd("AT+CIPCLOSE", "OK", 1000);
        return false;
    }

    // --- Wait for response (headers + body in separate +IPD chunks) ---
    esp.clearRx();
    esp.setIpdPassthrough(true);

    // Wait for server to process + respond (3s) then collect all data
    vTaskDelay(pdMS_TO_TICKS(4000));

    // Multiple waitFor to drain semaphore for each +IPD chunk
    for (int i = 0; i < 5; i++) {
        if (!esp.waitFor("+IPD", 1000)) break;
    }
    vTaskDelay(pdMS_TO_TICKS(500));  // let final IDLE event fire

    const uint8_t* raw = reinterpret_cast<const uint8_t*>(esp.getResponse());
    uint16_t respLen = esp.getResponseLen();
    LOG_D(ats::ErrorSource::Reg, evt::REG_RESP_BYTES, (uint32_t)respLen);

    // Search for FrameCodec magic 0xAC 0xDA 0x01 in response (after HTTP headers)
    bool found = false;
    for (uint16_t i = 0; i + 9 <= respLen; i++) {
        if (raw[i] == 0xAC && raw[i + 1] == 0xDA && raw[i + 2] == FRAME_VER) {
            uint16_t pLen = raw[i + 5] | (raw[i + 6] << 8);
            uint16_t totalFrame = 7 + pLen + 2;
            if (i + totalFrame <= respLen) {
                uint16_t expectedCrc = crc16(0, raw + i, 7 + pLen);
                uint16_t receivedCrc = raw[i + 7 + pLen] | (raw[i + 7 + pLen + 1] << 8);
                LOG_D(ats::ErrorSource::Reg, evt::REG_FRAME_FOUND, (uint32_t)i);
                if (expectedCrc == receivedCrc) {
                    const uint8_t* framePayload = raw + i + 7;
                    // Try cleartext first
                    found = parseResponse(framePayload, pLen);
                    // If cleartext failed and payload long enough, try encrypted
                    if (!found && pLen > 12) {
                        uint8_t* enc = const_cast<uint8_t*>(framePayload + 12);
                        uint16_t encLen = pLen - 12;
                        crypto::ChaCha20::crypt(mDeviceKey, framePayload, 0, enc, encLen);
                        found = parseResponse(enc, encLen);
                    }
                }
            } else {
                LOG_W(ats::ErrorSource::Reg, evt::REG_FRAME_TRUNC);
            }
            break;
        }
    }
    if (!found) {
        LOG_W(ats::ErrorSource::Reg, evt::REG_NO_FRAME, (uint32_t)respLen);
    }

    esp.setIpdPassthrough(false);
    esp.sendCmd("AT+CIPCLOSE", "OK", 1000);

    if (found && mCreds.valid) {
        mCreds.hasCommKey = false;
        // --- ECDH: derive comm_key from shared secret ---
        // parseResponse only sets mCreds.valid after server_pub has verified
        // against the company key, so mServerPub is authenticated here.
        if (mServerPubLen == 64) {
            // uECC shared secret: devPriv × serverPub
            uint8_t shared[32];
            if (uECC_shared_secret(mServerPub, devPriv, shared, curve)) {
                { uint32_t sp; memcpy(&sp, shared, 4);
                  LOG_D(ats::ErrorSource::Reg, 0x0D23, sp); }  // shared secret preview
                // HKDF: comm_key = HMAC(HMAC(device_id, shared), "ARCANA-COMM" + 0x01)
                uint8_t prk[32];
                {
                    mbedtls_md_context_t hm;
                    mbedtls_md_init(&hm);
                    const mbedtls_md_info_t* mi = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
                    mbedtls_md_setup(&hm, mi, 1);
                    mbedtls_md_hmac_starts(&hm, reinterpret_cast<const uint8_t*>(mDeviceId), 8);
                    mbedtls_md_hmac_update(&hm, shared, 32);
                    mbedtls_md_hmac_finish(&hm, prk);
                    mbedtls_md_free(&hm);
                }
                {
                    const uint8_t info[] = "ARCANA-COMM";
                    uint8_t infoBlock[sizeof(info)];
                    memcpy(infoBlock, info, sizeof(info) - 1);
                    infoBlock[sizeof(info) - 1] = 0x01;

                    mbedtls_md_context_t hm;
                    mbedtls_md_init(&hm);
                    const mbedtls_md_info_t* mi = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
                    mbedtls_md_setup(&hm, mi, 1);
                    mbedtls_md_hmac_starts(&hm, prk, 32);
                    mbedtls_md_hmac_update(&hm, infoBlock, sizeof(info));
                    mbedtls_md_hmac_finish(&hm, mCreds.commKey);
                    mbedtls_md_free(&hm);
                }
                mCreds.hasCommKey = true;
                { uint32_t ck; memcpy(&ck, mCreds.commKey, 4);
                  LOG_I(ats::ErrorSource::Reg, 0x0D21, ck); }  // comm_key derived
            }
        }
        // No other server_pub shape is accepted: the former "32 bytes = comm_key
        // in the clear" fallback let anyone on the path choose the key.

        // Clear ephemeral private key (PFS)
        memset(devPriv, 0, sizeof(devPriv));

        if (!mCreds.hasCommKey) {
            // ECDH failed (invalid point etc.) — do not report a registration
            // whose command/data channel key was never established.
            mCreds.valid = false;
            LOG_E(ats::ErrorSource::Reg, evt::REG_ECDH_FAIL);
            return false;
        }

        LOG_I(ats::ErrorSource::Reg, evt::REG_OK);
        return true;
    }

    memset(devPriv, 0, sizeof(devPriv));
    LOG_E(ats::ErrorSource::Reg, evt::REG_PARSE_FAIL);
    return false;
}

namespace {

// Parse one DER INTEGER (minimal encoding, positive) into a 32-byte big-endian
// buffer. Advances *p. Returns false on any non-canonical or oversized value.
bool derReadInt(const uint8_t*& p, const uint8_t* end, uint8_t out[32]) {
    if (end - p < 2 || p[0] != 0x02) return false;
    size_t n = p[1];
    p += 2;
    if (n == 0 || n > 33 || (size_t)(end - p) < n) return false;
    if (p[0] & 0x80) return false;                              // negative
    if (n > 1 && p[0] == 0x00 && !(p[1] & 0x80)) return false;  // non-minimal
    if (n == 33) { ++p; --n; }                                  // 0x00 sign pad
    memset(out, 0, 32);
    memcpy(out + (32 - n), p, n);
    p += n;
    return true;
}

} // namespace

bool verifyServerPubSignature(const uint8_t companyPub[64],
                              const uint8_t serverPub[64],
                              const char* deviceId,
                              const uint8_t* derSig, size_t derLen) {
    if (!companyPub || !serverPub || !deviceId || !derSig) return false;
    // SEQUENCE { INTEGER r, INTEGER s }, short-form length, nothing trailing.
    if (derLen < 8 || derLen > 72) return false;
    if (derSig[0] != 0x30 || derSig[1] >= 0x80 || (size_t)derSig[1] + 2 != derLen) return false;
    const uint8_t* p = derSig + 2;
    const uint8_t* end = derSig + derLen;
    uint8_t rs[64];
    if (!derReadInt(p, end, rs) || !derReadInt(p, end, rs + 32) || p != end) return false;

    uint8_t msg[64 + 8];
    memcpy(msg, serverPub, 64);
    memcpy(msg + 64, deviceId, 8);
    uint8_t hash[32];
    if (mbedtls_sha256(msg, sizeof(msg), hash, 0) != 0) return false;

    const struct uECC_Curve_t* curve = uECC_secp256r1();
    // uECC_verify rejects r/s outside [1, n-1]; also make sure the anchor is a
    // valid point (a zeroed/garbled key must not accept anything).
    if (!uECC_valid_public_key(companyPub, curve)) return false;
    return uECC_verify(companyPub, hash, sizeof(hash), rs, curve) == 1;
}

bool RegistrationServiceImpl::parseResponse(const uint8_t* payload, uint16_t len) {
    // Decode RegisterResponse protobuf
    arcana_RegisterResponse resp = arcana_RegisterResponse_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(payload, len);
    if (!pb_decode(&stream, arcana_RegisterResponse_fields, &resp)) {
        LOG_E(ats::ErrorSource::Reg, evt::REG_PB_DECODE_FAIL, (uint32_t)len);
        return false;
    }

    if (!resp.success) {
        LOG_E(ats::ErrorSource::Reg, evt::REG_SERVER_ERROR);
        return false;
    }

    // Authenticate the server before accepting anything from it. server_pub
    // must be a 64-byte P-256 point signed by the company key over
    // (server_pub || device_id). No signature, a bad one, or any other
    // server_pub length (incl. the legacy 32-byte raw comm_key) is rejected.
    mServerPubLen = 0;
    mEcdsaSigLen = 0;
    if (resp.server_pub.size != 64) {
        LOG_E(ats::ErrorSource::Reg, evt::REG_NO_SERVER_PUB, (uint32_t)resp.server_pub.size);
        return false;
    }
    if (!verifyServerPubSignature(mTrustAnchor, resp.server_pub.bytes, mDeviceId,
                                  resp.ecdsa_sig.bytes, resp.ecdsa_sig.size)) {
        LOG_E(ats::ErrorSource::Reg, evt::REG_SIG_INVALID, (uint32_t)resp.ecdsa_sig.size);
        return false;
    }
    memcpy(mServerPub, resp.server_pub.bytes, 64);
    mServerPubLen = 64;
    memcpy(mEcdsaSig, resp.ecdsa_sig.bytes, resp.ecdsa_sig.size);
    mEcdsaSigLen = (uint8_t)resp.ecdsa_sig.size;

    // Store credentials (memcpy + explicit null-terminate to avoid -Wstringop-truncation)
    memcpy(mCreds.mqttUser, resp.mqtt_user, sizeof(mCreds.mqttUser) - 1);
    mCreds.mqttUser[sizeof(mCreds.mqttUser) - 1] = '\0';
    memcpy(mCreds.mqttPass, resp.mqtt_pass, sizeof(mCreds.mqttPass) - 1);
    mCreds.mqttPass[sizeof(mCreds.mqttPass) - 1] = '\0';
    memcpy(mCreds.mqttBroker, resp.mqtt_broker, sizeof(mCreds.mqttBroker) - 1);
    mCreds.mqttBroker[sizeof(mCreds.mqttBroker) - 1] = '\0';
    mCreds.mqttPort = (uint16_t)resp.mqtt_port;
    memcpy(mCreds.uploadToken, resp.upload_token, sizeof(mCreds.uploadToken) - 1);
    mCreds.uploadToken[sizeof(mCreds.uploadToken) - 1] = '\0';
    memcpy(mCreds.topicPrefix, resp.topic_prefix, sizeof(mCreds.topicPrefix) - 1);
    mCreds.topicPrefix[sizeof(mCreds.topicPrefix) - 1] = '\0';

    mCreds.valid = true;
    return true;
}

} // namespace reg
} // namespace arcana

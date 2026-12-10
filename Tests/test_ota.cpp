/**
 * @file test_ota.cpp
 * @brief Host coverage suite for OtaServiceImpl.cpp.
 *
 * Compiles the production OtaServiceImpl.cpp against:
 *   - Esp8266 mock (programmable AT-command queue)
 *   - ff.h in-memory FatFs
 *   - HAL stub (BKP, NVIC_SystemReset, HAL_PWR_EnableBkUpAccess)
 *
 * The full startUpdate path ends in NVIC_SystemReset() which is a no-op
 * on host, so we can drive it end-to-end.
 *
 * Strategy: each test exercises one of the helpers (verifyCrc, writeOtaMeta)
 * directly via friend access OR drives startUpdate to hit a specific failure
 * branch (httpGet/receiveToFile/verify/meta) by programming the Esp8266
 * response queue.
 */
#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include "stm32f1xx_hal.h"
#include "ff.h"
#include "Crc32.hpp"
#include "ota_header.h"

#include "OtaServiceImpl.hpp"
#include "Esp8266.hpp"
#include "FirmwareSignature.hpp"
#include "FirmwareVersion.hpp"
#include "CompanyKey.hpp"
#include "FirmwareKey.hpp"
#include "Sha256.hpp"
#include "uECC.h"
#include <cstdio>
#include <cstdlib>
#include <string>

namespace arcana {

/* Friend struct — exposes private methods for direct testing */
struct OtaServiceTestAccess {
    static bool httpGet(OtaServiceImpl& s, const char* host, uint16_t port,
                        const char* path) {
        return s.httpGet(host, port, path);
    }
    static bool receiveToFile(OtaServiceImpl& s, uint32_t expected) {
        return s.receiveToFile(expected);
    }
    static bool verifyCrc(OtaServiceImpl& s, uint32_t crc, uint32_t size) {
        return s.verifyCrc(crc, size);
    }
    static bool writeOtaMeta(OtaServiceImpl& s, uint32_t fwSize, uint32_t crc,
                              const char* version) {
        return s.writeOtaMeta(fwSize, crc, version);
    }
    static void setOtaFlag(OtaServiceImpl& s) { s.setOtaFlag(); }
    static volatile uint8_t& progress(OtaServiceImpl& s) { return s.mProgress; }
    static volatile bool&    active(OtaServiceImpl& s)    { return s.mActive; }
    static void setTrustAnchor(OtaServiceImpl& s, const uint8_t* k) { s.mTrustAnchor = k; }
    static const uint8_t* trustAnchor(OtaServiceImpl& s) { return s.mTrustAnchor; }
};

} // namespace arcana

using arcana::OtaServiceImpl;
using arcana::OtaServiceTestAccess;
using arcana::Esp8266;

namespace {

OtaServiceImpl& ota() {
    return static_cast<OtaServiceImpl&>(OtaServiceImpl::getInstance());
}

void resetEnvironment() {
    test_ff_reset();
    Esp8266::getInstance().resetForTest();
    auto& s = ota();
    OtaServiceTestAccess::progress(s) = 0;
    OtaServiceTestAccess::active(s)   = false;
    s.input.esp = &Esp8266::getInstance();
    OtaServiceTestAccess::setTrustAnchor(s, arcana::crypto::kFirmwarePub);
}

/* Build a "firmware.bin"-style payload, write it to the in-memory FatFs,
 * compute its CRC-32, and return the CRC. */
uint32_t createFakeFirmware(const char* name, uint32_t size, uint8_t fillByte = 0xAB) {
    std::vector<uint8_t> bytes(size, fillByte);
    test_ff_create(name, bytes.data(), (UINT)size);
    return ~crc32_calc(0xFFFFFFFF, bytes.data(), size);
}

} // anonymous namespace

// ── Lifecycle ──────────────────────────────────────────────────────────────

TEST(OtaLifecycle, GetInstanceSingleton) {
    auto& a = OtaServiceImpl::getInstance();
    auto& b = OtaServiceImpl::getInstance();
    EXPECT_EQ(&a, &b);
}

TEST(OtaLifecycle, FreshInstanceNotActive) {
    resetEnvironment();
    EXPECT_FALSE(ota().isActive());
    EXPECT_EQ(ota().getProgress(), 0);
}

// ── verifyCrc ──────────────────────────────────────────────────────────────

TEST(OtaVerify, VerifyCrcMatchesWrittenBytes) {
    resetEnvironment();
    uint32_t expectedCrc = createFakeFirmware("firmware.bin", 1000, 0xCD);
    EXPECT_TRUE(OtaServiceTestAccess::verifyCrc(ota(), expectedCrc, 1000));
}

TEST(OtaVerify, VerifyCrcMismatchReturnsFalse) {
    resetEnvironment();
    createFakeFirmware("firmware.bin", 500, 0x55);
    EXPECT_FALSE(OtaServiceTestAccess::verifyCrc(ota(), 0xDEADBEEF, 500));
}

TEST(OtaVerify, VerifyCrcMissingFileReturnsFalse) {
    resetEnvironment();
    EXPECT_FALSE(OtaServiceTestAccess::verifyCrc(ota(), 0, 1000));
}

TEST(OtaVerify, VerifyCrcChunkedRead) {
    /* File larger than the 256-byte read buffer → exercises the loop */
    resetEnvironment();
    uint32_t expectedCrc = createFakeFirmware("firmware.bin", 1024, 0x77);
    EXPECT_TRUE(OtaServiceTestAccess::verifyCrc(ota(), expectedCrc, 1024));
}

// ── writeOtaMeta ───────────────────────────────────────────────────────────

TEST(OtaMeta, WriteOtaMetaProducesValidStruct) {
    resetEnvironment();
    EXPECT_TRUE(OtaServiceTestAccess::writeOtaMeta(ota(), 1000, 0xDEADBEEF, "v1.2.3"));
    EXPECT_TRUE(test_ff_exists("ota_meta.bin"));

    /* Read it back and verify the magic + fields */
    uint8_t buf[64] = {};
    UINT len = 0;
    ASSERT_EQ(test_ff_read("ota_meta.bin", buf, sizeof(buf), &len), FR_OK);
    ASSERT_GE(len, sizeof(ota_meta_t));

    ota_meta_t meta;
    std::memcpy(&meta, buf, sizeof(meta));
    EXPECT_EQ(meta.magic, OTA_META_MAGIC);
    EXPECT_EQ(meta.version, OTA_META_VERSION);
    EXPECT_EQ(meta.fw_size, 1000u);
    EXPECT_EQ(meta.crc32, 0xDEADBEEFu);
    EXPECT_EQ(meta.target_addr, APP_FLASH_BASE);
    EXPECT_STREQ(meta.fw_version, "v1.2.3");

    /* Verify self-CRC: meta_crc = ~crc32(0xFFFFFFFF, &meta, 40) */
    uint32_t expectedMetaCrc = ~crc32_calc(0xFFFFFFFF, buf, OTA_META_CRC_OFFSET);
    EXPECT_EQ(meta.meta_crc, expectedMetaCrc);
}

TEST(OtaMeta, WriteOtaMetaTruncatesLongVersion) {
    resetEnvironment();
    /* Version string longer than the 16-char field → truncated */
    EXPECT_TRUE(OtaServiceTestAccess::writeOtaMeta(
        ota(), 100, 0x12345678, "very-long-version-string-here"));
    uint8_t buf[64] = {};
    UINT len = 0;
    ASSERT_EQ(test_ff_read("ota_meta.bin", buf, sizeof(buf), &len), FR_OK);
    ota_meta_t meta;
    std::memcpy(&meta, buf, sizeof(meta));
    /* fw_version is 16 bytes max, last byte must be NUL */
    EXPECT_EQ(meta.fw_version[15], '\0');
}

// ── setOtaFlag ─────────────────────────────────────────────────────────────

TEST(OtaFlag, SetOtaFlagWritesBkpDr2Dr3) {
    resetEnvironment();
    /* Wipe BKP first */
    BKP->DR2 = 0;
    BKP->DR3 = 0;
    OtaServiceTestAccess::setOtaFlag(ota());
    EXPECT_EQ(BKP->DR2, OTA_FLAG_DR2_VALUE);
    EXPECT_EQ(BKP->DR3, OTA_FLAG_DR3_VALUE);
}

// ── httpGet ────────────────────────────────────────────────────────────────

TEST(OtaHttp, HttpGetCipStartFailureReturnsFalse) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("OK");      // CIPCLOSE (existing)
    esp.pushResponse("ERROR");   // CIPSTART → fail
    EXPECT_FALSE(OtaServiceTestAccess::httpGet(ota(), "host", 443, "/fw.bin"));
}

TEST(OtaHttp, HttpGetCipSendFailureReturnsFalse) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("OK");      // CIPCLOSE
    esp.pushResponse("OK");      // CIPSTART
    esp.pushResponse("ERROR");   // CIPSEND → no >
    EXPECT_FALSE(OtaServiceTestAccess::httpGet(ota(), "host", 443, "/fw.bin"));
}

TEST(OtaHttp, HttpGetSendOkFailureReturnsFalse) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("OK");      // CIPCLOSE
    esp.pushResponse("OK");      // CIPSTART
    esp.pushResponse(">");       // CIPSEND
    esp.pushResponse("");        // sendData
    esp.pushResponse("ERROR");   // waitFor SEND OK → fail
    EXPECT_FALSE(OtaServiceTestAccess::httpGet(ota(), "host", 443, "/fw.bin"));
}

TEST(OtaHttp, HttpGetHappyPath) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("OK");      // CIPCLOSE
    esp.pushResponse("OK");      // CIPSTART
    esp.pushResponse(">");       // CIPSEND
    esp.pushResponse("");        // sendData
    esp.pushResponse("SEND OK");
    EXPECT_TRUE(OtaServiceTestAccess::httpGet(ota(), "host", 443, "/fw.bin"));
}

// ── startUpdate orchestrator ───────────────────────────────────────────────

TEST(OtaStartUpdate, NoEspReturnsFalse) {
    resetEnvironment();
    ota().input.esp = nullptr;
    EXPECT_FALSE(ota().startUpdate("host", 443, "/fw.bin", 1000, 0));
}

TEST(OtaStartUpdate, AlreadyActiveReturnsFalse) {
    resetEnvironment();
    OtaServiceTestAccess::active(ota()) = true;
    EXPECT_FALSE(ota().startUpdate("host", 443, "/fw.bin", 1000, 0));
}

TEST(OtaStartUpdate, HttpGetFailureBailsEarly) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("OK");      // CIPCLOSE
    esp.pushResponse("ERROR");   // CIPSTART → bail

    EXPECT_FALSE(ota().startUpdate("host", 443, "/fw.bin", 1000, 0));
    EXPECT_FALSE(ota().isActive());
}

// ── receiveToFile ──────────────────────────────────────────────────────────

TEST(OtaReceive, ReceiveToFileNoIpdReturnsFalse) {
    /* receiveToFile waits for "+IPD," 4 times then bails. */
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    /* Three rounds of "no +IPD" → noDataCount > 3 → bail */
    for (int i = 0; i < 5; ++i) esp.pushResponse("");
    EXPECT_FALSE(OtaServiceTestAccess::receiveToFile(ota(), 1000));
}

TEST(OtaReceive, ReceiveToFileServerClosedEarly) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    /* CLOSED in response → break out of loop with bytesWritten=0 → return false */
    esp.pushResponse("CLOSED");
    EXPECT_FALSE(OtaServiceTestAccess::receiveToFile(ota(), 1000));
}

TEST(OtaReceive, ReceiveToFileWith200OkAndBody) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    /* First +IPD with HTTP 200 OK headers + body */
    std::string ipd = "+IPD,50:HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nDATA";
    esp.pushResponse(ipd);
    /* Subsequent waitFor returns no +IPD → noDataCount loops then bails */
    for (int i = 0; i < 5; ++i) esp.pushResponse("");
    /* expected size = 4 (just "DATA") so first write completes */
    EXPECT_TRUE(OtaServiceTestAccess::receiveToFile(ota(), 4));
    EXPECT_EQ(OtaServiceTestAccess::progress(ota()), 100);
}

TEST(OtaReceive, ReceiveToFileNonHttpResponseFails) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    std::string bad = "+IPD,12:GARBAGE\r\n\r\n";
    esp.pushResponse(bad);
    EXPECT_FALSE(OtaServiceTestAccess::receiveToFile(ota(), 100));
}

TEST(OtaReceive, ReceiveToFileHttp404Fails) {
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    std::string ipd = "+IPD,30:HTTP/1.1 404 Not Found\r\n\r\n";
    esp.pushResponse(ipd);
    EXPECT_FALSE(OtaServiceTestAccess::receiveToFile(ota(), 100));
}

// ── receiveToFile: more uncov branches ──────────────────────────────────────

TEST(OtaReceive, ReceiveToFileSubsequentChunksAreBodyOnly) {
    /* First +IPD has headers + 4-byte body, second +IPD has the rest (raw
     * body bytes only). Exercises the lines 252-256 branch. */
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("+IPD,50:HTTP/1.1 200 OK\r\nContent-Length: 8\r\n\r\nDATA");
    esp.pushResponse("+IPD,4:MORE");
    for (int i = 0; i < 5; ++i) esp.pushResponse("");
    EXPECT_TRUE(OtaServiceTestAccess::receiveToFile(ota(), 8));
}

TEST(OtaReceive, ReceiveToFileWaitForFoundButBufHasNoIpdPrefix) {
    /* waitFor("+IPD,") matches because the response contains the literal,
     * but our parser looks for "+IPD," at any offset and falls through to
     * "no ipd → clearRx → continue" if it can't lock onto a full prefix.
     * Actually the parser scans the whole buf, so we need to send a buf
     * where waitFor sees "+IPD," but the parser's memcmp loop ends without
     * finding it (e.g. truncated). Easier: stage a "garbage with +IPD"
     * that can't be parsed because no ':' after the digits → lines 199-201. */
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    /* "+IPD,123" — has a number but no ':' terminator → bail to clearRx */
    esp.pushResponse("+IPD,123");
    /* Then drain noDataCount with empty responses */
    for (int i = 0; i < 5; ++i) esp.pushResponse("");
    EXPECT_FALSE(OtaServiceTestAccess::receiveToFile(ota(), 100));
}

TEST(OtaReceive, ReceiveToFileIpdLenZeroBails) {
    /* "+IPD,0:" — len=0 → also takes the clearRx/continue branch */
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("+IPD,0:");
    for (int i = 0; i < 5; ++i) esp.pushResponse("");
    EXPECT_FALSE(OtaServiceTestAccess::receiveToFile(ota(), 100));
}

TEST(OtaReceive, ReceiveToFileHeaderTooLargeBails) {
    /* HTTP response with no \r\n\r\n in the first +IPD chunk → bodyStart is
     * never found → OTA_HDR_TOO_LARGE return false (lines 223-225). */
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("+IPD,30:HTTP/1.1 200 OK no terminat");
    EXPECT_FALSE(OtaServiceTestAccess::receiveToFile(ota(), 100));
}

// ── startUpdate: cover the post-httpGet failure + success branches ──────────

TEST(OtaStartUpdate, ReceiveFailureRollsBackEsp) {
    /* httpGet succeeds, receiveToFile fails (no +IPD ever) → cleanup branch
     * (lines 60-65: AT+CIPCLOSE, setIpdPassthrough false, mActive false). */
    resetEnvironment();
    auto& esp = Esp8266::getInstance();
    /* httpGet sequence */
    esp.pushResponse("OK");        // CIPCLOSE
    esp.pushResponse("OK");        // CIPSTART
    esp.pushResponse(">");         // CIPSEND
    esp.pushResponse("");          // sendData
    esp.pushResponse("SEND OK");
    /* receive: 4 empty waitFors → noDataCount > 3 → bail */
    for (int i = 0; i < 5; ++i) esp.pushResponse("");
    /* Cleanup CIPCLOSE */
    esp.pushResponse("OK");

    EXPECT_FALSE(ota().startUpdate("h", 443, "/f", 1000, 0));
    EXPECT_FALSE(ota().isActive());
}


// ── Signed image gate ──────────────────────────────────────────────────────
//
// Control run: configure with -DOTA_IMPL_SRC=<origin/main OtaServiceImpl.cpp>. The old
// code accepts on CRC alone, so AcceptsSignedNewerImage passes and every Rejects* test
// fails — proof the tests see the hole the fix closes.

namespace {

int testRng(uint8_t* dest, unsigned size) {
    for (unsigned i = 0; i < size; ++i) dest[i] = (uint8_t)(std::rand() & 0xFF);
    return 1;
}

struct TestSigner {
    uint8_t pub[64];
    uint8_t priv[32];
    explicit TestSigner(unsigned seed) {
        std::srand(seed);
        uECC_set_rng(&testRng);
        uECC_make_key(pub, priv, uECC_secp256r1());
    }
    // Same layout as tools/sign_firmware.py.
    std::string sign(const std::string& image, uint32_t version,
                     const char* board = arcana::ota::kBoardId) const {
        uint8_t t[128] = {};
        std::memcpy(t, arcana::ota::kTrailerMagic, 8);
        for (int i = 0; i < 4; ++i) t[8 + i] = (uint8_t)(version >> (8 * i));
        std::memcpy(t + 12, board, std::strlen(board));
        uint32_t n = (uint32_t)image.size();
        for (int i = 0; i < 4; ++i) t[28 + i] = (uint8_t)(n >> (8 * i));
        arcana::crypto::Sha256::hash((const uint8_t*)image.data(), image.size(), t + 32);
        uint8_t h[32];
        arcana::crypto::Sha256::hash(t, 64, h);
        uECC_set_rng(&testRng);
        uECC_sign(priv, h, 32, t + 64, uECC_secp256r1());
        return image + std::string((const char*)t, 128);
    }
};

const TestSigner& trusted() { static TestSigner s(1234); return s; }
const TestSigner& stranger() { static TestSigner s(9876); return s; }

constexpr uint32_t kRunning = arcana::ota::parseVersion(arcana::kFirmwareVersionString);

std::string sampleImage() {
    std::string v(700, '\0');
    for (size_t i = 0; i < v.size(); ++i) v[i] = (char)(i * 31 + 7);
    return v;
}

uint32_t crcOf(const std::string& d) {
    return ~crc32_calc(0xFFFFFFFF, (const uint8_t*)d.data(), (uint32_t)d.size());
}

// Queue an HTTPS GET + a 200 response carrying `body`, split into +IPD frames.
void queueDownload(const std::string& body) {
    auto& esp = Esp8266::getInstance();
    esp.pushResponse("OK");
    esp.pushResponse("OK");
    esp.pushResponse(">");
    esp.pushResponse("");
    esp.pushResponse("SEND OK");
    const std::string hdr = "HTTP/1.1 200 OK\r\nContent-Length: " +
                            std::to_string(body.size()) + "\r\n\r\n";
    size_t off = 0;
    bool first = true;
    while (off < body.size()) {
        size_t n = std::min<size_t>(300, body.size() - off);
        std::string payload = (first ? hdr : std::string()) + body.substr(off, n);
        esp.pushResponse("+IPD," + std::to_string(payload.size()) + ":" + payload);
        off += n;
        first = false;
    }
}

// true = device would set the OTA flag (bootloader flashes the file on next boot).
bool deviceAccepts(const std::string& download, uint32_t expectedCrc,
                   const uint8_t* anchor = trusted().pub) {
    resetEnvironment();
    OtaServiceTestAccess::setTrustAnchor(ota(), anchor);
    BKP->DR2 = 0;
    BKP->DR3 = 0;
    queueDownload(download);
    bool ok = ota().startUpdate("ota.example.com", 443, "/fw.signed.bin",
                                (uint32_t)download.size(), expectedCrc);
    bool flagged = BKP->DR2 == OTA_FLAG_DR2_VALUE && BKP->DR3 == OTA_FLAG_DR3_VALUE;
    EXPECT_EQ(ok, flagged);
    if (!ok) EXPECT_FALSE(ota().isActive());   // success ends in NVIC_SystemReset on target
    return ok && flagged;
}

} // namespace

TEST(OtaSignedImage, AcceptsSignedNewerImage) {
    auto img = trusted().sign(sampleImage(), kRunning + 1);
    EXPECT_TRUE(deviceAccepts(img, crcOf(img)));
}

TEST(OtaSignedImage, AcceptedImageIsStrippedAndMetaMatchesBootloaderView) {
    auto image = sampleImage();
    ASSERT_TRUE(deviceAccepts(trusted().sign(image, kRunning + 1), 0));
    FIL f;
    ASSERT_EQ(f_open(&f, OTA_FW_FILENAME, FA_READ), FR_OK);
    EXPECT_EQ(f_size(&f), image.size());       // trailer removed before the bootloader sees it
    f_close(&f);
    ota_meta_t meta;
    UINT br = 0;
    ASSERT_EQ(f_open(&f, OTA_META_FILENAME, FA_READ), FR_OK);
    f_read(&f, &meta, sizeof(meta), &br);
    f_close(&f);
    EXPECT_EQ(meta.fw_size, image.size());
    EXPECT_EQ(meta.crc32, crcOf(image));
}

TEST(OtaSignedImage, RejectsOneFlippedByte) {
    auto img = trusted().sign(sampleImage(), kRunning + 1);
    for (size_t pos : {size_t(0), size_t(350), img.size() - 129, img.size() - 100,
                       img.size() - 1}) {
        auto bad = img;
        bad[pos] ^= 0x01;
        EXPECT_FALSE(deviceAccepts(bad, crcOf(bad))) << "flipped byte at " << pos;
    }
}

TEST(OtaSignedImage, RejectsUnsignedImage) {
    auto raw = sampleImage();
    EXPECT_FALSE(deviceAccepts(raw, crcOf(raw)));
}

TEST(OtaSignedImage, RejectsOtherKey) {
    auto img = stranger().sign(sampleImage(), kRunning + 1);
    EXPECT_FALSE(deviceAccepts(img, crcOf(img)));
}

TEST(OtaSignedImage, RejectsDowngradeAndSameVersion) {
    auto older = trusted().sign(sampleImage(), kRunning - 1);
    auto same = trusted().sign(sampleImage(), kRunning);
    EXPECT_FALSE(deviceAccepts(older, crcOf(older)));
    EXPECT_FALSE(deviceAccepts(same, crcOf(same)));
}

TEST(OtaSignedImage, CrcZeroStillVerifiesSignature) {
    auto forged = stranger().sign(sampleImage(), kRunning + 1);
    EXPECT_FALSE(deviceAccepts(forged, 0));
    EXPECT_FALSE(deviceAccepts(sampleImage(), 0));
}

TEST(OtaSignedImage, RejectsOtherBoard) {
    auto img = trusted().sign(sampleImage(), kRunning + 1, "esp32");
    EXPECT_FALSE(deviceAccepts(img, crcOf(img)));
}

TEST(OtaSignedImage, ProductionAnchorIsFirmwareKey) {
    // A test-key image never passes on a real device.
    auto img = trusted().sign(sampleImage(), kRunning + 1);
    EXPECT_FALSE(deviceAccepts(img, 0, arcana::crypto::kFirmwarePub));
}

TEST(OtaSignedImage, DefaultAnchorIsFirmwarePubNotCompanyPub) {
    resetEnvironment();
    OtaServiceImpl& s = ota();
    (void)s;
    const char* hex =
        "abda1506a810be9c451abe95feecdaf467fe61d77909aa232a50cf8a397a5d1c"
        "931a613f7c1dba268e64f4407ec0bbca5a079482edce14308a4c81a8392455b2";
    for (int i = 0; i < 64; ++i) {
        unsigned v = 0;
        std::sscanf(hex + 2 * i, "%2x", &v);
        EXPECT_EQ(arcana::crypto::kFirmwarePub[i], (uint8_t)v) << "byte " << i;
    }
    EXPECT_NE(std::memcmp(arcana::crypto::kFirmwarePub, arcana::crypto::kCompanyPub, 64), 0);
    EXPECT_EQ(OtaServiceTestAccess::trustAnchor(OtaServiceImpl::getInstance()),
              arcana::crypto::kFirmwarePub);
}

TEST(OtaSignedImage, ImageSignedWithCompanyKeyIsRejected) {
    // Registration (company) key and firmware key are separate: an image signed by the
    // company test key must not pass the firmware anchor.
    static TestSigner companyTest(4242);
    auto img = companyTest.sign(sampleImage(), kRunning + 1);
    EXPECT_FALSE(deviceAccepts(img, crcOf(img), trusted().pub));
    EXPECT_TRUE(deviceAccepts(img, crcOf(img), companyTest.pub));   // control: image is valid
}

TEST(OtaSignedImage, CheckTrailerEdgeCases) {
    using namespace arcana::ota;
    static_assert(parseVersion("1.2.7") == 1002007);
    EXPECT_NE(kRunning, 0u);
    EXPECT_EQ(parseVersion("1.2"), 0u);
    EXPECT_EQ(parseVersion("1..2"), 0u);
    EXPECT_EQ(parseVersion("1.1000.0"), 0u);
    EXPECT_EQ(parseVersion("v1.2.7"), 0u);
    EXPECT_EQ(parseVersion("1.2.7.1"), 0u);

    auto image = sampleImage();
    auto blob = trusted().sign(image, kRunning + 1);
    const uint8_t* t = (const uint8_t*)blob.data() + image.size();
    uint8_t d[32];
    arcana::crypto::Sha256::hash((const uint8_t*)image.data(), image.size(), d);
    EXPECT_EQ(checkTrailer(t, d, (uint32_t)image.size(), trusted().pub, kBoardId, kRunning, false),
              VerifyResult::Ok);
    EXPECT_EQ(checkTrailer(t, d, 1, trusted().pub, kBoardId, kRunning, false),
              VerifyResult::LengthMismatch);
    EXPECT_EQ(checkTrailer(t, d, (uint32_t)image.size(), trusted().pub, "a-board-name-too-long",
                           kRunning, false), VerifyResult::BoardMismatch);
    EXPECT_EQ(checkTrailer(t, d, (uint32_t)image.size(), nullptr, kBoardId, kRunning, false),
              VerifyResult::BadSignature);
    uint8_t wrong[32] = {};
    EXPECT_EQ(checkTrailer(t, wrong, (uint32_t)image.size(), trusted().pub, kBoardId, kRunning,
                           false), VerifyResult::HashMismatch);
    // Development flag relaxes only the version check.
    auto older = trusted().sign(image, kRunning - 1);
    const uint8_t* to = (const uint8_t*)older.data() + image.size();
    EXPECT_EQ(checkTrailer(to, d, (uint32_t)image.size(), trusted().pub, kBoardId, kRunning, true),
              VerifyResult::Ok);
    EXPECT_EQ(checkTrailer(to, d, (uint32_t)image.size(), stranger().pub, kBoardId, kRunning, true),
              VerifyResult::BadSignature);
}

TEST(OtaSignedImage, RejectsSizeOutsideSignedRange) {
    resetEnvironment();
    EXPECT_FALSE(ota().startUpdate("h", 443, "/f", 128, 0));
    EXPECT_FALSE(ota().startUpdate("h", 443, "/f", 0, 0));
    EXPECT_FALSE(ota().startUpdate("h", 443, "/f", APP_FLASH_SIZE + 129, 0));
}

TEST(OtaSignedImage, TruncatedDownloadRejected) {
    auto img = trusted().sign(sampleImage(), kRunning + 1);
    resetEnvironment();
    OtaServiceTestAccess::setTrustAnchor(ota(), trusted().pub);
    queueDownload(img.substr(0, 400));
    Esp8266::getInstance().pushResponse("CLOSED");
    EXPECT_FALSE(ota().startUpdate("h", 443, "/f", (uint32_t)img.size(), 0));
}

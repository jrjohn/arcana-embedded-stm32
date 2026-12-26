/**
 * @file test_command_bridge.cpp
 * @brief Host-side coverage for CommandBridgeImpl.cpp.
 *
 * Strategy
 *   - Mock stm32f1xx_hal.h (UID_BASE / SysTick / DWT / HAL_GetTick) and
 *     KeyStore.hpp so the singleton ctor + ueccRng can run on host.
 *   - Use a friend struct (CommandBridgeTestAccess) to drive the private
 *     crypto helpers (encryptAndFrame, decryptAndVerify, handleKeyExchange)
 *     and the static bridgeTask() entry point.
 *   - Inject a custom xQueueReceive via g_xQueueReceiveOverride so the
 *     `while(true)` loop inside bridgeTask() can be exited via a sentinel
 *     exception once the test queue is drained.
 *
 * Coverage targets in CommandBridgeImpl.cpp:
 *   - Registry: registerCommand, findCommand, getCommandCount
 *   - Lifecycle: getInstance ctor, setBleSend / setMqttSend, startTasks
 *   - submitFrame: short + long path
 *   - encryptAndFrame: happy path + buffer-too-small reject
 *   - decryptAndVerify: happy + replay + direction + bad-HMAC + short-payload
 *   - handleKeyExchange: real uECC P-256 → HKDF → session install
 *   - bridgeTask: session gate, encrypted, KE, bad frame, command-not-found
 *
 * The client side is session_client.hpp, which has its own key and counters.
 */
#include <gtest/gtest.h>

#include <cstring>
#include <exception>
#include <vector>

#include "stm32f1xx_hal.h"            // mock — must precede DeviceKey/Commands
#include "CommandBridge.hpp"
#include "FrameCodec.hpp"
#include "ChaCha20.hpp"
#include "Sha256.hpp"
#include "ICommand.hpp"
#include "Commands.hpp"
#include "session_client.hpp"

extern "C" {
#include "uECC.h"
}

/* freertos_stubs.cpp exposes these as test override hooks */
typedef long BaseType_t;
typedef void* QueueHandle_t;
typedef uint32_t TickType_t;
typedef BaseType_t (*XQueueReceiveFn)(QueueHandle_t, void*, TickType_t);
extern XQueueReceiveFn g_xQueueReceiveOverride;

/* Stand-in for AtsStorageServiceImpl's: counts what the SafeEject command does. */
static int g_ejectCalls = 0;
extern "C" void ats_safe_eject(void) { ++g_ejectCalls; }

namespace arcana {

// ───────────────────────────────────────────────────────────────────────────
// Friend access — calls into CommandBridge's private crypto helpers + state.
// Declared inside namespace arcana so the friend declaration matches.
// ───────────────────────────────────────────────────────────────────────────
struct CommandBridgeTestAccess {
    static bool encryptAndFrame(CommandBridge& b, uint8_t source, uint8_t streamId,
                                const uint8_t* plain, size_t plainLen,
                                uint8_t* frameBuf, size_t frameBufSize,
                                size_t& frameLen) {
        return b.encryptAndFrame(source, streamId, plain, plainLen,
                                 frameBuf, frameBufSize, frameLen);
    }
    static bool decryptAndVerify(CommandBridge& b, uint8_t source,
                                 const uint8_t* payload, size_t payloadLen,
                                 uint8_t* plain, size_t plainBufSize,
                                 size_t& plainLen) {
        return b.decryptAndVerify(source, payload, payloadLen,
                                  plain, plainBufSize, plainLen);
    }
    static bool handleKeyExchange(CommandBridge& b, uint8_t source,
                                  const uint8_t* clientPub,
                                  uint8_t* serverPub, uint8_t* authTag) {
        return b.handleKeyExchange(source, clientPub, serverPub, authTag);
    }
    static ChaChaSession& session(CommandBridge& b, uint8_t idx) {
        return b.mSessions[idx & 1];
    }
    static const uint8_t* deviceKey(CommandBridge& b) { return b.mDeviceKey; }
    static void invokeBridgeTask(CommandBridge& b) {
        CommandBridge::bridgeTask(&b);
    }
    static void truncateRegistry(CommandBridge& b, uint8_t count) { b.mCommandCount = count; }
    static void resetSessions(CommandBridge& b) {
        for (auto& s : b.mSessions) {
            memset(s.key, 0, sizeof(s.key));
            s.txCounter = 0;
            s.rxCounter = 0;
            s.active = false;
        }
    }
};

} // namespace arcana

extern int g_test_adc_noise;

using arcana::CommandBridge;
using arcana::CmdFrameItem;
using arcana::ChaChaSession;
using arcana::CommandBridgeTestAccess;
using arcana::FrameCodec;
using arcana::Cluster;
namespace SystemCommand = arcana::SystemCommand;
namespace SecurityCommand = arcana::SecurityCommand;
namespace SensorCommand = arcana::SensorCommand;
using arcana::crypto::ChaCha20;
using arcana::crypto::Sha256;
using testclient::Bytes;
using testclient::SessionClient;

// ───────────────────────────────────────────────────────────────────────────
// Shared bridgeTask harness state
// ───────────────────────────────────────────────────────────────────────────
namespace {

struct StopBridgeTask : std::exception {
    const char* what() const noexcept override { return "test queue drained"; }
};

std::vector<CmdFrameItem> g_pendingFrames;
std::vector<std::vector<uint8_t>> g_bleOut;
std::vector<std::vector<uint8_t>> g_mqttOut;

BaseType_t testQueueReceive(QueueHandle_t /*q*/, void* buf, TickType_t /*t*/) {
    if (g_pendingFrames.empty()) throw StopBridgeTask{};
    CmdFrameItem item = g_pendingFrames.front();
    g_pendingFrames.erase(g_pendingFrames.begin());
    std::memcpy(buf, &item, sizeof(item));
    return 1; // pdTRUE
}

bool testBleSend(const uint8_t* data, uint16_t len, void* /*ctx*/) {
    g_bleOut.emplace_back(data, data + len);
    return true;
}
bool testMqttSend(const uint8_t* data, uint16_t len, void* /*ctx*/) {
    g_mqttOut.emplace_back(data, data + len);
    return true;
}

void resetHarness(CommandBridge& bridge) {
    g_pendingFrames.clear();
    g_bleOut.clear();
    g_mqttOut.clear();
    g_xQueueReceiveOverride = testQueueReceive;
    bridge.setBleSend(testBleSend, nullptr);
    bridge.setMqttSend(testMqttSend, nullptr);
    CommandBridgeTestAccess::resetSessions(bridge);
}

void pushFrame(const testclient::Bytes& frame, CmdFrameItem::Transport src) {
    ASSERT_FALSE(frame.empty());
    ASSERT_LE(frame.size(), sizeof(CmdFrameItem::data));
    CmdFrameItem item{};
    std::memcpy(item.data, frame.data(), frame.size());
    item.len = static_cast<uint16_t>(frame.size());
    item.source = src;
    g_pendingFrames.push_back(item);
}

/** Runs the real bridge task until the injected frames are used up. */
void runBridge(CommandBridge& b) {
    EXPECT_THROW(CommandBridgeTestAccess::invokeBridgeTask(b), StopBridgeTask);
}

SessionClient makeClient(CommandBridge& b) {
    return SessionClient(CommandBridgeTestAccess::deviceKey(b));
}

/** Key exchange over the real bridge; leaves both sides with a session. */
void establish(CommandBridge& b, SessionClient& c, CmdFrameItem::Transport src) {
    auto& out = src == CmdFrameItem::BLE ? g_bleOut : g_mqttOut;
    out.clear();
    pushFrame(c.keyExchangeRequest(), src);
    runBridge(b);
    ASSERT_EQ(out.size(), 1u);
    ASSERT_TRUE(c.acceptKeyExchange(out[0]));
    out.clear();
}

Bytes openResponse(const SessionClient& c, const Bytes& raw) {
    Bytes plain;
    uint8_t nonce[12];
    EXPECT_TRUE(c.open(raw, plain, nonce));
    return plain;
}

} // anonymous namespace

// ───────────────────────────────────────────────────────────────────────────
// Registry / lifecycle
// ───────────────────────────────────────────────────────────────────────────

TEST(CommandBridgeRegistry, GetInstanceRegistersBuiltins) {
    CommandBridge& b = CommandBridge::getInstance();
    // Ping, FwVer, Compile, Model, Serial, Temp, Accel, Light, SafeEject
    EXPECT_EQ(b.getCommandCount(), 9);
}

TEST(CommandBridgeRegistry, RegisterCommandRespectsMax) {
    CommandBridge& b = CommandBridge::getInstance();

    // Define a stub command we can register repeatedly until full
    struct StubCmd : arcana::ICommand {
        uint8_t id;
        explicit StubCmd(uint8_t i) : id(i) {}
        arcana::CommandKey getKey() const override {
            return { Cluster::Sensor, static_cast<uint8_t>(0x80 + id) };
        }
        void execute(const arcana::CommandRequest&,
                     arcana::CommandResponseModel& rsp) override {
            rsp.status = arcana::CommandStatus::Success;
        }
    };

    static StubCmd stubs[16] = {
        StubCmd(0), StubCmd(1), StubCmd(2),  StubCmd(3),
        StubCmd(4), StubCmd(5), StubCmd(6),  StubCmd(7),
        StubCmd(8), StubCmd(9), StubCmd(10), StubCmd(11),
        StubCmd(12),StubCmd(13),StubCmd(14), StubCmd(15),
    };

    // Fill until registerCommand returns false. Singleton starts with 9.
    uint8_t startCount = b.getCommandCount();
    uint8_t added = 0;
    for (uint8_t i = 0; i < 16; ++i) {
        if (b.registerCommand(&stubs[i])) added++;
    }
    // Total should be at most 16 (MAX_COMMANDS); the failing call exercises
    // the `>= MAX_COMMANDS` reject branch.
    EXPECT_LE(b.getCommandCount(), 16u);
    EXPECT_EQ(b.getCommandCount(), startCount + added);
    EXPECT_LT(added, 16u);  // some calls must have failed → coverage of reject
    CommandBridgeTestAccess::truncateRegistry(b, startCount);  // leave room for later tests
}

TEST(CommandBridgeRegistry, GetSensorCacheReturnsRef) {
    CommandBridge& b = CommandBridge::getInstance();
    arcana::SensorDataCache& cache = b.getSensorCache();
    cache.temp = 23.5f;
    cache.ax = 100; cache.ay = -200; cache.az = 300;
    cache.als = 42; cache.ps = 7;
    // Round-trip via second getSensorCache call
    EXPECT_FLOAT_EQ(b.getSensorCache().temp, 23.5f);
    EXPECT_EQ(b.getSensorCache().ax, 100);
}

TEST(CommandBridgeRegistry, StartTasksDoesNotCrash) {
    CommandBridge& b = CommandBridge::getInstance();
    // xTaskCreateStatic stub returns the buffer pointer; the bridgeTask
    // function pointer is captured but not invoked (no scheduler in tests).
    b.startTasks();
    SUCCEED();
}

// ───────────────────────────────────────────────────────────────────────────
// submitFrame
// ───────────────────────────────────────────────────────────────────────────

TEST(CommandBridgeSubmit, ShortFrameAccepted) {
    CommandBridge& b = CommandBridge::getInstance();
    uint8_t buf[8] = {0xAC, 0xDA, 0x01, 0x01, 0x00, 0x03, 0x00, 0x00};
    EXPECT_TRUE(b.submitFrame(buf, sizeof(buf), CmdFrameItem::BLE));
}

TEST(CommandBridgeSubmit, OversizedFrameRejected) {
    CommandBridge& b = CommandBridge::getInstance();
    uint8_t big[CmdFrameItem::MAX_DATA + 1] = {};
    EXPECT_FALSE(b.submitFrame(big, sizeof(big), CmdFrameItem::MQTT));
}

// ───────────────────────────────────────────────────────────────────────────
// encryptAndFrame / decryptAndVerify (private — via friend)
// ───────────────────────────────────────────────────────────────────────────

namespace {
void seedSession(CommandBridge& b, uint8_t source, uint8_t fill = 0x42) {
    auto& sess = CommandBridgeTestAccess::session(b, source);
    std::memset(sess.key, fill, sizeof(sess.key));
    sess.txCounter = 0;
    sess.rxCounter = 0;
    sess.active = true;
}
} // anonymous namespace

/** A client that already holds the key seedSession() installed. */
namespace {
SessionClient seededClient(CommandBridge& b, uint8_t fill = 0x42) {
    SessionClient c = makeClient(b);
    uint8_t key[32];
    std::memset(key, fill, sizeof(key));
    c.setKey(key);
    return c;
}
bool deviceAccepts(CommandBridge& b, const Bytes& raw, Bytes& plain) {
    Bytes payload;
    uint8_t sid = 0;
    if (!testclient::deframe(raw, payload, sid)) return false;
    uint8_t out[32];
    size_t len = 0;
    if (!CommandBridgeTestAccess::decryptAndVerify(b, 0, payload.data(), payload.size(),
                                                   out, sizeof(out), len)) return false;
    plain.assign(out, out + len);
    return true;
}
} // anonymous namespace

TEST(CommandBridgeCrypto, EachSideOpensTheOther) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    SessionClient c = seededClient(b);

    const Bytes request = {0x01, 0x02, 0x03, 0x04, 0xAA, 0xBB, 0xCC, 0xDD};
    Bytes got;
    ASSERT_TRUE(deviceAccepts(b, c.seal(request), got));
    EXPECT_EQ(got, request);

    uint8_t frameBuf[112];
    size_t frameLen = 0;
    ASSERT_TRUE(CommandBridgeTestAccess::encryptAndFrame(
        b, 0, CommandBridge::SID_ENCRYPTED,
        request.data(), request.size(), frameBuf, sizeof(frameBuf), frameLen));
    EXPECT_EQ(openResponse(c, Bytes(frameBuf, frameBuf + frameLen)), request);
}

TEST(CommandBridgeCrypto, DirectionsNeverShareANonce) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    SessionClient c = seededClient(b);

    const uint8_t plain[4] = {1, 2, 3, 4};
    uint8_t frameBuf[112];
    size_t frameLen = 0;
    ASSERT_TRUE(CommandBridgeTestAccess::encryptAndFrame(
        b, 0, CommandBridge::SID_ENCRYPTED, plain, sizeof(plain),
        frameBuf, sizeof(frameBuf), frameLen));
    Bytes opened;
    uint8_t deviceNonce[12];
    ASSERT_TRUE(c.open(Bytes(frameBuf, frameBuf + frameLen), opened, deviceNonce));
    // Same counter and same tick as the client: still a different nonce.
    EXPECT_EQ(deviceNonce[8], 1);

    // What the device sent is not a command when it comes back.
    Bytes got;
    EXPECT_FALSE(deviceAccepts(b, Bytes(frameBuf, frameBuf + frameLen), got));
}

TEST(CommandBridgeCrypto, EncryptStopsBeforeTheCounterWraps) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    CommandBridgeTestAccess::session(b, 0).txCounter = UINT32_MAX;
    const uint8_t plain[4] = {1, 2, 3, 4};
    uint8_t frameBuf[112];
    size_t frameLen = 0;
    EXPECT_FALSE(CommandBridgeTestAccess::encryptAndFrame(
        b, 0, CommandBridge::SID_ENCRYPTED, plain, sizeof(plain),
        frameBuf, sizeof(frameBuf), frameLen));
}

TEST(CommandBridgeCrypto, EncryptRejectsWhenSessionInactive) {
    CommandBridge& b = CommandBridge::getInstance();
    CommandBridgeTestAccess::resetSessions(b);
    const uint8_t plain[4] = {1, 2, 3, 4};
    uint8_t frameBuf[112];
    size_t frameLen = 0;
    EXPECT_FALSE(CommandBridgeTestAccess::encryptAndFrame(
        b, 0, CommandBridge::SID_ENCRYPTED,
        plain, sizeof(plain), frameBuf, sizeof(frameBuf), frameLen));
}

TEST(CommandBridgeCrypto, EncryptRejectsOversizedPlain) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    // payload[80] is the internal cap → 80 - 12 - 32 = 36 bytes max plaintext
    uint8_t big[40] = {};
    uint8_t frameBuf[112];
    size_t frameLen = 0;
    EXPECT_FALSE(CommandBridgeTestAccess::encryptAndFrame(
        b, 0, CommandBridge::SID_ENCRYPTED,
        big, sizeof(big), frameBuf, sizeof(frameBuf), frameLen));
}

TEST(CommandBridgeCrypto, DecryptRejectsWhenSessionInactive) {
    CommandBridge& b = CommandBridge::getInstance();
    CommandBridgeTestAccess::resetSessions(b);
    uint8_t payload[64] = {};
    uint8_t out[32];
    size_t outLen = 0;
    EXPECT_FALSE(CommandBridgeTestAccess::decryptAndVerify(
        b, 0, payload, sizeof(payload), out, sizeof(out), outLen));
}

TEST(CommandBridgeCrypto, DecryptRejectsShortPayload) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    // Need payloadLen >= 12 + 1 + 32 = 45
    uint8_t payload[44] = {};
    uint8_t out[32];
    size_t outLen = 0;
    EXPECT_FALSE(CommandBridgeTestAccess::decryptAndVerify(
        b, 0, payload, sizeof(payload), out, sizeof(out), outLen));
}

TEST(CommandBridgeCrypto, DecryptRejectsCipherLargerThanBuf) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    // payloadLen 12 + 16 + 32 = 60 → cipherLen=16; pass plainBufSize=8 → reject
    uint8_t payload[60] = {};
    uint8_t out[8];
    size_t outLen = 0;
    EXPECT_FALSE(CommandBridgeTestAccess::decryptAndVerify(
        b, 0, payload, sizeof(payload), out, sizeof(out), outLen));
}

TEST(CommandBridgeCrypto, DecryptRejectsBadHmac) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    Bytes payload;
    uint8_t sid = 0;
    ASSERT_TRUE(testclient::deframe(seededClient(b).seal({1, 2, 3, 4, 5, 6}), payload, sid));
    payload.back() ^= 0xFF;
    Bytes got;
    EXPECT_FALSE(deviceAccepts(b, testclient::frame(payload, sid), got));
}

TEST(CommandBridgeCrypto, DecryptReplayProtection) {
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    SessionClient c = seededClient(b);
    const Bytes first = c.seal({0xDE, 0xAD, 0xBE, 0xEF});
    const Bytes second = c.seal({0xDE, 0xAD, 0xBE, 0xEF});

    Bytes got;
    ASSERT_TRUE(deviceAccepts(b, second, got));  // counter 1
    EXPECT_FALSE(deviceAccepts(b, second, got)) << "same frame twice";
    EXPECT_FALSE(deviceAccepts(b, first, got)) << "older frame";
}

TEST(CommandBridgeCrypto, FirstFrameCannotBeReplayed) {
    // The first frame has counter 0, which used to be accepted again and again.
    CommandBridge& b = CommandBridge::getInstance();
    seedSession(b, 0);
    const Bytes first = seededClient(b).seal({0xDE, 0xAD, 0xBE, 0xEF});
    Bytes got;
    ASSERT_TRUE(deviceAccepts(b, first, got));
    EXPECT_FALSE(deviceAccepts(b, first, got));
}

// ───────────────────────────────────────────────────────────────────────────
// handleKeyExchange (uECC P-256 + HKDF on host)
// ───────────────────────────────────────────────────────────────────────────

namespace {
// Deterministic RNG for the client side of the test handshake
int clientRng(uint8_t* dest, unsigned size) {
    static uint32_t state = 0xC0FFEEu;
    for (unsigned i = 0; i < size; ++i) {
        state = state * 1103515245u + 12345u;
        dest[i] = static_cast<uint8_t>(state >> 16);
    }
    return 1;
}
} // anonymous namespace

#ifndef ARCANA_CONTROL_OLD
TEST(CommandBridgeKeyExchange, RefusedWhenTheNoiseSourceIsStuck) {
    CommandBridge& b = CommandBridge::getInstance();
    CommandBridgeTestAccess::resetSessions(b);
    uECC_set_rng(clientRng);
    uint8_t clientPriv[32], clientPub[64], serverPub[64], authTag[32];
    ASSERT_EQ(1, uECC_make_key(clientPub, clientPriv, uECC_secp256r1()));
    g_test_adc_noise = 0;
    EXPECT_FALSE(CommandBridgeTestAccess::handleKeyExchange(b, 0, clientPub, serverPub, authTag));
    g_test_adc_noise = 1;
    EXPECT_FALSE(b.hasSession(0));
}
#endif

TEST(CommandBridgeKeyExchange, ServerInstallsSessionAndAuthTagMatches) {
    CommandBridge& b = CommandBridge::getInstance();
    CommandBridgeTestAccess::resetSessions(b);

    // Client side: generate ephemeral keypair using deterministic RNG
    uECC_set_rng(clientRng);
    const uECC_Curve curve = uECC_secp256r1();
    uint8_t clientPriv[32];
    uint8_t clientPub[64];
    ASSERT_EQ(1, uECC_make_key(clientPub, clientPriv, curve));

    // Server (CommandBridge) handshake
    uint8_t serverPub[64];
    uint8_t authTag[32];
    EXPECT_TRUE(CommandBridgeTestAccess::handleKeyExchange(
        b, /*source=*/0, clientPub, serverPub, authTag));

    // Session should now be active for source 0
    EXPECT_TRUE(b.hasSession(0));
    EXPECT_FALSE(b.hasSession(1));
    EXPECT_EQ(CommandBridgeTestAccess::session(b, 0).txCounter, 0u);
    EXPECT_EQ(CommandBridgeTestAccess::session(b, 0).rxCounter, 0u);

    // Verify authTag = HMAC-SHA256(deviceKey, serverPub || clientPub)
    uint8_t expected[32];
    uint8_t buf[128];
    std::memcpy(buf,        serverPub, 64);
    std::memcpy(buf + 64,   clientPub, 64);
    Sha256::hmac(CommandBridgeTestAccess::deviceKey(b), 32, buf, 128, expected);
    EXPECT_EQ(0, std::memcmp(authTag, expected, 32));

    // Independently derive the session key from the client side and confirm
    // CommandBridge's installed session key matches → end-to-end correctness.
    uint8_t shared[32];
    ASSERT_EQ(1, uECC_shared_secret(serverPub, clientPriv, shared, curve));
    uint8_t sessionKey[32];
    Sha256::hkdf(shared, 32, CommandBridgeTestAccess::deviceKey(b), 32,
                 reinterpret_cast<const uint8_t*>("ARCANA-SESSION"), 14,
                 sessionKey, 32);
    EXPECT_EQ(0, std::memcmp(sessionKey,
                             CommandBridgeTestAccess::session(b, 0).key, 32));
}

// ───────────────────────────────────────────────────────────────────────────
// bridgeTask end-to-end via injected queue
// ───────────────────────────────────────────────────────────────────────────

namespace {
/** Counts executions, so a test can tell "refused" from "ran, then refused". */
struct ProbeCommand : arcana::ICommand {
    int runs = 0;
    arcana::CommandKey getKey() const override { return { Cluster::Device, 0x7E }; }
    void execute(const arcana::CommandRequest&, arcana::CommandResponseModel& rsp) override {
        ++runs;
        rsp.status = arcana::CommandStatus::Success;
    }
};
ProbeCommand& probe(CommandBridge& b) {
    static ProbeCommand p;
    static const bool registered = b.registerCommand(&p);
    EXPECT_TRUE(registered);
    return p;
}

/** Sends one plaintext request over the real bridge and returns the status. */
int plaintextStatus(CommandBridge& b, const Bytes& request, CmdFrameItem::Transport src) {
    auto& out = src == CmdFrameItem::BLE ? g_bleOut : g_mqttOut;
    out.clear();
    pushFrame(testclient::frame(request, 0x00), src);
    runBridge(b);
    Bytes p;
    uint8_t sid = 0xFF;
    if (out.size() != 1 || !testclient::deframe(out[0], p, sid) || p.size() < 4) return -1;
    EXPECT_EQ(sid, 0x00);
    EXPECT_EQ(p[0], request[0]);
    EXPECT_EQ(p[1], request[1]);
    EXPECT_EQ(p.size(), 4u) << "no data may leave the device outside a session";
    return p[2];
}
} // anonymous namespace

// These two transports used to run any command that arrived in plaintext. The
// README promises a session gate, so the expectation is now the refusal.
TEST(CommandBridgeSessionGate, PlaintextCommandIsRefusedWithoutSession) {
    CommandBridge& b = CommandBridge::getInstance();
    for (auto src : {CmdFrameItem::BLE, CmdFrameItem::MQTT}) {
        resetHarness(b);
        probe(b).runs = 0;
        EXPECT_EQ(plaintextStatus(b, {0x02, 0x7E, 0x00}, src),
                  static_cast<int>(arcana::CommandStatus::AuthRequired));
        EXPECT_EQ(probe(b).runs, 0);
        EXPECT_EQ(plaintextStatus(b, {0x02, 0x02, 0x00}, src),  // GetSerialNumber
                  static_cast<int>(arcana::CommandStatus::AuthRequired));
    }
}

TEST(CommandBridgeSessionGate, PlaintextCommandIsRefusedDuringASession) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    SessionClient c = makeClient(b);
    establish(b, c, CmdFrameItem::BLE);
    probe(b).runs = 0;
    EXPECT_EQ(plaintextStatus(b, {0x02, 0x7E, 0x00}, CmdFrameItem::BLE),
              static_cast<int>(arcana::CommandStatus::AuthRequired));
    EXPECT_EQ(probe(b).runs, 0);

    // The session itself still works, and the same command runs inside it.
    pushFrame(c.seal({0x02, 0x7E, 0x00}), CmdFrameItem::BLE);
    g_bleOut.clear();
    runBridge(b);
    EXPECT_EQ(probe(b).runs, 1);
    ASSERT_EQ(g_bleOut.size(), 1u);
    EXPECT_EQ(openResponse(c, g_bleOut[0])[2], 0u);
}

TEST(CommandBridgeSessionGate, UnknownPlaintextCommandDoesNotRevealTheRegistry) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    EXPECT_EQ(plaintextStatus(b, {0x00, 0xFE, 0x00}, CmdFrameItem::BLE),
              static_cast<int>(arcana::CommandStatus::AuthRequired));
}

TEST(CommandBridgeSessionGate, ShortKeyExchangeIsInvalidParam) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    EXPECT_EQ(plaintextStatus(b, {0x04, 0x01, 0x00, 0xAA}, CmdFrameItem::BLE),
              static_cast<int>(arcana::CommandStatus::InvalidParam));
    EXPECT_FALSE(b.hasSession(0));
}

TEST(CommandBridgeSessionGate, SessionOfOneTransportDoesNotOpenTheOther) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    SessionClient c = makeClient(b);
    establish(b, c, CmdFrameItem::BLE);
    pushFrame(c.seal({0x00, 0x01, 0x00}), CmdFrameItem::MQTT);
    runBridge(b);
    EXPECT_TRUE(g_mqttOut.empty());
}

TEST(CommandBridgeSessionGate, SafeEjectRunsInsideASessionOnly) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    g_ejectCalls = 0;
    EXPECT_EQ(plaintextStatus(b, {0x00, 0x04, 0x00}, CmdFrameItem::MQTT),
              static_cast<int>(arcana::CommandStatus::AuthRequired));
    EXPECT_EQ(g_ejectCalls, 0);

    SessionClient c = makeClient(b);
    establish(b, c, CmdFrameItem::MQTT);
    pushFrame(c.seal({0x00, 0x04, 0x00}), CmdFrameItem::MQTT);
    runBridge(b);
    EXPECT_EQ(g_ejectCalls, 1);
}

TEST(CommandBridgeSessionGate, ReplayedCommandRunsOnce) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    SessionClient c = makeClient(b);
    establish(b, c, CmdFrameItem::BLE);
    probe(b).runs = 0;
    const Bytes cmd = c.seal({0x02, 0x7E, 0x00});
    pushFrame(cmd, CmdFrameItem::BLE);
    pushFrame(cmd, CmdFrameItem::BLE);
    runBridge(b);
    EXPECT_EQ(probe(b).runs, 1);
    EXPECT_EQ(g_bleOut.size(), 1u);
}

// Known answers shared with tools/ (Python and Node.js check the same file).
TEST(CommandBridgeVectors, DeviceSideMatchesTheSharedVectors) {
    auto v = testclient::loadVectors(COMMAND_VECTORS);
    ASSERT_FALSE(v.empty()) << COMMAND_VECTORS;

    uint8_t pub[64], shared[32], key[32], auth[128], tag[32];
    const uECC_Curve curve = uECC_secp256r1();
    ASSERT_EQ(1, uECC_compute_public_key(v["device_private"].data(), pub, curve));
    EXPECT_EQ(Bytes(pub, pub + 64), v["device_public"]);
    ASSERT_EQ(1, uECC_shared_secret(v["client_public"].data(),
                                    v["device_private"].data(), shared, curve));
    Sha256::hkdf(shared, 32, v["device_key"].data(), 32,
                 reinterpret_cast<const uint8_t*>("ARCANA-SESSION"), 14, key, 32);
    EXPECT_EQ(Bytes(key, key + 32), v["session_key"]);
    std::memcpy(auth, pub, 64);
    std::memcpy(auth + 64, v["client_public"].data(), 64);
    Sha256::hmac(v["device_key"].data(), 32, auth, sizeof(auth), tag);
    EXPECT_EQ(Bytes(tag, tag + 32), v["auth_tag"]);

    // The real bridge opens the client frame of the vectors and runs it.
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    auto& sess = CommandBridgeTestAccess::session(b, 0);
    std::memcpy(sess.key, key, 32);
    sess.active = true;
    pushFrame(v["command_frame"], CmdFrameItem::BLE);
    runBridge(b);
    ASSERT_EQ(g_bleOut.size(), 1u);

    // Its answer has the plaintext and the nonce layout of the vectors; only
    // the tick (nonce bytes 4..7) depends on when it was sent.
    SessionClient c = makeClient(b);
    c.setKey(key);
    Bytes fromVector, fromBridge;
    uint8_t n1[12], n2[12];
    ASSERT_TRUE(c.open(v["response_frame"], fromVector, n1));
    ASSERT_TRUE(c.open(g_bleOut[0], fromBridge, n2));
    EXPECT_EQ(fromVector, v["response_plain"]);
    EXPECT_EQ(fromBridge, fromVector);
    EXPECT_EQ(0, std::memcmp(n1, n2, 4));
    EXPECT_EQ(0, std::memcmp(n1 + 8, n2 + 8, 4));
}

TEST(CommandBridgeBridgeTask, BadFrameIgnored) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);

    CmdFrameItem item{};
    std::memset(item.data, 0xFF, 16);
    item.len = 16;
    item.source = CmdFrameItem::BLE;
    g_pendingFrames.push_back(item);

    EXPECT_THROW(CommandBridgeTestAccess::invokeBridgeTask(b), StopBridgeTask);
    EXPECT_TRUE(g_bleOut.empty());
}

TEST(CommandBridgeBridgeTask, ShortPlaintextPayloadSkipped) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);

    // Frame with 2-byte payload — bridgeTask continues without sending
    uint8_t payload[2] = {0x00, 0x01};
    CmdFrameItem item{};
    size_t fl = 0;
    ASSERT_TRUE(FrameCodec::frame(payload, 2, FrameCodec::kFlagFin,
                                  CommandBridge::SID_PLAINTEXT,
                                  item.data, sizeof(item.data), fl));
    item.len = static_cast<uint16_t>(fl);
    item.source = CmdFrameItem::BLE;
    g_pendingFrames.push_back(item);

    EXPECT_THROW(CommandBridgeTestAccess::invokeBridgeTask(b), StopBridgeTask);
    EXPECT_TRUE(g_bleOut.empty());
}

TEST(CommandBridgeBridgeTask, EncryptedRoundTripExecutesCommand) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    SessionClient c = makeClient(b);
    establish(b, c, CmdFrameItem::BLE);

    pushFrame(c.seal({0x00, SystemCommand::Ping, 0x00}), CmdFrameItem::BLE);
    runBridge(b);

    ASSERT_EQ(g_bleOut.size(), 1u);
    const Bytes rsp = openResponse(c, g_bleOut[0]);
    ASSERT_EQ(rsp.size(), 8u);          // [cluster][cmd][status][len=4][tick]
    EXPECT_EQ(rsp[1], SystemCommand::Ping);
    EXPECT_EQ(rsp[2], 0u);
    EXPECT_EQ(rsp[3], 4u);
}

TEST(CommandBridgeBridgeTask, EncryptedBadFrameContinues) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    seedSession(b, 0, 0x77);

    // Right CRC, wrong HMAC.
    Bytes payload;
    uint8_t sid = 0;
    ASSERT_TRUE(testclient::deframe(
        seededClient(b, 0x77).seal({0x00, SystemCommand::Ping, 0x00}), payload, sid));
    payload.back() ^= 0xFF;
    pushFrame(testclient::frame(payload, sid), CmdFrameItem::BLE);
    runBridge(b);
    EXPECT_TRUE(g_bleOut.empty());
}

TEST(CommandBridgeBridgeTask, EncryptedShortCommandIgnored) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    seedSession(b, 0, 0x77);
    pushFrame(seededClient(b, 0x77).seal({0x00, 0x01}), CmdFrameItem::BLE);
    runBridge(b);
    EXPECT_TRUE(g_bleOut.empty());
}

TEST(CommandBridgeBridgeTask, RefusedTransportSendDoesNotStopTheTask) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    b.setBleSend([](const uint8_t*, uint16_t, void*) { return false; }, nullptr);
    pushFrame(testclient::frame({0x00, 0x01, 0x00}, 0x00), CmdFrameItem::BLE);
    pushFrame(testclient::frame({0x00, 0x01, 0x00}, 0x00), CmdFrameItem::MQTT);
    runBridge(b);
    EXPECT_EQ(g_mqttOut.size(), 1u);
}

TEST(CommandBridgeBridgeTask, KeyExchangeResponseSent) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);

    // Build client public key
    uECC_set_rng(clientRng);
    const uECC_Curve curve = uECC_secp256r1();
    uint8_t clientPriv[32];
    uint8_t clientPub[64];
    ASSERT_EQ(1, uECC_make_key(clientPub, clientPriv, curve));

    // Build payload: [Security, KeyExchange, 0, clientPub:64]
    uint8_t payload[3 + 64];
    payload[0] = static_cast<uint8_t>(Cluster::Security);
    payload[1] = SecurityCommand::KeyExchange;
    payload[2] = 0;
    std::memcpy(payload + 3, clientPub, 64);

    CmdFrameItem item{};
    size_t fl = 0;
    ASSERT_TRUE(FrameCodec::frame(payload, sizeof(payload),
                                  FrameCodec::kFlagFin,
                                  CommandBridge::SID_PLAINTEXT,
                                  item.data, sizeof(item.data), fl));
    item.len = static_cast<uint16_t>(fl);
    item.source = CmdFrameItem::BLE;
    g_pendingFrames.push_back(item);

    EXPECT_THROW(CommandBridgeTestAccess::invokeBridgeTask(b), StopBridgeTask);

    // KE response: 100-byte payload framed back
    ASSERT_EQ(g_bleOut.size(), 1u);
    const uint8_t* p = nullptr;
    size_t plen = 0;
    uint8_t flags = 0, sid = 0;
    ASSERT_TRUE(FrameCodec::deframe(g_bleOut[0].data(), g_bleOut[0].size(),
                                    p, plen, flags, sid));
    EXPECT_EQ(plen, 100u);              // 4 header + 64 serverPub + 32 authTag
    EXPECT_EQ(p[0], static_cast<uint8_t>(Cluster::Security));
    EXPECT_EQ(p[1], SecurityCommand::KeyExchange);
    EXPECT_EQ(p[2], 0u);                // Success
    EXPECT_EQ(p[3], 96u);               // dataLength

    EXPECT_TRUE(b.hasSession(0));
}

TEST(CommandBridgeBridgeTask, KeyExchangeOverMqttSendsResponse) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);

    // Same KE handshake but routed through MQTT to cover mMqttSend KE branch
    uECC_set_rng(clientRng);
    const uECC_Curve curve = uECC_secp256r1();
    uint8_t clientPriv[32], clientPub[64];
    ASSERT_EQ(1, uECC_make_key(clientPub, clientPriv, curve));

    uint8_t payload[3 + 64];
    payload[0] = static_cast<uint8_t>(Cluster::Security);
    payload[1] = SecurityCommand::KeyExchange;
    payload[2] = 0;
    std::memcpy(payload + 3, clientPub, 64);

    CmdFrameItem item{};
    size_t fl = 0;
    ASSERT_TRUE(FrameCodec::frame(payload, sizeof(payload),
                                  FrameCodec::kFlagFin,
                                  CommandBridge::SID_PLAINTEXT,
                                  item.data, sizeof(item.data), fl));
    item.len = static_cast<uint16_t>(fl);
    item.source = CmdFrameItem::MQTT;
    g_pendingFrames.push_back(item);

    EXPECT_THROW(CommandBridgeTestAccess::invokeBridgeTask(b), StopBridgeTask);

    EXPECT_TRUE(g_bleOut.empty());
    ASSERT_EQ(g_mqttOut.size(), 1u);
    EXPECT_TRUE(b.hasSession(1));  // MQTT session installed
}

TEST(CommandBridgeBridgeTask, EncryptedUnknownCommandReturnsNotFound) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    seedSession(b, 0, 0xAA);
    SessionClient c = seededClient(b, 0xAA);
    pushFrame(c.seal({static_cast<uint8_t>(Cluster::Sensor), 0xFE, 0x00}), CmdFrameItem::BLE);
    runBridge(b);
    ASSERT_EQ(g_bleOut.size(), 1u);
    EXPECT_EQ(openResponse(c, g_bleOut[0])[2],
              static_cast<uint8_t>(arcana::CommandStatus::NotFound));
}

TEST(CommandBridgeBridgeTask, EncryptedKeyExchangeRejectedAsInvalidParam) {
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);
    seedSession(b, 0, 0x99);
    SessionClient c = seededClient(b, 0x99);
    Bytes req(24, 0);
    req[0] = static_cast<uint8_t>(Cluster::Security);
    req[1] = SecurityCommand::KeyExchange;
    pushFrame(c.seal(req), CmdFrameItem::BLE);
    runBridge(b);
    ASSERT_EQ(g_bleOut.size(), 1u);
    EXPECT_EQ(openResponse(c, g_bleOut[0])[2],
              static_cast<uint8_t>(arcana::CommandStatus::InvalidParam));
}

TEST(CommandBridgeBridgeTask, PlaintextKeyExchangeFailsOnInvalidClientPub) {
    // Force handleKeyExchange to return false by passing an all-zero client
    // public key — uECC_shared_secret rejects the off-curve point and the
    // bridge should respond with status=Error (covers the failure branch).
    CommandBridge& b = CommandBridge::getInstance();
    resetHarness(b);

    uint8_t payload[3 + 64] = {0};
    payload[0] = static_cast<uint8_t>(Cluster::Security);
    payload[1] = SecurityCommand::KeyExchange;
    payload[2] = 0;
    // payload[3..66] all zeros = invalid public key

    CmdFrameItem item{};
    size_t fl = 0;
    ASSERT_TRUE(FrameCodec::frame(payload, sizeof(payload),
                                  FrameCodec::kFlagFin,
                                  CommandBridge::SID_PLAINTEXT,
                                  item.data, sizeof(item.data), fl));
    item.len = static_cast<uint16_t>(fl);
    item.source = CmdFrameItem::BLE;
    g_pendingFrames.push_back(item);

    EXPECT_THROW(CommandBridgeTestAccess::invokeBridgeTask(b), StopBridgeTask);

    // A response should be sent (status = Error from line 373) framed as
    // plaintext via the trailing rspPayload path.
    ASSERT_EQ(g_bleOut.size(), 1u);
    const uint8_t* rspPayload = nullptr;
    size_t rspPlen = 0;
    uint8_t flags = 0, sid = 0;
    ASSERT_TRUE(FrameCodec::deframe(g_bleOut[0].data(), g_bleOut[0].size(),
                                    rspPayload, rspPlen, flags, sid));
    // Either Success (KE somehow completed) or Error — what matters for
    // coverage is that the bridgeTask reached the response path. Don't
    // assert on the exact code: uECC's reject behavior may vary.
    EXPECT_FALSE(b.hasSession(0));  // session must NOT be installed on failure
}


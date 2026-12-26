#include "CommandBridge.hpp"
#include "FrameCodec.hpp"
#include "Crc16.hpp"
#include "ChaCha20.hpp"
#include "Sha256.hpp"
#include "stm32f1xx_hal.h"
#include "Commands.hpp"
#include "Log.hpp"
#include "EventCodes.hpp"
#include "uECC.h"
#include <cstring>

// DeviceKey needs UID_BASE from the HAL header above
#include "DeviceKey.hpp"

namespace arcana {

// ---------------------------------------------------------------------------
// Built-in commands (static instances)
// ---------------------------------------------------------------------------

class PingCommand : public ICommand {
public:
    CommandKey getKey() const override {
        return { Cluster::System, SystemCommand::Ping };
    }
    void execute(const CommandRequest& req, CommandResponseModel& rsp) override {
        (void)req;
        uint32_t tick = xTaskGetTickCount();
        rsp.setUint32(tick);
        rsp.status = CommandStatus::Success;
    }
};

static PingCommand              sPingCmd;
static GetFwVersionCommand      sFwVerCmd;
static GetCompileTimeCommand    sCompileCmd;
static GetDeviceModelCommand    sModelCmd;
static GetSerialNumberCommand   sSerialCmd;
static GetTemperatureCommand    sTempCmd;
static GetAccelCommand          sAccelCmd;
static GetLightCommand          sLightCmd;
static SafeEjectCommand         sEjectCmd;

// ---------------------------------------------------------------------------
// ChaCha20 CSPRNG for uECC (same as RegistrationServiceImpl)
// ---------------------------------------------------------------------------

static int ueccRng(uint8_t* dest, unsigned size) {
    uint8_t seed[32];
    const uint32_t* uid = reinterpret_cast<const uint32_t*>(UID_BASE);
    uint32_t* s = reinterpret_cast<uint32_t*>(seed);
    for (int i = 0; i < 8; i++) {
        s[i] = uid[i % 3] ^ SysTick->VAL ^ DWT->CYCCNT;
        volatile uint32_t dummy = 0;
        for (int j = 0; j < 10; j++) dummy += SysTick->VAL;
        (void)dummy;
    }

    static uint32_t sRngCounter = 0;
    uint8_t nonce[12] = {};
    uint32_t tick = HAL_GetTick();
    memcpy(nonce, &tick, 4);
    memcpy(nonce + 4, &sRngCounter, 4);
    sRngCounter++;

    memset(dest, 0, size);
    crypto::ChaCha20::crypt(seed, nonce, 0, dest, size);
    return 1;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

CommandBridge::CommandBridge()
    : mCommands{}
    , mCommandCount(0)
    , mSensorCache()
    , mRxQueue(0)
    , mRxQueueBuf()
    , mRxQueueStorage{}
    , mSessions{}
    , mDeviceKey{}
    , mBridgeTaskBuf()
    , mBridgeStack{}
    , mBleSend(nullptr)
    , mBleCtx(nullptr)
    , mMqttSend(nullptr)
    , mMqttCtx(nullptr)
{
    // Register all commands
    registerCommand(&sPingCmd);
    registerCommand(&sFwVerCmd);
    registerCommand(&sCompileCmd);
    registerCommand(&sModelCmd);
    registerCommand(&sSerialCmd);

    sTempCmd.cache  = &mSensorCache;
    sAccelCmd.cache = &mSensorCache;
    sLightCmd.cache = &mSensorCache;
    registerCommand(&sTempCmd);
    registerCommand(&sAccelCmd);
    registerCommand(&sLightCmd);
    registerCommand(&sEjectCmd);

    // Create RX queue
    mRxQueue = xQueueCreateStatic(RX_QUEUE_LEN, sizeof(CmdFrameItem),
                                   mRxQueueStorage, &mRxQueueBuf);

    // Derive device key for key exchange auth
    crypto::DeviceKey::deriveKey(mDeviceKey);

    LOG_I(ats::ErrorSource::Cmd, evt::CMD_REGISTERED, (uint32_t)mCommandCount);
}

CommandBridge& CommandBridge::getInstance() {
    static CommandBridge sInstance;
    return sInstance;
}

bool CommandBridge::registerCommand(ICommand* cmd) {
    if (mCommandCount >= MAX_COMMANDS) return false;
    mCommands[mCommandCount++] = cmd;
    return true;
}

ICommand* CommandBridge::findCommand(CommandKey key) {
    for (uint8_t i = 0; i < mCommandCount; i++) {
        if (mCommands[i]->getKey() == key) return mCommands[i];
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Submit frame from any transport
// ---------------------------------------------------------------------------

bool CommandBridge::submitFrame(const uint8_t* data, uint16_t len,
                                 CmdFrameItem::Transport source) {
    if (len > CmdFrameItem::MAX_DATA) return false;

    CmdFrameItem item;
    memcpy(item.data, data, len);
    item.len = len;
    item.source = source;
    return xQueueSend(mRxQueue, &item, 0) == pdTRUE;
}

// ---------------------------------------------------------------------------
// Crypto helpers
// ---------------------------------------------------------------------------

bool CommandBridge::handleKeyExchange(uint8_t source, const uint8_t* clientPub,
                                       uint8_t* serverPub, uint8_t* authTag) {
    const uECC_Curve_t* curve = uECC_secp256r1();
    uECC_set_rng(ueccRng);

    // Generate server ephemeral keypair
    uint8_t serverPriv[32];
    if (!uECC_make_key(serverPub, serverPriv, curve)) return false;

    // ECDH shared secret
    uint8_t shared[32];
    if (!uECC_shared_secret(clientPub, serverPriv, shared, curve)) return false;

    // Session key = HKDF-SHA256(shared, device_key, "ARCANA-SESSION")
    uint8_t sessionKey[32];
    crypto::Sha256::hkdf(shared, 32, mDeviceKey, 32,
                          (const uint8_t*)"ARCANA-SESSION", 14,
                          sessionKey, 32);

    // Auth tag = HMAC-SHA256(device_key, serverPub || clientPub)
    uint8_t authData[128];
    memcpy(authData, serverPub, 64);
    memcpy(authData + 64, clientPub, 64);
    crypto::Sha256::hmac(mDeviceKey, 32, authData, 128, authTag);

    // Install session
    uint8_t idx = source & 1;
    memcpy(mSessions[idx].key, sessionKey, 32);
    mSessions[idx].txCounter = 0;
    mSessions[idx].rxCounter = 0;
    mSessions[idx].active = true;

    // Clear ephemeral private key (PFS)
    memset(serverPriv, 0, sizeof(serverPriv));
    memset(shared, 0, sizeof(shared));

    return true;
}

bool CommandBridge::encryptAndFrame(uint8_t source, uint8_t streamId,
                                     const uint8_t* plain, size_t plainLen,
                                     uint8_t* frameBuf, size_t frameBufSize,
                                     size_t& frameLen) {
    uint8_t idx = source & 1;
    ChaChaSession& sess = mSessions[idx];
    if (!sess.active || sess.txCounter == UINT32_MAX) return false;

    // Build nonce: [counter:4 LE][tick:4 LE][direction:1][zeros:3]
    uint8_t nonce[12] = {};
    uint32_t counter = sess.txCounter++;
    uint32_t tick = xTaskGetTickCount();
    memcpy(nonce, &counter, 4);
    memcpy(nonce + 4, &tick, 4);
    nonce[NONCE_DIR_OFFSET] = NONCE_DIR_DEVICE;

    // Payload: [nonce:12][ciphertext:N][hmac:32]
    uint8_t payload[80];
    size_t payloadLen = 12 + plainLen + 32;
    if (payloadLen > sizeof(payload)) return false;

    memcpy(payload, nonce, 12);
    memcpy(payload + 12, plain, plainLen);

    // ChaCha20 encrypt ciphertext portion in-place
    crypto::ChaCha20::crypt(sess.key, nonce, 0, payload + 12, plainLen);

    // HMAC-SHA256 over nonce + ciphertext
    crypto::Sha256::hmac(sess.key, 32, payload, 12 + plainLen,
                          payload + 12 + plainLen);

    return FrameCodec::frame(payload, payloadLen, FrameCodec::kFlagFin,
                              streamId, frameBuf, frameBufSize, frameLen);
}

bool CommandBridge::decryptAndVerify(uint8_t source,
                                      const uint8_t* payload, size_t payloadLen,
                                      uint8_t* plain, size_t plainBufSize,
                                      size_t& plainLen) {
    uint8_t idx = source & 1;
    ChaChaSession& sess = mSessions[idx];
    if (!sess.active) return false;
    if (payloadLen < 12 + 1 + 32) return false; // nonce + min 1B cipher + hmac

    size_t cipherLen = payloadLen - 12 - 32;
    if (cipherLen > plainBufSize) return false;

    const uint8_t* nonce = payload;
    const uint8_t* cipher = payload + 12;
    const uint8_t* hmac = payload + 12 + cipherLen;

    // Verify HMAC-SHA256(key, nonce || ciphertext)
    uint8_t expectedHmac[32];
    crypto::Sha256::hmac(sess.key, 32, payload, 12 + cipherLen, expectedHmac);
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) diff |= hmac[i] ^ expectedHmac[i];
    if (diff != 0) return false;

    // Both directions share the session key: accept only client nonces here.
    if (nonce[NONCE_DIR_OFFSET] != NONCE_DIR_CLIENT) return false;

    // Replay protection: rxCounter is the lowest counter still acceptable.
    uint32_t rxCounter;
    memcpy(&rxCounter, nonce, 4);
    if (rxCounter < sess.rxCounter || rxCounter == UINT32_MAX) return false;
    sess.rxCounter = rxCounter + 1;

    // ChaCha20 decrypt
    memcpy(plain, cipher, cipherLen);
    crypto::ChaCha20::crypt(sess.key, nonce, 0, plain, cipherLen);
    plainLen = cipherLen;
    return true;
}

// ---------------------------------------------------------------------------
// Tasks
// ---------------------------------------------------------------------------

void CommandBridge::startTasks() {
    xTaskCreateStatic(bridgeTask, "CmdBr", BRIDGE_STACK_SIZE,
                      this, tskIDLE_PRIORITY + 2,
                      mBridgeStack, &mBridgeTaskBuf);
}

void CommandBridge::bridgeTask(void* param) {
    CommandBridge* self = static_cast<CommandBridge*>(param);
    LOG_I(ats::ErrorSource::Cmd, evt::CMD_BRIDGE_START);

    while (true) {
        CmdFrameItem frame;
        if (xQueueReceive(self->mRxQueue, &frame, portMAX_DELAY) != pdTRUE) continue;
        self->handleFrame(frame);
    }
}

void CommandBridge::handleFrame(const CmdFrameItem& frame) {
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
    uint8_t flags = 0, streamId = 0;

    if (!FrameCodec::deframe(frame.data, frame.len,
                              payload, payloadLen, flags, streamId)) {
        LOG_W(ats::ErrorSource::Cmd, evt::CMD_BAD_FRAME, (uint32_t)frame.len);
        return;
    }

    if (streamId == SID_ENCRYPTED) {
        handleEncrypted(frame.source, payload, payloadLen);
    } else {
        handlePlaintext(frame.source, streamId, payload, payloadLen);
    }
}

void CommandBridge::handleEncrypted(CmdFrameItem::Transport source,
                                     const uint8_t* payload, size_t payloadLen) {
    uint8_t plain[32];
    size_t plainLen = 0;
    if (!decryptAndVerify(static_cast<uint8_t>(source), payload, payloadLen,
                           plain, sizeof(plain), plainLen)) {
        LOG_W(ats::ErrorSource::Cmd, evt::CMD_BAD_FRAME, 0xDE);
        return;
    }
    if (plainLen < 3) return;

    CommandRequest req;
    req.key.cluster = static_cast<Cluster>(plain[0]);
    req.key.commandId = plain[1];
    req.paramsLength = plain[2] > sizeof(req.params) ? sizeof(req.params) : plain[2];
    if (plainLen >= 3u + req.paramsLength) {
        memcpy(req.params, plain + 3, req.paramsLength);
    }
    LOG_D(ats::ErrorSource::Cmd, evt::CMD_RX,
          ((uint32_t)req.key.cluster << 8) | req.key.commandId);

    CommandResponseModel rsp;
    rsp.key = req.key;
    ICommand* cmd = findCommand(req.key);
    if (isKeyExchange(req.key)) {
        rsp.status = CommandStatus::InvalidParam;  // a key exchange is always plaintext
    } else if (cmd) {
        cmd->execute(req, rsp);
    } else {
        rsp.status = CommandStatus::NotFound;
    }

    uint8_t rspPayload[4 + CommandResponseModel::MAX_DATA_LENGTH];
    rspPayload[0] = static_cast<uint8_t>(rsp.key.cluster);
    rspPayload[1] = rsp.key.commandId;
    rspPayload[2] = static_cast<uint8_t>(rsp.status);
    rspPayload[3] = rsp.dataLength;
    memcpy(rspPayload + 4, rsp.data, rsp.dataLength);

    uint8_t frameBuf[MAX_TX_FRAME];
    size_t frameLen = 0;
    if (!encryptAndFrame(static_cast<uint8_t>(source), SID_ENCRYPTED,
                          rspPayload, 4u + rsp.dataLength,
                          frameBuf, sizeof(frameBuf), frameLen)) return;
    sendFrame(source, frameBuf, frameLen);
    LOG_D(ats::ErrorSource::Cmd, evt::CMD_RSP, (uint32_t)rsp.status);
}

// Outside a session the only request that is carried out is the key exchange.
// Everything else is answered with AuthRequired and never reaches a command.
void CommandBridge::handlePlaintext(CmdFrameItem::Transport source, uint8_t streamId,
                                     const uint8_t* payload, size_t payloadLen) {
    if (payloadLen < 3) return;

    const CommandKey key = { static_cast<Cluster>(payload[0]), payload[1] };
    uint8_t rsp[4 + KE_RESPONSE_LEN];
    rsp[0] = payload[0];
    rsp[1] = payload[1];
    rsp[3] = 0;

    if (!isKeyExchange(key)) {
        rsp[2] = static_cast<uint8_t>(CommandStatus::AuthRequired);
        LOG_W(ats::ErrorSource::Cmd, evt::BLE_SESSION_GATE,
              ((uint32_t)source << 16) | ((uint32_t)payload[0] << 8) | payload[1]);
    } else if (payload[2] != 0 || payloadLen < 3 + 64) {
        rsp[2] = static_cast<uint8_t>(CommandStatus::InvalidParam);
    } else if (handleKeyExchange(static_cast<uint8_t>(source), payload + 3,
                                  rsp + 4, rsp + 4 + 64)) {
        rsp[2] = static_cast<uint8_t>(CommandStatus::Success);
        rsp[3] = KE_RESPONSE_LEN;
        LOG_I(ats::ErrorSource::Cmd, 0x0B1E, (uint32_t)source);
    } else {
        rsp[2] = static_cast<uint8_t>(CommandStatus::Error);
    }

    uint8_t frameBuf[MAX_TX_FRAME];
    size_t frameLen = 0;
    if (!FrameCodec::frame(rsp, 4u + rsp[3], FrameCodec::kFlagFin, streamId,
                            frameBuf, sizeof(frameBuf), frameLen)) return;
    sendFrame(source, frameBuf, frameLen);
}

void CommandBridge::sendFrame(CmdFrameItem::Transport source,
                               const uint8_t* frame, size_t len) {
    const bool ble = source == CmdFrameItem::BLE;
    TransportSendFn fn = ble ? mBleSend : mMqttSend;
    void* ctx = ble ? mBleCtx : mMqttCtx;
    if (fn && !fn(frame, (uint16_t)len, ctx)) {
        LOG_W(ats::ErrorSource::Cmd, evt::CMD_TX_FAIL, (uint32_t)len);
    }
}

} // namespace arcana

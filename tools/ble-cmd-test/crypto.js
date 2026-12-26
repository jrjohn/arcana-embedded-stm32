/**
 * @file crypto.js
 * @brief Client side of the F103 command session: ECDH P-256, ChaCha20, HMAC-SHA256
 *
 * Counterpart of CommandBridge (session, key exchange) and DeviceKey.hpp
 * (per-device key = ChaCha20(fleet_master, uid, 0)). Known answers:
 * Tests/vectors/command_session.txt, checked by crypto.test.js.
 */

import crypto from 'node:crypto';

// ─── ChaCha20 (RFC 7539 — for device key derivation) ───────────────────────

function rotl32(v, n) {
  return ((v << n) | (v >>> (32 - n))) >>> 0;
}

function quarterRound(s, a, b, c, d) {
  s[a] = (s[a] + s[b]) >>> 0; s[d] ^= s[a]; s[d] = rotl32(s[d], 16);
  s[c] = (s[c] + s[d]) >>> 0; s[b] ^= s[c]; s[b] = rotl32(s[b], 12);
  s[a] = (s[a] + s[b]) >>> 0; s[d] ^= s[a]; s[d] = rotl32(s[d], 8);
  s[c] = (s[c] + s[d]) >>> 0; s[b] ^= s[c]; s[b] = rotl32(s[b], 7);
}

function loadLE32(buf, offset) {
  return buf[offset] | (buf[offset + 1] << 8) |
         (buf[offset + 2] << 16) | (buf[offset + 3] << 24);
}

/**
 * ChaCha20 encrypt/decrypt in-place (symmetric).
 * @param {Buffer} key   32 bytes
 * @param {Buffer} nonce 12 bytes
 * @param {number} counter Initial block counter
 * @param {Buffer} data  Modified in-place
 */
export function chacha20Crypt(key, nonce, counter, data) {
  const state = new Uint32Array(16);
  const working = new Uint32Array(16);
  const keystream = Buffer.alloc(64);

  let offset = 0;
  while (offset < data.length) {
    // Init state: "expand 32-byte k"
    state[0]  = 0x61707865;
    state[1]  = 0x3320646e;
    state[2]  = 0x79622d32;
    state[3]  = 0x6b206574;
    for (let i = 0; i < 8; i++) state[4 + i] = loadLE32(key, i * 4);
    state[12] = counter;
    for (let i = 0; i < 3; i++) state[13 + i] = loadLE32(nonce, i * 4);

    // Copy to working
    working.set(state);

    // 20 rounds (10 double-rounds)
    for (let i = 0; i < 10; i++) {
      quarterRound(working, 0, 4, 8, 12);
      quarterRound(working, 1, 5, 9, 13);
      quarterRound(working, 2, 6, 10, 14);
      quarterRound(working, 3, 7, 11, 15);
      quarterRound(working, 0, 5, 10, 15);
      quarterRound(working, 1, 6, 11, 12);
      quarterRound(working, 2, 7, 8, 13);
      quarterRound(working, 3, 4, 9, 14);
    }

    // Add original state + serialize LE
    for (let i = 0; i < 16; i++) {
      const v = (working[i] + state[i]) >>> 0;
      keystream[i * 4 + 0] = v & 0xFF;
      keystream[i * 4 + 1] = (v >>> 8) & 0xFF;
      keystream[i * 4 + 2] = (v >>> 16) & 0xFF;
      keystream[i * 4 + 3] = (v >>> 24) & 0xFF;
    }

    // XOR with data
    const blockLen = Math.min(64, data.length - offset);
    for (let i = 0; i < blockLen; i++) {
      data[offset + i] ^= keystream[i];
    }

    counter++;
    offset += blockLen;
  }
}

// ─── Device Key Derivation ──────────────────────────────────────────────────

/** Legacy fleet master for unprovisioned dev boards */
export const LEGACY_FLEET_MASTER = Buffer.from([
  0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
  0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10,
  0xA5, 0x5A, 0x0F, 0xF0, 0x12, 0x34, 0x56, 0x78,
  0x9A, 0xBC, 0xDE, 0xF0, 0x11, 0x22, 0x33, 0x44,
]);

/**
 * Derive per-device PSK from fleet master + hardware UID.
 * PSK = ChaCha20_keystream(fleetMaster, uid, counter=0)[:32]
 *
 * @param {Buffer} fleetMaster 32-byte fleet master key
 * @param {Buffer} uid         12-byte STM32 hardware UID
 * @returns {Buffer} 32-byte device PSK
 */
export function deriveDeviceKey(fleetMaster, uid) {
  const deviceKey = Buffer.alloc(32); // zeros
  chacha20Crypt(fleetMaster, uid, 0, deviceKey);
  return deviceKey;
}

// ─── HKDF-SHA256 (single-block, max 32 bytes output) ───────────────────────

function hmacSha256(key, data) {
  return crypto.createHmac('sha256', key).update(data).digest();
}

/**
 * HKDF-SHA256 extract + expand (single block).
 * @param {Buffer} ikm   Input keying material
 * @param {Buffer} salt
 * @param {Buffer} info
 * @param {number} length Output length (max 32)
 * @returns {Buffer}
 */
export function hkdfSha256(ikm, salt, info, length = 32) {
  const prk = hmacSha256(salt, ikm);
  const expandInput = Buffer.concat([info, Buffer.from([0x01])]);
  const t = hmacSha256(prk, expandInput);
  return t.subarray(0, length);
}

// ─── ChaCha20 + HMAC-SHA256 Session (zero mbedtls) ─────────────────────────

export const HMAC_LEN = 32;
export const NONCE_LEN = 12;
export const CHACHA_OVERHEAD = NONCE_LEN + HMAC_LEN; // 44

/**
 * Lightweight encrypted session — matches STM32 CommandBridge ChaChaSession.
 * Encrypt: [nonce:12][ciphertext:N][hmac:32]
 * Nonce:   [counter:4 LE][tick:4 LE][direction:1][zeros:3]
 * Both directions use the session key; the direction byte (0 = client,
 * 1 = device) keeps their nonces apart.
 */
const NONCE_DIR_OFFSET = 8;
const NONCE_DIR_CLIENT = 0;
const NONCE_DIR_DEVICE = 1;

export class ChaChaSession {
  constructor(key) {
    if (typeof key === 'string') key = Buffer.from(key, 'hex');
    this.key = key;
    this.txCounter = 0;
    this.rxCounter = -1;
  }

  /**
   * Encrypt: returns [nonce:12][ciphertext:N][hmac:32]
   */
  encrypt(plaintext, tick = Math.floor(Date.now() / 1000) >>> 0) {
    if (this.txCounter >= 0xFFFFFFFF) throw new Error('Counter used up — run the key exchange again');
    const nonce = Buffer.alloc(NONCE_LEN);
    nonce.writeUInt32LE(this.txCounter++, 0);
    nonce.writeUInt32LE(tick, 4);
    nonce[NONCE_DIR_OFFSET] = NONCE_DIR_CLIENT;

    // ChaCha20 encrypt
    const ciphertext = Buffer.from(plaintext);
    chacha20Crypt(this.key, nonce, 0, ciphertext);

    // HMAC-SHA256(key, nonce || ciphertext)
    const hmacData = Buffer.concat([nonce, ciphertext]);
    const mac = hmacSha256(this.key, hmacData);

    return Buffer.concat([nonce, ciphertext, mac]);
  }

  /**
   * Decrypt: [nonce:12][ciphertext:N][hmac:32] → plaintext
   */
  decrypt(data) {
    if (data.length < CHACHA_OVERHEAD + 1) throw new Error('Too short');

    const nonce = data.subarray(0, 12);
    const cipherLen = data.length - 12 - 32;
    const ciphertext = data.subarray(12, 12 + cipherLen);
    const receivedMac = data.subarray(12 + cipherLen);

    // Verify HMAC
    const hmacData = Buffer.concat([nonce, ciphertext]);
    const expectedMac = hmacSha256(this.key, hmacData);
    if (!crypto.timingSafeEqual(receivedMac, expectedMac)) {
      throw new Error('HMAC verification failed');
    }

    if (nonce[NONCE_DIR_OFFSET] !== NONCE_DIR_DEVICE) {
      throw new Error('Device does not mark its direction — update the firmware');
    }

    // Replay protection
    const rxCounter = nonce.readUInt32LE(0);
    if (this.rxCounter >= 0 && rxCounter <= this.rxCounter) {
      throw new Error(`Replay: ${rxCounter} <= ${this.rxCounter}`);
    }
    this.rxCounter = rxCounter;

    // ChaCha20 decrypt
    const plaintext = Buffer.from(ciphertext);
    chacha20Crypt(this.key, nonce, 0, plaintext);
    return plaintext;
  }
}

// ─── ChaCha20 Key Exchange Client (uECC compatible) ────────────────────────

/**
 * Lightweight KE client for CommandBridge ChaCha20+HMAC protocol.
 * No AES-256-CCM, no protobuf — pure binary + ChaCha20.
 */
export class ChaChaKeyExchangeClient {
  constructor(deviceKey, privateKey = null) {
    this.deviceKey = (typeof deviceKey === 'string')
      ? Buffer.from(deviceKey, 'hex') : deviceKey;
    this.ecdh = crypto.createECDH('prime256v1');
    if (privateKey) this.ecdh.setPrivateKey(privateKey);
    else this.ecdh.generateKeys();
    this.sessionEngine = null;
  }

  /** 64-byte client public key (x||y, strip 0x04 prefix) */
  getClientPubKey() {
    return this.ecdh.getPublicKey().subarray(1);
  }

  /**
   * Process KE response: [serverPub:64][authTag:32]
   * Returns ChaChaSession or null on failure.
   */
  processResponse(data) {
    if (data.length < 96) return null;

    const serverPub = data.subarray(0, 64);
    const authTag = data.subarray(64, 96);
    const clientPub = this.getClientPubKey();

    // Verify auth tag: HMAC-SHA256(device_key, serverPub || clientPub)
    const authData = Buffer.concat([serverPub, clientPub]);
    const expectedTag = hmacSha256(this.deviceKey, authData);
    if (!crypto.timingSafeEqual(authTag, expectedTag)) {
      console.error('  [KE] Auth tag MISMATCH');
      return null;
    }
    console.log('  [KE] Auth tag verified OK');

    // ECDH shared secret
    const serverPubFull = Buffer.concat([Buffer.from([0x04]), serverPub]);
    const sharedSecret = this.ecdh.computeSecret(serverPubFull);

    // Session key = HKDF-SHA256(shared, device_key, "ARCANA-SESSION")
    const sessionKey = hkdfSha256(sharedSecret, this.deviceKey, Buffer.from('ARCANA-SESSION'));

    this.sessionEngine = new ChaChaSession(sessionKey);
    return this.sessionEngine;
  }
}

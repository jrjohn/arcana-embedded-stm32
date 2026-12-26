/**
 * @file session-executor.js
 * @brief Key exchange and encrypted commands over any transport with
 *        send(frame) and waitFrame(timeoutMs).
 */

import {
  frame, deframe, encodeRequest, decodeResponse, Cluster as ClusterEnum,
} from './protocol.js';
import { ChaChaKeyExchangeClient } from './crypto.js';

function log(msg) { console.log(`  ${msg}`); }
function logHex(label, buf) {
  const hex = [...buf].map(b => b.toString(16).padStart(2, '0')).join(' ');
  log(`${label}: [${hex}] (${buf.length} bytes)`);
}

// ─── Command Executor (encrypted — ChaCha20 + HMAC-SHA256) ─────────────────

const SID_PLAINTEXT = 0x00;
const SID_ENCRYPTED = 0x10;
const SID_SENSOR = 0x20;

export class EncryptedExecutor {
  constructor(transport, deviceKey, timeoutMs = 3000) {
    this.transport = transport;
    this.deviceKey = deviceKey;
    this.session = null; // set after key exchange
    this.timeoutMs = timeoutMs;
  }

  async execute(command) {
    if (!this.session) return { success: false, error: 'No session — run key exchange first (k)' };

    const { cluster, commandId } = command.key;
    const params = command.buildParams();

    // 1. Binary encode: [cluster][cmdId][paramsLen][params]
    const binary = encodeRequest(cluster, commandId, params);
    log(`TX ${command.name} [${cluster.toString(16).padStart(2,'0')}:${commandId.toString(16).padStart(2,'0')}]`);

    // 2. ChaCha20 + HMAC encrypt
    const encrypted = this.session.encrypt(binary);
    log(`   Encrypted: ${encrypted.length}B (counter=${this.session.txCounter - 1})`);

    // 3. Frame with sid=0x10
    const frameBuf = frame(encrypted, 0x01, SID_ENCRYPTED);
    logHex('   Frame', frameBuf);

    // 4. Send
    await this.transport.send(frameBuf);

    // 5. Wait for response — skip sensor stream frames (sid=0x20)
    let deframed = null;
    const deadline = Date.now() + this.timeoutMs;
    while (Date.now() < deadline) {
      const rxFrame = await this.transport.waitFrame(Math.max(500, deadline - Date.now()));
      if (!rxFrame) break;
      const d = deframe(rxFrame);
      if (!d) continue;
      if (d.streamId === SID_SENSOR) continue;
      logHex('   RX Frame', rxFrame);
      deframed = d;
      break;
    }
    if (!deframed) return { success: false, error: 'Timeout waiting for response' };

    // 6. Verify + decrypt, then decode [cluster][cmdId][status][dataLen][data]
    let response;
    try {
      response = this.decode(deframed);
    } catch (e) {
      return { success: false, error: e.message };
    }
    if (!response) return { success: false, error: 'Invalid response payload' };

    const decoded = response.status === 0
      ? command.decodeResponse(response.data)
      : { error: response.statusName };

    return { success: true, response, decoded };
  }

  /** Response of a deframed answer; throws when it cannot be trusted. */
  decode({ payload, streamId }) {
    if (streamId === SID_PLAINTEXT) {
      // The device has no session for us, e.g. it restarted.
      const rsp = decodeResponse(payload);
      throw new Error(`Device answered in clear: ${rsp ? rsp.statusName : 'unreadable'} — run the key exchange (k)`);
    }
    if (!this.session) throw new Error('No session — run key exchange first (k)');
    return decodeResponse(this.session.decrypt(payload));
  }

  /**
   * ECDH P-256 Key Exchange → ChaCha20 session.
   * KE request/response are plaintext (sid=0x00).
   */
  async performKeyExchange() {
    log('─── ECDH P-256 Key Exchange (ChaCha20+HMAC) ───');
    const ke = new ChaChaKeyExchangeClient(this.deviceKey);
    const clientPub = ke.getClientPubKey();
    log(`Client pub: ${clientPub.subarray(0, 8).toString('hex')}...${clientPub.subarray(56).toString('hex')}`);

    // Build plaintext KE request: Security::KeyExchange with 64B client pub key
    // Binary: [cluster=0x04][cmdId=0x01][paramsLen=0x00] + raw 64B pubkey after header
    const kePayload = Buffer.alloc(3 + 64);
    kePayload[0] = ClusterEnum.Security; // 0x04
    kePayload[1] = 0x01; // KeyExchange
    kePayload[2] = 0x00; // paramsLen=0 (pub key follows as extended payload)
    clientPub.copy(kePayload, 3);

    const frameBuf = frame(kePayload, 0x01, 0x00); // plaintext sid=0x00
    log(`TX KeyExchange (${frameBuf.length}B)`);
    await this.transport.send(frameBuf);

    // Wait for response — skip sensor stream frames (sid=0x20)
    let deframed = null;
    const deadline = Date.now() + this.timeoutMs + 10000;
    while (Date.now() < deadline) {
      const rxFrame = await this.transport.waitFrame(Math.max(1000, deadline - Date.now()));
      if (!rxFrame) break;
      const d = deframe(rxFrame);
      if (!d) continue;
      if (d.streamId === SID_SENSOR) continue; // skip sensor stream
      logHex('[KE] RX Frame', rxFrame);
      deframed = d;
      break;
    }
    if (!deframed) {
      log('[KE] Timeout — no KE response from board');
      return false;
    }

    // Parse binary response: [cluster][cmdId][status][dataLen][data...]
    const rsp = decodeResponse(deframed.payload);
    if (!rsp) { log('[KE] Response decode failed'); return false; }
    if (rsp.status !== 0) {
      log(`[KE] Server rejected: status=${rsp.statusName}`);
      return false;
    }

    // KE response data = [serverPub:64][authTag:32]
    const session = ke.processResponse(rsp.data);
    if (!session) return false;

    this.session = session;
    log('[KE] Session established');
    log('─'.repeat(45));
    return true;
  }
}

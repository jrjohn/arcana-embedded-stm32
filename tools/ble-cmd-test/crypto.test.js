/** Known answers of Tests/vectors/command_session.txt + the executor's refusals. */

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import { ChaChaKeyExchangeClient, ChaChaSession } from './crypto.js';
import { commands, findCommand } from './commands.js';
import { deframe, frame } from './protocol.js';
import { EncryptedExecutor } from './session-executor.js';

const v = Object.fromEntries(
  readFileSync(new URL('../../Tests/vectors/command_session.txt', import.meta.url), 'ascii')
    .split('\n')
    .filter(line => line.includes(' = ') && !line.startsWith('#'))
    .map(line => line.trim().split(' = '))
    .map(([name, hex]) => [name, Buffer.from(hex, 'hex')]));

class ScriptedTransport {
  constructor(...answers) { this.answers = answers; this.sent = []; }
  async send(buf) { this.sent.push(buf); }
  async waitFrame() { return this.answers.shift() ?? null; }
}

const model = findCommand(0x02, 0x01);

test('key exchange derives the session key of the vectors', () => {
  const ke = new ChaChaKeyExchangeClient(v.device_key, v.client_private);
  assert.deepEqual(ke.getClientPubKey(), v.client_public);
  const session = ke.processResponse(deframe(v.key_exchange_response).payload.subarray(4));
  assert.deepEqual(session.key, v.session_key);
});

test('a request is the frame of the vectors', () => {
  const sealed = new ChaChaSession(v.session_key).encrypt(v.command_plain, 0x11223344);
  assert.deepEqual(frame(sealed, 0x01, 0x10), v.command_frame);
});

test('the device response opens once', () => {
  const session = new ChaChaSession(v.session_key);
  const { payload } = deframe(v.response_frame);
  assert.deepEqual(session.decrypt(payload), v.response_plain);
  assert.throws(() => session.decrypt(payload), /Replay/);
});

test('a frame of our own direction is refused', () => {
  const session = new ChaChaSession(v.session_key);
  assert.throws(() => session.decrypt(session.encrypt(v.command_plain)), /update the firmware/);
});

test('the counter never wraps', () => {
  const session = new ChaChaSession(v.session_key);
  session.txCounter = 0xFFFFFFFF;
  assert.throws(() => session.encrypt(v.command_plain), /key exchange again/);
});

test('executor runs a command in a session', async () => {
  const transport = new ScriptedTransport(v.response_frame);
  const executor = new EncryptedExecutor(transport, v.device_key, 50);
  assert.match((await executor.execute(model)).error, /No session/);
  assert.equal(transport.sent.length, 0);
  executor.session = new ChaChaSession(v.session_key);
  const result = await executor.execute(model);
  assert.equal(result.decoded.model, 'STM32F103ZE');
  assert.equal(deframe(transport.sent[0]).streamId, 0x10);
});

test('executor reports a refusal in clear', async () => {
  const executor = new EncryptedExecutor(
    new ScriptedTransport(frame(Buffer.from([2, 1, 5, 0]))), v.device_key, 50);
  executor.session = new ChaChaSession(v.session_key);
  assert.match((await executor.execute(model)).error, /AuthRequired/);
});

test('a key exchange answered by another device is refused', async () => {
  const executor = new EncryptedExecutor(
    new ScriptedTransport(v.key_exchange_response), v.device_key, 50);
  assert.equal(await executor.performKeyExchange(), false);  // answers another client key
  assert.equal(executor.session, null);
});

test('safe eject is listed but never part of an automatic run', () => {
  assert.deepEqual(commands.filter(c => c.manualOnly).map(c => c.name), ['System::SafeEject']);
});

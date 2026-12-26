"""Client side of the F103 command session (BLE and MQTT speak the same frames).

Frame:    [AC DA][version=1][flags][stream id][length:2 LE][payload][crc16:2 LE]
Stream 0x00 carries the key exchange in clear. Every other request on it is
answered with status AuthRequired. Stream 0x10 carries commands:

    payload = [nonce:12][ChaCha20 ciphertext][HMAC-SHA256(key, nonce + ciphertext):32]
    nonce   = [counter:4 LE][tick:4 LE][direction:1][0:3]   direction 0 = client, 1 = device

The session key is HKDF-SHA256(ECDH secret, salt=device key, "ARCANA-SESSION").
Tests/vectors/command_session.txt holds known answers for all of it.
"""

import hashlib
import hmac
import struct

from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms

MAGIC = b"\xAC\xDA"
VERSION = 0x01
FLAG_FIN = 0x01
SID_PLAINTEXT = 0x00
SID_ENCRYPTED = 0x10
SID_SENSOR = 0x20

DIR_CLIENT = 0
DIR_DEVICE = 1

STATUS_NAMES = {0: "OK", 1: "NotFound", 2: "InvalidParam", 3: "Busy", 4: "Error",
                5: "AuthRequired (no session: run the key exchange first)"}

COMMANDS = {
    "ping":         (0x00, 0x01),
    "fw_version":   (0x00, 0x02),
    "compile_time": (0x00, 0x03),
    "safe_eject":   (0x00, 0x04),
    "temperature":  (0x01, 0x02),
    "accel":        (0x01, 0x03),
    "light":        (0x01, 0x04),
    "model":        (0x02, 0x01),
    "serial":       (0x02, 0x02),
}


class SessionError(Exception):
    """The frame cannot be used; the message says why."""


def crc16(data, init=0):
    crc = init
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8408 if crc & 1 else crc >> 1
    return crc


def frame_encode(payload, stream_id):
    body = MAGIC + bytes([VERSION, FLAG_FIN, stream_id]) + struct.pack("<H", len(payload)) + payload
    return body + struct.pack("<H", crc16(body))


def frame_decode(data):
    """Returns (payload, stream_id) or raises SessionError."""
    if len(data) < 9 or data[:2] != MAGIC:
        raise SessionError("not an Arcana frame")
    if data[2] != VERSION:
        raise SessionError(f"device speaks frame version {data[2]}, this tool speaks {VERSION}")
    length = struct.unpack_from("<H", data, 5)[0]
    if len(data) != length + 9:
        raise SessionError(f"frame is {len(data)} bytes, its header says {length + 9}: "
                           "older firmware cuts MQTT responses at 64 bytes, update it")
    if struct.unpack_from("<H", data, 7 + length)[0] != crc16(data[:7 + length]):
        raise SessionError("bad CRC")
    return data[7:7 + length], data[4]


def hmac_sha256(key, data):
    return hmac.new(key, data, hashlib.sha256).digest()


def hkdf_sha256(ikm, salt, info):
    return hmac_sha256(hmac_sha256(salt, ikm), info + b"\x01")


def chacha20(key, nonce, data):
    # cryptography takes [block counter:4 LE][nonce:12]
    return Cipher(algorithms.ChaCha20(key, bytes(4) + nonce), mode=None).encryptor().update(data)


def public_bytes(private_key):
    n = private_key.public_key().public_numbers()
    return n.x.to_bytes(32, "big") + n.y.to_bytes(32, "big")


def encode_request(cluster, command, params=b""):
    return bytes([cluster, command, len(params)]) + params


def decode_response(data):
    if len(data) < 4 or len(data) < 4 + data[3]:
        raise SessionError("response too short")
    return {"cluster": data[0], "command": data[1], "status": data[2],
            "data": bytes(data[4:4 + data[3]])}


class Session:
    """One established session: seals requests, opens responses."""

    def __init__(self, key):
        self.key = key
        self.tx_counter = 0
        self.rx_next = 0

    def seal(self, plain, tick=0):
        if self.tx_counter >= 0xFFFFFFFF:
            raise SessionError("counter used up: run the key exchange again")
        nonce = struct.pack("<IIB3x", self.tx_counter, tick, DIR_CLIENT)
        self.tx_counter += 1
        body = nonce + chacha20(self.key, nonce, plain)
        return frame_encode(body + hmac_sha256(self.key, body), SID_ENCRYPTED)

    def open(self, frame):
        payload, sid = frame_decode(frame)
        if sid == SID_PLAINTEXT:
            status = decode_response(payload)["status"]
            raise SessionError(f"device answered in clear: {STATUS_NAMES.get(status, status)}")
        if sid != SID_ENCRYPTED or len(payload) < 45:
            raise SessionError(f"unexpected frame (stream 0x{sid:02X}, {len(payload)} bytes)")
        body, mac = payload[:-32], payload[-32:]
        if not hmac.compare_digest(mac, hmac_sha256(self.key, body)):
            raise SessionError("authentication failed: wrong key or damaged frame")
        nonce = body[:12]
        if nonce[8] != DIR_DEVICE:
            raise SessionError("device does not mark its direction: update the firmware")
        counter = struct.unpack_from("<I", nonce)[0]
        if counter < self.rx_next:
            raise SessionError(f"replayed response (counter {counter})")
        self.rx_next = counter + 1
        return chacha20(self.key, nonce, body[12:])


class KeyExchange:
    """Ephemeral P-256 key exchange, authenticated by the device key."""

    def __init__(self, device_key, private_key=None):
        if len(device_key) != 32:
            raise SessionError("the device key must be 32 bytes")
        self.device_key = device_key
        self.private_key = private_key or ec.generate_private_key(ec.SECP256R1())
        self.public = public_bytes(self.private_key)

    def request(self):
        return frame_encode(encode_request(0x04, 0x01) + self.public, SID_PLAINTEXT)

    def accept(self, frame):
        """Checks the device's answer; returns a Session or raises SessionError."""
        payload, sid = frame_decode(frame)
        rsp = decode_response(payload)
        if sid != SID_PLAINTEXT or (rsp["cluster"], rsp["command"]) != (0x04, 0x01):
            raise SessionError("not a key exchange response")
        if rsp["status"] != 0 or len(rsp["data"]) != 96:
            raise SessionError(f"key exchange refused: {STATUS_NAMES.get(rsp['status'], rsp['status'])}")
        server_pub, tag = rsp["data"][:64], rsp["data"][64:]
        if not hmac.compare_digest(tag, hmac_sha256(self.device_key, server_pub + self.public)):
            raise SessionError("the device does not hold this device key")
        peer = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b"\x04" + server_pub)
        shared = self.private_key.exchange(ec.ECDH(), peer)
        return Session(hkdf_sha256(shared, self.device_key, b"ARCANA-SESSION"))

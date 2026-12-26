"""Known answers and refusals of tools/arcana_session.py.

`python3 tools/tests/test_arcana_session.py --write` rewrites the vector file
that this test, the C++ host tests and tools/ble-cmd-test check.
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from cryptography.hazmat.primitives.asymmetric import ec  # noqa: E402

import arcana_session as s  # noqa: E402

VECTORS = os.path.join(ROOT, "Tests", "vectors", "command_session.txt")


def load():
    out = {}
    with open(VECTORS, encoding="ascii") as f:
        for line in f:
            if " = " in line and not line.startswith("#"):
                name, value = line.strip().split(" = ")
                out[name] = bytes.fromhex(value)
    return out


def device_frame(key, plain, counter, tick, direction=s.DIR_DEVICE):
    """What the firmware sends (the module only has the client side)."""
    nonce = counter.to_bytes(4, "little") + tick.to_bytes(4, "little") + bytes([direction, 0, 0, 0])
    body = nonce + s.chacha20(key, nonce, plain)
    return s.frame_encode(body + s.hmac_sha256(key, body), s.SID_ENCRYPTED)


def build():
    device_key = bytes(range(32))
    client = ec.derive_private_key(int.from_bytes(bytes(range(1, 33)), "big"), ec.SECP256R1())
    device = ec.derive_private_key(int.from_bytes(bytes(range(65, 97)), "big"), ec.SECP256R1())
    kex = s.KeyExchange(device_key, client)
    device_public = s.public_bytes(device)
    tag = s.hmac_sha256(device_key, device_public + kex.public)
    answer = s.frame_encode(bytes([4, 1, 0, 96]) + device_public + tag, s.SID_PLAINTEXT)
    session = kex.accept(answer)
    command = s.encode_request(*s.COMMANDS["model"])
    response = bytes([2, 1, 0, 11]) + b"STM32F103ZE"
    return {
        "device_key": device_key,
        "client_private": client.private_numbers().private_value.to_bytes(32, "big"),
        "client_public": kex.public,
        "device_private": device.private_numbers().private_value.to_bytes(32, "big"),
        "device_public": device_public,
        "session_key": session.key,
        "auth_tag": tag,
        "key_exchange_request": kex.request(),
        "key_exchange_response": answer,
        "command_plain": command,
        "command_frame": session.seal(command, tick=0x11223344),
        "response_plain": response,
        "response_frame": device_frame(session.key, response, 0, 0x55667788),
    }


class VectorTest(unittest.TestCase):
    def test_client_side_matches_the_file(self):
        self.assertEqual(build(), load())

    def test_client_opens_the_device_response(self):
        v = load()
        self.assertEqual(s.Session(v["session_key"]).open(v["response_frame"]), v["response_plain"])


class SessionTest(unittest.TestCase):
    def setUp(self):
        self.key = bytes(range(32))
        self.session = s.Session(self.key)

    def refuse(self, frame, reason):
        with self.assertRaisesRegex(s.SessionError, reason):
            self.session.open(frame)

    def test_replayed_response(self):
        frame = device_frame(self.key, b"\0\1\0\0", 0, 0)
        self.session.open(frame)
        self.refuse(frame, "replayed")

    def test_own_request_is_not_a_response(self):
        self.refuse(self.session.seal(b"\0\1\0"), "direction")

    def test_wrong_key(self):
        self.refuse(device_frame(bytes(32), b"\0\1\0\0", 0, 0), "authentication failed")

    def test_plaintext_answer_names_the_reason(self):
        self.refuse(s.frame_encode(b"\0\1\5\0", s.SID_PLAINTEXT), "AuthRequired")

    def test_cut_frame_points_to_the_firmware(self):
        self.refuse(device_frame(self.key, bytes(20), 0, 0)[:64], "update it")

    def test_other_version(self):
        frame = bytearray(device_frame(self.key, b"\0\1\0\0", 0, 0))
        frame[2] = 2
        self.refuse(bytes(frame), "version 2")

    def test_key_exchange_with_another_device_key(self):
        v = load()
        client = ec.derive_private_key(int.from_bytes(v["client_private"], "big"), ec.SECP256R1())
        with self.assertRaisesRegex(s.SessionError, "does not hold"):
            s.KeyExchange(bytes(32), client).accept(v["key_exchange_response"])

    def test_refused_key_exchange(self):
        with self.assertRaisesRegex(s.SessionError, "refused: Error"):
            s.KeyExchange(self.key).accept(s.frame_encode(b"\4\1\4\0", s.SID_PLAINTEXT))

    def test_counter_never_wraps(self):
        self.session.tx_counter = 0xFFFFFFFF
        with self.assertRaisesRegex(s.SessionError, "used up"):
            self.session.seal(b"\0\1\0")


if __name__ == "__main__":
    if "--write" in sys.argv:
        with open(VECTORS, "w", encoding="ascii") as f:
            f.write("# Known answers for the F103 command session, name = hex.\n"
                    "# Written by: python3 tools/tests/test_arcana_session.py --write\n"
                    "# Checked by the C++ host tests, tools/tests and tools/ble-cmd-test.\n")
            for name, value in build().items():
                f.write(f"{name} = {value.hex()}\n")
    else:
        unittest.main()

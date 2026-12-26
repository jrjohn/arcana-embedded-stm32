"""tools/mqtt_crypto_test.py against a device played from the vector file."""

import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import arcana_session as s  # noqa: E402
import mqtt_crypto_test as tool  # noqa: E402
from cryptography.hazmat.primitives.asymmetric import ec  # noqa: E402
from test_arcana_session import device_frame  # noqa: E402

KEY = bytes(range(32))


class FakeDevice:
    """Answers like the firmware: key exchange in clear, the rest in a session."""

    def __init__(self, cut=None):
        self.link = None
        self.key = None
        self.counter = 0
        self.cut = cut

    def publish(self, topic, frame, qos):
        assert topic == "/dev/cmd"
        payload, sid = s.frame_decode(frame)
        if sid == s.SID_PLAINTEXT:
            peer = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b"\x04" + payload[3:67])
            private = ec.generate_private_key(ec.SECP256R1())
            public = s.public_bytes(private)
            self.key = s.hkdf_sha256(private.exchange(ec.ECDH(), peer), KEY, b"ARCANA-SESSION")
            out = s.frame_encode(bytes([4, 1, 0, 96]) + public
                                 + s.hmac_sha256(KEY, public + payload[3:67]), s.SID_PLAINTEXT)
        else:
            plain = s.chacha20(self.key, payload[:12], payload[12:-32])
            out = device_frame(self.key, plain[:2] + b"\0\4\1\2\3\4", self.counter, 0)
            self.counter += 1
        self.link.on_response(out[:self.cut].hex().upper().encode())


def connected(**kwargs):
    device = FakeDevice(**kwargs)
    device.link = tool.DeviceLink(device, "/dev", 0.1)
    device.link.connect(KEY)
    return device.link


class MqttToolTest(unittest.TestCase):
    def test_key_exchange_then_commands(self):
        link = connected()
        for name in ("ping", "accel"):
            rsp = link.command(name)
            self.assertEqual((rsp["cluster"], rsp["command"]), s.COMMANDS[name])
            self.assertEqual(tool.describe(rsp).split()[-1], "data=01020304")

    def test_response_cut_by_older_firmware_is_explained(self):
        with self.assertRaisesRegex(s.SessionError, "update it"):
            connected(cut=64)

    def test_no_answer(self):
        class Silent:
            def publish(self, *args, **kwargs):
                pass
        with self.assertRaisesRegex(s.SessionError, "no response"):
            tool.DeviceLink(Silent(), "/dev", 0.01).connect(KEY)


if __name__ == "__main__":
    unittest.main()

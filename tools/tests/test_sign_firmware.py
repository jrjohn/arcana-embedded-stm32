"""tools/sign_firmware.py: trailer format, verification mirror, key handling."""
import hashlib
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import sign_firmware as sf  # noqa: E402

KEYS = os.path.join(os.path.dirname(__file__), "..", "keys")
TEST_KEY = os.path.join(KEYS, "test_firmware_signing_key.pem")


class SignFirmwareTest(unittest.TestCase):
    def setUp(self):
        self.key = sf.load_private_key(TEST_KEY)
        self.pub = sf.public_raw(self.key)
        self.image = bytes(range(256)) * 9

    def test_trailer_layout(self):
        out = sf.sign(self.image, sf.parse_version("1.5.3"), "stm32f103ze", self.key)
        self.assertEqual(len(out), len(self.image) + 128)
        t = out[-128:]
        self.assertEqual(t[:8], b"ARCFWSG1")
        self.assertEqual(struct.unpack("<I", t[8:12])[0], 1005003)
        self.assertEqual(t[12:28], b"stm32f103ze".ljust(16, b"\0"))
        self.assertEqual(struct.unpack("<I", t[28:32])[0], len(self.image))
        self.assertEqual(t[32:64], hashlib.sha256(self.image).digest())

    def test_roundtrip_and_rejections(self):
        out = sf.sign(self.image, 1005003, "stm32f103ze", self.key)
        self.assertEqual(sf.verify(out, self.pub, "stm32f103ze"), (1005003, self.image))
        flipped = bytearray(out); flipped[10] ^= 1
        with self.assertRaises(ValueError):
            sf.verify(bytes(flipped), self.pub, "stm32f103ze")          # one byte changed
        with self.assertRaises(ValueError):
            sf.verify(self.image, self.pub, "stm32f103ze")              # unsigned
        with self.assertRaises(ValueError):
            sf.verify(out, self.pub, "esp32")                         # other board
        other = sf.public_raw(sf.ec.generate_private_key(sf.ec.SECP256R1()))
        with self.assertRaises(ValueError):
            sf.verify(out, other, "stm32f103ze")                        # other key

    def test_refuses_double_sign_and_bad_version(self):
        out = sf.sign(self.image, 1005003, "stm32f103ze", self.key)
        with self.assertRaises(ValueError):
            sf.sign(out, 1005004, "stm32f103ze", self.key)
        for bad in ("1.5", "1.5.x", "1.1000.0", "0.0.0"):
            with self.assertRaises(ValueError):
                sf.parse_version(bad)

    def test_key_from_env_hex_and_cli(self):
        d = self.key.private_numbers().private_value
        os.environ["FW_SIGNING_KEY_HEX"] = format(d, "064x")
        try:
            self.assertEqual(sf.public_raw(sf.load_private_key(None)), self.pub)
        finally:
            del os.environ["FW_SIGNING_KEY_HEX"]
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = os.path.join(tmp, "a.bin"), os.path.join(tmp, "a.signed.bin")
            open(src, "wb").write(self.image)
            self.assertEqual(sf.main(["--board", "stm32f103ze", "--version", "1.5.3", "--key",
                                      TEST_KEY, src, "-o", dst]), 0)
            self.assertEqual(sf.main(["--verify", "--pub", self.pub.hex(), "--board",
                                      "stm32f103ze", dst]), 0)
            self.assertEqual(sf.main(["--verify", "--pub", self.pub.hex(), "--board",
                                      "stm32f103ze", src]), 1)

    def test_no_private_key_committed_besides_test_key(self):
        for name in os.listdir(KEYS):
            if name.endswith((".pem", ".key", ".hex")):
                self.assertIn("test", name, f"non-test key material in repo: {name}")


if __name__ == "__main__":
    unittest.main()

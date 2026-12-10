#!/usr/bin/env python3
"""Append a signature trailer to a firmware image for OTA.

Output = image || 128-byte trailer (little-endian):

  off  len  field
    0    8  magic      b"ARCFWSG1"
    8    4  version    uint32, MAJOR*1000000 + MINOR*1000 + PATCH
   12   16  board      target id, NUL padded (stm32f103ze / esp32 / esp32s3 ...)
   28    4  imageLen   len(image)
   32   32  sha256     SHA-256(image)
   64   64  signature  ECDSA-P256 raw r||s over SHA-256(trailer[0:64])

The device verifies with kFirmwarePub (FirmwareKey.hpp) — never kCompanyPub — before it switches
the boot partition, and refuses versions not newer than the running firmware.

The private key is NEVER stored in this repository. It is read from
  --key FILE              PEM (PKCS#8 / SEC1) or 64-hex raw scalar file, or
  $FW_SIGNING_KEY_HEX     64-hex raw scalar, or
  $FW_SIGNING_KEY_FILE    path to one of the above.
tools/keys/test_firmware_signing_key.pem is a TEST key for unit tests only; devices
do not trust it.

Usage:
  sign_firmware.py --board stm32f103ze --version 1.2.8 arcana-embedded-f103.bin -o firmware.signed.bin
  sign_firmware.py --verify --pub HEX128 --board stm32f103ze firmware.signed.bin
"""
import argparse
import hashlib
import os
import struct
import sys

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import (
    Prehashed, decode_dss_signature, encode_dss_signature)

MAGIC = b"ARCFWSG1"
TRAILER = 128
SIGNED = 64
BOARD_LEN = 16


def parse_version(s: str) -> int:
    parts = s.strip().lstrip("v").split(".")
    if len(parts) != 3 or not all(p.isdigit() and int(p) <= 999 for p in parts):
        raise ValueError(f"version must be MAJOR.MINOR.PATCH (each 0-999): {s!r}")
    a, b, c = (int(p) for p in parts)
    v = a * 1000000 + b * 1000 + c
    if v == 0:
        raise ValueError("version 0.0.0 is not allowed")
    return v


def load_private_key(key_arg):
    material = None
    if key_arg:
        material = open(key_arg, "rb").read()
    elif os.environ.get("FW_SIGNING_KEY_HEX"):
        material = os.environ["FW_SIGNING_KEY_HEX"].encode()
    elif os.environ.get("FW_SIGNING_KEY_FILE"):
        material = open(os.environ["FW_SIGNING_KEY_FILE"], "rb").read()
    else:
        sys.exit("no signing key: pass --key or set FW_SIGNING_KEY_HEX / FW_SIGNING_KEY_FILE")
    if b"-----BEGIN" in material:
        key = serialization.load_pem_private_key(material, password=None)
    else:
        key = ec.derive_private_key(int(material.strip().decode(), 16), ec.SECP256R1())
    if not isinstance(key.curve, ec.SECP256R1):
        sys.exit("signing key must be EC P-256")
    return key


def public_raw(key) -> bytes:
    return key.public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)[1:]


def board_field(board: str) -> bytes:
    b = board.encode()
    if not b or len(b) >= BOARD_LEN:
        raise ValueError(f"board id must be 1..{BOARD_LEN - 1} bytes")
    return b.ljust(BOARD_LEN, b"\0")


def build_trailer(image: bytes, version: int, board: str, key) -> bytes:
    head = MAGIC + struct.pack("<I", version) + board_field(board) + \
        struct.pack("<I", len(image)) + hashlib.sha256(image).digest()
    assert len(head) == SIGNED
    der = key.sign(hashlib.sha256(head).digest(), ec.ECDSA(Prehashed(hashes.SHA256())))
    r, s = decode_dss_signature(der)
    return head + r.to_bytes(32, "big") + s.to_bytes(32, "big")


def sign(image: bytes, version: int, board: str, key) -> bytes:
    if image[-TRAILER:-TRAILER + 8] == MAGIC:
        raise ValueError("image already carries a signature trailer")
    return image + build_trailer(image, version, board, key)


def verify(blob: bytes, pub_raw: bytes, board: str):
    """Return (version, image) or raise ValueError — mirrors the device check."""
    if len(blob) <= TRAILER:
        raise ValueError("too short")
    image, t = blob[:-TRAILER], blob[-TRAILER:]
    if t[:8] != MAGIC:
        raise ValueError("no signature trailer")
    version, = struct.unpack("<I", t[8:12])
    if t[12:28] != board_field(board):
        raise ValueError("board mismatch")
    if struct.unpack("<I", t[28:32])[0] != len(image):
        raise ValueError("length mismatch")
    pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b"\x04" + pub_raw)
    der = encode_dss_signature(int.from_bytes(t[64:96], "big"), int.from_bytes(t[96:128], "big"))
    try:
        pub.verify(der, hashlib.sha256(t[:SIGNED]).digest(), ec.ECDSA(Prehashed(hashes.SHA256())))
    except Exception as e:  # cryptography raises InvalidSignature
        raise ValueError("bad signature") from e
    if hashlib.sha256(image).digest() != t[32:64]:
        raise ValueError("hash mismatch")
    return version, image


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image")
    ap.add_argument("-o", "--output")
    ap.add_argument("--board", required=True)
    ap.add_argument("--version", help="MAJOR.MINOR.PATCH of the image being signed")
    ap.add_argument("--key", help="private key file (PEM or hex); else env vars")
    ap.add_argument("--verify", action="store_true", help="verify a signed image instead")
    ap.add_argument("--pub", help="raw x||y public key hex (128 chars) for --verify")
    ap.add_argument("--print-pub", action="store_true", help="print the signing key's public x||y and exit")
    a = ap.parse_args(argv)

    if a.print_pub:
        print(public_raw(load_private_key(a.key)).hex())
        return 0
    blob = open(a.image, "rb").read()
    if a.verify:
        if not a.pub:
            ap.error("--verify needs --pub")
        try:
            version, image = verify(blob, bytes.fromhex(a.pub), a.board)
        except ValueError as e:
            print(f"REJECT: {e}", file=sys.stderr)
            return 1
        print(f"OK version={version} image_len={len(image)}")
        return 0
    if not a.version or not a.output:
        ap.error("signing needs --version and -o")
    out = sign(blob, parse_version(a.version), a.board, load_private_key(a.key))
    with open(a.output, "wb") as f:
        f.write(out)
    print(f"signed {a.image} -> {a.output} ({len(blob)} + {TRAILER} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

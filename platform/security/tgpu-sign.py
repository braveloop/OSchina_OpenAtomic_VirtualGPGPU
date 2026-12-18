#!/usr/bin/env python3
"""Provision simulated OTP and sign both flash slots with a delegated P-384 key."""
import argparse
import hashlib
import os
from pathlib import Path
import struct

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils

parser = argparse.ArgumentParser()
parser.add_argument("--lifecycle", choices=["dev", "prod"], default="dev")
parser.add_argument("--version", type=int, default=1)
parser.add_argument("--floor", type=int, default=None,
                    help="Explicitly ratchet the development OTP version floor (1-32)")
args = parser.parse_args()
if not 1 <= args.version <= 0xffffffff:
    parser.error("invalid image version")
def private_key(path):
    if not path.exists():
        with path.open("xb") as f:
            os.fchmod(f.fileno(), 0o600)
            f.write(ec.generate_private_key(ec.SECP384R1()).private_bytes(
                serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                serialization.NoEncryption()))
    key = serialization.load_pem_private_key(path.read_bytes(), None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(key.curve, ec.SECP384R1):
        parser.error("P-384 key required")
    return key


def public(key):
    return key.public_key().public_bytes(serialization.Encoding.X962,
                                         serialization.PublicFormat.UncompressedPoint)


def signature(key, payload):
    r, s = utils.decode_dss_signature(key.sign(payload, ec.ECDSA(hashes.SHA384())))
    return r.to_bytes(48, "big") + s.to_bytes(48, "big")


# Root key only needed for the first delegation. Keep it offline afterwards.
delegation = Path("keys/boot.cert")
if delegation.exists() and not Path("keys/boot.key").exists():
    parser.error("missing delegated signing key")
key = private_key(Path("keys/boot.key"))
pub = public(key)
if not delegation.exists():
    if Path("otp.bin").exists() and not Path("keys/root.key").exists():
        parser.error("cannot re-provision without the pinned root")
    root = private_key(Path("keys/root.key"))
    delegation.write_bytes(public(root) + signature(root, pub))
cert = delegation.read_bytes()
if len(cert) != 193:
    parser.error("invalid delegation length")
issuer = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP384R1(), cert[:97])
issuer.verify(utils.encode_dss_signature(int.from_bytes(cert[97:145], "big"),
              int.from_bytes(cert[145:], "big")), pub, ec.ECDSA(hashes.SHA384()))

def digest(data):
    return hashlib.sha384(data).digest()

fw = digest(Path("kernel/certs/tgpu.der").read_bytes())
otp = Path("otp.bin")
old = otp.read_bytes() if otp.exists() else bytes(4096)
if len(old) != 4096:
    parser.error("invalid OTP image")
mask, = struct.unpack_from("<I", old, 56)
floor = args.floor if args.floor is not None else max(1, mask.bit_length())
if not 1 <= floor <= min(32, args.version):
    parser.error("OTP floor exceeds signed version or OTP capacity")
prod = args.lifecycle == "prod"
data = struct.pack("<II48sII48s", 0x31504754, 2 if prod else 1, digest(cert[:97]),
                   (1 << floor) - 1, int(prod), fw)
data = data.ljust(4096, b"\0")
if otp.exists() and (old[:56] != data[:56] or old[60:] != data[60:]):
    parser.error("cannot change a provisioned root or firmware key")
if any((a | b) != b for a, b in zip(old, data)):
    parser.error("OTP only permits 0 -> 1")
# Offsets are relative to one 4 MiB redundant NOR bank. Preserve SPL's
# standard signed FIT byte for byte when reassembling bootloader2 and 3.
firmware = Path("firmware.itb").read_bytes()
uboot = Path("uboot/u-boot-nodtb.bin").read_bytes()
if not uboot or firmware.count(uboot) != 1:
    parser.error("firmware.itb must contain one inline U-Boot payload")
cut = firmware.index(uboot)
images = [(0x001000, Path("se.bin").read_bytes()),
          (0x011000, Path("pm.bin").read_bytes()),
          (0x021000, Path("uboot/spl/u-boot-spl.bin").read_bytes()),
          (0x080000, Path("spl.dtb").read_bytes()),
          (0x100000, firmware[:cut]),
          (0x200000, firmware[cut:])]
total = 4 << 20
entries = bytearray()
for (offset, blob), limit in zip(images, [o for o, _ in images[1:]] + [total]):
    if not blob or len(blob) > limit - offset:
        parser.error(f"invalid NOR payload at {offset:#x}")
    entries += struct.pack("<II48s", offset, len(blob), digest(blob))
header = struct.pack("<8sIIII97s7x", b"TGPUGBI2", 2, args.version, len(images), total, pub)
header += entries + fw
assert len(header) == 512
with Path("flash.new").open("wb") as f:
    f.truncate(32 << 20)
    for slot in (0x40000, 0x440000):
        f.seek(slot)
        f.write((header + signature(key, header) + cert).ljust(4096, b"\0"))
        for offset, blob in images:
            f.seek(slot + offset)
            f.write(blob)
Path("flash.new").replace("flash.bin")
if old != data:
    Path("otp.new").write_bytes(data)
    Path("otp.new").replace(otp)
print(f"GBI v2 signed, image version {args.version}, OTP floor {floor}")

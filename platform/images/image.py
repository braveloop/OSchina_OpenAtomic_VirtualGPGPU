#!/usr/bin/env python3
"""Build the RV64 boot disk. All sizes in the GPT contract are MiB."""
import argparse
import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import zlib

M = 1 << 20
DISK = Path("nvme.img")
PAIRS = dict(s2=4, boot=64, init_boot=16, vendor_boot=16, dtbo=2, vbmeta=1)
LOGICAL = dict(system=32, vendor=16, product=8)
SUPER = 207
SLOTS = "ab"


def avb(*args):
    subprocess.run([sys.executable, "avbtool.py", *map(str, args)], check=True)


def place(src, start, capacity):
    if Path(src).stat().st_size > capacity * M:
        raise ValueError(f"{src} exceeds {capacity} MiB")
    with DISK.open("r+b") as dst, open(src, "rb") as data:
        dst.seek(start * M)
        shutil.copyfileobj(data, dst)


def metadata():
    # Two complete sectors. Unused bytes are included in the CRC.
    for seq in (0, 1):
        raw = struct.pack("<4I8B", 0x32425454, seq, 0, 0,
                          15, 1, 0, 7, 14, 1, 0, 7).ljust(508, b"\0")
        yield raw + struct.pack("<I", zlib.crc32(raw))


def disk():
    parts = [(f"{name}_{s}", n) for name, n in PAIRS.items() for s in SLOTS]
    parts.extend([("super", 8192), ("userdata", 7968), ("misc", 16)])
    assert sum(n for _, n in parts[:-3]) + 1 == SUPER
    assert sum(n for _, n in parts) == 16382
    with DISK.open("wb") as f:
        f.truncate(16 << 30)
    spec = "".join(f"size={size}MiB, name={name}\n" for name, size in parts)
    subprocess.run(["sfdisk", "--no-reread", "--no-tell-kernel", DISK],
                   check=True, input="label: gpt\n" + spec, text=True)
    Path("misc.init").write_bytes(b"".join(metadata()))
    place("misc.init", 16367, 16)


def sha(data):
    return hashlib.sha256(data).digest()


def super_image(version):
    # LP v10.0, one physical block device, two metadata slots, one extent
    # per partition. Pin the header+tables in the AVB-protected vendor_boot.
    p, e = bytearray(), bytearray()
    for i, (name, size) in enumerate(LOGICAL.items()):
        img = Path(name + ".img")
        with img.open("wb") as f:
            f.truncate(size * M)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", "-O", "^has_journal",
                        "-d", name + ".dir", img], check=True)
        avb("add_hashtree_footer", "--image", img, "--partition_name", name,
            "--hash_algorithm", "sha256", "--salt", "", "--do_not_generate_fec",
            "--partition_size", (size + 2) * M, "--rollback_index", version)
        for j, suffix in enumerate(SLOTS):
            start = 1 + j * 4096 + i * 64
            place(img, SUPER + start, size + 2)
            p.extend(struct.pack("<36sIIII", f"{name}_{suffix}".encode(), 1,
                                 len(e) // 24, 1, 0))
            e.extend(struct.pack("<QIQI", (size + 2) * 2048, 0, start * 2048, 0))
    group = struct.pack("<36sIQ", b"default", 0, 0)
    block = struct.pack("<QIIQ36sI", 2048, M, 0, 8192 * M, b"super", 0)
    tables = bytearray()
    descriptors = bytearray()
    for data, width in ((p, 52), (e, 24), (group, 48), (block, 64)):
        descriptors.extend(struct.pack("<III", len(tables), len(data)//width, width))
        tables.extend(data)
    geometry = bytearray(struct.pack("<II32sIII", 0x616c4467, 52, b"", 4096, 2, 4096))
    geometry[8:40] = sha(geometry)
    header = bytearray(struct.pack("<IHHI32sI32s", 0x414c5030, 10, 0, 128, b"",
                                   len(tables), sha(tables)) + descriptors)
    header[12:44] = sha(header)
    page = (header + tables).ljust(4096, b"\0")
    Path("lp.sha256").write_bytes(sha(page))
    with DISK.open("r+b") as f:
        f.seek(SUPER * M + 4096)
        f.write(geometry.ljust(4096, b"\0") * 2 + page * 4)


def pages(data):
    return data + bytes(-len(data) % 4096)


def boot_v4(kernel, ramdisk, cmdline=b""):
    header = struct.pack("<8s9I1536sI", b"ANDROID!", len(kernel), len(ramdisk),
                         0, 1584, 0, 0, 0, 0, 4, cmdline, 0)
    return pages(header) + pages(kernel) + pages(ramdisk)


def images(version):
    for name in ("avb", "bootavb"):
        key = Path("keys") / (name + ".key")
        if not key.exists():
            subprocess.run(["openssl", "genrsa", "-out", key, "2048"], check=True)
        avb("extract_public_key", "--key", key, "--output", name + ".pub")
    kernel = Path("kernel/arch/riscv/boot/Image").read_bytes()
    Path("boot.img").write_bytes(boot_v4(kernel, b"", b"console=ttyS0,115200 earlycon=sbi"))
    Path("init_boot.img").write_bytes(boot_v4(b"", Path("initrd.gz").read_bytes()))
    rd = Path("vendor.gz").read_bytes()
    cfg = b'androidboot.hardware = "tgpu-virt"\n'
    # vendor_boot v4 with one platform fragment. This board carries its
    # complete DTB in the dtbo partition instead of a base DT + overlays.
    header = struct.pack("<8s5I2048sI16sIIQIIII", b"VNDRBOOT", 4, 4096, 0, 0, len(rd),
                         b"iommu.passthrough=0 iommu.strict=1 panic=-1", 0, b"tgpu",
                         2128, 0, 0, 108, 1, 108, len(cfg))
    entry = struct.pack("<III32s64s", len(rd), 0, 1, b"platform", b"")
    Path("vendor_boot.img").write_bytes(pages(header) + pages(rd) + pages(entry) + pages(cfg))
    shutil.copyfile("virt.dtb", "dtbo.img")
    common = ["--algorithm", "SHA256_RSA2048", "--rollback_index", version]
    avb("add_hash_footer", "--image", "boot.img", "--partition_name", "boot",
        "--partition_size", PAIRS["boot"] * M, "--salt", "", "--key", "keys/bootavb.key",
        *common)
    desc = []
    for name in ("init_boot", "vendor_boot", "dtbo"):
        avb("add_hash_footer", "--image", name + ".img", "--partition_name", name,
            "--partition_size", PAIRS[name] * M, "--salt", "",
            "--do_not_append_vbmeta_image", "--output_vbmeta_image", name + ".desc")
        desc.extend(["--include_descriptors_from_image", name + ".desc"])
    for name in LOGICAL:
        desc.extend(["--include_descriptors_from_image", name + ".img"])
    avb("make_vbmeta_image", "--output", "vbmeta.img", "--key", "keys/avb.key",
        "--chain_partition", "boot:1:bootavb.pub", *common, *desc)
    cert = hashlib.sha384(Path("kernel/certs/tgpu.der").read_bytes()).digest()
    for slot in range(2):
        payload = struct.pack("<8sII48s", b"TGPUS202", version, slot, cert)
        Path("s2.payload").write_bytes(payload + Path("avb.pub").read_bytes() +
                                       Path("s2.bin").read_bytes())
        subprocess.run(["uboot/tools/mkimage", "-f", "s2.its", "-k", "keys",
                        "-K", "control.dtb", "-r", f"s2-{slot}.itb"], check=True)
    start = 1
    for name, length in PAIRS.items():
        for slot in range(2):
            place(f"s2-{slot}.itb" if name == "s2" else name + ".img", start, length)
            start += length


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("phase", choices=["system", "images"])
    ap.add_argument("version", type=int, choices=range(1, 33))
    args = ap.parse_args()
    if args.phase == "system":
        disk()
        super_image(args.version)
    else:
        images(args.version)

#!/usr/bin/env python3
"""Build a header-v2 Android boot image for Xiaomi sm8250 (umi).

Mirrors the existing boot image layout (kernel@0x8000, ramdisk@0x1000000,
page 4096, header v2, no dtb section - DTB comes from the dtbo partition),
but lets you swap the kernel and append debug console to the cmdline.

Usage:
    make_boot_v2.py --kernel Image.gz --ramdisk ramdisk.cpio.gz \\
        --cmdline 'androidboot.hardware=qcom ... console=ttyMSM0,115200n8' \\
        [--os-version 0x...] --output boot.img
"""

import argparse
import struct

PAGE = 4096
KERNEL_ADDR = 0x8000
RAMDISK_ADDR = 0x1000000
TAGS_ADDR = 0x100


def align_up(x, n):
    return (x + n - 1) & ~(n - 1)


def build(kernel_path, ramdisk_path, cmdline, os_version, out_path, dtb_path=None):
    kernel = open(kernel_path, "rb").read()
    ramdisk = open(ramdisk_path, "rb").read()
    dtb = open(dtb_path, "rb").read() if dtb_path else b""
    cmd = cmdline.encode()
    assert len(cmd) < 1000, "cmdline too long"

    # v2 header: 1640 bytes; cmdline occupies 0x40..0x430 (offset 64, size 1008)
    header = bytearray(1640)
    header[0:8] = b"ANDROID!"
    struct.pack_into("<II", header, 8, len(kernel), KERNEL_ADDR)
    struct.pack_into("<II", header, 16, len(ramdisk), RAMDISK_ADDR)
    struct.pack_into("<II", header, 24, 0, 0)          # second: size 0
    struct.pack_into("<I", header, 32, TAGS_ADDR)
    struct.pack_into("<I", header, 36, PAGE)
    struct.pack_into("<I", header, 40, 2)              # header_version = 2
    struct.pack_into("<I", header, 44, os_version)
    header[64:64 + len(cmd)] = cmd
    # v1/v2 header fields stay 0 like the stock image; the bootloader
    # locates the dtb section by scanning for the dtb magic after ramdisk

    out = bytearray()
    out += header
    out += b"\x00" * (PAGE - len(header))
    out += kernel
    out += b"\x00" * (align_up(len(kernel), PAGE) - len(kernel))
    out += ramdisk
    out += b"\x00" * (align_up(len(ramdisk), PAGE) - len(ramdisk))
    if dtb:
        out += dtb
        out += b"\x00" * (align_up(len(dtb), PAGE) - len(dtb))

    with open(out_path, "wb") as f:
        f.write(out)
    print(f"wrote {out_path}: kernel {len(kernel)}B, ramdisk {len(ramdisk)}B, "
          f"dtb {len(dtb)}B, total {len(out)}B")
    print(f"cmdline: {cmdline}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--ramdisk", required=True)
    ap.add_argument("--cmdline", required=True)
    ap.add_argument("--os-version", type=lambda s: int(s, 0), default=0)
    ap.add_argument("--output", required=True)
    ap.add_argument("--dtb", default=None)
    args = ap.parse_args()
    build(args.kernel, args.ramdisk, args.cmdline, args.os_version, args.output, args.dtb)


if __name__ == "__main__":
    main()

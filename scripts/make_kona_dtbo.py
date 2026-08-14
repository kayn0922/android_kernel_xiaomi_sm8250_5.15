#!/usr/bin/env python3
"""Rebuild a Xiaomi SM8250 (kona) dtbo.img in the DTB-table format the ABL expects.

The umi bootloader (Xiaomi ABL / LK) parses the dtbo partition as a big-endian
DTB table with magic 0xd7b7ab1e (same layout as the stock/working dtbo.img;
NOT the raw-dtb content the 5.15 port shipped - a raw dtb makes the ABL fail to
find a matching DTB and the device hangs at the bootloader logo).

Usage:
    make_kona_dtbo.py kona-xiaomi-umi.dtb dtbo.img
    make_kona_dtbo.py dtb1 dtb2 ... dtbo.img   # multi-device tables

Header layout (mirrors the backup dtbo.img from the working device):
    u32 magic = 0xd7b7ab1e (BE)
    u32 total_size        (offset of end of last DTB)
    u32 header_size = 0x20
    u32 entry_size  = 0x20
    u32 entry_count
    u32 entries_offset = 0x20
    u32 0x1000
    u32 0x0
    entries: {u32 dtb_size, u32 dtb_offset} (BE), contiguous, no padding
"""

import struct
import sys

MAGIC = 0xD7B7AB1E
HEADER_SIZE = 0x20
ENTRY_SIZE = 0x20
ENTRIES_OFFSET = 0x20


def build_dtbo(dtb_paths: list[str], out_path: str) -> None:
    dtbs = []
    for p in dtb_paths:
        data = open(p, "rb").read()
        if data[:4] != b"\xd0\x0d\xfe\xed":
            raise SystemExit(f"{p}: not a DTB (bad magic)")
        dtbs.append(data)

    count = len(dtbs)
    data_start = ENTRIES_OFFSET + count * ENTRY_SIZE
    offsets = []
    off = data_start
    for dtb in dtbs:
        offsets.append(off)
        off += len(dtb)
    total_size = off

    header = struct.pack(
        ">IIIIIII", MAGIC, total_size, HEADER_SIZE, ENTRY_SIZE, count,
        ENTRIES_OFFSET, 0x1000)
    header += struct.pack(">I", 0)
    assert len(header) == HEADER_SIZE

    buf = bytearray(header)
    # each table entry is 0x20 bytes: {size, offset} followed by zero padding
    for dtb, off in zip(dtbs, offsets):
        buf += struct.pack(">IIIIIIII", len(dtb), off, 0, 0, 0, 0, 0, 0)
    for dtb in dtbs:
        buf += dtb
    assert len(buf) == total_size

    with open(out_path, "wb") as f:
        f.write(buf)
    print(f"wrote {out_path}: {count} entry(ies), total {total_size} bytes")


def verify(path: str) -> None:
    d = open(path, "rb").read()
    magic, total, hsize, esize, count, eoff = struct.unpack_from(">IIIIII", d, 0)
    assert magic == MAGIC, f"bad magic {magic:#x}"
    assert hsize == HEADER_SIZE and esize == ENTRY_SIZE and eoff == ENTRY_SIZE
    for i in range(count):
        size, off = struct.unpack_from(">II", d, eoff + i * esize)
        assert d[off:off + 4] == b"\xd0\x0d\xfe\xed", f"entry {i}: no DTB magic"
        print(f"entry {i}: offset=0x{off:x} size=0x{size:x}")
    assert total == eoff + count * esize + sum(
        struct.unpack_from(">II", d, eoff + i * esize)[0]
        for i in range(count)), "total_size mismatch"
    print(f"verify OK: {count} entries, total_size=0x{total:x}")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    if sys.argv[1] == "--verify":
        verify(sys.argv[2])
    else:
        build_dtbo(sys.argv[1:-1], sys.argv[-1])
        verify(sys.argv[-1])

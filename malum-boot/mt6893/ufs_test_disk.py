#!/usr/bin/env python3
"""A UFS unit for QEMU, laid out like the handheld's: a GPT whose first partition lies below the first usable block, firmware
partitions full of known data, and one partition of our own type for macOS. Nothing in it comes from a real device.

usage: ufs_test_disk.py create DISK [--nested IMAGE] [--window-mib N] [--scratch]
       ufs_test_disk.py check DISK      everything outside macOS's partition is as created
       ufs_test_disk.py crc DISK LBA:COUNT,...
"""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
import uuid
import zlib
from pathlib import Path

BLOCK = 4096
OUTER = uuid.UUID("E6A24632-D35E-4B1C-AB80-D920F695FDF8")
BASIC = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
WINDOW_ID = uuid.UUID("0A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F9")
FIRST, WINDOW, BEHIND = 34, 16384, 16384  # first usable block, macOS's partition, blocks of the partition behind it


def filler(lba: int) -> bytes:
    return (hashlib.sha256(struct.pack("<Q", lba)).digest() * (BLOCK // 32))


def layout(size: int) -> tuple[int, int, list[tuple[str, uuid.UUID, uuid.UUID, int, int]]]:
    blocks = size // BLOCK
    last = blocks - 9 - BEHIND
    parts = [("misc", BASIC, uuid.UUID(int=1), 8, 135), ("firmware", BASIC, uuid.UUID(int=2), 136, WINDOW - 1),
             ("macos", OUTER, WINDOW_ID, WINDOW, last), ("userdata", BASIC, uuid.UUID(int=3), last + 1, blocks - 9)]
    return blocks, last, parts


def tables(blocks: int, parts: list, name: str) -> tuple[bytes, bytes]:
    table = b"".join(struct.pack("<16s16sQQQ72s", t.bytes_le, i.bytes_le, a, b, 0,
                                 (name if n == "macos" else n).encode("utf-16-le")) for n, t, i, a, b in parts).ljust(16384, b"\0")

    def header(here: int, other: int, at: int) -> bytes:
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, here, other, FIRST, blocks - 9, bytes(16), at,
                        128, 128, zlib.crc32(table))
        return (h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]).ljust(BLOCK, b"\0")
    mbr = bytes(446) + struct.pack("<B3sB3sII", 0, b"", 0xEE, b"", 1, min(blocks - 1, 0xFFFFFFFF)) + bytes(48) + b"\x55\xaa"
    return mbr.ljust(BLOCK, b"\0") + header(1, blocks - 1, 2) + table, table + bytes(3 * BLOCK) + header(blocks - 1, 1, blocks - 8)


def outside(blocks: int, last: int) -> list[range]:
    """Blocks that hold filler: all partitions but macOS's."""
    return [range(8, WINDOW), range(last + 1, blocks - 8)]


def copy_sparse(src: Path, dst, at: int) -> None:
    with src.open("rb") as f:
        fd, end, pos = f.fileno(), os.fstat(f.fileno()).st_size, 0
        while pos < end:
            try:
                pos = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                break
            hole = os.lseek(fd, pos, os.SEEK_HOLE)
            while pos < hole:
                data = os.pread(fd, min(hole - pos, 8 << 20), pos)
                os.pwrite(dst.fileno(), data, at + pos)
                pos += len(data)


def create(a: argparse.Namespace) -> None:
    window = max(a.window_mib << 20, a.nested.stat().st_size if a.nested else 0)
    size = (WINDOW + BEHIND + 9) * BLOCK + (window + (4 << 20) - 1) // (4 << 20) * (4 << 20)
    blocks, last, parts = layout(size)
    with a.disk.open("w+b") as f:
        f.truncate(size)
        start, end = tables(blocks, parts, "MALUM-SCRATCH" if a.scratch else "macos")
        os.pwrite(f.fileno(), start, 0)
        os.pwrite(f.fileno(), end, (blocks - 8) * BLOCK)
        for r in outside(blocks, last):
            os.pwrite(f.fileno(), b"".join(map(filler, r)), r.start * BLOCK)
        if a.nested:
            copy_sparse(a.nested, f, WINDOW * BLOCK)
    print(f"{a.disk}: {blocks} blocks, macOS's partition {WINDOW}..{last}, GUID {WINDOW_ID}")


def check(a: argparse.Namespace) -> None:
    blocks, last, parts = layout(a.disk.stat().st_size)
    bad = []
    with a.disk.open("rb") as f:
        names = {name: tables(blocks, parts, name) for name in ("macos", "MALUM-SCRATCH")}
        ends = os.pread(f.fileno(), 6 * BLOCK, 0), os.pread(f.fileno(), 8 * BLOCK, (blocks - 8) * BLOCK)
        if ends not in names.values() or any(os.pread(f.fileno(), 2 * BLOCK, 6 * BLOCK)):
            bad.append("the tables")
        for r in outside(blocks, last):
            data = os.pread(f.fileno(), len(r) * BLOCK, r.start * BLOCK)
            bad += [str(lba) for lba in r if data[(lba - r.start) * BLOCK:(lba - r.start + 1) * BLOCK] != filler(lba)]
    if bad:
        sys.exit(f"CHANGED OUTSIDE THE WINDOW: {len(bad)}: {', '.join(bad[:10])}")
    print(f"OK: all {blocks - (last - WINDOW + 1)} blocks outside the window are unchanged")


def crc(a: argparse.Namespace) -> None:
    with a.disk.open("rb") as f:
        for item in a.ranges.split(","):
            lba, count = map(int, item.split(":"))
            value = 0
            for at in range(lba, lba + count, 2048):
                value = zlib.crc32(os.pread(f.fileno(), min(2048, lba + count - at) * BLOCK, at * BLOCK), value)
            print(f"{lba}:{count} CRC-32 {value:#010x}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(required=True)
    for name, run in (("create", create), ("check", check), ("crc", crc)):
        p = sub.add_parser(name)
        p.set_defaults(run=run)
        p.add_argument("disk", type=Path)
        if name == "crc":
            p.add_argument("ranges")
        if name == "create":
            p.add_argument("--nested", type=Path)
            p.add_argument("--window-mib", type=int, default=64)
            p.add_argument("--scratch", action="store_true", help="name the partition MALUM-SCRATCH, for the write test")
    a = ap.parse_args()
    a.run(a)


if __name__ == "__main__":
    main()

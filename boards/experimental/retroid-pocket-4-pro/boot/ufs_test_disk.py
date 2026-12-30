#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A UFS unit for QEMU, laid out like the handheld's: a GPT whose first partition lies below the first usable block, firmware
partitions full of known data, and one partition of our own type for macOS. Nothing in it comes from a real device.

usage: ufs_test_disk.py create DISK [--nested IMAGE] [--window-mib N] [--scratch | --userdata]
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
USERDATA_BLOCKS = 31240192  # --userdata: the device's unit, for the build that writes to userdata (drivers/experimental/mt6893/ufs_userdata.hpp)
USERDATA = range(1927168, 31230976)
FIRST, WINDOW, BEHIND = 34, 16384, 16384  # first usable block, macOS's partition, blocks of the partition behind it


def filler(lba: int) -> bytes:
    return (hashlib.sha256(struct.pack("<Q", lba)).digest() * (BLOCK // 32))


def userdata_parts() -> list[tuple[str, uuid.UUID, uuid.UUID, int, int]]:
    """60 partitions; the places of the last four are the device's."""
    parts = [("misc", 8, 135), ("firmware2", 136, 12287)]
    parts += [(f"firmware{i}", (i - 1) * 6144, 354303 if i == 56 else i * 6144 - 1) for i in range(3, 57)]
    parts += [("super", 354304, 1927167), ("userdata", 1927168, 31231991), ("mrdump", 31231992, 31236087),
              ("flashinfo", 31236088, 31240183)]
    return [(n, BASIC, WINDOW_ID if n == "userdata" else uuid.UUID(int=i), a, b) for i, (n, a, b) in enumerate(parts, 1)]


def layout(size: int) -> tuple[int, int, list[tuple[str, uuid.UUID, uuid.UUID, int, int]]]:
    blocks = size // BLOCK
    if blocks == USERDATA_BLOCKS:
        return blocks, USERDATA[-1], userdata_parts()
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
    """Blocks that hold filler: all partitions but macOS's. On the large unit the ends of each, and all that userdata leaves free;
    check() wants zeros in the rest."""
    if blocks == USERDATA_BLOCKS:
        ends = [r for n, _, _, a, b in userdata_parts() if n != "userdata" for r in (range(a, min(a + 64, b + 1)), range(max(b - 63, a), b + 1))]
        return [*ends, range(last + 1, 31231992)]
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


def written(fd: int, span: range) -> list[int]:
    """The blocks of a sparse file in this range that are not zero."""
    out, at, end = [], span.start * BLOCK, span.stop * BLOCK
    while at < end:
        try:
            at = os.lseek(fd, at, os.SEEK_DATA)
        except OSError:
            break
        at = at // BLOCK * BLOCK
        while at < end and (data := os.pread(fd, BLOCK, at)):
            if any(data):
                out.append(at // BLOCK)
            at += BLOCK
            if at % (1 << 20) == 0:
                break
    return out


def create(a: argparse.Namespace) -> None:
    window = max(a.window_mib << 20, a.nested.stat().st_size if a.nested else 0)
    size = USERDATA_BLOCKS * BLOCK if a.userdata else (WINDOW + BEHIND + 9) * BLOCK + (window + (4 << 20) - 1) // (4 << 20) * (4 << 20)
    blocks, last, parts = layout(size)
    first = USERDATA[0] if a.userdata else WINDOW
    if a.nested and a.nested.stat().st_size > (last - first + 1) * BLOCK:
        raise SystemExit("the nested disk does not fit")
    with a.disk.open("w+b") as f:
        f.truncate(size)
        start, end = tables(blocks, parts, "MALUM-SCRATCH" if a.scratch else "macos")
        os.pwrite(f.fileno(), start, 0)
        os.pwrite(f.fileno(), end, (blocks - 8) * BLOCK)
        for r in outside(blocks, last):
            os.pwrite(f.fileno(), b"".join(map(filler, r)), r.start * BLOCK)
        if a.nested:
            copy_sparse(a.nested, f, first * BLOCK)
    print(f"{a.disk}: {blocks} blocks, macOS's partition {first}..{last}, GUID {WINDOW_ID}")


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
        first = USERDATA[0] if blocks == USERDATA_BLOCKS else WINDOW
        if blocks == USERDATA_BLOCKS:
            filled = {lba for r in outside(blocks, last) for lba in r}
            bad += [str(lba) for span in (range(8, first), range(last + 1, blocks - 8)) for lba in written(f.fileno(), span)
                    if lba not in filled]
    if bad:
        sys.exit(f"CHANGED OUTSIDE THE WINDOW: {len(bad)}: {', '.join(bad[:10])}")
    print(f"OK: all {blocks - (last - first + 1)} blocks outside the window are unchanged")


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
            p.add_argument("--userdata", action="store_true", help="the device's size and table, for the --ufs-userdata build")
            p.add_argument("--scratch", action="store_true", help="name the partition MALUM-SCRATCH, for the write test")
    a = ap.parse_args()
    a.run(a)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Power cuts for a disk that QEMU's blklogwrites driver logged: what macOS would find after a reset at a random moment.

The device keeps what it stored before the last finished flush, and what a write with forced unit access stored. Of later
writes any part can be missing, block by block. So for each cut: the disk as it was before the run, all writes up to the last
flush, then a random choice of the 4096-byte blocks written after it.

usage: ufs_power_cut.py list LOG
       ufs_power_cut.py cut LOG BASE OUT --seed N [--at ENTRY]     OUT becomes a copy-on-write clone of BASE, then changes
"""
from __future__ import annotations

import argparse
import os
import random
import struct
import subprocess
import sys
from pathlib import Path

MAGIC, SECTOR = 0x6A736677736872, 4096  # Linux's dm-log-writes format, which QEMU writes
FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8


def entries(log: Path) -> list[tuple[int, int, int, int]]:
    """(flags, first byte, length, where its data lies in the log)"""
    out = []
    with log.open("rb") as f:
        magic, _version, count, sector = struct.unpack("<QQQI", f.read(28))
        if magic != MAGIC or sector != SECTOR:
            raise SystemExit("not a log with 4096-byte sectors")
        end, at = f.seek(0, 2), SECTOR
        while at + SECTOR <= end and (len(out) < count or count == 0):
            f.seek(at)
            where, sectors, flags, _data = struct.unpack("<QQQQ", f.read(32))
            if flags & DISCARD:
                raise SystemExit("the driver sent a discard")
            at += SECTOR
            if at + sectors * SECTOR > end:
                break
            out.append((flags, where * SECTOR, sectors * SECTOR, at))
            at += sectors * SECTOR
    return out


def cut(a: argparse.Namespace) -> None:
    log, rnd = entries(a.log), random.Random(a.seed)
    at = a.at if a.at is not None else rnd.randrange(1, len(log))
    flushes = [-1, *(i for i in range(at) if log[i][0] & FLUSH)]
    last = flushes[max(-1 - a.ignore_flushes, -len(flushes))]
    a.out.unlink(missing_ok=True)
    subprocess.run(["cp", "-c", str(a.base), str(a.out)], check=True)
    kept = lost = 0
    with a.log.open("rb") as f, a.out.open("r+b") as disk:
        for i, (flags, where, length, data) in enumerate(log[:at]):
            for block in range(0, length, SECTOR):
                if i > last and not flags & FUA and rnd.random() < 0.5:
                    lost += 1
                    continue
                kept += i > last
                os.pwrite(disk.fileno(), os.pread(f.fileno(), SECTOR, data + block), where + block)
    print(f"seed {a.seed}: cut at entry {at} of {len(log)}, last flush {last}; after it {kept} blocks kept, {lost} lost")


def show(a: argparse.Namespace) -> None:
    log = entries(a.log)
    flushes = [i for i, e in enumerate(log) if e[0] & FLUSH]
    gaps = [b - x for x, b in zip([-1, *flushes], flushes)]
    print(f"{len(log)} entries: {sum(e[2] for e in log) >> 20} MiB written, {len(flushes)} flushes, "
          f"{sum(1 for e in log if e[0] & FUA)} with FUA, up to {max(gaps, default=0)} writes between flushes")
    ends = [e[1] + e[2] for e in log if e[2]]
    print(f"blocks {min(e[1] for e in log if e[2]) // SECTOR} to {max(ends) // SECTOR - 1}" if ends else "no writes")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(required=True)
    p = sub.add_parser("list")
    p.set_defaults(run=show)
    p.add_argument("log", type=Path)
    p = sub.add_parser("cut")
    p.set_defaults(run=cut)
    for name in ("log", "base", "out"):
        p.add_argument(name, type=Path)
    p.add_argument("--seed", type=int, required=True)
    p.add_argument("--at", type=int)
    p.add_argument("--ignore-flushes", type=int, default=0, metavar="N",
                   help="a device that did not do the last N flushes: the check that follows has to notice")
    a = ap.parse_args()
    a.run(a)


if __name__ == "__main__":
    sys.exit(main())

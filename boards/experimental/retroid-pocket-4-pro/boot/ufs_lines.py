#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""ufs_lines.py LOG: the UFS driver's lines from a log of read_log.py, for an image with malum_ufs_log=1. The memory that the
log was in turns over single bits at a reset. Each line is there up to four times with a number and a CRC-32
(drivers/experimental/mt6893/ufs_journal.hpp). Prints every line of which a copy is good, or has one wrong bit, which the CRC-32 finds.
Exit code 1 if a number is missing: then the log does not show everything."""
from __future__ import annotations

import re
import sys
import zlib

LINE = re.compile(rb"(\d{3} .*) ~([0-9a-f]{8})", re.S)


def good(line: bytes) -> tuple[int, str] | None:
    m = LINE.fullmatch(line)
    if m and zlib.crc32(m[1]) == int(m[2], 16):
        return int(m[1][:3]), m[1][4:].decode("latin1")
    return None


def repaired(line: bytes) -> tuple[int, str] | None:
    for i, byte in enumerate(line):
        for bit in range(8):
            if found := good(line[:i] + bytes((byte ^ 1 << bit,)) + line[i + 1:]):
                return found
    return None


def lines(log: bytes) -> dict[int, tuple[str, int, int]]:
    """By number: the text, how many copies are good, and how many are after one bit was turned back."""
    found: dict[int, list] = {}
    for raw in log.splitlines():
        # The mark may be damaged as well: what matters is the end.
        if len(raw) < 18 or sum((a ^ b).bit_count() for a, b in zip(raw, b"[U] ")) > 2:
            continue
        body = raw[4:]
        whole = good(body)
        if hit := whole or repaired(body):
            entry = found.setdefault(hit[0], [hit[1], 0, 0])
            if entry[0] != hit[1]:
                raise ValueError(f"two different lines {hit[0]}: is this the log of one run?")
            entry[1 if whole else 2] += 1
    return {n: tuple(v) for n, v in sorted(found.items())}


def main() -> int:
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with open(sys.argv[1], encoding="utf-8") as f:  # read_log.py prints the bytes as Latin-1 characters
        found = lines(f.read().encode("latin1", "replace"))
    if not found:
        sys.exit("no lines with a checksum in this log")
    for n, (text, whole, fixed) in found.items():
        print(f"{n:03} [{whole} good, {fixed} repaired] {text}")
    missing = sorted(set(range(max(found) + 1)) - set(found))
    print(f"--- {len(found)} lines" + (f", MISSING: {missing}" if missing else ", none missing before the last one"))
    return bool(missing)


if __name__ == "__main__":
    sys.exit(main())

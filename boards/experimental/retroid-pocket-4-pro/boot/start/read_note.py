#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Print what the first stage wrote down at the last start, with the registers of a --record build. In Linux on the device, as root."""
import mmap
import os
import struct
import sys

NOTE_PA, NOTE_SIZE, TEXT = 0x2000FC000, 0x4000, 0x20  # stage1.c
MAGIC, RUNS = 0x4547415453383654, 0x534E5552454741


def text(page: bytes) -> str:
    magic, runs, count = struct.unpack_from("<3Q", page)
    if (magic ^ MAGIC).bit_count() > 4:
        raise SystemExit("the first stage has not run since the power was off")
    state = "it did not come to an end" if (runs ^ RUNS).bit_count() <= 4 else "it came to an end"
    return page[TEXT:TEXT + min(count, NOTE_SIZE - TEXT)].decode("ascii", "replace") + f"--- {state}\n"


def main() -> int:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
    with mmap.mmap(fd, NOTE_SIZE, mmap.MAP_SHARED, mmap.PROT_READ, offset=NOTE_PA) as m:
        page = b"".join(struct.pack("<Q", struct.unpack_from("<Q", m, i)[0]) for i in range(0, NOTE_SIZE, 8))
    sys.stdout.write(text(page))
    return 0


if __name__ == "__main__":
    sys.exit(main())

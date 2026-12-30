#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Print the tables of mt6893_clock24.hpp for a dyld shared cache: the pages of the audio libraries that hold 24000000.0 or
1 / 24000000.0, and the page of libswift_Concurrency that turns a sleep's deadline into ticks. Look at what the libraries of a new macOS version do with these constants before using it."""
from __future__ import annotations

import argparse
import mmap
import struct
from pathlib import Path

PAGE = 0x4000
NONE = 0xFFFF
LIBRARIES = ("AVFAudio", "AudioDSPGraph", "AudioToolbox", "AudioToolboxCore", "CoreAudio", "CoreHaptics", "PHASE",
             "VoiceProcessor", "caulk")
FREQUENCY, RECIPROCAL = struct.pack("<d", 24e6), struct.pack("<d", 1 / 24e6)
MASK = (1 << 64) - 1
# x8 * 3 / 125 into x21, without the branch back that follows
SLEEP = struct.pack("<9I", 0x8B080508, 0xD297CEE9, 0xF2A353E9, 0xF2DBA5E9, 0xF2E0C489, 0x9BC97D09, 0xCB090108, 0x8B480528,
                    0xD346FD15)


def page_hash(page: bytes) -> int:
    h = 0
    for (word,) in struct.iter_unpack("<Q", page):
        h = (h ^ word) * 0x9E3779B97F4A7C15 & MASK
        h ^= h >> 32
    return h


def images(main: bytes | mmap.mmap) -> dict[str, tuple[int, int]]:
    """Name -> address and size of the text segment, from dyld_cache_header.imagesTextOffset and imagesTextCount."""
    offset, count = struct.unpack_from("<2Q", main, 136)
    found = {}
    for i in range(count):
        address, size, path = struct.unpack_from("<Q2I", main, offset + 32 * i + 16)
        name = main[path:main.find(b"\0", path)].decode()
        if name.startswith("/System/Library/") and name.rsplit("/", 1)[1] in LIBRARIES:
            found[name.rsplit("/", 1)[1]] = address, size
    return found


def constants(data: bytes, value: bytes) -> list[int]:
    return [i for i in range(0, len(data) - 7, 8) if data[i:i + 8] == value]


def find(cache: Path) -> list[tuple[str, int, int, int, int]]:
    """(library, file offset of the page, hash, offset of the frequency, of the reciprocal)"""
    main = cache.read_bytes()
    left = images(main)
    if missing := set(LIBRARIES) - set(left):
        raise SystemExit(f"not in {cache}: {', '.join(sorted(missing))}")
    table = []
    for path in sorted(cache.parent.glob(cache.name + ".[0-9]*")):
        with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
            at, count = struct.unpack_from("<2I", m, 16)
            for i in range(count):
                va, size, offset = struct.unpack_from("<3Q", m, at + 32 * i)
                for name, (start, length) in sorted(left.items()):
                    if not va <= start < va + size:
                        continue
                    text = m[offset + start - va:offset + start - va + length]
                    pages: dict[int, list[int]] = {}
                    for kind, value in enumerate((FREQUENCY, RECIPROCAL)):
                        for hit in constants(text, value):
                            where = offset + start - va + hit
                            page = pages.setdefault(where & -PAGE, [NONE, NONE])
                            if page[kind] != NONE:
                                raise SystemExit(f"{name}: two equal constants in one page")
                            page[kind] = where % PAGE
                    table += [(name, page, page_hash(m[page:page + PAGE]), *found) for page, found in pages.items()]
    return table


def find_sleep(cache: Path) -> tuple[int, int, int, int]:
    """(file offset of the page, hash, offset in it of the branch to the calculation, of the calculation)"""
    found = []
    for path in sorted(cache.parent.glob(cache.name + ".[0-9]*")):
        with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
            at = m.find(SLEEP)
            while at >= 0:
                page = at & -PAGE
                text = m[page:page + PAGE]
                branches = [i for i, (word,) in enumerate(struct.iter_unpack("<I", text))  # b.cc to it
                            if word == 0x54000003 | (at - page - 4 * i) // 4 << 5 and 4 * i < at - page]
                if len(branches) == 1:
                    found.append((page, page_hash(text), 4 * branches[0], at - page))
                at = m.find(SLEEP, at + 4)
    if len(found) != 1:
        raise SystemExit(f"{len(found)} places that look like Swift's sleep")
    return found[0]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("cache", type=Path, help="dyld_shared_cache_arm64e, with its other files beside it")
    cache = ap.parse_args().cache
    page, digest, branch, code = find_sleep(cache)
    print(f"kSwiftSleep = {{0x{page:07X}u, 0x{digest:016X}ull, 0x{branch:04X}u, 0x{code:04X}u}}")
    for name, page, digest, frequency, reciprocal in sorted(find(cache)):
        places = ", ".join("kNone" if x == NONE else f"0x{x:04X}u" for x in (frequency, reciprocal))
        print(f"    {{0x{page:07X}u, 0x{digest:016X}ull, {places}}}, /* {name} */")


if __name__ == "__main__":
    main()

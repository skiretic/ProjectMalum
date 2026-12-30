#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Print drivers/experimental/mt6893/mt6893_clock24_code.hpp for a dyld shared cache and programs of the same macOS: the instructions in the
audio libraries that hold the 24 MHz timer as numbers. Three forms, made by the compiler:

  ticks * 125 / 3      mov wR, #125; mul and umulh with xR; mov w2, #3; mov x3, #0; bl __udivti3
  nanoseconds * 3/125  mov wR, #3; umulh x1 with xR; add x0, xN, xN, lsl #1; mov w2, #125; mov x3, #0; bl __udivti3
  24000000             mov wR, #0x3600; movk wR, #0x16e, lsl #16; add or umull with it
  2400000              the same, 100 ms, only as "now + 100 ms"
  1200, 1200000        50 us and 50 ms, the limits of a real-time thread's computing time: mov wR, #1200; cmp wN, #1200; csel;
                       mov wR, #0x4f80; movk wR, #0x12, lsl #16

It stops at a place that looks like one of the first two and is not understood, or whose constant is used otherwise first."""
from __future__ import annotations

import argparse
import mmap
import struct
from array import array
from pathlib import Path

from find_clock_constants import PAGE, page_hash

# AudioServerDriverTransports_IOA2 has the second form too, with the registers in another order. It is not covered.
LIBRARIES = ("AVFAudio", "AudioDSPGraph", "AudioSession", "AudioSessionServer", "AudioToolbox", "AudioToolboxCore", "CoreAudio",
             "CoreMIDI", "PHASE")
# code_change in mt6893_clock24.hpp
(NUMERATOR, DENOMINATOR, HZ_LOW, HZ_HIGH, TRIPLE_X8, TRIPLE_X9, LEAST_MOV, LEAST_CMP, MOST_LOW, MOST_HIGH, TENTH_LOW,
 TENTH_HIGH) = range(12)
MOVZ, X3_ZERO = 0x52800000, 0xD2800003
CPU_ARM64, ARM64E = 0x0100000C, 2


def movz(word: int) -> tuple[int, int] | None:
    """(register, number) of mov w or x, #number"""
    return (word & 31, word >> 5 & 0xFFFF) if word & 0x7FE00000 == MOVZ else None


def is_mul(word: int, register: int) -> bool:
    """mul or umulh with the register as one of the factors"""
    return word & 0xFFE0FC00 in (0x9B007C00, 0x9BC07C00) and register in (word >> 16 & 31, word >> 5 & 31)


def first_use(text: array, load: int, register: int) -> int | None:
    """The first instruction after `load` that calculates with the register, unless a call may have changed it before"""
    for word in text[load + 1:load + 400]:
        if word >> 26 == 0x25 and register < 19:
            return None
        if word >> 25 & 7 == 5 and register in (word >> 5 & 31, word >> 16 & 31):
            return word
    return None


def product(text: array, load: int, start: int, call: int) -> tuple[int, int, int, bool] | None:
    """The constant that goes with the divisor at `load`: (its index, its register, umulh's index, a mul uses it too)"""
    wanted = 3 if movz(text[load])[1] == 125 else 125
    high = [i for i in range(start, call) if text[i] & 0xFFE0FC1F == 0x9BC07C01]
    if not high:
        return None
    for register in (text[high[-1]] >> 16 & 31, text[high[-1]] >> 5 & 31):
        for i in range(high[-1] - 1, max(-1, high[-1] - 400), -1):
            if (number := movz(text[i])) and number[0] == register:
                if number[1] != wanted:
                    break
                low = any(word & 0xFFE0FC00 == 0x9B007C00 and is_mul(word, register) for word in text[start:call])
                return i, register, high[-1], low
    return None


def changes(text: array) -> dict[int, int]:
    """Index of the instruction -> what it is"""
    found: dict[int, int] = {}
    for load in range(len(text)):
        if text[load] not in (MOVZ | 3 << 5 | 2, MOVZ | 125 << 5 | 2):
            continue
        call = next((i for i in range(load + 1, min(len(text), load + 7)) if text[i] >> 26 == 0x25), None)
        start = max(0, load - 8)
        if call is None or X3_ZERO not in text[max(0, load - 3):call]:
            continue
        known = product(text, load, start, call)
        if known is None:
            continue  # another call with a 3 or a 125
        constant, register, high, low = known
        use = first_use(text, constant, register)
        if use is None or not is_mul(use, register):
            raise SystemExit(f"instruction {constant:#x}: the constant has another use")
        if movz(text[load])[1] == 3:
            if not low:
                raise SystemExit(f"instruction {load:#x}: * 125 / 3 in an unknown form")
            found[constant], found[load] = NUMERATOR, DENOMINATOR
            continue
        triple = [i for i in range(high + 1, call) if text[i] & 0xFFE0FC1F == 0x8B000400
                  and text[i] >> 16 & 31 == text[i] >> 5 & 31]
        if len(triple) != 1 or register not in (8, 9) or low:
            raise SystemExit(f"instruction {load:#x}: * 3 / 125 in an unknown form")
        found[constant], found[load] = DENOMINATOR, NUMERATOR
        found[triple[0]] = TRIPLE_X8 if register == 8 else TRIPLE_X9
    for i in range(len(text) - 1):
        register = text[i] & 31
        if text[i] == MOVZ | 0x3600 << 5 | register and text[i + 1] == 0x72A00000 | 0x16E << 5 | register:
            use = first_use(text, i + 1, register)
            if use is not None and use & 0xFFE0FC00 in (0x8B000000, 0x9BA07C00):
                found[i], found[i + 1] = HZ_LOW, HZ_HIGH
        if text[i] == MOVZ | 0x9F00 << 5 | register and text[i + 1] == 0x72A00000 | 0x24 << 5 | register:
            use = first_use(text, i + 1, register)
            if use is not None and use & 0xFFE0FC00 == 0x8B000000:
                found[i], found[i + 1] = TENTH_LOW, TENTH_HIGH
        if (text[i] == MOVZ | 1200 << 5 | register and text[i + 1] & 0xFFFFFC1F == 0x7100001F | 1200 << 10
                and i + 5 <= len(text) and text[i + 3] & ~31 == MOVZ | 0x4F80 << 5
                and text[i + 4] == 0x72A00000 | 0x12 << 5 | text[i + 3] & 31):
            found.update(zip(range(i, i + 5), (LEAST_MOV, LEAST_CMP, None, MOST_LOW, MOST_HIGH), strict=True))
            del found[i + 2]
    return found


def add_pages(name: str, data: mmap.mmap | bytes, start: int, length: int, table: list) -> None:
    pages: dict[int, list[int]] = {}
    for index, kind in sorted(changes(array("I", data[start:start + (length & ~3)])).items()):
        at = start + 4 * index
        pages.setdefault(at & -PAGE, []).append(at % PAGE // 4 | kind << 12)
    table += [(name, page, page_hash(bytes(data[page:page + PAGE])), words) for page, words in pages.items()]


def find_cache(cache: Path) -> list[tuple[str, int, int, list[int]]]:
    """(library, file offset of the page, hash, instructions)"""
    main = cache.read_bytes()
    offset, count = struct.unpack_from("<2Q", main, 136)
    left = {}
    for i in range(count):
        address, size, path = struct.unpack_from("<Q2I", main, offset + 32 * i + 16)
        name = main[path:main.find(b"\0", path)].decode()
        if name.startswith("/System/Library/") and name.rsplit("/", 1)[1] in LIBRARIES:
            left[name.rsplit("/", 1)[1]] = address, size
    if missing := set(LIBRARIES) - set(left):
        raise SystemExit(f"not in {cache}: {', '.join(sorted(missing))}")
    table: list = []
    for path in sorted(cache.parent.glob(cache.name + ".[0-9]*")):
        with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
            at, count = struct.unpack_from("<2I", m, 16)
            for i in range(count):
                va, size, offset = struct.unpack_from("<3Q", m, at + 32 * i)
                for name, (start, length) in sorted(left.items()):
                    if va <= start < va + size:
                        add_pages(name, m, offset + start - va, length, table)
    return table


def find_program(program: Path) -> list[tuple[str, int, int, list[int]]]:
    """The arm64e part of a universal program. The kernel counts its pages from the start of the file."""
    data = program.read_bytes()
    table: list = []
    for i in range(struct.unpack_from(">I", data, 4)[0] if data[:4] == b"\xCA\xFE\xBA\xBE" else 0):
        cpu, subtype, offset, size, _ = struct.unpack_from(">5I", data, 8 + 20 * i)
        if (cpu, subtype & 0xFFFFFF) == (CPU_ARM64, ARM64E):
            if offset % PAGE:
                raise SystemExit(f"{program}: not on a page's border")
            add_pages(program.name, data, offset, size, table)
    if not table:
        raise SystemExit(f"{program}: nothing found")
    return table


def header(table: list[tuple[str, int, int, list[int]]], version: str) -> str:
    out = [f"""// SPDX-License-Identifier: MIT
#pragma once
/* Written by find_clock_code.py for {version}: the places in Apple's audio code that have the 24 MHz timer in their
 * instructions, as numbers or as the ratio 125 / 3 nanoseconds a tick. mt6893_clock24.hpp uses it. */

#include <stdint.h>

namespace malum::mt6893_clock24 {{

/* The hash is page_hash() of the page as Apple ships it, `first` and `count` are its part of kCodeWords. */
struct code_page {{
    uint32_t file_offset;
    uint64_t hash;
    uint16_t first, count;
}};

/* Bits 0 to 11: the instruction's number in the page, from 12 on: a code_change. */
inline constexpr uint16_t kCodeWords[] = {{"""]
    words = [w for entry in table for w in entry[3]]
    out += ["    " + " ".join(f"0x{w:04X}u," for w in words[i:i + 12]) for i in range(0, len(words), 12)]
    out += ["};", "", "inline constexpr code_page kCodePages[] = {"]
    first = 0
    for name, page, digest, found in table:
        out.append(f"    {{0x{page:07X}u, 0x{digest:016X}ull, {first}u, {len(found)}u}}, /* {name} */")
        first += len(found)
    return "\n".join([*out, "};", "", "} // namespace malum::mt6893_clock24", ""])


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cache", type=Path, help="dyld_shared_cache_arm64e, with its other files beside it")
    ap.add_argument("program", type=Path, nargs="*", help="audiomxd and systemsoundserverd of the same version")
    ap.add_argument("--version", default="macOS 27.3.1 (26C91)")
    a = ap.parse_args()
    table = find_cache(a.cache) + [entry for program in a.program for entry in find_program(program)]
    print(header(sorted(table), a.version), end="")


if __name__ == "__main__":
    main()

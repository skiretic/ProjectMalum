#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The MT6893's memory: what macOS gets, what it must not get, and the code in the kernel that keeps it out."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOOT = ROOT / "boards/experimental/retroid-pocket-4-pro/boot"
sys.path.insert(0, str(BOOT))
import pack  # noqa: E402

# /reserved-memory as the bootloader leaves it, and what Linux and our own drivers set aside.
FIRMWARE = (
    (0x47C80000, 0x80000), (0x48080000, 0x10000), (0x48090000, 0xE0000), (0x48170000, 0x10000), (0x48200000, 0x900000),
    (0x48C00000, 0x200000), (0x48F00000, 0x100000), (0x49000000, 0x100000), (0x5FF00000, 0x80000), (0x77FF0000, 0x10000),
    (0x7CFC0000, 0x3F0000), (0x7D3B0000, 0x1000000), (0x7E3B0000, 0xC4E000), (0x7F000000, 0x400000), (0x7F400000, 0x41000),
    (0x7F500000, 0x100000), (0x7F600000, 0x800000), (0x7FEB0000, 0x100000), (0x7FFBF000, 0x40000), (0x7FFFF000, 0x1000),
    (0x8FB00000, 0x450000), (0x9FB00000, 0x400000), (0xBC000000, 0xF20000), (0xBE0B0000, 0x1D50000), (0xBFE00000, 0x40000),
    (0xBFF80000, 0x80000), (0xFFE60000, 0x190000), (0x13FFFF000, 0x1000), (0x200000000, 0x100000),
)


class TestRam(unittest.TestCase):
    def tearDown(self) -> None:
        pack.use_layout("all")

    def test_pieces(self) -> None:
        for name in pack.LAYOUTS:
            pack.use_layout(name)
            pieces = pack.usable_ram()
            for at, size in pieces:
                self.assertEqual((at % 0x4000, size % 0x4000, size > 0), (0, 0, True))
                for first, length in FIRMWARE:
                    self.assertFalse(at < first + length and first < at + size, f"{name}: {first:#x}")
            self.assertEqual(pieces, sorted(pieces))
            self.assertEqual(pieces[0][0], pack.PHYS_BASE)
            self.assertEqual(sum(pieces[-1]), pack.PHYS_BASE + pack.MEM_SIZE - pack.PANIC_SIZE)
            self.assertLessEqual(pack.PHYS_BASE + pack.MEM_SIZE, sum(pack.DRAM))
            self.assertEqual(pack.PHYS_BASE % (1 << 25), pack.VIRT_BASE % (1 << 25))
        pack.use_layout("small")
        self.assertEqual(len(pack.usable_ram()), 1)

    def test_holes(self) -> None:
        self.assertEqual(pack.HOLES, sorted(pack.HOLES))
        for first, after in pack.HOLES:
            self.assertEqual((first % 0x4000, after % 0x4000, first < after), (0, 0, True))
            self.assertTrue(any(first < a + n and a < after for a, n in FIRMWARE), hex(first))  # none for nothing
        self.assertGreater(sum(size for _, size in pack.usable_ram()), 7.7 * 2**30)

    def test_early_map(self) -> None:
        """What _start maps begins with the block of the kernelcache and ends before the first hole."""
        for name, (_base, _size, end) in pack.LAYOUTS.items():
            pack.use_layout(name)
            blocks = (pack.EARLY_MAP - 0x100000) >> 25
            first = pack.KC_PA & ~0x1FFFFFF
            self.assertEqual(first + (blocks << 25), end)
            self.assertFalse(any(a < end and first < b for a, b in pack.HOLES), name)
            _, top = pack.place_picture(0)
            self.assertLess(top, end)

    def test_outside(self) -> None:
        """The clock's page and the radio's files are neither macOS's memory nor the firmware's."""
        for at, size in ((pack.RTC_PA, pack.RTC_SIZE), (pack.RADIO_PA, pack.RADIO_MAX)):
            self.assertLessEqual(at + size, pack.RAM["RAM_BASE"])
            for first, length in FIRMWARE:
                self.assertFalse(at < first + length and first < at + size, hex(first))
        self.assertLessEqual(pack.RTC_PA + pack.RTC_SIZE, pack.RADIO_PA)

    def test_large_ram_disk(self) -> None:
        with self.assertRaises(SystemExit):
            pack.place_picture(0x16E00000)
        pack.use_layout("small")
        pack.place_picture(0x16E00000)

    def test_in_the_kernel(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            flags = ["-Wall", "-Wextra", "-Werror", "-O1", "-g", f"-I{BOOT}"]
            subprocess.run(["clang", "-std=gnu11", *flags, "-fexceptions", "-c", str(BOOT / "ram.c"), "-o", f"{td}/ram.o"], check=True)
            subprocess.run(["clang++", "-std=c++20", *flags, str(ROOT / "tests" / "mt6893_ram_test.cpp"), f"{td}/ram.o",
                            "-o", f"{td}/ram"], check=True)
            subprocess.run([f"{td}/ram"], check=True)


if __name__ == "__main__":
    unittest.main()

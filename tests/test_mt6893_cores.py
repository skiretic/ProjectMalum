#!/usr/bin/env python3
"""Host tests of the MT6893 port's multi-core code: the choice of a clock, and what reaches the kernelcache."""
from __future__ import annotations

import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BOOT = ROOT / "malum-boot/mt6893"
sys.path[:0] = [str(BOOT), str(ROOT / "malum-xlate")]

import el1_only  # noqa: E402
import pack  # noqa: E402


class TestMt6893Cores(unittest.TestCase):
    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64"), "cores.h holds Arm instructions")
    def test_clock_choice(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "t"
            subprocess.run(["clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all", f"-I{BOOT}", str(ROOT / "tests/mt6893_cores_test.c"), "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc"), "needs the cross compiler")
    def test_code_for_the_kernelcache(self) -> None:
        cave, syms = el1_only.build_cave()
        end = el1_only.CAVE_VA + len(cave)
        for name in ("core_entry", "core_on", "core_main", "wdt_switch"):
            self.assertTrue(el1_only.CAVE_VA <= syms[name] < end, name)
        # A new core runs from physical addresses: page offsets have to be the same as the virtual ones.
        self.assertEqual((pack.KC_PA - pack.KC_VIRT) % 0x4000, 0)
        # Written with the MMU off or as device memory: exclusive or vector accesses would fault.
        first = (syms["core_main"] - el1_only.CAVE_VA) // 4
        for word in struct.unpack_from(f"<{(len(cave) & ~3) // 4 - first}I", cave, first * 4):
            self.assertFalse(word & 0x3F000000 == 0x08000000, f"exclusive access {word:#010x}")

    def test_layout(self) -> None:
        self.assertGreaterEqual(pack.CORES_PA, pack.QEMU_WDT_PA + 0x1000)
        self.assertGreaterEqual(el1_only.CORE_DATA_VA, el1_only.TRACE_RING_VA + 0x3000)
        self.assertEqual(el1_only.CORE_DATA_VA + el1_only.CORE_DATA_SIZE, el1_only.TRACE_RING_VA + pack.TRACE_SIZE)


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of the MT6893 port's multi-core code: the choice of a clock, and what reaches the kernelcache."""
from __future__ import annotations

import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BOOT = ROOT / "boards/experimental/retroid-pocket-4-pro/boot"
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
sys.path[:0] = [str(BOOT)]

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

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc"), "needs the cross compiler")
    def test_answers_to_hvc(self) -> None:
        """Which code of cave.S a PSCI call of the kernel reaches, for the few instructions before it."""
        cave, syms = el1_only.build_cave()

        def reached(call: int) -> tuple[int, int]:
            pc, w1 = syms["el1_hvc"] + 4, 0  # after str x1, [sp, #8]
            for _ in range(40):
                insn = struct.unpack_from("<I", cave, pc - el1_only.CAVE_VA)[0]
                imm, shift = insn >> 5 & 0xFFFF, (insn >> 21 & 3) * 16
                if insn & 0xFF80001F == 0x52800001:  # movz w1
                    w1 = imm << shift
                elif insn & 0xFF80001F == 0x72800001:  # movk w1
                    w1 = w1 & ~(0xFFFF << shift) | imm << shift
                elif insn & 0xFFFF03FF == 0x4A400021:  # eor w1, w1, w0, lsr #n
                    w1 ^= call >> (insn >> 10 & 63)
                elif insn & 0xFFFF03FF == 0x4A000021:  # eor w1, w1, w0
                    w1 ^= call
                elif insn & 0xFFC003FF == 0x51000021:  # sub w1, w1, #n
                    w1 = w1 - (insn >> 10 & 0xFFF) & 0xFFFFFFFF
                elif insn == 0x53017C21:  # lsr w1, w1, #1
                    w1 >>= 1
                elif insn & 0xFF00001F == 0x34000001:  # cbz w1
                    if not w1:
                        return pc + ((insn >> 5 & 0x7FFFF ^ 0x40000) - 0x40000) * 4, 0
                else:
                    return pc, insn
                pc += 4
            self.fail("no end")

        self.assertEqual(reached(0xC4000003)[0], syms["hvc_core_on"])
        for call in (0x84000008, 0x84000009):  # off, reset: first asks for EL3
            self.assertEqual(struct.unpack_from("<I", cave, reached(call)[0] - el1_only.CAVE_VA)[0], 0xD5380401, f"{call:#x}")
        self.assertEqual(reached(0x84000001)[1], 0x92800000)  # any other: x0 = -1

    def test_scheduler_and_driver_agree(self) -> None:
        text = (ROOT / "drivers/experimental/mt6893/mt6893_sched_big.hpp").read_text()
        self.assertIn(f"kWordAt = 0x{el1_only.SCHED_WORD_VA:X}ull, kMovesAt = kWordAt + 8u, kMarkAt = kWordAt + 16u", text)
        self.assertEqual((el1_only.SCHED_MOVES_VA, el1_only.SCHED_MARK_VA), (el1_only.SCHED_WORD_VA + 8, el1_only.SCHED_WORD_VA + 16))
        self.assertIn(f"kMark = 0x{el1_only.SCHED_MARK:x}ull", text)
        self.assertIn("kMissedAt = kWordAt - 64u, kPullsAt = kMissedAt + 8u;", text)
        self.assertEqual(el1_only.SCHED_COUNTS_VA, el1_only.SCHED_WORD_VA - 64)
        self.assertGreaterEqual(el1_only.SCHED_COUNTS_VA, el1_only.CORE_DATA_VA + 6 * 64 + 24)
        self.assertLessEqual(el1_only.SCHED_COUNTS_VA + 16, el1_only.CORE_DATA_VA + 7 * 64)
        # Eight cores with three numbers each, 64 bytes apart, and one address at the end.
        self.assertGreaterEqual(el1_only.SCHED_WORD_VA, el1_only.CORE_DATA_VA + 7 * 64 + 24)
        self.assertLessEqual(el1_only.SCHED_MARK_VA + 8, el1_only.SMP_SYMBOLS["g_cores_va"])

    def test_layout(self) -> None:
        self.assertGreaterEqual(pack.CORES_PA, pack.QEMU_WDT_PA + 0x1000)
        self.assertGreaterEqual(el1_only.CORE_DATA_VA, el1_only.TRACE_RING_VA + 0x3000)
        self.assertEqual(el1_only.CORE_DATA_VA + el1_only.CORE_DATA_SIZE, el1_only.TRACE_RING_VA + pack.TRACE_SIZE)


INJECTED = Path(os.environ.get("MALUM_KC_INJECTED", "build/work/vma2_mt.img"))  # inject_el1_shim.py --mpidr-16bit


class TestBroadcastTlbi(unittest.TestCase):
    """The workaround for Arm's errata 4193791 (A78) and 2441007 (A55)."""

    def test_which_instructions(self) -> None:
        for insn in (0xD508831F, 0xD50883A8, 0xD508811F, 0xD5088228, 0xD5088528, 0xD508931F, 0xD50C831F, 0xD50C8748, 0xD50E831F):
            self.assertTrue(el1_only.is_broadcast_tlbi(insn), hex(insn))
        for insn in (0xD508871F, 0xD5088748, 0xD5088628, 0xD508711F, 0xD50B7A20, 0xD50B7520, 0xD5033B9F, 0xD5380401, 0xD65F03C0):
            self.assertFalse(el1_only.is_broadcast_tlbi(insn), hex(insn))
        self.assertEqual(el1_only.TLBI_VALE1IS_XZR, 0xD5088300 | 5 << 5 | 31)

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc") and INJECTED.is_file(), f"needs aarch64-linux-gnu-gcc and {INJECTED}")
    def test_kernel(self) -> None:
        plain = INJECTED.read_bytes()
        sites = el1_only.broadcast_tlbis(plain)
        lo, hi = el1_only.EXEC_TEXT
        words = struct.unpack_from(f"<{(hi - lo) // 4}I", plain, el1_only.off(lo))
        self.assertEqual(sites, {lo + i * 4: w for i, w in enumerate(words) if el1_only.is_broadcast_tlbi(w)})
        self.assertEqual(len(sites), 21)
        with self.assertRaisesRegex(RuntimeError, "without the second one.*" + ", ".join(hex(va) for va in sites).replace(", ", ".*")):
            el1_only.check_tlbi(plain)
        with tempfile.TemporaryDirectory() as directory:
            kernel = Path(directory) / "single.kc"
            kernel.write_bytes(plain)
            done = subprocess.run([sys.executable, str(Path(pack.__file__)), "--kernel", str(kernel), "--trustcache", str(kernel),
                                   "--root", "system", "--target", "qemu", "--out", str(Path(directory) / "out.img")], capture_output=True, text=True)
            self.assertNotEqual(done.returncode, 0)
            self.assertIn("erratum 4193791", done.stderr)
        for strict in (False, True):
            kc = bytearray(plain)
            self.assertEqual(el1_only.patch(kc, strict=strict)["tlbi"], 21)
            self.assertEqual(el1_only.check_tlbi(kc), 21)

        def word(va: int) -> int:
            return struct.unpack_from("<I", kc, el1_only.off(va))[0]

        broken = []
        for va, insn in sites.items():
            if va in el1_only.LOOP_TLBI:
                self.assertEqual(word(va), insn)
                self.assertLess(va, el1_only.LOOP_EXIT)
                continue
            to = el1_only.branch_target(va, word(va))
            self.assertEqual([word(to), word(to + 4), word(to + 8), el1_only.branch_target(to + 12, word(to + 12))],
                             [insn, el1_only.DSB_ISH, insn, va + 4])
            broken += [(va, insn), (to + 4, 0xD503201F), (to + 8, 0xD503201F), (to + 12, el1_only.enc_b(to + 12, va + 8))]
        end = el1_only.branch_target(el1_only.LOOP_EXIT, word(el1_only.LOOP_EXIT))
        self.assertEqual([word(end), word(end + 4), word(end + 8)], [el1_only.DSB_ISH, el1_only.TLBI_VALE1IS_XZR, el1_only.RET])
        broken += [(el1_only.LOOP_EXIT, el1_only.RET), (end, 0xD503201F), (end + 4, 0xD503201F)]
        more = end + 0x40  # as if a patch or a driver brought one more, of any kind
        broken += [(more, insn) for insn in (0xD508831F, 0xD50883BF, 0xD508811F, 0xD5088228, 0xD508931F)]
        for va, insn in broken:
            with self.subTest(hex(va), insn=hex(insn)):
                kept = word(va)
                struct.pack_into("<I", kc, el1_only.off(va), insn)
                with self.assertRaisesRegex(RuntimeError, "erratum 4193791"):
                    el1_only.check_tlbi(kc)
                struct.pack_into("<I", kc, el1_only.off(va), kept)
        self.assertEqual(el1_only.check_tlbi(kc), 21)

    @unittest.skipUnless(INJECTED.is_file(), f"needs {INJECTED}")
    def test_all_pages_loops_end_at_the_repetition(self) -> None:
        """From each TLBI in a loop, every way out goes through LOOP_EXIT."""
        kc = INJECTED.read_bytes()
        for start in el1_only.LOOP_TLBI:
            todo, seen = [start], set()
            while todo:
                va = todo.pop()
                if va in seen or va == el1_only.LOOP_EXIT:
                    continue
                seen.add(va)
                self.assertTrue(0xFFFFFE000A0BD8DC <= va < el1_only.LOOP_EXIT, hex(va))
                insn = struct.unpack_from("<I", kc, el1_only.off(va))[0]
                self.assertNotEqual(insn & 0xFE000000, 0xD6000000, hex(va))  # no RET, BR or BLR
                if insn >> 26 == 0b000101:
                    todo.append(el1_only.branch_target(va, insn))
                    continue
                if insn & 0xFF000010 == 0x54000000:  # B.cond
                    todo.append(va + 4 * ((insn >> 5 & 0x7FFFF) - ((insn >> 5 & 0x40000) << 1)))
                else:  # straight on: an add, a compare or the TLBI itself, no other kind of branch
                    self.assertIn(insn >> 24, (0x8B, 0xEB, 0xD5), hex(va))
                todo.append(va + 4)


if __name__ == "__main__":
    unittest.main()

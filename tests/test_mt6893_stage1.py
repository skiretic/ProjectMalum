# SPDX-License-Identifier: MIT
"""Host tests of what puts the first stage in front of Linux (boards/experimental/retroid-pocket-4-pro/boot/start/pack_stage1.py)."""
import gzip
import random
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "boards/experimental/retroid-pocket-4-pro/boot/start"))
import pack_stage1 as ps  # noqa: E402
import read_note  # noqa: E402

PART = "5C3E9A10-52F7-4D0B-8E6A-0B7C1D2E3F40"


def linux(size: int = 100_000, needs: int = 0x31234) -> bytes:
    data = bytearray(random.Random(1).randbytes(size))
    struct.pack_into("<QQQ", data, 8, 0, needs, 0xA)
    data[0x38:0x3C] = b"ARM\x64"
    return bytes(data)


def boot_image(kernel: bytes, ramdisk: bytes = b"r" * 48, tree: bytes = b"t" * 3000) -> bytes:
    head = bytearray(ps.PAGE)
    struct.pack_into("<8s9I", head, 0, b"ANDROID!", len(kernel), 0x40080000, len(ramdisk), 0x51100000, 0, 0, 0x47C80000, ps.PAGE, 2)
    head[64:70] = b"args=1"
    struct.pack_into("<IQII", head, 1632, 0, 0, 1660, len(tree))
    return bytes(head) + ps.pad(kernel) + ps.pad(ramdisk) + ps.pad(tree)


class TestStage1(unittest.TestCase):
    def setUp(self) -> None:
        self.stage = random.Random(2).randbytes(64) + struct.pack("<QQQQ", ps.CONFIG_MAGIC, 0, 0, 0) + bytes(100)

    def check(self, whole: bytes, old: bytes, stage: bytes) -> None:
        branch, = struct.unpack_from("<I", whole)
        at = (branch & 0x3FFFFFF) * 4
        self.assertEqual(branch >> 26, 5)
        self.assertGreaterEqual(at, struct.unpack_from("<Q", old, 16)[0])
        self.assertEqual(at % 0x10000, 0)
        self.assertEqual(whole[4:16] + whole[24:len(old)], old[4:16] + old[24:])
        self.assertEqual(set(whole[len(old):at]), {0})
        config = stage.index(struct.pack("<Q", ps.CONFIG_MAGIC))
        back, first = struct.unpack_from("<QQ", whole, at + config + 8)
        self.assertEqual((back, first), (at, struct.unpack_from("<I", old)[0]))
        self.assertEqual(struct.unpack_from("<Q", whole, 16)[0], len(whole))
        self.assertEqual(whole[at:at + config + 8], stage[:config + 8])
        self.assertEqual(whole[at + config + 24:], stage[config + 24:])

    def test_linux_stays_as_it_was(self) -> None:
        self.check(ps.join(linux(), self.stage), linux(), self.stage)

    def test_boot_image(self) -> None:
        old = boot_image(gzip.compress(linux(), mtime=0))
        new = ps.new_boot_image(old, self.stage)
        kernel, ramdisk, tree = ps.parts(new)
        self.check(gzip.decompress(kernel), linux(), self.stage)
        self.assertEqual((ramdisk, tree), ps.parts(old)[1:])
        self.assertEqual(new[12:576] + new[608:ps.PAGE], old[12:576] + old[608:ps.PAGE])

    def test_what_is_refused(self) -> None:
        good = boot_image(gzip.compress(linux(), mtime=0))
        for bad in (b"X" + good[1:], good[:5000], boot_image(linux()), boot_image(gzip.compress(bytes(200_000), mtime=0))):
            with self.assertRaises(SystemExit):
                ps.new_boot_image(bad, self.stage)
        for image in (linux(needs=50_000), linux(needs=ps.LK_ROOM)):  # needs less than its file has, or too much
            with self.assertRaises(SystemExit):
                ps.join(image, self.stage)
        with self.assertRaises(SystemExit):
            ps.join(linux(), self.stage + self.stage)

    def test_builds(self) -> None:
        for args in ({}, {"record": True}, {"qemu": 4096}):
            stage = ps.build(PART, **args)
            self.assertLess(len(stage), 0x80000)
            self.check(ps.join(linux(), stage), linux(), stage)
            self.assertEqual(PART.encode() in stage, "record" not in args)

    def program(self, folder: str, code: str) -> Path:
        out = Path(folder) / "a.o"
        subprocess.run([ps.tool("clang"), "--target=aarch64-none-elf", "-march=armv9.4-a+lse128+rcpc3+memtag+mops+ls64", "-x", "assembler", "-", "-c", "-o", str(out)],
                       input=f".text\nf:\n{code}\n", text=True, check=True)
        return out

    def test_what_needs_the_mmu(self) -> None:
        bad = ("ldxr w0,[x1]", "ldaxrb w0,[x1]", "ldaxp x0,x2,[x1]", "stxrh w0,w2,[x1]", "stlxr w0,x2,[x1]", "stlxp w0,x2,x3,[x1]", "cas w0,w2,[x1]",
               "casalb w0,w2,[x1]", "caspal x0,x1,x2,x3,[x4]", "swp w0,w2,[x1]", "swpa w21,w8,[x22]", "swpalh w0,w2,[x1]", "swpp x0,x2,[x1]",
               "ldadd w0,w2,[x1]", "ldaddal x0,x2,[x1]", "staddl w0,[x1]", "ldclrab w0,w2,[x1]", "ldclrp x0,x2,[x1]", "stset x0,[x1]", "ldeor w0,w2,[x1]",
               "ldsmax w0,w2,[x1]", "stumin w0,[x1]", "ld64b x0,[x8]", "dc zva,x0", "dc gva,x0", "dc gzva,x0", "cpyfp [x0]!,[x1]!,x2!",
               "setp [x0]!,x1!,x2", "stg x0,[x1]", "stzgm x0,[x1]")
        good = ("ldr w0,[x1]", "ldar w0,[x1]", "ldapr w0,[x1]", "stlr w0,[x1]", "ldp x0,x2,[x1]", "stp q0,q1,[x1]", "ldur x0,[x1,#8]", "ldrsb w0,[x1]",
                "ld1 {v0.4s},[x1]", "dc civac,x0", "dsb sy", "adds x0,x0,#1", "eor x0,x0,x1", "cset x0,eq", "smax v0.4s,v0.4s,v1.4s")
        with tempfile.TemporaryDirectory() as td:
            for code in bad:
                self.assertEqual(len(ps.needs_mmu(self.program(td, "nop\n" + code))), 1, code)
            self.assertEqual(ps.needs_mmu(self.program(td, "\n".join(good))), [])

    def test_builds_run_with_the_mmu_off(self) -> None:
        programs, look = [], ps.needs_mmu
        with mock.patch.object(ps, "needs_mmu", side_effect=lambda elf: programs.append(look(elf)) or []):
            for args in ({}, {"record": True}, {"qemu": 4096}):
                ps.build(PART, **args)
        self.assertEqual(programs, [[], [], []])
        with mock.patch.object(ps, "needs_mmu", return_value=["2298 Session: swpa"]), self.assertRaises(SystemExit):
            ps.build(PART, record=True)

    def test_note(self) -> None:
        page = struct.pack("<4Q", read_note.MAGIC ^ 5, 0, 6, 0) + b"hello\nold" + bytes(0x4000 - 41)
        self.assertEqual(read_note.text(page), "hello\n--- it came to an end\n")
        self.assertIn("did not", read_note.text(page[:8] + struct.pack("<Q", read_note.RUNS) + page[16:]))
        with self.assertRaises(SystemExit):
            read_note.text(bytes(0x4000))

    def test_start_macos_builds(self) -> None:
        self.assertEqual(ps.build_start_macos()[:4], b"\x7fELF")


if __name__ == "__main__":
    unittest.main()

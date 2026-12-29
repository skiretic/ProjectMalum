"""Host tests of what puts the first stage in front of Linux (boards/experimental/retroid-pocket-4-pro/boot/start/pack_stage1.py)."""
import gzip
import random
import struct
import sys
import unittest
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

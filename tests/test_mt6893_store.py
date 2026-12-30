#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of the partition with macOS kernel images: the tool that writes it, and the C code that reads it at a start."""
from __future__ import annotations

import contextlib
import io
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
START = ROOT / "boards/experimental/retroid-pocket-4-pro/boot/start"
sys.path.insert(0, str(START))

import image_store  # noqa: E402

PART = "5C3E9A10-52F7-4D0B-8E6A-0B7C1D2E3F40"
FIRST, SECTORS, DISK = 4096, 2048 * 13 + 100, 2048 * 20
SLOT = 6 * 2048


def table(at: int, other: int, entries_at: int, parts: list[tuple[str, int, int]]) -> tuple[bytes, bytes]:
    entries = b"".join(uuid.uuid4().bytes_le + uuid.UUID(g).bytes_le + struct.pack("<QQQ", a, b, 0) + bytes(72) for g, a, b in parts)
    entries += bytes(128 * 128 - len(entries))
    head = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, at, other, 34, DISK - 34, bytes(16), entries_at, 128, 128,
                       zlib.crc32(entries))
    head = head[:16] + struct.pack("<I", zlib.crc32(head)) + head[20:]
    return head.ljust(512, b"\0"), entries


def image(size: int, seed: int) -> bytes:
    data = bytearray(random.Random(seed).randbytes(size))
    data[0x38:0x3C] = b"ARM\x64"
    return bytes(data)


class TestStore(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / "t"
        subprocess.run(["clang", "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", f"-I{START}", str(ROOT / "tests/mt6893_store_test.c"), "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.store, self.disk = Path(self.dir.name) / "store", Path(self.dir.name) / "disk"
        self.store.write_bytes(b"\xa5" * (SECTORS * 512))  # what was there before
        self.images = []
        for i, size in enumerate((1 << 20, (3 << 20) + 777, 4096)):
            p = Path(self.dir.name) / f"i{i}.img"
            p.write_bytes(image(size, i))
            self.images.append(p)
        self.parts = [("11111111-2222-3333-4444-555555555555", 34, 4095), (PART, FIRST, FIRST + SECTORS - 1)]

    def tool(self, *words: object) -> int:
        with mock.patch.object(sys, "argv", ["image_store.py", *map(str, words)]), contextlib.redirect_stdout(io.StringIO()):
            return image_store.main()

    def filled(self) -> None:
        self.tool("format", self.store, "--partition", PART)
        self.tool("put", self.store, self.images[0], "--name", "old")
        self.tool("put", self.store, self.images[1], "--name", "new", "--args", "macos.cpus=f macos.mhz=1350")

    def poke(self, sector: int, at: int = 100, path: Path | None = None) -> None:
        with (path or self.store).open("r+b") as f:
            f.seek(sector * 512 + at)
            b = f.read(1)
            f.seek(-1, os.SEEK_CUR)
            f.write(bytes([b[0] ^ 0x10]))

    def build(self) -> None:
        raw = bytearray(DISK * 512)
        for at, other, entries in ((1, DISK - 1, 2), (DISK - 1, 1, DISK - 33)):
            head, body = table(at, other, entries, self.parts)
            raw[at * 512:at * 512 + 512] = head
            raw[entries * 512:entries * 512 + len(body)] = body
        raw[FIRST * 512:(FIRST + SECTORS) * 512] = self.store.read_bytes()
        self.disk.write_bytes(raw)

    def look(self, build: bool = True, guid: str = PART) -> list[str]:
        if build:
            self.build()
        r = subprocess.run([str(self.exe), str(self.disk), guid], capture_output=True, text=True)
        self.assertIn(r.returncode, (0, 1), r.stderr)
        return r.stdout.splitlines()

    def test_new_and_filled(self) -> None:
        self.tool("format", self.store, "--partition", PART)
        self.assertEqual(self.look(), [f"partition {FIRST} {SECTORS}", "state 0 0 0 2 0"])
        self.filled()
        self.assertEqual(self.look()[1:], ["state 0 0 0 2 0", "image 1 new|macos.cpus=f macos.mhz=1350 ok", "image 0 old| ok"])
        self.tool("put", self.store, self.images[2], "--name", "third")
        self.assertEqual(self.look(guid=PART.lower())[2:], ["image 0 third| ok", "image 1 new|macos.cpus=f macos.mhz=1350 ok"])

    def test_state(self) -> None:
        self.filled()
        self.tool("next", self.store, "macos")
        self.tool("set", self.store, "--wait", 5, "--light", 25)
        self.assertEqual(self.look()[1], "state 0 1 0 5 25")
        self.tool("next", self.store, "linux")
        self.tool("set", self.store, "--standard", "macos")
        self.assertEqual(self.look()[1], "state 1 0 0 5 25")
        copy, _ = image_store.Store(self.store).state()
        self.poke(copy * 8)
        self.assertEqual(self.look()[1], "state 0 0 0 5 25")  # the one before it
        self.poke((copy ^ 1) * 8)
        self.assertEqual(self.look()[1], "state none")

    def test_damage(self) -> None:
        self.filled()
        self.poke(2048 + SLOT + 5000)
        self.assertEqual(self.look()[2:], ["image 1 new|macos.cpus=f macos.mhz=1350 damaged", "image 0 old| ok"])
        self.assertEqual(self.tool("show", self.store), 1)
        self.poke(24)
        self.assertEqual(self.look()[2:], ["image 0 old| ok"])
        self.poke(16, 20)
        self.assertEqual(self.look()[2:], [])

    def test_every_header_bit_counts(self) -> None:
        self.filled()
        good = self.store.read_bytes()[24 * 512:25 * 512]
        self.build()
        for bit in range(0, 4096, 7):
            bad = bytearray(good)
            bad[bit // 8] ^= 1 << bit % 8
            with self.disk.open("r+b") as f:
                f.seek((FIRST + 24) * 512)
                f.write(bad)
            self.assertEqual(self.look(build=False)[2:], ["image 0 old| ok"], bit)

    def test_header_that_lies(self) -> None:
        """A right checksum, but a size, name or argument that no tool wrote."""
        self.filled()
        good = self.store.read_bytes()[24 * 512:25 * 512 - 4]
        for at, new in ((8, struct.pack("<I", 2)), (16, struct.pack("<Q", SLOT * 512 + 1)), (16, struct.pack("<Q", 2**64 - 1)),
                        (16, struct.pack("<Q", 0)), (64, b"x" * 32), (96, b"y" * 256), (96, b"a\nb\0")):
            with self.store.open("r+b") as f:
                f.seek(24 * 512)
                f.write(image_store.seal(good[:at] + new + good[at + len(new):]))
            self.assertEqual(self.look()[2:], ["image 0 old| ok"], (at, new[:8]))

    def test_partition_table(self) -> None:
        self.filled()
        self.build()
        self.poke(1, 60, self.disk)
        self.assertEqual(self.look(build=False)[0], f"partition {FIRST} {SECTORS}")  # from the second table
        self.poke(DISK - 33, 200, self.disk)
        self.assertEqual(self.look(build=False), ["the partition table's checksum is wrong"])
        self.assertEqual(self.look(guid="5C3E9A10-52F7-4D0B-8E6A-0B7C1D2E3F41"), ["no partition for macOS images"])
        self.assertEqual(self.look(guid="5C3E9A10"), ["BUG: not a partition number"])
        self.parts.append(self.parts[1])
        self.assertEqual(self.look(), ["two partitions have the same number"])
        self.parts[1:] = [(PART, FIRST, DISK + 5)]
        self.assertEqual(self.look(), ["the partition is outside of the disk"])

    def test_choice(self) -> None:
        unknown, good, bad = 0, 1, 2
        for given, want in {
            # standard, once, tries, last: choice, once, tries, written
            (0, 0, 0, unknown): "0 0 0 0", (0, 0, 1, bad): "0 0 1 0", (0, 0, 1, good): "0 0 0 1", (0, 1, 0, unknown): "1 0 1 1",
            (0, 1, 9, bad): "1 0 10 1", (1, 0, 0, unknown): "1 0 1 1", (1, 0, 0, bad): "1 0 1 1",  # an old log: tries was reset
            (1, 0, 1, bad): "0 0 1 0", (1, 0, 1, good): "1 0 1 1", (1, 0, 1, unknown): "1 0 2 1", (1, 0, 2, unknown): "0 0 2 0",
            (1, 0, 255, good): "1 0 1 1", (0, 1, 255, bad): "1 0 255 1",
        }.items():
            out = subprocess.run([str(self.exe), "choose", *map(str, given)], capture_output=True, text=True, check=True).stdout
            self.assertEqual(out.strip(), want, given)

    def test_refusals(self) -> None:
        with self.assertRaises(SystemExit):
            self.tool("put", self.store, self.images[0])  # not formatted
        self.filled()
        before = self.store.read_bytes()
        text = Path(self.dir.name) / "text"
        text.write_bytes(b"x" * 9000)
        large = Path(self.dir.name) / "large"
        large.write_bytes(image(SLOT * 512 + 1, 9))
        for words in ((text,), (large,), (self.images[0], "--args", "macos.time=5"), (self.images[0], "--args", "x" * 256),
                      (self.images[0], "--name", "a\nb")):
            with self.assertRaises(SystemExit):
                self.tool("put", self.store, *words)
        self.assertEqual(self.store.read_bytes(), before)
        with self.assertRaises(SystemExit):
            self.tool("show", "/dev/null")

    def test_fields_match_ramlog(self) -> None:
        text = (ROOT / "boards/experimental/retroid-pocket-4-pro/boot/ramlog.h").read_text()
        self.assertIn("#define RL_END 0x178 ", text)


if __name__ == "__main__":
    unittest.main()

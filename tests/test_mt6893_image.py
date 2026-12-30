#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Tests of the MT6893 disk image: the 4096-byte GPT, the refusal to touch other disks, and what the SD driver says."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

import build_mt6893_image as image  # noqa: E402
import fill_mt6893_image as fill  # noqa: E402
import gpt  # noqa: E402

WINDOW = ROOT / "drivers/experimental/mt6893/mt6893_write_window.hpp"
# The card's partition of the plan: sectors 68165632 to 249735167.
CHECK = """
#include <cstdio>
#include "mt6893_write_window.hpp"
using namespace malum::mt6893_msdc;
int main(int, char **argv) {
    static uint8_t start[16 * 512];
    std::FILE *f = std::fopen(argv[1], "rb");
    if (!f || std::fread(start, 1, sizeof(start), f) != sizeof(start)) return 2;
    WriteWindow outer;
    outer.first = 68165632;
    outer.last = 249735167;
    Disk disk;
    const char *why = find_nested_disk(start, outer, disk);
    std::puts(why ? why : "accepted");
    return why || disk.blocks != 12582912 || disk.block_bytes() != 4096;
}
"""


class TestLayout(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.path = Path(self.dir.name) / "disk.img"

    def test_partitions(self) -> None:
        image.write_layout(self.path, image.TOTAL_BLOCKS, 4 * image.ALIGN)
        self.assertEqual(self.path.stat().st_size, 48 << 30)
        self.assertEqual(image.main_last(image.TOTAL_BLOCKS), 12582655)
        with self.path.open("rb") as f:
            table = gpt.partitions(f, 4096)
            self.assertEqual(gpt._read_header(f, image.TOTAL_BLOCKS - 1, 4096)[5:7], [image.TOTAL_BLOCKS - 1, 1])
            with self.assertRaises(ValueError):
                gpt.partitions(f)  # not a disk with 512-byte blocks
        self.assertEqual([(p["name"], p["first_lba"], p["last_lba"]) for p in table],
                         [("iSC", 256, 524543), ("macOS", 524544, 524544 + 1023)])

    def test_never_overwrites_or_overflows(self) -> None:
        with self.assertRaises(SystemExit):
            image.write_layout(self.path, image.TOTAL_BLOCKS, 12582912)
        self.assertFalse(self.path.exists())
        self.path.write_bytes(b"x")
        with self.assertRaises(FileExistsError):
            image.write_layout(self.path, image.TOTAL_BLOCKS, 256)

    @unittest.skipUnless(WINDOW.is_file(), "without the SD driver's nested disk")
    def test_sd_driver_accepts_it(self) -> None:
        image.write_layout(self.path, image.TOTAL_BLOCKS, 256)
        source, exe = Path(self.dir.name) / "check.cpp", Path(self.dir.name) / "check"
        source.write_text(CHECK)
        subprocess.run(["clang++", "-std=c++20", *source_tree.KEXT.includes, str(source), "-o", str(exe)], check=True)
        self.assertEqual(subprocess.run([str(exe), str(self.path)], check=True, capture_output=True).stdout, b"accepted\n")


class TestDevices(unittest.TestCase):
    """Neither part accepts a device that is not made from the named image file."""

    def test_builder(self) -> None:
        info = {"VirtualOrPhysical": "Virtual"}
        with mock.patch.object(image, "attached", return_value="/dev/disk8"), \
                mock.patch.object(image.nvme, "plist", return_value=info):
            image.require_ours("/dev/disk8s2", Path("a.img"))
            for other in ("/dev/disk80", "/dev/disk0s2", "disk8", "/dev/disk8s2s1", ""):
                with self.assertRaises(SystemExit):
                    image.require_ours(other, Path("a.img"))
            info["VirtualOrPhysical"] = "Physical"
            with self.assertRaises(SystemExit):
                image.require_ours("/dev/disk8s2", Path("a.img"))

    def test_fill(self) -> None:
        import plistlib
        images = {"images": [{"image-path": "/x/a.img", "system-entities": [{"dev-entry": "/dev/disk8"},
                                                                            {"dev-entry": "/dev/disk8s2"}]}]}
        for store, path, good in (("disk8s2", "/x/a.img", True), ("disk0s2", "/x/a.img", False),
                                  ("disk8s2", "/x/b.img", False), ("disk80s2", "/x/a.img", False)):
            answers = [plistlib.dumps({"APFSPhysicalStores": [{"APFSPhysicalStore": store}]}), plistlib.dumps(images)]
            with self.subTest(store=store, path=path), mock.patch.object(fill, "output", side_effect=answers):
                if good:
                    fill.require_from_image("/dev/disk9s1", path)
                else:
                    with self.assertRaises(SystemExit):
                        fill.require_from_image("/dev/disk9s1", path)

    def test_a_stop_ends_the_group_and_is_not_repeated(self) -> None:
        """The writing part has a child of its own, as ditto is. Neither may live on, or the volumes stay busy."""
        script = f"""
import os, signal, sys, threading
sys.path[:0] = {[str(f) for f in source_tree.XLATE.folders]!r}
import fill_mt6893_image as fill
for n in fill.STOP_SIGNALS:
    signal.signal(n, fill.stop_once)
threading.Timer(1, os.kill, (os.getpid(), signal.SIGHUP)).start()
try:
    fill.run_group(["/bin/sh", "-c", "sleep 60 & echo $!; wait"])
finally:
    os.kill(os.getpid(), signal.SIGTERM)  # ignored by now
    print("cleaned", flush=True)
"""
        r = subprocess.run([sys.executable, "-c", script], capture_output=True, text=True, timeout=20, check=False)
        pid, cleaned = r.stdout.split()
        self.assertEqual((cleaned, r.returncode), ("cleaned", 129))
        state = subprocess.run(["ps", "-o", "stat=", "-p", pid], capture_output=True, text=True, check=False).stdout
        self.assertIn(state.strip()[:1], ("", "Z"))

    def test_unmount_retries_and_gives_up(self) -> None:
        busy, done = mock.Mock(returncode=1), mock.Mock(returncode=0)
        for answers, good in (([busy, busy, done], True), ([busy] * 30, False)):
            with mock.patch.object(fill.os.path, "ismount", return_value=True), mock.patch.object(fill.time, "sleep"), \
                    mock.patch.object(fill.subprocess, "run", side_effect=answers) as run:
                self.assertEqual(fill.unmount(Path("/x")), good)
                self.assertEqual(run.call_count, len(answers))

    def test_fill_does_nothing_outside_the_sandbox(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            r = subprocess.run([sys.executable, str(ROOT / "boards/experimental/retroid-pocket-4-pro/boot/fill_mt6893_image.py"), "--inside", "--rehearse",
                                "--mount-dir", td], capture_output=True, text=True)
            self.assertIn("not in the sandbox", r.stderr)
            self.assertEqual(list(Path(td).iterdir()), [])


class TestGptBlockSize(unittest.TestCase):
    def test_add_partition(self) -> None:
        import io
        f = io.BytesIO(bytes(4096 * 4096))
        gpt.write_table(f, 4096, [], uuid.uuid4(), sector=4096)
        self.assertEqual(gpt.add_partition(f, 1 << 20, image.nvme.ISC_TYPE, "iSC", sector=4096), (3584, 3839))
        self.assertEqual(gpt.partitions(f, 4096)[0]["first_lba"], 3584)


if __name__ == "__main__":
    unittest.main()

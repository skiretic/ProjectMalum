#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of the UFS driver: the controller core against a model of controller and device, the write window, and the
macOS part against a model of the kernel."""
from __future__ import annotations

import random
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_mt6893_kext import KEXT, ROOT, TestMt6893Kext, mt, pack  # noqa: E402

sys.path.insert(0, str(ROOT / "boards/experimental/retroid-pocket-4-pro/boot"))
import ufs_lines  # noqa: E402


class TestUfs(unittest.TestCase):
    run_cpp = TestMt6893Kext.run_cpp

    def test_core(self) -> None:
        self.run_cpp("ufs_core_test.cpp")

    def test_start_of_the_link(self) -> None:
        self.run_cpp("mt6893_flashlink_test.cpp")

    def test_window(self) -> None:
        self.run_cpp("ufs_window_test.cpp")

    def test_lines_from_a_damaged_log(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "journal"
            subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *KEXT.includes, "-o", str(exe),
                            str(ROOT / "tests" / "ufs_journal_test.cpp")], check=True)
            log = subprocess.run([str(exe)], check=True, capture_output=True).stdout
        want = {0: "link: gear 1/1", 1: "  the clock: 0x3 0", 2: "", 3: "x" * 156}
        self.assertEqual({n: v[0] for n, v in ufs_lines.lines(log).items()}, want)
        first = log.splitlines()[0]
        for i in range(len(first) * 8):  # any one bit, the mark's too
            bad = bytearray(first)
            bad[i // 8] ^= 1 << i % 8
            if b"\n" in bad or b"\r" in bad or bad.splitlines() != [bad]:
                continue
            self.assertEqual({n: v[0] for n, v in ufs_lines.lines(bytes(bad)).items()}, {0: want[0]}, bad)
        rng = random.Random(1)
        for _ in range(300):  # more damage: no line, but never a wrong one
            bad = bytearray(first)
            for i in rng.sample(range(len(bad) * 8), rng.randint(2, 6)):
                bad[i // 8] ^= 1 << i % 8
            for n, v in ufs_lines.lines(bytes(bad)).items():
                self.assertEqual((n, v[0]), (0, want[0]))

    def test_read_only_build(self) -> None:
        self.run_cpp("ufs_read_only_test.cpp")

    def test_userdata_build(self) -> None:
        self.run_cpp("ufs_userdata_test.cpp")

    def test_link_start_build(self) -> None:
        self.run_cpp("ufs_link_start_test.cpp")

    def test_driver(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True)
            self.run_cpp("mt6893_ufs_driver.cpp", Path(td))
            for build, mark in (("read_only", "TEST_READ_ONLY"), ("link_start", "TEST_LINK_START"), ("userdata", "TEST_USERDATA")):
                wrapper = ROOT / "tests" / f"mt6893_ufs_driver_{build}.cpp"
                self.assertIn(mark, wrapper.read_text())
                self.run_cpp(wrapper.name, Path(td))

    def test_which_build_goes_where(self) -> None:
        """Each build carries its own text and no other, and pack.py takes only the one that it was asked for."""
        marks = {"": b"[UFS] read-only build", "LINK_START": b"[UFS] link-start build, no data writes",
                 "USERDATA": b"[UFS] userdata build, writes only there", "WRITES": b"[UFS] build with writes"}
        names = {"": "read-only", "LINK_START": "link-start", "USERDATA": "userdata"}
        for build, mark in marks.items():
            with tempfile.TemporaryDirectory() as td:
                ro, rx = mt.build(Path(td), None, defines=(f"-DMALUM_UFS_{build}",) if build else ())[:2]
                self.assertEqual([m in ro for m in marks.values()], [m == mark for m in marks.values()])
                for wanted in names.values():
                    if names.get(build) == wanted:
                        pack.check_ufs_build(ro, wanted)
                    else:
                        self.assertRaises(SystemExit, pack.check_ufs_build, ro, wanted)
                if build:  # the cold start calls the firmware
                    self.assertRaises(RuntimeError, mt.check_instructions, rx)
                    mt.check_instructions(rx, firmware_calls=True)
                else:
                    mt.check_instructions(rx)
        for texts in ((), ("", "LINK_START"), ("", "WRITES"), ("LINK_START", "USERDATA"), ("USERDATA", "WRITES"), marks):
            for wanted in names.values():
                self.assertRaises(SystemExit, pack.check_ufs_build, b" ".join(marks[t] for t in texts), wanted)
        for two in (("WRITES", "LINK_START"), ("WRITES", "USERDATA"), ("LINK_START", "USERDATA")):
            self.assertNotEqual(subprocess.run(["clang++", "-std=c++20", "-fsyntax-only", *(f"-DMALUM_UFS_{b}" for b in two),
                                                "-x", "c++", str(KEXT / "ufs_guard.hpp")], capture_output=True).returncode, 0)

    def test_loader_stops_linux_requests(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "stop"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(Path(__file__).with_name("mt6893_ufs_stop_test.c")), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


del TestMt6893Kext  # imported for its helper only

if __name__ == "__main__":
    unittest.main()

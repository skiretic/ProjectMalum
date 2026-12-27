#!/usr/bin/env python3
"""Host tests of the UFS driver: the controller core against a model of controller and device, the write window, and the
macOS part against a model of the kernel."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_mt6893_kext import KEXT, TestMt6893Kext, mt, pack  # noqa: E402

OBJDUMP = "llvm-objdump"


class TestUfs(unittest.TestCase):
    run_cpp = TestMt6893Kext.run_cpp

    def test_core(self) -> None:
        self.run_cpp("ufs_core_test.cpp")

    def test_window(self) -> None:
        self.run_cpp("ufs_window_test.cpp")

    def test_read_only_build(self) -> None:
        self.run_cpp("ufs_read_only_test.cpp")

    def test_driver(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True)
            self.run_cpp("mt6893_ufs_driver.cpp", Path(td))
            wrapper = KEXT.parent / "tests" / "mt6893_ufs_driver_read_only.cpp"
            self.assertIn("TEST_READ_ONLY", wrapper.read_text())
            self.run_cpp(wrapper.name, Path(td))

    def test_only_the_qemu_build_can_write(self) -> None:
        marks = {(): b"[UFS] read-only build", ("--ufs-writes",): b"[UFS] build with writes"}
        for options, mark in marks.items():
            with tempfile.TemporaryDirectory() as td:
                ro = mt.build(Path(td), None, defines=("-DMALUM_UFS_WRITES",) if options else ())[0]
                self.assertEqual([m in ro for m in marks.values()], [m == mark for m in marks.values()])
                if options:
                    self.assertRaises(SystemExit, pack.check_ufs_build, ro)
                else:
                    pack.check_ufs_build(ro)
                objects = list(Path(td).rglob("mt6893_ufs*.o"))
                self.assertTrue(objects)
                code = "".join(subprocess.run([OBJDUMP, "-d", str(o)], check=True, capture_output=True, text=True).stdout
                               for o in objects)
                self.assertEqual("smc\t#" in code, bool(options), "firmware calls only in the QEMU build")
        for kernel in (b"", b"".join(marks.values())):
            self.assertRaises(SystemExit, pack.check_ufs_build, kernel)

    def test_loader_stops_linux_requests(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "stop"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(Path(__file__).with_name("mt6893_ufs_stop_test.c")), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


del TestMt6893Kext  # imported for its helper only

if __name__ == "__main__":
    unittest.main()

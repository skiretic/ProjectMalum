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
from test_mt6893_kext import KEXT, TestMt6893Kext  # noqa: E402


class TestUfs(unittest.TestCase):
    run_cpp = TestMt6893Kext.run_cpp

    def test_core(self) -> None:
        self.run_cpp("ufs_core_test.cpp")

    def test_window(self) -> None:
        self.run_cpp("ufs_window_test.cpp")

    def test_driver(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True)
            self.run_cpp("mt6893_ufs_driver.cpp", Path(td))

    def test_loader_stops_linux_requests(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "stop"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(Path(__file__).with_name("mt6893_ufs_stop_test.c")), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


del TestMt6893Kext  # imported for its helper only

if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: MIT
"""The MT6893's display logic: turned geometry, damage, WindowServer's swap record, page flips and the pointer layer."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parent.parent
BOOT = ROOT / "boards/experimental/retroid-pocket-4-pro/boot"


@unittest.skipUnless(shutil.which("clang++"), "needs clang++")
class TestDisplay(unittest.TestCase):
    def run_with(self, *flags: str) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe, turn = Path(td) / "display", Path(td) / "rotate.o"
            subprocess.run(["clang", "-std=c11", *flags, "-c", str(source_tree.KEXT / "rotate.c"), "-o", str(turn)], check=True)
            subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags,
                            *source_tree.KEXT.includes, str(ROOT / "tests/mt6893_display_test.cpp"), str(turn),
                            "-o", str(exe)], check=True)
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
        self.assertEqual((res.returncode, res.stdout.strip()), (0, "mt6893 display: PASS"), res.stdout + res.stderr)

    def test_optimized(self) -> None:
        self.run_with("-O2")

    def test_sanitizers(self) -> None:
        self.run_with("-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all")

    def test_loader_takes_the_display_over(self) -> None:
        for started_by in ((), ("-DFROM_BOOTLOADER",)):
            with tempfile.TemporaryDirectory() as td:
                exe = Path(td) / "takeover"
                subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", *started_by,
                                str(ROOT / "tests/mt6893_display_takeover_test.c"), "-o", str(exe)], check=True)
                subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

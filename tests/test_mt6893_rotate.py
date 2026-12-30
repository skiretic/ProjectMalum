# SPDX-License-Identifier: MIT
"""The copy of a landscape picture to the MT6893's portrait panel: corners, partial rectangles, odd sizes, clipping, and
where pack.py puts the picture."""
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
BOOT = TESTS.parent / "boards/experimental/retroid-pocket-4-pro/boot"
sys.path.insert(0, str(BOOT))

import pack  # noqa: E402


@unittest.skipUnless(shutil.which("cc"), "needs cc")
class TestRotate(unittest.TestCase):
    def run_with(self, *flags: str) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "rotate"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *flags, "-I", str(BOOT.parent / "kext"), "-I", str(BOOT),
                            str(TESTS / "mt6893_rotate_test.c"), str(BOOT.parent / "kext/rotate.c"), "-o", str(exe)], check=True)
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        self.assertEqual((res.returncode, res.stdout.strip()), (0, "rotate: PASS"), res.stdout + res.stderr)

    def test_as_built_for_the_kernel(self) -> None:
        self.run_with("-Os")

    def test_optimized(self) -> None:
        self.run_with("-O3")

    def test_portable_stores_with_sanitizers(self) -> None:
        self.run_with("-O1", "-g", "-DROTATE_PLAIN", "-fsanitize=address,undefined", "-fno-sanitize-recover=all")


class TestPlace(unittest.TestCase):
    def test_sizes_match_the_c_code(self) -> None:
        c = dict(re.findall(r"#define (\w+) (\w+)", (BOOT / "screen.h").read_text()))
        c = {k: int(c.get(v, v), 0) for k, v in c.items()}
        self.assertEqual(pack.PICTURE_SIZE, c["PICTURE_PITCH"] * c["PICTURE_HEIGHT"])
        self.assertEqual(pack.PANEL_SIZE, c["PANEL_SIZE"])
        self.assertGreaterEqual(c["PANEL_SIZE"], c["PANEL_PITCH"] * c["PANEL_HEIGHT"])
        self.assertGreaterEqual(c["PICTURE_PITCH"], c["PICTURE_WIDTH"] * 4)
        self.assertEqual((c["PANEL_PITCH"] % 16, c["PICTURE_PITCH"] % 16), (0, 0))  # XNU's and rotate.c's stores

    def tearDown(self) -> None:
        pack.use_layout("all")

    def test_apart_from_everything_else(self) -> None:
        pack.use_layout("small")  # the one for a large RAM disk
        for rd_size in (0, 1, 0x4000, 0x16E00000, 0x16E00000 - 1, 0x16E00000 - pack.PICTURE_SIZE):
            picture, top = pack.place_picture(rd_size)
            self.assertEqual((picture % 0x4000, top % 0x400000), (0, 0))
            self.assertGreaterEqual(picture, pack.RD_PA + rd_size)
            self.assertLessEqual(picture + pack.PICTURE_SIZE, top)      # the kernel's free pages start at top
            self.assertLess(top, pack.PHYS_BASE + pack.MEM_SIZE - pack.PANIC_SIZE)
            self.assertGreater(picture, pack.PANEL_PA + pack.PANEL_SIZE)

    def test_no_room(self) -> None:
        with self.assertRaises(SystemExit):
            pack.place_picture(pack.PHYS_BASE + pack.MEM_SIZE - pack.PANIC_SIZE - pack.RD_PA - 1)


if __name__ == "__main__":
    unittest.main()

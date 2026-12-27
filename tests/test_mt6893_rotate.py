"""The copy of a landscape picture to the MT6893's portrait panel: corners, partial rectangles, odd sizes, clipping."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
BOOT = TESTS.parent / "malum-boot/mt6893"


@unittest.skipUnless(shutil.which("cc"), "needs cc")
class TestRotate(unittest.TestCase):
    def run_with(self, *flags: str) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "rotate"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *flags, "-I", str(BOOT),
                            str(TESTS / "mt6893_rotate_test.c"), str(BOOT / "rotate.c"), "-o", str(exe)], check=True)
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        self.assertEqual((res.returncode, res.stdout.strip()), (0, "rotate: PASS"), res.stdout + res.stderr)

    def test_as_built_for_the_kernel(self) -> None:
        self.run_with("-Os")

    def test_optimized(self) -> None:
        self.run_with("-O3")

    def test_portable_stores_with_sanitizers(self) -> None:
        self.run_with("-O1", "-g", "-DROTATE_PLAIN", "-fsanitize=address,undefined", "-fno-sanitize-recover=all")


if __name__ == "__main__":
    unittest.main()

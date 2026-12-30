# SPDX-License-Identifier: MIT
"""Host tests of the watch over the desktop (drivers/experimental/mt6893/mt6893_unfreeze.cpp)."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_mt6893_kext  # noqa: E402


class TestUnfreeze(unittest.TestCase):
    run_cpp = test_mt6893_kext.TestMt6893Kext.run_cpp

    def test_watch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(ROOT / "core/kext/gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True,
                           capture_output=True)
            self.run_cpp("mt6893_unfreeze_test.cpp", td)


if __name__ == "__main__":
    unittest.main()

"""What the EL1 shim may write into a program's code (tests/code_change_qemu.c): a few seconds in QEMU, one core."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_lse2 import CC, CFLAGS, QEMU, TESTS, XLATE


@unittest.skipUnless(shutil.which(CC) and shutil.which(QEMU), f"needs {CC} and {QEMU}")
class TestCodeChange(unittest.TestCase):
    def test_programs_that_change_move_and_share_code(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "code_change.elf"
            subprocess.run([CC, *CFLAGS, *XLATE.includes, str(TESTS / "code_change_qemu.c"), str(XLATE / "fcma_fp.S"),
                            str(XLATE / "lse2_ops.S"), "-o", str(elf)], check=True)
            res = subprocess.run(
                [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a76", "-m", "256", "-display", "none",
                 "-serial", "stdio", "-monitor", "none", "-no-reboot", "-kernel", str(elf)],
                stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
        self.assertIn("code_change: PASS", res.stdout, res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()

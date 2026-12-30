# SPDX-License-Identifier: MIT
"""build_malum_kext.py with a board that has a C file, a CPU, an entry, hooks and kernel addresses of its own."""
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import board_file  # noqa: E402
import build_malum_kext as kext  # noqa: E402

TOML = """name = "Test"
owner = "somebody"
cpu = "cortex-a55"
entry = "test_entry"
hooks = ["test_hook"]
addresses = "test_kernel.py"
sources = ["start.cpp", "second.c"]
far_text = ["second.c"]
"""
FILES = {
    "start.cpp": """extern "C" int second(int value);
extern "C" __attribute__((used, section(".data.malum_trap_abi"))) unsigned long malum_trap_census_abi[2] = {1, 2};
extern "C" int test_entry(char *, unsigned, unsigned *, unsigned *) { return second(1); }
extern "C" void test_hook(void) { second(2); }
""",
    # Not C++: a void pointer becomes another one by itself.
    "second.c": """int kpi_only_here(int *value);
int second(int value);
int second(int value) { void *at = &value; int *number = at; return kpi_only_here(number); }
""",
    "test_kernel.py": "def kernel_addresses(kernel):\n    return {'kpi_only_here': 0xfffffe0007123450 if kernel is None else 0}\n",
}


@unittest.skipUnless(all(map(shutil.which, ("clang++", "ld.lld", "llvm-objcopy", "llvm-nm"))), "needs clang and lld")
class OwnBoardTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.addCleanup(kext.use_board, kext.BOARD)
        self.out = Path(work.name) / "out"
        self.folder = Path(work.name) / "boards/experimental/new"
        (self.folder / "kext").mkdir(parents=True)
        for name, text in FILES.items():
            (self.folder / "kext" / name).write_text(text)
        (self.folder / "board.toml").write_text(TOML)
        patch = mock.patch.object(board_file, "BOARDS", Path(work.name) / "boards")
        patch.start()
        self.addCleanup(patch.stop)

    def build(self, *options, tools="gnu"):
        with mock.patch.object(sys, "argv", ["build", "--board", "new", "--experimental", "--build-dir", str(self.out), *options]), \
                mock.patch.dict("os.environ", MALUM_TOOLS=tools):
            kext.main()

    def test_builds_with_both_linkers(self):
        for tools in ("gnu", "clang"):
            with self.subTest(tools=tools):
                self.build("--compile-only", "--synthetic-kpi", tools=tools)
        nm = subprocess.run(["llvm-nm", str(self.out / "pi5_kext_SYNTHETIC_DO_NOT_DEPLOY.elf")], check=True, capture_output=True, text=True).stdout
        at = {name: int(va, 16) for va, name in re.findall(r"^(\w+) \w (\w+)$", nm, re.M)}
        self.assertEqual(at["kpi_only_here"], 0xfffffe0007123450)
        for name, start, size in (("test_entry", kext.KEXT_RX_VA, kext.KEXT_RX_MAX), ("test_hook", kext.KEXT_RX_VA, kext.KEXT_RX_MAX),
                                  ("second", kext.KEXT_RX2_VA, kext.KEXT_RX2_MAX)):
            self.assertIn(at[name], range(start, start + size), name)

    def test_a_hook_that_no_source_has(self):
        (self.folder / "board.toml").write_text(TOML.replace('["test_hook"]', '["test_hook", "gone_hook"]'))
        for tools in ("gnu", "clang"):
            with self.subTest(tools=tools), self.assertRaisesRegex((SystemExit, kext.elflink.LinkError), "gone_hook"):
                self.build("--compile-only", "--synthetic-kpi", tools=tools)

    def test_makes_no_kernel(self):
        """It would leave out what only the board's own script patches."""
        with self.assertRaisesRegex(SystemExit, "only --compile-only"):
            self.build()


if __name__ == "__main__":
    unittest.main()

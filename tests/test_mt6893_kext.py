#!/usr/bin/env python3
"""Host tests of the MT6893 (Retroid Pocket 4 Pro) kext: encodings, the microSD driver against a model of the
hardware, the freestanding build and the kernelcache hook."""
from __future__ import annotations

import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KEXT = ROOT / "malum-kext"
sys.path.insert(0, str(KEXT))

import build_mt6893_kext as mt  # noqa: E402

MODES = {"debug": ["-O0", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
         "release": ["-O2", "-DNDEBUG"]}


class TestMt6893Kext(unittest.TestCase):
    def run_cpp(self, name: str, *include: Path) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = ROOT
            if platform.machine() not in ("arm64", "aarch64"):  # malum_platform.hpp holds bare Arm barriers
                root = Path(td) / "src"
                shutil.copytree(KEXT, root / "malum-kext")
                shutil.copytree(ROOT / "tests", root / "tests")
                header = root / "malum-kext" / "malum_platform.hpp"
                header.write_text(re.sub(r"__asm__ volatile\([^;]*\);", "__sync_synchronize();", header.read_text()))
            for mode, flags in MODES.items():
                exe = Path(td) / mode
                subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags, f"-I{root / 'malum-kext'}",
                                *[f"-I{i}" for i in include], str(root / "tests" / name), "-o", str(exe)], check=True)
                subprocess.run([str(exe)], check=True)

    def test_encodings(self) -> None:
        self.run_cpp("mt6893_proto_test.cpp")

    def test_driver_against_model(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True)
            self.run_cpp("mt6893_sd_driver.cpp", Path(td))

    def test_kext_builds_and_leaves_nothing_to_deploy(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            mt.main(["--compile-only", "--synthetic-kpi", "--build-dir", td])
            self.assertEqual([p.name for p in Path(td).iterdir() if p.suffix in (".elf", ".bin")], [])

    def test_hook_refuses_other_kernels(self) -> None:
        kc = bytearray(mt.HOOK_BL_VA - mt.VIRT_BASE + 4)
        with self.assertRaises(RuntimeError):
            mt.patch_hook(kc, mt.KEXT_RX_VA)
        self.assertFalse(any(kc))
        struct.pack_into("<I", kc, len(kc) - 4, mt.HOOK_EXPECTED_INSN)
        mt.patch_hook(kc, mt.KEXT_RX_VA)
        self.assertEqual(kc[-4:], struct.pack("<I", mt.enc_bl(mt.HOOK_BL_VA, mt.KEXT_RX_VA)))
        with self.assertRaises(RuntimeError):  # a second kext would replace the first one's hook
            mt.patch_hook(kc, mt.KEXT_RX_VA)


if __name__ == "__main__":
    unittest.main()

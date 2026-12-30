"""EL0 translation tests, with optional verification against local subcaches of 26B131 and 26C91."""
import hmac
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

XLATE = source_tree.XLATE
import corecrypto_pages as pages  # noqa: E402
import inject_el1_shim  # noqa: E402


class TestTranslation(unittest.TestCase):
    def exercise(self, data: bytes, synthetic: bool) -> bytes:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            includes = XLATE.includes
            if synthetic:
                includes = [f"-I{work}"]
                for header in ("el0_translate.h", "flagm_emulate.h", "nep_emulate.h"):
                    shutil.copy(XLATE / header, work)
                (work / "corecrypto_pages.h").write_text(pages.render_header({pages.BUILDS[0]: data}))
            exe = work / "el0_translate"
            subprocess.run([
                "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-DNDEBUG",
                *includes, str(Path(__file__).with_suffix(".c")), "-o", str(exe),
            ], check=True)
            out = subprocess.run([exe], input=data, stdout=subprocess.PIPE, check=True).stdout
        size = pages.PAGE_SIZE
        self.assertEqual(len(out), 2 * len(data))
        result = bytearray()
        for start in range(0, len(data), size):
            pos = 2 * start
            if out[pos:pos + size] != data[start:start + size]:
                self.fail(f"protected page {start // size} changed")
            result.extend(out[pos + size:pos + 2 * size])
        return bytes(result)

    def test_synthetic_pages(self):
        data = bytearray(pages.BUILDS[0].span)
        for start in range(0, len(data), pages.PAGE_SIZE):
            data[start + pages.SAMPLE_OFFSET] = start // pages.PAGE_SIZE
            for offset in (0, 0x3004, pages.PAGE_SIZE - 4):
                data[start + offset:start + offset + 4] = (0xd65f0fff).to_bytes(4, "little")
        old = self.exercise(bytes(data), synthetic=True)
        self.assertEqual(old[:4], (0xd65f03c0).to_bytes(4, "little"))
        self.assertEqual(old[-4:], old[:4])

    def test_every_ldraa_against_its_plain_load(self):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "ldraa_plain"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *XLATE.includes,
                            str(Path(__file__).with_name("test_ldraa_plain.c")), "-o", str(exe)], check=True)
            done = subprocess.run([exe], capture_output=True, text=True)
        self.assertEqual((done.returncode, done.stdout), (0, "1241216 replaced, 2953088 kept\n"))

    def test_reject_wrong_input(self):
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "cache"
            for build in pages.BUILDS:
                for length in (build.first_page + build.span - 1, build.first_page + build.span):
                    with cache.open("wb") as file:
                        file.truncate(length)
                    with self.assertRaises(ValueError):
                        pages.read_pages(cache)
        for build in pages.BUILDS:
            with self.assertRaises(ValueError):
                pages.render_header({build: bytes(build.span)})

    def test_header_has_every_build(self):
        header = (XLATE / "corecrypto_pages.h").read_text()
        values = re.findall(r"0x([0-9a-f]{8})u", header)
        self.assertEqual(len(values), len(set(values)))
        self.assertEqual(re.findall(r"/\* (\w+) \*/", header), [build.name for build in pages.BUILDS])
        self.assertEqual(len(values), 71)  # 36 pages each, one of them the same in both

    def test_shim_fits_with_both_compilers(self):
        """GCC's shim is 2 KiB larger than clang's and fills its room, so a build with one says nothing about the other."""
        for tools, program in (("gnu", "aarch64-linux-gnu-gcc"), ("clang", "clang")):
            with self.subTest(tools=tools), tempfile.TemporaryDirectory() as td:
                if not shutil.which(program):
                    self.skipTest(f"{program} not installed")
                with mock.patch.dict(os.environ, MALUM_TOOLS=tools):
                    shim, _ = inject_el1_shim.compile_shim(Path(td))  # raises if it is too large
                self.assertGreater(len(shim), 20000)

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc"), "aarch64 cross gcc not installed")
    def test_shim_leaves_live_simd_alone(self):
        """Issue #36: XNU reloads Q0-Q31 from the saved context on ERET, so the shim must not
        read or write live V registers (or open CPACR_EL1 to do so). Only malum_fp_lanes (fcma_fp.S) may, on
        operands from memory; test_el1_simd.py checks that it puts back what it uses."""
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(os.environ, MALUM_TOOLS="gnu"):  # only GCC's way leaves an ELF
            inject_el1_shim.compile_shim(Path(td))
            dis = subprocess.run(
                ["aarch64-linux-gnu-objdump", "-d", str(Path(td) / "malum_el1_shim.elf")],
                capture_output=True, text=True, check=True,
            ).stdout
        self.assertIn("<malum_arm64e_el1_shim>:", dis)
        insns = [line for line in dis.splitlines() if re.match(r"\s*[0-9a-f]+:\t[0-9a-f]{8} \t", line)]
        self.assertGreater(len(insns), 100)
        self.assertEqual([line for line in insns if "cpacr_el1" in line], [])
        simd = r"\b[qvdsh]\d{1,2}\b|\bfp[cs]r\b"
        helper = re.search(r"<malum_fp_lanes>:\n((?:.+\n)+?.*\tret\n)", dis).group(1).splitlines()
        outside = [line for line in insns if line not in helper]
        self.assertEqual(len(insns) - len(outside), len(helper))
        self.assertEqual([line for line in outside if re.search(simd, line)], [])
        # Inside: only v0 to v2, saved before anything else and loaded back at the end, all with interrupts off.
        ops = [line.split("\t", 2)[2].replace("\t", " ") for line in helper]
        self.assertEqual({r for op in ops for r in re.findall(r"\b[qvdsh](\d{1,2})\b", op)}, {"0", "1", "2"})
        self.assertEqual(ops[:7], ["mrs x9, daif", "msr daifset, #0x3", "sub sp, sp, #0x30", "stp q0, q1, [sp]",
                                   "str q2, [sp, #32]", "mrs x10, fpcr", "mrs x11, fpsr"])
        self.assertEqual(ops[-7:], ["ldr q2, [sp, #32]", "ldp q0, q1, [sp]", "add sp, sp, #0x30", "msr daif, x9",
                                    *ops[-3:-1], "ret"])
        for restore in ("msr fpsr, x11", "msr fpcr, x10"):
            self.assertEqual(ops.count(restore), 1)
        self.assertFalse([op for op in ops if re.match(r"bl|br|svc|hvc", op)])
        self.assertFalse([op for op in ops[7:-7] if re.search(r"\bsp\b|, x(9|10|11)$", op)
                          and not re.match(r"cmp x3, x10|msr fp[cs]r, x1[01]", op)])
        # XNU reserves x18 as the platform register (the kext gets -ffixed-x18 for the same reason).
        self.assertEqual([line for line in insns if re.search(r"\b[xw]18\b", line)], [])

    @unittest.skipUnless(os.getenv("MALUM_DYLD_01"), "set MALUM_DYLD_01 to the .01 subcaches, with : between them")
    def test_local_caches(self):
        header = {int(v, 16) for v in re.findall(r"0x([0-9a-f]{8})u", (XLATE / "corecrypto_pages.h").read_text())}
        for cache in map(Path, os.environ["MALUM_DYLD_01"].split(":")):
            build, data = pages.read_pages(cache)
            with self.subTest(build=build.name):
                self.assertEqual(set(pages.fingerprints(build, data)) - header, set())
                old = self.exercise(data, synthetic=False)
                text = slice(build.text_start - build.first_page, build.text_end - build.first_page)
                with cache.open("rb") as file:
                    file.seek(build.hmacs)
                    expected = file.read(32)
                self.assertEqual(hmac.digest(bytes(1), data[text], "sha256"), expected)
                self.assertNotEqual(hmac.digest(bytes(1), old[text], "sha256"), expected)


if __name__ == "__main__":
    unittest.main()

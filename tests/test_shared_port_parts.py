"""Parts for boards other than the Pi: GICv3 interrupts, console and core numbers in the EL1 shim, USB controllers with one
interrupter, an SD card's size, trust caches. From Sven Guenther's port to the Radxa ROCK 5B (pull request 57 of Project Malum)."""
from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

import inject_el1_shim as inj  # noqa: E402

TESTS = Path(__file__).resolve().parent


def _synthetic_kc_for_uart_tests() -> bytearray:
    """Create a minimal buffer large enough to hold the 26B131 PL011 stubs and sleh_fiq rtcPop site."""
    end_va = max(va + len(words) * 4 for va, words, _ in inj.PL011_UART_HOOKS)
    end_va = max(end_va, inj.SLEH_FIQ_RTCPOP_VA + len(inj.SLEH_FIQ_RTCPOP_ORIG) * 4)
    end_va = max(end_va, inj.LOW_RESET_MPIDR_VA + len(inj.LOW_RESET_MPIDR_ORIG) * 4)
    kc = bytearray(end_va - inj.VIRT_BASE + 64)
    struct.pack_into(
        f"<{len(inj.SLEH_FIQ_RTCPOP_ORIG)}I",
        kc,
        inj.off(inj.SLEH_FIQ_RTCPOP_VA),
        *inj.SLEH_FIQ_RTCPOP_ORIG,
    )
    struct.pack_into(
        f"<{len(inj.LOW_RESET_MPIDR_ORIG)}I",
        kc,
        inj.off(inj.LOW_RESET_MPIDR_VA),
        *inj.LOW_RESET_MPIDR_ORIG,
    )
    for va, words, _ in inj.PL011_UART_HOOKS:
        struct.pack_into(f"<{len(words)}I", kc, inj.off(va), *words)
    return kc


class TestDw8250ShimInjection(unittest.TestCase):
    def test_dw8250_hooks_validate_inject_reinject_and_restore(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            shim, syms = inj.compile_shim(Path(td))
        self.assertGreater(len(shim), 1024)
        for _, _, sym in inj.PL011_UART_HOOKS:
            self.assertIn(sym, syms)
            self.assertTrue(inj.SHIM_VA <= syms[sym] < inj.CACHE_VA)

        kc = _synthetic_kc_for_uart_tests()
        inj.check_sleh_fiq_layout(kc)

        # Default --uart pl011 leaves all 5 PL011 functions untouched
        orig_snapshot = bytes(kc)
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="pl011"), 0)
        self.assertEqual(bytes(kc), orig_snapshot)

        # --uart dw8250 patches all 5 functions cleanly
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250"), 5)
        for va, orig, sym in inj.PL011_UART_HOOKS:
            self.assertEqual(inj.branch_target(va, inj.rd32(kc, va)), syms[sym])
            tail = struct.unpack_from(f"<{len(orig) - 1}I", kc, inj.off(va + 4))
            self.assertEqual(tail, orig[1:])

        # --reinject --uart dw8250 is idempotent
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250", allow_already_patched=True), 5)

        # --reinject --uart pl011 restores original PL011 stubs
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="pl011", allow_already_patched=True), 0)
        self.assertEqual(bytes(kc), orig_snapshot)

        # Malformed surrounding instruction aborts without mutating any byte
        bad = bytearray(orig_snapshot)
        va0, _, _ = inj.PL011_UART_HOOKS[2]
        inj.wr32(bad, va0 + 8, 0xD503201F)
        bad_before = bytes(bad)
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(bad, syms, uart_mode="dw8250")
        self.assertEqual(bytes(bad), bad_before)

        # Out-of-range symbol rejected without mutating any byte
        bad_syms = dict(syms)
        bad_syms["malum_dw8250_td0"] = inj.CACHE_VA + 0x100
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(kc, bad_syms, uart_mode="dw8250")
        self.assertEqual(bytes(kc), orig_snapshot)

    def test_low_reset_mpidr_16bit_patch_reinject_restore_and_reject(self) -> None:
        kc = _synthetic_kc_for_uart_tests()
        orig = bytes(kc)
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False))
        self.assertEqual(bytes(kc), orig)

        self.assertTrue(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True))
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 4), inj.LOW_RESET_MPIDR_16BIT_INSN)
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA), inj.LOW_RESET_MPIDR_ORIG[0])
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 8), inj.LOW_RESET_MPIDR_ORIG[2])

        # Idempotent --reinject
        self.assertTrue(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True, allow_already_patched=True))
        # Restore back to stock #0xff
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False, allow_already_patched=True))
        self.assertEqual(bytes(kc), orig)

        # Malformed neighbor rejected without mutation
        bad = bytearray(orig)
        inj.wr32(bad, inj.LOW_RESET_MPIDR_VA, 0xD503201F)
        snap = bytes(bad)
        with self.assertRaises(RuntimeError):
            inj.ensure_low_reset_mpidr_mask(bad, mpidr_16bit=True)
        self.assertEqual(bytes(bad), snap)


class TestSharedParts(unittest.TestCase):
    def test_gicv3_dispatch(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"]):
                exe = Path(td) / "gicv3"
                subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", *flags, str(TESTS / "gicv3_ns_dispatch_test.c"), "-o",
                                str(exe)], check=True)
                subprocess.run([str(exe)], check=True)

    def test_single_interrupter_patches_apply_reapply_and_fail_closed(self) -> None:
        import usb_single_interrupter as usb

        base = 0x10000
        sym_bases: dict[str, int] = {}
        cursor = base
        for sym, _, _, _, _ in usb.SINGLE_INTERRUPTER_PATCHES:
            if sym not in sym_bases:
                sym_bases[sym] = cursor
                cursor += 0x4000
        kc = bytearray(cursor - base + 0x4000)
        for sym, rel, expected, _, _ in usb.SINGLE_INTERRUPTER_PATCHES:
            struct.pack_into("<I", kc, (sym_bases[sym] + rel) - base, expected)
        orig = bytes(kc)

        log1 = usb.apply_single_interrupter_patches(kc, sym_bases, virt_base=base)
        self.assertEqual(len(log1), len(usb.SINGLE_INTERRUPTER_PATCHES))
        for sym, rel, _, repl, _ in usb.SINGLE_INTERRUPTER_PATCHES:
            self.assertEqual(struct.unpack_from("<I", kc, (sym_bases[sym] + rel) - base)[0], repl)

        # Idempotent re-application succeeds
        log2 = usb.apply_single_interrupter_patches(kc, sym_bases, virt_base=base)
        self.assertEqual(len(log2), len(usb.SINGLE_INTERRUPTER_PATCHES))

        # Unexpected instruction aborts atomically without mutating any byte
        bad = bytearray(orig)
        bad_sym, bad_rel, _, _, _ = usb.SINGLE_INTERRUPTER_PATCHES[-1]
        struct.pack_into("<I", bad, (sym_bases[bad_sym] + bad_rel) - base, 0xDEADBEEF)
        bad_snap = bytes(bad)
        with self.assertRaises(RuntimeError):
            usb.apply_single_interrupter_patches(bad, sym_bases, virt_base=base)
        self.assertEqual(bytes(bad), bad_snap)

    def test_sd_card_answers(self) -> None:
        source = r"""
#include "sd_cid.hpp"
#include "sd_csd.hpp"
using namespace malum::sd;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)
int main() {
    /* CSD v2.0 (SDXC 128 GiB: C_SIZE = 249855 -> (249855+1)*1024 = 255852544 blocks = 122 GiB) */
    const uint32_t c_size = 249855u; /* 0x03CFFF */
    const uint32_t csd_v2[4] = {0u, (c_size & 0xFFFFu) << 16, (c_size >> 16) & 0x3Fu, 0x400E0032u};
    CHECK(decode_csd_blocks(csd_v2) == (static_cast<uint64_t>(c_size) + 1ULL) * 1024ULL);

    /* CSD v1.0 (SDSC: READ_BL_LEN=9 (512B), C_SIZE=3999, C_SIZE_MULT=7 (mult=512) -> 4000*512 blocks) */
    const uint32_t c1 = 3999u;
    const uint32_t csd_v1[4] = {0u, ((c1 & 0x3u) << 30) | (7u << 15), (9u << 16) | (c1 >> 2), 0x00260032u};
    CHECK(decode_csd_blocks(csd_v1) == 4000ULL * 512ULL);

    /* Invalid CSD structure (2) returns 0 */
    const uint32_t csd_bad[4] = {0u, 0u, 0u, 0x80000000u};
    CHECK(decode_csd_blocks(csd_bad) == 0ULL);

    /* raw R2 CID -> SDHCI shift -> malum::sd::decode_sdhci_cid */
    /* MID=0x1b (Samsung), OID="SM", PNM="ED2S5", PRV=0x30 (3.0) */
    const uint32_t cid_dw[4] = {0x00000001u, 0x35300000u, 0x44325335u, 0x1B534D45u};
    uint32_t cid_sdhci[4] = {};
    r2_to_sdhci(cid_dw, cid_sdhci);
    const auto id = malum::sd::decode_sdhci_cid(cid_sdhci, true);
    CHECK(id.valid && id.mid == 0x1Bu && id.oid[0] == 'S' && id.oid[1] == 'M');
    CHECK(id.pnm[0] == 'E' && id.pnm[1] == 'D' && id.pnm[2] == '2' && id.pnm[3] == 'S' && id.pnm[4] == '5');
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "csd.cpp").write_text(source)
            subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes, str(Path(td) / "csd.cpp"),
                            "-o", str(Path(td) / "csd")], check=True)
            subprocess.run([str(Path(td) / "csd")], check=True)

    def test_trustcache_merge(self) -> None:
        import trustcache_merge as tcm

        # Synthetic TCv1 (22B entries) + TCv2 (24B entries with non-zero constraint) -> sorted deduped v2
        h_a = bytes([0xAA]) * 20
        h_b = bytes([0x11]) * 20
        h_c = bytes([0x55]) * 20
        uid = bytes(range(16))
        tc1 = struct.pack("<I", 1) + uid + struct.pack("<I", 2) + (h_a + b"\x02\x00") + (h_b + b"\x02\x01")
        tc2 = struct.pack("<I", 2) + uid + struct.pack("<I", 2) + (h_a + b"\x02\x00\x05\x00") + (h_c + b"\x02\x00\x07\x00")
        merged, cnt = tcm.merge_trustcaches([tc1, tc2])
        self.assertEqual(cnt, 3)
        self.assertEqual(struct.unpack_from("<II", merged, 0), (1, 8))
        self.assertEqual(struct.unpack_from("<I", merged, 8)[0], 2)
        self.assertEqual(struct.unpack_from("<I", merged, 28)[0], 3)
        ents = [merged[32 + i * 24 : 32 + (i + 1) * 24] for i in range(3)]
        self.assertEqual([e[:20] for e in ents], [h_b, h_c, h_a])
        for e in ents:
            self.assertEqual(e[22:24], b"\x00\x00")  # constraint_category cleared
        with self.assertRaises(ValueError):
            tcm.merge_trustcaches([b"bad"])


if __name__ == "__main__":
    unittest.main()

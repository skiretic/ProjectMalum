#!/usr/bin/env python3
"""Build and inject the freestanding C++20 MediaTek MT6893 (Retroid Pocket 4 Pro) kext into macOS 27.3.1 vma2.

usage: build_mt6893_kext.py --kc-ref VMA2 --kc-in INJECTED --kc-out OUT, or --compile-only [--synthetic-kpi]

Uses the FairPlayIOKit RO/RX/RW regions of build_malum_kext.py and the same bsd_init hook. The add-on slot and the
first 16 KiB of RW stay free for malum-boot/mt6893/el1_only.py (code, --trace ring), which runs on the output of this
script. It does not scan the kext, so this script refuses HVC, SMC and implementation-defined registers in it.
"""
from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
from pathlib import Path

import gen_vma2_kpi
from build_malum_kext import (
    HOOK_BL_VA,
    HOOK_EXPECTED_INSN,
    KEXT_RO_VA,
    KEXT_RW_MAX,
    KEXT_RW_VA,
    KEXT_RX_VA,
    VIRT_BASE,
    check_kernelcache_room,
    enc_bl,
    generate_linker_script,
    inject_kext_regions,
    validate_region_sizes,
)

SOURCES = (
    ("osmetaclass_lock.cpp", "-Oz"),
    ("mt6893_entry.cpp", "-Oz"),
    ("nvram_controller.cpp", "-Oz"),
    ("mt6893_nvram.cpp", "-Oz"),
    ("mt6893_sd_power.cpp", "-Oz"),
    ("mt6893_msdc.cpp", "-O2"),
)
ENTRY = "malum_mt6893_before_find_bsd_root"
TRACE_RING_BYTES = 0x4000  # el1_only.py TRACE_RING_VA = KEXT_RW_VA, pack.py TRACE_SIZE
# malum_el1_shim.c TRAP_ABI_*, in the first words of the ring: magic, no census function, flags, no FlagM table. The flag
# lets the shim rewrite libcorecrypto's pages like any others, instead of emulating their instructions every time. That
# breaks the self-test in cc_fips_test, which build_mt6893_image.py replaces.
SHIM_POLICY = struct.pack("<4Q", 0x32534E4350415254, 0, 1, 0)
RW_VA, RW_MAX = KEXT_RW_VA + TRACE_RING_BYTES, KEXT_RW_MAX - TRACE_RING_BYTES
# Cortex-A55 and Cortex-A78: code for the A55 runs on both.
CXXFLAGS = (
    "--target=aarch64-none-elf", "-mcpu=cortex-a55", "-std=c++20", "-ffreestanding", "-nostdinc++", "-nostdlib",
    "-ffixed-x18", "-fno-unroll-loops", "-ffunction-sections", "-fdata-sections", "-mgeneral-regs-only",
    "-fno-omit-frame-pointer", "-mstrict-align", "-fno-pic", "-fno-pie", "-fno-exceptions", "-fno-rtti",
    "-fno-stack-protector", "-fno-threadsafe-statics", "-fno-use-cxa-atexit", "-fno-builtin", "-Wall", "-Wextra",
    "-Werror",
)


def build(out: Path, kc_ref: Path | None) -> tuple[bytes, bytes, bytes, dict[str, int]]:
    """Compile and link; without kc_ref against synthetic KPI addresses. Returns RO, RX, RW and the symbols."""
    here = Path(__file__).resolve().parent
    out.mkdir(parents=True, exist_ok=True)
    kpi = ["--kc", str(kc_ref)] if kc_ref else ["--synthetic"]
    subprocess.run([sys.executable, str(here / "gen_vma2_kpi.py"), "--out-dir", str(out), *kpi], check=True)
    objs = []
    for name, opt in SOURCES:
        obj = out / f"{Path(name).stem}.o"
        subprocess.run(["clang++", *CXXFLAGS, opt, f"-I{here}", f"-I{out}", "-c", str(here / name), "-o", str(obj)],
                       check=True)
        objs.append(str(obj))
    script = out / "mt6893_kext.ld"
    text = generate_linker_script(out / "vma2_kpi_addrs.ld", rw_va=RW_VA)
    script.write_text(text.replace("ENTRY(malum_pi5_before_find_bsd_root)", f"ENTRY({ENTRY})"))
    elf = out / "mt6893_kext.elf"
    subprocess.run(["ld.lld", "-T", str(script), "--gc-sections", "-z", "max-page-size=16384", "-u", ENTRY, *objs, "-o", str(elf)], check=True)

    def section(name: str) -> bytes:
        raw = out / f"mt6893_kext{name}.bin"
        subprocess.run(["llvm-objcopy", "-O", "binary", "-j", name, str(elf), str(raw)], check=True)
        data = raw.read_bytes()
        raw.unlink()
        return data

    ro, rx, rw = section(".rodata"), section(".text"), section(".data")
    nm = subprocess.run(["llvm-nm", str(elf)], check=True, capture_output=True, text=True).stdout
    syms = {p[2]: int(p[0], 16) for p in map(str.split, nm.splitlines()) if len(p) == 3}
    if not kc_ref:
        elf.unlink()  # nothing with made-up addresses is left to deploy
    return ro, rx, rw, syms


def check_instructions(rx: bytes) -> None:
    """Fail on what the vendor hypervisor or the firmware would answer, and on registers that only Apple's CPUs have."""
    for i, (insn,) in enumerate(struct.iter_unpack("<I", rx[:len(rx) & ~3])):
        call = insn & 0xFFE0001F in (0xD4000002, 0xD4000003)  # HVC, SMC
        impl_defined = insn & 0xFFD00000 == 0xD5100000 and insn >> 12 & 15 in (11, 15)
        if call or impl_defined:
            raise RuntimeError(f"instruction {insn:#010x} at {KEXT_RX_VA + i * 4:#x} cannot run on the MT6893")


def patch_hook(kc: bytearray, entry_va: int) -> None:
    offset = HOOK_BL_VA - VIRT_BASE
    current = struct.unpack_from("<I", kc, offset)[0]
    if current != HOOK_EXPECTED_INSN:
        raise RuntimeError(f"unexpected instruction {current:#010x} at {HOOK_BL_VA:#x}: already holds a kext, or "
                           "another kernel version")
    struct.pack_into("<I", kc, offset, enc_bl(HOOK_BL_VA, entry_va))


def main(argv: list[str] | None = None) -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kc-ref", type=Path, default=Path("build/work/vma2_arm64.img"),
                    help="vma2 kernelcache to take the KPI symbols from")
    ap.add_argument("--kc-in", type=Path, help="inject_el1_shim.py output")
    ap.add_argument("--kc-out", type=Path)
    ap.add_argument("--build-dir", type=Path, default=Path("build/mt6893-kext"))
    ap.add_argument("--compile-only", action="store_true", help="do not touch a kernelcache")
    ap.add_argument("--synthetic-kpi", action="store_true", help="made-up KPI addresses, needs --compile-only")
    args = ap.parse_args(argv)
    if args.synthetic_kpi and not args.compile_only:
        ap.error("--synthetic-kpi needs --compile-only")
    if not args.compile_only and not (args.kc_in and args.kc_out):
        ap.error("--kc-in and --kc-out are needed without --compile-only")

    ro, rx, rw, syms = build(args.build_dir, None if args.synthetic_kpi else args.kc_ref)
    check_instructions(rx)
    ro_span, rx_span, rw_span = (syms[f"_{n}_end"] - va for n, va in
                                 (("ro", KEXT_RO_VA), ("rx", KEXT_RX_VA), ("rw", RW_VA)))
    validate_region_sizes(len(ro), ro_span, len(rx), rx_span, rw_span, rw_max=RW_MAX)
    print(f"[MT6893-KEXT] RX {rx_span}, RO {ro_span}, RW {rw_span} bytes, entry {syms[ENTRY]:#x}")
    if args.compile_only:
        return

    kc = bytearray(args.kc_in.read_bytes())
    check_kernelcache_room(kc)
    ref_symbols, _ = gen_vma2_kpi.load_symbols(args.kc_ref)
    if "_IOFindBSDRoot" not in ref_symbols or enc_bl(HOOK_BL_VA, ref_symbols["_IOFindBSDRoot"]) != HOOK_EXPECTED_INSN:
        raise SystemExit(f"ERROR: {args.kc_ref} is not the kernel version that this script is for")
    inject_kext_regions(kc, ro, rx, rw, rw_span, rw_va=RW_VA, rw_max=RW_MAX)
    ring = KEXT_RW_VA - VIRT_BASE
    kc[ring:ring + TRACE_RING_BYTES] = SHIM_POLICY.ljust(TRACE_RING_BYTES, b"\0")
    patch_hook(kc, syms[ENTRY])
    args.kc_out.parent.mkdir(parents=True, exist_ok=True)
    partial = args.kc_out.with_name(args.kc_out.name + ".tmp")
    partial.write_bytes(kc)
    os.replace(partial, args.kc_out)
    print(f"[MT6893-KEXT] {args.kc_out}")


if __name__ == "__main__":
    main()

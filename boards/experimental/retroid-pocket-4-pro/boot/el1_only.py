#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# The way to patch the kernel is that of Malum's core/kernel/inject_el1_shim.py (cam396, MIT).
"""Make an injected 26C91 kernelcache run without an EL2 stub, with its serial console in RAM.

usage: el1_only.py IN OUT   (IN: inject_el1_shim.py --mpidr-16bit output)

On the MT6893 the vendor hypervisor holds EL2, so whatever malum_el2.c does by trapping has to be in the
kernel itself:
  - HVC calls branch to cave.S. PSCI CPU_ON goes to the firmware from there (secondary.c).
  - Apple's implementation-defined registers read as 0 and ignore writes, as in the EL2 stub. Without
    HCR_EL2.TIDCP they are undefined at EL1, or belong to the Cortex core and could trap to EL3.
  - Interrupt group 0 is left alone where the firmware owns it (GICD_CTLR.DS = 0). Touching it hangs the core in EL3.
  - Virtualization's registers at fixed physical addresses are reported absent.
  - Of the private interrupts only the timer's is enabled.
  - The console goes to the screen as well as to RAM, if boot_args describe a screen.
  - Where boot_args describe the landscape picture in RAM, screen.c copies it to the panel.
  - The kernel's memory may have holes, where the firmware lives (ram.h, ram.c).
  - The thread switch restarts the hardware watchdog, until the run limit that loader.c set.
  - The scheduler can tell big cores from small ones, once the driver says which they are (sched_big.h).
"""
from __future__ import annotations

import argparse
import os
import re
import struct
import subprocess
import sys
import tempfile
from collections.abc import Sequence
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path[:0] = [str(ROOT / folder) for folder in ("core/kernel", "boards/raspberry-pi-5/boot")]
from inject_el1_shim import CACHE_SLOT, CACHE_VA, PL011_BASE_VA, PL011_UART_HOOKS, SHIM_VA, branch_target, enc_b, enc_bl, off

CAVE_VA, CAVE_MAX = 0xFFFFFE0008D9B000, 0x10000  # build_malum_kext.py's add-on slot, empty as built
EXEC_TEXT = (0xFFFFFE0007FB4000, 0xFFFFFE000A8AC000)  # __TEXT_EXEC of all
KERNEL_TEXT = (0xFFFFFE0009F00000, 0xFFFFFE000A8AC000)  # com.apple.kernel's part of __TEXT_EXEC
HVC, SMC, NOP, MOV_X0_0 = 0xD4000002, 0xD4000003, 0xD503201F, 0xD2800000
PACIBSP = 0xD503237F  # a hint: does nothing on these cores
PROC_SELFPID_VA, PROC_SELFNAME_VA = 0xFFFFFE000A50F318, 0xFFFFFE000A50FD1C  # for message.c
# For secondary.c: LowResetVectorBase, ResetHandlerData, const_boot_args, the boot page tables, cpu_ttep. The same as in
# malum_el2.c's el2_flush_xnu_smp_handoff().
SMP_SYMBOLS = {"low_reset_vector": 0xFFFFFE0009F08000, "reset_handler_data": 0xFFFFFE000789C000,
               "kernel_boot_args": 0xFFFFFE00078B0C48, "kernel_boot_tables": 0xFFFFFE00078B0000,
               "kernel_ttep": 0xFFFFFE000793C000}
# The end of the data region that --trace uses for its ring: a counter for each core, 64 bytes apart, and one address.
CORE_DATA_VA, CORE_DATA_SIZE = 0xFFFFFE000AD91E00, 0x200
SMP_SYMBOLS |= {"core_switches": CORE_DATA_VA, "g_cores_va": CORE_DATA_VA + 0x1F8}
# For sched_big.c: the driver's word, a count, and a mark that says that this kernel has the code.
SCHED_WORD_VA, SCHED_MOVES_VA, SCHED_MARK_VA, SCHED_MARK = CORE_DATA_VA + 0x1E0, CORE_DATA_VA + 0x1E8, CORE_DATA_VA + 0x1F0, 0x6769426465686353
SCHED_COUNTS_VA = CORE_DATA_VA + 0x1A0  # behind the three numbers of core 6
SCHED_SYMBOLS = {"sched_big_word": SCHED_WORD_VA, "sched_big_moves": SCHED_MOVES_VA,
                 "sched_big_missed": SCHED_COUNTS_VA, "sched_big_pulls": SCHED_COUNTS_VA + 8,
                 "clutch_choose_thread": 0xFFFFFE0009F91B80, "pset_unlock": 0xFFFFFE0009F7F520, "cause_ast_check": 0xFFFFFE000A0E69C8,
                 "processor_array": 0xFFFFFE000793D628,
                 "choose_processor_back": 0xFFFFFE0009F99090, "processor_csw_check": 0xFFFFFE0009F90164}
SCHED_SITES = (  # site, its instruction, link, stub
    (0xFFFFFE0009F9908C, 0xD503237F, False, "sched_choose"),  # choose_processor: pacibsp
    (0xFFFFFE0009F93B80, 0x97FFF179, True, "sched_check"),  # csw_check_locked: bl sched_clutch_processor_csw_check
    (0xFFFFFE0009F94FB0, 0xB90057E9, True, "sched_select"),  # thread_select: str w9, [sp, #84]
    (0xFFFFFE0009F95340, 0x97FFF210, True, "sched_take"),  # thread_select: bl sched_clutch_choose_thread
    (0xFFFFFE0009F957FC, 0x97FFA749, True, "sched_idle"),  # thread_select: bl pset_unlock
)
SCHED_EXPECTED = (  # instructions that show the offsets of sched_big.h and what the registers hold
    (0xFFFFFE0009F991EC, 0xF9402408),  # choose_processor: ldr x8, [x0, #72], idle cores
    (0xFFFFFE0009F991F0, 0xF9403809),  # ldr x9, [x0, #112], recommended ones
    (0xFFFFFE0009F991F8, 0xF95E5408),  # ldr x8, [x0, #15528]
    (0xFFFFFE0009F99170, 0xF95E580B),  # ldr x11, [x0, #15536]
    (0xFFFFFE0009F990B0, 0xF9401028),  # ldr x8, [x1, #32], a processor's set
    (0xFFFFFE0009F99120, 0xB9406429),  # ldr w9, [x1, #100], its number
    (0xFFFFFE0009F9911C, 0x79C3C84A),  # ldrsh w10, [x2, #484], sched_pri
    (0xFFFFFE0009F92D70, 0xF9413A74),  # thread_setrun: ldr x20, [x19, #624], bound_processor
    (0xFFFFFE0009F93B74, 0xAA0003F4),  # csw_check_locked: mov x20, x0, the thread
    (0xFFFFFE0009F93B7C, 0xAA0103E0),  # mov x0, x1, the processor
    (0xFFFFFE0009F94EE4, 0xF9002FE2),  # thread_select: str x2, [sp, #88], the reason's address
    (0xFFFFFE0009F94EE8, 0xAA0103F4),  # mov x20, x1, the processor
    (0xFFFFFE0009F94EEC, 0xAA0003F9),  # mov x25, x0, the thread
    (0xFFFFFE0009F94FB4, 0xB90067E8),  # str w8, [sp, #100]
    (0xFFFFFE0009F94FB8, 0x7200011F),  # tst w8, #1
    (0xFFFFFE0009F95748, 0xB9400288),  # thread_select: ldr w8, [x20], a core's state
    (0xFFFFFE0009F95764, 0x52800082),  # mov w2, #4, idle
    (0xFFFFFE0009F957F8, 0x91020260),  # add x0, x19, #0x80, the set's lock
    (0xFFFFFE0009F95054, 0xB9402A89),  # ldr w9, [x20, #40], current_pri
    (0xFFFFFE0009F95334, 0xAA1403E0),  # mov x0, x20
    (0xFFFFFE0009F99220, 0x90FECD34),  # choose_processor: adrp x20, processor_array
    (0xFFFFFE0009F99224, 0x9118A294),  # add x20, x20, #0x628
)
ML_IO_MAP_VA, PANIC_VA = 0xFFFFFE000A0E6298, 0xFFFFFE000A87D194
SWITCH_VA = 0xFFFFFE000A0EA784  # machine_switch_context
# cons_ops[] at 0xfffffe00078b0400 has serial_putc_options, one branch to its body, and vcputc_options.
SERIAL_PUTC_VA, SERIAL_PUTC_BODY_VA, VCPUTC_VA = 0xFFFFFE000A83CAAC, 0xFFFFFE000A83D550, 0xFFFFFE000A0ADA70
# Run before there is a stack, or never return.
NO_STACK_SITES = {
    0xFFFFFE0009F0C350: MOV_X0_0,  # start: Apple CPU service 0xc1000000, must succeed
    0xFFFFFE0009F0D994: SMC,  # PSCI SYSTEM_SUSPEND
    0xFFFFFE0009F0D9AC: SMC,  # PSCI CPU_OFF
}
GICD_VA_PTR = 0xFFFFFE000ACE9098  # malum_el1_shim.c VMA2_GICD_VA_PTR, set by pe_fiq_init before its first GIC access
GROUP0_SITES = (  # pe_fiq_init, then AppleARMGIC
    (0xFFFFFE000A83AE20, 0xD518C87F, "gic_bpr0"),  # msr icc_bpr0_el1, xzr
    (0xFFFFFE000A83AE4C, 0xD518CCC8, "gic_igrpen0"),  # msr icc_igrpen0_el1, x8
    (0xFFFFFE0007FCA12C, 0xD518C87F, "gic_bpr0"),
    (0xFFFFFE0007FCA14C, 0xD518CCC8, "gic_igrpen0"),
)
PLATFORM_HVC = 0xFFFFFE0008AD3980  # AppleVirtualPlatform's only one
EXPECTED_HVC, EXPECTED_SYSREG = 37, 46  # without the shim's own HVC calls, whose number depends on its build
# --trace: (site, expected instruction or None for a vector's branch, stub, symbol for the way back)
TRACE_RING_VA = 0xFFFFFE000AD8E000  # build_malum_kext.py KEXT_RW, empty until a kext is linked in
VBAR = 0xFFFFFE0009F00000
TRACE_SITES = (
    (VBAR + 0x000, None, "trace_sync_sp0", "vec_sync_sp0"),
    (VBAR + 0x200, None, "trace_sync_spx", "vec_sync_spx"),
    (VBAR + 0x180, None, "trace_serror_sp0", "vec_serror_sp0"),
    (VBAR + 0x080, None, "trace_irq_sp0", "vec_irq_sp0"),
    (VBAR + 0x100, None, "trace_fiq_sp0", "vec_fiq_sp0"),
    (0xFFFFFE0009F0C370, 0xD2A00600, "trace_mmu", "site_mmu"),
    (0xFFFFFE000A88B444, PACIBSP, "trace_arm_init", "site_arm_init"),
    (PANIC_VA, PACIBSP, "trace_panic", "site_panic"),
)
# AppleVirtualPlatformARMPE's readDMAConfigRegister and readStringRegisters: Virtualization's registers at the fixed
# physical addresses 0x4ffff8 and 0x4006cc. Both return 0 when there are none, and their callers expect that.
VZ_REGISTER_READERS = (0xFFFFFE0008AD5E5C, 0xFFFFFE0008AD600C)
RET = 0xD65F03C0
# AppleARMGICv3::initBankedInterface enables the private interrupts 16 to 31. Some of them are always asserted on the
# MT6893 and have no driver, so they would interrupt forever. Only the virtual timer, 27, is used.
PPI_LOOP = ((0xFFFFFE0007FCA0E4, 0x52800214, 0x52800374),  # mov w20, #16 -> #27
            (0xFFFFFE0007FCA114, 0x7100829F, 0x7100729F))  # cmp w20, #32 -> #28
# For screen.c, from video_console.c, debug.c and io_map.c as compiled into this kernel. The two calls of gc_scroll_up are
# in gc_putc_normal: line feed and line wrap. Both then read the bottom of the scroll region again, for the new row;
# they take screen_scroll's result instead.
SCREEN_SYMBOLS = {
    "gc_x": 0xFFFFFE000ACC9978, "gc_y": 0xFFFFFE000ACC997C, "gc_enabled": 0xFFFFFE000ACC9964,
    "gc_escape": 0xFFFFFE000AC4D428, "gc_columns": 0xFFFFFE000ACC9C38, "gc_rows": 0xFFFFFE000ACC9C3C,
    "gc_attributes": 0xFFFFFE000ACC9C40, "gc_characters": 0xFFFFFE000ACC9C48, "gc_colors": 0xFFFFFE000ACC9C50,
    "gc_color": 0xFFFFFE000ACC9C58, "vc_background": 0xFFFFFE000ACCA000,
    "panics": 0xFFFFFE000ACA21B0, "debugger_entries": 0xFFFFFE000AC946B8,
    "lck_ticket_lock": 0xFFFFFE0009F7F03C, "lck_ticket_unlock": 0xFFFFFE0009F7F520,
    "kernel_memmove": 0xFFFFFE000A899AF0, "gc_scroll_up": 0xFFFFFE000A0AFF20, "io_map": 0xFFFFFE000A0DE024,
    "debugger_cpu": 0xFFFFFE000ABDC0D8,
}
SCREEN_CALLS = (  # site, link, what it calls now, what it calls then
    (0xFFFFFE000A0ADADC, True, "lck_ticket_lock", "screen_lock"),  # vcputc_options
    (0xFFFFFE000A0AE14C, False, "lck_ticket_unlock", "screen_unlock"),
    (0xFFFFFE000A0AFB04, True, "gc_scroll_up", "screen_scroll"),  # line feed
    (0xFFFFFE000A0AFC3C, True, "gc_scroll_up", "screen_scroll"),  # line wrap
    (0xFFFFFE000A0B3650, True, "io_map", "screen_map"),  # initialize_screen
)
# The end of gc_enable: str w8, [x9, #gc_enabled], where x30 and the registers that a call may change are free.
GC_ENABLED_STORE = (0xFFFFFE000A0B4778, 0xB9096528)
SCREEN_WORDS = (
    (0xFFFFFE000A0AFB08, 0xB94C6A88, 0x2A0003E8),  # ldr w8, [x20, #bottom] -> mov w8, w0
    (0xFFFFFE000A0AFC40, 0xAA1603E0, 0x2A0003E8),  # mov x0, x22 -> mov w8, w0
    (0xFFFFFE000A0AFC44, 0xB94C6AA8, 0xAA1603E0),  # ldr w8, [x21, #bottom] -> mov x0, x22
)
# For ram.c, from arm_vm_init.c and vm_resident.c.
RAM_SYMBOLS = {
    "gVirtBase": 0xFFFFFE0007975B50, "gPhysBase": 0xFFFFFE0007979858, "vm_pages": 0xFFFFFE00078B0A30,
    "vm_pages_first_pnum": 0xFFFFFE00078B0A24, "arm_vm_page_granular_prot": 0xFFFFFE000A0DA7D8,
    "vm_page_release_startup": 0xFFFFFE000A078664, "vm_first_phys": 0xFFFFFE000793C150, "pp_attr_table": 0xFFFFFE00078B09F8,
}
RAM_CALLS = (  # site, what it calls now, what it calls then
    (0xFFFFFE000A0DDA8C, "arm_vm_page_granular_prot", "ram_map"),  # arm_vm_physmap_slide
    (0xFFFFFE000A07822C, "vm_page_release_startup", "ram_release"),  # pmap_startup, the first page
    (0xFFFFFE000A0784B0, "vm_page_release_startup", "ram_release"),  # and all others
)
# a76_cache.S begins its cleaning by physical address with cbz x14, its only one. ram_clean goes before it.
CBZ_X14, CBZ_X14_MASK = 0xB400000E, 0xFF00001F
# --strict: DC CVAC, CVAU, CIVAC of [x0] -> ldr xzr, [x0]
CLEANS, LOAD_XZR = (0xD50B7A20, 0xD50B7B20, 0xD50B7E20), 0xF940001F
# _start: ldr x24, [x20, #24], the size of the memory in boot_args -> [x20, #BA_EARLY_MAP]
EARLY_MAP_LOAD = (0xFFFFFE0009F0C094, 0xF9400E98, 0xF9400298 | 0xF00 // 8 << 10)
# No data, no FP registers and nothing that needs relocation: only .text is taken.
CFLAGS = ("-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-pic", "-mcpu=cortex-a55", "-mgeneral-regs-only",
          "-mstrict-align", "-ffixed-x18", "-fno-stack-protector", "-fno-builtin", "-fno-tree-loop-distribute-patterns",
          "-fno-asynchronous-unwind-tables", "-fno-jump-tables")
# The Cortex-A78 (erratum 4193791, CVE-2025-10263, r0p0 to r1p2) and the Cortex-A55 (2441007, r0p0 to r2p0): a store of another core may
# still go to the old page after TLBI and DSB. Arm's workaround: one more broadcast TLBI and a DSB after that DSB, for any number of
# TLBIs that it completes. See repeat_tlbi().
TLBI_IS, TLBI_IS_MASK, DSB_ISH = 0xD5088300, 0xFFFFFF00, 0xD5033B9F  # TLBI <op>IS, Xt
TLBI_VALE1IS_XZR, RET = 0xD50883BF, 0xD65F03C0
EXPECTED_TLBI = 21
# flush_mmu_tlb_region_asid_async: its four loops over the pages, which all end at the same RET
LOOP_TLBI = (0xFFFFFE000A0BDA18, 0xFFFFFE000A0BDA54, 0xFFFFFE000A0BDA78, 0xFFFFFE000A0BDA9C)
LOOP_EXIT = 0xFFFFFE000A0BDAAC
UART_NAMES = {"malum_dw8250_rd0": "ramlog_rd0", "malum_dw8250_rr0": "ramlog_rr0", "malum_dw8250_td0": "ramlog_td0",
              "malum_dw8250_tr0": "ramlog_tr0", "malum_dw8250_init": "ramlog_init"}


def build_cave(clean_rest: int = CACHE_VA, symbols: dict[str, int] | None = None, wrap: bool = False) -> tuple[bytes, dict[str, int]]:
    """Link cave.S, and trace.S when the symbols it branches back to are given."""
    prefix = os.environ.get("CROSS_COMPILE", "aarch64-linux-gnu-")
    with tempfile.TemporaryDirectory() as td:
        elf, raw = Path(td) / "cave.elf", Path(td) / "cave.bin"
        subprocess.run([prefix + "gcc", *CFLAGS, "-nostdlib", "-static", "-Wl,--build-id=none", f"-Wl,-Ttext={CAVE_VA:#x}",
                        f"-Wl,--defsym=g_pl011_base={PL011_BASE_VA:#x}",
                        f"-Wl,--defsym=g_gicd_va={GICD_VA_PTR:#x}", f"-Wl,--defsym=ml_io_map={ML_IO_MAP_VA:#x}",
                        f"-Wl,--defsym=panic={PANIC_VA:#x}", f"-Wl,--defsym=wdt_switch_back={SWITCH_VA + 4:#x}",
                        f"-Wl,--defsym=serial_putc_body={SERIAL_PUTC_BODY_VA:#x}",
                        f"-Wl,--defsym=vcputc_options={VCPUTC_VA:#x}", "-Wl,-e,el1_hvc",
                        f"-Wl,--defsym=proc_selfpid={PROC_SELFPID_VA:#x}",
                        f"-Wl,--defsym=proc_selfname={PROC_SELFNAME_VA:#x}",
                        *[f"-Wl,--defsym={k}={v:#x}" for k, v in (SMP_SYMBOLS | SCREEN_SYMBOLS | RAM_SYMBOLS | SCHED_SYMBOLS
                                                                 | {"a76_clean_rest": clean_rest}).items()],
                        f"-Wa,--defsym,TRACE_WRAP={int(wrap)}",
                        *[str(HERE / name) for name in ("cave.S", "message.c", "secondary.c", "screen.c", "../kext/rotate.c", "ram.c", "sched_big.c")],
                        *([str(HERE / "trace.S")] if symbols else []),
                        *[f"-Wl,--defsym={k}={v:#x}" for k, v in (symbols or {}).items()], "-o", str(elf)], check=True)
        sections = subprocess.run([prefix + "readelf", "-SW", str(elf)], check=True, capture_output=True, text=True).stdout
        if any(f" {name}" in sections for name in (".rodata", ".data", ".bss", ".got")):
            raise RuntimeError("the EL1-only code has data outside .text")
        subprocess.run([prefix + "objcopy", "-O", "binary", "-j", ".text", str(elf), str(raw)], check=True)
        out = subprocess.run([prefix + "nm", str(elf)], check=True, capture_output=True, text=True).stdout
        return raw.read_bytes(), {p[2]: int(p[0], 16) for p in map(str.split, out.splitlines()) if len(p) == 3}


def is_impl_defined(insn: int) -> bool:
    """MRS or MSR (register) with op0 = 3 and CRn 11 or 15."""
    return (insn & 0xFFD00000) == 0xD5100000 and (insn >> 12) & 15 in (11, 15)


def trace_symbols(kc: bytearray) -> dict[str, int]:
    out = {"trace_ring": TRACE_RING_VA}
    for va, expected, _stub, back in TRACE_SITES:
        insn = struct.unpack_from("<I", kc, off(va))[0]
        target = branch_target(va, insn)
        if expected is None and target is not None:
            out[back] = target
        elif insn == expected:
            out[back] = va
        else:
            raise RuntimeError(f"unexpected instruction {insn:#010x} at trace site {va:#x}")
    return out


def broadcast_tlbis(kc: bytes) -> dict[int, int]:
    """{address: instruction} in all code of the kernel file, which is one segment."""
    found, at = [], 32
    for _ in range(struct.unpack_from("<I", kc, 16)[0]):
        cmd, size = struct.unpack_from("<2I", kc, at)
        if cmd == 0x19:  # LC_SEGMENT_64
            va, vmsize, _fileoff, _filesize, maxprot, prot = struct.unpack_from("<4Q2i", kc, at + 24)
            if (maxprot | prot) & 4:
                found.append((va, va + vmsize))
        at += size
    if found != [EXEC_TEXT]:
        raise RuntimeError(f"the kernel's code is not where it was: {[tuple(map(hex, f)) for f in found]}")
    lo, hi = EXEC_TEXT
    code = bytes(kc[off(lo):off(hi)])
    if len(code) != hi - lo:
        raise RuntimeError("the kernel file is cut off")
    at = [m.start() - 2 for m in re.finditer(rb"[\x08-\x0f]\xd5", code) if m.start() % 4 == 2]  # the upper half of each SYS, op0 = 1
    return {lo + i: insn for i in at if is_broadcast_tlbi(insn := struct.unpack_from("<I", code, i)[0])}


def is_broadcast_tlbi(insn: int) -> bool:
    """TLBI for more than this core, also in the forms that this kernel does not have: outer shareable, ranges, nXS, EL2, EL3."""
    op1, crn, crm = insn >> 16 & 7, insn >> 12 & 15, insn >> 8 & 15
    return insn & 0xFFF80000 == 0xD5080000 and crn in (8, 9) and not (op1 == 0 and crm in (6, 7))


def repeat_tlbi(kc: bytearray, at: int) -> bytes:
    """Has every broadcast TLBI done twice, with a DSB in between, by code at `at`. The kernel's own DSB completes the second one."""
    sites = list(broadcast_tlbis(kc).items())
    if len(sites) != EXPECTED_TLBI or any(w & TLBI_IS_MASK != TLBI_IS for _, w in sites):
        raise RuntimeError(f"expected {EXPECTED_TLBI} inner shareable TLBI, found {[(hex(va), hex(w)) for va, w in sites]}")
    if struct.unpack_from("<I", kc, off(LOOP_EXIT))[0] != RET:
        raise RuntimeError(f"no RET at {LOOP_EXIT:#x}")
    code = bytearray()
    for va, insn in sites:
        if va in LOOP_TLBI:
            continue
        struct.pack_into("<I", kc, off(va), enc_b(va, at + len(code)))
        code += struct.pack("<4I", insn, DSB_ISH, insn, enc_b(at + len(code) + 12, va + 4))
    struct.pack_into("<I", kc, off(LOOP_EXIT), enc_b(LOOP_EXIT, at + len(code)))  # once for all pages of a loop
    return bytes(code) + struct.pack("<3I", DSB_ISH, TLBI_VALE1IS_XZR, RET)


def check_tlbi(kc: bytes) -> int:
    """Raises if a broadcast TLBI in the finished kernel is not followed by a second one, whoever put it there. Returns how many
    there are, without the second ones."""
    found = broadcast_tlbis(kc)

    def word(va: int) -> int:
        return struct.unpack_from("<I", kc, off(va))[0] if EXEC_TEXT[0] <= va < EXEC_TEXT[1] else 0

    exit_code = branch_target(LOOP_EXIT, word(LOOP_EXIT))
    loops = exit_code is not None and [word(exit_code + i) for i in (0, 4, 8)] == [DSB_ISH, TLBI_VALE1IS_XZR, RET]
    second, count, single = {exit_code + 4} if loops else set(), 0, []
    for va, insn in found.items():
        if va in second:
            continue
        count += 1
        if va in LOOP_TLBI and loops:
            continue
        back = branch_target(va + 12, word(va + 12))
        if (word(va + 4), word(va + 8)) == (DSB_ISH, insn) and back is not None and branch_target(back - 4, word(back - 4)) == va:
            second.add(va + 8)
            continue
        single.append(f"{va:#x} ({insn:#x})")
    if single or not count:
        raise RuntimeError("broadcast TLBI without the second one that the Cortex-A78 needs (erratum 4193791): "
                           + (", ".join(single) or "none found at all"))
    return count


def patch(kc: bytearray, trace: bool = False, trace_calls: Sequence[tuple[int, int]] = (),
          trace_last: bool = False, trace_entries: Sequence[int] = (),
          strict: bool = False) -> dict[str, int]:
    for va in (PROC_SELFPID_VA, PROC_SELFNAME_VA):
        if struct.unpack_from("<I", kc, off(va))[0] != PACIBSP:
            raise RuntimeError(f"unexpected instruction at {va:#x}")
    slot = struct.unpack_from(f"<{CACHE_SLOT // 4}I", kc, off(CACHE_VA))
    cleaning = [CACHE_VA + i * 4 for i, w in enumerate(slot) if w & CBZ_X14_MASK == CBZ_X14]
    if len(cleaning) != 1:
        raise RuntimeError("a76_cache.S is not the one that ram_clean expects")
    cave, syms = build_cave(cleaning[0] + 4, trace_symbols(kc) if trace else None, trace_last or bool(trace_calls or trace_entries))
    if any(kc[off(CAVE_VA):off(CAVE_VA) + CAVE_MAX]) and kc[off(CAVE_VA):off(CAVE_VA) + 4] == cave[:4]:
        raise RuntimeError("this kernelcache already has the EL1-only patches")
    if any(kc[off(CORE_DATA_VA):off(CORE_DATA_VA) + CORE_DATA_SIZE]):
        raise RuntimeError(f"the data for the cores at {CORE_DATA_VA:#x} is in use")
    code, at = bytearray(cave), CAVE_VA + len(cave)
    counts = {"hvc": 0, "sysreg": 0}
    lo, hi = KERNEL_TEXT
    words = struct.unpack_from(f"<{(hi - lo) // 4}I", kc, off(lo))
    sites = [(lo + i * 4, w) for i, w in enumerate(words) if w == HVC or is_impl_defined(w)]
    sites.append((PLATFORM_HVC, struct.unpack_from("<I", kc, off(PLATFORM_HVC))[0]))
    shim = struct.unpack_from(f"<{(CACHE_VA - SHIM_VA) // 4}I", kc, off(SHIM_VA))
    shim_hvc = [SHIM_VA + i * 4 for i, w in enumerate(shim) if w == HVC]

    def call_stub(va: int, routine: str) -> None:
        """Replace the instruction at va with a call that saves x30 around the routine."""
        nonlocal at
        code.extend(struct.pack("<4I", 0xF81F0FFE, enc_bl(at + 4, syms[routine]), 0xF84107FE,
                                enc_b(at + 12, va + 4)))  # str x30, [sp, #-16]!; bl; ldr x30, [sp], #16; b
        struct.pack_into("<I", kc, off(va), enc_b(va, at))
        at += 16

    for va, insn in sites:
        if insn == HVC:
            counts["hvc"] += 1
            if va in NO_STACK_SITES:
                struct.pack_into("<I", kc, off(va), NO_STACK_SITES[va])
            else:
                call_stub(va, "el1_hvc")
        elif is_impl_defined(insn):
            counts["sysreg"] += 1
            new = 0xAA1F03E0 | (insn & 31) if insn & (1 << 21) else NOP  # mov xt, xzr
            struct.pack_into("<I", kc, off(va), new)
        else:
            raise RuntimeError(f"unexpected instruction {insn:#010x} at {va:#x}")
    if counts != {"hvc": EXPECTED_HVC, "sysreg": EXPECTED_SYSREG}:
        raise RuntimeError(f"expected {EXPECTED_HVC} HVC and {EXPECTED_SYSREG} register sites, found {counts}")
    for va in shim_hvc:
        call_stub(va, "el1_hvc")
    counts["shim hvc"] = len(shim_hvc)
    for va, expected, routine in GROUP0_SITES:
        if struct.unpack_from("<I", kc, off(va))[0] != expected:
            raise RuntimeError(f"unexpected instruction at the interrupt group 0 site {va:#x}")
        call_stub(va, routine)
    for va in VZ_REGISTER_READERS:
        if struct.unpack_from("<I", kc, off(va))[0] != PACIBSP:
            raise RuntimeError(f"unexpected instruction at {va:#x}")
        struct.pack_into("<2I", kc, off(va), MOV_X0_0, RET)
    for va, expected, new in PPI_LOOP:
        if struct.unpack_from("<I", kc, off(va))[0] != expected:
            raise RuntimeError(f"unexpected instruction at {va:#x}")
        struct.pack_into("<I", kc, off(va), new)
    for va, words, name in PL011_UART_HOOKS:
        if struct.unpack_from(f"<{len(words)}I", kc, off(va)) != words:
            raise RuntimeError(f"unexpected serial code at {va:#x}: inject with --uart pl011")
        struct.pack_into("<I", kc, off(va), enc_b(va, syms[UART_NAMES[name]]))
    if struct.unpack_from("<I", kc, off(SWITCH_VA))[0] != PACIBSP:
        raise RuntimeError(f"unexpected instruction at the thread switch {SWITCH_VA:#x}")
    struct.pack_into("<I", kc, off(SWITCH_VA), enc_b(SWITCH_VA, syms["wdt_switch"]))
    if (struct.unpack_from("<I", kc, off(SERIAL_PUTC_VA))[0] != enc_b(SERIAL_PUTC_VA, SERIAL_PUTC_BODY_VA)
            or struct.unpack_from("<I", kc, off(VCPUTC_VA))[0] != PACIBSP):
        raise RuntimeError("unexpected instructions in the console's output functions")
    struct.pack_into("<I", kc, off(SERIAL_PUTC_VA), enc_b(SERIAL_PUTC_VA, syms["console_both"]))
    for va, link, old, new in SCREEN_CALLS:
        encode = enc_bl if link else enc_b
        if struct.unpack_from("<I", kc, off(va))[0] != encode(va, SCREEN_SYMBOLS[old]):
            raise RuntimeError(f"unexpected instruction in the video console at {va:#x}")
        struct.pack_into("<I", kc, off(va), encode(va, syms[new]))
    for va, expected, new in (*SCREEN_WORDS, (*GC_ENABLED_STORE, enc_bl(GC_ENABLED_STORE[0], syms["screen_enable"]))):
        if struct.unpack_from("<I", kc, off(va))[0] != expected:
            raise RuntimeError(f"unexpected instruction in the video console at {va:#x}")
        struct.pack_into("<I", kc, off(va), new)
    for va, old, new in RAM_CALLS:
        if struct.unpack_from("<I", kc, off(va))[0] != enc_bl(va, RAM_SYMBOLS[old]):
            raise RuntimeError(f"unexpected instruction in the memory set-up at {va:#x}")
        struct.pack_into("<I", kc, off(va), enc_bl(va, syms[new]))
    struct.pack_into("<I", kc, off(cleaning[0]), enc_b(cleaning[0], syms["ram_clean"]))
    va, expected, new = EARLY_MAP_LOAD
    if struct.unpack_from("<I", kc, off(va))[0] != expected:
        raise RuntimeError(f"unexpected instruction in the kernel's start at {va:#x}")
    struct.pack_into("<I", kc, off(va), new)
    for va, expected in (*SCHED_EXPECTED, *(site[:2] for site in SCHED_SITES)):
        if struct.unpack_from("<I", kc, off(va))[0] != expected:
            raise RuntimeError(f"unexpected instruction in the scheduler at {va:#x}")
    for va, _expected, link, stub in SCHED_SITES:
        struct.pack_into("<I", kc, off(va), (enc_bl if link else enc_b)(va, syms[stub]))
    struct.pack_into("<Q", kc, off(SCHED_MARK_VA), SCHED_MARK)
    if trace:
        for va, _expected, stub, _back in TRACE_SITES:
            struct.pack_into("<I", kc, off(va), enc_b(va, syms[stub]))
    for start, end in trace_calls:  # every BL in the range goes through a stub that records it
        for va in range(start, end, 4):
            insn = struct.unpack_from("<I", kc, off(va))[0]
            if insn >> 26 != 0x25:
                continue
            code += struct.pack("<4I", 0xA9BF7BF0, enc_bl(at + 4, syms["trace_call"]), 0xA8C17BF0,
                                enc_b(at + 12, branch_target(va, insn)))  # stp x16, x30, [sp, #-16]!; bl; ldp; b
            struct.pack_into("<I", kc, off(va), enc_bl(va, at))
            at += 16
    for va in trace_entries:  # a function's PACIBSP: the record's return address is its caller
        if struct.unpack_from("<I", kc, off(va))[0] != PACIBSP:
            raise RuntimeError(f"no PACIBSP at {va:#x}")
        code += struct.pack("<4I", 0xA9BF7BF0, enc_bl(at + 4, syms["trace_call"]), 0xA8C17BF0, enc_b(at + 12, va + 4))
        struct.pack_into("<I", kc, off(va), enc_b(va, at))
        at += 16
    code += repeat_tlbi(kc, at)  # after everything else, over all code of the kernel and the kexts
    if len(code) > CAVE_MAX:
        raise RuntimeError(f"EL1-only code is {len(code):#x} bytes, max {CAVE_MAX:#x}")
    kc[off(CAVE_VA):off(CAVE_VA) + len(code)] = code
    counts["tlbi"] = check_tlbi(kc)
    if strict:
        words = struct.unpack_from(f"<{len(kc) // 4}I", kc, 0)
        sites = [(i * 4, w & 31) for i, w in enumerate(words) if w & ~31 in CLEANS]
        for at, register in sites:
            struct.pack_into("<I", kc, at, LOAD_XZR | register << 5)
        counts["strict"] = len(sites)
    return counts


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("kc_in", type=Path)
    ap.add_argument("kc_out", type=Path)
    ap.add_argument("--trace", action="store_true", help="record early exceptions and panics (breaks user space)")
    ap.add_argument("--trace-calls", action="append", default=[], metavar="START:END", type=lambda v: tuple(
        int(x, 16) for x in v.split(":")), help="with --trace: record every call made from this code")
    ap.add_argument("--trace-entry", action="append", default=[], metavar="ADDRESS", type=lambda v: int(v, 16),
                    help="with --trace: record every entry to the function whose PACIBSP is here")
    ap.add_argument("--trace-last", action="store_true", help="with --trace: keep the last records, not the first")
    ap.add_argument("--strict", action="store_true",
                    help="for QEMU only, whose cache maintenance never faults: load from each address instead of cleaning it")
    a = ap.parse_args()
    if (a.trace_calls or a.trace_entry or a.trace_last) and not a.trace:
        ap.error("--trace-calls, --trace-entry and --trace-last need --trace")
    kc = bytearray(a.kc_in.read_bytes())
    counts = patch(kc, a.trace, a.trace_calls, a.trace_last, a.trace_entry, a.strict)
    a.kc_out.write_bytes(kc)
    print(f"[EL1-ONLY] {counts['hvc']} + {counts['shim hvc']} HVC and {counts['sysreg']} register sites, {counts['tlbi']} TLBI twice -> {a.kc_out}")


if __name__ == "__main__":
    main()

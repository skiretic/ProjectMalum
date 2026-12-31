#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Print the console that loader.c and the macOS kernel left in RAM. Run on the device as root, or give it a dump."""
import mmap
import os
import struct
import sys
from pathlib import Path

LOG_PA, LOG_SIZE, TRACE_SIZE, LOG_MAGIC = 0x2000E0000, 0x14000, 0x4000, 0x474F4C3339383654
ROWS_AT = 0x18118  # crash_report.h, CR_ROWS
CORES_AT, CORES_SIZE, CORES_MAGIC = 0x1D000, 0x900, 0x5345524F43383654  # cores.h
WINDOW = 0x20000
if len(sys.argv) > 1:
    raw = Path(sys.argv[1]).read_bytes()
else:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
    with mmap.mmap(fd, WINDOW, mmap.MAP_SHARED, mmap.PROT_READ, offset=LOG_PA) as memory:
        raw = memory[:]
TEXT, TAIL = 0x180, 0x4000  # ramlog.h
magic, count, size, beats, _, wdt, _, last, kicks, start, test, test_at, alive, hz, disp, _, checks, frames, \
    frame_at, scanout, kicked, unknown, rewritten, crumbs = struct.unpack_from("<24Q", raw)
if (magic ^ LOG_MAGIC).bit_count() > 4:
    sys.exit(f"no log here (first word {magic:#x})")
print(f"--- {count} bytes, room for {size}, monitor beats {beats}", file=sys.stderr)
size = LOG_SIZE - TEXT
text = raw[TEXT:TEXT + min(count, size)]
if count > size:  # the end is a ring
    head, ring, at = text[:-TAIL], text[-TAIL:], (count - size) % TAIL
    text = head + f"\n--- {count - size} bytes lost here ---\n".encode() + ring[at:] + ring[:at]
sys.stdout.write(text.decode("latin1").replace("\r", ""))
if start and hz:
    print(f"\n--- watchdog: mapped {wdt:#x}, {kicks} restarts, the last at {(kicked - start) / hz:.1f} s, "
          f"none after {(last - start) / hz:.1f} s")
    if disp:
        print(f"--- display: new frames at {frames} of {checks} looks, the last at {(frame_at - start) / hz:.1f} s, "
              f"on screen {scanout:#x}")
    if test:
        print(f"--- test {test} at {(test_at - start) / hz:.1f} s" + (f", hang seen until {(alive - start) / hz:.1f} s" if alive else ""))

panel, panel_va, _, _, _, _, full, full_ticks, full_max, cells, cell_ticks, cell_max, scrolls, scroll_ticks = \
    struct.unpack_from("<14Q", raw, 0x100)
if panel and panel_va and full and cells and hz:  # screen.c
    ms = 1000 / hz
    print(f"--- landscape: {full} full copies to the panel, {full_ticks / full * ms:.2f} ms each, at most {full_max * ms:.2f} ms; "
          f"{cells} characters, {cell_ticks / cells * ms * 1000:.1f} us each, at most {cell_max * ms * 1000:.0f} us; "
          f"{scrolls} scrolls, {scroll_ticks / max(scrolls, 1) * ms:.2f} ms each; "
          f"{(full_ticks + cell_ticks + scroll_ticks) / hz:.2f} s in all")
print(f"--- EL1 shim: {rewritten} code pages rewritten, {unknown} unknown instructions, {crumbs} other messages")
if unknown:
    print("--- unknown:", *(f"{insn:#010x}" for insn in struct.unpack_from("<12I", raw, 0xC0) if insn))



def print_rows(rows: int) -> None:
    print(f"--- clocks: last asked for rows {rows & 0xFF}, {rows >> 8 & 0xFF}, {rows >> 16 & 0xFF}"
          + (", back at the start rows for good" if rows >> 24 & 1 else ""))


if len(raw) >= CORES_AT + CORES_SIZE and (struct.unpack_from("<Q", raw, CORES_AT)[0] ^ CORES_MAGIC).bit_count() <= 4:
    _, _, _, shift, mask, _, mhz, boot = struct.unpack_from("<8Q", raw, CORES_AT)
    print(f"--- cores: mask {mask:#x}, started by core {boot}, MHz limits {mhz & 0xFFFF},{mhz >> 16 & 0xFFFF},{mhz >> 32 & 0xFFFF}")
    if (rows := struct.unpack_from("<Q", raw, CORES_AT + 80)[0]) >> 63:  # CH_ROWS
        print_rows(rows)
    stages = ("never arrived", "arrived", "interrupts cleared", "clock looked at", "went on to the kernel",
              "REFUSED: its counter differs from the first core's")
    names = "midr mpidr revidr ctr clidr pfr0 pfr1 isar0 isar1 mmfr0 mmfr1 mmfr2".split()
    ids = {}
    for core in range(8):
        r = struct.unpack_from("<32Q", raw, CORES_AT + 0x100 * (core + 1))
        _, asked, answer, stage, entered, left, el, sctlr, freq, gic, khz = r[:11]
        if not (asked or r[10]):
            continue
        if core == boot:
            note = "the first core"
        elif answer:
            note = f"PSCI refused: {answer - (1 << 64) if answer >> 63 else answer}"
        else:
            note = stages[stage] if stage < len(stages) else f"stage {stage:#x}"
            if stage and freq:
                note += f", {(entered - asked) / freq * 1e6:.0f} us after the request and {(left - entered) / freq * 1e6:.0f} us here"
            note += f", interrupts left over: enabled {gic >> 32:#x} pending {gic & 0xFFFFFFFF:#x}, SCTLR {sctlr:#x}"
        print(f"--- core {core}: {note}; EL{el}, {r[26] / 1000:.0f} MHz by the cycle counter, {khz / 1000:.0f} by additions, timer {freq} Hz")
        if r[27] and freq:
            print(f"---   in macOS: {2048 * 64 * freq / r[27] / 1e6:.0f} MHz, {r[27]} ticks for 131072 additions")
        if state := r[23]:
            print(f"---   clock firmware: row {state >> 8 & 0xFF}, wanted {state & 0xFF}, "
                  f"cluster {('off asked', 'on asked', 'mark unknown', 'settled')[state >> 16 & 3]}, {state >> 32} kHz")
        offset = r[25] - (1 << 64) if r[25] >> 63 else r[25]
        print(f"---   {r[24]} thread switches, CNTPCT - CNTVCT " + ("NOT READ" if r[25] == 1 << 63 else f"{offset} ticks"))
        if any(r[11:23]):
            ids[core] = dict(zip(names, r[11:23]))
    for name in names:
        values = {core: v[name] for core, v in ids.items()}
        if name == "midr" or name != "mpidr" and len(set(values.values())) > 1:
            print(f"---   {name}:", *(f"{core}={v:#x}" for core, v in values.items()))
elif len(raw) >= ROWS_AT + 8 and (rows := struct.unpack_from("<Q", raw, ROWS_AT)[0]) >> 63:
    print_rows(rows)  # the first stage has cleared the cores' page after the reset

EXCEPTION = ("esr", "elr", "far", "sp", "lr", "spsr")
KINDS = {  # trace.S and loader.c: name, fields
    1: ("exception (SP0)", EXCEPTION), 2: ("exception (SPx)", EXCEPTION), 3: ("SError", EXCEPTION),
    4: ("IRQ", ("caller", "elr", "irq", "sp", "caller2", "spsr")), 5: ("FIQ", EXCEPTION),
    10: ("MMU on", EXCEPTION), 11: ("arm_init", EXCEPTION),
    20: ("panic", ("format", "arg0", "arg1", "arg2", "caller", "arg3")),
    30: ("call", ("x0", "x1", "-", "sp", "return", "daif")),
    40: ("GIC", ("ctlr:waker", "group:enabled", "pending:active", "sgi_prio", "ppi_prio")),
}
if beats:
    records = [struct.unpack_from("<8Q", raw, at) for at in range(LOG_SIZE + 64, LOG_SIZE + TRACE_SIZE - 64, 64)]
    for kind, *values, ticks in sorted((r for r in records if r[0]), key=lambda r: r[7]):
        name, fields = KINDS.get(kind, (kind, EXCEPTION))
        print(f"[trace {ticks}] {name}", *(f"{n}={v:#x}" for n, v in zip(fields, values)))

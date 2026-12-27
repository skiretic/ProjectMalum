#!/usr/bin/env python3
"""Print the console that loader.c and the macOS kernel left in RAM. Run on the device as root, or give it a dump."""
import mmap
import os
import struct
import sys
from pathlib import Path

LOG_PA, LOG_SIZE, TRACE_SIZE, LOG_MAGIC = 0x2000E0000, 0x14000, 0x4000, 0x474F4C3339383654
if len(sys.argv) > 1:
    raw = Path(sys.argv[1]).read_bytes()
else:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
    with mmap.mmap(fd, LOG_SIZE + TRACE_SIZE, mmap.MAP_SHARED, mmap.PROT_READ, offset=LOG_PA) as memory:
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
    print("--- unknown:", *(f"{insn:#010x}" for insn in struct.unpack_from("<16I", raw, 0xC0) if insn))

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

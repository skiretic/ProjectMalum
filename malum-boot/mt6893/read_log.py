#!/usr/bin/env python3
"""Print the console that loader.c and the macOS kernel left in RAM. Run on the device as root."""
import mmap
import os
import struct
import sys

LOG_PA, LOG_SIZE, TRACE_SIZE, LOG_MAGIC = 0x2000E0000, 0x14000, 0x4000, 0x474F4C3339383654
fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
with mmap.mmap(fd, LOG_SIZE + TRACE_SIZE, mmap.MAP_SHARED, mmap.PROT_READ, offset=LOG_PA) as memory:
    raw = memory[:]
magic, count, size, beats = struct.unpack_from("<4Q", raw)
if bin(magic ^ LOG_MAGIC).count("1") > 4:
    sys.exit(f"no log here (first word {magic:#x})")
print(f"--- {count} of {size} bytes, monitor beats {beats}", file=sys.stderr)
text = raw[0x40:0x40 + min(count, LOG_SIZE - 0x40)]
sys.stdout.write(text.decode("latin1").replace("\r", ""))

KINDS = {1: "exception (SP0)", 2: "exception (SPx)", 3: "SError", 10: "MMU on", 11: "arm_init", 20: "panic"}
if beats:
    for at in range(LOG_SIZE + 64, LOG_SIZE + TRACE_SIZE - 64, 64):
        kind, esr, elr, far, sp, lr, spsr, ticks = struct.unpack_from("<8Q", raw, at)
        if not kind:
            break
        names = ("format", "arg0", "arg1", "arg2", "caller", "arg3") if kind == 20 else (
            "esr", "elr", "far", "sp", "lr", "spsr")
        print(f"[trace {ticks}] {KINDS.get(kind, kind)}", *(f"{n}={v:#x}" for n, v in
                                                          zip(names, (esr, elr, far, sp, lr, spsr))))

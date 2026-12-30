#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Print why the last run of macOS ended, and the last lines of its console. In Linux on the device, as root, or give it a dump of
0x2000e0000 to 0x200100000. crash_report.h has the rules and the layout; this is its twin for Linux.

Lines of the radios, of programs and of the keyboard are left out. read_log.py prints the whole console, with everything in it."""
import mmap
import os
import re
import struct
import sys
from pathlib import Path

LOG_PA, WINDOW, LOG_SIZE, PAGE_AT = 0x2000E0000, 0x20000, 0x14000, 0x18000
LOG_MAGIC, PAGE_MAGIC, END_GOOD, FROZEN = 0x474F4C3339383654, 0x5450523339383654, 0x444E454433393836, 0x4E455A4F52460000
TEXT, TAIL, PAGE_TEXT, PAGE_ROOM, LINE = 0x180, 0x4000, 0x200, 0x3E00, 256
GOOD, PANIC, POWER, FREEZE, EARLY, RUN_LIMIT, NO_WATCH, HANG = range(8)
CAUSES = ("", "kernel panic", "the safety layer switched the power off", "the desktop stood still, although the kernel went on",
          "reset before the kernel had set up its watchdog", "reset at the run limit; macOS was still running",
          "reset by the watchdog: the thread that watches the temperatures had stopped",
          "reset while macOS was running: a hang that the watchdog ended, or somebody held the power button")
STATES = ("no report", "not saved by macOS yet", "macOS was saving it when it ended", "saved by macOS",
          "macOS does not save it: a run ended badly while it tried")
NAMES = "AUDIO AWAKE CHARGE CLOCK24 CORES CPU DISP GPU I2C KEXT LIGHT RAM REPORT SAFETY SD STOP UNFREEZE USB".split()
LINES = tuple(f"[{name}] " for name in ("loader", "EL1-SHIM", "UFS", "MALUM-NVRAM", "MALUM-LOAD", *(f"MT6893-{n}" for n in NAMES))
              ) + ("memorystatus: ",)
IN_PANIC = ("Debugger message:", "OS release type:", "OS version:", "Kernel version:", "Kernel slide:", "Kernel text", "KernelCache ",
            "mach_absolute_time:", "Epoch Time:", "Boot    :", "Calendar:", "TPIDR", "CORE ", "Compressor Info:", "Panicked task",
            "Panicked thread:", "lr: ", "Kernel Extensions in backtrace:", "com.apple.", "dependency:", "last started kext",
            *(f"x{i}:" for i in range(29)), "fp:", "sp:", "pc:", "cpsr:", "esr:", "far:")
PRIVATE = re.compile("ssid|psk|passw|passphrase|secret|token|key=|key:", re.IGNORECASE)
RADIO = re.compile("[0-9A-Fa-f]{2}(?:[:-][0-9A-Fa-f]{2}){5}")


def like(a: int, b: int) -> bool:
    return (a ^ b).bit_count() <= 4


def clean(line: str) -> str:
    line = "".join(c if " " <= c <= "~" else " " if c == "\t" else "?" for c in line)
    line = RADIO.sub(lambda radio: re.sub("[^:-]", "*", radio[0]), line)
    return PRIVATE.split(line, maxsplit=1)[0]


def console(log: bytes) -> str:
    count, room = struct.unpack_from("<Q", log, 8)[0], LOG_SIZE - TEXT
    if count > 1 << 40:
        count = room
    text = log[TEXT:TEXT + min(count, room)]
    if count > room:
        at = (count - room) % TAIL
        text = text[:-TAIL] + b"\n" + text[-TAIL:][at:] + text[-TAIL:][:at]
    return text.replace(b"\r", b"").replace(b"\0", b"").decode("latin1")


def keep(text: str) -> tuple[int, str, str]:
    """The cause that the text tells, its line, and the lines that may be kept."""
    cause, reason, kept = GOOD, "", []
    for line in (part[:LINE - 1] for part in text.removesuffix("\n").split("\n")):
        found, why = GOOD, 0
        if (at := line.find("panic(cpu ")) >= 0:
            found, line = PANIC, line[at:]
        elif line.startswith(("[MT6893-STOP] POWER OFF: ", "[MT6893-STOP] CUTTING THE POWER NOW: ")):
            found, why = POWER, 14
        elif line.startswith("[MT6893-UNFREEZE] STANDS STILL: "):
            found, why = FREEZE, 18
        elif not line.startswith(LINES) and not (cause == PANIC and line.lstrip(" \t").startswith(IN_PANIC)):
            continue
        line = clean(line)
        if found and cause != PANIC and (found == PANIC or cause == GOOD):
            cause, reason = found, line[why:][:0xBF]
        kept.append(line + "\n")
    return cause, reason, "".join(kept)


def judge(log: bytes, page: bytes) -> tuple[int, int]:
    """How the run in the log ended, and how many seconds after its start it was last seen alive."""
    words = struct.unpack_from("<48Q", log)
    wdt, last, start, hz, kicked, end = (words[i // 8] for i in (0x28, 0x38, 0x48, 0x68, 0xA0, 0x178))
    limit, = struct.unpack_from("<Q", page, 0x100)
    alive = (kicked - start) // hz if hz and kicked > start else 0
    if like(end, END_GOOD):
        return GOOD, alive
    if not (wdt and hz and kicked):
        return EARLY, alive
    if kicked + 2 * hz < last:
        return HANG, alive
    return NO_WATCH if limit and last + hz < limit else RUN_LIMIT, alive


def last_run(log: bytes, page: bytes) -> tuple[int, int, str, str] | None:
    """Of the run whose console is still there: cause, seconds, reason, lines. None: it ended well, or there is none."""
    if not like(struct.unpack_from("<Q", log)[0], LOG_MAGIC):
        return None
    magic, freeze = struct.unpack_from("<Q", page)[0], struct.unpack_from("<Q", page, 0x108)[0]
    if not like(magic, PAGE_MAGIC):
        page = bytes(len(page))
    frozen = like(magic, PAGE_MAGIC) and like(freeze & ~0xFFFF, FROZEN)
    cause, alive = judge(log, page)
    if cause == GOOD and not frozen:
        return None
    seen, reason, lines = keep(console(log))
    return PANIC if seen == PANIC else FREEZE if frozen else seen or cause, alive, reason, lines[-PAGE_ROOM:]


def kept_report(page: bytes) -> tuple[int, int, str, str, int] | None:
    """The report of an earlier run that the loader has kept, and its state."""
    magic, state, count, cause, alive, _ = struct.unpack_from("<6Q", page)
    if not like(magic, PAGE_MAGIC) or not 0 < state < len(STATES) or cause >= len(CAUSES):
        return None
    ring = page[PAGE_TEXT:PAGE_TEXT + PAGE_ROOM]
    text = ring[:count] if count <= PAGE_ROOM else ring[count % PAGE_ROOM:] + ring[:count % PAGE_ROOM]
    return cause, alive, page[0x40:0x100].split(b"\0")[0].decode("latin1"), text.decode("latin1"), state


def show(title: str, cause: int, alive: int, reason: str, lines: str) -> None:
    print(f"=== {title}: {CAUSES[cause]}, {alive} s after the start")
    if reason:
        print(f"=== {clean(reason)}")
    sys.stdout.write("".join(clean(line) + "\n" for line in lines.splitlines()))


def main() -> int:
    if len(sys.argv) > 1:
        raw = Path(sys.argv[1]).read_bytes()
    else:
        with mmap.mmap(os.open("/dev/mem", os.O_RDONLY | os.O_SYNC), WINDOW, mmap.MAP_SHARED, mmap.PROT_READ, offset=LOG_PA) as memory:
            raw = memory[:]
    if len(raw) < PAGE_AT + 0x4000:
        raise SystemExit("too short for a dump of the console and its page")
    log, page = raw[:LOG_SIZE], raw[PAGE_AT:PAGE_AT + 0x4000]
    last, old = last_run(log, page), kept_report(page)
    if last:
        show("The last run", *last)
    else:
        print("=== The last run ended well, or the power was off since then")
    if old:
        show(f"An earlier run ({STATES[old[4]]})", *old[:4])
    return 0


if __name__ == "__main__":
    sys.exit(main())

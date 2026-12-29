"""Apple's USB 3 stack on a controller with one interrupter.

From Sven Guenther's port to the Radxa ROCK 5B (pull request 57 of Project Malum)."""
from __future__ import annotations

import struct

from build_malum_kext import VIRT_BASE

# Some Synopsys DWC3 controllers synthesize MaxIntrs=1 in HCSPARAMS1.
# AppleUSBXHCI::start requires MaxIntrs>=3 by default and routes normal/sparse transfers to
# interrupter 1 and isochronous transfers to interrupter 2, while primaryInterrupt() already
# dispatches Transfer Events (0x20) on interrupter 0 and every _interrupters[] loop skips NULL.
# Allow MaxIntrs>=1 (still rejecting 0) and route all TRB Interrupter Target fields to 0.
SINGLE_INTERRUPTER_PATCHES: tuple[tuple[str, int, int, int, str], ...] = (
    ("__ZN12AppleUSBXHCI5startEP9IOService", 0x2B64, 0x71000A9F, 0x7100029F, "MaxIntrs > 2 -> > 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0xF5C, 0x72A00808, 0xD503201F, "setup TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x14F4, 0x320A0108, 0xD503201F, "normal TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x14FC, 0x52A00809, 0x52800009, "normal tail intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x17C4, 0x52A00808, 0x52800008, "zlp TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x18E0, 0x52A00808, 0x52800008, "status TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x199C, 0x52A0080A, 0x5280000A, "event-data TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest5addTDEP14AppleUSBXHCITDjjj", 0x84, 0x530A26C8, 0x52800008, "addTD intr -> 0"),
    ("__ZN25AppleUSBXHCISparseRequest7prepareEv", 0x204, 0x52A0080B, 0x5280000B, "sparse TRB intr 1 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x1208, 0x52A0100B, 0x5280000B, "isoch1 TRB intr 2 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x16B4, 0x32090129, 0xD503201F, "isoch2 TRB intr 2 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x2408, 0x52A01009, 0x52800009, "isoch3 TRB intr 2 -> 0"),
)


def apply_single_interrupter_patches(kc: bytearray, syms: dict[str, int], virt_base: int = VIRT_BASE) -> list[str]:
    """Validate and apply the single-interrupter patches atomically (all-or-nothing)."""
    resolved: list[tuple[int, int, int, str]] = []
    for sym, rel_off, expected, replacement, desc in SINGLE_INTERRUPTER_PATCHES:
        if sym not in syms:
            raise RuntimeError(f"missing symbol for single-interrupter patch: {sym}")
        va = syms[sym] + rel_off
        file_off = va - virt_base
        if file_off < 0 or file_off + 4 > len(kc):
            raise RuntimeError(f"{sym}+{rel_off:#x} ({va:#x}) outside kernelcache bounds")
        cur = struct.unpack_from("<I", kc, file_off)[0]
        if cur not in (expected, replacement):
            raise RuntimeError(
                f"unexpected insn at {sym}+{rel_off:#x} ({va:#x}): got {cur:#010x}, "
                f"expected {expected:#010x} or {replacement:#010x}"
            )
        resolved.append((va, file_off, replacement, desc))

    log: list[str] = []
    for va, file_off, replacement, desc in resolved:
        struct.pack_into("<I", kc, file_off, replacement)
        log.append(f"1-intr {va:#x} ({desc})")
    return log

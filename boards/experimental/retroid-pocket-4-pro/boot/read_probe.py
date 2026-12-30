#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read the log that el1_probe.S left in RAM. Run on the device as root after it has restarted."""
import mmap
import os
import struct

LOG_PA, COPY_SIZE = 0x2000E0000, 0x4000
MAGIC = 0x31424F5250314C45
NAMES = {
    1: "CurrentEL", 2: "MIDR", 3: "MPIDR", 4: "REVIDR", 5: "AIDR", 6: "CTR", 7: "PFR0", 8: "PFR1", 9: "MMFR0",
    10: "MMFR1", 11: "MMFR2", 12: "ISAR0", 13: "ISAR1", 14: "DFR0", 15: "SCTLR", 16: "CNTFRQ", 17: "CNTVCT",
    18: "CNTPCT", 19: "CNTP_CTL", 20: "ICC_SRE", 21: "ICC_IGRPEN1", 22: "ICC_PMR", 23: "PMCR", 30: "load address",
    40: "SMC PSCI_VERSION", 41: "SMC PSCI_FEATURES", 42: "HVC PSCI_VERSION", 43: "HVC 0xc1000005", 44: "WFE",
    50: "S3_4_C15_C0_4", 51: "HID4", 52: "HID0", 53: "ACTLR", 54: "ICC_BPR0", 99: "end",
}


def majority(a: int, b: int, c: int) -> int:
    return (a & b) | (a & c) | (b & c)


def main() -> None:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
    with mmap.mmap(fd, 3 * COPY_SIZE, mmap.MAP_SHARED, mmap.PROT_READ, offset=LOG_PA) as memory:
        raw = memory[:]
    os.close(fd)
    copies = [struct.unpack_from(f"<{COPY_SIZE // 8}Q", raw, i * COPY_SIZE) for i in range(3)]
    words = [majority(*w) for w in zip(*copies)]
    flips = sum((x ^ w).bit_count() for copy in copies for x, w in zip(copy, words))
    if words[0] != MAGIC:
        raise SystemExit(f"no probe log (first word {words[0]:#x}, {flips} differing bits)")
    print(f"differing bits between the copies: {flips}")
    for i in range(3, len(words) - 2, 3):
        head, value, esr = words[i:i + 3]
        state, ident = head >> 32, head & 0xFFFFFFFF
        if not state:
            break
        note = "DID NOT RETURN" if state == 1 else f"exception ESR {esr:#x} (class {esr >> 26:#x})" if esr else ""
        print(f"{NAMES.get(ident, ident):20} {value:#018x} {note}")


if __name__ == "__main__":
    main()

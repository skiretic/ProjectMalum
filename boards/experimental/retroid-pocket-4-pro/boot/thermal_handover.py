#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Where the calibration value lies in the fuse words: Linux's drivers/thermal/mediatek/lvts_thermal.c (GPL-2.0). No
# code taken.
"""Print the kernel command line argument that tells macOS how to read the chip's temperature sensors. Run on the device in
Linux, right before kexec:

  kexec -s -l macos-mt6893.img --command-line="macos.time=$(date +%s) $(python3 thermal_handover.py)"

The bootloader gives Linux the chip's fuse values in the device tree. They are lost with kexec. The sensors go on working
as Linux set them up, but one value is not in their registers. The argument also carries Linux's last readings, with
which macOS checks that the value fits. The values belong to one device: do not publish the output.

Prints nothing, and says why on stderr, if something is missing. macOS then takes the chip as hot as it can be, keeps the
fan at full speed and powers off earlier. drivers/experimental/mt6893/mt6893_safety_proto.hpp, read_handover(), has the format.
"""
from __future__ import annotations

import argparse
import struct
import sys
import time
import zlib
from pathlib import Path

FUSE_WORD = 116  # bits 31:24: the temperature of the factory measurement
FUSE_WORDS_MIN = 208  # as Linux's driver wants it
GOLDEN_MAX = 61
ZONES = [*(f"cpu-big{i}-thermal" for i in range(4)), *(f"cpu-little{i}-thermal" for i in range(4)), "vpu0-thermal",
         "vpu1-thermal", "gpu0-thermal", "gpu1-thermal", "infra-thermal", "cam-thermal", "md0-thermal", "md1-thermal",
         "md2-thermal"]  # mt6893_safety_proto.hpp kLvts
BOARD_ZONE = "board-thermal"
UNKNOWN = 0x7FFF


def golden(fuses: bytes) -> int:
    """From /chosen/atag,devinfo: a count of words, then the words, little endian although it is a device tree."""
    if len(fuses) < 4 * (1 + FUSE_WORDS_MIN) or struct.unpack_from("<I", fuses)[0] < FUSE_WORDS_MIN:
        raise ValueError(f"the fuse values are too short ({len(fuses)} bytes)")
    value = struct.unpack_from("<I", fuses, 4 * (1 + FUSE_WORD))[0] >> 24
    if not 1 <= value <= GOLDEN_MAX:
        raise ValueError(f"no usable factory value ({value})")
    return value


def record(golden_value: int, temperatures: dict[str, int], now: int) -> bytes:
    """Temperatures in thousandths of a degree by zone name."""
    def tenths(zone: str) -> int:
        t = temperatures.get(zone)
        return UNKNOWN if t is None or not -20000 <= t <= 150000 else round(t / 100)
    body = struct.pack("<IHHBBh17hHI", 0x4854364D, 1, 56, golden_value, len(ZONES), tenths(BOARD_ZONE),
                       *map(tenths, ZONES), 0, now & 0xFFFFFFFF)
    return body + struct.pack("<I", zlib.crc32(body))


def read_zones(base: Path) -> dict[str, int]:
    found = {}
    for zone in base.glob("thermal_zone*"):
        try:
            found[(zone / "type").read_text().strip()] = int((zone / "temp").read_text())
        except (OSError, ValueError):
            pass
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--fuses", type=Path, default=Path("/proc/device-tree/chosen/atag,devinfo"))
    ap.add_argument("--zones", type=Path, default=Path("/sys/class/thermal"))
    a = ap.parse_args()
    try:
        value = golden(a.fuses.read_bytes())
    except (OSError, ValueError) as e:
        print(f"thermal_handover.py: {e}: macOS will run the fan at full speed", file=sys.stderr)
        return 1
    zones = read_zones(a.zones)
    missing = [z for z in ZONES[:8] if z not in zones]
    if missing:
        print(f"thermal_handover.py: no reading of {', '.join(missing)}", file=sys.stderr)
    print("macos.thermal=" + record(value, zones, int(time.time())).hex())
    return 0


if __name__ == "__main__":
    sys.exit(main())

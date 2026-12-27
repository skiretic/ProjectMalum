#!/usr/bin/env python3
"""Host tests of the MT6893 safety layer: its rules, its driver against a model of the hardware, the calibration record that
Linux makes and the loader passes on, and the numbers that several files share."""
from __future__ import annotations

import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KEXT, BOOT = ROOT / "malum-kext", ROOT / "malum-boot" / "mt6893"
sys.path[:0] = [str(BOOT), str(KEXT), str(ROOT / "tests")]

import pack  # noqa: E402
import thermal_handover as handover  # noqa: E402
import test_mt6893_kext as kext  # noqa: E402

READ_RECORD = """
#include <cstdio>
#include "mt6893_safety_proto.hpp"
using namespace malum::mt6893_safety;
int main(int argc, char **argv) {
    uint8_t r[256] = {};
    unsigned n = 0, byte = 0;
    for (const char *p = argc > 1 ? argv[1] : ""; std::sscanf(p, "%2x", &byte) == 1; p += 2) r[n++] = (uint8_t)byte;
    Handover h;
    const char *why = read_handover(r, n, h);
    std::printf("%s %u %d", why ? why : "ok", h.golden, h.board_mc);
    for (int t : h.sensor_mc) std::printf(" %d", t);
    return 0;
}
"""


def fuses(golden: int, words: int = 220) -> bytes:
    data = [words] + [0] * words
    data[1 + 116] = golden << 24 | 0x123456
    return struct.pack(f"<{len(data)}I", *data)


class TestSafety(unittest.TestCase):
    def test_rules(self) -> None:
        kext.TestMt6893Kext.run_cpp(self, "mt6893_safety_test.cpp")

    def test_driver_against_model(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True)
            kext.TestMt6893Kext.run_cpp(self, "mt6893_safety_driver.cpp", Path(td))


    def test_fan_of_the_loader(self) -> None:
        """fan.h with records as thermal_handover.py makes them, and the most that pack.py --fan-max allows."""
        cool = {zone: 36000 for zone in [*handover.ZONES, "board-thermal"]}
        good = handover.record(50, cool, 1).hex()
        warm = [handover.record(50, cool | {zone: t}, 1).hex() for zone, t in
                (("cpu-big3-thermal", 50000), ("md2-thermal", 50000), ("board-thermal", 42000))]
        lost = [handover.record(50, {z: t for z, t in cool.items() if z != zone}, 1).hex()
                for zone in ("cpu-little3-thermal", "board-thermal")]
        no_camera = handover.record(50, {z: t for z, t in cool.items() if z != "cam-thermal"}, 1).hex()
        damaged = [good[:-2], good + "00", good[:20] + ("0" if good[20] != "0" else "1") + good[21:], "", "zz"]
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "fan"
            for limit in (255, 102):
                subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", *kext.MODES["debug"], "-DFAN",
                                f"-DFAN_MAX_DUTY={limit}u", f"-I{BOOT}", str(ROOT / "tests" / "mt6893_fan_test.c"),
                                "-o", str(exe)], check=True)
                for record, duty in [(r, 77) for r in (good, no_camera)] + [(r, limit) for r in warm + lost + damaged]:
                    subprocess.run([str(exe), f"x=1 macos.thermal={record} y", str(duty)], check=True)
                subprocess.run([str(exe), "macos.time=5", str(limit)], check=True)


class TestImageWithoutProtection(unittest.TestCase):
    def test_warning(self) -> None:
        self.assertIsNone(pack.safety_warning(1, 300, ""))
        self.assertIsNone(pack.safety_warning(0xFF, 86400, "debug=1 malum_safety=1"))
        self.assertIsNone(pack.safety_warning(0xF, 300, "malum_safety=2"))
        self.assertIn("4 cores:", pack.safety_warning(0xF, 300, ""))
        self.assertIn("301 s:", pack.safety_warning(1, 301, ""))
        self.assertIn("2 cores and a run limit of 900 s", pack.safety_warning(0x90, 900, "malum_safety=0"))
        self.assertIsNotNone(pack.safety_warning(3, 60, "malum_safety_c=95"))


class TestHandover(unittest.TestCase):
    def test_fuses(self) -> None:
        self.assertEqual(handover.golden(fuses(50)), 50)
        for bad in (fuses(0), fuses(62), fuses(50)[:400], fuses(50, 200), b""):
            with self.assertRaises(ValueError):
                handover.golden(bad)

    def test_kext_reads_it(self) -> None:
        zones = {"board-thermal": 41234, "cpu-big0-thermal": 50000, "md2-thermal": -1500, "gpu0-thermal": 999999}
        record = handover.record(50, zones, 1700000000)
        with tempfile.TemporaryDirectory() as td:
            source, exe = Path(td) / "r.cpp", Path(td) / "r"
            source.write_text(READ_RECORD)
            subprocess.run(["clang++", "-std=c++20", f"-I{KEXT}", str(source), "-o", str(exe)], check=True)

            def read(data: bytes) -> str:
                return subprocess.run([str(exe), data.hex()], check=True, capture_output=True, text=True).stdout
            none = "-2147483648"
            self.assertEqual(read(record).split(), ["ok", "50", "41200", "50000"] + [none] * 15 + ["-1500"])
            self.assertTrue(read(record[:-1] + bytes([record[-1] ^ 1])).startswith("wrong checksum 0 "))
            self.assertTrue(read(b"").startswith("Linux passed none 0 "))

    def test_command_line(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fuse_file, zone = Path(td) / "fuses", Path(td) / "thermal_zone0"
            zone.mkdir()
            (zone / "type").write_text("board-thermal\n")
            (zone / "temp").write_text("41000\n")
            script = [sys.executable, str(BOOT / "thermal_handover.py"), "--fuses", str(fuse_file), "--zones", td]
            bad = subprocess.run(script, capture_output=True, text=True)
            self.assertEqual((bad.returncode, bad.stdout), (1, ""))  # nothing for the command line
            fuse_file.write_bytes(fuses(50))
            good = subprocess.run(script, capture_output=True, text=True)
            self.assertEqual(good.returncode, 0)
            self.assertRegex(good.stdout, r"\Amacos\.thermal=[0-9a-f]{112}\n\Z")
            self.assertIn("no reading of cpu-big0-thermal", good.stderr)


class TestSharedNumbers(unittest.TestCase):
    def number(self, path: Path, pattern: str) -> int:
        return int(re.search(pattern, path.read_text())[1].rstrip("UL"), 0)

    def test_addresses(self) -> None:
        pack, proto, safety = BOOT / "pack.py", KEXT / "mt6893_safety_proto.hpp", KEXT / "mt6893_safety.cpp"
        rtc = self.number(pack, r"RTC_PA, RTC_SIZE = (\w+)")
        offset = self.number(BOOT / "loader.c", r"RTC_PA \+ (0x\w+);")
        self.assertEqual(rtc + offset, self.number(proto, r"kHandoverPhys = (\w+);"))
        self.assertEqual(self.number(pack, r"LOG_PA, LOG_SIZE = (\w+)"), self.number(safety, r"kLogPhys = (\w+);"))
        self.assertEqual(self.number(BOOT / "loader.c", r"= (0x\w+);\s+/\* \"T6893HND"),
                         self.number(proto, r"kHandoverMagic = (\w+);"))
        self.assertEqual(self.number(proto, r"kHandoverBytes = (\w+)u;"), len(handover.record(1, {}, 0)))
        self.assertEqual(self.number(proto, r"kSensors = (\w+)u;"), len(handover.ZONES))

    def test_no_charger_writes(self) -> None:
        """Every I2C transfer of the port goes through mt6893_i2c.cpp, whose list has no charger in it."""
        for path in KEXT.glob("mt6893_*"):
            if path.name in ("mt6893_i2c.cpp",):
                continue
            text = path.read_text()
            for controller in ("0x11CB0000", "0x11D03000"):
                self.assertNotIn(controller, text, path.name)
            if path.name != "mt6893_sd_power_proto.hpp":
                self.assertNotIn("kI2c5Phys", text, path.name)


if __name__ == "__main__":
    unittest.main()

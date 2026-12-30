#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of the MT6893 safety layer: its rules, its driver against a model of the hardware, the calibration record that
Linux makes and the loader passes on, and the numbers that several files share."""
from __future__ import annotations

import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from dataclasses import replace
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parent.parent
KEXT, BOOT = source_tree.KEXT, ROOT / "boards/experimental/retroid-pocket-4-pro/boot"
sys.path[:0] = [str(BOOT), str(ROOT / "tests")]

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


def tree(nodes: list) -> bytes:
    """A device tree: nodes of (name, properties, nodes below)."""
    names, body = b"", b""

    def add(name: str, properties: list, below: list) -> None:
        nonlocal names, body
        text = name.encode() + b"\0"
        body += struct.pack(">I", 1) + text.ljust((len(text) + 3) & ~3, b"\0")
        for key, value in properties:
            body += struct.pack(">III", 3, len(value), len(names)) + value.ljust((len(value) + 3) & ~3, b"\0")
            names += key.encode() + b"\0"
        for node in below:
            add(node[0], node[1], node[2] if len(node) > 2 else [])
        body += struct.pack(">I", 2)
    add("", [("compatible", b"x\0")], nodes)
    body += struct.pack(">I", 9)
    at = 40 + 16
    return struct.pack(">10I", 0xD00DFEED, at + len(body) + len(names), at, at + len(body), 40, 17, 16, 0, len(names),
                       len(body)) + bytes(16) + body + names


class TestSafety(unittest.TestCase):
    def test_rules(self) -> None:
        kext.TestMt6893Kext.run_cpp(self, "mt6893_safety_test.cpp")

    def test_driver_against_model(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True)
            kext.TestMt6893Kext.run_cpp(self, "mt6893_safety_driver.cpp", Path(td))
            kext.TestMt6893Kext.run_cpp(self, "mt6893_audio_driver_test.cpp", Path(td))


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


    def test_fuses_of_the_loader(self) -> None:
        """fuses.h with device trees that are whole, without the property, and damaged."""
        value = fuses(50)
        others = [("bootargs", b"atag,devinfo\0"), ("atag,devinfox", b"no!!"), ("reg", b"odd")]
        good = tree([("memory", [("atag,devinfo", b"not this")]), ("chosen", [*others, ("atag,devinfo", value)])])
        nested = tree([("firmware", [("x", b"")], [("chosen", [("atag,devinfo", b"not this")])]), ("chosen", others)])
        large = tree([("chosen", [("atag,devinfo", bytes(0x404))])])
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "fuses"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", *kext.MODES["debug"], f"-I{BOOT}",
                            str(ROOT / "tests" / "mt6893_fuses_test.c"), "-o", str(exe)], check=True)

            def page(data: bytes) -> bytes:
                return subprocess.run([str(exe)], input=data, check=True, capture_output=True).stdout
            head = b"T6893FUS" + struct.pack("<II", len(value), zlib.crc32(value))
            self.assertEqual(page(good), (head + value).ljust(0x1000, b"\0"))
            for none in (nested, large, b"\0" * 64, bytes([good[0] ^ 1]) + good[1:]):
                self.assertEqual(page(none), bytes(0x1000))
            for at in range(0, 200 + len(value) // 8, 3):  # whatever is wrong, nothing outside the tree is read
                for byte in (0xFF, 0x01):
                    page(good[:at] + bytes([byte]) + good[at + 1:])

    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64"), "cores.h holds Arm instructions")
    def test_loader_clears_an_old_clock_table(self) -> None:
        """clock_memory.h: only if nothing says that a Linux ran since the reset."""
        values = ("atag,devinfo", fuses(50))
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "memory"
            found = re.search(r"^const uint8_t \*command_line\(.*?^}\n", (BOOT / "loader.c").read_text(), re.M | re.S)
            assert found is not None
            (Path(td) / "command_line.h").write_text("static " + found[0])
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", *kext.MODES["debug"], f"-I{BOOT}", f"-I{td}",
                            str(ROOT / "tests" / "mt6893_clock_memory_test.c"), "-o", str(exe)], check=True)

            def words(*chosen: tuple[str, bytes]) -> tuple[list[int], bytes]:
                made = subprocess.run([str(exe)], input=tree([("chosen", list(chosen))]).ljust(0x400, b"\0"),
                                      check=True, capture_output=True)
                return list(struct.unpack("<1280I", made.stdout)), made.stderr
            kept, said = words(("bootargs", bytes(600)))
            self.assertEqual(kept[0], 0x55AA55AA)
            self.assertIn(b"the clock firmware's table stays", said)
            for linux in (("linux,booted-from-kexec", b""), ("bootargs", b"macos.time=5 macos.thermal=5e5e\0")):
                self.assertEqual(words(values, linux)[0], kept)
            cleared, said = words(values, ("bootargs", b"macos.time=5\0"))
            self.assertIn(b"a table from before the restart, cleared", said)
            changed = {i * 4 for i in range(1280) if cleared[i] != kept[i]}
            self.assertEqual(changed, {0, 4, 8, 12, 0x2A0, 0x1224, 0x1228, 0x122C})
            self.assertEqual({cleared[at // 4] for at in changed}, {0})

    @unittest.skipUnless(shutil.which(os.environ.get("CROSS_COMPILE", "aarch64-linux-gnu-") + "gcc"), "no cross compiler")
    def test_only_a_start_without_linux_clears_the_table(self) -> None:
        """The loader itself, with and without the fan."""
        for name in ("mt6893", "qemu"):
            for fan in ((), ("-DFAN",)) if name == "mt6893" else ((),):
                target = replace(pack.TARGETS[name], defines=pack.TARGETS[name].defines + fan)
                for alone in (False, True):
                    loader = pack.build_loader(target, 0x4000000, False, from_bootloader=alone)
                    self.assertEqual(b"a table from before the restart, cleared" in loader, alone, (name, fan))


class TestImageWithoutProtection(unittest.TestCase):
    def test_warning(self) -> None:
        choice = pack.safety_choice
        self.assertEqual(choice(None, True, None, "debug=1"), ("debug=1 malum_safety=1", 100))  # the device
        self.assertEqual(choice(None, True, None, "malum_safety_sim=1"), ("malum_safety_sim=1 malum_safety=1", 100))
        self.assertEqual(choice(None, False, None, "debug=1"), ("debug=1", 100))  # QEMU
        self.assertEqual(choice("on", False, 60, ""), ("malum_safety=1", 60))
        self.assertEqual(choice("night", True, None, ""), ("malum_safety=2", 40))
        self.assertEqual(choice("night", True, 30, ""), ("malum_safety=2", 30))
        self.assertEqual(choice("none", True, None, "debug=1"), ("debug=1", 100))
        for value in "012":
            self.assertEqual(choice(None, True, None, f"malum_safety={value}"), (f"malum_safety={value}", 100))
        for wrong in (("night", True, 41, ""), ("none", True, 40, ""), (None, False, 40, ""), ("none", True, None, "malum_safety_c=90"),
                      ("on", True, None, "malum_safety=2")):
            with self.assertRaises(ValueError):
                choice(*wrong)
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
            subprocess.run(["clang++", "-std=c++20", *KEXT.includes, str(source), "-o", str(exe)], check=True)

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
        self.assertIn('RTC_PA, RTC_SIZE = RAM["RAM_LOW"], 0x4000', pack.read_text())
        rtc = self.number(BOOT / "ram.h", r"#define RAM_LOW (0x[0-9a-f]+)")
        offset = self.number(BOOT / "loader.c", r"RTC_PA \+ (0x\w+);")
        self.assertEqual(rtc + offset, self.number(proto, r"kHandoverPhys = (\w+);"))
        self.assertEqual(self.number(pack, r"LOG_PA, LOG_SIZE = (\w+)"), self.number(safety, r"kLogPhys = (\w+);"))
        self.assertEqual(self.number(BOOT / "loader.c", r"= (0x\w+);\s+/\* \"T6893HND"),
                         self.number(proto, r"kHandoverMagic = (\w+);"))
        self.assertEqual(self.number(BOOT / "fuses.h", r"= (0x\w+);\s+/\* \"T6893FUS"),
                         self.number(proto, r"kFusesMagic = (\w+);"))
        self.assertEqual(self.number(BOOT / "fuses.h", r"FUSES_MAX (\w+)u"), self.number(proto, r"kFusesMaxBytes = (\w+)u;"))
        self.assertEqual(self.number(BOOT / "loader.c", r"pass_fuses\(fdt, to \+ (\w+)\)"),
                         self.number(proto, r"kFusesAt = (\w+)u;"))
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

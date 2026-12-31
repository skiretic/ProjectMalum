#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests of the MT6893 (Retroid Pocket 4 Pro) kext: encodings, the microSD driver against a model of the
hardware, the freestanding build and the kernelcache hook."""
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
from array import array
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
KEXT = source_tree.KEXT
sys.path[:0] = [str(ROOT / "boards/experimental/retroid-pocket-4-pro/boot")]

import build_mt6893_kext as mt  # noqa: E402
import find_clock_code as code  # noqa: E402
import find_clock_constants as clock  # noqa: E402
import pack  # noqa: E402

MODES = {"debug": ["-O0", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
         "release": ["-O2", "-DNDEBUG"]}

APPLE_TREE = pack.DOWNLOADS / "DeviceTree.vma2macosap.bin"

class TestMt6893Kext(unittest.TestCase):
    def run_cpp(self, name: str, *include: Path, args: tuple[str, ...] = ()) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = ROOT
            if platform.machine() not in ("arm64", "aarch64"):  # malum_platform.hpp holds bare Arm barriers
                root = Path(td) / "src"
                for folder in ("core", "drivers", "boards", "tests"):
                    shutil.copytree(ROOT / folder, root / folder)
                header = root / "drivers/bcm2712/malum_platform.hpp"
                header.write_text(re.sub(r"__asm__ volatile\([^;]*\);", "__sync_synchronize();", header.read_text()))
            for mode, flags in MODES.items():
                exe = Path(td) / mode
                subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags,
                                *[f"-I{root / f.relative_to(ROOT)}" for f in KEXT.folders],
                                *[f"-I{i}" for i in include], str(root / "tests" / name), "-o", str(exe)], check=True)
                subprocess.run([str(exe), *args], check=True)

    def test_encodings(self) -> None:
        self.run_cpp("mt6893_proto_test.cpp")

    def test_two_wire_bus_and_sampling_delay(self) -> None:
        self.run_cpp("mt6893_twowire_test.cpp")
        self.run_cpp("mt6893_sampling_test.cpp")

    def test_start_of_sensors_and_gpu(self) -> None:
        self.run_cpp("mt6893_sensor_start_test.cpp")
        self.run_cpp("mt6893_heat_stop_test.cpp")
        self.run_cpp("mt6893_gpu_start_test.cpp")

    def test_write_window(self) -> None:
        self.run_cpp("mt6893_write_window_test.cpp")

    def test_pad(self) -> None:
        self.run_cpp("mt6893_pad_test.cpp")

    def test_guide(self) -> None:
        self.run_cpp("mt6893_guide_test.cpp")

    def test_touch(self) -> None:
        self.run_cpp("mt6893_touch_test.cpp")
        self.run_cpp("mt6893_trackpad_test.cpp")

    def test_backlight(self) -> None:
        self.run_cpp("mt6893_backlight_test.cpp")

    def test_power_key(self) -> None:
        self.run_cpp("mt6893_power_key_test.cpp")

    def test_heat_warning(self) -> None:
        self.run_cpp("mt6893_heat_test.cpp")

    def test_screen_off(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td], check=True, capture_output=True)
            self.run_cpp("mt6893_screen_off_test.cpp", Path(td))

    def test_usb_input_next_to_other_data(self) -> None:
        self.run_cpp("mt6893_usb_bounce_test.cpp")

    def test_usb_phy_without_linux(self) -> None:
        self.run_cpp("mt6893_usb_phy_test.cpp")

    def test_audio_limits(self) -> None:
        self.run_cpp("mt6893_audio_test.cpp")

    def test_audio_path_against_model(self) -> None:
        self.run_cpp("mt6893_audio_path_test.cpp")

    def test_audio_codec_against_models(self) -> None:
        self.run_cpp("mt6359_playback_test.cpp")
        self.run_cpp("mt6359_plug_test.cpp")
        self.run_cpp("mt6893_lanes_test.cpp")
        self.run_cpp("mt6893_microphone_test.cpp")

    def test_audio_power_island(self) -> None:
        self.run_cpp("mt6893_audio_island_test.cpp")

    def test_audio_steps(self) -> None:
        self.run_cpp("mt6893_audio_steps_test.cpp")

    def test_speaker_tuning_is_the_known_one(self) -> None:
        """With MALUM_SPEAKER_TUNING=FILE also that the private file still is."""
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "tuning"
            for data in (b"", bytes(66), bytes(65), bytes(range(66))):
                path.write_bytes(data)
                with self.assertRaises(SystemExit):
                    pack.speaker_tuning(path)
        if private := os.environ.get("MALUM_SPEAKER_TUNING"):
            self.assertEqual(pack.speaker_tuning(Path(private)), Path(private).read_bytes())

    @unittest.skipUnless(APPLE_TREE.is_file(), f"needs {APPLE_TREE}")
    def test_heat_warning_node(self) -> None:
        """Apple's driver starts on it, so it is there only if mt6893_heat.cpp answers."""
        from appledt import DeviceTree
        path = "/device-tree/arm-io/smc-tempsensor"
        for heat in (False, True):
            tree = DeviceTree(pack.device_tree(APPLE_TREE.read_bytes(), pack.TARGETS["qemu"], 1, 0, 0, heat=heat))
            self.assertEqual(path in tree.nodes, heat)
        self.assertEqual(tree.get(path, "compatible"), b"smc-tempsensor\0")
        self.assertEqual(tree.get(path, "sensor"), b"mTPL")

    def test_clock_constants(self) -> None:
        """With MALUM_DYLD_CACHE=.../dyld_shared_cache_arm64e also against Apple's own pages, and with
        MALUM_AUDIO_PROGRAMS=audiomxd:systemsoundserverd against those of the two programs."""
        cache = os.environ.get("MALUM_DYLD_CACHE")
        with tempfile.TemporaryDirectory() as td:
            args = []
            table = [entry[1:3] for entry in clock.find(Path(cache))] + [clock.find_sleep(Path(cache))[:2]] if cache else []
            for path in sorted(Path(cache).parent.glob("*.[0-9]*")) if cache else ():
                data = path.read_bytes()
                for page, digest in table:
                    if clock.page_hash(data[page:page + clock.PAGE].ljust(clock.PAGE, b"\0")) == digest:
                        out = Path(td) / f"{page:x}"
                        out.write_bytes(data[page:page + clock.PAGE])
                        args += [hex(page), str(out)]
            self.assertEqual(len(args), 2 * len(clock.LIBRARIES) + 2 if cache else 0)
            code_pages = code.find_cache(Path(cache)) if cache else []
            programs = [Path(p) for p in os.environ.get("MALUM_AUDIO_PROGRAMS", "").split(":") if p]
            files = [p for p in Path(cache).parent.glob("*.[0-9]*")] + programs if cache else []
            code_pages += [entry for p in programs for entry in code.find_program(p)]
            data = {p: p.read_bytes() for p in files}
            for i, (_, page, digest, _) in enumerate(code_pages):
                text = next(d for d in (b[page:page + clock.PAGE] for b in data.values())
                            if len(d) == clock.PAGE and clock.page_hash(d) == digest)
                out = Path(td) / f"code{i}"
                out.write_bytes(text)
                args += [hex(page), str(out)]
            if cache and programs:
                self.assertEqual((KEXT / "mt6893_clock24_code.hpp").read_text().split(),  # clang-format moves the line breaks
                                 code.header(sorted(code_pages), "macOS 27.3.1 (26C91)").split())
            self.run_cpp("mt6893_clock24_test.cpp", args=tuple(args))

    def test_objc_cache(self) -> None:
        """With MALUM_DYLD_CACHE=.../dyld_shared_cache_arm64e also on Apple's own message-send pages."""
        with tempfile.TemporaryDirectory() as td:
            args = []
            if cache := os.environ.get("MALUM_DYLD_CACHE"):
                load = struct.pack("<I", 0xA8FF25B1)  # ldp x17, x9, [x13], #-16
                for path in sorted(Path(cache).parent.glob("*.[0-9][0-9]")):
                    data, pages, at = path.read_bytes(), set(), -1
                    while (at := data.find(load, at + 1)) >= 0:
                        pages.add(at & ~0x3FFF)
                    for page in pages:
                        if data[page:page + 4] != b"\xcf\xfa\xed\xfe":
                            continue  # the same number in other data
                        out = Path(td) / f"{path.suffix}-{page:x}"
                        out.write_bytes(data[page:page + 0x4000])
                        args.append(str(out))
                self.assertEqual(len(args), 36)  # macOS 27.3.1
            self.run_cpp("mt6893_objc_cache_test.cpp", args=tuple(args))

    def test_clock_code_is_found(self) -> None:
        call, zero = 0x94000000, 0xD2800003
        nop = 0xD503201F
        to_ns = [0x52800FA8, 0x9B087C09, 0x9BC87C01, 0xAA0903E0, 0x52800062, zero, call]  # mov w8, #125; mul x9, x0, x8 ...
        to_ticks = [0x52800068, 0x9BC87C01, 0x8B000400, 0x52800FA2, zero, call]
        second = [0x5286C008, 0x72A02DC8, 0x8B080008]  # w8 = 24000000; add x8, x0, x8
        found = code.changes(array("I", [nop] * 9 + to_ns + [nop] * 9 + to_ticks + [nop] * 9 + second))
        self.assertEqual(found, {9: code.NUMERATOR, 13: code.DENOMINATOR, 25: code.DENOMINATOR, 27: code.TRIPLE_X8,
                                 28: code.NUMERATOR, 40: code.HZ_LOW, 41: code.HZ_HIGH})
        # mov w9, #1200; cmp w8, #1200; csel; mov w9, #1200000; and w24 = 2400000, a call, add x1, x0, x24
        found = code.changes(array("I", [0x52809609, 0x7112C11F, 0x1A898108, 0x5289F009, 0x72A00249, nop, 0x5293E018, 0x72A00498,
                                         call, 0x8B180001]))
        self.assertEqual(found, {0: code.LEAST_MOV, 1: code.LEAST_CMP, 3: code.MOST_LOW, 4: code.MOST_HIGH,
                                 6: code.TENTH_LOW, 7: code.TENTH_HIGH})
        # an argument of 3 for another function, and 24000000 as an argument
        self.assertEqual(code.changes(array("I", [nop] * 9 + [0x52800062, zero, call, 0x5286C004, 0x72A02DC4, call])), {})
        for broken in ([*to_ns[:1], 0x8B080000, *to_ns[1:]],  # add x0, x0, x8: the constant has another use
                       [*to_ns[:1], nop, *to_ns[2:]],  # no low half
                       [*to_ticks[:2], nop, *to_ticks[3:]]):
            with self.assertRaises(SystemExit):
                code.changes(array("I", [nop] * 9 + broken))

    def test_clock_constants_are_found(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "cache"
            table, paths = b"", b""
            for i, name in enumerate(clock.LIBRARIES):
                table += struct.pack("<16xQ2I", 0x180000000 + 0x8000 * i, 0x8000, 0x1000 + len(paths))
                paths += f"/System/Library/{name}\0".encode()
            main = bytearray(0x2000)
            struct.pack_into("<2Q", main, 136, 0x200, len(clock.LIBRARIES))
            main[0x200:0x200 + len(table)], main[0x1000:0x1000 + len(paths)] = table, paths
            cache.write_bytes(main)
            text = bytearray(0x8000 * len(clock.LIBRARIES))
            struct.pack_into("<2I", text, 16, 0x100, 1)
            struct.pack_into("<3Q", text, 0x100, 0x180000000, len(text), 0)
            text[0x4510:0x4518], text[0x4558:0x4560] = clock.FREQUENCY, clock.RECIPROCAL
            text[0x8C04:0x8C0C] = clock.FREQUENCY  # not aligned
            text[0xCC58:0xCC60] = clock.FREQUENCY
            part = cache.with_name("cache.01")
            part.write_bytes(text)
            self.assertEqual(clock.find(cache), [
                ("AVFAudio", 0x4000, clock.page_hash(text[0x4000:0x8000]), 0x510, 0x558),
                ("AudioDSPGraph", 0xC000, clock.page_hash(text[0xC000:0x10000]), 0xC58, clock.NONE)])
            text[0x5000:0x5008] = clock.FREQUENCY
            part.write_bytes(text)
            with self.assertRaises(SystemExit):
                clock.find(cache)

    def test_sleep_code_is_found(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cache = Path(td) / "cache"
            text = bytearray(0x10000)
            text[0x6D1C:0x6D40] = text[0xA000:0xA024] = clock.SLEEP  # the second without a branch to it
            struct.pack_into("<I", text, 0x6C48, 0x540006A3)
            part = cache.with_name("cache.01")
            part.write_bytes(text)
            self.assertEqual(clock.find_sleep(cache), (0x4000, clock.page_hash(text[0x4000:0x8000]), 0x2C48, 0x2D1C))
            struct.pack_into("<I", text, 0x6C48, 0)
            part.write_bytes(text)
            with self.assertRaises(SystemExit):
                clock.find_sleep(cache)

    def test_page_checks_are_hooked(self) -> None:
        function, hook = mt.VIRT_BASE + mt.TEXT_EXEC_OFF + 0x1000, mt.VIRT_BASE + 0x2000
        kc = bytearray(mt.TEXT_EXEC_OFF + 0x2000)
        calls = [mt.VIRT_BASE + mt.TEXT_EXEC_OFF + at for at in (0, 0x40, 0x44, 0x1004, 0x1FFC)]
        for va in calls:
            struct.pack_into("<I", kc, va - mt.VIRT_BASE, mt.enc_bl(va, function))
        before = bytes(kc)
        mt.hook_page_checks(kc, function, hook)
        for va in calls:
            self.assertEqual(struct.unpack_from("<I", kc, va - mt.VIRT_BASE)[0], mt.enc_bl(va, hook))
        for wrong in (kc, bytearray(before[:-4]) + bytes(4)):  # done before, a call less
            with self.assertRaises(RuntimeError):
                mt.hook_page_checks(wrong, function, hook)

    def test_panic_is_found(self) -> None:
        panic, trap = mt.VIRT_BASE + 0x100, mt.VIRT_BASE + 0x40
        ref = bytearray(0x200)
        struct.pack_into("<I", ref, 0x40, 0xD503237F)
        struct.pack_into("<I", ref, 0x110, mt.enc_bl(panic + 0x10, trap))
        self.assertEqual(mt.find_panic_trap(ref, panic), trap)
        for at in (0x40, 0x110):  # no function there; no call
            wrong = bytearray(ref)
            wrong[at:at + 4] = bytes(4)
            with self.assertRaises(RuntimeError):
                mt.find_panic_trap(wrong, panic)

    def test_radio_power(self) -> None:
        self.run_cpp("mt6893_radio_power_test.cpp")

    @unittest.skipUnless(sys.platform == "darwin", "needs clang's thread sanitizer")
    def test_radio_power_in_two_threads(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "threads"
            subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=thread",
                            f"-I{ROOT / 'drivers/experimental/mt6635'}", str(ROOT / "tests/mt6893_radio_power_threads.cpp"),
                            "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_radio_against_model(self) -> None:
        self.run_cpp("mt6893_connsys_test.cpp")
        self.run_cpp("mt6893_radio_start_test.cpp")
        self.run_cpp("mt6893_wifi_data_test.cpp")
        self.run_cpp("mt6893_bluetooth_test.cpp")

    def test_radio_files_reach_the_driver(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            for kind, name in enumerate(pack.RADIO_FILES, 1):
                if name != "WIFI":
                    (Path(td) / name).write_bytes(bytes([kind]) * kind * 5)
            package = Path(td) / "package"
            package.write_bytes(pack.radio_package(Path(td)))
            self.run_cpp("mt6893_radio_start_test.cpp", args=("--package", str(package)))
        with tempfile.TemporaryDirectory() as td, self.assertRaises(SystemExit):
            pack.radio_package(Path(td))

    def test_field_offsets_are_checked(self) -> None:
        nop, use = 0xD503201F, 0xF9403815
        ref = bytes(16) + struct.pack("<4I", nop, use, nop, use + 1)
        symbols = {"_f": mt.VIRT_BASE + 16, "_g": mt.VIRT_BASE + 24, "_end": mt.VIRT_BASE + 32}
        mt.check_fields(ref, symbols, (("_f", use, "field"),))
        with self.assertRaisesRegex(RuntimeError, "_g has no field"):  # only the function before uses it
            mt.check_fields(ref, symbols, (("_g", use, "field"),))

    def test_cache_mode_of_surfaces(self) -> None:
        code = struct.pack("<7I", 0xD503245F, *mt.CACHE_MODE_STORE, 0xD65F03C0, 0)
        symbols = {mt.PARSE_SURFACE: mt.VIRT_BASE, "_next": mt.VIRT_BASE + len(code)}
        site = mt.VIRT_BASE + 16
        self.assertEqual(mt.find_cache_mode_store(code + code, symbols), site)
        kc, hook = bytearray(code), {mt.CACHE_MODE_HOOK: site + 0x1000}
        self.assertEqual(mt.patch_cache_mode(kc, code, symbols, hook), site)
        self.assertEqual(struct.unpack_from("<I", kc, 16)[0], 0x14000000 | 0x1000 // 4)
        self.assertEqual(kc[:16] + kc[20:], code[:16] + code[20:])
        with self.assertRaises(RuntimeError):  # already changed
            mt.patch_cache_mode(kc, code, symbols, hook)
        for other in (bytes(len(code)), code[:-8] + code[4:20] + code[-8:]):  # not there, or twice
            with self.assertRaises(RuntimeError):
                mt.find_cache_mode_store(other, {**symbols, "_next": mt.VIRT_BASE + len(other)})

    def test_real_time_limits_are_found(self) -> None:
        def load(reg: int, pages: int, offset: int) -> tuple[int, int]:
            return (0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7FFFF) << 5 | reg,
                    0xB9400000 | offset >> 2 << 10 | reg << 5 | reg)

        good = struct.pack("<4I", *load(10, 3, 0xB70), *load(11, -1, 0xB74)) + mt.RT_CHECK
        ref = bytes(0x2000) + good
        self.assertEqual(mt.find_rt_limits(ref), {"kpi_max_rt_quantum": mt.VIRT_BASE + 0x5B70,
                                                  "kpi_min_rt_quantum": mt.VIRT_BASE + 0x1B74})
        swapped = struct.pack("<4I", *load(11, 3, 0xB70), *load(10, -1, 0xB74)) + mt.RT_CHECK
        for bad in (bytes(64), ref + good, bytes(0x2000) + swapped):
            with self.assertRaises(RuntimeError):
                mt.find_rt_limits(bad)

    def test_halt_restart_is_found(self) -> None:
        def ref(words: int, first: int = 0x52800001, target: int = mt.PACIBSP) -> bytes:
            kc = bytearray(0x400)
            struct.pack_into("<2I", kc, 0x200, first, 0x14000000 | words & 0x3FFFFFF)
            struct.pack_into("<I", kc, 0x204 + 4 * words, target)
            return bytes(kc)

        symbols = {"_PEHaltRestart": mt.VIRT_BASE + 0x200}
        self.assertEqual(mt.find_halt_restart(ref(-0x20), symbols), mt.VIRT_BASE + 0x184)
        self.assertEqual(mt.find_halt_restart(ref(0x20), symbols), mt.VIRT_BASE + 0x284)
        for bad in (ref(-0x20, first=0xD503237F), ref(-0x20, target=0xD503201F)):
            with self.assertRaises(RuntimeError):
                mt.find_halt_restart(bad, symbols)

    def test_cpu_accounting_is_found(self) -> None:
        def function(argument: int, *rest: bytes) -> bytes:
            return struct.pack("<2I", mt.PACIBSP, argument) + b"".join(rest) + struct.pack("<I", 0xD65F03C0)

        def stores(name: str) -> bytes:
            words = mt.ACCOUNTING[name][1]
            return struct.pack(f"<{len(words)}I", *words)

        task = function(0xAA0103F5, stores("kpi_fill_taskprocinfo"))
        thread = function(0xAA0303F9, mt.THREAD_BY_ID, stores("kpi_fill_taskthreadinfo"))
        tid = struct.pack("<2I", 0xD503245F, mt.THREAD_TID)
        symbols = {"_thread_tid": mt.VIRT_BASE + 0x40}
        good = bytes(0x40) + tid + bytes(0x38) + task + thread
        self.assertEqual(mt.find_accounting(good, symbols), {"kpi_fill_taskprocinfo": mt.VIRT_BASE + 0x80,
                                                             "kpi_fill_taskthreadinfo": mt.VIRT_BASE + 0x80 + len(task)})
        start = bytes(0x80)
        for bad in (start + task + thread,                                      # another thread_tid()
                    good + task, good + thread,                                 # twice
                    good[:0x80] + task, good[:0x80] + thread,                   # not there
                    good.replace(task, task[:4] + task[8:]),                    # the structure comes from elsewhere
                    good.replace(mt.THREAD_BY_ID, b""),                         # looks for the thread in another way
                    good.replace(struct.pack("<I", 0xA90106A0), struct.pack("<I", 0xA90206A0))):  # another field
            with self.assertRaises(RuntimeError):
                mt.find_accounting(bad, symbols)

    def test_usb_json_must_fit_the_kernel(self) -> None:
        source = (KEXT / "mt6893_usb.cpp").read_text()
        self.assertIn("kMsiTyper = 0x80000000u | (1000u << 16) | 8u;", source)
        self.assertEqual(pack.MSI_TYPER, 0x80000000 | (1000 << 16) | 8)
        kc = bytearray(0x4000)
        struct.pack_into("<I", kc, 0x2008, pack.MSI_TYPER)
        self.assertEqual(pack.check_usb_frame(kc, pack.KC_VIRT + 0x2000), pack.KC_VIRT + 0x2000)
        for va in (0x1000, 0x3000, 0x2004, 0x4000, -0x1000):  # another page, unaligned, outside
            with self.assertRaises(SystemExit):
                pack.check_usb_frame(kc, pack.KC_VIRT + va)
        kc[0x2F00] = 1  # the page holds something else too
        with self.assertRaises(SystemExit):
            pack.check_usb_frame(kc, pack.KC_VIRT + 0x2000)

    def test_loader_halts_usb(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "loader"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", *MODES["debug"],
                            f"-I{ROOT / 'boards/experimental/retroid-pocket-4-pro/boot'}", str(ROOT / "tests" / "mt6893_loader_test.c"),
                            "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
    def test_gpu_power(self) -> None:
        self.run_cpp("mt6893_gpu_power_test.cpp")

    def test_gpu_clock_policy(self) -> None:
        self.run_cpp("mt6893_gpu_clock_test.cpp")

    def test_gpu_clock_tests_end_by_themselves(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td], check=True, capture_output=True)
            self.run_cpp("mt6893_gpu_clock_run_test.cpp", Path(td))

    def test_gpu_reset(self) -> None:
        self.run_cpp("g77_reset_test.cpp", args=("directed",))
        self.run_cpp("g77_reset_test.cpp", args=("sweep", "0", "1"))

    def test_gpu_checks_against_model(self) -> None:
        self.run_cpp("mt6893_gpu_checks_test.cpp")

    def test_radio_journal(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self.run_cpp("radio_journal_test.cpp", Path(td))

    def test_load_log(self) -> None:
        self.run_cpp("load_log_test.cpp")

    def test_user_clients_open_and_close(self) -> None:
        """The kernel asks an open client for its class's name, and gets it."""
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td], check=True, capture_output=True)
            self.run_cpp("mt6893_client_class_test.cpp", Path(td))

    def test_classes_are_made_inside_a_module_load(self) -> None:
        """A class made outside preModLoad() and postModLoad() keeps a name that panics the kernel when it is asked for."""
        found = 0
        for source in sorted((ROOT / "drivers/experimental/mt6893").glob("*.cpp")):
            loading = False
            for number, line in enumerate(source.read_text().splitlines(), 1):
                if "kpi_OSMetaClass_preModLoad(" in line:
                    loading = True
                if re.search(r"\.init\([^;]*&kpi_gMetaClass_|\.init\([^;]*\.as_meta\(\)", line):
                    found += 1
                    self.assertTrue(loading, f"{source.name}:{number}: {line.strip()}")
                if "kpi_OSMetaClass_postModLoad(" in line:
                    loading = False
        self.assertGreaterEqual(found, 15)

    def test_gl_surfaces(self) -> None:
        """OpenGL's window surfaces and their pictures"""
        with tempfile.TemporaryDirectory() as td:
            self.run_cpp("mt6893_gl_surface_test.cpp", Path(td))

    def test_opengl_only_when_asked(self) -> None:
        """Apple's OpenGL renderer ends its program if the plug-in doesn't say Apple7 to it, so the kernel names it only
        with malum_gpu_gl=1, and next to a plug-in that says so, to it alone (tests/g77/opengl.m families)"""
        kernel = (ROOT / "drivers/experimental/mt6893/mt6893_gpu_client.cpp").read_text(encoding="utf-8")
        plugin = (ROOT / "drivers/v3d71/metal/plugin/device.inc").read_text(encoding="utf-8")
        self.assertEqual(kernel.count('"IOGLBundleName"'), 1)
        named = [line for line in kernel.splitlines() if "setPropStr(service, kOpenGLRenderer" in line]
        self.assertEqual(len(named), 1)
        self.assertIn("if (opengl())", named[0])
        self.assertIn("removeProp(service, kOpenGLRenderer)", kernel)  # once the GPU was given up
        self.assertIn('kpi_PE_parse_boot_argn("malum_gpu_gl"', kernel)
        self.assertRegex(plugin, r"1007[^;]*rv_caller_is_opengl\(")

    def test_driver_against_model(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--out-dir", td, "--synthetic"], check=True)
            self.run_cpp("mt6893_sd_driver.cpp", Path(td))
            self.run_cpp("mt6893_touch_driver.cpp", Path(td))
            self.run_cpp("mt6893_clock_identity_test.cpp", Path(td))
            self.run_cpp("mt6893_clock_test.cpp", Path(td))
            self.run_cpp("mt6893_clock_start_test.cpp", Path(td))
            self.run_cpp("mt6893_voltage_test.cpp", Path(td))
            self.run_cpp("mt6893_charge_test.cpp", Path(td))
            self.run_cpp("mt6893_port_power_test.cpp", Path(td))
            self.run_cpp("mt6893_pd_test.cpp", Path(td))
            self.run_cpp("mt6893_cpu_labels_test.cpp", Path(td))
            self.run_cpp("mt6893_sched_big_test.cpp", Path(td))

    def test_kext_builds_and_leaves_nothing_to_deploy(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            for option in ([], ["--sim-wifi"], ["--sim-bt"], ["--sim-wifi", "--sim-bt"], ["--wifi"], ["--wifi", "--bluetooth"]):
                mt.main(["--compile-only", "--synthetic-kpi", "--build-dir", td, *option])
                self.assertEqual([p.name for p in Path(td).iterdir() if p.suffix in (".elf", ".bin")], [])

    def test_common_builder_makes_the_same_objects(self) -> None:
        """core/kext/build_malum_kext.py, which scripts/check.sh runs for every board."""
        with tempfile.TemporaryDirectory() as td:
            mt.build(Path(td) / "own", None)
            for tools in ("gnu", "clang"):
                subprocess.run([sys.executable, str(ROOT / "core/kext/build_malum_kext.py"), "--board", mt.BOARD.folder.name,
                                "--experimental", "--compile-only", "--synthetic-kpi", "--build-dir", f"{td}/{tools}"],
                               check=True, capture_output=True, env={**os.environ, "MALUM_TOOLS": tools})
                own, common = ({p.name: p.read_bytes() for p in (Path(td) / d).glob("*.o")} for d in ("own", tools))
                self.assertEqual(sorted(own), sorted(common))
                self.assertEqual([name for name in own if own[name] != common[name]], [])

    def test_kext_never_uses_x18(self) -> None:
        """XNU reserves x18 and may change it in an interrupt."""
        objdump = shutil.which("llvm-objdump")
        if not objdump:
            self.skipTest("llvm-objdump not installed")
        with tempfile.TemporaryDirectory() as td:
            mt.build(Path(td), None, parts=("wifi", "bluetooth"), defines=("-DMALUM_UFS_USERDATA",))
            objs = sorted(map(str, Path(td).glob("*.o")))
            self.assertTrue(objs)
            code = subprocess.run([objdump, "-d", "--no-show-raw-insn", *objs], check=True, capture_output=True, text=True).stdout
        self.assertGreater(code.count("\tret"), len(objs), "no code was disassembled")
        self.assertEqual([line for line in code.splitlines() if re.search(r"\b[xw]18\b", line)][:5], [])

    def test_kext_code_is_checked(self) -> None:
        nop = struct.pack("<I", 0xD503201F)
        mt.check_instructions(struct.pack("<I", 0xD4000003), firmware_calls=True)  # smc #0, no other call
        for insn in (0xD4000002, 0xD4000023):
            with self.assertRaises(RuntimeError):
                mt.check_instructions(struct.pack("<I", insn), firmware_calls=True)
        mt.check_instructions(nop * 4 + struct.pack("<I", 0xD53BE040))  # mrs x0, cntvct_el0
        for insn in (0xD4000002, 0xD4000003, 0xD5381100 | 0xB000, 0xD518F000):  # hvc, smc, CRn 11, CRn 15
            with self.assertRaises(RuntimeError):
                mt.check_instructions(nop + struct.pack("<I", insn))

    def test_regions_match_the_boot_scripts(self) -> None:
        boot = ROOT / "boards/experimental/retroid-pocket-4-pro/boot"
        el1, pack = (boot / "el1_only.py").read_text(), (boot / "pack.py").read_text()
        ring = int(re.search(r"^TRACE_RING_VA = (\w+)", el1, re.M)[1], 16)
        self.assertEqual(ring, int(re.search(r"^TRACE_VA = (\w+)", pack, re.M)[1], 16))
        size = int(re.search(r"^TRACE_SIZE = (\w+)", pack, re.M)[1], 16)
        self.assertLessEqual(ring + size, mt.RW_VA)
        slot, slot_size = (int(x, 16) for x in re.search(r"^CAVE_VA, CAVE_MAX = (\w+), (\w+)", el1, re.M).groups())
        self.assertLessEqual(mt.KEXT_RO_VA, slot)
        self.assertLessEqual(slot + slot_size, mt.KEXT_RX_VA)

    def test_second_data_region(self) -> None:
        """What has to work while the machine stops keeps its data beside the kext's initialised data; every name is a source."""
        sources = {name for name, _ in mt.SOURCES} | {name for part in mt.PARTS.values() for name, _ in part[1]}
        self.assertLessEqual(set(mt.FAR_BSS_SOURCES), sources)
        self.assertFalse(set(mt.FAR_BSS_SOURCES) & {"mt6893_safety.cpp", "mt6893_clock.cpp", "mt6893_shutdown.cpp", "mt6893_ufs.cpp",
                                                    "mt6893_msdc.cpp", "mt6893_i2c.cpp", "mt6893_pmic.cpp"})

    def test_usb_hid_drivers_do_not_wait(self) -> None:
        def personality(cls: str) -> bytes:
            return f"<dict><key>IOClass</key> <string>{cls}</string><key>IOMatchDefer</key><true/></dict>".encode()
        audio = personality("AppleUSBAudioDevice")
        kc = bytearray(audio + personality("IOUSBHostHIDDevice") * 3 + personality("IOHIDEventDriver") * 12)
        size = len(kc)
        self.assertEqual(mt.start_hid_early(kc), 15)
        self.assertEqual((len(kc), kc.count(b"IOMatchDefer<"), kc[:len(audio)]), (size, 1, audio))
        with self.assertRaises(RuntimeError):
            mt.start_hid_early(bytearray(audio))

    def test_hook_refuses_other_kernels(self) -> None:
        kc = bytearray(mt.HOOK_BL_VA - mt.VIRT_BASE + 4)
        with self.assertRaises(RuntimeError):
            mt.patch_hook(kc, mt.KEXT_RX_VA)
        self.assertFalse(any(kc))
        struct.pack_into("<I", kc, len(kc) - 4, mt.HOOK_EXPECTED_INSN)
        mt.patch_hook(kc, mt.KEXT_RX_VA)
        self.assertEqual(kc[-4:], struct.pack("<I", mt.enc_bl(mt.HOOK_BL_VA, mt.KEXT_RX_VA)))
        with self.assertRaises(RuntimeError):  # a second kext would replace the first one's hook
            mt.patch_hook(kc, mt.KEXT_RX_VA)


if __name__ == "__main__":
    unittest.main()

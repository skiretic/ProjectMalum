# SPDX-License-Identifier: MIT

from __future__ import annotations

import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import gen_vma2_kpi  # noqa: E402
import wifi_abi  # noqa: E402

KERNELCACHE = ROOT / "build/work/vma2_arm64.img"
CODE_VA = wifi_abi.VIRT_BASE + 0x1000
RET, NOP = 0xD65F03C0, 0xD503201F


def kernel(functions: dict[str, list[int]]) -> wifi_abi.Kernel:
    """A kernel with only a __TEXT_EXEC segment that holds these functions one after the other."""
    code, symbols = [], {}
    for name, body in functions.items():
        symbols[name] = CODE_VA + 4 * len(code)
        code += body
    symbols["end"] = CODE_VA + 4 * len(code)
    segment = struct.pack("<II16sQQ", 0x19, 72, b"__TEXT_EXEC", CODE_VA, 4 * len(code)).ljust(72, b"\0")
    header = struct.pack("<IIIIIIII", 0xFEEDFACF, 0, 0, 0, 1, len(segment), 0, 0) + segment
    return wifi_abi.Kernel(header.ljust(0x1000, b"\0") + struct.pack(f"<{len(code)}I", *code), symbols)


def movz(register: int, value: int) -> int:
    return 0x52800000 | value << 5 | register


class TestFingerprint(unittest.TestCase):
    # adrp x8, page; ldr w9, [x8, #0x10]; str w9, [x0, #0x24]; bl f; ret
    BODY = (0x90000008, 0xB9401109, 0xB9002409, 0x94000100, RET)

    def test_addresses_do_not_count(self) -> None:
        moved = (0xB0000028, 0xB9402109, 0xB9002409, 0x97FFFF00, RET)
        self.assertEqual(wifi_abi.fingerprint(self.BODY), wifi_abi.fingerprint(moved))

    def test_structure_offsets_and_constants_count(self) -> None:
        offset = (*self.BODY[:2], 0xB9002809, *self.BODY[3:])
        self.assertNotEqual(wifi_abi.fingerprint(self.BODY), wifi_abi.fingerprint(offset))
        self.assertNotEqual(wifi_abi.fingerprint((movz(2, 20), RET)), wifi_abi.fingerprint((movz(2, 24), RET)))

    def test_pointer_authentication_does_not_count(self) -> None:
        signed = (0xD503237F, 0xDAC11A30, 0xD73F0910, 0xD65F0FFF)  # pacibsp; autda x16, x17; blraa x8, x16; retab
        plain = (NOP, NOP, 0xD63F0100, RET)
        self.assertEqual(wifi_abi.fingerprint(signed), wifi_abi.fingerprint(plain))


class TestSizes(unittest.TestCase):
    def test_class_size_comes_from_the_metaclass(self) -> None:
        cache = kernel({"__ZN3Foo9MetaClassC2Ev": [NOP, movz(3, 0x128), 0x94000010, RET]})
        self.assertEqual(wifi_abi.class_size(cache, "3Foo"), 0x128)

    def test_message_sizes_come_from_calls_and_tail_calls(self) -> None:
        post = "__ZN17IO80211Controller11postMessageEP23IO80211SkywalkInterfacejPvmb"
        cache = kernel({
            post: [RET],
            "__ZN17IO80211Controller15postMessageSyncEP23IO80211SkywalkInterfacejPvmb": [RET],
            "__ZN23IO80211SkywalkInterface11postMessageEjPvmb": [RET],
            "sender": [movz(2, 0xCB), movz(4, 20), 0x94000000 | -5 & 0x3FFFFFF, RET],
            "last": [movz(2, 0x27), movz(4, 592), 0x14000000 | -9 & 0x3FFFFFF],
            "station": [movz(1, 0xD8), movz(3, 16), 0x94000000 | -10 & 0x3FFFFFF, RET],
        })
        self.assertEqual(wifi_abi.message_sizes(cache, lambda pointer: pointer), {0xCB: {20}, 0x27: {592}, 0xD8: {16}})

    def test_missing_function_is_an_error(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "not in this kernel"):
            kernel({"f": [RET]}).body("g")


@unittest.skipUnless(KERNELCACHE.exists(), "needs the vma2 kernelcache")
class TestRealKernelcache(unittest.TestCase):
    def generate(self, raw: bytes) -> str:
        """Run the generator the way a kext build does."""
        with tempfile.TemporaryDirectory() as directory:
            cache = Path(directory) / "kernelcache"
            cache.write_bytes(raw)
            command = ["gen_vma2_kpi.py", "--kc", str(cache), "--out-dir", directory]
            with mock.patch.object(sys, "argv", command), mock.patch("builtins.print"):
                gen_vma2_kpi.main()
            return (Path(directory) / "vma2_kpi_slots.hpp").read_text()

    def test_accepts_the_examined_kernel_and_stops_at_every_kind_of_change(self) -> None:
        raw = KERNELCACHE.read_bytes()
        header = self.generate(raw)
        for name, value in wifi_abi.synthetic():
            self.assertIn(f" {name} = {value}u;", header)

        symbols = gen_vma2_kpi.load_symbols(KERNELCACHE)[0]

        def changed(function: str, old: int, new: int) -> bytes:
            at = symbols[function] - wifi_abi.VIRT_BASE
            at = raw.index(struct.pack("<I", old), at, at + 0x2000)
            return raw[:at] + struct.pack("<I", new) + raw[at + 4:]

        registration = "__ZN26IOSkywalkEthernetInterface20initRegistrationInfoEPNS_16RegistrationInfoEjm"
        cases = {
            "class size": (changed("__ZN17IO80211Controller9MetaClassC2Ev", movz(3, 0x128), movz(3, 0x130)),
                           "17IO80211Controller has 0x130 bytes"),
            "field": (changed(registration, 0xB9002668, 0xB9002A68), "initRegistrationInfo.* is not the one"),
            "message": (changed("__ZN23AppleBCMWLANJoinAdapter19sendConnectCompleteEv", movz(4, 164), movz(4, 168)),
                        "message 0xd5 has"),
        }
        station = symbols["__ZTV20IO80211InfraProtocol"] - wifi_abi.VIRT_BASE + 16
        swapped = bytearray(raw)  # enable() and disable() change places
        swapped[station + 272 * 8:station + 274 * 8] = (raw[station + 273 * 8:station + 274 * 8] +
                                                       raw[station + 272 * 8:station + 273 * 8])
        cases["slot"] = (bytes(swapped), "IO80211InfraProtocol")
        for name, (data, message) in cases.items():
            with self.subTest(name), self.assertRaisesRegex(RuntimeError, message):
                self.generate(data)


if __name__ == "__main__":
    unittest.main()

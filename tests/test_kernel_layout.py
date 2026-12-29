#!/usr/bin/env python3
"""kernel_layout.py on made-up code: it finds the values, and stops when the kernel does not look as expected."""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
import kernel_layout as kl  # noqa: E402

BASE, RET = 0xFFFFFE0007004000, 0xD65F03C0


def load(scale: int, offset: int, to: int, base: int) -> int:
    return {4: 0xB9400000, 8: 0xF9400000}[scale] | offset // scale << 10 | base << 5 | to


def add(offset: int, to: int, base: int) -> int:
    return 0x91000000 | offset << 10 | base << 5 | to


def kernel(record: int = 0x830, **change: int) -> tuple[bytes, dict[str, int]]:
    """The functions that kernel_layout() reads, for a kernel like 26C91."""
    fields = {**kl.SWAP_RECORDS.get(record, kl.SWAP_RECORDS[0x830]), **change}
    code = {f"__ZN{len(n)}{n}9MetaClassC2Ev": [0x52800003 | 0x23A0 << 5, RET] for n in kl.CLASSES}
    code[f"__ZNK{kl.MFB}13display_widthEv"] = [0xD503245F, load(4, 0x21B0, 0, 0), RET]
    code[f"__ZNK{kl.MFB}14display_heightEv"] = [0xD503245F, load(4, 0x21B4, 0, 0), RET]
    code["__ZNK11IOAVElement14copyPropertiesEv"] = [load(4, 0x18, 2, 20), load(8, 0x10, 2, 20), RET]
    code[f"__ZN{kl.USER_CLIENT}11swap_submitEP12IOMFBSwapRecj"] = [0x7100005F | record << 10, RET]
    code[f"__ZN{kl.MFB}11swap_submitEP12IOMFBSwapRecP12IOUserClientPj"] = [
        0xAA0103E0 | 22, *(add(at, 8, 22) for at in fields.values()), RET]
    raw, symbols = b"", {}
    for name, words in code.items():
        symbols[name] = BASE + len(raw)
        raw += struct.pack(f"<{len(words)}I", *words)
    symbols["_end"] = BASE + len(raw)
    return raw, symbols


class TestKernelLayout(unittest.TestCase):
    def test_reads_the_kernel(self) -> None:
        layout = kl.kernel_layout(*kernel(), BASE)
        self.assertEqual(set(layout), set(kl.SYNTHETIC))
        self.assertEqual((layout["kSizeIOMobileFramebufferLegacy"], layout["kMfbWidthOffset"], layout["kMfbHeightOffset"]),
                         (0x23A0, 0x21B0, 0x21B4))
        self.assertEqual((layout["kSwapRecordBytes"], layout["kSwapSurfaces"]), (0x830, 0xDC))
        self.assertEqual((layout["kSwapHasBrightness"], layout["kSwapBrightness"]), (0x3B4, 0x3BE))

    def test_unknown_record(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "0x840 bytes, which nobody has looked at"):
            kl.kernel_layout(*kernel(0x840), BASE)

    def test_moved_field(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "does not read .*Surfaces"):
            kl.kernel_layout(*kernel(Surfaces=0x7F0), BASE)

    def test_missing_pattern_or_symbol(self) -> None:
        raw, symbols = kernel()
        for name in symbols:
            if name == "_end":
                continue
            with self.subTest(name):
                self.assertRaises(RuntimeError, kl.kernel_layout, raw, {k: v for k, v in symbols.items() if k != name}, BASE)
                at = symbols[name] - BASE
                self.assertRaises(RuntimeError, kl.kernel_layout, raw[:at] + bytes(8) + raw[at + 8:], symbols, BASE)

    def test_field_outside_the_class(self) -> None:
        raw, symbols = kernel()
        at = symbols[f"__ZN{kl.MFB}9MetaClassC2Ev"] - BASE
        small = raw[:at] + struct.pack("<I", 0x52800003 | 0x1000 << 5) + raw[at + 4:]
        self.assertRaisesRegex(RuntimeError, "outside its class", kl.kernel_layout, small, symbols, BASE)


if __name__ == "__main__":
    unittest.main()

"""Sizes of Apple's classes and places of fields in them, read from the code of the kernel that a kext is built for.

gen_vma2_kpi.py writes them as constants beside the vtable slots. A pattern that is not found stops the build: a driver
that guesses would write into some other field, or let Apple's code write past the end of our object. Checked against
26B131 (27.2.1) and 26C91 (27.3.1), which differ in IOMobileFramebufferLegacy and in the swap record.
"""
from __future__ import annotations

import struct

# The classes that our drivers derive from.
CLASSES = ("IOService", "IOUserClient", "IOAccelerator", "IOGPU", "IOMobileFramebufferLegacy", "IOBlockStorageDevice",
           "IONVRAMController", "IOHIDDevice")
MFB = "25IOMobileFramebufferLegacy"
USER_CLIENT = "29IOMobileFramebufferUserClient"
# IOMFBSwapRec, the input of IOMobileFramebufferUserClient's method 5, by its size. The names and meaning come from
# IOMobileFramebuffer.framework, which fills it in; check_swap_record() finds each of them in the kernel's reader.
SWAP_RECORDS = {
    0x6E0: {"Id": 0x98, "Surfaces": 0x9C, "Sources": 0xAC, "Destinations": 0x10C, "Updates": 0x14C, "Disabled": 0x150,
            "Dirty": 0x298, "DirtyValid": 0x2CC},
    0x830: {"Id": 0xD8, "Surfaces": 0xDC, "Sources": 0xEC, "Destinations": 0x14C, "Updates": 0x18C, "Disabled": 0x190,
            "Dirty": 0x2D8, "DirtyValid": 0x32C},
}
# What the kernel's reader does not look at, so nothing checks it: SwapSetBrightness in the framework writes a flag and an
# unaligned double. 0: nobody has looked.
SWAP_BRIGHTNESS = {0x6E0: {"HasBrightness": 0, "Brightness": 0}, 0x830: {"HasBrightness": 0x3B4, "Brightness": 0x3BE}}
# For builds without a kernel, which are never run: 26B131's.
SYNTHETIC = {
    "kSizeIOService": 0x88, "kSizeIOUserClient": 0xD8, "kSizeIOAccelerator": 0x88, "kSizeIOGPU": 0x338,
    "kSizeIOMobileFramebufferLegacy": 0x1DE0, "kSizeIOBlockStorageDevice": 0x90, "kSizeIONVRAMController": 0x88,
    "kSizeIOHIDDevice": 0xD0, "kMfbWidthOffset": 0x1BF0, "kMfbHeightOffset": 0x1BF4, "kAvElementIdOffset": 0x10,
    "kAvElementScoreOffset": 0x18, "kSwapRecordBytes": 0x6E0,
    **{f"kSwap{name}": at for name, at in {**SWAP_RECORDS[0x6E0], **SWAP_BRIGHTNESS[0x6E0]}.items()},
}


class Code:
    def __init__(self, raw: bytes, symbols: dict[str, int], base: int) -> None:
        self.raw, self.symbols, self.base = raw, symbols, base
        self.starts = sorted(set(symbols.values()))

    def words(self, name: str) -> tuple[int, ...]:
        """The instructions from this symbol to the next one."""
        if name not in self.symbols:
            raise RuntimeError(f"kernel layout: no symbol {name}")
        at = self.symbols[name]
        end = next((x for x in self.starts if x > at), at)
        end = min(end, at + 0x2000)
        return struct.unpack_from(f"<{(end - at) // 4}I", self.raw, at - self.base)


def only(what: str, found: list[int]) -> int:
    if len(set(found)) != 1:
        raise RuntimeError(f"kernel layout: {what}: expected one value, found {[hex(x) for x in found]}")
    return found[0]


def class_size(code: Code, name: str) -> int:
    """MOVZ w3, #size: the last argument of OSMetaClass's constructor in the metaclass's own."""
    words = code.words(f"__ZN{len(name)}{name}9MetaClassC2Ev")
    return only(f"size of {name}", [w >> 5 & 0xFFFF for w in words if w & 0xFFE0001F == 0x52800003])


def getter_field(code: Code, method: str) -> int:
    """LDR w0, [x0, #offset]"""
    return only(method, [(w >> 10 & 0xFFF) * 4 for w in code.words(method)[:3] if w & 0xFFC003FF == 0xB9400000])


def offsets_from(words: tuple[int, ...], register: int) -> set[int]:
    """Every offset at which the code reads from the register, or to which it makes an address."""
    scale = {0xB9400000: 4, 0xF9400000: 8, 0x39400000: 1, 0xFD400000: 8, 0x3DC00000: 16, 0xBD400000: 4, 0x91000000: 1}
    return {(w >> 10 & 0xFFF) * scale[w & 0xFFC00000] for w in words
            if w >> 5 & 31 == register and w & 0xFFC00000 in scale}


def swap_record(code: Code) -> dict[str, int]:
    client = code.words(f"__ZN{USER_CLIENT}11swap_submitEP12IOMFBSwapRecj")
    size = only("size of IOMFBSwapRec", [w >> 10 & 0xFFF for w in client if w & 0xFFC003FF == 0x7100005F])  # CMP w2
    if size not in SWAP_RECORDS:
        raise RuntimeError(f"kernel layout: this kernel's IOMFBSwapRec has {size:#x} bytes, which nobody has looked at. "
                           "Find its fields in IOMobileFramebuffer.framework and add them to SWAP_RECORDS")
    reader = code.words(f"__ZN{MFB}11swap_submitEP12IOMFBSwapRecP12IOUserClientPj")
    copies = [w & 31 for w in reader if w & 0xFFFFFFE0 == 0xAA0103E0]  # MOV xN, x1
    if not copies:
        raise RuntimeError("kernel layout: swap_submit does not keep its record")
    missing = {n: hex(at) for n, at in SWAP_RECORDS[size].items() if at not in offsets_from(reader, copies[0])}
    if missing:
        raise RuntimeError(f"kernel layout: swap_submit does not read {missing}")
    return {"kSwapRecordBytes": size, **{f"kSwap{name}": at for name, at in {**SWAP_RECORDS[size], **SWAP_BRIGHTNESS[size]}.items()}}


def av_element(code: Code) -> dict[str, int]:
    """IOAVElement keeps its ID (64 bits) and score (32 bits) where its copyProperties() reads them."""
    want = {"kAvElementIdOffset": 0x10, "kAvElementScoreOffset": 0x18}
    words = code.words("__ZNK11IOAVElement14copyPropertiesEv")
    loads = {w >> 10 & 0xFFF for w in words if w & 0xFFC00000 == 0xF9400000 and w & 31 == 2}, \
            {w >> 10 & 0xFFF for w in words if w & 0xFFC00000 == 0xB9400000 and w & 31 == 2}
    if loads != ({want["kAvElementIdOffset"] // 8}, {want["kAvElementScoreOffset"] // 4}):
        raise RuntimeError("kernel layout: IOAVElement keeps its ID or score somewhere else")
    return want


def kernel_layout(raw: bytes, symbols: dict[str, int], base: int) -> dict[str, int]:
    code = Code(raw, symbols, base)
    layout = {f"kSize{name}": class_size(code, name) for name in CLASSES}
    layout["kMfbWidthOffset"] = getter_field(code, f"__ZNK{MFB}13display_widthEv")
    layout["kMfbHeightOffset"] = getter_field(code, f"__ZNK{MFB}14display_heightEv")
    layout |= av_element(code) | swap_record(code)
    if set(layout) != set(SYNTHETIC):
        raise RuntimeError("kernel layout: SYNTHETIC does not name the same constants")
    if max(layout["kMfbWidthOffset"], layout["kMfbHeightOffset"]) + 4 > layout["kSizeIOMobileFramebufferLegacy"]:
        raise RuntimeError("kernel layout: a field lies outside its class")
    return layout
